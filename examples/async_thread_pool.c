/*
 * async_thread_pool.c: Thread pool + async ops with deadlines
 *
 * Concepts: KlThreadPool + KlAsyncOp together, multiple concurrent
 * async operations with different deadlines, cancel_fn for shutdown,
 * simulated blocking I/O on worker threads.
 *
 * GET /fast   : 10ms  simulated work
 * GET /slow   : 200ms simulated work
 * GET /cancel : demonstrates cancel_fn when connection drops
 * GET /       : immediate sync response
 *
 * Build:  make examples
 * Run:    ./examples/async_thread_pool
 * Test:   curl localhost:8080/fast
 *         curl localhost:8080/slow
 */

#include <keel/keel.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ── Work context ───────────────────────────────────────────────────── */

typedef struct {
    KlAsyncOp op;
    KlAsyncToken tok;      /* this suspension, from kl_async_suspend */
    KlHttpServer *server;
    KlThreadPool *pool;
    int work_ms;
    int result;
    /* Two owners, both on the event loop thread: the suspension (ended by on_resume or on_cancel)
     * and the pool item (ended by done_fn or cancel_fn). The context is freed once both are done,
     * because a client that disconnects early cancels the suspension while the worker still runs. */
    int op_ended;
    int pool_released;
} WorkCtx;

static void ctx_end_op(WorkCtx *ctx)   { ctx->op_ended = 1;      if (ctx->pool_released) free(ctx); }
static void ctx_end_pool(WorkCtx *ctx) { ctx->pool_released = 1; if (ctx->op_ended) free(ctx); }

static void work_fn(void *user_data) {
    WorkCtx *ctx = user_data;
    usleep((unsigned)ctx->work_ms * 1000);
    ctx->result = ctx->work_ms;
}

static void done_fn(void *user_data) {
    WorkCtx *ctx = user_data;

    static char body[128];
    int n = snprintf(body, sizeof(body),
                     "{\"work_ms\":%d,\"result\":%d}",
                     ctx->work_ms, ctx->result);
    if (n < 0) n = 0;

    /* Only while this suspension is still pending: after a cancel (the client hung up) the
     * connection slot may already serve another client, and the token is then refused. */
    KlHttpConn *conn = kl_async_conn(ctx->server, ctx->tok);
    if (conn) {
        kl_http_response_json(kl_http_conn_response(conn), 200, body, (size_t)n);
        kl_async_complete(ctx->server, ctx->tok);   /* on_resume ends the suspension's half */
    }
    ctx_end_pool(ctx);
}

static void on_resume(KlAsyncOp *op, void *user_data) {
    (void)user_data;
    ctx_end_op((WorkCtx *)op);
}

/* The client hung up, or the server is being freed. The worker may still be running: end only the
 * suspension's half; the pool's done_fn or cancel_fn ends the other. */
static void on_cancel(KlAsyncOp *op, void *user_data) {
    (void)user_data;
    ctx_end_op((WorkCtx *)op);
}

/* kl_thread_pool_free, for an item that never ran: its suspension may still be pending. */
static void cancel_fn(void *user_data) {
    WorkCtx *ctx = user_data;
    if (!ctx->op_ended) kl_async_cancel(ctx->server, ctx->tok);   /* on_cancel ends that half */
    ctx_end_pool(ctx);
}

/* ── Handlers ───────────────────────────────────────────────────────── */

typedef struct {
    KlHttpServer *server;
    KlThreadPool *pool;
} AppCtx;

static void handle_work(KlHttpRequest *req, KlHttpResponse *res, void *user_data,
                         int work_ms) {
    (void)res;
    AppCtx *app = user_data;
    KlHttpConn *conn = kl_http_request_conn(req);

    WorkCtx *ctx = calloc(1, sizeof(*ctx));   /* zeroed: a KlAsyncOp starts zero-initialised */
    if (!ctx) {
        kl_http_response_error(res, 500, "Out of memory");
        return;
    }
    ctx->server  = app->server;
    ctx->pool    = app->pool;
    ctx->work_ms = work_ms;
    ctx->op.on_resume = on_resume;
    ctx->op.on_cancel = on_cancel;

    if (kl_async_suspend(app->server, conn, &ctx->op, &ctx->tok) < 0) {
        free(ctx);
        kl_http_response_error(res, 500, "suspend failed");
        return;
    }

    KlWorkItem item = {
        .work_fn   = work_fn,
        .done_fn   = done_fn,
        .cancel_fn = cancel_fn,
        .user_data = ctx,
    };
    if (kl_thread_pool_submit(app->pool, &item) < 0) {
        kl_http_response_error(res, 503, "Server busy");
        kl_async_complete(app->server, ctx->tok);   /* on_resume ends the suspension's half */
        ctx_end_pool(ctx);                          /* the pool never took it */
    }
}

static void handle_fast(KlHttpRequest *req, KlHttpResponse *res, void *user_data) {
    handle_work(req, res, user_data, 10);
}

static void handle_slow(KlHttpRequest *req, KlHttpResponse *res, void *user_data) {
    handle_work(req, res, user_data, 200);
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

    KlThreadPoolConfig pool_cfg = {.num_workers = 4};
    KlThreadPool *pool = kl_thread_pool_create(kl_http_server_event_ctx(&s), &pool_cfg);
    if (!pool) {
        fprintf(stderr, "thread pool creation failed\n");
        kl_http_server_free(&s);
        return 1;
    }

    AppCtx app = {.server = &s, .pool = pool};

    kl_http_server_route(&s, "GET", "/",     handle_hello, NULL, NULL);
    kl_http_server_route(&s, "GET", "/fast", handle_fast,  &app, NULL);
    kl_http_server_route(&s, "GET", "/slow", handle_slow,  &app, NULL);

    printf("async_thread_pool example listening on :%d\n", cfg.port);
    printf("  curl localhost:8080/fast   # 10ms work\n");
    printf("  curl localhost:8080/slow   # 200ms work\n");
    printf("  curl localhost:8080/       # immediate\n");
    kl_http_server_run(&s);

    kl_thread_pool_free(pool);
    kl_http_server_free(&s);
    return 0;
}
