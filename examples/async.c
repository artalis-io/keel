/*
 * async.c: Async suspend/resume with FD watchers
 *
 * Concepts: KlWatcher, KlAsyncOp, kl_async_suspend, kl_async_complete,
 * KlWakeup cross-thread signaling, kl_http_request_conn().
 *
 * GET /delay/:ms suspends the connection, spawns a thread that sleeps
 * for the requested duration, then signals completion over a KlWakeup.
 * The watcher callback fires on the event loop thread and resumes
 * the connection.
 *
 * IMPORTANT: kl_async_complete() must be called from the event loop
 * thread. Never call it directly from a worker thread; signal a
 * KlWakeup (or use the thread pool's done_fn) to marshal back.
 *
 * The signal channel is a KlWakeup rather than a raw pipe(2) because
 * the Windows event backends can only watch sockets, never pipe
 * HANDLEs; KlWakeup is watchable on every backend.
 *
 * Build:  make examples
 * Run:    ./examples/async
 * Test:   curl localhost:8080/delay/200   # 200ms delayed response
 *         curl localhost:8080/            # immediate response
 */

#include <keel/keel.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>

/* ── Async context ──────────────────────────────────────────────────── */

typedef struct {
    KlAsyncOp op;
    KlAsyncToken tok;      /* this suspension, from kl_async_suspend */
    KlHttpServer *server;
    KlWakeup wakeup;       /* .rd watched by the loop, .wr signalled by the thread */
    int delay_ms;
    /* Two owners: the suspension (ended by on_resume or on_cancel) and the detached thread, which
     * reads delay_ms and signals the wakeup. The thread's half ends when its signal is seen on the
     * loop (delay_watcher): after kl_wakeup_signal it touches nothing. A client that disconnects
     * early cancels the suspension while the thread still sleeps, so on_cancel must not free or
     * close what the thread still uses. Both halves end on the loop thread: no atomics needed. */
    int op_ended;
    int thread_done;
    /* A known limitation of this example: when the server is freed while a delay thread still
     * sleeps, the suspension is cancelled but the thread's half never ends, so ctx and its wakeup
     * are left behind (a leak at shutdown, never a use-after-free). A real application joins or
     * cancels its threads before kl_http_server_free. */
} DelayCtx;

static void ctx_free(DelayCtx *ctx) {
    kl_watcher_del(kl_http_server_event_ctx(ctx->server), ctx->wakeup.rd);
    kl_wakeup_close(&ctx->wakeup);
    free(ctx);
}
static void ctx_end_op(DelayCtx *ctx)     { ctx->op_ended = 1;    if (ctx->thread_done) ctx_free(ctx); }
static void ctx_end_thread(DelayCtx *ctx) { ctx->thread_done = 1; if (ctx->op_ended) ctx_free(ctx); }

/* Called on event loop thread when async op completes */
static void delay_on_resume(KlAsyncOp *op, void *user_data) {
    (void)user_data;
    DelayCtx *ctx = (DelayCtx *)op;

    static char body[128];
    int n = snprintf(body, sizeof(body),
                     "{\"delayed_ms\":%d}", ctx->delay_ms);
    if (n < 0) n = 0;

    KlHttpConn *conn = op->conn;
    kl_http_response_json(kl_http_conn_response(conn),200, body, (size_t)n);

    ctx_end_op(ctx);
}

/* Called if the connection dies while suspended (by default when the client hangs up), and from
 * kl_http_server_free. The thread may still be sleeping: end only the suspension's half. */
static void delay_on_cancel(KlAsyncOp *op, void *user_data) {
    (void)user_data;
    ctx_end_op((DelayCtx *)op);
}

/* Watcher callback: the wakeup became readable → complete the async op */
static void delay_watcher(KlSocketHandle fd, KlEventMask ready, void *user_data) {
    (void)fd; (void)ready;
    DelayCtx *ctx = user_data;

    kl_wakeup_drain(&ctx->wakeup);

    /* Resume connection (must be on event loop thread, we are). Refused (-1) if the client hung up
     * meanwhile and the suspension was cancelled. */
    if (!ctx->op_ended)
        kl_async_complete(ctx->server, ctx->tok);   /* on_resume ends the suspension's half */
    ctx_end_thread(ctx);   /* the thread is done with ctx: free once both halves ended */
}

