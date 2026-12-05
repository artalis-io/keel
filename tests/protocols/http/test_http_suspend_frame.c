/*
 * test_http_suspend_frame.c: kl_async_suspend is accepted only inside a frame that drives the
 * connection it suspends (async.h, kl_async_suspend), the same authority the request writers need,
 * with one exception: kl_http_server_free's cancel pass.
 *
 * Accepted: the handler, a thread the handler hands its execution to while it waits, a body reader's
 * on_data (a later receive), on_complete and on_error (an asynchronous error answer), an op's
 * on_resume (a chain of suspensions), and an on_cancel run by kl_http_server_free's cancel pass on
 * another connection (cancelled by the same pass, exactly once).
 *
 * Refused (-1, nothing changed): a timer, a watcher, a thread pool's done_fn, an on_deadline, an
 * on_cancel outside the free, the handler of another connection, and a body reader's destroy run
 * once the free's cancel pass is over. A refused call leaves the op untouched and the connection as
 * it was: its body is read on and the request is answered as if the call had not been made.
 *
 * Every case runs the server on its own thread to its end and frees it before it asserts anything.
 */
#include "utest.h"
#include <keel/keel.h>
#include <keel/async.h>
#include <keel/timer.h>
#include <keel/clock.h>
#include <keel/thread_pool.h>
#include <keel/wakeup.h>
#include "net_compat.h"
#include "platform_thread.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

enum {
    M_NONE,
    /* refused */
    M_TIMER, M_WATCHER, M_DONE_FN, M_DEADLINE, M_CANCEL, M_FOREIGN, M_FREE_DESTROY,
    /* accepted */
    M_HANDLER, M_HANDOFF, M_CHAIN, M_ON_DATA, M_ON_COMPLETE, M_ON_ERROR, M_FREE,
    /* nested frames: Y's handler completes Z's op inline */
    M_NESTED_KEPT, M_NESTED_OWN
};

static KlHttpServer g_srv;
static KlPlatThread g_tid;
static KlThreadPool *g_pool;
static KlWakeup g_wk;
static int g_wk_open;
static int g_mode;

/* The streaming connection ("B") that waits for the rest of its body, and its op. */
static const KlHttpRequest *g_req_b;
static KlHttpConn *g_conn_b;
static KlAsyncOp g_op_b;
/* The plain connection ("A") whose handler, op or callbacks try to suspend B (or itself). */
static KlHttpConn *g_conn_a;
static const KlHttpRequest *g_req_a;
static KlAsyncOp g_op_a, g_op_a2;

/* Loop-thread results, read once the server thread is joined. */
static int g_rc, g_rc2, g_tried;
static int g_resumes, g_cancels_a, g_cancels_b, g_errors, g_completes, g_datas, g_destroys;
static size_t g_body;
static int g_in_free;
static int g_stats_suspended;   /* kl_http_server_stats right after a refused call */
static int g_state_kept;        /* the op a refused call was given is untouched */

static void server_thread_fn(void *arg) { kl_http_server_run((KlHttpServer *)arg); }

/* ---- a refused call changes nothing ---- */
static void note_refusal_kept(KlAsyncOp *op) {
    KlHttpServerStats st;
    kl_http_server_stats(&g_srv, &st);
    g_stats_suspended = st.async_suspended;
    g_state_kept = (op->conn == NULL && op->next == NULL && op->_terminal == 0);
}

/* Try to suspend B from outside its frames (or from wherever the case says). */
static void op_b_cancel(KlAsyncOp *op, void *ud) { (void)op; (void)ud; g_cancels_b++; }
static void op_b_resume(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    g_resumes++;
    KlHttpResponse *res = kl_http_conn_response(kl_http_request_conn(g_req_b));
    if (g_mode == M_ON_ERROR) {
        kl_http_response_json(res, 422, "\"async error answer\"", 20);
        return;
    }
    if (g_mode == M_ON_COMPLETE) {
        kl_http_response_json(res, 200, "\"resumed after body\"", 20);
        return;
    }
    /* M_ON_DATA: read on; on_complete answers. */
    kl_http_request_await_body(g_req_b);
    kl_http_request_resume_body(g_req_b);
}
static void complete_b_timer(void *ud) { (void)ud; kl_async_complete(&g_srv, &g_op_b); }

