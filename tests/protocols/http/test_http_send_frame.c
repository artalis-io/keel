/*
 * test_http_send_frame.c: kl_http_request_send_response is accepted in every frame that drives the
 * request's connection, and refused outside one (a timer), with the connection as it was.
 *
 * Each case uploads a body in two parts and records what the call returned. The server runs to its
 * end and is freed before anything is asserted.
 */
#include "utest.h"
#include <keel/keel.h>
#include <keel/async.h>
#include <keel/timer.h>
#include <keel/thread_pool.h>
#include "http_conn_internal.h"
#include "net_compat.h"
#include "atomic_flags.h"
#include "platform_thread.h"
#include <string.h>

enum { IN_HANDLER, IN_MIDDLEWARE, IN_FACTORY, IN_DATA, IN_COMPLETE, IN_ERROR, IN_RESUME, IN_HANDOFF,
       IN_DONE_FN, IN_TIMER, N_FRAMES };
static const char *names[] = { "handler", "middleware", "factory", "on_data", "on_complete",
                               "on_error", "on_resume", "hand-off", "done_fn", "timer" };

static KlHttpServer g_srv;
static KlThreadPool *g_pool;
static KlAsyncOp g_op;
static KlAsyncToken g_tok;
static KlHttpBodyReader g_rd;
static const KlHttpRequest *g_req;
static int g_mode, g_legacy;
static int g_rc, g_called, g_depth, g_state_before, g_state_after, g_completes, g_errors;
static int g_first;                            /* atomic: the first part of the body was read */

static void server_thread(void *a) { (void)a; (void)kl_http_server_run(&g_srv); }
static void call(void) {
    KlHttpConn *c = kl_http_request_conn(g_req);
    if (!c || g_called) return;
    g_called = 1;
    g_depth = c->dispatch_depth;
    g_state_before = (int)c->state;
    if (g_mode != IN_TIMER && g_mode != IN_DONE_FN && g_mode != IN_FACTORY)
        kl_http_response_json(kl_http_conn_response(c), 200, "{\"a\":1}", 7);
    g_rc = kl_http_request_send_response(g_req);
    g_state_after = (int)c->state;
}
static void answer(void) {
    kl_http_response_json(kl_http_conn_response(kl_http_request_conn(g_req)), 200, "{\"a\":1}", 7);
    (void)kl_http_request_send_response(g_req);
}
static void handoff_thread(void *a) {
    (void)a;
    KlHttpServerExecOwner saved = kl_http_server_exec_transfer_in(&g_srv);
    call();
    kl_http_server_exec_transfer_out(&g_srv, saved);
}
static void on_resume(KlAsyncOp *op, void *ud) {
    (void)ud;
    if (g_mode == IN_RESUME) call();
    else kl_http_response_json(kl_http_conn_response(op->conn), 200, "{\"a\":1}", 7);
}
static void complete_timer(void *ud) { (void)ud; (void)kl_async_complete(&g_srv, g_tok); }
static void work(void *ud) { (void)ud; }
static void done(void *ud) { (void)ud; call(); (void)kl_async_complete(&g_srv, g_tok); }
static void late_timer(void *ud) { (void)ud; call(); T_STORE(g_first, 2); }

static int rd_data(KlHttpBodyReader *r, const char *d, size_t n) {
    (void)r; (void)d; (void)n;
    if (T_LOAD(g_first) == 0) {
        T_STORE(g_first, 1);
        if (g_mode == IN_TIMER) (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 50, late_timer, NULL);
    }
    if (g_mode == IN_DATA) call();
    if (g_mode == IN_HANDOFF) {
        KlPlatThread t;
        if (kl_plat_thread_create(&t, handoff_thread, NULL) == 0) kl_plat_thread_join(&t);
    }
    return g_mode == IN_ERROR ? -1 : 0;
}
static void rd_complete(KlHttpBodyReader *r) {
    (void)r;
    g_completes++;
    if (g_legacy) return;
    if (g_mode == IN_COMPLETE) call();
    else if (g_mode == IN_TIMER) answer();
}
static void rd_error(KlHttpBodyReader *r) {
    (void)r;
    g_errors++;
    if (g_mode == IN_ERROR) call();
}
static void rd_destroy(KlHttpBodyReader *r) { (void)r; }
static KlHttpBodyReader *factory(KlAllocator *a, const KlHttpRequest *req, void *ud) {
    (void)a; (void)ud;
    g_req = req;
    g_rd = (KlHttpBodyReader){ .on_data = rd_data, .on_complete = rd_complete, .on_error = rd_error,
                               .destroy = rd_destroy };
    if (g_mode == IN_FACTORY) call();
    return &g_rd;
}
static int middleware(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    g_req = req;
    if (g_mode != IN_MIDDLEWARE) return 0;
    call();
    return 1;                                  /* answered */
}
static void handler(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    if (g_mode == IN_HANDLER) { call(); return; }
    if (g_mode == IN_FACTORY) { kl_http_response_json(res, 200, "{\"a\":1}", 7); return; }
    if (g_mode == IN_RESUME || g_mode == IN_DONE_FN) {
        memset(&g_op, 0, sizeof g_op);
        g_op.on_resume = on_resume;
        (void)kl_async_suspend(&g_srv, kl_http_request_conn(req), &g_op, &g_tok);
        if (g_mode == IN_RESUME) {
            (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 50, complete_timer, NULL);
        } else {
            KlWorkItem w = { .work_fn = work, .done_fn = done };
            (void)kl_thread_pool_submit(g_pool, &w);
        }
        return;
    }
    (void)kl_http_request_await_body(req);
}