/* Worker thread: sleep then signal the event loop */
static void *delay_thread(void *arg) {
    DelayCtx *ctx = arg;
    usleep((unsigned)ctx->delay_ms * 1000);

    kl_wakeup_signal(&ctx->wakeup);
    return NULL;
}

/* ── Handlers ───────────────────────────────────────────────────────── */

static void handle_delay(KlHttpRequest *req, KlHttpResponse *res, void *user_data) {
    (void)res;
    KlHttpServer *srv = user_data;
    KlHttpConn *conn = kl_http_request_conn(req);

    /* Parse delay from route param */
    size_t ms_len;
    const char *ms_str = kl_http_request_param(req, "ms", &ms_len);
    int delay_ms = 100;
    if (ms_str) {
        char tmp[16];
        size_t copy = ms_len < sizeof(tmp) - 1 ? ms_len : sizeof(tmp) - 1;
        memcpy(tmp, ms_str, copy);
        tmp[copy] = '\0';
        delay_ms = atoi(tmp);
        if (delay_ms < 0) delay_ms = 0;
        if (delay_ms > 5000) delay_ms = 5000;
    }

    /* Allocate a zeroed context (freed once the suspension and the thread are both done) */
    DelayCtx *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) {
        kl_http_response_error(res, 500, "Out of memory");
        return;
    }
    ctx->server   = srv;
    ctx->delay_ms = delay_ms;
    ctx->op.on_resume = delay_on_resume;
    ctx->op.on_cancel = delay_on_cancel;

    /* Create the cross-thread signal channel */
    if (kl_wakeup_open(&ctx->wakeup) < 0) {
        free(ctx);
        kl_http_response_error(res, 500, "wakeup_open failed");
        return;
    }

    /* Register read end with event loop */
    if (kl_watcher_add(kl_http_server_event_ctx(srv), ctx->wakeup.rd, KL_EVENT_READ,
                        delay_watcher, ctx) < 0) {
        kl_wakeup_close(&ctx->wakeup);
        free(ctx);
        kl_http_response_error(res, 500, "watcher_add failed");
        return;
    }

    /* Suspend connection */
    if (kl_async_suspend(srv, conn, &ctx->op, &ctx->tok) < 0) {
        kl_watcher_del(kl_http_server_event_ctx(srv), ctx->wakeup.rd);
        kl_wakeup_close(&ctx->wakeup);
        free(ctx);
        kl_http_response_error(res, 500, "suspend failed");
        return;
    }

    /* Spawn detached thread to do the "work" */
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &attr, delay_thread, ctx) != 0) {
        pthread_attr_destroy(&attr);
        /* Thread creation failed; resume connection with error. No thread owns ctx. */
        ctx->thread_done = 1;
        kl_http_response_json(kl_http_conn_response(conn),500,
                         "{\"error\":\"thread create failed\"}", 32);
        ctx->op.on_resume = NULL;                  /* keep the error response */
        kl_async_complete(srv, ctx->tok);
        ctx_end_op(ctx);
        return;
    }
    pthread_attr_destroy(&attr);
}

static void handle_hello(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_json(res, 200, "{\"msg\":\"hello (sync)\"}", 21);
}

/* ── Main ───────────────────────────────────────────────────────────── */

int main(int argc, char **argv) {
    KlHttpServer s;
    KlHttpServerConfig cfg = {
        .port = argc > 1 ? atoi(argv[1]) : 8080,   /* optional port (the smoke test uses it) */
        .install_signal_handlers = 1,
    };
    if (kl_http_server_init(&s, &cfg) < 0) return 1;

    kl_http_server_route(&s, "GET", "/",          handle_hello, NULL, NULL);
    kl_http_server_route(&s, "GET", "/delay/:ms", handle_delay, &s,   NULL);

    printf("async example listening on :%d\n", cfg.port);
    printf("  curl localhost:8080/delay/200\n");
    printf("  curl localhost:8080/\n");
    kl_http_server_run(&s);
    kl_http_server_free(&s);
    return 0;
}
