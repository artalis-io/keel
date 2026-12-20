/*
 * test_http_request_frame.c: the request writers (kl_http_request_send_response,
 * kl_http_request_await_body) are accepted in every frame that drives the request's connection, and
 * refused outside one, with the connection as it was (compared byte for byte) and answered once.
 *
 * Inside a frame: the handler, the body reader's callbacks, an op's on_resume, a thread a frame
 * handed its execution context to. Outside one: a timer (while the body is read, and while a large
 * answer is going out), a thread pool's done_fn (its op pending, and after its completion), another
 * connection's handler and on_resume, an on_cancel run by kl_http_server_free. Also refused: a
 * request whose connection was released, and one whose op is pending, even inside a frame.
 * Each server runs to its end and is freed before anything is asserted. The slot is compared whole:
 * KlHttpConn embeds no buffer a posted kernel operation writes into (read_buf and the send copies
 * are separate allocations), and nothing else runs while the loop thread is in the callback.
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
#include "mock_tls.h"
#include "event_caps.h"
#include <string.h>
#include <stdlib.h>

static int count_of(const char *s, const char *what) {
    int k = 0;
    for (const char *p = s; (p = strstr(p, what)) != NULL; p++) k++;
    return k;
}
static KlSocketHandle dial_rcvbuf(KlHttpServer *s, int rcvbuf) {
    KlSocketHandle fd = (KlSocketHandle)socket(AF_INET, SOCK_STREAM, 0);
    if (rcvbuf > 0) (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, (const char *)&rcvbuf, sizeof rcvbuf);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)kl_http_server_bound_port(s));
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) { kl_test_closesock(fd); return KL_INVALID_SOCKET; }
    return fd;
}
static KlSocketHandle dial(KlHttpServer *s) { return dial_rcvbuf(s, 0); }

/* ── One connection, each frame ────────────────────────────────────────────────────────────────
 * Each case uploads a body in two parts and records what the calls returned. */
enum { IN_HANDLER, IN_MIDDLEWARE, IN_FACTORY, IN_DATA, IN_COMPLETE, IN_ERROR, IN_RESUME, IN_HANDOFF,
       IN_DONE_FN, IN_DONE_AFTER, IN_TIMER, N_FRAMES };
static const char *names[] = { "handler", "middleware", "factory", "on_data", "on_complete",
                               "on_error", "on_resume", "hand-off", "done_fn (pending)",
                               "done_fn (after complete)", "timer" };

static KlHttpServer g_srv;
static KlThreadPool *g_pool;
static KlAsyncOp g_op;
static KlAsyncToken g_tok;
static KlHttpBodyReader g_rd;
static const KlHttpRequest *g_req;
static KlHttpConn *g_slot;                     /* the request's slot, whether or not still named */
static KlHttpConn g_slot_before;
static int g_mode, g_legacy;
static int g_rc, g_rc2, g_called, g_depth, g_state_before, g_state_after, g_completes, g_errors;
static int g_slot_changed;
static int g_first;                            /* atomic: the first part of the body was read */