/* 1 when the client got the answer. */
static int run(int mode, int legacy) {
    char in[1024];
    size_t got = 0;
    g_mode = mode;
    g_legacy = legacy;
    g_rc = g_depth = g_state_before = g_state_after = -9;
    g_called = g_completes = g_errors = 0;
    g_req = NULL;
    T_STORE(g_first, 0);
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4,
                               .read_timeout_ms = 5000 };
    if (kl_http_server_init(&g_srv, &cfg) != 0) return -1;
    (void)kl_http_server_use(&g_srv, "*", "/*", middleware, NULL);
    (void)(legacy ? kl_http_server_route_streaming(&g_srv, "POST", "/u", handler, NULL, factory)
                  : kl_http_server_route_streaming_async(&g_srv, "POST", "/u", handler, NULL, factory));
    KlThreadPoolConfig pc = { .num_workers = 1, .queue_capacity = 4 };
    g_pool = kl_thread_pool_create(kl_http_server_event_ctx(&g_srv), &pc);
    KlPlatThread tid;
    if (!g_pool || kl_plat_thread_create(&tid, server_thread, NULL) != 0) {
        kl_thread_pool_free(g_pool);
        kl_http_server_free(&g_srv);
        return -1;
    }
    for (int i = 0; i < 400 && kl_http_server_bound_port(&g_srv) <= 0; i++) kl_test_sleep_ms(5);
    KlSocketHandle fd = (KlSocketHandle)socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)kl_http_server_bound_port(&g_srv));
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) == 0) {
        static const char p1[] = "POST /u HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n"
                                 "4\r\nabcd\r\n";
        static const char p2[] = "4\r\nefgh\r\n0\r\n\r\n";
        (void)kl_test_sockwrite(fd, p1, sizeof p1 - 1);
        for (int i = 0; i < 100 && T_LOAD(g_first) != (mode == IN_TIMER ? 2 : 1); i++) kl_test_sleep_ms(5);
        if (mode == IN_TIMER || mode == IN_COMPLETE) (void)kl_test_sockwrite(fd, p2, sizeof p2 - 1);
        while (got < sizeof in - 1 && kl_test_poll1(fd, 0, 2000) > 0) {
            long n = kl_test_sockread(fd, in + got, sizeof in - 1 - got);
            if (n <= 0) break;
            got += (size_t)n;
            in[got] = 0;
            if (strstr(in, "{\"a\":1}")) break;
        }
    }
    in[got] = 0;
    kl_test_closesock(fd);
    kl_http_server_stop(&g_srv);
    kl_plat_thread_join(&tid);
    kl_thread_pool_free(g_pool);
    kl_http_server_free(&g_srv);
    return strstr(in, "HTTP/1.1 200") && strstr(in, "{\"a\":1}");
}

UTEST(http_send_frame, accepted_in_every_frame) {
    for (int m = 0; m < IN_DONE_FN; m++) {
        int ok = run(m, 0);
        if (ok != 1) fprintf(stderr, "frame %s: ok=%d rc=%d\n", names[m], ok, g_rc);
        EXPECT_EQ(1, ok);
        EXPECT_EQ(1, g_called);
        EXPECT_GT(g_depth, 0);
        /* Before the handler the request is not being handled yet: refused there by its state. */
        const int early = m == IN_MIDDLEWARE || m == IN_FACTORY;
        EXPECT_EQ(early ? -1 : 0, g_rc);
        EXPECT_EQ(early ? g_state_before : (int)KL_HTTP_CONN_SENDING, g_state_after);
    }
}
UTEST(http_send_frame, accepted_in_a_plain_streaming_handler) {
    EXPECT_EQ(1, run(IN_HANDLER, 1));
    EXPECT_GT(g_depth, 0);
    EXPECT_EQ(0, g_rc);
}
/* A done_fn is outside the frame, its op still pending: refused; the completion answers. */
UTEST(http_send_frame, done_fn_is_answered_by_its_completion) {
    EXPECT_EQ(1, run(IN_DONE_FN, 0));
    EXPECT_EQ(1, g_called);
    EXPECT_EQ(-1, g_rc);
    EXPECT_EQ(g_state_before, g_state_after);
}
/* A timer, the body half read: refused, nothing changed; the rest is read and on_complete answers. */
UTEST(http_send_frame, refused_outside_a_frame) {
    EXPECT_EQ(1, run(IN_TIMER, 0));
    EXPECT_EQ(1, g_called);
    EXPECT_EQ(0, g_depth);
    EXPECT_EQ(-1, g_rc);
    EXPECT_EQ((int)KL_HTTP_CONN_READING_BODY, g_state_before);
    EXPECT_EQ((int)KL_HTTP_CONN_READING_BODY, g_state_after);
    EXPECT_EQ(1, g_completes);
    EXPECT_EQ(0, g_errors);
}

UTEST_MAIN();