static int suspend_b(void) {
    memset(&g_op_b, 0, sizeof g_op_b);
    g_op_b.on_cancel = op_b_cancel;
    g_op_b.on_resume = op_b_resume;
    g_tried++;
    int rc = kl_async_suspend(&g_srv, g_conn_b, &g_op_b);
    if (rc != 0) note_refusal_kept(&g_op_b);
    return rc;
}

/* ---- B: a streaming-async route that parks on its body ---- */
static KlHttpBodyReader g_rd;
static int rd_on_data(KlHttpBodyReader *s, const char *d, size_t n) {
    (void)s; (void)d;
    g_datas++;
    g_body += n;
    if (g_mode == M_ON_DATA && g_datas == 1) {
        g_rc = suspend_b();
        if (g_rc == 0) (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 20, complete_b_timer, NULL);
    }
    return 0;
}
static void rd_on_complete(KlHttpBodyReader *s) {
    (void)s;
    g_completes++;
    if (g_mode == M_ON_COMPLETE) {
        g_rc = suspend_b();
        if (g_rc == 0) (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 20, complete_b_timer, NULL);
        return;
    }
    static char body[64];   /* the response borrows it until it is sent */
    int n = snprintf(body, sizeof body, "\"got=%u\"", (unsigned)g_body);
    kl_http_response_json(kl_http_conn_response(g_conn_b), 200, body, (size_t)n);
    kl_http_request_send_response(g_req_b);
}
static void rd_on_error(KlHttpBodyReader *s) {
    (void)s;
    g_errors++;
    if (g_mode == M_ON_ERROR && g_errors == 1) {
        g_rc = suspend_b();
        if (g_rc == 0) (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 20, complete_b_timer, NULL);
    }
}
static void rd_destroy(KlHttpBodyReader *s) {
    (void)s;
    g_destroys++;
    if (g_mode == M_FREE_DESTROY && g_in_free) g_rc = suspend_b();
}
static KlHttpBodyReader *make_reader(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    (void)alloc; (void)ud;
    g_req_b = req;
    g_conn_b = kl_http_request_conn(req);
    g_rd = (KlHttpBodyReader){ .on_data = rd_on_data, .on_complete = rd_on_complete,
                               .on_error = rd_on_error, .destroy = rd_destroy };
    return &g_rd;
}

/* Callers outside every frame of B. */
static void timer_try(void *ud) { (void)ud; g_rc = suspend_b(); }
static void watcher_try(KlSocketHandle fd, KlEventMask ready, void *ud) {
    (void)ready; (void)ud;
    kl_wakeup_drain(&g_wk);
    kl_watcher_del(kl_http_server_event_ctx(&g_srv), fd);
    g_rc = suspend_b();
}
static void work_fn(void *ud) { (void)ud; kl_test_sleep_ms(20); }
static void done_try(void *ud) { (void)ud; g_rc = suspend_b(); }

static void handle_b(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    KlEventCtx *ev = kl_http_server_event_ctx(&g_srv);
    if (g_mode == M_TIMER) (void)kl_timer_add(ev, 30, timer_try, NULL);
    if (g_mode == M_WATCHER && g_wk_open)
        (void)kl_watcher_add(ev, g_wk.rd, KL_EVENT_READ, watcher_try, NULL);
    if (g_mode == M_DONE_FN) {
        KlWorkItem it = { .work_fn = work_fn, .done_fn = done_try, .user_data = NULL };
        (void)kl_thread_pool_submit(g_pool, &it);
    }
    kl_http_request_await_body(req);
}