static int out_of_frame(int m) { return m == IN_DONE_FN || m == IN_DONE_AFTER || m == IN_TIMER; }
static void server_thread(void *a) { (void)a; (void)kl_http_server_run(&g_srv); }
static void call(void) {
    if (g_called || !g_slot) return;
    KlHttpConn *c = kl_http_request_conn(g_req);
    g_called = 1;
    g_depth = c ? c->dispatch_depth : -1;
    g_state_before = c ? (int)c->state : -1;
    if (out_of_frame(g_mode)) {                /* both writers; nothing in the slot may change */
        memcpy(&g_slot_before, g_slot, sizeof g_slot_before);
        g_rc2 = kl_http_request_await_body(g_req);
        g_rc = kl_http_request_send_response(g_req);
        g_slot_changed = memcmp(&g_slot_before, g_slot, sizeof g_slot_before) != 0;
    } else {
        if (g_mode != IN_FACTORY)
            kl_http_response_json(kl_http_conn_response(c), 200, "{\"a\":1}", 7);
        g_rc = kl_http_request_send_response(g_req);
    }
    g_state_after = c ? (int)c->state : -1;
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
static void done(void *ud) {
    (void)ud;
    if (g_mode == IN_DONE_FN) call();          /* the op still pending */
    (void)kl_async_complete(&g_srv, g_tok);
    if (g_mode == IN_DONE_AFTER) call();       /* the op ended: no frame at all */
}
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
        if (kl_internal_plat_thread_create(&t, handoff_thread, NULL) == 0) kl_internal_plat_thread_join(&t);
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
    g_slot = kl_http_request_conn(req);
    g_rd = (KlHttpBodyReader){ .on_data = rd_data, .on_complete = rd_complete, .on_error = rd_error,
                               .destroy = rd_destroy };
    if (g_mode == IN_FACTORY) call();
    return &g_rd;
}
static int middleware(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    g_req = req;
    g_slot = kl_http_request_conn(req);
    if (g_mode != IN_MIDDLEWARE) return 0;
    call();
    return 1;                                  /* answered */
}
static void handler(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    if (g_mode == IN_HANDLER) { call(); return; }
    if (g_mode == IN_FACTORY) { kl_http_response_json(res, 200, "{\"a\":1}", 7); return; }
    if (g_mode == IN_RESUME || g_mode == IN_DONE_FN || g_mode == IN_DONE_AFTER) {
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

static int g_answers;                          /* answers the client received */
/* 1 when the client got the answer. */
static int run(int mode, int legacy, int tls) {
    char in[1024];
    size_t got = 0;
    g_mode = mode;
    g_legacy = legacy;
    g_rc = g_rc2 = g_depth = g_state_before = g_state_after = -9;
    g_called = g_completes = g_errors = g_slot_changed = 0;
    g_req = NULL;
    g_slot = NULL;
    T_STORE(g_first, 0);
    KlTlsConfig tc = { .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4,
                               .read_timeout_ms = 5000, .tls = tls ? &tc : NULL };
    if (kl_http_server_init(&g_srv, &cfg) != 0) return -1;
    (void)kl_http_server_use(&g_srv, "*", "/*", middleware, NULL);
    (void)(legacy ? kl_http_server_route_streaming(&g_srv, "POST", "/u", handler, NULL, factory)
                  : kl_http_server_route_streaming_async(&g_srv, "POST", "/u", handler, NULL, factory));
    KlThreadPoolConfig pc = { .num_workers = 1, .queue_capacity = 4 };
    g_pool = kl_thread_pool_create(kl_http_server_event_ctx(&g_srv), &pc);
    KlPlatThread tid;
    if (!g_pool || kl_internal_plat_thread_create(&tid, server_thread, NULL) != 0) {
        kl_thread_pool_free(g_pool);
        kl_http_server_free(&g_srv);
        return -1;
    }
    for (int i = 0; i < 400 && kl_http_server_bound_port(&g_srv) <= 0; i++) kl_test_sleep_ms(5);
    KlSocketHandle fd = dial(&g_srv);
    if (kl_handle_valid(fd)) {
        static const char p1[] = "POST /u HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n"
                                 "4\r\nabcd\r\n";
        static const char p2[] = "4\r\nefgh\r\n0\r\n\r\n";
        (void)kl_test_sockwrite(fd, p1, sizeof p1 - 1);
        /* The timer case must see its timer before the rest of the body: wait for it (bounded by 10 s
         * only so a broken server cannot hang the suite). The others wait briefly for the first part,
         * which some of them never read (an answer from middleware, a suspension before the body). */
        const int waits = mode == IN_TIMER ? 2000 : 100;
        for (int i = 0; i < waits && T_LOAD(g_first) != (mode == IN_TIMER ? 2 : 1); i++) kl_test_sleep_ms(5);
        if (mode == IN_TIMER || mode == IN_COMPLETE) (void)kl_test_sockwrite(fd, p2, sizeof p2 - 1);
        while (got < sizeof in - 1 && kl_test_poll1(fd, 0, 2000) > 0) {
            long n = kl_test_sockread(fd, in + got, sizeof in - 1 - got);
            if (n <= 0) break;
            got += (size_t)n;
            in[got] = 0;
            if (strstr(in, "{\"a\":1}")) break;
        }
        kl_test_closesock(fd);
    }
    in[got] = 0;
    kl_http_server_stop(&g_srv);
    kl_internal_plat_thread_join(&tid);
    kl_thread_pool_free(g_pool);
    kl_http_server_free(&g_srv);
    g_answers = count_of(in, "HTTP/1.1 ");
    return strstr(in, "HTTP/1.1 200") && strstr(in, "{\"a\":1}");
}

UTEST(http_request_frame, accepted_in_every_frame) {
    for (int m = 0; m < IN_DONE_FN; m++) {
        int ok = run(m, 0, 0);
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
UTEST(http_request_frame, accepted_in_a_plain_streaming_handler) {
    EXPECT_EQ(1, run(IN_HANDLER, 1, 0));
    EXPECT_GT(g_depth, 0);
    EXPECT_EQ(0, g_rc);
}
/* A done_fn before its completion: no frame, and the op pending. Both writers refused, nothing
 * changed; the completion answers. Plaintext and TLS. */
UTEST(http_request_frame, done_fn_is_answered_by_its_completion) {
    for (int tls = 0; tls < 2; tls++) {
        EXPECT_EQ(1, run(IN_DONE_FN, 0, tls));
        EXPECT_EQ(1, g_answers);
        EXPECT_EQ(1, g_called);
        EXPECT_EQ(0, g_depth);
        EXPECT_EQ((int)KL_HTTP_CONN_SUSPENDED, g_state_before);
        EXPECT_EQ(-1, g_rc);
        EXPECT_EQ(-1, g_rc2);
        EXPECT_EQ(g_state_before, g_state_after);
        EXPECT_EQ(0, g_slot_changed);
    }
}
/* A done_fn after its completion runs in no frame: both writers refused, nothing changed; the
 * completion answered once. Plaintext and TLS. */
UTEST(http_request_frame, done_fn_after_complete_is_refused) {
    for (int tls = 0; tls < 2; tls++) {
        EXPECT_EQ(1, run(IN_DONE_AFTER, 0, tls));
        EXPECT_EQ(1, g_answers);
        EXPECT_EQ(1, g_called);
        EXPECT_LE(g_depth, 0);                 /* 0, or -1: the request names no connection */
        EXPECT_EQ(-1, g_rc);
        EXPECT_EQ(-1, g_rc2);
        EXPECT_EQ(g_state_before, g_state_after);
        EXPECT_EQ(0, g_slot_changed);
    }
}
/* A timer, the body half read: both writers refused, nothing changed; the rest is read and
 * on_complete answers, once. Plaintext and TLS. */
UTEST(http_request_frame, refused_outside_a_frame) {
    for (int tls = 0; tls < 2; tls++) {
        EXPECT_EQ(1, run(IN_TIMER, 0, tls));
        EXPECT_EQ(1, g_answers);
        EXPECT_EQ(1, g_called);
        EXPECT_EQ(0, g_depth);
        EXPECT_EQ(-1, g_rc);
        EXPECT_EQ(-1, g_rc2);
        EXPECT_EQ((int)KL_HTTP_CONN_READING_BODY, g_state_before);
        EXPECT_EQ((int)KL_HTTP_CONN_READING_BODY, g_state_after);
        EXPECT_EQ(0, g_slot_changed);
        EXPECT_EQ(1, g_completes);
        EXPECT_EQ(0, g_errors);
    }
}

/* ── Two connections, and the free ──────────────────────────────────────────────────────────────
 * Connection A (POST /p) parks on its half-sent body. Another connection's frames call the writers
 * on A's request: its handler (GET /x) and the on_resume of an op it suspended. Refused, and A is
 * as it was: the rest of its body is read and A is answered once. */
static KlHttpServer x_srv;
static const KlHttpRequest *x_reqA;
static KlHttpConn *x_connA;
static KlHttpConn x_slot_before;
static int x_rcA[4], x_stA[4], x_changedA[4], x_answeredB;
static KlAsyncOp x_op;
static KlAsyncToken x_tok;
static KlHttpBodyReader x_rd;
static int x_parked;                           /* atomic: A waits for the rest of its body */
static int x_suspended;                        /* atomic: B is suspended */
static int x_free_mode;                        /* the A side suspends; B's on_cancel calls the writers */

static void x_thread(void *a) { (void)a; (void)kl_http_server_run(&x_srv); }
static void x_writers(int at) {
    x_stA[at] = (int)x_connA->state;
    memcpy(&x_slot_before, x_connA, sizeof x_slot_before);
    x_rcA[at] = kl_http_request_send_response(x_reqA);
    x_rcA[at + 1] = kl_http_request_await_body(x_reqA);
    x_changedA[at] = memcmp(&x_slot_before, x_connA, sizeof x_slot_before) != 0;
}
static int x_data(KlHttpBodyReader *r, const char *d, size_t n) {
    (void)r; (void)d; (void)n;
    T_STORE(x_parked, 1);
    return 0;
}
static void x_complete(KlHttpBodyReader *r) {
    (void)r;
    kl_http_response_json(kl_http_conn_response(x_connA), 200, "{\"a\":1}", 7);
    (void)kl_http_request_send_response(x_reqA);
}
static void x_void(KlHttpBodyReader *r) { (void)r; }
static KlHttpBodyReader *x_factory(KlAllocator *a, const KlHttpRequest *req, void *ud) {
    (void)a; (void)ud;
    x_reqA = req;
    x_connA = kl_http_request_conn(req);
    x_rd = (KlHttpBodyReader){ .on_data = x_data, .on_complete = x_complete, .on_error = x_void,
                               .destroy = x_void };
    return &x_rd;
}
static void x_handler_a(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    (void)kl_http_request_await_body(req);
}
static void x_resume(KlAsyncOp *op, void *ud) {
    (void)ud;
    x_writers(2);                              /* B's on_resume: a frame of B, not of A */
    kl_http_response_json(kl_http_conn_response(op->conn), 200, "{\"b\":1}", 7);
    x_answeredB = 1;
}
static void x_cancel(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    x_writers(2);                              /* run by kl_http_server_free: no frame of A */
}
static void x_complete_timer(void *ud) { (void)ud; (void)kl_async_complete(&x_srv, x_tok); }
static void x_handler_b(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    if (!x_free_mode) x_writers(0);            /* B's handler: a frame of B, not of A */
    memset(&x_op, 0, sizeof x_op);
    x_op.on_resume = x_resume;
    x_op.on_cancel = x_cancel;
    (void)kl_async_suspend(&x_srv, kl_http_request_conn(req), &x_op, &x_tok);
    T_STORE(x_suspended, 1);
    if (!x_free_mode) (void)kl_timer_add(kl_http_server_event_ctx(&x_srv), 50, x_complete_timer, NULL);
}
static int x_read_answers(KlSocketHandle fd, const char *want) {
    char in[2048];
    size_t got = 0;
    while (got < sizeof in - 1 && kl_test_poll1(fd, 0, 1500) > 0) {
        long n = kl_test_sockread(fd, in + got, sizeof in - 1 - got);
        if (n <= 0) break;
        got += (size_t)n;
        in[got] = 0;
        if (strstr(in, want)) break;
    }
    in[got] = 0;
    int k = count_of(in, "HTTP/1.1 ");
    return strstr(in, want) ? k : -k - 1;
}
static int x_run(int free_mode, int *answersA, int *answersB) {
    static const char p1[] = "POST /p HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n4\r\nabcd\r\n";
    static const char p2[] = "0\r\n\r\n";
    static const char b[] = "GET /x HTTP/1.1\r\nHost: x\r\n\r\n";
    x_free_mode = free_mode;
    x_reqA = NULL; x_connA = NULL; x_answeredB = 0;
    for (int i = 0; i < 4; i++) x_rcA[i] = x_stA[i] = x_changedA[i] = -9;
    T_STORE(x_parked, 0);
    T_STORE(x_suspended, 0);
    *answersA = *answersB = 0;
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4,
                               .read_timeout_ms = 5000 };
    if (kl_http_server_init(&x_srv, &cfg) != 0) return -1;
    (void)kl_http_server_route_streaming_async(&x_srv, "POST", "/p", x_handler_a, NULL, x_factory);
    (void)kl_http_server_route(&x_srv, "GET", "/x", x_handler_b, NULL, NULL);
    KlPlatThread tid;
    if (kl_internal_plat_thread_create(&tid, x_thread, NULL) != 0) { kl_http_server_free(&x_srv); return -1; }
    for (int i = 0; i < 400 && kl_http_server_bound_port(&x_srv) <= 0; i++) kl_test_sleep_ms(5);
    KlSocketHandle fa = dial(&x_srv), fb = dial(&x_srv);
    if (kl_handle_valid(fa) && kl_handle_valid(fb)) {
        (void)kl_test_sockwrite(fa, p1, sizeof p1 - 1);
        for (int i = 0; i < 200 && !T_LOAD(x_parked); i++) kl_test_sleep_ms(5);
        (void)kl_test_sockwrite(fb, b, sizeof b - 1);
        if (!free_mode) {
            *answersB = x_read_answers(fb, "{\"b\":1}");
            (void)kl_test_sockwrite(fa, p2, sizeof p2 - 1);
            *answersA = x_read_answers(fa, "{\"a\":1}");
        } else {
            for (int i = 0; i < 2000 && !T_LOAD(x_suspended); i++) kl_test_sleep_ms(5);
            kl_test_sleep_ms(20);              /* B is suspended, A parked: then the free */
        }
    }
    kl_http_server_stop(&x_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&x_srv);               /* in free_mode: B's on_cancel calls the writers on A */
    if (kl_handle_valid(fa)) kl_test_closesock(fa);
    if (kl_handle_valid(fb)) kl_test_closesock(fb);
    return 0;
}

UTEST(http_request_frame, another_connections_frames_are_refused) {
    int a, b;
    ASSERT_EQ(0, x_run(0, &a, &b));
    EXPECT_EQ(-1, x_rcA[0]);                   /* send_response from B's handler */
    EXPECT_EQ(-1, x_rcA[1]);                   /* await_body from B's handler */
    EXPECT_EQ(-1, x_rcA[2]);                   /* send_response from B's on_resume */
    EXPECT_EQ(-1, x_rcA[3]);                   /* await_body from B's on_resume */
    EXPECT_EQ(0, x_changedA[0]);
    EXPECT_EQ(0, x_changedA[2]);
    EXPECT_EQ((int)KL_HTTP_CONN_READING_BODY, x_stA[0]);
    EXPECT_EQ(1, x_answeredB);
    EXPECT_EQ(1, b);                           /* B answered once */
    EXPECT_EQ(1, a);                           /* A answered once, from its own on_complete */
}

UTEST(http_request_frame, on_cancel_in_free_is_refused) {
    int a, b;
    ASSERT_EQ(0, x_run(1, &a, &b));            /* returning at all: the cancel pass ended */
    EXPECT_EQ(1, T_LOAD(x_suspended));
    EXPECT_EQ(-1, x_rcA[2]);
    EXPECT_EQ(-1, x_rcA[3]);
    EXPECT_EQ(0, x_changedA[2]);
    EXPECT_EQ((int)KL_HTTP_CONN_READING_BODY, x_stA[2]);
}

/* ── A streaming route: the answer going out, a released request, a pending op ─────────────────
 * GET /big answers with a large body from its handler; a timer calls both writers while it is
 * still going out (the client reads nothing yet). GET /stale answers and closes; a timer calls
 * them once the connection is released. GET /susp suspends and calls them from its own handler,
 * the op pending; a timer completes the op. Each: refused, the slot unchanged byte for byte, one
 * answer, and the large body received whole, byte for byte. Plaintext and TLS. */
enum { S_SENDING, S_STALE, S_SUSPENDED };
static KlHttpServer s_srv;
static const KlHttpRequest *s_req;
static KlHttpConn *s_slot;
static KlHttpConn s_slot_before;
static KlAsyncOp s_op;
static KlAsyncToken s_tok;
static int s_mode, s_rc, s_rc2, s_before, s_after, s_changed, s_calls, s_slot_state, s_completion;
static char *s_big;
#define S_BIG (16u * 1024u * 1024u)
static void s_thread(void *a) { (void)a; (void)kl_http_server_run(&s_srv); }
static void s_writers(void) {
    KlHttpConn *c = kl_http_request_conn(s_req);
    s_before = c ? (int)c->state : -1;
    s_slot_state = (int)s_slot->state;
    memcpy(&s_slot_before, s_slot, sizeof s_slot_before);
    s_rc2 = kl_http_request_await_body(s_req);
    s_rc = kl_http_request_send_response(s_req);
    s_changed = memcmp(&s_slot_before, s_slot, sizeof s_slot_before) != 0;
    s_after = c ? (int)c->state : -1;
    s_calls++;
}
static void s_timer(void *ud) { (void)ud; s_writers(); }
static void s_resume(KlAsyncOp *op, void *ud) {
    (void)ud;
    kl_http_response_json(kl_http_conn_response(op->conn), 200, "{\"s\":1}", 7);
}
static void s_complete_timer(void *ud) { (void)ud; (void)kl_async_complete(&s_srv, s_tok); }
static void s_handler(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    s_req = req;
    s_slot = kl_http_request_conn(req);
    if (s_mode == S_SENDING) {
        kl_http_response_status(res, 200);
        kl_http_response_body_borrow(res, s_big, S_BIG);
        (void)kl_timer_add(kl_http_server_event_ctx(&s_srv), 100, s_timer, NULL);
    } else if (s_mode == S_STALE) {
        kl_http_response_json(res, 200, "{\"s\":1}", 7);
        (void)kl_timer_add(kl_http_server_event_ctx(&s_srv), 300, s_timer, NULL);
    } else {
        memset(&s_op, 0, sizeof s_op);
        s_op.on_resume = s_resume;
        (void)kl_async_suspend(&s_srv, s_slot, &s_op, &s_tok);
        s_writers();                           /* a frame, but the op owns the request */
        (void)kl_timer_add(kl_http_server_event_ctx(&s_srv), 50, s_complete_timer, NULL);
    }
}
static KlHttpBodyReader *s_factory(KlAllocator *a, const KlHttpRequest *req, void *ud) {
    (void)a; (void)req; (void)ud;
    return NULL;                               /* no body is declared */
}
/* Returns the bytes received; *answers and *intact describe them. */
static size_t s_run(int mode, int tls, int *answers, int *intact) {
    static char in[S_BIG + 8192];
    size_t got = 0;
    s_mode = mode;
    s_req = NULL;
    s_slot = NULL;
    s_rc = s_rc2 = s_before = s_after = s_changed = s_slot_state = -9;
    s_calls = 0;
    *answers = *intact = 0;
    KlTlsConfig tc = { .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4,
                               .read_timeout_ms = 5000, .tls = tls ? &tc : NULL };
    if (kl_http_server_init(&s_srv, &cfg) != 0) return 0;
    s_completion = (kl_internal_event_caps(&s_srv.ev.loop) & KL_EVENT_CAP_COMPLETION) != 0;
    (void)kl_http_server_route_streaming_async(&s_srv, "GET", "/r", s_handler, NULL, s_factory);
    KlPlatThread tid;
    if (kl_internal_plat_thread_create(&tid, s_thread, NULL) != 0) { kl_http_server_free(&s_srv); return 0; }
    for (int i = 0; i < 400 && kl_http_server_bound_port(&s_srv) <= 0; i++) kl_test_sleep_ms(5);
    /* A small receive buffer: the answer cannot all be taken by the client's kernel. */
    KlSocketHandle fd = dial_rcvbuf(&s_srv, mode == S_SENDING ? 4096 : 0);
    if (kl_handle_valid(fd)) {
        static const char g[] = "GET /r HTTP/1.1\r\nHost: x\r\n\r\n";
        static const char gc[] = "GET /r HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        if (mode == S_STALE) (void)kl_test_sockwrite(fd, gc, sizeof gc - 1);
        else (void)kl_test_sockwrite(fd, g, sizeof g - 1);
        if (mode == S_SENDING) kl_test_sleep_ms(400);   /* not reading: the answer is still going out */
        const size_t want = mode == S_SENDING ? S_BIG : 7;
        while (got < sizeof in - 1 && kl_test_poll1(fd, 0, 2000) > 0) {
            long n = kl_test_sockread(fd, in + got, sizeof in - 1 - got);
            if (n <= 0) break;
            got += (size_t)n;
            in[got] = 0;
            const char *b = strstr(in, "\r\n\r\n");
            if (b && got - (size_t)(b + 4 - in) >= want) break;
        }
        if (mode == S_STALE) kl_test_sleep_ms(400);     /* the timer runs after the release */
        kl_test_closesock(fd);
    }
    in[got] = 0;
    kl_http_server_stop(&s_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&s_srv);
    *answers = count_of(in, "HTTP/1.1 ");
    const char *b = strstr(in, "\r\n\r\n");
    size_t at = b ? (size_t)(b + 4 - in) : got;
    if (mode == S_SENDING) *intact = got - at == S_BIG && memcmp(in + at, s_big, S_BIG) == 0;
    else *intact = got - at == 7 && memcmp(in + at, "{\"s\":1}", 7) == 0;
    return got;
}

UTEST(http_request_frame, writers_refused_while_the_answer_goes_out) {
    s_big = malloc(S_BIG);
    ASSERT_TRUE(s_big != NULL);
    for (size_t i = 0; i < S_BIG; i++) s_big[i] = (char)('a' + (i * 7u + i / 4093u) % 26u);
    for (int tls = 0; tls < 2; tls++) {
        int answers, intact;
        size_t got = s_run(S_SENDING, tls, &answers, &intact);
        EXPECT_EQ(1, s_calls);
#ifdef _WIN32
        /* Winsock may take the whole answer at once even with the peer not reading: the request is
         * then over before the timer (it names no connection). Otherwise it is still going out. */
        if (s_before == -1) EXPECT_NE((int)KL_HTTP_CONN_SENDING, s_slot_state);
        else EXPECT_EQ((int)KL_HTTP_CONN_SENDING, s_before);
#else
        EXPECT_EQ((int)KL_HTTP_CONN_SENDING, s_before);
#endif
        EXPECT_EQ(-1, s_rc2);                  /* await_body */
        EXPECT_EQ(-1, s_rc);                   /* send_response */
        EXPECT_EQ(s_before, s_after);
        EXPECT_EQ(0, s_changed);
        EXPECT_EQ(1, answers);
        EXPECT_GT(got, (size_t)S_BIG);         /* the whole answer, head included */
        EXPECT_EQ(1, intact);                  /* byte for byte */
        if (intact != 1) fprintf(stderr, "sending tls=%d completion=%d got=%zu\n", tls, s_completion, got);
    }
    free(s_big);
    s_big = NULL;
}
UTEST(http_request_frame, writers_refused_on_a_released_request) {
    for (int tls = 0; tls < 2; tls++) {
        int answers, intact;
        (void)s_run(S_STALE, tls, &answers, &intact);
        EXPECT_EQ(1, s_calls);
        EXPECT_EQ(-1, s_before);               /* the request names no connection */
        EXPECT_EQ(-1, s_rc2);
        EXPECT_EQ(-1, s_rc);
        EXPECT_EQ(0, s_changed);
        EXPECT_EQ(1, answers);
        EXPECT_EQ(1, intact);
    }
}
UTEST(http_request_frame, writers_refused_while_suspended_in_a_frame) {
    for (int tls = 0; tls < 2; tls++) {
        int answers, intact;
        (void)s_run(S_SUSPENDED, tls, &answers, &intact);
        EXPECT_EQ(1, s_calls);
        EXPECT_EQ((int)KL_HTTP_CONN_SUSPENDED, s_before);
        EXPECT_EQ(-1, s_rc2);
        EXPECT_EQ(-1, s_rc);
        EXPECT_EQ(s_before, s_after);
        EXPECT_EQ(0, s_changed);
        EXPECT_EQ(1, answers);                 /* the completion's answer */
        EXPECT_EQ(1, intact);
    }
}

UTEST_MAIN();
