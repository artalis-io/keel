/*
 * thread_pool.c: Blocking work offloaded to worker threads
 *
 * Concepts: KlThreadPool, KlWorkItem, kl_thread_pool_create/submit/free,
 * KlAsyncOp + thread pool integration (work_fn / done_fn / cancel_fn).
 *
 * GET /query suspends the connection, submits a work item to the thread
 * pool. The work_fn simulates a 50ms blocking query on a worker thread.
 * When done, done_fn fires on the event loop thread and resumes the
 * connection via kl_async_complete().
 *
 * Three-callback model:
 *   work_fn   : runs on worker thread (do blocking I/O here)
 *   done_fn   : runs on event loop thread (safe to call kl_async_complete)
 *   cancel_fn : runs on shutdown for items that never started
 *
 * Build:  make examples
 * Run:    ./examples/thread_pool
 * Test:   curl localhost:8080/query
 *         curl localhost:8080/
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
    int result;            /* set by work_fn, read by done_fn */
    /* Two owners, both on the event loop thread: the suspension (ended by on_resume or on_cancel)
     * and the pool item (ended by done_fn or cancel_fn). The context is freed once both are done:
     * a client that disconnects early cancels the suspension while the query still runs. */
    int op_ended;
    int pool_released;
} QueryCtx;

static void ctx_end_op(QueryCtx *ctx)   { ctx->op_ended = 1;      if (ctx->pool_released) free(ctx); }
static void ctx_end_pool(QueryCtx *ctx) { ctx->pool_released = 1; if (ctx->op_ended) free(ctx); }

/* Worker thread: simulate a blocking database query */
static void query_work_fn(void *user_data) {
    QueryCtx *ctx = user_data;
    usleep(50 * 1000); /* 50ms "query" */
    ctx->result = 42;
}

/* Event loop thread: resume the suspended connection */
static void query_done_fn(void *user_data) {
    QueryCtx *ctx = user_data;

    static char body[128];
    int n = snprintf(body, sizeof(body),
                     "{\"answer\":%d}", ctx->result);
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

/* Called on resume (done_fn already set the response) */
static void query_on_resume(KlAsyncOp *op, void *user_data) {
    (void)user_data;
    ctx_end_op((QueryCtx *)op);
}

/* Called when the suspension is cancelled: by default when the client hangs up while the query
 * runs, and from kl_http_server_free. The query may still be running, so end only the
 * suspension's half; done_fn or cancel_fn ends the pool's. */
static void query_on_cancel(KlAsyncOp *op, void *user_data) {
    (void)user_data;
    ctx_end_op((QueryCtx *)op);
}

/* Shutdown cleanup for items that never started (kl_thread_pool_free): the suspension may still
 * be pending, so cancel it first. */
static void query_cancel_fn(void *user_data) {
    QueryCtx *ctx = user_data;
    if (!ctx->op_ended) kl_async_cancel(ctx->server, ctx->tok);   /* on_cancel ends that half */
    ctx_end_pool(ctx);
}

/* ── Handlers ───────────────────────────────────────────────────────── */

typedef struct {
    KlHttpServer *server;
    KlThreadPool *pool;
} AppCtx;

static void handle_query(KlHttpRequest *req, KlHttpResponse *res, void *user_data) {
    (void)res;
    AppCtx *app = user_data;
    KlHttpConn *conn = kl_http_request_conn(req);

    QueryCtx *ctx = calloc(1, sizeof(*ctx));   /* zeroed: a KlAsyncOp starts zero-initialised */
    if (!ctx) {
        kl_http_response_error(res, 500, "Out of memory");
        return;
    }
    ctx->server = app->server;
    ctx->op.on_resume = query_on_resume;
    ctx->op.on_cancel = query_on_cancel;

    /* Suspend connection */
    if (kl_async_suspend(app->server, conn, &ctx->op, &ctx->tok) < 0) {
        free(ctx);
        kl_http_response_error(res, 500, "suspend failed");
        return;
    }

    /* Submit work to thread pool */
    KlWorkItem item = {
        .work_fn   = query_work_fn,
        .done_fn   = query_done_fn,
        .cancel_fn = query_cancel_fn,
        .user_data = ctx,
    };
    if (kl_thread_pool_submit(app->pool, &item) < 0) {
        /* Queue full; resume and send error */
        kl_http_response_error(res, 503, "Server busy");
        kl_async_complete(app->server, ctx->tok);   /* on_resume ends the suspension's half */
        ctx_end_pool(ctx);                          /* the pool never took it */
    }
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

    /* Create thread pool (4 workers, default queue) */
    KlThreadPoolConfig pool_cfg = {.num_workers = 4};
    KlThreadPool *pool = kl_thread_pool_create(kl_http_server_event_ctx(&s), &pool_cfg);
    if (!pool) {
        fprintf(stderr, "thread pool creation failed\n");
        kl_http_server_free(&s);
        return 1;
    }

    AppCtx app = {.server = &s, .pool = pool};

    kl_http_server_route(&s, "GET", "/",      handle_hello, NULL, NULL);
    kl_http_server_route(&s, "GET", "/query", handle_query, &app, NULL);

    printf("thread_pool example listening on :%d\n", cfg.port);
    printf("  curl localhost:8080/query\n");
    printf("  curl localhost:8080/\n");
    kl_http_server_run(&s);

    kl_thread_pool_free(pool);
    kl_http_server_free(&s);
    return 0;
}