/* ---- A: a plain GET route ---- */
static void op_a_resume(KlAsyncOp *op, void *ud);
static void op_a_cancel(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    g_cancels_a++;
    /* M_CANCEL: outside the free, refused. M_FREE: in the free's cancel pass, accepted. */
    if (g_mode == M_CANCEL || g_mode == M_FREE) g_rc = suspend_b();
}
static void op_a_deadline(KlAsyncOp *op, void *ud) {
    (void)ud;
    g_rc = suspend_b();
    kl_async_complete(&g_srv, op);
}
static void complete_a_timer(void *ud) { kl_async_complete(&g_srv, (KlAsyncOp *)ud); }
static void cancel_a_timer(void *ud) { kl_async_cancel(&g_srv, (KlAsyncOp *)ud); }
static void wake_timer(void *ud) { (void)ud; }

static void op_a_resume(KlAsyncOp *op, void *ud) {
    (void)ud;
    g_resumes++;
    if (g_mode == M_CHAIN && op == &g_op_a) {
        memset(&g_op_a2, 0, sizeof g_op_a2);
        g_op_a2.on_resume = op_a_resume;
        g_op_a2.on_cancel = op_a_cancel;
        g_rc2 = kl_async_suspend(&g_srv, g_conn_a, &g_op_a2);
        if (g_rc2 == 0) {
            (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 20, complete_a_timer, &g_op_a2);
            return;
        }
    }
    kl_http_response_json(kl_http_conn_response(g_conn_a), 200, "\"a resumed\"", 11);
}

static void suspend_a(uint64_t deadline_ms) {
    memset(&g_op_a, 0, sizeof g_op_a);
    g_op_a.on_resume = op_a_resume;
    g_op_a.on_cancel = op_a_cancel;
    g_op_a.on_deadline = op_a_deadline;
    g_op_a.deadline_ms = deadline_ms;
    g_rc = kl_async_suspend(&g_srv, g_conn_a, &g_op_a);
}

static void handoff_thread(void *arg) { (void)arg; suspend_a(0); }

static void handle_a(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    KlEventCtx *ev = kl_http_server_event_ctx(&g_srv);
    g_req_a = req;
    g_conn_a = kl_http_request_conn(req);
    switch (g_mode) {
    case M_FOREIGN:   /* the handler of A is no frame of B */
        g_rc = suspend_b();
        kl_http_response_json(res, 200, "\"a\"", 3);
        return;
    case M_DEADLINE:
        suspend_a(kl_monotonic_ms() + 30);
        g_rc2 = g_rc;
        g_rc = 99;
        (void)kl_timer_add(ev, 40, wake_timer, NULL);   /* wake the loop: the deadline sweep runs */
        return;
    case M_CANCEL:
        suspend_a(0);
        g_rc2 = g_rc;
        g_rc = 99;
        (void)kl_timer_add(ev, 30, cancel_a_timer, &g_op_a);
        return;
    case M_FREE:
        suspend_a(0);   /* left pending: the free cancels it */
        g_rc2 = g_rc;
        g_rc = 99;
        return;
    case M_HANDOFF: {
        KlPlatThread t;   /* the handler waits for a thread that suspends its connection */
        kl_plat_thread_create(&t, handoff_thread, NULL);
        kl_plat_thread_join(&t);
        if (g_rc == 0) (void)kl_timer_add(ev, 20, complete_a_timer, &g_op_a);
        return;
    }
    case M_HANDLER:
    case M_CHAIN:
        suspend_a(0);
        if (g_rc == 0) (void)kl_timer_add(ev, 20, complete_a_timer, &g_op_a);
        return;
    default:
        kl_http_response_json(res, 200, "\"a\"", 3);
        return;
    }
}

/* ---- nested frames: a kept pointer (X's), its slot now serving Y; Y's handler completes Z's op ---- */
static KlAsyncOp g_op_z, g_op_z2, g_op_k;
static KlHttpConn *g_kept, *g_conn_y, *g_conn_z;
static int g_rc_nested = 99, g_kept_resumed;
static void op_k_resume(KlAsyncOp *op, void *ud) {
    (void)ud; g_kept_resumed++;
    kl_http_response_json(kl_http_conn_response(op->conn), 200, "\"for-X\"", 7);
}
static void complete_k_timer(void *ud) { (void)ud; kl_async_complete(&g_srv, &g_op_k); }
static void op_z2_resume(KlAsyncOp *op, void *ud) {
    (void)ud; g_resumes++;
    kl_http_response_json(kl_http_conn_response(op->conn), 200, "\"for-Z-late\"", 12);
}
static void complete_z2_timer(void *ud) { (void)ud; kl_async_complete(&g_srv, &g_op_z2); }
static void op_z_resume(KlAsyncOp *op, void *ud) {
    (void)ud; g_resumes++;
    if (g_mode == M_NESTED_KEPT) {            /* inside Y's handler: X's kept pointer names Y's slot */
        memset(&g_op_k, 0, sizeof g_op_k);
        g_op_k.on_resume = op_k_resume;
        g_tried++;
        g_rc_nested = kl_async_suspend(&g_srv, g_kept, &g_op_k);
        if (g_rc_nested == 0) (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 20, complete_k_timer, NULL);
        kl_http_response_json(kl_http_conn_response(op->conn), 200, "\"for-Z\"", 7);
    } else {                                  /* its own connection, nested in Y's handler: accepted */
        memset(&g_op_z2, 0, sizeof g_op_z2);
        g_op_z2.on_resume = op_z2_resume;
        g_rc_nested = kl_async_suspend(&g_srv, op->conn, &g_op_z2);
        if (g_rc_nested == 0) (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 20, complete_z2_timer, NULL);
    }
}
static void handle_z(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    g_conn_z = kl_http_request_conn(req);
    memset(&g_op_z, 0, sizeof g_op_z);
    g_op_z.on_resume = op_z_resume;
    (void)kl_async_suspend(&g_srv, g_conn_z, &g_op_z);
}
static void handle_x(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    g_kept = kl_http_request_conn(req);       /* kept past its request */
    kl_http_response_json(res, 200, "\"x-answer\"", 10);
}
static void handle_y(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    g_conn_y = kl_http_request_conn(req);
    kl_http_response_json(res, 200, "\"y-answer\"", 10);
    kl_async_complete(&g_srv, &g_op_z);       /* complete another connection's op inline */
}

/* ---- harness ---- */
static int server_start(int mode) {
    g_mode = mode;
    g_rc = g_rc2 = 99;
    g_tried = g_resumes = g_cancels_a = g_cancels_b = g_errors = g_completes = g_datas = g_destroys = 0;
    g_body = 0;
    g_in_free = 0;
    g_stats_suspended = -1;
    g_state_kept = -1;
    g_conn_a = g_conn_b = NULL;
    g_req_a = g_req_b = NULL;
    g_pool = NULL;
    g_wk_open = 0;
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4,
                               .read_timeout_ms = 3000, .body_timeout_ms = 3000 };
    if (kl_http_server_init(&g_srv, &cfg) < 0) return -1;
    kl_http_server_route_streaming_async(&g_srv, "POST", "/b", handle_b, NULL, make_reader);
    kl_http_server_route(&g_srv, "GET", "/a", handle_a, NULL, NULL);
    kl_http_server_route(&g_srv, "GET", "/z", handle_z, NULL, NULL);
    kl_http_server_route(&g_srv, "GET", "/x", handle_x, NULL, NULL);
    kl_http_server_route(&g_srv, "GET", "/y", handle_y, NULL, NULL);
    if (mode == M_DONE_FN) {
        KlThreadPoolConfig pc = { .num_workers = 1 };
        g_pool = kl_thread_pool_create(kl_http_server_event_ctx(&g_srv), &pc);
        if (!g_pool) return -1;
    }
    if (mode == M_WATCHER) g_wk_open = (kl_wakeup_open(&g_wk) == 0);
    kl_plat_thread_create(&g_tid, server_thread_fn, &g_srv);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&g_srv) == 0; i++) kl_test_sleep_ms(10);
    return kl_http_server_bound_port(&g_srv);
}

static void server_end(void) {
    kl_http_server_stop(&g_srv);
    kl_plat_thread_join(&g_tid);
    if (g_pool) { kl_thread_pool_free(g_pool); g_pool = NULL; }
    g_in_free = 1;
    kl_http_server_free(&g_srv);
    g_in_free = 0;
    if (g_wk_open) { kl_wakeup_close(&g_wk); g_wk_open = 0; }
}

static KlSocketHandle connect_port(int port) {
    KlSocketHandle fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) { kl_test_closesock(fd); return KL_INVALID_SOCKET; }
    return fd;
}

static int send_all(KlSocketHandle fd, const char *p) {
    size_t n = strlen(p);
    while (n > 0) {
        long w = kl_test_sockwrite(fd, p, n);
        if (w <= 0) return -1;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

/* Read until `want` appears, the peer closes, or `ms` pass. 1 if `want` was seen. */
static int read_until(KlSocketHandle fd, const char *want, int ms, char *out, size_t cap) {
    size_t got = 0;
    out[0] = '\0';
    kl_test_set_rcvtimeo(fd, 50);
    for (int waited = 0; waited < ms; waited += 50) {
        char buf[512];
        long r = kl_test_sockread(fd, buf, sizeof buf);
        if (r == 0) break;
        if (r > 0) {
            size_t take = (size_t)r;
            if (take > cap - 1 - got) take = cap - 1 - got;
            memcpy(out + got, buf, take);
            got += take;
            out[got] = '\0';
            if (strstr(out, want)) return 1;
        }
    }
    return strstr(out, want) != NULL;
}

#define B_HEAD "POST /b HTTP/1.1\r\nHost: x\r\nContent-Length: 10\r\n\r\n"
#define B_HEAD_CHUNKED "POST /b HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n"
#define A_REQ  "GET /a HTTP/1.1\r\nHost: x\r\n\r\n"

/* B parks with half its body; `between` runs while it waits; then the rest comes and the reader's
 * on_complete answers. Returns 1 if B got its answer for the whole body. */
static int b_round(int port, void (*between)(int port)) {
    KlSocketHandle b = connect_port(port);
    if (b == KL_INVALID_SOCKET) return 0;
    char head[256];
    snprintf(head, sizeof head, "%s%s", B_HEAD, "01234");
    (void)send_all(b, head);
    kl_test_sleep_ms(60);
    if (between) between(port);
    kl_test_sleep_ms(120);
    (void)send_all(b, "56789");
    char resp[1024];
    int ok = read_until(b, "got=10", 2000, resp, sizeof resp);
    kl_test_closesock(b);
    return ok;
}

static char g_resp_a[1024];
static int g_a_ok;
static void a_request(int port) {
    KlSocketHandle a = connect_port(port);
    if (a == KL_INVALID_SOCKET) return;
    (void)send_all(a, A_REQ);
    g_a_ok = read_until(a, "\r\n\r\n", 1500, g_resp_a, sizeof g_resp_a);
    kl_test_closesock(a);
}
static void signal_watcher(int port) { (void)port; if (g_wk_open) kl_wakeup_signal(&g_wk); }

#define EXPECT_REFUSED_UNCHANGED()               \
    do {                                         \
        EXPECT_EQ(1, g_tried);                   \
        EXPECT_EQ(-1, g_rc);                     \
        EXPECT_EQ(1, g_state_kept);              \
        EXPECT_EQ(0, g_cancels_b);               \
    } while (0)

/* ===== refused outside every frame of the connection ===== */

UTEST(suspend_frame, a_timer_is_refused_and_the_body_is_read_on) {
    int port = server_start(M_TIMER);
    ASSERT_GT(port, 0);
    int ok = b_round(port, NULL);
    server_end();
    EXPECT_TRUE(ok);
    EXPECT_REFUSED_UNCHANGED();
    EXPECT_EQ(0, g_stats_suspended);
    EXPECT_EQ(1, g_completes);
    EXPECT_EQ((size_t)10, g_body);
}

UTEST(suspend_frame, a_watcher_is_refused_and_the_body_is_read_on) {
    int port = server_start(M_WATCHER);
    ASSERT_GT(port, 0);
    ASSERT_TRUE(g_wk_open);
    int ok = b_round(port, signal_watcher);
    server_end();
    EXPECT_TRUE(ok);
    EXPECT_REFUSED_UNCHANGED();
    EXPECT_EQ(0, g_stats_suspended);
    EXPECT_EQ(1, g_completes);
}

UTEST(suspend_frame, a_done_fn_is_refused_and_the_body_is_read_on) {
    int port = server_start(M_DONE_FN);
    ASSERT_GT(port, 0);
    int ok = b_round(port, NULL);
    server_end();
    EXPECT_TRUE(ok);
    EXPECT_REFUSED_UNCHANGED();
    EXPECT_EQ(0, g_stats_suspended);
    EXPECT_EQ(1, g_completes);
}

/* A's op's on_deadline is no frame of B. A's own suspension (from its handler) was accepted. */
UTEST(suspend_frame, an_on_deadline_cannot_suspend_another_connection) {
    int port = server_start(M_DEADLINE);
    ASSERT_GT(port, 0);
    g_a_ok = 0;
    int ok = b_round(port, a_request);
    server_end();
    EXPECT_TRUE(ok);
    EXPECT_EQ(0, g_rc2);
    EXPECT_REFUSED_UNCHANGED();
    EXPECT_EQ(1, g_stats_suspended);       /* A only, still suspended inside its on_deadline */
    EXPECT_EQ(1, g_resumes);
    EXPECT_TRUE(g_a_ok);
    EXPECT_TRUE(strstr(g_resp_a, " 200 ") != NULL);
}

/* An on_cancel run by a timer's kl_async_cancel (not the free) is no frame of B. */
UTEST(suspend_frame, an_on_cancel_outside_the_free_cannot_suspend) {
    int port = server_start(M_CANCEL);
    ASSERT_GT(port, 0);
    int ok = b_round(port, a_request);
    server_end();
    EXPECT_TRUE(ok);
    EXPECT_EQ(0, g_rc2);
    EXPECT_EQ(1, g_cancels_a);
    EXPECT_REFUSED_UNCHANGED();
    EXPECT_EQ(0, g_stats_suspended);
}

/* The handler of A drives A, not B. */
UTEST(suspend_frame, a_handler_cannot_suspend_another_connection) {
    int port = server_start(M_FOREIGN);
    ASSERT_GT(port, 0);
    g_a_ok = 0;
    int ok = b_round(port, a_request);
    server_end();
    EXPECT_TRUE(ok);
    EXPECT_REFUSED_UNCHANGED();
    EXPECT_EQ(0, g_stats_suspended);
    EXPECT_TRUE(g_a_ok);
    EXPECT_TRUE(strstr(g_resp_a, " 200 ") != NULL);
}

/* Once the free's cancel pass is over, its teardown (a body reader's destroy) may not suspend. */
UTEST(suspend_frame, the_frees_teardown_after_the_cancel_pass_cannot_suspend) {
    int port = server_start(M_FREE_DESTROY);
    ASSERT_GT(port, 0);
    KlSocketHandle b = connect_port(port);
    ASSERT_TRUE(b != KL_INVALID_SOCKET);
    char head[256];
    snprintf(head, sizeof head, "%s%s", B_HEAD, "01234");
    (void)send_all(b, head);
    kl_test_sleep_ms(100);
    server_end();                     /* B still waits for its body */
    kl_test_closesock(b);
    EXPECT_EQ(1, g_destroys);
    EXPECT_REFUSED_UNCHANGED();
}

/* ===== accepted inside a frame that drives the connection ===== */

UTEST(suspend_frame, the_handler_may_suspend) {
    int port = server_start(M_HANDLER);
    ASSERT_GT(port, 0);
    g_a_ok = 0;
    a_request(port);
    server_end();
    EXPECT_EQ(0, g_rc);
    EXPECT_EQ(1, g_resumes);
    EXPECT_TRUE(g_a_ok);
    EXPECT_TRUE(strstr(g_resp_a, " 200 ") != NULL);
}

/* A thread the handler hands its execution to, while it waits for it, is inside the handler's frame. */
UTEST(suspend_frame, a_thread_the_handler_waits_for_may_suspend) {
    int port = server_start(M_HANDOFF);
    ASSERT_GT(port, 0);
    g_a_ok = 0;
    a_request(port);
    server_end();
    EXPECT_EQ(0, g_rc);
    EXPECT_EQ(1, g_resumes);
    EXPECT_TRUE(g_a_ok);
    EXPECT_TRUE(strstr(g_resp_a, " 200 ") != NULL);
}

/* An op's on_resume drives its connection: it may suspend it again. */
UTEST(suspend_frame, an_on_resume_may_suspend_again) {
    int port = server_start(M_CHAIN);
    ASSERT_GT(port, 0);
    g_a_ok = 0;
    a_request(port);
    server_end();
    EXPECT_EQ(0, g_rc);
    EXPECT_EQ(0, g_rc2);
    EXPECT_EQ(2, g_resumes);
    EXPECT_EQ(0, g_cancels_a);
    EXPECT_TRUE(g_a_ok);
    EXPECT_TRUE(strstr(g_resp_a, " 200 ") != NULL);
}

/* A streaming route's on_data for a later receive may suspend; the resume reads on. */
UTEST(suspend_frame, on_data_may_suspend) {
    int port = server_start(M_ON_DATA);
    ASSERT_GT(port, 0);
    KlSocketHandle b = connect_port(port);
    ASSERT_TRUE(b != KL_INVALID_SOCKET);
    (void)send_all(b, B_HEAD);
    kl_test_sleep_ms(60);
    (void)send_all(b, "01234");
    kl_test_sleep_ms(150);
    (void)send_all(b, "56789");
    char resp[1024];
    int ok = read_until(b, "got=10", 2000, resp, sizeof resp);
    kl_test_closesock(b);
    server_end();
    EXPECT_EQ(0, g_rc);
    EXPECT_EQ(1, g_resumes);
    EXPECT_EQ(0, g_cancels_b);
    EXPECT_TRUE(ok);
}

/* on_complete may suspend; the resume answers. */
UTEST(suspend_frame, on_complete_may_suspend) {
    int port = server_start(M_ON_COMPLETE);
    ASSERT_GT(port, 0);
    KlSocketHandle b = connect_port(port);
    ASSERT_TRUE(b != KL_INVALID_SOCKET);
    (void)send_all(b, B_HEAD);
    kl_test_sleep_ms(60);
    (void)send_all(b, "0123456789");
    char resp[1024];
    int ok = read_until(b, "resumed after body", 2000, resp, sizeof resp);
    kl_test_closesock(b);
    server_end();
    EXPECT_EQ(0, g_rc);
    EXPECT_EQ(1, g_completes);
    EXPECT_EQ(1, g_resumes);
    EXPECT_EQ(0, g_cancels_b);
    EXPECT_TRUE(ok);
}

/* An asynchronous error answer: the reader's on_error (a framing error in a later read) suspends,
 * and the resume answers with a status of its own. */
UTEST(suspend_frame, on_error_may_suspend_to_answer_later) {
    int port = server_start(M_ON_ERROR);
    ASSERT_GT(port, 0);
    KlSocketHandle b = connect_port(port);
    ASSERT_TRUE(b != KL_INVALID_SOCKET);
    (void)send_all(b, B_HEAD_CHUNKED);
    kl_test_sleep_ms(60);
    (void)send_all(b, "5\r\n01234\r\nzz\r\n");
    char resp[1024];
    int ok = read_until(b, "async error answer", 2000, resp, sizeof resp);
    kl_test_closesock(b);
    server_end();
    EXPECT_EQ(1, g_errors);
    EXPECT_EQ(0, g_rc);
    EXPECT_EQ(1, g_resumes);
    EXPECT_EQ(0, g_cancels_b);
    EXPECT_TRUE(ok);
    EXPECT_TRUE(strstr(resp, " 422 ") != NULL);
}

/* kl_http_server_free's cancel pass: an on_cancel it runs may suspend another connection that is
 * handling a request, and the same pass cancels that suspension, once. */
UTEST(suspend_frame, the_frees_on_cancel_may_suspend_another_connection) {
    int port = server_start(M_FREE);
    ASSERT_GT(port, 0);
    KlSocketHandle b = connect_port(port);
    ASSERT_TRUE(b != KL_INVALID_SOCKET);
    char head[256];
    snprintf(head, sizeof head, "%s%s", B_HEAD, "01234");
    (void)send_all(b, head);
    kl_test_sleep_ms(60);
    KlSocketHandle a = connect_port(port);
    ASSERT_TRUE(a != KL_INVALID_SOCKET);
    (void)send_all(a, A_REQ);
    kl_test_sleep_ms(100);
    server_end();
    kl_test_closesock(a);
    kl_test_closesock(b);
    EXPECT_EQ(0, g_rc2);        /* A suspended by its handler */
    EXPECT_EQ(1, g_cancels_a);  /* the free cancelled A ... */
    EXPECT_EQ(1, g_tried);
    EXPECT_EQ(0, g_rc);         /* ... whose on_cancel suspended B, accepted ... */
    EXPECT_EQ(1, g_cancels_b);  /* ... and the same pass cancelled B, once */
    EXPECT_EQ(0, g_resumes);
}

/* ===== nested frames: the innermost frame decides ===== */

static int count_in(const char *hay, const char *needle) {
    int n = 0;
    for (const char *p = hay; (p = strstr(p, needle)) != NULL; p += strlen(needle)) n++;
    return n;
}
/* Z waits on an op; X is answered and leaves, its pointer kept; Y is served from X's slot, and Y's
 * handler completes Z's op inline, so Z's on_resume runs on top of Y's handler. */
static void nested_round(int port, char *ry, size_t cy, char *rz, size_t cz) {
    KlSocketHandle z = connect_port(port);
    (void)send_all(z, "GET /z HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
    kl_test_sleep_ms(50);
    KlSocketHandle x = connect_port(port);
    char rx[1024];
    (void)send_all(x, "GET /x HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
    (void)read_until(x, "x-answer", 1000, rx, sizeof rx);
    kl_test_closesock(x);
    kl_test_sleep_ms(80);
    KlSocketHandle y = connect_port(port);
    (void)send_all(y, "GET /y HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
    (void)read_until(y, "\x01", 400, ry, cy);    /* all it gets */
    (void)read_until(z, "\x01", 400, rz, cz);
    kl_test_closesock(y);
    kl_test_closesock(z);
}

/* Z's on_resume, nested in Y's handler, suspends X's kept pointer, which names Y's slot: the innermost
 * frame is Z's, not Y's, so it is refused; Y gets its own answer only. */
UTEST(suspend_frame, a_frame_nested_on_another_connections_frame_cannot_suspend_it) {
    int port = server_start(M_NESTED_KEPT);
    ASSERT_GT(port, 0);
    g_kept = g_conn_y = NULL; g_rc_nested = 99; g_kept_resumed = 0;
    char ry[2048], rz[2048];
    nested_round(port, ry, sizeof ry, rz, sizeof rz);
    server_end();
    EXPECT_TRUE(g_kept == g_conn_y);          /* the slot was reused: the scenario holds */
    EXPECT_EQ(-1, g_rc_nested);
    EXPECT_EQ(0, g_kept_resumed);
    EXPECT_EQ(1, count_in(ry, "HTTP/1.1 "));
    EXPECT_EQ(1, count_in(ry, "y-answer"));
    EXPECT_EQ(0, count_in(ry, "for-X"));
    EXPECT_EQ(1, count_in(rz, "for-Z"));
}

/* The same nesting, where Z's on_resume suspends its own connection again: accepted (the innermost
 * frame is Z's), and Z is answered by the later resume. */
UTEST(suspend_frame, an_on_resume_nested_on_another_connections_frame_may_suspend_its_own) {
    int port = server_start(M_NESTED_OWN);
    ASSERT_GT(port, 0);
    g_rc_nested = 99;
    char ry[2048], rz[2048];
    nested_round(port, ry, sizeof ry, rz, sizeof rz);
    server_end();
    EXPECT_EQ(0, g_rc_nested);
    EXPECT_EQ(2, g_resumes);
    EXPECT_EQ(1, count_in(ry, "y-answer"));
    EXPECT_EQ(1, count_in(rz, "for-Z-late"));
}

UTEST_MAIN()
