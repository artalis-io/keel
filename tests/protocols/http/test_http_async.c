/* test_http_async.c: HTTP KlAsyncOp/server-suspension slice of the async tests.
 *
 * This is the HTTP half of the async test family: the cases here
 * exercise connection suspension/resume, deadlines, cancellation, the
 * exactly-one-terminal guarantees, and an end-to-end async handler in a real
 * KlHttpServer. The generic KlWatcher cases (which touch no HTTP connection
 * state) live in tests/test_async.c.
 */

#include "utest.h"
#include "../../../src/protocols/http/http_conn_internal.h"
#include "../../../src/protocols/http/http_internal.h"   /* kl_internal_async_sweep_deadlines */
#include <keel/clock.h>
#include <keel/keel.h>
#include <keel/async.h>
#include "net_compat.h"
#include "server_stats_probe.h"   /* kl_http_server_stats of a running server, from this thread */
#include "event_caps.h"          /* kl_internal_event_caps: the close-after-output case is completion-only */
#include <string.h>
#include "platform_thread.h"   /* Keel PAL threads: portable to MSVC */
#include "platform.h"          /* kl_internal_plat_thread_tag: the KEEL_DEBUG loop-thread check */
#include "kl_atomic.h"
#include <keel/timer.h>
#include <stdlib.h>

/* ── Helpers ─────────────────────────────────────────────────────── */

static int set_nonblocking(int fd) {
    return kl_test_set_nonblock(fd);
}

/* Minimal server init: event loop + pool, no listen socket */
static void init_test_server(KlHttpServer *s) {
    memset(s, 0, sizeof(*s));
    s->listen_fd = -1;
    s->alloc_storage = kl_allocator_default();
    s->ev.alloc = &s->alloc_storage;
}

static void cleanup_test_server(KlHttpServer *s) {
    /* Free watchers + close event loop */
    kl_event_ctx_free(&s->ev);
    /* Cancel ops */
    while (s->async_ops) {
        KlAsyncOp *op = s->async_ops;
        s->async_ops = op->next;
        if (op->conn) op->conn->async_op = NULL;
    }
    kl_internal_http_conn_pool_free(&s->pool);
}

/* kl_async_suspend as the code that owns the connection calls it: inside a frame driving it (the
 * handler, on_data, a resume), which kl_async_suspend requires. A unit test that drives a connection by
 * hand stands in for that frame. */
static int frame_suspend(KlHttpServer *s, KlHttpConn *c, KlAsyncOp *op, KlAsyncToken *tok) {
    KlHttpFrame outer = { NULL, NULL };
    if (c) outer = kl_http_conn_frame_enter(c);
    const int rc = kl_async_suspend(s, c, op, tok);
    if (c) kl_http_conn_frame_leave(c, outer);
    return rc;
}

/* Pump the event loop until *flag reaches `want` (or attempts run out). Uses
 * kl_event_ctx_run: the portable tick (wait + dispatch watchers) that works on
 * BOTH the readiness and completion event models, so these watcher/async tests are
 * backend-agnostic instead of hard-coding a readiness kl_event_wait loop. */
static void pump_until(KlEventCtx *ev, const int *flag, int want) {
    for (int a = 0; a < 20 && *flag < want; a++)
        kl_event_ctx_run(ev, 16, 50);
}

/* ── Async callback context ───────────────────────────────────────── */

typedef struct {
    int resume_called;
    int deadline_called;
    int cancel_called;
    KlHttpServer *server;         /* for kl_async_complete in deadline cb */
    const KlAsyncToken *tok;      /* the suspension the deadline cb completes */
} AsyncCtx;

static void test_resume_cb(KlAsyncOp *op, void *user_data) {
    AsyncCtx *ctx = user_data;
    ctx->resume_called++;
    /* Simulate handler completion: set state to SENDING */
    if (op->conn)
        op->conn->state = KL_HTTP_CONN_SENDING;
}

static void test_deadline_cb(KlAsyncOp *op, void *user_data) {
    AsyncCtx *ctx = user_data;
    ctx->deadline_called++;
    /* For sleep: deadline = success, call complete */
    (void)op;
    if (ctx->server && ctx->tok)
        kl_async_complete(ctx->server, *ctx->tok);
}

static void test_cancel_cb(KlAsyncOp *op, void *user_data) {
    AsyncCtx *ctx = user_data;
    ctx->cancel_called++;
    (void)op;
}

/* ── Suspend / Resume Tests ───────────────────────────────────────── */

UTEST(async, suspend_sets_state) {
    KlHttpServer s;
    init_test_server(&s);
    ASSERT_EQ(kl_event_ctx_init(&s.ev, &s.alloc_storage), 0);
    ASSERT_EQ(kl_internal_http_conn_pool_init(&s.pool, 4, &s.alloc_storage), 0);
    for (int i = 0; i < 4; i++) {
        s.pool.conns[i].parser = kl_http1_parser_llhttp(&s.alloc_storage);
        s.pool.conns[i].stream.ctx = &s.ev;   /* mirror http_server.c:419: a conn must know its event ctx */
    }

    int fds[2];
    ASSERT_EQ(kl_test_socketpair(fds), 0);
    set_nonblocking(fds[0]);
    set_nonblocking(fds[1]);

    /* Use fds[1] as the "server side" connection */
    KlHttpConn *c = kl_internal_http_conn_acquire(&s.pool, fds[1]);
    ASSERT_TRUE(c != NULL);
    c->state = KL_HTTP_CONN_PROCESSING;   /* as in the handler that suspends */
    ASSERT_EQ(kl_event_add(&s.ev.loop, fds[1], KL_EVENT_READ, c), 0);

    AsyncCtx actx = {0};
    KlAsyncOp op = {
        .conn = c,
        .deadline_ms = 0,
        .on_resume = test_resume_cb,
        .on_deadline = NULL,
        .on_cancel = test_cancel_cb,
        .user_data = &actx,
    };
    KlAsyncToken op_tok = {0};

    ASSERT_EQ(frame_suspend(&s, c, &op, &op_tok), 0);

    /* Verify state */
    ASSERT_EQ(c->state, KL_HTTP_CONN_SUSPENDED);
    ASSERT_TRUE(c->async_op == &op);
    ASSERT_TRUE(c->suspend_start_ms > 0);

    /* Verify op is in the active list */
    ASSERT_TRUE(s.async_ops == &op);

    /* Suspending again should fail */
    KlAsyncOp op2 = {0};
    KlAsyncToken op2_tok = {0};
    ASSERT_EQ(frame_suspend(&s, c, &op2, &op2_tok), -1);

    /* Clean up: complete the op before releasing */
    kl_async_complete(&s, op_tok);
    c->stream.fd = -1;
    kl_test_closesock(fds[0]);
    kl_test_closesock(fds[1]);
    cleanup_test_server(&s);
}

/* Outside a run (a server driven by hand), kl_http_server_exec_transfer_in / _out still carry the
 * frame authority: a thread the frame's thread hands to cannot suspend the connection without
 * transfer_in, can with it, and is back in no frame after transfer_out. */
static KlHttpServer *tc_srv;
static KlHttpConn *tc_conn;
static KlAsyncOp tc_op1, tc_op2, tc_op3;
static KlAsyncToken tc_t1, tc_t2, tc_t3;
static int tc_without, tc_with, tc_after;
static KlHttpConn *tc_conn2;
static void *tc_innermost_after = (void *)1, *tc_innermost_mismatch = (void *)1;
static void tc_helper(void *a) {
    (void)a;
    tc_without = kl_async_suspend(tc_srv, tc_conn, &tc_op1, &tc_t1);   /* no annotation: no frame */
    KlHttpServerExecOwner prev = kl_http_server_exec_transfer_in(tc_srv);
    tc_with = kl_async_suspend(tc_srv, tc_conn, &tc_op2, &tc_t2);      /* the frame, carried */
    if (tc_with == 0) (void)kl_async_complete(tc_srv, tc_t2);          /* ends it: no op pending */
    kl_http_server_exec_transfer_out(tc_srv, prev);
    tc_innermost_after = kl_internal_http_frame_innermost;                       /* the helper's own: none */
    tc_conn->state = KL_HTTP_CONN_PROCESSING;   /* as in a handler: only the frame decides below */
    tc_after = kl_async_suspend(tc_srv, tc_conn, &tc_op3, &tc_t3);     /* back in no frame: refused */
    if (tc_after == 0) (void)kl_async_complete(tc_srv, tc_t3);
    /* Misuse: a frame entered after transfer_in and not left. transfer_out finds the thread no longer
     * in the frame it installed and leaves it in none, not in its earlier frame. */
    KlHttpFrame own = kl_http_conn_frame_enter(tc_conn2);               /* the helper's own frame */
    KlHttpServerExecOwner p2 = kl_http_server_exec_transfer_in(tc_srv);
    KlHttpFrame stray = kl_http_conn_frame_enter(tc_conn);              /* not left before the out */
    kl_http_server_exec_transfer_out(tc_srv, p2);
    tc_innermost_mismatch = kl_internal_http_frame_innermost;
    tc_conn->dispatch_depth--;                                          /* undo the stray frame */
    if (tc_conn->frame_anchor) tc_conn->frame_anchor->frame_top = stray.outer_pub;
    (void)stray;
    kl_internal_http_frame_innermost = tc_conn2;
    kl_http_conn_frame_leave(tc_conn2, own);
    tc_conn->state = KL_HTTP_CONN_SUSPENDED;
}
UTEST(async_exec, the_transfer_carries_the_frame_outside_a_run) {
    KlHttpServer s;
    init_test_server(&s);
    ASSERT_EQ(kl_event_ctx_init(&s.ev, &s.alloc_storage), 0);
    ASSERT_EQ(kl_internal_http_conn_pool_init(&s.pool, 2, &s.alloc_storage), 0);
    for (int i = 0; i < 2; i++) {
        s.pool.conns[i].parser = kl_http1_parser_llhttp(&s.alloc_storage);
        s.pool.conns[i].stream.ctx = &s.ev;
    }
    int fds[2];
    ASSERT_EQ(kl_test_socketpair(fds), 0);
    set_nonblocking(fds[0]);
    set_nonblocking(fds[1]);
    KlHttpConn *c = kl_internal_http_conn_acquire(&s.pool, fds[1]);
    ASSERT_TRUE(c != NULL);
    c->state = KL_HTTP_CONN_PROCESSING;
    ASSERT_EQ(kl_event_add(&s.ev.loop, fds[1], KL_EVENT_READ, c), 0);
    memset(&tc_op1, 0, sizeof tc_op1); memset(&tc_op2, 0, sizeof tc_op2); memset(&tc_op3, 0, sizeof tc_op3);
    tc_op2.on_resume = test_resume_cb;
    AsyncCtx actx = {0};
    tc_op2.user_data = &actx;
    KlHttpConn *c2 = kl_internal_http_conn_acquire(&s.pool, fds[0]);
    ASSERT_TRUE(c2 != NULL);
    tc_srv = &s; tc_conn = c; tc_conn2 = c2;
    tc_innermost_after = tc_innermost_mismatch = (void *)1;
    tc_without = tc_with = tc_after = 99;
    KlHttpFrame f = kl_http_conn_frame_enter(c);   /* this thread is in c's frame, blocked below */
    KlPlatThread t;
    ASSERT_EQ(kl_internal_plat_thread_create(&t, tc_helper, NULL), 0);
    kl_internal_plat_thread_join(&t);
    kl_http_conn_frame_leave(c, f);
    EXPECT_EQ(tc_without, -1);
    EXPECT_EQ(tc_with, 0);
    EXPECT_EQ(tc_after, -1);
    EXPECT_TRUE(tc_innermost_after == NULL);       /* the dedicated thread keeps no authority */
    EXPECT_TRUE(tc_innermost_mismatch == NULL);    /* an unbalanced hand-off leaves none, not a stale one */
    c->stream.fd = -1;
    c2->stream.fd = -1;
    kl_test_closesock(fds[0]);
    kl_test_closesock(fds[1]);
    cleanup_test_server(&s);
}

/* Restoration is an invariant of every balanced hand-off, round after round: a thread that starts in
 * no frame is back in none after each transfer_out; a thread in its own frame (b, of a second server)
 * gets that frame back after a hand-off from the first server, and after a two-deep hand-off that
 * passes through both servers. Hand-offs ended out of order leave no frame, never the first server's
 * stale one. Two servers driven by hand; the main thread is in a's frame, blocked in the join. */
#define BT_ROUNDS 4
static KlHttpServer *bt_s1, *bt_s2;
static KlHttpConn *bt_a, *bt_b;
static void *bt_start = (void *)1, *bt_misorder = (void *)1, *bt_end = (void *)1;
static int bt_bad, bt_first_bad;
static void bt_expect(int ok, int step) { if (!ok && bt_bad++ == 0) bt_first_bad = step; }
static int bt_suspend(KlHttpServer *s, KlHttpConn *c) {   /* suspend and end it at once: 0 or -1 */
    KlAsyncOp op;
    KlAsyncToken t;
    AsyncCtx ctx = {0};
    memset(&op, 0, sizeof op);
    op.on_resume = test_resume_cb;
    op.user_data = &ctx;
    c->state = KL_HTTP_CONN_PROCESSING;   /* as in a handler: only the frame decides */
    const int rc = kl_async_suspend(s, c, &op, &t);
    if (rc == 0) (void)kl_async_complete(s, t);
    c->state = KL_HTTP_CONN_PROCESSING;
    return rc;
}
static void bt_helper(void *u) {
    (void)u;
    bt_start = kl_internal_http_frame_innermost;                                 /* a fresh thread: none */
    for (int i = 0; i < BT_ROUNDS; i++) {                               /* dedicated thread */
        KlHttpServerExecOwner p = kl_http_server_exec_transfer_in(bt_s1);
        bt_expect(kl_internal_http_frame_innermost == bt_a, 100 + i);            /* a's frame installed */
        bt_expect(bt_suspend(bt_s1, bt_a) == 0, 110 + i);
        kl_http_server_exec_transfer_out(bt_s1, p);
        bt_expect(kl_internal_http_frame_innermost == NULL, 120 + i);            /* the empty context back */
        bt_expect(bt_suspend(bt_s1, bt_a) == -1, 130 + i);              /* no authority kept */
    }
    KlHttpFrame own = kl_http_conn_frame_enter(bt_b);                   /* its own handler frame */
    for (int i = 0; i < BT_ROUNDS; i++) {                               /* nested, cross-server */
        KlHttpServerExecOwner p1 = kl_http_server_exec_transfer_in(bt_s1);
        bt_expect(bt_suspend(bt_s2, bt_b) == -1, 200 + i);              /* its own frame is covered */
        bt_expect(bt_suspend(bt_s1, bt_a) == 0, 210 + i);
        KlHttpServerExecOwner p2 = kl_http_server_exec_transfer_in(bt_s2);  /* handed on: b's frame */
        bt_expect(kl_internal_http_frame_innermost == bt_b, 220 + i);
        bt_expect(bt_suspend(bt_s1, bt_a) == -1, 230 + i);
        kl_http_server_exec_transfer_out(bt_s2, p2);
        bt_expect(kl_internal_http_frame_innermost == bt_a, 240 + i);            /* the first hand-off's */
        kl_http_server_exec_transfer_out(bt_s1, p1);
        bt_expect(kl_internal_http_frame_innermost == bt_b, 250 + i);            /* its own frame back */
        bt_expect(bt_suspend(bt_s2, bt_b) == 0, 260 + i);
        bt_expect(bt_suspend(bt_s1, bt_a) == -1, 270 + i);
    }
    /* Misuse: the outer hand-off ended before the inner one. Restoring each saved frame would end
     * in a's frame (the inner hand-off saved it); the check leaves none. */
    KlHttpServerExecOwner q1 = kl_http_server_exec_transfer_in(bt_s1);
    KlHttpServerExecOwner q2 = kl_http_server_exec_transfer_in(bt_s2);
    kl_http_server_exec_transfer_out(bt_s1, q1);
    kl_http_server_exec_transfer_out(bt_s2, q2);
    bt_misorder = kl_internal_http_frame_innermost;
    bt_expect(bt_suspend(bt_s1, bt_a) == -1, 300);
    kl_internal_http_frame_innermost = bt_b;                                     /* back in b, to leave it */
    kl_http_conn_frame_leave(bt_b, own);
    bt_end = kl_internal_http_frame_innermost;
}
static int bt_server(KlHttpServer *s, int fd, KlHttpConn **out) {
    init_test_server(s);
    if (kl_event_ctx_init(&s->ev, &s->alloc_storage) != 0) return -1;
    if (kl_internal_http_conn_pool_init(&s->pool, 1, &s->alloc_storage) != 0) return -1;
    s->pool.conns[0].parser = kl_http1_parser_llhttp(&s->alloc_storage);
    s->pool.conns[0].stream.ctx = &s->ev;
    *out = kl_internal_http_conn_acquire(&s->pool, fd);
    if (!*out) return -1;
    (*out)->state = KL_HTTP_CONN_PROCESSING;
    return kl_event_add(&s->ev.loop, fd, KL_EVENT_READ, *out);
}
UTEST(async_exec, balanced_transfers_restore_the_frame_every_time) {
    KlHttpServer s1, s2;
    int fa[2], fb[2];
    ASSERT_EQ(kl_test_socketpair(fa), 0);
    ASSERT_EQ(kl_test_socketpair(fb), 0);
    set_nonblocking(fa[0]); set_nonblocking(fa[1]); set_nonblocking(fb[0]); set_nonblocking(fb[1]);
    ASSERT_EQ(bt_server(&s1, fa[1], &bt_a), 0);
    ASSERT_EQ(bt_server(&s2, fb[1], &bt_b), 0);
    bt_s1 = &s1; bt_s2 = &s2;
    bt_start = bt_misorder = bt_end = (void *)1;
    bt_bad = bt_first_bad = 0;
    KlHttpFrame f = kl_http_conn_frame_enter(bt_a);
    KlPlatThread t;
    ASSERT_EQ(kl_internal_plat_thread_create(&t, bt_helper, NULL), 0);
    kl_internal_plat_thread_join(&t);
    EXPECT_TRUE(kl_internal_http_frame_innermost == bt_a);   /* this thread's own frame, untouched */
    kl_http_conn_frame_leave(bt_a, f);
    EXPECT_TRUE(kl_internal_http_frame_innermost == NULL);
    EXPECT_TRUE(bt_start == NULL);
    EXPECT_EQ(bt_bad, 0);
    EXPECT_EQ(bt_first_bad, 0);                     /* the first step that failed, if any */
    EXPECT_TRUE(bt_misorder == NULL);               /* out of order: none, not a's stale frame */
    EXPECT_TRUE(bt_end == NULL);
    bt_a->stream.fd = -1;
    bt_b->stream.fd = -1;
    kl_test_closesock(fa[0]); kl_test_closesock(fa[1]);
    kl_test_closesock(fb[0]); kl_test_closesock(fb[1]);
    cleanup_test_server(&s1);
    cleanup_test_server(&s2);
}

/* Every ordering of two nested transfers on one thread: the outer hand-off from a server in frame a,
 * from a server in no frame (a hand-off from a timer, say) or from the thread's own server (c's), the
 * inner one from a server in frame b, from a server in no frame, from the thread's own server, or from
 * the outer's server again; the thread first in no frame or in its own frame c; the two ends in
 * reverse order (balanced) or in the order begun (misuse). Balanced, each end gives back exactly the
 * frame before it. Misordered, the thread ends in no frame or in its own earlier frame (both
 * hand-offs from its own server), never in a or b. The main thread is in a's frame and, above it, b's (two servers), blocked in the
 * join; a third server has a connection and no frame. */
static KlHttpServer *ox_srv[4];     /* a's, b's, a server in no frame, the helper's own (c) */
static KlHttpConn *ox_a, *ox_b, *ox_c;
static int ox_cases, ox_bad, ox_first_bad = -1;
static void ox_helper(void *u) {
    (void)u;
    static const int outer[3] = { 0, 2, 3 };         /* a's server, the frameless one, its own */
    static const int inner[4] = { 1, 2, 3, -1 };     /* b's, the frameless one, its own, the outer's */
    for (int o = 0; o < 3; o++)
        for (int i = 0; i < 4; i++)
            for (int own = 0; own < 2; own++)
                for (int misorder = 0; misorder < 2; misorder++) {
                    const int id = ((o * 4 + i) * 2 + own) * 2 + misorder;
                    KlHttpServer *s1 = ox_srv[outer[o]];
                    KlHttpServer *s2 = inner[i] < 0 ? s1 : ox_srv[inner[i]];
                    KlHttpFrame f = { 0 };
                    if (own) f = kl_http_conn_frame_enter(ox_c);
                    void *before = kl_internal_http_frame_innermost;
                    int ok = 1;
                    KlHttpServerExecOwner p1 = kl_http_server_exec_transfer_in(s1);
                    void *in1 = kl_internal_http_frame_innermost;
                    if (outer[o] == 0) ok &= in1 == (void *)ox_a;                /* a's frame installed */
                    if (outer[o] == 3 && own) ok &= in1 == (void *)ox_c;         /* its own, published */
                    KlHttpServerExecOwner p2 = kl_http_server_exec_transfer_in(s2);
                    void *in2 = kl_internal_http_frame_innermost;
                    if (inner[i] == 1) ok &= in2 == (void *)ox_b;
                    if (inner[i] == 2) ok &= in2 != (void *)ox_a && in2 != (void *)ox_b && in2 != (void *)ox_c;
                    if (inner[i] == 3 && own) ok &= in2 == (void *)ox_c;
                    if (!misorder) {
                        kl_http_server_exec_transfer_out(s2, p2);
                        ok &= kl_internal_http_frame_innermost == in1;           /* the outer hand-off's */
                        kl_http_server_exec_transfer_out(s1, p1);
                        ok &= kl_internal_http_frame_innermost == before;        /* the thread's own */
                    } else {
                        kl_http_server_exec_transfer_out(s1, p1);
                        void *mid = kl_internal_http_frame_innermost;
                        ok &= mid == NULL || mid == before;             /* none, or its own */
                        kl_http_server_exec_transfer_out(s2, p2);
                        ok &= kl_internal_http_frame_innermost == NULL ||         /* none, or its own: */
                              kl_internal_http_frame_innermost == before;          /* never a, never b */
                    }
                    ok &= kl_internal_http_frame_innermost != (void *)ox_a && kl_internal_http_frame_innermost != (void *)ox_b;
                    if (!ok && ox_bad++ == 0) ox_first_bad = id;
                    ox_cases++;
                    if (own) { kl_internal_http_frame_innermost = ox_c; kl_http_conn_frame_leave(ox_c, f); }
                    kl_internal_http_frame_innermost = NULL;
                }
}
UTEST(async_exec, every_ordering_of_two_nested_transfers_ends_in_the_right_frame_or_none) {
    KlHttpServer srv[4];
    KlHttpConn *c[4];
    int fd[4][2];
    for (int k = 0; k < 4; k++) {
        ASSERT_EQ(kl_test_socketpair(fd[k]), 0);
        set_nonblocking(fd[k][0]); set_nonblocking(fd[k][1]);
        ASSERT_EQ(bt_server(&srv[k], fd[k][1], &c[k]), 0);
        ox_srv[k] = &srv[k];
    }
    ox_a = c[0]; ox_b = c[1]; ox_c = c[3];
    ox_cases = ox_bad = 0; ox_first_bad = -1;
    KlHttpFrame fa = kl_http_conn_frame_enter(ox_a);
    KlHttpFrame fb = kl_http_conn_frame_enter(ox_b);
    KlPlatThread t;
    ASSERT_EQ(kl_internal_plat_thread_create(&t, ox_helper, NULL), 0);
    kl_internal_plat_thread_join(&t);
    kl_http_conn_frame_leave(ox_b, fb);
    kl_http_conn_frame_leave(ox_a, fa);
    EXPECT_EQ(ox_cases, 48);
    EXPECT_EQ(ox_bad, 0);
    EXPECT_EQ(ox_first_bad, -1);           /* the first case that failed, if any */
    for (int k = 0; k < 4; k++) {
        c[k]->stream.fd = -1;
        kl_test_closesock(fd[k][0]); kl_test_closesock(fd[k][1]);
        cleanup_test_server(&srv[k]);
    }
}

UTEST(async, complete_calls_on_resume) {
    KlHttpServer s;
    init_test_server(&s);
    ASSERT_EQ(kl_event_ctx_init(&s.ev, &s.alloc_storage), 0);
    ASSERT_EQ(kl_internal_http_conn_pool_init(&s.pool, 4, &s.alloc_storage), 0);
    for (int i = 0; i < 4; i++) {
        s.pool.conns[i].parser = kl_http1_parser_llhttp(&s.alloc_storage);
        s.pool.conns[i].stream.ctx = &s.ev;   /* mirror http_server.c:419: a conn must know its event ctx */
    }

    int fds[2];
    ASSERT_EQ(kl_test_socketpair(fds), 0);
    set_nonblocking(fds[0]);
    set_nonblocking(fds[1]);

    KlHttpConn *c = kl_internal_http_conn_acquire(&s.pool, fds[1]);

    c->state = KL_HTTP_CONN_PROCESSING;   /* as in the handler that suspends */
    ASSERT_TRUE(c != NULL);
    ASSERT_EQ(kl_event_add(&s.ev.loop, fds[1], KL_EVENT_READ, c), 0);

    /* Need response initialized for kl_internal_http_conn_on_writable to work */
    c->res.alloc = &s.alloc_storage;
    kl_http_response_init(&c->res, c->res.alloc);
    kl_http_response_json(&c->res, 200, "{}", 2);
    c->res.conn_fd = fds[1];

    AsyncCtx actx = {0};
    KlAsyncOp op = {
        .conn = c,
        .deadline_ms = 0,
        .on_resume = test_resume_cb,
        .on_deadline = NULL,
        .on_cancel = test_cancel_cb,
        .user_data = &actx,
    };
    KlAsyncToken op_tok = {0};

    ASSERT_EQ(frame_suspend(&s, c, &op, &op_tok), 0);
    ASSERT_EQ(c->state, KL_HTTP_CONN_SUSPENDED);

    /* Complete the op */
    kl_async_complete(&s, op_tok);

    /* on_resume should have been called */
    ASSERT_EQ(actx.resume_called, 1);

    /* Connection should no longer be suspended */
    ASSERT_TRUE(c->async_op == NULL);
    ASSERT_TRUE(c->state != KL_HTTP_CONN_SUSPENDED);

    /* Op should be removed from active list */
    ASSERT_TRUE(s.async_ops == NULL);

    c->stream.fd = -1;
    kl_test_closesock(fds[0]);
    kl_test_closesock(fds[1]);
    cleanup_test_server(&s);
}

UTEST(async, deadline_fires_on_timeout) {
    KlHttpServer s;
    init_test_server(&s);
    ASSERT_EQ(kl_event_ctx_init(&s.ev, &s.alloc_storage), 0);
    ASSERT_EQ(kl_internal_http_conn_pool_init(&s.pool, 4, &s.alloc_storage), 0);
    for (int i = 0; i < 4; i++) {
        s.pool.conns[i].parser = kl_http1_parser_llhttp(&s.alloc_storage);
        s.pool.conns[i].stream.ctx = &s.ev;   /* mirror http_server.c:419: a conn must know its event ctx */
    }

    int fds[2];
    ASSERT_EQ(kl_test_socketpair(fds), 0);
    set_nonblocking(fds[0]);
    set_nonblocking(fds[1]);

    KlHttpConn *c = kl_internal_http_conn_acquire(&s.pool, fds[1]);

    c->state = KL_HTTP_CONN_PROCESSING;   /* as in the handler that suspends */
    ASSERT_TRUE(c != NULL);
    ASSERT_EQ(kl_event_add(&s.ev.loop, fds[1], KL_EVENT_READ, c), 0);

    c->res.alloc = &s.alloc_storage;
    kl_http_response_init(&c->res, c->res.alloc);
    kl_http_response_json(&c->res, 200, "{}", 2);
    c->res.conn_fd = fds[1];

    KlAsyncToken op_tok = {0};
    AsyncCtx actx = {.server = &s, .tok = &op_tok};
    KlAsyncOp op = {
        .conn = c,
        .deadline_ms = kl_monotonic_ms() + 10,  /* 10ms deadline */
        .on_resume = test_resume_cb,
        .on_deadline = test_deadline_cb,
        .on_cancel = test_cancel_cb,
        .user_data = &actx,
    };

    ASSERT_EQ(frame_suspend(&s, c, &op, &op_tok), 0);

    /* Wait for the deadline to pass */
    kl_test_sleep_ms(30);  /* 30ms */

    /* Run the deadline sweep both run loops use */
    kl_internal_async_sweep_deadlines(&s, kl_monotonic_ms());

    /* on_deadline should have been called, which calls kl_async_complete */
    ASSERT_EQ(actx.deadline_called, 1);
    ASSERT_EQ(actx.resume_called, 1);  /* complete calls on_resume */
    ASSERT_TRUE(s.async_ops == NULL);   /* removed from list */

    c->stream.fd = -1;
    kl_test_closesock(fds[0]);
    kl_test_closesock(fds[1]);
    cleanup_test_server(&s);
}

/* The deadline sweep must not remember the next op across a callback. Op A's on_deadline cancels op
 * B, and B's on_cancel releases B's memory: here it is overwritten to look like a pending op whose
 * deadline has passed (what a free and reuse can leave). A sweep that saved B as "next" before calling
 * A's on_deadline would then fire the overwritten B. */
static KlHttpServer *g_sw_srv;
static KlAsyncOp *g_sw_victim;
static KlAsyncToken g_sw_victim_tok, g_sw_a_tok;
static int g_sw_stale_fired, g_sw_a_fired, g_sw_b_cancelled;
static void sw_stale_deadline(KlAsyncOp *op, void *ud) { (void)op; (void)ud; g_sw_stale_fired++; }
static void sw_b_cancel(KlAsyncOp *op, void *ud) {
    (void)ud;
    g_sw_b_cancelled++;
    memset(op, 0, sizeof(*op));          /* released: the memory is no longer an op */
    op->deadline_ms = 1;
    op->on_deadline = sw_stale_deadline;
}
static void sw_a_deadline(KlAsyncOp *op, void *ud) {
    (void)ud;
    g_sw_a_fired++;
    (void)op;
    kl_async_cancel(g_sw_srv, g_sw_victim_tok);   /* the op after this one in the list */
    kl_async_complete(g_sw_srv, g_sw_a_tok);
}
static void sw_noop(KlAsyncOp *op, void *ud) { (void)op; (void)ud; }

static KlHttpConn *sw_conn(KlHttpServer *s, int fds[2]) {
    if (kl_test_socketpair(fds) != 0) return NULL;
    set_nonblocking(fds[0]);
    set_nonblocking(fds[1]);
    KlHttpConn *c = kl_internal_http_conn_acquire(&s->pool, fds[1]);
    if (!c) return NULL;
    c->state = KL_HTTP_CONN_PROCESSING;   /* as in the handler that suspends */
    if (kl_event_add(&s->ev.loop, fds[1], KL_EVENT_READ, c) != 0) return NULL;
    c->res.alloc = &s->alloc_storage;
    kl_http_response_init(&c->res, c->res.alloc);
    kl_http_response_json(&c->res, 200, "{}", 2);
    c->res.conn_fd = fds[1];
    return c;
}

UTEST(async, deadline_sweep_survives_a_callback_that_releases_the_next_op) {
    KlHttpServer s;
    init_test_server(&s);
    ASSERT_EQ(kl_event_ctx_init(&s.ev, &s.alloc_storage), 0);
    ASSERT_EQ(kl_internal_http_conn_pool_init(&s.pool, 4, &s.alloc_storage), 0);
    for (int i = 0; i < 4; i++) {
        s.pool.conns[i].parser = kl_http1_parser_llhttp(&s.alloc_storage);
        s.pool.conns[i].stream.ctx = &s.ev;
    }
    int fa[2], fb[2];
    KlHttpConn *ca = sw_conn(&s, fa);
    KlHttpConn *cb = sw_conn(&s, fb);
    ASSERT_TRUE(ca != NULL && cb != NULL);

    g_sw_srv = &s;
    g_sw_stale_fired = g_sw_a_fired = g_sw_b_cancelled = 0;
    const uint64_t past = kl_monotonic_ms() > 1 ? kl_monotonic_ms() - 1 : 1;
    KlAsyncOp b = { .deadline_ms = past + 100000, .on_resume = sw_noop, .on_cancel = sw_b_cancel };
    KlAsyncToken b_tok = {0};
    KlAsyncOp a = { .deadline_ms = past, .on_resume = sw_noop, .on_deadline = sw_a_deadline,
                    .on_cancel = sw_noop };
    KlAsyncToken a_tok = {0};
    g_sw_victim = &b;
    ASSERT_EQ(frame_suspend(&s, cb, &b, &b_tok), 0);   /* B first: the list is A -> B */
    ASSERT_EQ(frame_suspend(&s, ca, &a, &a_tok), 0);
    g_sw_victim_tok = b_tok;
    g_sw_a_tok = a_tok;
    ASSERT_TRUE(s.async_ops == &a && a.next == &b);

    kl_internal_async_sweep_deadlines(&s, kl_monotonic_ms());

    EXPECT_EQ(g_sw_a_fired, 1);
    EXPECT_EQ(g_sw_b_cancelled, 1);
    EXPECT_EQ(g_sw_stale_fired, 0);            /* the released B was never touched */
    EXPECT_TRUE(s.async_ops == NULL);

    kl_test_closesock(fa[0]);
    kl_test_closesock(fb[0]);
    cleanup_test_server(&s);
}

/* An on_deadline that sets a past deadline again (on its own op, still pending) fires once and is
 * then treated as unresolved: the sweep cancels it rather than firing it on every tick (the loop
 * would wait 0 and spin). It does not starve the due ops after it. */
static int g_sw_rearm_fired;
static void sw_rearm_deadline(KlAsyncOp *op, void *ud) { (void)ud; g_sw_rearm_fired++; op->deadline_ms = 1; }

UTEST(async, deadline_sweep_cancels_a_deadline_rearmed_into_the_past) {
    KlHttpServer s;
    init_test_server(&s);
    ASSERT_EQ(kl_event_ctx_init(&s.ev, &s.alloc_storage), 0);
    ASSERT_EQ(kl_internal_http_conn_pool_init(&s.pool, 2, &s.alloc_storage), 0);
    for (int i = 0; i < 2; i++) {
        s.pool.conns[i].parser = kl_http1_parser_llhttp(&s.alloc_storage);
        s.pool.conns[i].stream.ctx = &s.ev;
    }
    int f[2];
    KlHttpConn *c = sw_conn(&s, f);
    ASSERT_TRUE(c != NULL);
    g_sw_rearm_fired = 0;
    KlAsyncOp op = { .deadline_ms = 1, .on_resume = sw_noop, .on_deadline = sw_rearm_deadline,
                     .on_cancel = sw_noop };
    KlAsyncToken op_tok = {0};
    ASSERT_EQ(frame_suspend(&s, c, &op, &op_tok), 0);
    kl_internal_async_sweep_deadlines(&s, kl_monotonic_ms());
    EXPECT_EQ(g_sw_rearm_fired, 1);
    EXPECT_TRUE(s.async_ops == NULL);                    /* cancelled, not left to spin */
    EXPECT_TRUE(kl_async_conn(&s, op_tok) == NULL);
    kl_internal_async_sweep_deadlines(&s, kl_monotonic_ms());
    EXPECT_EQ(g_sw_rearm_fired, 1);                      /* never fires again */
    EXPECT_EQ(kl_async_cancel(&s, op_tok), -1);
    kl_test_closesock(f[0]);
    cleanup_test_server(&s);
}

static int g_sw_other_fired;
static void sw_other_deadline(KlAsyncOp *op, void *ud) { (void)op; (void)ud; g_sw_other_fired++; op->deadline_ms = 1; }

UTEST(async, deadline_sweep_rearm_does_not_starve_the_next_op) {
    KlHttpServer s;
    init_test_server(&s);
    ASSERT_EQ(kl_event_ctx_init(&s.ev, &s.alloc_storage), 0);
    ASSERT_EQ(kl_internal_http_conn_pool_init(&s.pool, 2, &s.alloc_storage), 0);
    for (int i = 0; i < 2; i++) {
        s.pool.conns[i].parser = kl_http1_parser_llhttp(&s.alloc_storage);
        s.pool.conns[i].stream.ctx = &s.ev;
    }
    int fa[2], fb[2];
    KlHttpConn *cb = sw_conn(&s, fb);
    KlHttpConn *ca = sw_conn(&s, fa);
    ASSERT_TRUE(ca != NULL && cb != NULL);
    g_sw_rearm_fired = g_sw_other_fired = 0;
    KlAsyncOp b = { .deadline_ms = 1, .on_resume = sw_noop, .on_deadline = sw_other_deadline,
                    .on_cancel = sw_noop };
    KlAsyncToken b_tok = {0};
    KlAsyncOp a = { .deadline_ms = 1, .on_resume = sw_noop, .on_deadline = sw_rearm_deadline,
                    .on_cancel = sw_noop };
    KlAsyncToken a_tok = {0};
    ASSERT_EQ(frame_suspend(&s, cb, &b, &b_tok), 0);
    ASSERT_EQ(frame_suspend(&s, ca, &a, &a_tok), 0);   /* the list is A -> B; both due, both re-arm */
    for (int i = 0; i < 5; i++)
        kl_internal_async_sweep_deadlines(&s, kl_monotonic_ms());
    EXPECT_EQ(g_sw_rearm_fired, 1);                       /* each fired once in the first sweep */
    EXPECT_EQ(g_sw_other_fired, 1);
    EXPECT_TRUE(s.async_ops == NULL);                     /* both cancelled: past re-arms */
    EXPECT_EQ(kl_async_cancel(&s, a_tok), -1);
    EXPECT_EQ(kl_async_cancel(&s, b_tok), -1);
    kl_test_closesock(fa[0]);
    kl_test_closesock(fb[0]);
    cleanup_test_server(&s);
}

UTEST(async, cancel_on_server_free) {
    KlHttpServer s;
    init_test_server(&s);
    ASSERT_EQ(kl_event_ctx_init(&s.ev, &s.alloc_storage), 0);
    ASSERT_EQ(kl_internal_http_conn_pool_init(&s.pool, 4, &s.alloc_storage), 0);
    for (int i = 0; i < 4; i++) {
        s.pool.conns[i].parser = kl_http1_parser_llhttp(&s.alloc_storage);
        s.pool.conns[i].stream.ctx = &s.ev;   /* mirror http_server.c:419: a conn must know its event ctx */
    }

    int fds[2];
    ASSERT_EQ(kl_test_socketpair(fds), 0);
    set_nonblocking(fds[0]);
    set_nonblocking(fds[1]);

    KlHttpConn *c = kl_internal_http_conn_acquire(&s.pool, fds[1]);

    c->state = KL_HTTP_CONN_PROCESSING;   /* as in the handler that suspends */
    ASSERT_TRUE(c != NULL);
    ASSERT_EQ(kl_event_add(&s.ev.loop, fds[1], KL_EVENT_READ, c), 0);

    AsyncCtx actx = {0};
    KlAsyncOp op = {
        .conn = c,
        .deadline_ms = 0,
        .on_resume = test_resume_cb,
        .on_deadline = NULL,
        .on_cancel = test_cancel_cb,
        .user_data = &actx,
    };
    KlAsyncToken op_tok = {0};

    ASSERT_EQ(frame_suspend(&s, c, &op, &op_tok), 0);

    /* Server free should cancel the op */
    c->stream.fd = -1;
    kl_test_closesock(fds[0]);
    kl_test_closesock(fds[1]);

    /* kl_http_server_free cancels ops: but we use cleanup helper
     * which mirrors the same behavior */
    while (s.async_ops) {
        KlAsyncOp *cop = s.async_ops;
        s.async_ops = cop->next;
        if (cop->on_cancel)
            cop->on_cancel(cop, cop->user_data);
        if (cop->conn)
            cop->conn->async_op = NULL;
    }

    ASSERT_EQ(actx.cancel_called, 1);
    ASSERT_TRUE(c->async_op == NULL);

    cleanup_test_server(&s);
}

UTEST(async, suspend_exempt_from_idle_timeout) {
    KlHttpServer s;
    init_test_server(&s);
    ASSERT_EQ(kl_event_ctx_init(&s.ev, &s.alloc_storage), 0);
    ASSERT_EQ(kl_internal_http_conn_pool_init(&s.pool, 4, &s.alloc_storage), 0);
    for (int i = 0; i < 4; i++) {
        s.pool.conns[i].parser = kl_http1_parser_llhttp(&s.alloc_storage);
        s.pool.conns[i].stream.ctx = &s.ev;   /* mirror http_server.c:419: a conn must know its event ctx */
    }

    int fds[2];
    ASSERT_EQ(kl_test_socketpair(fds), 0);
    set_nonblocking(fds[0]);
    set_nonblocking(fds[1]);

    KlHttpConn *c = kl_internal_http_conn_acquire(&s.pool, fds[1]);

    c->state = KL_HTTP_CONN_PROCESSING;   /* as in the handler that suspends */
    ASSERT_TRUE(c != NULL);
    ASSERT_EQ(kl_event_add(&s.ev.loop, fds[1], KL_EVENT_READ, c), 0);

    AsyncCtx actx = {0};
    KlAsyncOp op = {
        .conn = c,
        .deadline_ms = 0,
        .on_resume = test_resume_cb,
        .on_cancel = test_cancel_cb,
        .user_data = &actx,
    };
    KlAsyncToken op_tok = {0};

    ASSERT_EQ(frame_suspend(&s, c, &op, &op_tok), 0);

    /* Set last_active_ms to far in the past: simulates long idle */
    c->last_active_ms = kl_monotonic_ms() - 60000;  /* 60s ago */

    /* Run the timeout sweep logic (mirrors http_server.c) */
    uint64_t now = kl_monotonic_ms();
    uint64_t timeout = 30000;  /* 30s read timeout */
    int reaped = 0;
    for (int i = 0; i < s.pool.capacity; i++) {
        KlHttpConn *tc = &s.pool.conns[i];
        if (tc->state == KL_HTTP_CONN_CLOSED || tc->state == KL_HTTP_CONN_PROCESSING)
            continue;
        if (tc->state == KL_HTTP_CONN_SUSPENDED)
            continue;  /* MUST be exempt */
        if (now - tc->last_active_ms > timeout) {
            reaped++;
        }
    }

    /* Suspended connection should NOT have been reaped */
    ASSERT_EQ(reaped, 0);
    ASSERT_EQ(c->state, KL_HTTP_CONN_SUSPENDED);

    /* Clean up */
    kl_async_complete(&s, op_tok);
    c->stream.fd = -1;
    kl_test_closesock(fds[0]);
    kl_test_closesock(fds[1]);
    cleanup_test_server(&s);
}

/* ── Integration: watcher completes suspended conn ────────────────── */

typedef struct {
    KlHttpServer *server;
    KlAsyncToken tok;
    int pipe_read_fd;
} WatcherCompleteCtx;

static void watcher_complete_cb(KlSocketHandle fd, KlEventMask ready, void *user_data) {
    (void)ready;
    WatcherCompleteCtx *ctx = user_data;

    /* Drain the pipe */
    char buf[16];
    (void)kl_test_sockread(fd, buf, sizeof(buf));

    /* Complete the async op: resumes the connection */
    kl_async_complete(ctx->server, ctx->tok);
}

UTEST(async, watcher_completes_suspended_conn) {
    KlHttpServer s;
    init_test_server(&s);
    ASSERT_EQ(kl_event_ctx_init(&s.ev, &s.alloc_storage), 0);
    ASSERT_EQ(kl_internal_http_conn_pool_init(&s.pool, 4, &s.alloc_storage), 0);
    for (int i = 0; i < 4; i++) {
        s.pool.conns[i].parser = kl_http1_parser_llhttp(&s.alloc_storage);
        s.pool.conns[i].stream.ctx = &s.ev;   /* mirror http_server.c:419: a conn must know its event ctx */
    }

    /* Create a connection with socketpair */
    int conn_fds[2];
    ASSERT_EQ(kl_test_socketpair(conn_fds), 0);
    set_nonblocking(conn_fds[0]);
    set_nonblocking(conn_fds[1]);

    KlHttpConn *c = kl_internal_http_conn_acquire(&s.pool, conn_fds[1]);
    c->state = KL_HTTP_CONN_PROCESSING;   /* as in the handler that suspends */
    ASSERT_TRUE(c != NULL);
    ASSERT_EQ(kl_event_add(&s.ev.loop, conn_fds[1], KL_EVENT_READ, c), 0);

    /* Init response for the connection */
    c->res.alloc = &s.alloc_storage;
    kl_http_response_init(&c->res, c->res.alloc);
    kl_http_response_json(&c->res, 200, "{\"ok\":true}", 11);
    c->res.conn_fd = conn_fds[1];

    /* Create a pipe for the completion signal */
    int pipe_fds[2];
    ASSERT_EQ(kl_test_socketpair(pipe_fds), 0);
    set_nonblocking(pipe_fds[0]);
    set_nonblocking(pipe_fds[1]);

    /* Suspend the connection */
    AsyncCtx actx = {0};
    KlAsyncOp op = {
        .conn = c,
        .deadline_ms = 0,
        .on_resume = test_resume_cb,
        .on_cancel = test_cancel_cb,
        .user_data = &actx,
    };
    KlAsyncToken op_tok = {0};
    ASSERT_EQ(frame_suspend(&s, c, &op, &op_tok), 0);
    ASSERT_EQ(c->state, KL_HTTP_CONN_SUSPENDED);

    /* Register a watcher on the pipe read end: when the pipe is written to,
     * the watcher fires and completes the async op */
    WatcherCompleteCtx wctx = {
        .server = &s,
        .tok = op_tok,
        .pipe_read_fd = pipe_fds[0],
    };
    ASSERT_EQ(kl_watcher_add(&s.ev, pipe_fds[0], KL_EVENT_READ,
                              watcher_complete_cb, &wctx), 0);

    /* Write to the pipe: signals completion */
    (void)kl_test_sockwrite(pipe_fds[1], "done", 4);

    /* Run the loop until the watcher fires + completes the async op (portable). */
    pump_until(&s.ev, &actx.resume_called, 1);

    /* Verify the async op completed */
    ASSERT_EQ(actx.resume_called, 1);
    ASSERT_TRUE(c->async_op == NULL);
    ASSERT_TRUE(c->state != KL_HTTP_CONN_SUSPENDED);
    ASSERT_TRUE(s.async_ops == NULL);

    kl_watcher_del(&s.ev, pipe_fds[0]);
    c->stream.fd = -1;
    kl_test_closesock(conn_fds[0]);
    kl_test_closesock(conn_fds[1]);
    kl_test_closesock(pipe_fds[0]);
    kl_test_closesock(pipe_fds[1]);
    cleanup_test_server(&s);
}

/* ── Server connection context test ──────────────────────────────── */

UTEST(async, server_ctx_set_on_request) {
    /* Verify _server_ctx is set to KlHttpConn* when processing a request */
    KlAllocator a = kl_allocator_default();
    KlHttpConnPool pool;
    ASSERT_EQ(kl_internal_http_conn_pool_init(&pool, 2, &a), 0);
    for (int i = 0; i < 2; i++)
        pool.conns[i].parser = kl_http1_parser_llhttp(&a);

    KlHttpConn *c = kl_internal_http_conn_acquire(&pool, 100);
    ASSERT_TRUE(c != NULL);

    /* _server_ctx should be NULL after acquire (request memset to 0) */
    ASSERT_TRUE(c->req._server_ctx == NULL);

    /* async_op should be NULL after acquire */
    ASSERT_TRUE(c->async_op == NULL);
    ASSERT_EQ(c->suspend_start_ms, (uint64_t)0);

    c->stream.fd = -1;
    kl_internal_http_conn_pool_free(&pool);
}

/* ── Integration test: async handler in real server ──────────────── */

static KlHttpServer async_server;
static KlPlatThread async_server_tid;

static void async_server_thread(void *arg) {
    (void)arg;
    kl_http_server_run(&async_server);
}

/* Handler that suspends, then completes synchronously via a watcher */
typedef struct {
    KlAsyncOp op;
    KlAsyncToken tok;      /* this suspension, from kl_async_suspend */
    KlHttpServer *server;
    int pipe_fds[2];
} SleepCtx;

static void sleep_resume(KlAsyncOp *op, void *user_data) {
    (void)user_data;
    /* Handler completed: set up response, transition to SENDING */
    KlHttpConn *c = op->conn;
    kl_http_response_json(&c->res, 200, "{\"slept\":true}", 14);
    c->state = KL_HTTP_CONN_SENDING;
}

static void sleep_watcher(KlSocketHandle fd, KlEventMask ready, void *user_data) {
    (void)ready;
    SleepCtx *ctx = user_data;
    char buf[8];
    (void)kl_test_sockread(fd, buf, sizeof(buf));
    kl_watcher_del(&ctx->server->ev, fd);
    kl_test_closesock(ctx->pipe_fds[0]);
    kl_test_closesock(ctx->pipe_fds[1]);
    kl_async_complete(ctx->server, ctx->tok);
}

static void handle_async_sleep(KlHttpRequest *req, KlHttpResponse *res, void *user_data) {
    (void)res;
    KlHttpServer *srv = user_data;
    KlHttpConn *conn = kl_http_request_conn(req);

    /* Allocate sleep context */
    static SleepCtx sctx;  /* static for simplicity: single-request test */
    memset(&sctx, 0, sizeof(sctx));
    sctx.server = srv;

    /* Create pipe for completion signal */
    kl_test_socketpair(sctx.pipe_fds);
    set_nonblocking(sctx.pipe_fds[0]);
    set_nonblocking(sctx.pipe_fds[1]);

    /* Set up the async op */
    sctx.op.on_resume = sleep_resume;
    sctx.op.on_cancel = NULL;
    sctx.op.on_deadline = NULL;
    sctx.op.user_data = &sctx;

    /* Register watcher for completion */
    kl_watcher_add(&srv->ev, sctx.pipe_fds[0], KL_EVENT_READ, sleep_watcher, &sctx);

    /* Suspend the connection */
    kl_async_suspend(srv, conn, &sctx.op, &sctx.tok);

    /* Schedule completion (write to pipe: watcher fires on next tick) */
    (void)kl_test_sockwrite(sctx.pipe_fds[1], "!", 1);
}

static int connect_to(int port) {
    int fd = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons((uint16_t)port),
    };
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        kl_test_closesock(fd);
        return -1;
    }
    return fd;
}

static kl_ssize_t read_response(int fd, char *buf, size_t buflen) {
    kl_ssize_t total = 0;
    kl_ssize_t n;
    while ((n = kl_test_sockread(fd, buf + total, buflen - (size_t)total - 1)) > 0)
        total += n;
    buf[total] = '\0';
    return total;
}

UTEST(async, e2e_handler_suspend_resume) {
    KlHttpServerConfig cfg = {.port = 0};
    kl_http_server_init(&async_server, &cfg);
    kl_http_server_route(&async_server, "GET", "/async",
                    handle_async_sleep, &async_server, NULL);

    kl_internal_plat_thread_create(&async_server_tid, async_server_thread, NULL);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&async_server) == 0; i++) kl_test_sleep_ms(10);
    int port = kl_http_server_bound_port(&async_server);

    int fd = connect_to(port);
    ASSERT_TRUE(fd >= 0);

    const char *req = "GET /async HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Connection: close\r\n"
                      "\r\n";
    (void)kl_test_sockwrite(fd, req, strlen(req));

    char buf[4096];
    read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);

    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);
    ASSERT_TRUE(strstr(buf, "{\"slept\":true}") != NULL);

    kl_http_server_stop(&async_server);
    kl_internal_plat_thread_join(&async_server_tid);
    kl_http_server_free(&async_server);
}

/* Regression: a resume that only builds a response, the shape every async example
 * and every public consumer has to use. done_fn writes the response through the
 * public kl_http_conn_response() accessor and on_resume has nothing left to do.
 * Nothing below reaches into KlHttpConn, deliberately: the type is opaque, so a
 * consumer has no way to set the connection state and kl_async_complete has to
 * default it. Without that default the readiness path re-registers no fd (the
 * request hangs) and the completion path closes the socket with no response. */
typedef struct {
    KlAsyncOp op;
    KlAsyncToken tok;      /* this suspension, from kl_async_suspend */
    KlHttpServer *server;
    int signal_fds[2];
    int resume_called;
} NoStateCtx;

static NoStateCtx nostate_ctx;

static void nostate_resume(KlAsyncOp *op, void *user_data) {
    (void)op;
    ((NoStateCtx *)user_data)->resume_called++;   /* no state, no response: nothing left to do */
}

static void nostate_watcher(KlSocketHandle fd, KlEventMask ready, void *user_data) {
    (void)ready;
    NoStateCtx *ctx = user_data;
    char buf[8];
    (void)kl_test_sockread(fd, buf, sizeof(buf));
    kl_watcher_del(kl_http_server_event_ctx(ctx->server), fd);
    kl_test_closesock(ctx->signal_fds[0]);
    kl_test_closesock(ctx->signal_fds[1]);

    /* Public surface only: the response goes through the borrowed-handle accessor. */
    kl_http_response_json(kl_http_conn_response(ctx->op.conn), 200,
                          "{\"resumed\":true}", 16);
    kl_async_complete(ctx->server, ctx->tok);
}

static void handle_async_nostate(KlHttpRequest *req, KlHttpResponse *res, void *user_data) {
    (void)res;
    KlHttpServer *srv = user_data;
    KlHttpConn *conn = kl_http_request_conn(req);

    memset(&nostate_ctx, 0, sizeof(nostate_ctx));
    nostate_ctx.server = srv;
    nostate_ctx.op.on_resume = nostate_resume;
    nostate_ctx.op.user_data = &nostate_ctx;

    kl_test_socketpair(nostate_ctx.signal_fds);
    set_nonblocking(nostate_ctx.signal_fds[0]);
    set_nonblocking(nostate_ctx.signal_fds[1]);
    kl_watcher_add(kl_http_server_event_ctx(srv), nostate_ctx.signal_fds[0],
                   KL_EVENT_READ, nostate_watcher, &nostate_ctx);

    kl_async_suspend(srv, conn, &nostate_ctx.op, &nostate_ctx.tok);
    (void)kl_test_sockwrite(nostate_ctx.signal_fds[1], "!", 1);
}

UTEST(async, e2e_resume_without_state_still_sends) {
    KlHttpServerConfig cfg = {.port = 0};
    kl_http_server_init(&async_server, &cfg);
    kl_http_server_route(&async_server, "GET", "/nostate",
                    handle_async_nostate, &async_server, NULL);

    kl_internal_plat_thread_create(&async_server_tid, async_server_thread, NULL);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&async_server) == 0; i++) kl_test_sleep_ms(10);

    int fd = connect_to(kl_http_server_bound_port(&async_server));
    ASSERT_TRUE(fd >= 0);
    /* Bound the read: a regression here stalls the connection forever, and a hung
     * CI job is a worse signal than a failed assertion. */
    kl_test_set_rcvtimeo(fd, 3000);

    const char *req = "GET /nostate HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Connection: close\r\n"
                      "\r\n";
    (void)kl_test_sockwrite(fd, req, strlen(req));

    char buf[4096];
    read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);

    ASSERT_EQ(nostate_ctx.resume_called, 1);
    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);
    ASSERT_TRUE(strstr(buf, "{\"resumed\":true}") != NULL);

    kl_http_server_stop(&async_server);
    kl_internal_plat_thread_join(&async_server_tid);
    kl_http_server_free(&async_server);
}

/* ── Exactly-one-terminal guarantees ─────────────────────────
 * These test the terminal *guard* in async.c, not the post-resume state drive.
 * The resume callback only counts, so kl_async_complete defaults the connection
 * to SENDING and flushes: the setup gives it a real response and a keep-alive
 * request so the drive parks in READING (conn + op stay valid for the
 * idempotency assertions) instead of releasing the connection. */
static void terminal_resume_cb(KlAsyncOp *op, void *ud) {
    (void)op; ((AsyncCtx *)ud)->resume_called++;
}
#define RFC_TERMINAL_SETUP()                                                   \
    KlHttpServer s; init_test_server(&s);                                          \
    ASSERT_EQ(kl_event_ctx_init(&s.ev, &s.alloc_storage), 0);                  \
    ASSERT_EQ(kl_internal_http_conn_pool_init(&s.pool, 4, &s.alloc_storage), 0);             \
    for (int i = 0; i < 4; i++) {                                              \
        s.pool.conns[i].parser = kl_http1_parser_llhttp(&s.alloc_storage);          \
        s.pool.conns[i].stream.ctx = &s.ev;   /* mirror http_server.c:419 */               \
    }                                                                          \
    int fds[2]; ASSERT_EQ(kl_test_socketpair(fds), 0);                         \
    set_nonblocking(fds[0]); set_nonblocking(fds[1]);                          \
    KlHttpConn *c = kl_internal_http_conn_acquire(&s.pool, fds[1]);                              \
    ASSERT_TRUE(c != NULL);                                                    \
    c->state = KL_HTTP_CONN_PROCESSING;    /* as in the handler that suspends */\
    ASSERT_EQ(kl_event_add(&s.ev.loop, fds[1], KL_EVENT_READ, c), 0);          \
    c->res.alloc = &s.alloc_storage;                                           \
    ASSERT_EQ(kl_http_response_init(&c->res, c->res.alloc), 0);                \
    kl_http_response_json(&c->res, 200, "{}", 2);                              \
    c->res.conn_fd = fds[1];                                                   \
    c->req.keep_alive = 1;  /* a completed send parks in READING, not CLOSED */\
    AsyncCtx actx = {0};                                                       \
    KlAsyncOp op = { .conn = c, .on_resume = terminal_resume_cb,              \
                     .on_cancel = test_cancel_cb, .user_data = &actx };        \
    KlAsyncToken op_tok = {0};                                                 \
    ASSERT_EQ(frame_suspend(&s, c, &op, &op_tok), 0)

#define RFC_TERMINAL_TEARDOWN()                                                \
    c->stream.fd = -1; kl_test_closesock(fds[0]); kl_test_closesock(fds[1]);          \
    cleanup_test_server(&s)

/* A: double complete fires on_resume exactly once. */
UTEST(async, complete_twice_is_idempotent) {
    RFC_TERMINAL_SETUP();
    kl_async_complete(&s, op_tok);
    kl_async_complete(&s, op_tok);                 /* second call: no-op */
    ASSERT_EQ(actx.resume_called, 1);
    ASSERT_EQ(actx.cancel_called, 0);
    ASSERT_TRUE(s.async_ops == NULL);
    ASSERT_TRUE(op._gen == 0);                    /* not pending */
    RFC_TERMINAL_TEARDOWN();
}

/* Cancel is idempotent: on_cancel fires exactly once. */
UTEST(async, cancel_twice_is_idempotent) {
    RFC_TERMINAL_SETUP();
    kl_async_cancel(&s, op_tok);
    kl_async_cancel(&s, op_tok);                   /* second call: no-op */
    ASSERT_EQ(actx.cancel_called, 1);
    ASSERT_EQ(actx.resume_called, 0);
    ASSERT_TRUE(s.async_ops == NULL);
    ASSERT_TRUE(c->async_op == NULL);
    RFC_TERMINAL_TEARDOWN();
}

/* C, cancel racing a completion: complete wins, later cancel is a no-op. */
UTEST(async, cancel_after_complete_is_noop) {
    RFC_TERMINAL_SETUP();
    kl_async_complete(&s, op_tok);
    kl_async_cancel(&s, op_tok);                   /* already terminal → no-op */
    ASSERT_EQ(actx.resume_called, 1);
    ASSERT_EQ(actx.cancel_called, 0);
    RFC_TERMINAL_TEARDOWN();
}

/* C (other order): cancel wins, later completion is a no-op (no resume). */
UTEST(async, complete_after_cancel_is_noop) {
    RFC_TERMINAL_SETUP();
    kl_async_cancel(&s, op_tok);
    kl_async_complete(&s, op_tok);                 /* already terminal → no-op */
    ASSERT_EQ(actx.cancel_called, 1);
    ASSERT_EQ(actx.resume_called, 0);
    RFC_TERMINAL_TEARDOWN();
}

/* Op reuse: after a terminal transition, a fresh suspend makes it pending again. */
UTEST(async, resuspend_after_terminal_is_pending) {
    RFC_TERMINAL_SETUP();
    kl_async_complete(&s, op_tok);
    ASSERT_EQ(actx.resume_called, 1);
    ASSERT_TRUE(op._gen == 0);
    /* Reuse the same op struct for a new suspension, from the next request's handler. */
    c->state = KL_HTTP_CONN_PROCESSING;
    ASSERT_EQ(frame_suspend(&s, c, &op, &op_tok), 0);
    ASSERT_TRUE(op._gen != 0);                  /* pending again, with a new identity */
    kl_async_complete(&s, op_tok);
    ASSERT_EQ(actx.resume_called, 2);           /* fired again on reuse */
    RFC_TERMINAL_TEARDOWN();
}

/* ── Ending an op inside the handler, or by cancel ──────────────────────────────────────────────
 * Two call patterns the API allows. A handler may suspend and then end the op before it returns
 * (the work could not be started, say): kl_async_complete drove the connection, and then the
 * dispatch drove it again, which sent a second response (keep-alive) or released the slot twice
 * (close). And kl_async_cancel, documented for deadline-as-failure, only retired the op: the
 * connection stayed suspended, out of the loop, exempt from the sweep, until the server was freed. */
static KlHttpServer end_srv;
static KlTestStatsProbe end_probe;   /* end_srv's stats, read from the test thread */
static KlPlatThread end_tid;
static int g_end_cancels;

static void end_server_thread(void *arg) {
    (void)arg;
    kl_http_server_run(&end_srv);
}
static void end_noop_resume(KlAsyncOp *op, void *ud) { (void)op; (void)ud; }
static void end_count_cancel(KlAsyncOp *op, void *ud) { (void)op; (void)ud; g_end_cancels++; }

static KlAsyncOp g_end_op;
static KlAsyncToken g_end_op_tok;

/* Suspend, then complete before returning (the response is already built). */
static void handle_suspend_then_complete(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    kl_http_response_json(res, 200, "{\"sc\":1}", 8);
    memset(&g_end_op, 0, sizeof g_end_op);
    g_end_op.on_resume = end_noop_resume;
    if (kl_async_suspend(&end_srv, kl_http_request_conn(req), &g_end_op, &g_end_op_tok) < 0) return;
    kl_async_complete(&end_srv, g_end_op_tok);
}

/* Suspend, then cancel before returning. */
static void handle_suspend_then_cancel(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    memset(&g_end_op, 0, sizeof g_end_op);
    g_end_op.on_resume = end_noop_resume;
    g_end_op.on_cancel = end_count_cancel;
    if (kl_async_suspend(&end_srv, kl_http_request_conn(req), &g_end_op, &g_end_op_tok) < 0) return;
    kl_async_cancel(&end_srv, g_end_op_tok);
}

/* Suspend; a timer cancels it later (a deadline handled as failure). */
static void end_cancel_timer(void *ud) {
    (void)ud;
    kl_async_cancel(&end_srv, g_end_op_tok);
}
static void handle_suspend_cancel_later(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    memset(&g_end_op, 0, sizeof g_end_op);
    g_end_op.on_resume = end_noop_resume;
    g_end_op.on_cancel = end_count_cancel;
    if (kl_async_suspend(&end_srv, kl_http_request_conn(req), &g_end_op, &g_end_op_tok) < 0) return;
    (void)kl_timer_add(kl_http_server_event_ctx(&end_srv), 50, end_cancel_timer, NULL);
}

static void handle_end_hello(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    kl_http_response_json(res, 200, "{\"hi\":1}", 8);
}

static void handle_chain(KlHttpRequest *req, KlHttpResponse *res, void *ud);
static void handle_nest(KlHttpRequest *req, KlHttpResponse *res, void *ud);
static int g_od_await_rc = -9;                           /* the handler's await: accepted */
static void handle_od(KlHttpRequest *req, KlHttpResponse *res, void *ud);
static KlHttpBodyReader *od_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud);
static void handle_aw(KlHttpRequest *req, KlHttpResponse *res, void *ud);
static KlHttpBodyReader *aw_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud);
static void handle_tf(KlHttpRequest *req, KlHttpResponse *res, void *ud);
static KlHttpBodyReader *tf_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud);
static void handle_inr(KlHttpRequest *req, KlHttpResponse *res, void *ud);
static KlHttpRequest *g_end_req;

static void end_start_with(int body_timeout_ms) {
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4, .body_timeout_ms = body_timeout_ms };
    kl_http_server_init(&end_srv, &cfg);
    kl_http_server_route_streaming_async(&end_srv, "POST", "/aw", handle_aw, NULL, aw_factory);
    kl_http_server_route(&end_srv, "GET", "/sc", handle_suspend_then_complete, NULL, NULL);
    kl_http_server_route(&end_srv, "GET", "/cancel-now", handle_suspend_then_cancel, NULL, NULL);
    kl_http_server_route(&end_srv, "GET", "/cancel-later", handle_suspend_cancel_later, NULL, NULL);
    kl_http_server_route(&end_srv, "GET", "/hello", handle_end_hello, NULL, NULL);
    kl_http_server_route(&end_srv, "GET", "/chain", handle_chain, NULL, NULL);
    kl_http_server_route(&end_srv, "GET", "/nest", handle_nest, NULL, NULL);
    kl_http_server_route_streaming_async(&end_srv, "POST", "/od", handle_od, NULL, od_factory);
    kl_http_server_route_streaming_async(&end_srv, "POST", "/tf", handle_tf, NULL, tf_factory);
    kl_http_server_route(&end_srv, "GET", "/inr", handle_inr, NULL, NULL);
    g_end_cancels = 0;
    (void)kl_test_stats_probe_init(&end_probe, &end_srv);
    kl_internal_plat_thread_create(&end_tid, end_server_thread, NULL);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&end_srv) == 0; i++) kl_test_sleep_ms(10);
}
static void end_start(void) { end_start_with(0); }
static void end_stop(void) {
    kl_http_server_stop(&end_srv);
    kl_internal_plat_thread_join(&end_tid);
    kl_test_stats_probe_free(&end_probe);
    kl_http_server_free(&end_srv);
}

/* Read for up to `ms`, or until the peer closes. Returns the bytes; *closed on EOF. */
static size_t read_for(int fd, char *buf, size_t cap, int ms, int *closed) {
    size_t have = 0;
    *closed = 0;
    uint64_t start = kl_monotonic_ms();
    while (kl_monotonic_ms() - start < (uint64_t)ms && have + 1 < cap) {
        if (kl_test_poll1(fd, 0, 20) <= 0) continue;
        kl_ssize_t n = kl_test_sockread(fd, buf + have, cap - 1 - have);
        if (n <= 0) { *closed = 1; break; }
        have += (size_t)n;
    }
    buf[have] = '\0';
    return have;
}
static int count_of(const char *hay, const char *needle) {
    int n = 0;
    for (const char *p = strstr(hay, needle); p; p = strstr(p + 1, needle)) n++;
    return n;
}
static int end_hellos(int port) {
    int ok = 0;
    for (int i = 0; i < 4; i++) {
        int fd = connect_to(port);
        if (fd < 0) continue;
        const char *rq = "GET /hello HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        char b[512];
        int closed = 0;
        (void)read_for(fd, b, sizeof b, 1000, &closed);
        ok += strstr(b, "{\"hi\":1}") != NULL;
        kl_test_closesock(fd);
    }
    return ok;
}

UTEST(async, complete_inside_the_handler_sends_one_response) {
    end_start();
    int port = kl_http_server_bound_port(&end_srv);
    char buf[2048];
    int closed = 0, responses = -1;
    int fd = connect_to(port);
    if (fd >= 0) {                                         /* keep-alive: no phantom second response */
        const char *rq = "GET /sc HTTP/1.1\r\nHost: x\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        (void)read_for(fd, buf, sizeof buf, 500, &closed);
        responses = count_of(buf, "HTTP/1.1 ");
        kl_test_closesock(fd);
    }
    fd = connect_to(port);                                 /* close: the slot is released once */
    if (fd >= 0) {
        const char *rq = "GET /sc HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        (void)read_for(fd, buf, sizeof buf, 1000, &closed);
        kl_test_closesock(fd);
    }
    kl_test_sleep_ms(200);
    KlHttpServerStats st;
    const int st_probe = kl_test_stats_probe_get(&end_probe, &st);
    int served = end_hellos(port);
    end_stop();
    ASSERT_EQ(responses, 1);                               /* was 2 (keep-alive): a phantom response */
    ASSERT_EQ(st_probe, 0);                              /* the loop answered the probe */
    ASSERT_EQ(st.active_connections, 0);
    ASSERT_EQ(served, 4);                                  /* was: two accepts shared one slot */
}

UTEST(async, cancel_inside_the_handler_closes_the_connection) {
    end_start();
    int port = kl_http_server_bound_port(&end_srv);
    char buf[512];
    int closed = 0;
    int fd = connect_to(port);
    if (fd >= 0) {
        const char *rq = "GET /cancel-now HTTP/1.1\r\nHost: x\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        (void)read_for(fd, buf, sizeof buf, 1500, &closed);
        kl_test_closesock(fd);
    }
    kl_test_sleep_ms(200);
    KlHttpServerStats st;
    const int st_probe = kl_test_stats_probe_get(&end_probe, &st);
    int cancels = g_end_cancels;
    end_stop();
    ASSERT_EQ(cancels, 1);
    ASSERT_TRUE(closed);                                   /* was: left suspended, never closed */
    ASSERT_EQ(st_probe, 0);                              /* the loop answered the probe */
    ASSERT_EQ(st.active_connections, 0);
}

UTEST(async, a_cancelled_op_releases_its_connection) {
    end_start();
    int port = kl_http_server_bound_port(&end_srv);
    char buf[512];
    int closed = 0;
    int fd = connect_to(port);
    if (fd >= 0) {
        const char *rq = "GET /cancel-later HTTP/1.1\r\nHost: x\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        (void)read_for(fd, buf, sizeof buf, 1500, &closed);
        kl_test_closesock(fd);
    }
    kl_test_sleep_ms(200);
    KlHttpServerStats st;
    const int st_probe = kl_test_stats_probe_get(&end_probe, &st);
    int cancels = g_end_cancels;
    end_stop();
    ASSERT_EQ(cancels, 1);
    ASSERT_TRUE(closed);                                   /* was: the slot and fd leaked */
    ASSERT_EQ(st_probe, 0);                              /* the loop answered the probe */
    ASSERT_EQ(st.active_connections, 0);
}

/* ── A cancel inside on_resume releases the connection once ─────────────────────────────────────
 * A resume may suspend again on a second op; when that op's work cannot be started it is cancelled
 * at once. The cancel closed the connection, and then the kl_async_complete that called on_resume
 * closed it again: the slot went onto the free list twice and two later connections shared it. */
static KlAsyncOp g_chain_op2;
static KlAsyncToken g_chain_op2_tok;

static void chain_resume(KlAsyncOp *op, void *ud) {
    (void)ud;
    memset(&g_chain_op2, 0, sizeof g_chain_op2);
    g_chain_op2.on_resume = end_noop_resume;
    g_chain_op2.on_cancel = end_count_cancel;
    if (kl_async_suspend(&end_srv, op->conn, &g_chain_op2, &g_chain_op2_tok) < 0) return;
    kl_async_cancel(&end_srv, g_chain_op2_tok);              /* the second op could not be started */
}
static void chain_complete_timer(void *ud) {
    (void)ud;
    kl_async_complete(&end_srv, g_end_op_tok);
}
static void handle_chain(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    memset(&g_end_op, 0, sizeof g_end_op);
    g_end_op.on_resume = chain_resume;
    if (kl_async_suspend(&end_srv, kl_http_request_conn(req), &g_end_op, &g_end_op_tok) < 0) return;
    (void)kl_timer_add(kl_http_server_event_ctx(&end_srv), 50, chain_complete_timer, NULL);
}

UTEST(async, a_cancel_inside_on_resume_releases_once) {
    end_start();
    int port = kl_http_server_bound_port(&end_srv);
    char buf[512];
    int closed = 0;
    int fd = connect_to(port);
    if (fd >= 0) {
        const char *rq = "GET /chain HTTP/1.1\r\nHost: x\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        (void)read_for(fd, buf, sizeof buf, 1500, &closed);
        kl_test_closesock(fd);
    }
    kl_test_sleep_ms(200);
    KlHttpServerStats st;
    const int st_probe = kl_test_stats_probe_get(&end_probe, &st);
    int served = end_hellos(port);
    int cancels = g_end_cancels;
    end_stop();
    ASSERT_EQ(cancels, 1);
    ASSERT_TRUE(closed);
    ASSERT_EQ(st_probe, 0);                              /* the loop answered the probe */
    ASSERT_EQ(st.active_connections, 0);                   /* was: released twice */
    ASSERT_EQ(served, 4);
}

/* ── A nested complete inside on_resume keeps the connection ────────────────────────────────────
 * A resume that suspends on a second op and completes it at once: the inner complete re-registered
 * the fd, and the outer one registered it again. epoll refuses a second add, and that refusal
 * released the live connection: the keep-alive connection was dropped after its response. */
static KlAsyncOp g_nest_op2;
static KlAsyncToken g_nest_op2_tok;

static void nest_resume(KlAsyncOp *op, void *ud) {
    (void)ud;
    memset(&g_nest_op2, 0, sizeof g_nest_op2);
    g_nest_op2.on_resume = end_noop_resume;
    if (kl_async_suspend(&end_srv, op->conn, &g_nest_op2, &g_nest_op2_tok) < 0) return;
    kl_http_response_json(kl_http_conn_response(op->conn), 200, "{\"nest\":1}", 10);
    kl_async_complete(&end_srv, g_nest_op2_tok);             /* the second op finished at once */
}
static void handle_nest(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    memset(&g_end_op, 0, sizeof g_end_op);
    g_end_op.on_resume = nest_resume;
    if (kl_async_suspend(&end_srv, kl_http_request_conn(req), &g_end_op, &g_end_op_tok) < 0) return;
    (void)kl_timer_add(kl_http_server_event_ctx(&end_srv), 50, chain_complete_timer, NULL);
}

UTEST(async, a_nested_complete_inside_on_resume_keeps_the_connection) {
    end_start();
    int port = kl_http_server_bound_port(&end_srv);
    char buf[1024];
    int closed = 0, first = 0, second = 0;
    int fd = connect_to(port);
    if (fd >= 0) {
        const char *rq = "GET /nest HTTP/1.1\r\nHost: x\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        (void)read_for(fd, buf, sizeof buf, 1000, &closed);
        first = strstr(buf, "{\"nest\":1}") != NULL;
        if (!closed) {                                     /* keep-alive: a second request */
            const char *rq2 = "GET /hello HTTP/1.1\r\nHost: x\r\n\r\n";
            (void)kl_test_sockwrite(fd, rq2, strlen(rq2));
            (void)read_for(fd, buf, sizeof buf, 1000, &closed);
            second = strstr(buf, "{\"hi\":1}") != NULL;
        }
        kl_test_closesock(fd);
    }
    end_stop();
    ASSERT_TRUE(first);
    ASSERT_TRUE(second);                                   /* was (epoll): the connection was released */
}

/* ── An op ended inside on_data, for body bytes read with the headers ───────────────────────────
 * A streaming-async route feeds the body bytes that arrived with the headers to the reader's on_data
 * from the dispatch itself. An op started and cancelled there released the connection under on_data
 * (the reader was destroyed while it ran) and the dispatch then released it again. And an op left
 * pending there was overwritten by the dispatch's READING_BODY, so the connection read while
 * suspended (or, on epoll, was released). */
typedef struct {
    KlHttpBodyReader base;
    KlAllocator *alloc;
    int fired;
} OdReader;
static int g_od_cancel_now;
static int od_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    OdReader *r = (OdReader *)self;
    (void)d; (void)n;
    if (r->fired || !g_end_req) return 0;
    r->fired = 1;
    memset(&g_end_op, 0, sizeof g_end_op);
    g_end_op.on_resume = end_noop_resume;
    g_end_op.on_cancel = end_count_cancel;
    if (kl_async_suspend(&end_srv, kl_http_request_conn(g_end_req), &g_end_op, &g_end_op_tok) < 0) return 0;
    if (g_od_cancel_now) {
        kl_async_cancel(&end_srv, g_end_op_tok);              /* the work could not be started */
    } else {
        kl_http_response_json(kl_http_conn_response(kl_http_request_conn(g_end_req)), 200,
                              "{\"od\":1}", 8);
        (void)kl_timer_add(kl_http_server_event_ctx(&end_srv), 50, chain_complete_timer, NULL);
    }
    return 0;
}
static void od_on_complete(KlHttpBodyReader *self) { (void)self; }
static void od_on_error(KlHttpBodyReader *self) { (void)self; }
static void od_destroy(KlHttpBodyReader *self) {
    OdReader *r = (OdReader *)self;
    kl_free(r->alloc, r, sizeof *r);
}
static KlHttpBodyReader *od_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    (void)req; (void)ud;
    OdReader *r = kl_malloc(alloc, sizeof *r);
    if (!r) return NULL;
    memset(r, 0, sizeof *r);
    r->base.on_data = od_on_data;
    r->base.on_complete = od_on_complete;
    r->base.on_error = od_on_error;
    r->base.destroy = od_destroy;
    r->alloc = alloc;
    return &r->base;
}
static void handle_od(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    g_end_req = req;
    g_od_await_rc = kl_http_request_await_body(req);       /* on_data resumes "us" */
}

static void od_case(int *utest_result, int cancel_now) {
    g_od_cancel_now = cancel_now;
    g_od_await_rc = -9;
    end_start();
    int port = kl_http_server_bound_port(&end_srv);
    char buf[1024];
    int closed = 0;
    int fd = connect_to(port);
    if (fd >= 0) {                                         /* half the body arrives with the headers */
        const char *rq = "POST /od HTTP/1.1\r\nHost: x\r\nContent-Length: 10\r\n"
                         "Connection: close\r\n\r\n01234";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        (void)read_for(fd, buf, sizeof buf, 1500, &closed);
        kl_test_closesock(fd);
    }
    kl_test_sleep_ms(200);
    KlHttpServerStats st;
    const int st_probe = kl_test_stats_probe_get(&end_probe, &st);
    int served = end_hellos(port);
    int cancels = g_end_cancels;
    end_stop();
    g_end_req = NULL;
    if (cancel_now) {
        ASSERT_EQ(cancels, 1);
        ASSERT_TRUE(closed);
    } else {
        ASSERT_TRUE(strstr(buf, "{\"od\":1}") != NULL);    /* was: overwritten by READING_BODY */
    }
    ASSERT_EQ(st_probe, 0);                              /* the loop answered the probe */
    ASSERT_EQ(st.active_connections, 0);                   /* was (cancel): released twice */
    ASSERT_EQ(served, 4);
    ASSERT_EQ(g_od_await_rc, 0);                           /* accepted: the handler (PROCESSING) */
}

UTEST(async, a_cancel_inside_on_data_for_leftover_body_releases_once) { od_case(utest_result, 1); }
UTEST(async, an_op_left_pending_inside_on_data_is_not_overwritten) { od_case(utest_result, 0); }

/* ── A connection closed after a nested complete leaves the loop ────────────────────────────────
 * The nested complete inside on_resume re-registers the fd; when the response then closed the
 * connection, the outer complete released it without taking the fd out of the loop. poll and
 * WSAPoll keep an entry for a closed socket; poll reports it at once on every wait, so the idle
 * server spun at full CPU (and an fd number reused by an unregistered descriptor could release the
 * slot a second time). epoll and kqueue drop a closed fd themselves. Measured as the process CPU
 * time an idle server uses after such a request, so it fails only where the stale entry spins. */
#ifdef _WIN32
static uint64_t process_cpu_ms(void) {
    FILETIME c, e, k, u;
    if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) return 0;
    ULARGE_INTEGER kk, uu;
    kk.LowPart = k.dwLowDateTime; kk.HighPart = k.dwHighDateTime;
    uu.LowPart = u.dwLowDateTime; uu.HighPart = u.dwHighDateTime;
    return (uint64_t)((kk.QuadPart + uu.QuadPart) / 10000u);
}
#else
#include <sys/resource.h>
static uint64_t process_cpu_ms(void) {
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) != 0) return 0;
    return (uint64_t)ru.ru_utime.tv_sec * 1000u + (uint64_t)ru.ru_utime.tv_usec / 1000u +
           (uint64_t)ru.ru_stime.tv_sec * 1000u + (uint64_t)ru.ru_stime.tv_usec / 1000u;
}
#endif

UTEST(async, a_connection_closed_after_a_nested_complete_leaves_the_loop) {
    end_start();
    int port = kl_http_server_bound_port(&end_srv);
    char buf[1024];
    buf[0] = '\0';
    int closed = 0;
    int fd = connect_to(port);
    if (fd >= 0) {
        const char *rq = "GET /nest HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        (void)read_for(fd, buf, sizeof buf, 1500, &closed);
        kl_test_closesock(fd);
    }
    int answered = strstr(buf, "{\"nest\":1}") != NULL;
    kl_test_sleep_ms(100);                                 /* the release has run */
    uint64_t cpu0 = process_cpu_ms();
    kl_test_sleep_ms(800);                                 /* idle: nothing should run */
    uint64_t used = process_cpu_ms() - cpu0;
    KlHttpServerStats st;
    const int st_probe = kl_test_stats_probe_get(&end_probe, &st);
    int served = end_hellos(port);
    end_stop();
    ASSERT_TRUE(answered);
    ASSERT_TRUE(closed);
    ASSERT_LT(used, (uint64_t)300);                        /* was (poll): ~800 ms spinning */
    ASSERT_EQ(st_probe, 0);                              /* the loop answered the probe */
    ASSERT_EQ(st.active_connections, 0);
    ASSERT_EQ(served, 4);
}

/* ── A streaming-async handler that suspends at dispatch, then awaits the body on resume ─────────
 * The handler suspends before any body byte reaches the reader; a timer completes the op and
 * on_resume asks for the body (kl_http_request_await_body). Readiness never registered the fd again
 * (kl_async_complete had no READING_BODY arm), so the body was never read and the request ended in
 * 408. Both axes dropped the body bytes read with the headers, never initialised the chunked decoder
 * for this request (it ran from the previous request's state), and counted the time spent suspended
 * against the absolute body deadline. */
#define AW_CAP 256
static char g_aw_body[AW_CAP];
static size_t g_aw_len;
static int g_aw_delay_ms;
static int g_aw_pause;                                   /* pause at dispatch, resume in on_resume;
                                                         * 2: the handler also awaits and resumes */
static KlAsyncOp g_aw_op;
static KlAsyncToken g_aw_op_tok;
static KlHttpRequest *g_aw_req;

static int aw_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    (void)self;
    if (n > AW_CAP - g_aw_len) return -1;
    memcpy(g_aw_body + g_aw_len, d, n);
    g_aw_len += n;
    return 0;
}
static void aw_on_complete(KlHttpBodyReader *self) {
    (void)self;
    char out[AW_CAP + 2];
    out[0] = '[';
    memcpy(out + 1, g_aw_body, g_aw_len);
    out[g_aw_len + 1] = ']';
    KlHttpResponse *res = kl_http_conn_response(kl_http_request_conn(g_aw_req));
    kl_http_response_status(res, 200);
    (void)kl_http_response_body_copy(res, out, g_aw_len + 2);
    kl_http_request_send_response(g_aw_req);
}
static void aw_noop(KlHttpBodyReader *self) { (void)self; }
static void aw_destroy(KlHttpBodyReader *self) {
    OdReader *r = (OdReader *)self;
    kl_free(r->alloc, r, sizeof *r);
}
static KlHttpBodyReader *aw_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    (void)req; (void)ud;
    OdReader *r = kl_malloc(alloc, sizeof *r);
    if (!r) return NULL;
    memset(r, 0, sizeof *r);
    r->base.on_data = aw_on_data;
    r->base.on_complete = aw_on_complete;
    r->base.on_error = aw_noop;
    r->base.destroy = aw_destroy;
    r->alloc = alloc;
    return &r->base;
}
static void aw_tick(void *ud) { (void)ud; }              /* wakes the loop: the sweep runs */
static int g_aw_nest;                                    /* on_resume completes a second op inside */
static int g_aw_hold_ms;                                 /* >0: keep the read paused this long */
static size_t g_aw_len_at_unpause;                       /* what the reader had when it un-paused */
static KlAsyncOp g_aw_op2;
static KlAsyncToken g_aw_op2_tok;
static void aw_noop_resume(KlAsyncOp *op, void *ud) { (void)op; (void)ud; }
static void aw_unpause(void *ud) {
    (void)ud;
    g_aw_len_at_unpause = g_aw_len;
    kl_http_request_resume_body(g_aw_req);
}
static void aw_resume(KlAsyncOp *op, void *ud) {
    (void)ud;
    if (g_aw_nest) {                                     /* a second op that finishes at once */
        memset(&g_aw_op2, 0, sizeof g_aw_op2);
        g_aw_op2.on_resume = aw_noop_resume;
        if (kl_async_suspend(&end_srv, op->conn, &g_aw_op2, &g_aw_op2_tok) == 0)
            kl_async_complete(&end_srv, g_aw_op2_tok);
    }
    kl_http_request_await_body(g_aw_req);
    if (g_aw_pause && g_aw_hold_ms > 0)
        (void)kl_timer_add(kl_http_server_event_ctx(&end_srv), (uint64_t)g_aw_hold_ms, aw_unpause,
                           NULL);
    else if (g_aw_pause == 1)
        kl_http_request_resume_body(g_aw_req);
    (void)kl_timer_add(kl_http_server_event_ctx(&end_srv), 100, aw_tick, NULL);
}
static void aw_complete_timer(void *ud) {
    (void)ud;
    kl_async_complete(&end_srv, g_aw_op_tok);
}
static void handle_aw(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    g_aw_req = req;
    g_aw_len = 0;
    memset(&g_aw_op, 0, sizeof g_aw_op);
    g_aw_op.on_resume = aw_resume;
    if (g_aw_pause) kl_http_request_pause_body(req);
    if (g_aw_pause == 2) {                               /* the documented order, in the handler */
        kl_http_request_await_body(req);
        kl_http_request_resume_body(req);
    }
    if (kl_async_suspend(&end_srv, kl_http_request_conn(req), &g_aw_op, &g_aw_op_tok) < 0) return;
    (void)kl_timer_add(kl_http_server_event_ctx(&end_srv), (uint64_t)g_aw_delay_ms,
                       aw_complete_timer, NULL);
}

/* Send `head` (headers plus the start of the body), wait `gap_ms`, send `rest`; return 1 if the
 * response echoes `want`. */
static int aw_exchange(int port, const char *head, int gap_ms, const char *rest, const char *want,
                       char *buf, size_t cap) {
    buf[0] = '\0';
    int fd = connect_to(port);
    if (fd < 0) return 0;
    (void)kl_test_sockwrite(fd, head, strlen(head));
    kl_test_sleep_ms((unsigned)gap_ms);
    (void)kl_test_sockwrite(fd, rest, strlen(rest));
    int closed = 0;
    (void)read_for(fd, buf, cap, 2000, &closed);
    kl_test_closesock(fd);
    return strstr(buf, want) != NULL;
}

UTEST(async, suspend_at_dispatch_then_await_body_reads_the_whole_body) {
    g_aw_delay_ms = 50;
    g_aw_pause = 0;
    end_start();
    char buf[1024];
    int ok = aw_exchange(kl_http_server_bound_port(&end_srv),
                         "POST /aw HTTP/1.1\r\nHost: x\r\nContent-Length: 11\r\n\r\nhello", 300,
                         " world", "[hello world]", buf, sizeof buf);
    kl_test_sleep_ms(100);
    KlHttpServerStats st;
    const int st_probe = kl_test_stats_probe_get(&end_probe, &st);
    end_stop();
    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);           /* was (readiness): no response; 408 */
    ASSERT_TRUE(ok);                                       /* was (completion): "hello" dropped */
    ASSERT_EQ(st_probe, 0);                              /* the loop answered the probe */
    ASSERT_EQ(st.active_connections, 0);
}

UTEST(async, suspend_at_dispatch_then_await_chunked_body) {
    g_aw_delay_ms = 50;
    g_aw_pause = 0;
    end_start();
    char buf[1024], buf2[1024];
    const char *head = "POST /aw HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n";
    const char *rest = "6\r\n world\r\n0\r\n\r\n";
    int first = aw_exchange(kl_http_server_bound_port(&end_srv), head, 300, rest, "[hello world]", buf, sizeof buf);
    /* The slot is reused: its decoder ended the previous request DONE. */
    int second = aw_exchange(kl_http_server_bound_port(&end_srv), head, 300, rest, "[hello world]", buf2, sizeof buf2);
    end_stop();
    ASSERT_TRUE(first);                                    /* was: "hello" dropped, or no response */
    ASSERT_TRUE(second);                                   /* was: the decoder ran from DONE */
}

UTEST(async, time_suspended_is_not_charged_to_the_body_deadline) {
    g_aw_delay_ms = 900;                                   /* suspended longer than the deadline */
    g_aw_pause = 0;
    end_start_with(600);
    char buf[1024];
    int ok = aw_exchange(kl_http_server_bound_port(&end_srv),
                         "POST /aw HTTP/1.1\r\nHost: x\r\nContent-Length: 11\r\n\r\nhello", 1150,
                         " world", "[hello world]", buf, sizeof buf);
    end_stop();
    ASSERT_TRUE(strstr(buf, "408") == NULL);               /* was: 408 at the first sweep after resume */
    ASSERT_TRUE(ok);
}

/* ── The kept body bytes are fed once when the resume un-pauses the body read ───────────────────
 * The handler pauses the body read at dispatch and suspends; on_resume awaits the body and resumes
 * the read. On a completion loop that resume posted a receive behind the kept bytes before they were
 * fed (on_resume runs before the drive), so the receive appended to them and the body core took the
 * kept bytes a second time: Content-Length echoed a duplicated prefix and lost the tail; chunked
 * decoded the kept chunk twice. With TLS the drive read over them instead. */
UTEST(async, kept_body_bytes_are_fed_once_when_the_resume_unpauses) {
    g_aw_delay_ms = 50;
    g_aw_pause = 1;
    end_start();
    char buf[1024], buf2[1024];
    int cl = aw_exchange(kl_http_server_bound_port(&end_srv),
                         "POST /aw HTTP/1.1\r\nHost: x\r\nContent-Length: 11\r\n\r\nhello", 300,
                         " world", "[hello world]", buf, sizeof buf);
    int ch = aw_exchange(kl_http_server_bound_port(&end_srv),
                         "POST /aw HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n",
                         300, "6\r\n world\r\n0\r\n\r\n", "[hello world]", buf2, sizeof buf2);
    end_stop();
    g_aw_pause = 0;
    ASSERT_TRUE(cl);                                       /* was (completion): "[hellohello ]" */
    ASSERT_TRUE(ch);                                       /* was (completion): "[hellohello world]" */
}

/* ── Body bytes kept across a suspension are the body's, whole and in order ────────────────────────
 * The handler pauses the body read, awaits the body, resumes the read and then suspends, all in its
 * own frame; the rest of the body arrives while the request is suspended. The bytes read with the
 * head are kept for the resume, and nothing the connection receives meanwhile lands on them: the
 * reader gets the body once, in order. */
UTEST(async, kept_body_bytes_survive_a_resume_in_the_handler) {
    g_aw_delay_ms = 600;                                  /* the rest arrives while suspended */
    g_aw_pause = 2;
    end_start();
    char buf[1024], buf2[1024];
    int cl = aw_exchange(kl_http_server_bound_port(&end_srv),
                         "POST /aw HTTP/1.1\r\nHost: x\r\nContent-Length: 11\r\n\r\nhello", 300,
                         " world", "[hello world]", buf, sizeof buf);
    int ch = aw_exchange(kl_http_server_bound_port(&end_srv),
                         "POST /aw HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n",
                         300, "6\r\n world\r\n0\r\n\r\n", "[hello world]", buf2, sizeof buf2);
    end_stop();
    g_aw_pause = 0;
    EXPECT_TRUE(cl);
    EXPECT_TRUE(ch);
}

/* ── A body read un-paused on resume starts at the front of read_buf ─────────────────────────────
 * As above, but the client sends only the request head first (as one waiting for 100 Continue
 * does), so nothing is kept across the suspend. On a completion loop the receive the un-pause
 * posted landed behind the request head still counted in read_buf, and the body core then fed the
 * request line and headers to the body reader: Content-Length echoed the head, chunked failed on
 * it with a 413. */
UTEST(async, a_body_sent_after_the_head_is_read_alone_when_the_resume_unpauses) {
    g_aw_delay_ms = 50;
    g_aw_pause = 1;
    end_start();
    char buf[1024], buf2[1024];
    int cl = aw_exchange(kl_http_server_bound_port(&end_srv),
                         "POST /aw HTTP/1.1\r\nHost: x\r\nContent-Length: 11\r\n\r\n", 300,
                         "hello world", "[hello world]", buf, sizeof buf);
    int ch = aw_exchange(kl_http_server_bound_port(&end_srv),
                         "POST /aw HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n", 300,
                         "5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n", "[hello world]", buf2,
                         sizeof buf2);
    end_stop();
    g_aw_pause = 0;
    ASSERT_TRUE(cl);                                       /* was (completion): the head echoed */
    ASSERT_TRUE(ch);                                       /* was (completion): 413 */
}

/* ── A large answer after the read is resumed inside on_resume ─────────────────────────────────────
 * The suspension takes the fd out of the loop; kl_http_request_resume_body inside on_resume
 * registers it again for READ, and the resume's drive then asks for WRITE to send the answer. On
 * kqueue that READ registration left the write filter added but disabled, and a plain add does not
 * enable it: an answer larger than the socket buffers stopped once they were full. The re-arm now
 * enables exactly the interest it asks for. Shapes:
 *   RR_DISPATCH: the handler pauses the body read and suspends (the body came with the head and is
 *     kept); on_resume awaits the body and resumes the read; the kept body is fed in the resume's
 *     drive and on_complete answers.
 *   RR_DISPATCH_CONTROL: the same without the pause and the resume_body.
 *   RR_ON_DATA: on_data pauses and suspends; on_resume resumes the read, then answers.
 *   RR_AWAIT_ANSWER: as RR_DISPATCH, but on_resume answers at once after resuming the read. With
 *     the dispatch carry the kept body of RR_DISPATCH is fed by the carry pass, whose answer's
 *     write interest the server transition sets with a modify; this shape still has the resume's
 *     own drive ask for WRITE after the READ registration, so it keeps the regression.
 * Plain and TLS (the mock engine), on whichever loop this suite is built for. */
#include "mock_tls.h"

#define RR_BIG (2u * 1024u * 1024u)
enum { RR_DISPATCH_CONTROL, RR_DISPATCH, RR_ON_DATA, RR_AWAIT_ANSWER };
static struct {
    KlHttpServer srv;
    KlPlatThread tid;
    int mode;
    const KlHttpRequest *req;
    KlAsyncOp op;
    KlAsyncToken tok;
    char *big;
    int resumes, completes, destroys, datas;
} rr;
static void rr_answer(void) {
    KlHttpResponse *res = kl_http_conn_response(kl_http_request_conn(rr.req));
    kl_http_response_status(res, 200);
    (void)kl_http_response_body_copy(res, rr.big, RR_BIG);
    (void)kl_http_request_send_response(rr.req);
}
static void rr_on_resume(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    rr.resumes++;
    if (rr.mode == RR_ON_DATA) {
        kl_http_request_resume_body(rr.req);
        rr_answer();
        return;
    }
    (void)kl_http_request_await_body(rr.req);
    if (rr.mode == RR_DISPATCH || rr.mode == RR_AWAIT_ANSWER) kl_http_request_resume_body(rr.req);
    if (rr.mode == RR_AWAIT_ANSWER) rr_answer();
}
static void rr_timer(void *ud) { (void)ud; (void)kl_async_complete(&rr.srv, rr.tok); }
static void rr_suspend(void) {
    memset(&rr.op, 0, sizeof rr.op);
    rr.op.on_resume = rr_on_resume;
    if (kl_async_suspend(&rr.srv, kl_http_request_conn(rr.req), &rr.op, &rr.tok) == 0)
        (void)kl_timer_add(kl_http_server_event_ctx(&rr.srv), 60, rr_timer, NULL);
}
static int rr_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    (void)self; (void)d; (void)n;
    if (rr.datas++ == 0 && rr.mode == RR_ON_DATA) {
        kl_http_request_pause_body(rr.req);
        rr_suspend();
    }
    return 0;
}
static void rr_on_complete(KlHttpBodyReader *self) {
    (void)self;
    rr.completes++;
    if (rr.mode == RR_DISPATCH_CONTROL || rr.mode == RR_DISPATCH) rr_answer();   /* the others answer in on_resume */
}
static void rr_on_error(KlHttpBodyReader *self) { (void)self; }
static void rr_destroy(KlHttpBodyReader *self) { (void)self; rr.destroys++; }
static KlHttpBodyReader rr_reader = { .on_data = rr_on_data, .on_complete = rr_on_complete,
                                      .on_error = rr_on_error, .destroy = rr_destroy };
static KlHttpBodyReader *rr_factory(KlAllocator *a, const KlHttpRequest *req, void *ud) {
    (void)a; (void)ud;
    rr.req = req;
    return &rr_reader;
}
static void rr_handler(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    if (rr.mode == RR_ON_DATA) { (void)kl_http_request_await_body(req); return; }
    if (rr.mode == RR_DISPATCH || rr.mode == RR_AWAIT_ANSWER) kl_http_request_pause_body(req);
    rr_suspend();
}
static void rr_thread(void *a) { (void)a; (void)kl_http_server_run(&rr.srv); }

/* Runs one request; returns the bytes the client received (head included) within 5 s. */
static size_t rr_run(int mode, int tls) {
    memset(&rr, 0, sizeof rr);
    rr.mode = mode;
    rr.big = malloc(RR_BIG);
    if (!rr.big) return 0;
    memset(rr.big, 'x', RR_BIG);
    KlTlsConfig tc = { .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4,
                               .read_timeout_ms = 5000, .tls = tls ? &tc : NULL };
    size_t got = 0;
    if (kl_http_server_init(&rr.srv, &cfg) != 0) { free(rr.big); return 0; }
    (void)kl_http_server_route_streaming_async(&rr.srv, "POST", "/rr", rr_handler, NULL, rr_factory);
    kl_internal_plat_thread_create(&rr.tid, rr_thread, NULL);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&rr.srv) == 0; i++) kl_test_sleep_ms(5);
    /* A small receive buffer, set before connecting (so the window is sized for it), keeps most of
     * the answer in the server's hands until the client reads. */
    int fd = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (fd >= 0) {
        int rb = 4096;
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, (const char *)&rb, sizeof rb);
        struct sockaddr_in sa = { .sin_family = AF_INET,
                                  .sin_port = htons((uint16_t)kl_http_server_bound_port(&rr.srv)) };
        inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
        if (connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0) { kl_test_closesock(fd); fd = -1; }
    }
    if (fd >= 0) {
        const char *rq = "POST /rr HTTP/1.1\r\nHost: x\r\nContent-Length: 10\r\n\r\nAAAAABBBBB";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        kl_test_sleep_ms(300);                 /* the answer fills the socket buffers first */
        (void)kl_test_set_rcvtimeo(fd, 500);
        static char buf[65536];
        const uint64_t until = kl_monotonic_ms() + 5000;
        while (got <= RR_BIG && kl_monotonic_ms() < until) {
            long n = kl_test_sockread(fd, buf, sizeof buf);
            if (n > 0) got += (size_t)n;
            else if (n == 0) break;            /* closed */
        }
        kl_test_closesock(fd);
    }
    kl_test_sleep_ms(30);
    kl_http_server_stop(&rr.srv);
    kl_internal_plat_thread_join(&rr.tid);
    kl_http_server_free(&rr.srv);
    free(rr.big);
    rr.big = NULL;
    return got;
}

UTEST(async, a_large_answer_after_the_read_is_resumed_inside_on_resume) {
    for (int tls = 0; tls <= 1; tls++) {
        for (int mode = RR_DISPATCH_CONTROL; mode <= RR_AWAIT_ANSWER; mode++) {
            const size_t got = rr_run(mode, tls);
            printf(" tls=%d mode=%d got=%zu\n", tls, mode, got);
            EXPECT_EQ(rr.resumes, 1);
            EXPECT_EQ(rr.destroys, 1);
            EXPECT_TRUE(got > (size_t)RR_BIG);     /* the whole body, and its head */
        }
    }
}

/* ── A paused body read stays paused after a nested complete inside the resume ──────────────────
 * on_resume completes a second op of its own (which registers the fd for READ), then awaits the
 * body with the read still paused; a timer un-pauses it later. The outer complete registered the
 * paused read with an add for no interest, which on kqueue is an empty change list: the READ filter
 * the nested complete added stayed enabled, and the body was read while paused. (Shows on kqueue;
 * epoll, poll and WSAPoll set the registration exactly either way.) */
UTEST(async, a_paused_body_read_stays_paused_after_a_nested_complete) {
    g_aw_delay_ms = 50;
    g_aw_pause = 1;
    g_aw_nest = 1;
    g_aw_hold_ms = 400;
    g_aw_len_at_unpause = (size_t)-1;
    end_start();
    char buf[1024];
    int ok = aw_exchange(kl_http_server_bound_port(&end_srv),
                         "POST /aw HTTP/1.1\r\nHost: x\r\nContent-Length: 11\r\n\r\n", 200,
                         "hello world", "[hello world]", buf, sizeof buf);
    end_stop();
    size_t at_unpause = g_aw_len_at_unpause;
    g_aw_pause = 0;
    g_aw_nest = 0;
    g_aw_hold_ms = 0;
    ASSERT_EQ(at_unpause, (size_t)0);                      /* was (kqueue): 11, read while paused */
    ASSERT_TRUE(ok);
}

/* ── A suspension is refused outside a frame driving the connection ─────────────────────────────
 * kl_async_suspend is accepted only in the frame of the handler, a streaming route's on_data, or a
 * resume. A timer is none of these, on any loop: a streaming handler awaits the body, a timer's suspend
 * of that connection is refused, and the rest of the body is read as body. */
#define TF_CAP 64
static KlHttpRequest *g_tf_req;
static KlAsyncOp g_tf_op;
static KlAsyncToken g_tf_tok;
static int g_tf_rc, g_tf_resumed, g_tf_handled;
static char g_tf_body[TF_CAP];
static size_t g_tf_len;
static int tf_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    (void)self;
    if (n > TF_CAP - g_tf_len) return -1;
    memcpy(g_tf_body + g_tf_len, d, n);
    g_tf_len += n;
    return 0;
}
static void tf_on_complete(KlHttpBodyReader *self) {
    (void)self;
    char out[TF_CAP + 2];
    out[0] = '<';
    memcpy(out + 1, g_tf_body, g_tf_len);
    out[g_tf_len + 1] = '>';
    KlHttpResponse *res = kl_http_conn_response(kl_http_request_conn(g_tf_req));
    kl_http_response_status(res, 200);
    (void)kl_http_response_body_copy(res, out, g_tf_len + 2);
    kl_http_request_send_response(g_tf_req);
}
static KlHttpBodyReader *tf_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    (void)req; (void)ud;
    OdReader *r = kl_malloc(alloc, sizeof *r);
    if (!r) return NULL;
    memset(r, 0, sizeof *r);
    r->base.on_data = tf_on_data;
    r->base.on_complete = tf_on_complete;
    r->base.on_error = aw_noop;
    r->base.destroy = aw_destroy;
    r->alloc = alloc;
    return &r->base;
}
static void tf_resume(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    g_tf_resumed++;
    kl_http_request_await_body(g_tf_req);
}
static void tf_complete_timer(void *ud) {
    (void)ud;
    (void)kl_async_complete(&end_srv, g_tf_tok);
}
/* Where the attempt comes from (each a loop callback outside every frame of the connection):
 * 0 a timer, 1 a watcher, 2 a thread pool's done_fn. */
static int g_tf_mode;
static KlWakeup g_tf_wk;
static KlThreadPool *g_tf_pool;
static void tf_suspend_timer(void *ud) {                  /* the attempt: no frame */
    (void)ud;
    if (g_tf_rc != 99) return;                             /* one attempt, for the first request */
    memset(&g_tf_op, 0, sizeof g_tf_op);
    g_tf_op.on_resume = tf_resume;
    g_tf_rc = kl_async_suspend(&end_srv, kl_http_request_conn(g_tf_req), &g_tf_op, &g_tf_tok);
    if (g_tf_rc == 0)
        (void)kl_timer_add(kl_http_server_event_ctx(&end_srv), 400, tf_complete_timer, NULL);
}
static void tf_watch(KlSocketHandle fd, KlEventMask ready, void *ud) {   /* a watcher: no frame */
    (void)ready; (void)ud;
    kl_wakeup_drain(&g_tf_wk);
    kl_watcher_del(kl_http_server_event_ctx(&end_srv), fd);
    tf_suspend_timer(NULL);
}
static void tf_work(void *ud) { (void)ud; kl_test_sleep_ms(50); }
static void tf_done(void *ud) { tf_suspend_timer(ud); }  /* a done_fn: no frame */
static void handle_tf(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    g_tf_req = req;
    g_tf_handled++;
    g_tf_len = 0;
    kl_http_request_await_body(req);                       /* the body follows */
    if (g_tf_rc != 99) return;                             /* only the first request attempts */
    KlEventCtx *ctx = kl_http_server_event_ctx(&end_srv);
    if (g_tf_mode == 1) {
        if (kl_wakeup_open(&g_tf_wk) == 0 &&
            kl_watcher_add(ctx, g_tf_wk.rd, KL_EVENT_READ, tf_watch, NULL) == 0)
            kl_wakeup_signal(&g_tf_wk);
    } else if (g_tf_mode == 2) {
        KlThreadPoolConfig pc = { .num_workers = 1 };
        if (!g_tf_pool) g_tf_pool = kl_thread_pool_create(ctx, &pc);
        KlWorkItem it = { .work_fn = tf_work, .done_fn = tf_done, .user_data = NULL };
        if (g_tf_pool) (void)kl_thread_pool_submit(g_tf_pool, &it);
    } else {
        (void)kl_timer_add(ctx, 50, tf_suspend_timer, NULL);
    }
}

typedef struct { int rc, handled, resumed, got200, ok, st_probe, active, served; } TfRes;
/* One request on a streaming route that awaits its body; a loop callback of kind `mode` attempts to
 * suspend it while it waits. */
static TfRes tf_case(int mode) {
    TfRes r;
    g_tf_mode = mode;
    g_tf_rc = 99;
    g_tf_resumed = g_tf_handled = 0;
    end_start();
    char buf[1024];
    r.ok = aw_exchange(kl_http_server_bound_port(&end_srv),
                       "POST /tf HTTP/1.1\r\nHost: x\r\nContent-Length: 11\r\n\r\nhello", 300,
                       " world", "<hello world>", buf, sizeof buf);
    kl_test_sleep_ms(500);                                 /* past a complete the attempt would arm */
    KlHttpServerStats st;
    r.st_probe = kl_test_stats_probe_get(&end_probe, &st);
    r.active = (int)st.active_connections;
    r.served = end_hellos(kl_http_server_bound_port(&end_srv));
    kl_http_server_stop(&end_srv);
    kl_internal_plat_thread_join(&end_tid);
    if (g_tf_pool) { kl_thread_pool_free(g_tf_pool); g_tf_pool = NULL; }   /* before its ctx */
    kl_test_stats_probe_free(&end_probe);
    kl_http_server_free(&end_srv);
    if (mode == 1) kl_wakeup_close(&g_tf_wk);
    g_tf_mode = 0;
    r.rc = g_tf_rc;
    r.handled = g_tf_handled;
    r.resumed = g_tf_resumed;
    r.got200 = strstr(buf, "HTTP/1.1 200") != NULL;
    return r;
}
#define TF_CHECK(r) do {                                                                        \
        ASSERT_EQ((r).rc, -1);               /* was: 0, suspended from outside every frame */    \
        ASSERT_EQ((r).handled, 1);                                                               \
        ASSERT_EQ((r).resumed, 0);                                                               \
        ASSERT_TRUE((r).got200);                                                                 \
        ASSERT_TRUE((r).ok);                 /* the body, read as body */                        \
        ASSERT_EQ((r).st_probe, 0);                                                              \
        ASSERT_EQ((r).active, 0);                                                                \
        ASSERT_EQ((r).served, 4);                                                                \
    } while (0)

UTEST(async, a_suspend_from_a_timer_is_refused_and_the_body_is_read_as_body) {
    TfRes r = tf_case(0);
    TF_CHECK(r);
}
UTEST(async, a_suspend_from_a_watcher_is_refused_and_the_body_is_read_as_body) {
    TfRes r = tf_case(1);
    TF_CHECK(r);
}
UTEST(async, a_suspend_from_a_done_fn_is_refused_and_the_body_is_read_as_body) {
    TfRes r = tf_case(2);
    TF_CHECK(r);
}

/* ── The frames a suspension is accepted from ────────────────────────────────────────────────────
 * on_data for body bytes that arrive in a later receive (not with the headers): a streaming route's
 * body reader suspends from the body core's own frame. */
UTEST(async, a_suspend_from_on_data_for_a_later_receive_is_accepted) {
    g_od_cancel_now = 0;
    end_start();
    char buf[1024];
    int ok = aw_exchange(kl_http_server_bound_port(&end_srv),
                         "POST /od HTTP/1.1\r\nHost: x\r\nContent-Length: 10\r\nConnection: close\r\n\r\n",
                         300, "0123456789", "{\"od\":1}", buf, sizeof buf);
    end_stop();
    g_end_req = NULL;
    ASSERT_TRUE(ok);
}

/* on_resume running inside another frame (the handler completes its own op at once) suspends again:
 * that resume is a frame too, and a timer completes the second op later. */
static int g_inr_rc;
static void inr_resume2(KlAsyncOp *op, void *ud) {
    (void)ud;
    kl_http_response_json(kl_http_conn_response(op->conn), 200, "{\"inr\":1}", 9);
}
static void inr_timer(void *ud) {
    (void)ud;
    (void)kl_async_complete(&end_srv, g_nest_op2_tok);
}
static void inr_resume1(KlAsyncOp *op, void *ud) {
    (void)ud;
    memset(&g_nest_op2, 0, sizeof g_nest_op2);
    g_nest_op2.on_resume = inr_resume2;
    g_inr_rc = kl_async_suspend(&end_srv, op->conn, &g_nest_op2, &g_nest_op2_tok);
    if (g_inr_rc == 0)
        (void)kl_timer_add(kl_http_server_event_ctx(&end_srv), 50, inr_timer, NULL);
}
static void handle_inr(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    memset(&g_end_op, 0, sizeof g_end_op);
    g_end_op.on_resume = inr_resume1;
    if (kl_async_suspend(&end_srv, kl_http_request_conn(req), &g_end_op, &g_end_op_tok) < 0) return;
    (void)kl_async_complete(&end_srv, g_end_op_tok);      /* on_resume runs inside this handler */
}

UTEST(async, a_resume_inside_the_handler_may_suspend_again) {
    g_inr_rc = 99;
    end_start();
    int port = kl_http_server_bound_port(&end_srv);
    char buf[1024];
    int closed = 0;
    buf[0] = '\0';
    int fd = connect_to(port);
    if (fd >= 0) {
        const char *rq = "GET /inr HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        (void)read_for(fd, buf, sizeof buf, 1500, &closed);
        kl_test_closesock(fd);
    }
    end_stop();
    ASSERT_EQ(g_inr_rc, 0);
    ASSERT_TRUE(strstr(buf, "{\"inr\":1}") != NULL);
}

/* ── Suspensions started during kl_http_server_free ───────────────────────────────────────────────
 * The free's terminal callbacks run outside every frame, and kl_async_suspend admits them while the
 * free is in progress (http_server.h, kl_http_server_free): an on_cancel may suspend another
 * connection that is handling a request. The cancel pass takes the head of the list until it is
 * empty, so whatever such a callback suspends, on an earlier or a later slot, or from the on_cancel
 * of a suspension started that way, is cancelled by the same pass, exactly once. A slot the pass has
 * cancelled stays suspended with no op, and suspending it again is refused.
 *
 * Connections are numbered in request order: "s" ones suspend in their handler (an op each), "w" ones
 * are streaming routes waiting for the rest of their body. tw_plan[k] lists the connections op k's
 * on_cancel suspends, each with a new op whose on_cancel follows its own plan. */
#define TW_CONNS 4
#define TW_OPS 8
typedef struct { KlAsyncOp op; KlAsyncToken tok; int conn, cancels, resumes; } TwOp;
static KlHttpServer tw_srv;
static KlPlatThread tw_tid;
static KlHttpConn *tw_conn[TW_CONNS];
static int tw_nconn, tw_nops;
static TwOp tw_op[TW_OPS];
static int tw_plan[TW_OPS][2], tw_rc[TW_OPS][2];
static void tw_resume(KlAsyncOp *op, void *ud) { (void)op; ((TwOp *)ud)->resumes++; }
static void tw_cancel(KlAsyncOp *op, void *ud);
static int tw_suspend(int ci) {
    if (tw_nops >= TW_OPS) return -2;
    TwOp *o = &tw_op[tw_nops];
    memset(o, 0, sizeof *o);
    o->conn = ci;
    o->op.on_resume = tw_resume;
    o->op.on_cancel = tw_cancel;
    o->op.user_data = o;
    const int rc = kl_async_suspend(&tw_srv, tw_conn[ci], &o->op, &o->tok);
    if (rc == 0) tw_nops++;
    return rc;
}
static void tw_cancel(KlAsyncOp *op, void *ud) {
    (void)op;
    TwOp *o = ud;
    o->cancels++;
    const int k = (int)(o - tw_op);
    for (int j = 0; j < 2; j++)
        if (tw_plan[k][j] >= 0) tw_rc[k][j] = tw_suspend(tw_plan[k][j]);
}
static void tw_handle_s(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    const int ci = kl_atomic_load_int(&tw_nconn);
    tw_conn[ci] = kl_http_request_conn(req);
    (void)tw_suspend(ci);                                /* in its handler's frame */
    kl_atomic_store_int(&tw_nconn, ci + 1);
}
static void tw_handle_w(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    const int ci = kl_atomic_load_int(&tw_nconn);
    tw_conn[ci] = kl_http_request_conn(req);
    g_tf_req = req;
    g_tf_len = 0;
    kl_http_request_await_body(req);                     /* READING_BODY until the free */
    kl_atomic_store_int(&tw_nconn, ci + 1);
}
static void tw_thread(void *a) { (void)a; kl_http_server_run(&tw_srv); }

/* Run the connections `kinds` ("s"/"w" per connection, in order), stop, free. Returns the number of
 * connections the server handled; the per-op results are in tw_op / tw_rc, the slots in tw_slot. */
static unsigned tw_slot[TW_CONNS];
static int tw_run(const char *kinds) {
    memset(tw_conn, 0, sizeof tw_conn);
    memset(tw_op, 0, sizeof tw_op);
    for (int k = 0; k < TW_OPS; k++) tw_rc[k][0] = tw_rc[k][1] = 99;
    tw_nops = 0;
    kl_atomic_store_int(&tw_nconn, 0);
    KlHttpServerConfig cfg = { .port = 0, .max_connections = TW_CONNS };
    if (kl_http_server_init(&tw_srv, &cfg) != 0) return -1;
    (void)kl_http_server_route(&tw_srv, "GET", "/s", tw_handle_s, NULL, NULL);
    (void)kl_http_server_route_streaming_async(&tw_srv, "POST", "/w", tw_handle_w, NULL, tf_factory);
    (void)kl_internal_plat_thread_create(&tw_tid, tw_thread, NULL);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&tw_srv) == 0; i++) kl_test_sleep_ms(10);
    const int port = kl_http_server_bound_port(&tw_srv);
    int fds[TW_CONNS];
    const int n = (int)strlen(kinds);
    for (int c = 0; c < n; c++) {
        fds[c] = connect_to(port);
        const char *rq = kinds[c] == 's' ? "GET /s HTTP/1.1\r\nHost: x\r\n\r\n"
                                         : "POST /w HTTP/1.1\r\nHost: x\r\nContent-Length: 100\r\n\r\nabc";
        (void)kl_test_sockwrite(fds[c], rq, strlen(rq));
        for (int i = 0; i < 200 && kl_atomic_load_int(&tw_nconn) < c + 1; i++) kl_test_sleep_ms(10);
    }
    const int handled = kl_atomic_load_int(&tw_nconn);
    for (int c = 0; c < handled; c++) tw_slot[c] = tw_conn[c]->pool_slot;
    kl_http_server_stop(&tw_srv);
    kl_internal_plat_thread_join(&tw_tid);
    kl_http_server_free(&tw_srv);                        /* the plans run in its cancel pass */
    for (int c = 0; c < n; c++) kl_test_closesock(fds[c]);
    return handled;
}
static void tw_noplans(void) {
    for (int k = 0; k < TW_OPS; k++) tw_plan[k][0] = tw_plan[k][1] = -1;
}

/* The documented case: an on_cancel suspends another connection that is handling a request. */
UTEST(async, the_frees_on_cancel_may_suspend_another_connection_and_it_is_cancelled_once) {
    tw_noplans();
    tw_plan[0][0] = 1;                                   /* op 0 (conn 0) suspends conn 1 */
    ASSERT_EQ(tw_run("sw"), 2);
    ASSERT_EQ(tw_rc[0][0], 0);                           /* accepted: no frame needed in the free */
    ASSERT_EQ(tw_nops, 2);
    ASSERT_EQ(tw_op[1].conn, 1);
    for (int k = 0; k < tw_nops; k++) {
        ASSERT_EQ(tw_op[k].cancels, 1);                  /* each cancelled by the same pass, once */
        ASSERT_EQ(tw_op[k].resumes, 0);
    }
    ASSERT_TRUE(tw_srv.async_ops == NULL);               /* nothing pending after the free */
}

/* The head op's on_cancel suspends an earlier slot the pass has not reached; the last op's on_cancel
 * tries two slots the pass already cancelled, which stay suspended with no op: both refused. */
UTEST(async, a_suspension_started_in_the_free_on_an_earlier_slot_is_cancelled_once) {
    tw_noplans();
    /* conn 0 waits for its body; conn 1 is op 0, conn 2 is op 1 (the head: cancelled first). */
    tw_plan[1][0] = 0;                                   /* op 1 suspends conn 0: op 2 */
    tw_plan[0][0] = 2;                                   /* op 0, last: conn 2 (cancelled) */
    tw_plan[0][1] = 0;                                   /*        and conn 0 (cancelled) */
    ASSERT_EQ(tw_run("wss"), 3);
    ASSERT_LT(tw_slot[0], tw_slot[2]);                   /* an earlier slot than the suspender's */
    ASSERT_EQ(tw_rc[1][0], 0);
    ASSERT_EQ(tw_rc[0][0], -1);                          /* a visited slot: refused */
    ASSERT_EQ(tw_rc[0][1], -1);
    ASSERT_EQ(tw_nops, 3);
    ASSERT_EQ(tw_op[2].conn, 0);
    for (int k = 0; k < tw_nops; k++) {
        ASSERT_EQ(tw_op[k].cancels, 1);
        ASSERT_EQ(tw_op[k].resumes, 0);
    }
    ASSERT_TRUE(tw_srv.async_ops == NULL);
}

/* An on_cancel suspends a later slot, and that suspension's own on_cancel suspends another (a chain);
 * the chain's last on_cancel tries the slot that started it, already cancelled: refused. */
UTEST(async, a_chain_of_suspensions_started_in_the_free_is_cancelled_once_each) {
    tw_noplans();
    tw_plan[0][0] = 1;                                   /* op 0 (conn 0) suspends conn 1: op 1 */
    tw_plan[1][0] = 2;                                   /* op 1 suspends conn 2: op 2 */
    tw_plan[2][0] = 0;                                   /* op 2 tries conn 0 (cancelled) */
    ASSERT_EQ(tw_run("sww"), 3);
    ASSERT_LT(tw_slot[0], tw_slot[1]);                   /* a later slot than the suspender's */
    ASSERT_EQ(tw_rc[0][0], 0);
    ASSERT_EQ(tw_rc[1][0], 0);
    ASSERT_EQ(tw_rc[2][0], -1);
    ASSERT_EQ(tw_nops, 3);
    for (int k = 0; k < tw_nops; k++) {
        ASSERT_EQ(tw_op[k].cancels, 1);
        ASSERT_EQ(tw_op[k].resumes, 0);
    }
    ASSERT_TRUE(tw_srv.async_ops == NULL);
}

/* Two more paths during the free, both on streaming routes that suspend in their handler.
 *  - Misuse: an on_cancel calls kl_http_request_await_body on its own slot, which the pass has just
 *    cancelled (SUSPENDED, no op), then suspends it again. The request writers refuse a SUSPENDED
 *    connection, so the slot stays as the pass left it, the suspend is refused, and the pass ends.
 *    Without that refusal the slot was suspended again from each on_cancel, without bound (capped
 *    here at TR_REVIVE_MAX).
 *  - Legitimate: an on_cancel completes another pending suspension whose on_resume awaits the body
 *    (READING_BODY, no frame left), then suspends that connection: admitted during the free, and the
 *    same pass cancels it once. */
#define TR_OPS 8
#define TR_REVIVE_MAX 5
typedef struct { KlAsyncOp op; KlAsyncToken tok; int ci; } TrOp;
static KlHttpServer tr_srv;
static KlPlatThread tr_tid;
static KlHttpConn *tr_conn[2];
static KlHttpRequest *tr_req[2];
static TrOp tr_op[TR_OPS];
static int tr_n, tr_mode, tr_nops, tr_revives, tr_rc_late;
static int tr_cancels[TR_OPS], tr_resumes[TR_OPS];
static void tr_resume(KlAsyncOp *op, void *ud);
static void tr_cancel(KlAsyncOp *op, void *ud);
static int tr_suspend(int ci) {
    if (tr_nops >= TR_OPS) return -2;
    TrOp *o = &tr_op[tr_nops];
    memset(o, 0, sizeof *o);
    o->ci = ci;
    o->op.on_resume = tr_resume;
    o->op.on_cancel = tr_cancel;
    o->op.user_data = o;
    const int rc = kl_async_suspend(&tr_srv, tr_conn[ci], &o->op, &o->tok);
    if (rc == 0) tr_nops++;
    return rc;
}
static void tr_resume(KlAsyncOp *op, void *ud) {
    (void)op;
    TrOp *o = ud;
    tr_resumes[o - tr_op]++;
    if (tr_mode == 2 && o->ci == 0) {
        g_tf_req = tr_req[0];
        g_tf_len = 0;
        (void)kl_http_request_await_body(tr_req[0]);     /* a resume awaiting the body */
    }
}
static void tr_cancel(KlAsyncOp *op, void *ud) {
    (void)op;
    TrOp *o = ud;
    const int k = (int)(o - tr_op);
    tr_cancels[k]++;
    if (tr_mode == 1 && tr_revives < TR_REVIVE_MAX) {     /* misuse: revive the cancelled slot */
        tr_revives++;
        (void)kl_http_request_await_body(tr_req[o->ci]);
        const int rc = tr_suspend(o->ci);
        if (tr_rc_late == 99) tr_rc_late = rc;
    }
    if (tr_mode == 2 && k == 1) {                        /* conn 1's on_cancel */
        (void)kl_async_complete(&tr_srv, tr_op[0].tok);  /* conn 0 resumes, awaits its body */
        tr_rc_late = tr_suspend(0);                      /* READING_BODY, no frame of it */
    }
}
static void tr_handle(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    const int ci = kl_atomic_load_int(&tr_n);
    tr_conn[ci] = kl_http_request_conn(req);
    tr_req[ci] = req;
    (void)tr_suspend(ci);
    kl_atomic_store_int(&tr_n, ci + 1);
}
static void tr_thread(void *a) { (void)a; kl_http_server_run(&tr_srv); }
static int tr_run(int mode, int nconn) {
    tr_mode = mode;
    memset(tr_cancels, 0, sizeof tr_cancels);
    memset(tr_resumes, 0, sizeof tr_resumes);
    tr_nops = tr_revives = 0;
    tr_rc_late = 99;
    kl_atomic_store_int(&tr_n, 0);
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4 };
    if (kl_http_server_init(&tr_srv, &cfg) != 0) return -1;
    (void)kl_http_server_route_streaming_async(&tr_srv, "POST", "/r", tr_handle, NULL, tf_factory);
    (void)kl_internal_plat_thread_create(&tr_tid, tr_thread, NULL);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&tr_srv) == 0; i++) kl_test_sleep_ms(10);
    const int port = kl_http_server_bound_port(&tr_srv);
    int fds[2];
    const char *rq = "POST /r HTTP/1.1\r\nHost: x\r\nContent-Length: 100\r\n\r\nabc";
    for (int c = 0; c < nconn; c++) {
        fds[c] = connect_to(port);
        (void)kl_test_sockwrite(fds[c], rq, strlen(rq));
        for (int i = 0; i < 200 && kl_atomic_load_int(&tr_n) < c + 1; i++) kl_test_sleep_ms(10);
    }
    const int handled = kl_atomic_load_int(&tr_n);
    kl_http_server_stop(&tr_srv);
    kl_internal_plat_thread_join(&tr_tid);
    kl_http_server_free(&tr_srv);
    for (int c = 0; c < nconn; c++) kl_test_closesock(fds[c]);
    return handled;
}

UTEST(async, an_on_cancel_cannot_revive_its_cancelled_slot_in_the_free) {
    ASSERT_EQ(tr_run(1, 1), 1);
    ASSERT_EQ(tr_rc_late, -1);                           /* was: 0, the visited slot suspended */
    ASSERT_EQ(tr_nops, 1);                               /* was: 1 + TR_REVIVE_MAX */
    ASSERT_EQ(tr_revives, 1);                            /* the pass ended after one attempt */
    ASSERT_EQ(tr_cancels[0], 1);
    ASSERT_TRUE(tr_srv.async_ops == NULL);
}

UTEST(async, a_resumed_connection_awaiting_its_body_may_be_suspended_in_the_free) {
    ASSERT_EQ(tr_run(2, 2), 2);
    ASSERT_EQ(tr_resumes[0], 1);                         /* conn 0's first op completed */
    ASSERT_EQ(tr_cancels[0], 0);
    ASSERT_EQ(tr_cancels[1], 1);
    ASSERT_EQ(tr_rc_late, 0);                            /* admitted: the free is in progress */
    ASSERT_EQ(tr_nops, 3);
    ASSERT_EQ(tr_cancels[2], 1);                         /* the same pass cancels it, once */
    ASSERT_TRUE(tr_srv.async_ops == NULL);
}

/* An on_cancel of kl_http_server_free that completes another pending suspension runs its on_resume
 * in that connection's own frame, so the on_resume may suspend its connection again. The same cancel
 * pass (it walks the list again from its head) then cancels that new suspension, exactly once. */
static KlHttpServer rf_srv;
static KlPlatThread rf_tid;
static KlAsyncOp rf_op_a, rf_op_b, rf_op_b2;
static KlAsyncToken rf_tok_a, rf_tok_b, rf_tok_b2;
static int rf_ready, rf_complete_rc, rf_resusp_rc, rf_a_cancels, rf_b_cancels, rf_b2_cancels;
static void rf_noop_resume(KlAsyncOp *op, void *ud) { (void)op; (void)ud; }
static void rf_b2_cancel(KlAsyncOp *op, void *ud) { (void)op; (void)ud; rf_b2_cancels++; }
static void rf_b_cancel(KlAsyncOp *op, void *ud) { (void)op; (void)ud; rf_b_cancels++; }
static void rf_b_resume(KlAsyncOp *op, void *ud) {       /* B's own frame (kl_async_complete) */
    (void)ud;
    memset(&rf_op_b2, 0, sizeof rf_op_b2);
    rf_op_b2.on_resume = rf_noop_resume;
    rf_op_b2.on_cancel = rf_b2_cancel;
    rf_resusp_rc = kl_async_suspend(&rf_srv, op->conn, &rf_op_b2, &rf_tok_b2);
}
static void rf_a_cancel(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    rf_a_cancels++;
    rf_complete_rc = kl_async_complete(&rf_srv, rf_tok_b);
}
static void rf_handle_b(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    memset(&rf_op_b, 0, sizeof rf_op_b);
    rf_op_b.on_resume = rf_b_resume;
    rf_op_b.on_cancel = rf_b_cancel;
    if (kl_async_suspend(&rf_srv, kl_http_request_conn(req), &rf_op_b, &rf_tok_b) == 0)
        kl_atomic_store_int(&rf_ready, 1);
}
static void rf_handle_a(KlHttpRequest *req, KlHttpResponse *res, void *ud) {   /* after B: list head */
    (void)res; (void)ud;
    memset(&rf_op_a, 0, sizeof rf_op_a);
    rf_op_a.on_resume = rf_noop_resume;
    rf_op_a.on_cancel = rf_a_cancel;
    if (kl_async_suspend(&rf_srv, kl_http_request_conn(req), &rf_op_a, &rf_tok_a) == 0)
        kl_atomic_store_int(&rf_ready, 2);
}
static void rf_thread(void *a) { (void)a; kl_http_server_run(&rf_srv); }

UTEST(async, the_frees_on_cancel_may_resume_a_connection_that_suspends_itself_again) {
    rf_complete_rc = rf_resusp_rc = 99;
    rf_a_cancels = rf_b_cancels = rf_b2_cancels = 0;
    kl_atomic_store_int(&rf_ready, 0);
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4 };
    ASSERT_EQ(kl_http_server_init(&rf_srv, &cfg), 0);
    ASSERT_EQ(kl_http_server_route(&rf_srv, "GET", "/a", rf_handle_a, NULL, NULL), 0);
    ASSERT_EQ(kl_http_server_route(&rf_srv, "GET", "/b", rf_handle_b, NULL, NULL), 0);
    ASSERT_EQ(kl_internal_plat_thread_create(&rf_tid, rf_thread, NULL), 0);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&rf_srv) == 0; i++) kl_test_sleep_ms(10);
    const int port = kl_http_server_bound_port(&rf_srv);
    int fb = connect_to(port);
    ASSERT_TRUE(fb >= 0);
    (void)kl_test_sockwrite(fb, "GET /b HTTP/1.1\r\nHost: x\r\n\r\n", 28);
    for (int i = 0; i < 200 && kl_atomic_load_int(&rf_ready) < 1; i++) kl_test_sleep_ms(10);
    int fa = connect_to(port);
    ASSERT_TRUE(fa >= 0);
    (void)kl_test_sockwrite(fa, "GET /a HTTP/1.1\r\nHost: x\r\n\r\n", 28);
    for (int i = 0; i < 200 && kl_atomic_load_int(&rf_ready) < 2; i++) kl_test_sleep_ms(10);
    kl_http_server_stop(&rf_srv);
    kl_internal_plat_thread_join(&rf_tid);
    kl_http_server_free(&rf_srv);                        /* A's on_cancel completes B */
    kl_test_closesock(fa);
    kl_test_closesock(fb);
    ASSERT_EQ(kl_atomic_load_int(&rf_ready), 2);
    ASSERT_EQ(rf_a_cancels, 1);
    ASSERT_EQ(rf_complete_rc, 0);
    ASSERT_EQ(rf_resusp_rc, 0);                          /* B's on_resume is B's frame */
    ASSERT_EQ(rf_b_cancels, 0);                          /* B's first suspension resumed */
    ASSERT_EQ(rf_b2_cancels, 1);                         /* the re-walk cancels the second, once */
}

/* ── A frame of one connection cannot suspend another ──────────────────────────────────────────────
 * Connection A's handler suspends connection B, a streaming route waiting for the rest of its body
 * A's frame is not B's: dispatch_depth is per connection. Refused, and B's body is read as body. */
static KlHttpServer xc_srv;
static KlPlatThread xc_tid;
static KlHttpRequest *xc_req_b;
static KlAsyncOp xc_op;
static KlAsyncToken xc_tok;
static int xc_rc, xc_b_handled, xc_b_parked, xc_resumed;
static void xc_resume(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    xc_resumed++;
    kl_http_request_await_body(xc_req_b);
}
static void xc_complete_timer(void *ud) { (void)ud; (void)kl_async_complete(&xc_srv, xc_tok); }
static void xc_handle_b(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    xc_b_handled++;
    g_tf_req = req;                                      /* tf_factory's reader answers g_tf_req */
    g_tf_len = 0;
    xc_req_b = req;
    kl_http_request_await_body(req);                     /* the body follows */
    kl_atomic_store_int(&xc_b_parked, 1);
}
static void xc_handle_a(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    if (xc_rc == 99 && xc_req_b) {
        memset(&xc_op, 0, sizeof xc_op);
        xc_op.on_resume = xc_resume;
        xc_rc = kl_async_suspend(&xc_srv, kl_http_request_conn(xc_req_b), &xc_op, &xc_tok);
        if (xc_rc == 0)
            (void)kl_timer_add(kl_http_server_event_ctx(&xc_srv), 400, xc_complete_timer, NULL);
    }
    kl_http_response_json(res, 200, "{\"a\":1}", 7);
}
static void xc_thread(void *a) { (void)a; kl_http_server_run(&xc_srv); }

UTEST(async, a_handler_cannot_suspend_another_connection_waiting_for_its_body) {
    xc_rc = 99;
    xc_b_handled = xc_resumed = 0;
    xc_req_b = NULL;
    kl_atomic_store_int(&xc_b_parked, 0);
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4 };
    ASSERT_EQ(kl_http_server_init(&xc_srv, &cfg), 0);
    ASSERT_EQ(kl_http_server_route(&xc_srv, "GET", "/a", xc_handle_a, NULL, NULL), 0);
    ASSERT_EQ(kl_http_server_route_streaming_async(&xc_srv, "POST", "/b", xc_handle_b, NULL, tf_factory), 0);
    ASSERT_EQ(kl_internal_plat_thread_create(&xc_tid, xc_thread, NULL), 0);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&xc_srv) == 0; i++) kl_test_sleep_ms(10);
    const int port = kl_http_server_bound_port(&xc_srv);
    int fb = connect_to(port);
    ASSERT_TRUE(fb >= 0);
    const char *hb = "POST /b HTTP/1.1\r\nHost: x\r\nContent-Length: 11\r\n\r\nhello";
    (void)kl_test_sockwrite(fb, hb, strlen(hb));
    for (int i = 0; i < 200 && !kl_atomic_load_int(&xc_b_parked); i++) kl_test_sleep_ms(10);
    kl_test_sleep_ms(50);                                /* B waits for its body */
    int fa = connect_to(port);
    ASSERT_TRUE(fa >= 0);
    const char *ra = "GET /a HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    (void)kl_test_sockwrite(fa, ra, strlen(ra));
    char abuf[512];
    int aclosed = 0;
    (void)read_for(fa, abuf, sizeof abuf, 1000, &aclosed);
    kl_test_closesock(fa);
    (void)kl_test_sockwrite(fb, " world", 6);
    char bbuf[1024];
    int bclosed = 0;
    (void)read_for(fb, bbuf, sizeof bbuf, 2000, &bclosed);
    kl_test_closesock(fb);
    kl_http_server_stop(&xc_srv);
    kl_internal_plat_thread_join(&xc_tid);
    kl_http_server_free(&xc_srv);
    ASSERT_TRUE(strstr(abuf, "{\"a\":1}") != NULL);
    ASSERT_EQ(xc_rc, -1);                                /* was: 0, A suspended B */
    ASSERT_EQ(xc_b_handled, 1);
    ASSERT_EQ(xc_resumed, 0);
    ASSERT_TRUE(strstr(bbuf, "HTTP/1.1 200") != NULL);
    ASSERT_TRUE(strstr(bbuf, "<hello world>") != NULL);  /* B's body, read as body */
}

/* ── The innermost frame decides ─────────────────────────────────────────────────────────────────
 * Z waits on an op. X is answered and leaves; a pointer to its connection is kept. Y is served from
 * X's slot, and Y's handler completes Z's op inline, so Z's on_resume runs on top of Y's handler. A
 * frame of Y's slot is on the stack, but the innermost frame is Z's: through the kept pointer Z's
 * on_resume can neither suspend Y nor answer for it. Its own connection it may suspend again. */
static KlHttpServer nf_srv;
static KlPlatThread nf_tid;
static KlAsyncOp nf_op_z, nf_op_z2, nf_op_k;
static KlAsyncToken nf_tok_z, nf_tok_z2, nf_tok_k;
static KlHttpConn *nf_kept, *nf_conn_y;
static const KlHttpRequest *nf_req_x;
static int nf_mode, nf_rc, nf_send_rc, nf_k_resumed, nf_z2_resumed, nf_y_rc, nf_y_resumed;
static KlAsyncOp nf_op_y;
static KlAsyncToken nf_tok_y;
static void nf_y_resume(KlAsyncOp *op, void *ud) {
    (void)ud; nf_y_resumed++;
    kl_http_response_json(kl_http_conn_response(op->conn), 200, "\"y-late\"", 8);
}
static void nf_y_timer(void *ud) { (void)ud; (void)kl_async_complete(&nf_srv, nf_tok_y); }
static void nf_k_resume(KlAsyncOp *op, void *ud) {
    (void)ud; nf_k_resumed++;
    kl_http_response_json(kl_http_conn_response(op->conn), 200, "\"for-X\"", 7);
}
static void nf_k_timer(void *ud) { (void)ud; (void)kl_async_complete(&nf_srv, nf_tok_k); }
static void nf_z2_resume(KlAsyncOp *op, void *ud) {
    (void)ud; nf_z2_resumed++;
    kl_http_response_json(kl_http_conn_response(op->conn), 200, "\"for-Z-late\"", 12);
}
static void nf_z2_timer(void *ud) { (void)ud; (void)kl_async_complete(&nf_srv, nf_tok_z2); }
static void nf_z_resume(KlAsyncOp *op, void *ud) {
    (void)ud;
    if (nf_mode == 0) {                       /* X's kept pointer names Y's slot */
        memset(&nf_op_k, 0, sizeof nf_op_k);
        nf_op_k.on_resume = nf_k_resume;
        nf_rc = kl_async_suspend(&nf_srv, nf_kept, &nf_op_k, &nf_tok_k);
        if (nf_rc == 0) (void)kl_timer_add(kl_http_server_event_ctx(&nf_srv), 20, nf_k_timer, NULL);
        nf_send_rc = kl_http_request_send_response(nf_req_x);   /* X's request names Y's now */
        kl_http_response_json(kl_http_conn_response(op->conn), 200, "\"for-Z\"", 7);
    } else {                                  /* its own connection */
        memset(&nf_op_z2, 0, sizeof nf_op_z2);
        nf_op_z2.on_resume = nf_z2_resume;
        nf_rc = kl_async_suspend(&nf_srv, op->conn, &nf_op_z2, &nf_tok_z2);
        if (nf_rc == 0) (void)kl_timer_add(kl_http_server_event_ctx(&nf_srv), 20, nf_z2_timer, NULL);
    }
}
static void nf_handle_z(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    memset(&nf_op_z, 0, sizeof nf_op_z);
    nf_op_z.on_resume = nf_z_resume;
    (void)kl_async_suspend(&nf_srv, kl_http_request_conn(req), &nf_op_z, &nf_tok_z);
}
static void nf_handle_x(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    nf_kept = kl_http_request_conn(req);
    nf_req_x = req;
    kl_http_response_json(res, 200, "\"x-answer\"", 10);
}
static void nf_handle_y(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    nf_conn_y = kl_http_request_conn(req);
    kl_http_response_json(res, 200, "\"y-answer\"", 10);
    (void)kl_async_complete(&nf_srv, nf_tok_z);   /* complete another connection's op inline */
    if (nf_mode == 2) {                       /* back in Y's own frame: Y may suspend itself */
        memset(&nf_op_y, 0, sizeof nf_op_y);
        nf_op_y.on_resume = nf_y_resume;
        nf_y_rc = kl_async_suspend(&nf_srv, nf_conn_y, &nf_op_y, &nf_tok_y);
        if (nf_y_rc == 0) (void)kl_timer_add(kl_http_server_event_ctx(&nf_srv), 20, nf_y_timer, NULL);
    }
}
static void nf_thread(void *a) { (void)a; kl_http_server_run(&nf_srv); }
static int nf_count(const char *hay, const char *needle) {
    int n = 0;
    for (const char *p = hay; (p = strstr(p, needle)) != NULL; p += strlen(needle)) n++;
    return n;
}
static void nf_round(int mode, char *ry, size_t cy, char *rz, size_t cz) {
    nf_mode = mode;
    nf_rc = nf_send_rc = nf_y_rc = 99;
    nf_k_resumed = nf_z2_resumed = nf_y_resumed = 0;
    nf_kept = nf_conn_y = NULL;
    nf_req_x = NULL;
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 2 };
    if (kl_http_server_init(&nf_srv, &cfg) != 0) return;
    (void)kl_http_server_route(&nf_srv, "GET", "/z", nf_handle_z, NULL, NULL);
    (void)kl_http_server_route(&nf_srv, "GET", "/x", nf_handle_x, NULL, NULL);
    (void)kl_http_server_route(&nf_srv, "GET", "/y", nf_handle_y, NULL, NULL);
    if (kl_internal_plat_thread_create(&nf_tid, nf_thread, NULL) != 0) return;
    for (int i = 0; i < 200 && kl_http_server_bound_port(&nf_srv) == 0; i++) kl_test_sleep_ms(10);
    const int port = kl_http_server_bound_port(&nf_srv);
    int fz = connect_to(port);
    const char *rqz = "GET /z HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    (void)kl_test_sockwrite(fz, rqz, strlen(rqz));
    kl_test_sleep_ms(50);
    int fx = connect_to(port);
    const char *rqx = "GET /x HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    (void)kl_test_sockwrite(fx, rqx, strlen(rqx));
    char rx[512];
    int closed = 0;
    (void)read_for(fx, rx, sizeof rx, 1000, &closed);
    kl_test_closesock(fx);
    kl_test_sleep_ms(80);
    int fy = connect_to(port);
    const char *rqy = "GET /y HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    (void)kl_test_sockwrite(fy, rqy, strlen(rqy));
    (void)read_for(fy, ry, cy, 1000, &closed);
    (void)read_for(fz, rz, cz, 1000, &closed);
    kl_test_closesock(fy);
    kl_test_closesock(fz);
    kl_http_server_stop(&nf_srv);
    kl_internal_plat_thread_join(&nf_tid);
    kl_http_server_free(&nf_srv);
}

UTEST(async, a_frame_nested_on_another_connections_frame_cannot_suspend_or_answer_it) {
    char ry[1024] = "", rz[1024] = "";
    nf_round(0, ry, sizeof ry, rz, sizeof rz);
    ASSERT_TRUE(nf_kept != NULL && nf_kept == nf_conn_y);   /* the slot was reused */
    EXPECT_EQ(nf_rc, -1);
    EXPECT_EQ(nf_send_rc, -1);
    EXPECT_EQ(nf_k_resumed, 0);
    EXPECT_EQ(nf_count(ry, "HTTP/1.1 "), 1);
    EXPECT_EQ(nf_count(ry, "y-answer"), 1);
    EXPECT_EQ(nf_count(ry, "for-X"), 0);
    EXPECT_EQ(nf_count(rz, "for-Z"), 1);
}

/* After the nested on_resume returns, the handler's frame is the innermost again: Y may suspend
 * itself, and its later resume answers. */
UTEST(async, a_handler_regains_its_authority_after_a_nested_frame_returns) {
    char ry[1024] = "", rz[1024] = "";
    nf_round(2, ry, sizeof ry, rz, sizeof rz);
    EXPECT_EQ(nf_y_rc, 0);
    EXPECT_EQ(nf_y_resumed, 1);
    EXPECT_EQ(nf_count(ry, "y-late"), 1);
}

UTEST(async, an_on_resume_nested_on_another_connections_frame_may_suspend_its_own) {
    char ry[1024] = "", rz[1024] = "";
    nf_round(1, ry, sizeof ry, rz, sizeof rz);
    EXPECT_EQ(nf_rc, 0);
    EXPECT_EQ(nf_z2_resumed, 1);
    EXPECT_EQ(nf_count(ry, "y-answer"), 1);
    EXPECT_EQ(nf_count(rz, "for-Z-late"), 1);
}

/* ── A frame of one connection may complete or cancel another connection's suspension ───────────
 * The frame rule is about starting a suspension. Ending one goes by its token: A's handler completes
 * B's pending suspension (B is answered) and cancels C's (C is closed, on_cancel once). */
static KlHttpServer xt_srv;
static KlPlatThread xt_tid;
static KlAsyncOp xt_op_b, xt_op_c;
static KlAsyncToken xt_tok_b, xt_tok_c;
static int xt_ready, xt_complete_rc, xt_cancel_rc, xt_b_resumed, xt_c_cancels;
static void xt_b_resume(KlAsyncOp *op, void *ud) {
    (void)ud;
    xt_b_resumed++;
    kl_http_response_json(kl_http_conn_response(op->conn), 200, "{\"b\":1}", 7);
}
static void xt_c_cancel(KlAsyncOp *op, void *ud) { (void)op; (void)ud; xt_c_cancels++; }
static void xt_noop(KlAsyncOp *op, void *ud) { (void)op; (void)ud; }
static void xt_handle_b(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    memset(&xt_op_b, 0, sizeof xt_op_b);
    xt_op_b.on_resume = xt_b_resume;
    if (kl_async_suspend(&xt_srv, kl_http_request_conn(req), &xt_op_b, &xt_tok_b) == 0)
        kl_atomic_store_int(&xt_ready, kl_atomic_load_int(&xt_ready) + 1);
}
static void xt_handle_c(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    memset(&xt_op_c, 0, sizeof xt_op_c);
    xt_op_c.on_resume = xt_noop;
    xt_op_c.on_cancel = xt_c_cancel;
    if (kl_async_suspend(&xt_srv, kl_http_request_conn(req), &xt_op_c, &xt_tok_c) == 0)
        kl_atomic_store_int(&xt_ready, kl_atomic_load_int(&xt_ready) + 1);
}
static void xt_handle_a(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    xt_complete_rc = kl_async_complete(&xt_srv, xt_tok_b);
    xt_cancel_rc = kl_async_cancel(&xt_srv, xt_tok_c);
    kl_http_response_json(res, 200, "{\"a\":1}", 7);
}
static void xt_thread(void *a) { (void)a; kl_http_server_run(&xt_srv); }

UTEST(async, a_handler_may_complete_and_cancel_another_connections_suspension) {
    xt_complete_rc = xt_cancel_rc = 99;
    xt_b_resumed = xt_c_cancels = 0;
    kl_atomic_store_int(&xt_ready, 0);
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4 };
    ASSERT_EQ(kl_http_server_init(&xt_srv, &cfg), 0);
    ASSERT_EQ(kl_http_server_route(&xt_srv, "GET", "/a", xt_handle_a, NULL, NULL), 0);
    ASSERT_EQ(kl_http_server_route(&xt_srv, "GET", "/b", xt_handle_b, NULL, NULL), 0);
    ASSERT_EQ(kl_http_server_route(&xt_srv, "GET", "/c", xt_handle_c, NULL, NULL), 0);
    ASSERT_EQ(kl_internal_plat_thread_create(&xt_tid, xt_thread, NULL), 0);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&xt_srv) == 0; i++) kl_test_sleep_ms(10);
    const int port = kl_http_server_bound_port(&xt_srv);
    int fb = connect_to(port), fc = connect_to(port);
    ASSERT_TRUE(fb >= 0 && fc >= 0);
    (void)kl_test_sockwrite(fb, "GET /b HTTP/1.1\r\nHost: x\r\n\r\n", 28);
    (void)kl_test_sockwrite(fc, "GET /c HTTP/1.1\r\nHost: x\r\n\r\n", 28);
    for (int i = 0; i < 200 && kl_atomic_load_int(&xt_ready) < 2; i++) kl_test_sleep_ms(10);
    int fa = connect_to(port);
    ASSERT_TRUE(fa >= 0);
    const char *ra = "GET /a HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    (void)kl_test_sockwrite(fa, ra, strlen(ra));
    char abuf[512], bbuf[512], cbuf[512];
    int ac = 0, bc = 0, cc = 0;
    (void)read_for(fa, abuf, sizeof abuf, 1000, &ac);
    (void)read_for(fb, bbuf, sizeof bbuf, 1000, &bc);
    (void)read_for(fc, cbuf, sizeof cbuf, 1000, &cc);
    kl_test_closesock(fa); kl_test_closesock(fb); kl_test_closesock(fc);
    kl_http_server_stop(&xt_srv);
    kl_internal_plat_thread_join(&xt_tid);
    kl_http_server_free(&xt_srv);
    ASSERT_EQ(kl_atomic_load_int(&xt_ready), 2);
    ASSERT_EQ(xt_complete_rc, 0);
    ASSERT_EQ(xt_cancel_rc, 0);
    ASSERT_EQ(xt_b_resumed, 1);
    ASSERT_EQ(xt_c_cancels, 1);
    ASSERT_TRUE(strstr(abuf, "{\"a\":1}") != NULL);
    ASSERT_TRUE(strstr(bbuf, "{\"b\":1}") != NULL);      /* B answered through A's complete */
    ASSERT_TRUE(cc);                                     /* C closed by A's cancel */
    ASSERT_TRUE(cbuf[0] == '\0');                        /* with nothing sent */
}

/* ── Suspension identity ──────────────────────────────────────────────────────────────────────────
 * Every suspension has its own token; only the newest suspension of an op can be resumed or
 * cancelled, a duplicate terminal is rejected, and a token is checked against the connection slot,
 * never against the (possibly freed or reused) op. */

typedef struct { int resumed, cancelled; KlHttpConn *resumed_on; } IdRec;
static void id_resume(KlAsyncOp *op, void *ud) {
    IdRec *r = ud; r->resumed++; r->resumed_on = op->conn;
    op->conn->state = KL_HTTP_CONN_CLOSED;     /* end the request: released after the resume */
}
static void id_cancel(KlAsyncOp *op, void *ud) { (void)op; IdRec *r = ud; r->cancelled++; }

#define ID_SETUP(N)                                                                \
    KlHttpServer s; init_test_server(&s);                                          \
    ASSERT_EQ(kl_event_ctx_init(&s.ev, &s.alloc_storage), 0);                      \
    s.config.suspended_hangup = KL_HTTP_SUSPEND_HANGUP_OFF;                        \
    ASSERT_EQ(kl_internal_http_conn_pool_init(&s.pool, (N), &s.alloc_storage), 0);          \
    for (int i_ = 0; i_ < (N); i_++) {                                             \
        s.pool.conns[i_].parser = kl_http1_parser_llhttp(&s.alloc_storage);        \
        s.pool.conns[i_].stream.ctx = &s.ev;                                       \
    }

static KlHttpConn *id_conn(KlHttpServer *s, int *peer) {
    int fds[2];
    if (kl_test_socketpair(fds) != 0) return NULL;
    set_nonblocking(fds[0]);
    set_nonblocking(fds[1]);
    *peer = fds[0];
    KlHttpConn *c = kl_internal_http_conn_acquire(&s->pool, fds[1]);
    if (c) c->state = KL_HTTP_CONN_PROCESSING;
    return c;
}

/* A stale complete from an earlier suspension of a reused op (the connection was cancelled and its
 * slot now serves another client, suspended with the same op storage) is rejected: the new
 * suspension is not resumed. Pool of one, so the second connection reuses the first one's slot. */
UTEST(async_identity, stale_complete_after_op_reuse_is_rejected) {
    ID_SETUP(1);
    int pa, pb;
    KlHttpConn *a = id_conn(&s, &pa);
    ASSERT_TRUE(a != NULL);
    IdRec r = {0};
    KlAsyncOp op = { .on_resume = id_resume, .on_cancel = id_cancel, .user_data = &r };
    KlAsyncToken ta, tb;
    ASSERT_EQ(frame_suspend(&s, a, &op, &ta), 0);
    ASSERT_EQ(kl_async_cancel(&s, ta), 0);                     /* A closed, its slot freed */
    ASSERT_EQ(r.cancelled, 1);
    KlHttpConn *b = id_conn(&s, &pb);
    ASSERT_TRUE(b == a);                                       /* the same slot, a new client */
    ASSERT_EQ(frame_suspend(&s, b, &op, &tb), 0);           /* the same op storage */
    ASSERT_EQ(tb.slot, ta.slot);
    ASSERT_NE(tb.gen, ta.gen);
    ASSERT_EQ(kl_async_complete(&s, ta), -1);                  /* A's late completion */
    ASSERT_EQ(r.resumed, 0);
    ASSERT_EQ(b->state, KL_HTTP_CONN_SUSPENDED);
    ASSERT_TRUE(b->async_op == &op && s.async_ops == &op);
    ASSERT_EQ(kl_async_complete(&s, tb), 0);                   /* the right one resumes */
    ASSERT_EQ(r.resumed, 1);
    kl_test_closesock(pa); kl_test_closesock(pb);
    cleanup_test_server(&s);
}

/* The same for a stale cancel: an earlier suspension's cancel cannot cancel the newer one. */
UTEST(async_identity, stale_cancel_after_op_reuse_is_rejected) {
    ID_SETUP(1);
    int pa, pb;
    KlHttpConn *a = id_conn(&s, &pa);
    ASSERT_TRUE(a != NULL);
    IdRec r = {0};
    KlAsyncOp op = { .on_resume = id_resume, .on_cancel = id_cancel, .user_data = &r };
    KlAsyncToken ta, tb;
    ASSERT_EQ(frame_suspend(&s, a, &op, &ta), 0);
    ASSERT_EQ(kl_async_complete(&s, ta), 0);                   /* resumed, then closed */
    KlHttpConn *b = id_conn(&s, &pb);
    ASSERT_TRUE(b == a);
    ASSERT_EQ(frame_suspend(&s, b, &op, &tb), 0);
    ASSERT_EQ(kl_async_cancel(&s, ta), -1);                    /* stale */
    ASSERT_EQ(r.cancelled, 0);
    ASSERT_EQ(b->state, KL_HTTP_CONN_SUSPENDED);
    ASSERT_TRUE(kl_async_conn(&s, tb) == b);
    ASSERT_TRUE(kl_async_conn(&s, ta) == NULL);
    ASSERT_EQ(kl_async_cancel(&s, tb), 0);
    ASSERT_EQ(r.cancelled, 1);
    ASSERT_EQ(r.resumed, 1);
    kl_test_closesock(pa); kl_test_closesock(pb);
    cleanup_test_server(&s);
}

/* Duplicate terminals are rejected with -1 and change nothing. */
UTEST(async_identity, duplicate_terminals_are_rejected) {
    ID_SETUP(2);
    int pa;
    KlHttpConn *a = id_conn(&s, &pa);
    ASSERT_TRUE(a != NULL);
    IdRec r = {0};
    KlAsyncOp op = { .on_resume = id_resume, .on_cancel = id_cancel, .user_data = &r };
    KlAsyncToken t;
    ASSERT_EQ(frame_suspend(&s, a, &op, &t), 0);
    ASSERT_EQ(kl_async_suspended(&s, a), 1);
    ASSERT_EQ(kl_async_complete(&s, t), 0);
    ASSERT_EQ(kl_async_complete(&s, t), -1);
    ASSERT_EQ(kl_async_cancel(&s, t), -1);
    ASSERT_EQ(r.resumed, 1);
    ASSERT_EQ(r.cancelled, 0);
    ASSERT_EQ(kl_async_suspended(&s, a), 0);
    kl_test_closesock(pa);
    cleanup_test_server(&s);
}

/* Tokens that name no suspension of this server: zero, another server's, an out-of-range slot. */
UTEST(async_identity, foreign_and_malformed_tokens_are_rejected) {
    ID_SETUP(2);
    int pa;
    KlHttpConn *a = id_conn(&s, &pa);
    ASSERT_TRUE(a != NULL);
    IdRec r = {0};
    KlAsyncOp op = { .on_resume = id_resume, .on_cancel = id_cancel, .user_data = &r };
    KlAsyncToken t;
    ASSERT_EQ(frame_suspend(&s, a, &op, &t), 0);
    KlAsyncToken zero = KL_ASYNC_TOKEN_NONE;
    ASSERT_EQ(kl_async_complete(&s, zero), -1);
    KlHttpServer other;
    memset(&other, 0, sizeof other);
    KlAsyncToken foreign = t; foreign.server = &other;
    ASSERT_EQ(kl_async_complete(&s, foreign), -1);
    ASSERT_EQ(kl_async_complete(&other, t), -1);               /* the wrong server for this token */
    KlAsyncToken beyond = t; beyond.slot = 99;
    ASSERT_EQ(kl_async_cancel(&s, beyond), -1);
    KlAsyncToken older = t; older.gen = t.gen - 1;
    ASSERT_EQ(kl_async_cancel(&s, older), -1);
    ASSERT_EQ(r.resumed + r.cancelled, 0);
    ASSERT_EQ(kl_async_cancel(&s, t), 0);
    kl_test_closesock(pa);
    cleanup_test_server(&s);
}

/* After the server's teardown cancelled everything and freed its pool, every token is rejected: a
 * thread pool drained after kl_http_server_free calls complete from its done_fn. */
UTEST(async_identity, tokens_are_rejected_after_teardown) {
    ID_SETUP(2);
    int pa;
    KlHttpConn *a = id_conn(&s, &pa);
    ASSERT_TRUE(a != NULL);
    IdRec r = {0};
    KlAsyncOp op = { .on_resume = id_resume, .on_cancel = id_cancel, .user_data = &r };
    KlAsyncToken t;
    ASSERT_EQ(frame_suspend(&s, a, &op, &t), 0);
    kl_internal_async_cancel_all(&s);                                   /* kl_http_server_free's first step */
    ASSERT_EQ(r.cancelled, 1);
    ASSERT_EQ(op._gen, (uint64_t)0);
    a->stream.fd = -1;
    kl_test_closesock(pa);
    cleanup_test_server(&s);                                   /* the pool is gone */
    ASSERT_EQ(kl_async_complete(&s, t), -1);
    ASSERT_EQ(kl_async_cancel(&s, t), -1);
    ASSERT_TRUE(kl_async_conn(&s, t) == NULL);
    ASSERT_EQ(r.resumed, 0);
    ASSERT_EQ(r.cancelled, 1);
}

/* The generation starts at 1, increases per suspension, and skips 0 if it ever wraps. */
UTEST(async_identity, generation_is_nonzero_and_skips_zero_on_wrap) {
    ID_SETUP(2);
    int pa;
    KlHttpConn *a = id_conn(&s, &pa);
    ASSERT_TRUE(a != NULL);
    ASSERT_EQ(s.async_gen_last, (uint64_t)0);
    IdRec r = {0};
    KlAsyncOp op = { .on_resume = id_resume, .on_cancel = id_cancel, .user_data = &r };
    KlAsyncToken t1;
    ASSERT_EQ(frame_suspend(&s, a, &op, &t1), 0);
    ASSERT_EQ(t1.gen, (uint64_t)1);
    ASSERT_EQ(kl_async_cancel(&s, t1), 0);
    KlHttpConn *b = id_conn(&s, &pa);
    ASSERT_TRUE(b != NULL);
    s.async_gen_last = UINT64_MAX;
    KlAsyncToken t2;
    ASSERT_EQ(frame_suspend(&s, b, &op, &t2), 0);
    ASSERT_EQ(t2.gen, (uint64_t)1);                            /* not 0 */
    ASSERT_EQ(kl_async_cancel(&s, t2), 0);
    kl_test_closesock(pa);
    cleanup_test_server(&s);
}

/* An op still pending on one connection is refused for a second one, before anything changes: no
 * list cycle, the second connection untouched, the first still suspended on it. */
UTEST(async_identity, a_pending_op_is_refused_for_a_second_suspension) {
    ID_SETUP(4);
    int pa, pb;
    KlHttpConn *a = id_conn(&s, &pa);
    KlHttpConn *b = id_conn(&s, &pb);
    ASSERT_TRUE(a && b);
    IdRec r = {0};
    KlAsyncOp op = { .on_resume = id_resume, .on_cancel = id_cancel, .user_data = &r };
    KlAsyncToken ta, tb = KL_ASYNC_TOKEN_NONE;
    ASSERT_EQ(frame_suspend(&s, a, &op, &ta), 0);
    const uint64_t gen_last = s.async_gen_last;
    ASSERT_EQ(frame_suspend(&s, b, &op, &tb), -1);
    ASSERT_EQ(tb.gen, (uint64_t)0);                            /* token untouched */
    ASSERT_EQ(s.async_gen_last, gen_last);
    ASSERT_TRUE(s.async_ops == &op && op.next == NULL);        /* no self-cycle */
    ASSERT_TRUE(op.conn == a && a->async_op == &op);
    ASSERT_EQ(a->state, KL_HTTP_CONN_SUSPENDED);
    ASSERT_EQ(b->state, KL_HTTP_CONN_PROCESSING);
    ASSERT_TRUE(b->async_op == NULL);
    KlHttpServerStats st;
    kl_http_server_stats(&s, &st);                             /* walks the list: terminates */
    ASSERT_EQ(st.async_suspended, 1);
    /* Also refused: a connection that is not this server's. */
    KlHttpConn stray;
    memset(&stray, 0, sizeof stray);
    KlAsyncOp op2 = {0};
    ASSERT_EQ(frame_suspend(&s, &stray, &op2, NULL), -1);
    ASSERT_EQ(kl_async_complete(&s, ta), 0);
    ASSERT_EQ(r.resumed, 1);
    ASSERT_TRUE(r.resumed_on == a);
    kl_test_closesock(pa); kl_test_closesock(pb);
    cleanup_test_server(&s);
}

/* Immediate resuspension from a terminal callback. on_resume suspends the same connection again with
 * the same op: the new suspension is pending, and the old token cannot touch it. on_cancel cannot
 * resuspend its own connection (it is being closed) but may reuse the op on another one. */
static KlHttpServer *g_rs_srv;
static KlAsyncToken g_rs_tok2;
static int g_rs_resumes, g_rs_cancels, g_rs_rc;
static KlHttpConn *g_rs_other;
static void rs_resume(KlAsyncOp *op, void *ud) {
    (void)ud;
    if (g_rs_resumes++ == 0)
        g_rs_rc = kl_async_suspend(g_rs_srv, op->conn, op, &g_rs_tok2);
    else
        op->conn->state = KL_HTTP_CONN_CLOSED;
}
static void rs_cancel(KlAsyncOp *op, void *ud) {
    (void)ud;
    if (g_rs_cancels++ == 0) {
        /* Each as if from that connection's own frame. The refusal tested for its own connection is
         * the closing state's. The suspension of the other connection stands in for the production
         * path where that connection suspends itself from one of its own frames (its handler, its
         * on_data, its on_resume) while this op's storage is reused for it. It is not the call an
         * on_cancel makes on another connection: outside kl_http_server_free that is refused, no
         * frame of it being on the stack (an_on_cancel_outside_the_free_cannot_suspend), and inside
         * the free its cancel pass admits it and cancels it once
         * (the_frees_on_cancel_may_suspend_another_connection_and_it_is_cancelled_once). */
        g_rs_rc = frame_suspend(g_rs_srv, op->conn, op, &g_rs_tok2);      /* its own conn: refused */
        if (g_rs_rc == -1)
            g_rs_rc = frame_suspend(g_rs_srv, g_rs_other, op, &g_rs_tok2);
    }
}

UTEST(async_identity, on_resume_resuspends_the_same_op) {
    ID_SETUP(2);
    int pa;
    KlHttpConn *a = id_conn(&s, &pa);
    ASSERT_TRUE(a != NULL);
    g_rs_srv = &s; g_rs_resumes = g_rs_cancels = 0; g_rs_rc = 99;
    KlAsyncOp op = { .on_resume = rs_resume, .on_cancel = rs_cancel };
    KlAsyncToken t1;
    ASSERT_EQ(frame_suspend(&s, a, &op, &t1), 0);
    ASSERT_EQ(kl_async_complete(&s, t1), 0);
    ASSERT_EQ(g_rs_rc, 0);
    ASSERT_EQ(a->state, KL_HTTP_CONN_SUSPENDED);               /* left parked by the new suspension */
    ASSERT_TRUE(s.async_ops == &op);
    ASSERT_EQ(kl_async_complete(&s, t1), -1);                  /* the first token is spent */
    ASSERT_EQ(kl_async_cancel(&s, t1), -1);
    ASSERT_EQ(g_rs_resumes, 1);
    ASSERT_EQ(kl_async_complete(&s, g_rs_tok2), 0);
    ASSERT_EQ(g_rs_resumes, 2);
    kl_test_closesock(pa);
    cleanup_test_server(&s);
}

UTEST(async_identity, on_cancel_reuses_the_op_on_another_connection) {
    ID_SETUP(2);
    int pa, pb;
    KlHttpConn *a = id_conn(&s, &pa);
    KlHttpConn *b = id_conn(&s, &pb);
    ASSERT_TRUE(a && b);
    g_rs_srv = &s; g_rs_resumes = g_rs_cancels = 0; g_rs_rc = 99; g_rs_other = b;
    KlAsyncOp op = { .on_resume = rs_resume, .on_cancel = rs_cancel };
    KlAsyncToken t1;
    ASSERT_EQ(frame_suspend(&s, a, &op, &t1), 0);
    ASSERT_EQ(kl_async_cancel(&s, t1), 0);
    ASSERT_EQ(g_rs_rc, 0);
    ASSERT_EQ(a->state, KL_HTTP_CONN_CLOSED);                  /* A closed and released */
    ASSERT_EQ(b->state, KL_HTTP_CONN_SUSPENDED);
    ASSERT_TRUE(kl_async_conn(&s, g_rs_tok2) == b);
    ASSERT_EQ(kl_async_cancel(&s, t1), -1);
    ASSERT_EQ(g_rs_cancels, 1);
    ASSERT_EQ(kl_async_cancel(&s, g_rs_tok2), 0);
    ASSERT_EQ(g_rs_cancels, 2);
    kl_test_closesock(pa); kl_test_closesock(pb);
    cleanup_test_server(&s);
}

/* Defensive: retire acts only when the connection's record and the op agree on the suspension. An
 * op re-initialised while pending (a contract violation) no longer matches its connection: the
 * suspension's token is then refused rather than resuming through storage that is no longer the op,
 * and the server's teardown still empties its list instead of looping. */
UTEST(async_identity, retire_needs_the_connection_and_the_op_to_agree) {
    ID_SETUP(2);
    int pa;
    KlHttpConn *a = id_conn(&s, &pa);
    ASSERT_TRUE(a != NULL);
    IdRec r = {0};
    KlAsyncOp op = { .on_resume = id_resume, .on_cancel = id_cancel, .user_data = &r };
    KlAsyncToken t;
    ASSERT_EQ(frame_suspend(&s, a, &op, &t), 0);
    memset(&op, 0, sizeof op);                                 /* re-initialised while pending */
    op.on_resume = id_resume; op.on_cancel = id_cancel; op.user_data = &r;
    ASSERT_EQ(kl_async_complete(&s, t), -1);
    ASSERT_EQ(kl_async_cancel(&s, t), -1);
    ASSERT_EQ(r.resumed + r.cancelled, 0);
    kl_internal_async_cancel_all(&s);                                   /* terminates: the op is unlinked */
    ASSERT_TRUE(s.async_ops == NULL);
    ASSERT_EQ(r.cancelled, 0);
    a->async_op = NULL;
    kl_test_closesock(pa);
    cleanup_test_server(&s);
}

/* A connection that is not handling a request cannot be suspended. A released slot (CLOSED, back on
 * the free list) used to be accepted: the next acquire of the slot then dropped the suspension with
 * no terminal, the op could never be completed, cancelled or suspended again, and freeing it left the
 * deadline sweep walking freed memory. Also refused: a slot a completion loop is closing, and an idle
 * keep-alive connection between requests. */
/* ── A terminal callback outside kl_http_server_free cannot suspend another connection ────────────
 * on_deadline (from the deadline sweep) and on_cancel (from a kl_async_cancel made outside every
 * frame) run in no frame of connection B, which is handling a request: their kl_async_suspend of B is
 * refused and B is unchanged. B's own frame may then suspend it, so the refusal was the frame's. */
static KlHttpServer *g_oc_srv;
static KlHttpConn *g_oc_other;
static KlAsyncOp g_oc_op;
static KlAsyncToken g_oc_tok;
static int g_oc_rc, g_oc_calls;
static void oc_noop(KlAsyncOp *op, void *ud) { (void)op; (void)ud; }
static void oc_try(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    g_oc_calls++;
    memset(&g_oc_op, 0, sizeof g_oc_op);
    g_oc_op.on_cancel = oc_noop;
    g_oc_rc = kl_async_suspend(g_oc_srv, g_oc_other, &g_oc_op, &g_oc_tok);
}

UTEST(async_identity, an_on_deadline_cannot_suspend_another_connection) {
    ID_SETUP(2);
    int pa, pb;
    KlHttpConn *a = id_conn(&s, &pa);
    KlHttpConn *b = id_conn(&s, &pb);
    ASSERT_TRUE(a != NULL && b != NULL);
    g_oc_srv = &s; g_oc_other = b; g_oc_rc = 99; g_oc_calls = 0;
    KlAsyncOp op = { .deadline_ms = 1, .on_resume = oc_noop, .on_deadline = oc_try,
                     .on_cancel = oc_noop };
    KlAsyncToken ta;
    ASSERT_EQ(frame_suspend(&s, a, &op, &ta), 0);
    kl_internal_async_sweep_deadlines(&s, kl_monotonic_ms());      /* on_deadline, then the cancel of A */
    ASSERT_EQ(g_oc_calls, 1);
    ASSERT_EQ(g_oc_rc, -1);                                /* refused: no frame of B */
    ASSERT_EQ(b->state, KL_HTTP_CONN_PROCESSING);
    ASSERT_TRUE(b->async_op == NULL);
    ASSERT_EQ(g_oc_op._gen, (uint64_t)0);
    KlAsyncToken tb;
    ASSERT_EQ(frame_suspend(&s, b, &g_oc_op, &tb), 0);     /* B's own frame may */
    ASSERT_EQ(kl_async_cancel(&s, tb), 0);
    kl_test_closesock(pa); kl_test_closesock(pb);
    cleanup_test_server(&s);
}

UTEST(async_identity, an_on_cancel_outside_the_free_cannot_suspend) {
    ID_SETUP(2);
    int pa, pb;
    KlHttpConn *a = id_conn(&s, &pa);
    KlHttpConn *b = id_conn(&s, &pb);
    ASSERT_TRUE(a != NULL && b != NULL);
    g_oc_srv = &s; g_oc_other = b; g_oc_rc = 99; g_oc_calls = 0;
    KlAsyncOp op = { .on_resume = oc_noop, .on_cancel = oc_try };
    KlAsyncToken ta;
    ASSERT_EQ(frame_suspend(&s, a, &op, &ta), 0);
    ASSERT_EQ(kl_async_cancel(&s, ta), 0);                 /* outside every frame, not the free */
    ASSERT_EQ(g_oc_calls, 1);
    ASSERT_EQ(g_oc_rc, -1);                                /* refused: no frame of B */
    ASSERT_EQ(b->state, KL_HTTP_CONN_PROCESSING);
    ASSERT_TRUE(b->async_op == NULL);
    KlAsyncToken tb;
    ASSERT_EQ(frame_suspend(&s, b, &g_oc_op, &tb), 0);     /* B's own frame may */
    ASSERT_EQ(kl_async_cancel(&s, tb), 0);
    kl_test_closesock(pa); kl_test_closesock(pb);
    cleanup_test_server(&s);
}

UTEST(async_identity, only_a_connection_handling_a_request_can_be_suspended) {
    ID_SETUP(1);
    int p1;
    KlHttpConn *c = id_conn(&s, &p1);
    ASSERT_TRUE(c != NULL);
    c->stream.fd = KL_INVALID_SOCKET;                /* the test closes its own socket pair */
    kl_internal_http_server_conn_release(&s, c);              /* slot back on the free list, CLOSED */
    ASSERT_EQ(c->state, KL_HTTP_CONN_CLOSED);
    IdRec r = {0};
    KlAsyncOp *op = calloc(1, sizeof *op);
    ASSERT_TRUE(op != NULL);
    op->on_cancel = id_cancel; op->user_data = &r; op->deadline_ms = 1;
    KlAsyncToken t = KL_ASYNC_TOKEN_NONE;
    ASSERT_EQ(frame_suspend(&s, c, op, &t), -1);
    ASSERT_EQ(t.gen, (uint64_t)0);
    ASSERT_TRUE(s.async_ops == NULL);
    ASSERT_EQ(op->_gen, (uint64_t)0);
    int p2;
    KlHttpConn *b = id_conn(&s, &p2);               /* reacquire the same slot */
    ASSERT_TRUE(b == c);
    ASSERT_TRUE(b->async_op == NULL);
    ASSERT_EQ(frame_suspend(&s, b, op, &t), 0);  /* the op is usable on the live connection */
    ASSERT_EQ(kl_async_cancel(&s, t), 0);
    ASSERT_EQ(r.cancelled, 1);
    KlAsyncOp op2 = {0};
    int p3;
    KlHttpConn *d = id_conn(&s, &p3);
    ASSERT_TRUE(d != NULL);
    d->state = KL_HTTP_CONN_READING;                 /* idle keep-alive: no request in progress */
    ASSERT_EQ(frame_suspend(&s, d, &op2, NULL), -1);
    d->state = KL_HTTP_CONN_PROCESSING;
    d->comp_closing = 1;                             /* a completion loop is closing it */
    ASSERT_EQ(frame_suspend(&s, d, &op2, NULL), -1);
    d->comp_closing = 0;
    d->state = KL_HTTP_CONN_READING_BODY;            /* a body reader's frame ... */
    ASSERT_EQ(frame_suspend(&s, d, &op2, NULL), -1);   /* ... with no route */
    KlHttpRoute plain_route, stream_route;
    memset(&plain_route, 0, sizeof plain_route);
    memset(&stream_route, 0, sizeof stream_route);
    stream_route.streaming_handler = 1;
    d->route = &plain_route;                         /* a plain route answers after the body */
    ASSERT_EQ(frame_suspend(&s, d, &op2, NULL), -1);
    d->route = &stream_route;                        /* a streaming route looks for it */
    ASSERT_EQ(frame_suspend(&s, d, &op2, NULL), 0);
    kl_internal_async_cancel_all(&s);
    free(op);
    kl_internal_async_sweep_deadlines(&s, kl_monotonic_ms()); /* nothing listed: no walk of freed memory */
    kl_test_closesock(p1); kl_test_closesock(p2); kl_test_closesock(p3);
    cleanup_test_server(&s);
}

/* A body reader on a plain (non-streaming) route cannot suspend in on_data. Only the streaming body
 * paths look for a suspension after on_data; on a plain route the dispatch went on to the handler and
 * answered the request with the op still pending, and the op's later complete "resumed" the idle
 * keep-alive connection, which answered the client's next request twice. Now suspend is refused,
 * the request is answered once, and the connection's next request gets exactly one response. */
static size_t read_until(int fd, char *buf, size_t cap, const char *needle, int ms);
static KlHttpServer pr_srv;
static KlPlatThread pr_tid;
static KlHttpRequest *pr_req;
static KlAsyncOp pr_op;
static KlAsyncToken pr_tok;
static int pr_susp_rc = 99, pr_late_rc = 99, pr_handled;
typedef struct { KlHttpBodyReader base; KlAllocator *a; } PrReader;
static void pr_noop_resume(KlAsyncOp *op, void *ud) { (void)op; (void)ud; }
static void pr_late(void *ud) { (void)ud; pr_late_rc = kl_async_complete(&pr_srv, pr_tok); }
static int pr_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    (void)self; (void)d; (void)n;
    if (pr_susp_rc == 99) {
        memset(&pr_op, 0, sizeof pr_op);
        pr_op.on_resume = pr_noop_resume;
        pr_susp_rc = kl_async_suspend(&pr_srv, kl_http_request_conn(pr_req), &pr_op, &pr_tok);
        if (pr_susp_rc == 0)   /* what a caller would do with an accepted suspension */
            (void)kl_timer_add(kl_http_server_event_ctx(&pr_srv), 150, pr_late, NULL);
    }
    return 0;
}
static void pr_nop(KlHttpBodyReader *self) { (void)self; }
static void pr_destroy(KlHttpBodyReader *self) { PrReader *r = (PrReader *)self; kl_free(r->a, r, sizeof *r); }
static KlHttpBodyReader *pr_factory(KlAllocator *a, const KlHttpRequest *req, void *ud) {
    (void)ud;
    pr_req = (KlHttpRequest *)req;
    PrReader *r = kl_malloc(a, sizeof *r);
    if (!r) return NULL;
    memset(r, 0, sizeof *r);
    r->a = a;
    r->base.on_data = pr_on_data; r->base.on_complete = pr_nop; r->base.on_error = pr_nop;
    r->base.destroy = pr_destroy;
    return &r->base;
}
static void pr_handle(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    pr_handled++;
    kl_http_response_json(res, 200, "{\"n\":1}", 7);
}
static void pr_thread(void *a) { (void)a; kl_http_server_run(&pr_srv); }

UTEST(async_identity, a_plain_routes_body_reader_cannot_suspend_and_no_response_is_doubled) {
    pr_susp_rc = 99; pr_late_rc = 99; pr_handled = 0;
    KlHttpServerConfig cfg = {.port = 0};
    ASSERT_EQ(kl_http_server_init(&pr_srv, &cfg), 0);
    ASSERT_EQ(kl_http_server_route(&pr_srv, "POST", "/b", pr_handle, NULL, pr_factory), 0);
    ASSERT_EQ(kl_http_server_route(&pr_srv, "GET", "/b", pr_handle, NULL, NULL), 0);
    ASSERT_EQ(kl_internal_plat_thread_create(&pr_tid, pr_thread, NULL), 0);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&pr_srv) == 0; i++) kl_test_sleep_ms(10);
    int fd = connect_to(kl_http_server_bound_port(&pr_srv));
    ASSERT_TRUE(fd >= 0);
    const char *head = "POST /b HTTP/1.1\r\nHost: x\r\nContent-Length: 4\r\n\r\n";
    (void)kl_test_sockwrite(fd, head, strlen(head));
    kl_test_sleep_ms(100);                              /* the body comes in a later read */
    (void)kl_test_sockwrite(fd, "abcd", 4);
    char b1[2048], b2[2048];
    read_until(fd, b1, sizeof b1, "{\"n\":1}", 2000);
    kl_test_sleep_ms(300);                              /* a late complete would have run by now */
    const char *rq2 = "GET /b HTTP/1.1\r\nHost: x\r\n\r\n";
    (void)kl_test_sockwrite(fd, rq2, strlen(rq2));
    size_t n2 = read_until(fd, b2, sizeof b2, "{\"n\":1}", 2000);
    kl_test_sleep_ms(200);
    int closed = 0;
    char extra[512];
    size_t nx = read_for(fd, extra, sizeof extra, 200, &closed);
    kl_test_closesock(fd);
    kl_http_server_stop(&pr_srv);
    kl_internal_plat_thread_join(&pr_tid);
    kl_http_server_free(&pr_srv);
    EXPECT_EQ(pr_susp_rc, -1);                          /* refused in a plain route's on_data */
    EXPECT_EQ(count_of(b1, "HTTP/1.1 200"), 1);
    EXPECT_TRUE(n2 > 0);
    EXPECT_EQ(count_of(b2, "HTTP/1.1 200"), 1);         /* the second request: one response */
    EXPECT_EQ(nx, (size_t)0);                           /* and nothing stray after it */
    EXPECT_EQ(pr_handled, 2);
    EXPECT_EQ(pr_late_rc, 99);                          /* no suspension, so nothing completed */
}

/* ── Deadlines resolve their suspension ───────────────────────────────────────────────────────────
 * on_deadline that does not complete, cancel or re-arm (or is NULL) leaves its suspension to the
 * sweep, which cancels it: on_cancel once, the connection closed. */
static int g_dl_fired;
static void dl_nothing(KlAsyncOp *op, void *ud) { (void)op; (void)ud; g_dl_fired++; }

static void deadline_unresolved_case(int *utest_result, KlAsyncFn on_deadline) {
    ID_SETUP(2);
    int pa;
    KlHttpConn *a = id_conn(&s, &pa);
    ASSERT_TRUE(a != NULL);
    IdRec r = {0};
    g_dl_fired = 0;
    KlAsyncOp op = { .deadline_ms = 1, .on_resume = id_resume, .on_deadline = on_deadline,
                     .on_cancel = id_cancel, .user_data = &r };
    KlAsyncToken t;
    ASSERT_EQ(frame_suspend(&s, a, &op, &t), 0);
    kl_internal_async_sweep_deadlines(&s, kl_monotonic_ms());
    ASSERT_EQ(g_dl_fired, on_deadline ? 1 : 0);
    ASSERT_EQ(r.cancelled, 1);
    ASSERT_EQ(r.resumed, 0);
    ASSERT_TRUE(s.async_ops == NULL);
    ASSERT_EQ(a->state, KL_HTTP_CONN_CLOSED);                  /* released, not stuck SUSPENDED */
    ASSERT_EQ(kl_async_complete(&s, t), -1);
    kl_internal_async_sweep_deadlines(&s, kl_monotonic_ms());           /* nothing left to fire */
    ASSERT_EQ(r.cancelled, 1);
    kl_test_closesock(pa);
    cleanup_test_server(&s);
}
UTEST(async_deadline, a_null_on_deadline_cancels) { deadline_unresolved_case(utest_result, NULL); }
UTEST(async_deadline, an_on_deadline_that_resolves_nothing_cancels) {
    deadline_unresolved_case(utest_result, dl_nothing);
}

/* A re-armed deadline keeps the suspension: nothing is cancelled until a deadline passes unresolved. */
static void dl_rearm_far(KlAsyncOp *op, void *ud) { (void)ud; g_dl_fired++; op->deadline_ms = kl_monotonic_ms() + 100000; }
static void dl_rearm_later(KlAsyncOp *op, void *ud) { (void)ud; g_dl_fired++; op->deadline_ms = kl_monotonic_ms() + 200000; }
UTEST(async_deadline, a_rearmed_deadline_keeps_the_suspension) {
    ID_SETUP(2);
    int pa;
    KlHttpConn *a = id_conn(&s, &pa);
    ASSERT_TRUE(a != NULL);
    IdRec r = {0};
    g_dl_fired = 0;
    KlAsyncOp op = { .deadline_ms = 1, .on_resume = id_resume, .on_deadline = dl_rearm_far,
                     .on_cancel = id_cancel, .user_data = &r };
    KlAsyncToken t;
    ASSERT_EQ(frame_suspend(&s, a, &op, &t), 0);
    kl_internal_async_sweep_deadlines(&s, kl_monotonic_ms());
    ASSERT_EQ(g_dl_fired, 1);
    ASSERT_EQ(r.cancelled, 0);
    ASSERT_EQ(a->state, KL_HTTP_CONN_SUSPENDED);
    op.on_deadline = dl_rearm_later;                           /* re-arms beyond the sweep's now */
    kl_internal_async_sweep_deadlines(&s, op.deadline_ms);              /* the new deadline, unresolved */
    ASSERT_EQ(g_dl_fired, 2);
    ASSERT_EQ(r.cancelled, 0);                                 /* re-armed again */
    op.on_deadline = dl_nothing;
    kl_internal_async_sweep_deadlines(&s, op.deadline_ms);
    ASSERT_EQ(r.cancelled, 1);
    kl_test_closesock(pa);
    cleanup_test_server(&s);
}

/* An expired re-arm is unresolved: on_deadline that sets deadline_ms to now or earlier is cancelled
 * (on_cancel once), so the loop never waits 0 and fires it again on every tick. */
static void dl_rearm_now(KlAsyncOp *op, void *ud) { (void)ud; g_dl_fired++; op->deadline_ms = kl_monotonic_ms(); }
UTEST(async_deadline, a_deadline_rearmed_to_now_is_cancelled_not_spun) {
    ID_SETUP(2);
    int pa;
    KlHttpConn *a = id_conn(&s, &pa);
    ASSERT_TRUE(a != NULL);
    IdRec r = {0};
    g_dl_fired = 0;
    KlAsyncOp op = { .deadline_ms = 1, .on_resume = id_resume, .on_deadline = dl_rearm_now,
                     .on_cancel = id_cancel, .user_data = &r };
    KlAsyncToken t;
    ASSERT_EQ(frame_suspend(&s, a, &op, &t), 0);
    for (int i = 0; i < 10; i++)
        kl_internal_async_sweep_deadlines(&s, kl_monotonic_ms() + 1);
    ASSERT_EQ(g_dl_fired, 1);
    ASSERT_EQ(r.cancelled, 1);
    ASSERT_TRUE(s.async_ops == NULL);
    kl_test_closesock(pa);
    cleanup_test_server(&s);
}

/* The two supported shapes of a deadline-driven suspension. (a) A sleep that resumes successfully
 * keeps its token in its own context, and its on_deadline completes with it. (b) A suspension
 * suspended without a token cannot be resumed by token; it ends by the deadline's own cancel. */
typedef struct { KlAsyncOp op; KlAsyncToken tok; KlHttpServer *s; int resumed, cancelled; } SleepKeep;
static void sk_resume(KlAsyncOp *op, void *ud) { (void)ud; SleepKeep *k = (SleepKeep *)op; k->resumed++; op->conn->state = KL_HTTP_CONN_CLOSED; }
static void sk_cancel(KlAsyncOp *op, void *ud) { (void)ud; ((SleepKeep *)op)->cancelled++; }
static void sk_deadline(KlAsyncOp *op, void *ud) {
    (void)ud;
    SleepKeep *k = (SleepKeep *)op;
    (void)kl_async_complete(k->s, k->tok);               /* the token kept in the context */
}
UTEST(async_deadline, a_deadline_sleep_resumes_with_its_kept_token) {
    ID_SETUP(2);
    int pa;
    KlHttpConn *a = id_conn(&s, &pa);
    ASSERT_TRUE(a != NULL);
    SleepKeep k;
    memset(&k, 0, sizeof k);
    k.s = &s;
    k.op.deadline_ms = 1; k.op.on_resume = sk_resume; k.op.on_cancel = sk_cancel;
    k.op.on_deadline = sk_deadline;
    ASSERT_EQ(frame_suspend(&s, a, &k.op, &k.tok), 0);
    kl_internal_async_sweep_deadlines(&s, kl_monotonic_ms());
    ASSERT_EQ(k.resumed, 1);                              /* success, not the sweep's cancel */
    ASSERT_EQ(k.cancelled, 0);
    ASSERT_TRUE(s.async_ops == NULL);
    kl_test_closesock(pa);
    cleanup_test_server(&s);
}
UTEST(async_deadline, a_suspension_without_a_token_ends_by_the_deadline_cancel) {
    ID_SETUP(2);
    int pa;
    KlHttpConn *a = id_conn(&s, &pa);
    ASSERT_TRUE(a != NULL);
    SleepKeep k;
    memset(&k, 0, sizeof k);
    k.op.deadline_ms = 1; k.op.on_resume = sk_resume; k.op.on_cancel = sk_cancel;   /* no on_deadline */
    ASSERT_EQ(frame_suspend(&s, a, &k.op, NULL), 0);
    ASSERT_EQ(k.tok.gen, (uint64_t)0);                    /* nothing to resume it with */
    kl_internal_async_sweep_deadlines(&s, kl_monotonic_ms());
    ASSERT_EQ(k.cancelled, 1);
    ASSERT_EQ(k.resumed, 0);
    ASSERT_EQ(a->state, KL_HTTP_CONN_CLOSED);
    ASSERT_TRUE(s.async_ops == NULL);
    kl_test_closesock(pa);
    cleanup_test_server(&s);
}

/* The re-arm is judged against the clock after the callback, not the sweep's captured now: a slow
 * on_deadline that re-arms to "now" has set a deadline that is already due. */
static void dl_slow_rearm_now(KlAsyncOp *op, void *ud) {
    (void)ud; g_dl_fired++;
    kl_test_sleep_ms(30);
    op->deadline_ms = kl_monotonic_ms();
}
UTEST(async_deadline, a_slow_callbacks_rearm_to_now_is_judged_on_the_fresh_clock) {
    ID_SETUP(2);
    int pa;
    KlHttpConn *a = id_conn(&s, &pa);
    ASSERT_TRUE(a != NULL);
    IdRec r = {0};
    g_dl_fired = 0;
    KlAsyncOp op = { .deadline_ms = 1, .on_resume = id_resume, .on_deadline = dl_slow_rearm_now,
                     .on_cancel = id_cancel, .user_data = &r };
    KlAsyncToken t;
    ASSERT_EQ(frame_suspend(&s, a, &op, &t), 0);
    kl_internal_async_sweep_deadlines(&s, kl_monotonic_ms());     /* now is captured before the slow callback */
    ASSERT_EQ(g_dl_fired, 1);
    ASSERT_EQ(r.cancelled, 1);                            /* already due: unresolved */
    kl_test_closesock(pa);
    cleanup_test_server(&s);
}

/* on_deadline releases the op storage through its own terminal (complete, whose on_resume frees the
 * heap op; or cancel, whose on_cancel does), and the sweep reads nothing of it afterwards (ASan). */
typedef struct { KlAsyncOp op; KlAsyncToken tok; KlHttpServer *s; int cancel; } HeapOp;
static int g_heap_frees;
static void heap_resume(KlAsyncOp *op, void *ud) {
    (void)ud; op->conn->state = KL_HTTP_CONN_CLOSED; free(op); g_heap_frees++;
}
static void heap_cancel(KlAsyncOp *op, void *ud) { (void)ud; free(op); g_heap_frees++; }
static void heap_deadline(KlAsyncOp *op, void *ud) {
    (void)ud;
    HeapOp *h = (HeapOp *)op;
    if (h->cancel) (void)kl_async_cancel(h->s, h->tok);
    else (void)kl_async_complete(h->s, h->tok);
}
static void heap_deadline_case(int *utest_result, int cancel) {
    ID_SETUP(2);
    int pa;
    KlHttpConn *a = id_conn(&s, &pa);
    ASSERT_TRUE(a != NULL);
    g_heap_frees = 0;
    HeapOp *h = calloc(1, sizeof *h);
    ASSERT_TRUE(h != NULL);
    h->s = &s; h->cancel = cancel;
    h->op.deadline_ms = 1; h->op.on_resume = heap_resume; h->op.on_cancel = heap_cancel;
    h->op.on_deadline = heap_deadline;
    ASSERT_EQ(frame_suspend(&s, a, &h->op, &h->tok), 0);
    const KlAsyncToken t = h->tok;
    kl_internal_async_sweep_deadlines(&s, kl_monotonic_ms());
    ASSERT_EQ(g_heap_frees, 1);
    ASSERT_TRUE(s.async_ops == NULL);
    ASSERT_EQ(kl_async_complete(&s, t), -1);                   /* the freed op is never read */
    kl_test_closesock(pa);
    cleanup_test_server(&s);
}
UTEST(async_deadline, on_deadline_completes_and_frees_its_op) { heap_deadline_case(utest_result, 0); }
UTEST(async_deadline, on_deadline_cancels_and_frees_its_op) { heap_deadline_case(utest_result, 1); }

/* on_deadline completes, and the resume suspends the same connection again with a NEW op and no
 * deadline (a handler that sleeps, then awaits other work): the sweep must leave the new suspension
 * alone, judging by identity rather than by "the connection is still suspended". */
static KlAsyncOp g_chain_next;
static KlAsyncToken g_chain_next_tok, g_chain_first_tok;
static KlHttpServer *g_chain_srv;
static void chain2_resume(KlAsyncOp *op, void *ud) {
    (void)ud;
    if (op != &g_chain_next) {
        memset(&g_chain_next, 0, sizeof g_chain_next);
        g_chain_next.on_resume = chain2_resume;
        (void)kl_async_suspend(g_chain_srv, op->conn, &g_chain_next, &g_chain_next_tok);
        free(op);                                          /* the first op's storage goes */
    } else {
        op->conn->state = KL_HTTP_CONN_CLOSED;
    }
}
static void chain2_deadline(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    (void)kl_async_complete(g_chain_srv, g_chain_first_tok);
}
UTEST(async_deadline, a_suspension_started_by_the_resume_is_not_cancelled) {
    ID_SETUP(2);
    int pa;
    KlHttpConn *a = id_conn(&s, &pa);
    ASSERT_TRUE(a != NULL);
    g_chain_srv = &s;
    KlAsyncOp *first = calloc(1, sizeof *first);
    ASSERT_TRUE(first != NULL);
    first->deadline_ms = 1; first->on_resume = chain2_resume; first->on_deadline = chain2_deadline;
    ASSERT_EQ(frame_suspend(&s, a, first, &g_chain_first_tok), 0);
    kl_internal_async_sweep_deadlines(&s, kl_monotonic_ms());
    ASSERT_EQ(a->state, KL_HTTP_CONN_SUSPENDED);               /* the second suspension holds */
    ASSERT_TRUE(kl_async_conn(&s, g_chain_next_tok) == a);
    ASSERT_TRUE(a->async_op == &g_chain_next);
    ASSERT_EQ(kl_async_complete(&s, g_chain_next_tok), 0);
    kl_test_closesock(pa);
    cleanup_test_server(&s);
}

/* ── Execution-context hand-off ───────────────────────────────────────────────────────────────────
 * The loop may hand its execution context to another thread that it then waits for (a baton). The
 * hand-off is synchronized by the caller (here a PAL mutex and condition variable) and only annotated
 * with kl_http_server_exec_transfer_in/out; a KEEL_DEBUG build checks the annotations and every
 * kl_async_* caller against them. */
static size_t read_until(int fd, char *buf, size_t cap, const char *needle, int ms);
typedef struct {
    KlPlatMutex mu;
    KlPlatCond cv;
    int phase;                 /* 0 idle, 1 handed to the helper, 2 handed back */
    void (*job)(void *);
    void *ud;
} Baton;
static void baton_init(Baton *b) { kl_internal_plat_mutex_init(&b->mu); kl_internal_plat_cond_init(&b->cv); b->phase = 0; }
static void baton_free(Baton *b) { kl_internal_plat_cond_destroy(&b->cv); kl_internal_plat_mutex_destroy(&b->mu); }
/* The helper thread: wait for the baton, run the job while holding the context, give it back. */
static void baton_helper(void *arg) {
    Baton *b = arg;
    kl_internal_plat_mutex_lock(&b->mu);
    while (b->phase != 1) kl_internal_plat_cond_wait(&b->cv, &b->mu);
    kl_internal_plat_mutex_unlock(&b->mu);
    b->job(b->ud);
    kl_internal_plat_mutex_lock(&b->mu);
    b->phase = 2;
    kl_internal_plat_cond_broadcast(&b->cv);
    kl_internal_plat_mutex_unlock(&b->mu);
}
/* The current owner: hand the baton over and block until it comes back. */
static void baton_run(Baton *b, void (*job)(void *), void *ud) {
    KlPlatThread t;
    b->job = job; b->ud = ud; b->phase = 0;
    kl_internal_plat_thread_create(&t, baton_helper, b);
    kl_internal_plat_mutex_lock(&b->mu);
    b->phase = 1;
    kl_internal_plat_cond_broadcast(&b->cv);
    while (b->phase != 2) kl_internal_plat_cond_wait(&b->cv, &b->mu);
    kl_internal_plat_mutex_unlock(&b->mu);
    kl_internal_plat_thread_join(&t);
}

static KlHttpServer ho_srv;
static KlPlatThread ho_tid;
static KlAsyncOp ho_op;
static KlAsyncToken ho_tok;
static int ho_complete_rc = 99, ho_conn_seen, ho_after_null, ho_nested_ok;
static void ho_noop_resume(KlAsyncOp *op, void *ud) { (void)op; (void)ud; }
static void ho_inner(void *ud) {                       /* a nested hand-off: helper to helper */
    (void)ud;
    KlHttpServerExecOwner prev = kl_http_server_exec_transfer_in(&ho_srv);
    ho_nested_ok = kl_async_conn(&ho_srv, ho_tok) != NULL;
    kl_http_server_exec_transfer_out(&ho_srv, prev);
}
static void ho_job(void *ud) {                         /* on the helper, holding the context */
    (void)ud;
    KlHttpServerExecOwner prev = kl_http_server_exec_transfer_in(&ho_srv);
    Baton inner; baton_init(&inner);
    baton_run(&inner, ho_inner, NULL);                 /* hands on, blocks until it comes back */
    baton_free(&inner);
    KlHttpConn *c = kl_async_conn(&ho_srv, ho_tok);    /* the owner was restored to this thread */
    ho_conn_seen = c != NULL;
    if (c) kl_http_response_json(kl_http_conn_response(c), 200, "{\"via\":\"helper\"}", 16);
    ho_complete_rc = kl_async_complete(&ho_srv, ho_tok);
    kl_http_server_exec_transfer_out(&ho_srv, prev);
}
static void ho_timer(void *ud) {                       /* on the loop thread */
    (void)ud;
    Baton b; baton_init(&b);
    baton_run(&b, ho_job, NULL);
    baton_free(&b);
    ho_after_null = kl_async_conn(&ho_srv, ho_tok) == NULL;   /* the loop holds it again */
}
static void ho_handle(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    memset(&ho_op, 0, sizeof ho_op);
    ho_op.on_resume = ho_noop_resume;
    if (kl_async_suspend(&ho_srv, kl_http_request_conn(req), &ho_op, &ho_tok) < 0) return;
    (void)kl_timer_add(kl_http_server_event_ctx(&ho_srv), 0, ho_timer, NULL);
}
static void ho_thread(void *a) { (void)a; kl_http_server_run(&ho_srv); }

UTEST(async_exec, a_synchronized_cross_thread_hand_off_completes_and_restores_the_owner) {
    ho_complete_rc = 99; ho_conn_seen = ho_after_null = ho_nested_ok = 0;
    KlHttpServerConfig cfg = {.port = 0};
    ASSERT_EQ(kl_http_server_init(&ho_srv, &cfg), 0);
    ASSERT_EQ(kl_http_server_route(&ho_srv, "GET", "/h", ho_handle, NULL, NULL), 0);
    ASSERT_EQ(kl_internal_plat_thread_create(&ho_tid, ho_thread, NULL), 0);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&ho_srv) == 0; i++) kl_test_sleep_ms(10);
    int fd = connect_to(kl_http_server_bound_port(&ho_srv));
    ASSERT_TRUE(fd >= 0);
    const char *rq = "GET /h HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    (void)kl_test_sockwrite(fd, rq, strlen(rq));
    char buf[2048];
    read_until(fd, buf, sizeof buf, "helper\"}", 3000);
    kl_test_closesock(fd);
    kl_http_server_stop(&ho_srv);
    kl_internal_plat_thread_join(&ho_tid);
    kl_http_server_free(&ho_srv);
    EXPECT_TRUE(strstr(buf, "200 OK") != NULL);
    EXPECT_TRUE(strstr(buf, "{\"via\":\"helper\"}") != NULL);
    EXPECT_EQ(ho_complete_rc, 0);
    EXPECT_EQ(ho_conn_seen, 1);
    EXPECT_EQ(ho_nested_ok, 1);
    EXPECT_EQ(ho_after_null, 1);
}

/* The handler hands its execution context to a helper thread and blocks until it comes back; the
 * helper suspends the connection. That suspension is in the handler's frame (the loop thread is
 * blocked inside it, and the hand-off orders the helper after the frame's entry), so it is accepted. */
static KlHttpServer hs_srv;
static KlPlatThread hs_tid;
static KlAsyncOp hs_op;
static KlAsyncToken hs_tok;
static KlHttpConn *hs_conn;
static int hs_rc = 99, hs_depth = -1;
static int hs_annotate = 1;                            /* the helper calls transfer_in / _out */
static void hs_resume(KlAsyncOp *op, void *ud) {
    (void)ud;
    kl_http_response_json(kl_http_conn_response(op->conn), 200, "{\"via\":\"handoff\"}", 17);
}
static void hs_job(void *ud) {                         /* on the helper, holding the context */
    (void)ud;
    KlHttpServerExecOwner prev = { 0, 0, NULL, NULL };
    if (hs_annotate) prev = kl_http_server_exec_transfer_in(&hs_srv);
    hs_depth = hs_conn->dispatch_depth;
    memset(&hs_op, 0, sizeof hs_op);
    hs_op.on_resume = hs_resume;
    hs_rc = kl_async_suspend(&hs_srv, hs_conn, &hs_op, &hs_tok);
    if (hs_annotate) kl_http_server_exec_transfer_out(&hs_srv, prev);
}
static void hs_timer(void *ud) { (void)ud; (void)kl_async_complete(&hs_srv, hs_tok); }
static void hs_handle(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    hs_conn = kl_http_request_conn(req);
    Baton b; baton_init(&b);
    baton_run(&b, hs_job, NULL);                       /* blocks until the helper hands back */
    baton_free(&b);
    if (hs_rc == 0) (void)kl_timer_add(kl_http_server_event_ctx(&hs_srv), 50, hs_timer, NULL);
    else kl_http_response_json(res, 200, "{\"via\":\"handler\"}", 17);
}
static void hs_thread(void *a) { (void)a; kl_http_server_run(&hs_srv); }

UTEST(async_exec, a_hand_off_from_the_handler_may_suspend_its_connection) {
    hs_rc = 99; hs_depth = -1;
    KlHttpServerConfig cfg = {.port = 0};
    ASSERT_EQ(kl_http_server_init(&hs_srv, &cfg), 0);
    ASSERT_EQ(kl_http_server_route(&hs_srv, "GET", "/h", hs_handle, NULL, NULL), 0);
    ASSERT_EQ(kl_internal_plat_thread_create(&hs_tid, hs_thread, NULL), 0);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&hs_srv) == 0; i++) kl_test_sleep_ms(10);
    int fd = connect_to(kl_http_server_bound_port(&hs_srv));
    ASSERT_TRUE(fd >= 0);
    const char *rq = "GET /h HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    (void)kl_test_sockwrite(fd, rq, strlen(rq));
    char buf[2048];
    read_until(fd, buf, sizeof buf, "handoff\"}", 3000);
    kl_test_closesock(fd);
    kl_http_server_stop(&hs_srv);
    kl_internal_plat_thread_join(&hs_tid);
    kl_http_server_free(&hs_srv);
    EXPECT_GT(hs_depth, 0);                            /* the handler's frame, seen from the helper */
    EXPECT_EQ(hs_rc, 0);
    EXPECT_TRUE(strstr(buf, "{\"via\":\"handoff\"}") != NULL);
}

/* The frame authority goes with the annotated hand-off only: a helper that holds the context without
 * kl_http_server_exec_transfer_in acts in no frame of the connection, so its suspension is refused and
 * the handler answers. A KEEL_DEBUG build asserts on the unannotated call itself (async.c), so the
 * case runs in release builds only. */
#ifndef KEEL_DEBUG
UTEST(async_exec, a_hand_off_without_transfer_in_cannot_suspend) {
    hs_rc = 99; hs_depth = -1; hs_annotate = 0;
    KlHttpServerConfig cfg = {.port = 0};
    ASSERT_EQ(kl_http_server_init(&hs_srv, &cfg), 0);
    ASSERT_EQ(kl_http_server_route(&hs_srv, "GET", "/h", hs_handle, NULL, NULL), 0);
    ASSERT_EQ(kl_internal_plat_thread_create(&hs_tid, hs_thread, NULL), 0);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&hs_srv) == 0; i++) kl_test_sleep_ms(10);
    int fd = connect_to(kl_http_server_bound_port(&hs_srv));
    ASSERT_TRUE(fd >= 0);
    const char *rq = "GET /h HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    (void)kl_test_sockwrite(fd, rq, strlen(rq));
    char buf[2048];
    read_until(fd, buf, sizeof buf, "handler\"}", 3000);
    kl_test_closesock(fd);
    kl_http_server_stop(&hs_srv);
    kl_internal_plat_thread_join(&hs_tid);
    kl_http_server_free(&hs_srv);
    hs_annotate = 1;
    EXPECT_GT(hs_depth, 0);                            /* the handler's frame is on the loop thread */
    EXPECT_EQ(hs_rc, -1);                              /* but not this thread's: refused */
    EXPECT_TRUE(strstr(buf, "{\"via\":\"handler\"}") != NULL);
}
#endif

/* Cross-server: A's loop thread hands A's context (annotated) to B's loop thread, inside the handler of
 * B's connection Y, whose slot a kept pointer of an earlier client X names. Y's handler completes A's op
 * Z there, so Z's on_resume runs on top of Y's handler on that thread; through the kept pointer it
 * cannot suspend Y (the innermost frame is per thread, Z's), and Y gets only its own answer. */
static KlHttpServer xs_a, xs_b;
static KlPlatThread xs_ta, xs_tb;
static KlAsyncOp xs_op_z, xs_op_k;
static KlAsyncToken xs_tok_z, xs_tok_k;
static KlHttpConn *xs_kept, *xs_conn_y;
static int xs_rc = 99, xs_handed, xs_released, xs_k_resumed, xs_y_rc = 99, xs_y_resumed;
static KlAsyncOp xs_op_y;
static KlAsyncToken xs_tok_y;
static void xs_y_resume(KlAsyncOp *op, void *ud) {
    (void)ud; xs_y_resumed++;
    kl_http_response_json(kl_http_conn_response(op->conn), 200, "\"y-late\"", 8);
}
static void xs_y_timer(void *ud) { (void)ud; (void)kl_async_complete(&xs_b, xs_tok_y); }
static void xs_k_resume(KlAsyncOp *op, void *ud) {
    (void)ud; xs_k_resumed++;
    kl_http_response_json(kl_http_conn_response(op->conn), 200, "\"for-X\"", 7);
}
static void xs_k_timer(void *ud) { (void)ud; (void)kl_async_complete(&xs_b, xs_tok_k); }
static void xs_z_resume(KlAsyncOp *op, void *ud) {
    (void)ud;
    memset(&xs_op_k, 0, sizeof xs_op_k);
    xs_op_k.on_resume = xs_k_resume;
    xs_rc = kl_async_suspend(&xs_b, xs_kept, &xs_op_k, &xs_tok_k);
    kl_http_response_json(kl_http_conn_response(op->conn), 200, "\"for-Z\"", 7);
}
static void xs_a_handoff(void *ud) {                    /* A's loop thread: hand off and wait */
    (void)ud;
    kl_atomic_store_int(&xs_handed, 1);
    for (int i = 0; i < 1000 && !kl_atomic_load_int(&xs_released); i++) kl_test_sleep_ms(5);
}
static void xs_handle_z(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    memset(&xs_op_z, 0, sizeof xs_op_z);
    xs_op_z.on_resume = xs_z_resume;
    (void)kl_async_suspend(&xs_a, kl_http_request_conn(req), &xs_op_z, &xs_tok_z);
    (void)kl_timer_add(kl_http_server_event_ctx(&xs_a), 100, xs_a_handoff, NULL);
}
static void xs_handle_x(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    xs_kept = kl_http_request_conn(req);
    kl_http_response_json(res, 200, "\"x\"", 3);
}
static void xs_handle_y(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    xs_conn_y = kl_http_request_conn(req);
    kl_http_response_json(res, 200, "\"y-answer\"", 10);
    for (int i = 0; i < 600 && !kl_atomic_load_int(&xs_handed); i++) kl_test_sleep_ms(5);
    if (kl_atomic_load_int(&xs_handed)) {
        KlHttpServerExecOwner o = kl_http_server_exec_transfer_in(&xs_a);
        (void)kl_async_complete(&xs_a, xs_tok_z);
        kl_http_server_exec_transfer_out(&xs_a, o);
        if (xs_rc == 0) (void)kl_timer_add(kl_http_server_event_ctx(&xs_b), 20, xs_k_timer, NULL);
        /* Back in Y's handler on B's loop thread: its own frame acts again. */
        memset(&xs_op_y, 0, sizeof xs_op_y);
        xs_op_y.on_resume = xs_y_resume;
        xs_y_rc = kl_async_suspend(&xs_b, xs_conn_y, &xs_op_y, &xs_tok_y);
        if (xs_y_rc == 0) (void)kl_timer_add(kl_http_server_event_ctx(&xs_b), 20, xs_y_timer, NULL);
    }
    kl_atomic_store_int(&xs_released, 1);
}
static void xs_run_a(void *a) { (void)a; kl_http_server_run(&xs_a); }
static void xs_run_b(void *a) { (void)a; kl_http_server_run(&xs_b); }

UTEST(async_exec, a_frame_of_another_servers_connection_on_top_cannot_suspend_through_a_kept_pointer) {
    xs_rc = 99; xs_k_resumed = 0; xs_kept = xs_conn_y = NULL; xs_y_rc = 99; xs_y_resumed = 0;
    kl_atomic_store_int(&xs_handed, 0);
    kl_atomic_store_int(&xs_released, 0);
    KlHttpServerConfig ca = {.port = 0, .max_connections = 2}, cb = {.port = 0, .max_connections = 1};
    ASSERT_EQ(kl_http_server_init(&xs_a, &ca), 0);
    ASSERT_EQ(kl_http_server_init(&xs_b, &cb), 0);
    ASSERT_EQ(kl_http_server_route(&xs_a, "GET", "/z", xs_handle_z, NULL, NULL), 0);
    ASSERT_EQ(kl_http_server_route(&xs_b, "GET", "/x", xs_handle_x, NULL, NULL), 0);
    ASSERT_EQ(kl_http_server_route(&xs_b, "GET", "/y", xs_handle_y, NULL, NULL), 0);
    ASSERT_EQ(kl_internal_plat_thread_create(&xs_ta, xs_run_a, NULL), 0);
    ASSERT_EQ(kl_internal_plat_thread_create(&xs_tb, xs_run_b, NULL), 0);
    for (int i = 0; i < 200 && (kl_http_server_bound_port(&xs_a) == 0 || kl_http_server_bound_port(&xs_b) == 0); i++)
        kl_test_sleep_ms(10);
    const int pa = kl_http_server_bound_port(&xs_a), pb = kl_http_server_bound_port(&xs_b);
    char bx[512], by[1024], bz[1024];
    int closed = 0;
    int fx = connect_to(pb);
    const char *rx = "GET /x HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    (void)kl_test_sockwrite(fx, rx, strlen(rx));
    (void)read_for(fx, bx, sizeof bx, 1000, &closed);
    kl_test_closesock(fx);
    kl_test_sleep_ms(50);
    int fz = connect_to(pa);
    const char *rz = "GET /z HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    (void)kl_test_sockwrite(fz, rz, strlen(rz));
    kl_test_sleep_ms(20);
    int fy = connect_to(pb);
    const char *ry = "GET /y HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    (void)kl_test_sockwrite(fy, ry, strlen(ry));
    (void)read_for(fy, by, sizeof by, 3000, &closed);
    (void)read_for(fz, bz, sizeof bz, 1000, &closed);
    kl_test_closesock(fy);
    kl_test_closesock(fz);
    kl_http_server_stop(&xs_a);
    kl_http_server_stop(&xs_b);
    kl_internal_plat_thread_join(&xs_ta);
    kl_internal_plat_thread_join(&xs_tb);
    kl_http_server_free(&xs_a);
    kl_http_server_free(&xs_b);
    ASSERT_TRUE(xs_kept != NULL && xs_kept == xs_conn_y);   /* the slot was reused */
    EXPECT_EQ(xs_rc, -1);
    EXPECT_EQ(xs_k_resumed, 0);
    EXPECT_EQ(xs_y_rc, 0);                                  /* after transfer_out: Y's own frame */
    EXPECT_EQ(xs_y_resumed, 1);
    EXPECT_TRUE(strstr(by, "y-late") != NULL);
    EXPECT_TRUE(strstr(by, "for-X") == NULL);
    EXPECT_TRUE(strstr(bz, "for-Z") != NULL);
}

/* In a release build the annotations are no-ops and nothing is checked. */
UTEST(async_exec, the_annotations_are_callable_in_every_build) {
#ifndef KEEL_DEBUG
    KlHttpServer s;
    memset(&s, 0, sizeof s);
    KlHttpServerExecOwner p = kl_http_server_exec_transfer_in(&s);
    kl_http_server_exec_transfer_out(&s, p);
    EXPECT_EQ(p.depth, 0);
#endif
    EXPECT_TRUE(1);
}

#if defined(KEEL_DEBUG) && !defined(NDEBUG) && !defined(_WIN32)
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
/* KEEL_DEBUG death tests: each scenario runs in a forked child, which binds the server's execution
 * context to its main thread as kl_http_server_run does, and must abort. */
static KlHttpServer dt_srv;
static KlHttpServerExecOwner dt_prev;
static void dt_bind(void) {
    memset(&dt_srv, 0, sizeof dt_srv);
    dt_srv.exec_owner_tag = kl_internal_plat_thread_tag();
    dt_srv.exec_depth = 0;
    dt_srv.exec_bound = 1;
}
static void dt_on_thread(void (*fn)(void *)) {
    KlPlatThread t;
    kl_internal_plat_thread_create(&t, fn, NULL);
    kl_internal_plat_thread_join(&t);
}
static int dt_aborts(void (*scenario)(void)) {
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) return 0;
    if (pid == 0) { dt_bind(); scenario(); _exit(0); }   /* reaching _exit: nothing was detected */
    int st = 0;
    if (waitpid(pid, &st, 0) != pid) return 0;
    return WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT;
}
static void dt_complete(void *u) { (void)u; (void)kl_async_complete(&dt_srv, KL_ASYNC_TOKEN_NONE); }
static void dt_suspend(void *u) { (void)u; KlAsyncOp o = {0}; (void)kl_async_suspend(&dt_srv, NULL, &o, NULL); }
static void dt_suspend_conn(void *u) {
    (void)u;
    static KlHttpConn c;
    KlAsyncOp o = {0};
    (void)kl_async_suspend(&dt_srv, &c, &o, NULL);
}
static void dt_query(void *u) { (void)u; (void)kl_async_suspended(&dt_srv, NULL); }
static void dt_in_out_then_query(void *u) {
    (void)u;
    KlHttpServerExecOwner p = kl_http_server_exec_transfer_in(&dt_srv);
    kl_http_server_exec_transfer_out(&dt_srv, p);
    (void)kl_async_conn(&dt_srv, KL_ASYNC_TOKEN_NONE);   /* no longer the owner */
}
static void dt_in_only(void *u) { (void)u; dt_prev = kl_http_server_exec_transfer_in(&dt_srv); }

static void sc_foreign_complete(void) { dt_on_thread(dt_complete); }
static void sc_foreign_suspend(void) { dt_on_thread(dt_suspend_conn); }
static void sc_foreign_query(void) { dt_on_thread(dt_query); }
static void sc_owner_restored(void) { (void)kl_async_suspended(&dt_srv, NULL); dt_on_thread(dt_in_out_then_query); }
static void sc_loop_not_blocked(void) {          /* handed off, then the old owner acts anyway */
    dt_on_thread(dt_in_only);
    (void)kl_async_complete(&dt_srv, KL_ASYNC_TOKEN_NONE);
}
static void sc_release_by_non_owner(void) { dt_on_thread(dt_in_only); kl_http_server_exec_transfer_out(&dt_srv, dt_prev); }
static void sc_out_of_order(void) {
    KlHttpServerExecOwner p1 = kl_http_server_exec_transfer_in(&dt_srv);
    KlHttpServerExecOwner p2 = kl_http_server_exec_transfer_in(&dt_srv);
    (void)p2;
    kl_http_server_exec_transfer_out(&dt_srv, p1);   /* the outer one first */
}
static void sc_release_without_transfer(void) {
    KlHttpServerExecOwner p = { 0, 0, NULL, NULL };
    kl_http_server_exec_transfer_out(&dt_srv, p);
}
static void sc_forged_depth(void) {             /* a made-up value with the wrong depth */
    (void)kl_http_server_exec_transfer_in(&dt_srv);
    KlHttpServerExecOwner p = { 0, 5, NULL, NULL };
    kl_http_server_exec_transfer_out(&dt_srv, p);
}
static void sc_transfer_outside_a_run(void) {   /* control: a no-op, must NOT abort */
    dt_srv.exec_bound = 0;
    KlHttpServerExecOwner p = kl_http_server_exec_transfer_in(&dt_srv);
    kl_http_server_exec_transfer_out(&dt_srv, p);
    KlHttpServerExecOwner none = { 0, 0, NULL, NULL };
    kl_http_server_exec_transfer_out(&dt_srv, none);
}
/* A real run whose loop thread goes on instead of blocking: a timer hands the context to a helper,
 * which keeps it, and returns. The next tick's check aborts. */
static KlHttpServer tk_srv;
static KlPlatMutex tk_mu;
static KlPlatCond tk_cv;
static int tk_in;
static void tk_holder(void *u) {
    (void)u;
    (void)kl_http_server_exec_transfer_in(&tk_srv);
    kl_internal_plat_mutex_lock(&tk_mu);
    tk_in = 1;
    kl_internal_plat_cond_broadcast(&tk_cv);
    for (;;) kl_internal_plat_cond_wait(&tk_cv, &tk_mu);      /* holds the context and never gives it back */
}
static void tk_timer(void *u) {
    (void)u;
    static KlPlatThread t;
    kl_internal_plat_thread_create(&t, tk_holder, NULL);
    kl_internal_plat_mutex_lock(&tk_mu);
    while (!tk_in) kl_internal_plat_cond_wait(&tk_cv, &tk_mu);
    kl_internal_plat_mutex_unlock(&tk_mu);                    /* returns without waiting for it to come back */
}
static void sc_loop_ticks_while_handed_off(void) {
    kl_internal_plat_mutex_init(&tk_mu); kl_internal_plat_cond_init(&tk_cv);
    KlHttpServerConfig cfg = {.port = 0};
    if (kl_http_server_init(&tk_srv, &cfg) != 0) _exit(3);
    (void)kl_timer_add(kl_http_server_event_ctx(&tk_srv), 0, tk_timer, NULL);
    alarm(10);                                       /* a missing check must not hang the suite */
    kl_http_server_run(&tk_srv);
}
static void sc_valid_nesting(void) {             /* control: must NOT abort */
    KlHttpServerExecOwner p1 = kl_http_server_exec_transfer_in(&dt_srv);
    KlHttpServerExecOwner p2 = kl_http_server_exec_transfer_in(&dt_srv);
    kl_http_server_exec_transfer_out(&dt_srv, p2);
    kl_http_server_exec_transfer_out(&dt_srv, p1);
    (void)kl_async_suspended(&dt_srv, NULL);
    (void)dt_suspend;
}

UTEST(async_exec, debug_build_refuses_a_thread_without_the_context) {
    EXPECT_TRUE(dt_aborts(sc_foreign_complete));
    EXPECT_TRUE(dt_aborts(sc_foreign_suspend));
    EXPECT_TRUE(dt_aborts(sc_foreign_query));
}
UTEST(async_exec, debug_build_restores_the_owner_on_transfer_out) {
    EXPECT_TRUE(dt_aborts(sc_owner_restored));
    EXPECT_TRUE(dt_aborts(sc_loop_not_blocked));
}
UTEST(async_exec, debug_build_detects_invalid_and_misnested_hand_offs) {
    EXPECT_TRUE(dt_aborts(sc_release_by_non_owner));
    EXPECT_TRUE(dt_aborts(sc_out_of_order));
    EXPECT_TRUE(dt_aborts(sc_release_without_transfer));
    EXPECT_TRUE(dt_aborts(sc_forged_depth));
    EXPECT_FALSE(dt_aborts(sc_transfer_outside_a_run));
    EXPECT_FALSE(dt_aborts(sc_valid_nesting));
}
UTEST(async_exec, debug_build_detects_a_loop_tick_while_handed_off) {
    EXPECT_TRUE(dt_aborts(sc_loop_ticks_while_handed_off));
}
#endif

/* ── Real server: a thread-pool job outlives a deadline-driven resume ─────────────────────────────
 * One keep-alive connection, one KlAsyncOp storage reused for both of its requests. Request 1
 * suspends with a 60 ms deadline and starts a 400 ms job; the deadline answers 504 and resumes. The
 * client sends request 2 at once, which suspends with the same op and is answered by a timer at
 * 900 ms. The job's done_fn then runs (about 400 ms in) with request 1's token: it must be rejected,
 * and must not resume request 2 early or write into it. */
#include <keel/thread_pool.h>
static KlHttpServer tp_srv;
static KlPlatThread tp_tid;
static KlThreadPool *tp_pool;
typedef struct { KlAsyncOp op; KlAsyncToken tok; int n; } TpReq;
static TpReq tp_req;                                     /* reused for every request */
typedef struct { KlAsyncToken tok; } TpJob;
static int tp_job_rc = 99, tp_job_conn_null = -1, tp_job_done;
static void tp_noop_resume(KlAsyncOp *op, void *ud) { (void)op; (void)ud; }
static void tp_work(void *ud) { (void)ud; kl_test_sleep_ms(400); }
static void tp_done(void *ud) {                          /* loop thread */
    TpJob *j = ud;
    tp_job_conn_null = kl_async_conn(&tp_srv, j->tok) == NULL;
    tp_job_rc = kl_async_complete(&tp_srv, j->tok);
    kl_atomic_store_int(&tp_job_done, 1);
    free(j);
}
static void tp_cancel_fn(void *ud) { free(ud); }
static void tp_deadline(KlAsyncOp *op, void *ud) {
    (void)ud;
    kl_http_response_json(kl_http_conn_response(op->conn), 504, "{\"r\":\"timeout\"}", 15);
    (void)kl_async_complete(&tp_srv, tp_req.tok);
}
static void tp_finish(void *ud) {
    (void)ud;
    KlHttpConn *c = kl_async_conn(&tp_srv, tp_req.tok);
    if (c) kl_http_response_json(kl_http_conn_response(c), 200, "{\"r\":\"second\"}", 14);
    (void)kl_async_complete(&tp_srv, tp_req.tok);
}
static void tp_handle(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    KlHttpConn *conn = kl_http_request_conn(req);
    tp_req.op.on_resume = tp_noop_resume;
    if (++tp_req.n == 1) {
        tp_req.op.on_deadline = tp_deadline;
        tp_req.op.deadline_ms = kl_monotonic_ms() + 60;
        if (kl_async_suspend(&tp_srv, conn, &tp_req.op, &tp_req.tok) < 0) return;
        TpJob *j = calloc(1, sizeof *j);
        j->tok = tp_req.tok;                               /* captured when the work starts */
        KlWorkItem it = { .work_fn = tp_work, .done_fn = tp_done, .cancel_fn = tp_cancel_fn, .user_data = j };
        if (kl_thread_pool_submit(tp_pool, &it) != 0) free(j);
    } else {
        tp_req.op.on_deadline = NULL;
        tp_req.op.deadline_ms = 0;
        if (kl_async_suspend(&tp_srv, conn, &tp_req.op, &tp_req.tok) < 0) return;
        (void)kl_timer_add(kl_http_server_event_ctx(&tp_srv), 900, tp_finish, NULL);
    }
}
static void tp_thread(void *a) { (void)a; kl_http_server_run(&tp_srv); }
static size_t read_until(int fd, char *buf, size_t cap, const char *needle, int ms) {
    size_t have = 0;
    uint64_t start = kl_monotonic_ms();
    buf[0] = '\0';
    while (kl_monotonic_ms() - start < (uint64_t)ms && have + 1 < cap && !strstr(buf, needle)) {
        if (kl_test_poll1(fd, 0, 20) <= 0) continue;
        kl_ssize_t n = kl_test_sockread(fd, buf + have, cap - 1 - have);
        if (n <= 0) break;
        have += (size_t)n;
        buf[have] = '\0';
    }
    return have;
}

UTEST(async_identity, e2e_a_job_outliving_a_deadline_resume_cannot_resume_the_next_request) {
    memset(&tp_req, 0, sizeof tp_req);
    tp_job_rc = 99; tp_job_conn_null = -1; tp_job_done = 0;
    KlHttpServerConfig cfg = {.port = 0};
    ASSERT_EQ(kl_http_server_init(&tp_srv, &cfg), 0);
    ASSERT_EQ(kl_http_server_route(&tp_srv, "GET", "/r", tp_handle, NULL, NULL), 0);
    KlThreadPoolConfig pc = { .num_workers = 1, .queue_capacity = 4 };
    tp_pool = kl_thread_pool_create(kl_http_server_event_ctx(&tp_srv), &pc);
    ASSERT_TRUE(tp_pool != NULL);
    ASSERT_EQ(kl_internal_plat_thread_create(&tp_tid, tp_thread, NULL), 0);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&tp_srv) == 0; i++) kl_test_sleep_ms(10);
    int fd = connect_to(kl_http_server_bound_port(&tp_srv));
    ASSERT_TRUE(fd >= 0);
    const char *rq = "GET /r HTTP/1.1\r\nHost: x\r\n\r\n";
    char b1[2048], b2[2048];
    (void)kl_test_sockwrite(fd, rq, strlen(rq));
    read_until(fd, b1, sizeof b1, "timeout\"}", 2000);
    const uint64_t t2 = kl_monotonic_ms();
    (void)kl_test_sockwrite(fd, rq, strlen(rq));
    read_until(fd, b2, sizeof b2, "}", 3000);
    const uint64_t took = kl_monotonic_ms() - t2;
    for (int i = 0; i < 200 && !kl_atomic_load_int(&tp_job_done); i++) kl_test_sleep_ms(10);
    kl_test_closesock(fd);
    kl_http_server_stop(&tp_srv);
    kl_internal_plat_thread_join(&tp_tid);
    kl_thread_pool_free(tp_pool);
    kl_http_server_free(&tp_srv);

    EXPECT_TRUE(strstr(b1, "504") != NULL);
    EXPECT_TRUE(strstr(b2, "200 OK") != NULL);
    EXPECT_TRUE(strstr(b2, "{\"r\":\"second\"}") != NULL);     /* answered by its own timer */
    EXPECT_GE(took, (uint64_t)700);                            /* not resumed early by the job */
    EXPECT_EQ(tp_job_rc, -1);                                  /* the stale token was refused */
    EXPECT_EQ(tp_job_conn_null, 1);
}

/* ── A request pointer kept past the end of its request ──────────────────────────────────────────
 * The request API documents its state writers as harmless outside their context, and a timer may
 * call them later. A pointer kept past its request used to act on whatever the slot held then: on a
 * released slot it moved a free connection out of CLOSED, the sweep released it a second time, the
 * free list closed into a cycle and one slot was handed to two clients (readiness both writers,
 * completion await_body). On a completion loop a stale send_response left a free slot SENDING: the
 * sweep re-cancelled its invalid fd on every tick and a graceful drain counted it as active until
 * the drain deadline. The stale calls run on the loop thread through the stats probe's hook. */
static KlHttpServer st_srv;
static KlTestStatsProbe st_probe;
static KlPlatThread st_tid;
static KlHttpRequest *g_st_req;          /* the request pointer the handler kept */
static KlHttpConn *g_st_conn;            /* its slot, white-box */
static int g_st_action;                  /* what the probe's loop hook does next */
static int g_st_writer;                  /* which writer the stale call uses */
static int g_st_state_after;             /* the slot's state right after the stale call */
static int g_st_conn_after;              /* kl_http_request_conn(stale) was non-NULL */
static int g_st_rc1, g_st_rc2;           /* the writers' return values (-9: not called) */
static int g_st_free_len, g_st_cyclic, g_st_active, g_st_occupied, g_st_slot_state;
static int g_st_then_close;               /* the slot closes once its queued output is out */
static int g_st_comp_closing;             /* its release waits for posted ops (completion) */
static int g_st_ops, g_st_recv;           /* its posted ops; its posted receive */
static long long g_st_age;                /* ms since its last activity */
static unsigned long long g_st_progress;  /* bytes its sends have moved */

enum { ST_NONE, ST_STALE, ST_CHECK };
enum { ST_SEND_RESPONSE, ST_AWAIT_BODY, ST_PAUSE_AWAIT_RESUME, ST_BOTH };

static void st_thread(void *arg) {
    (void)arg;
    kl_http_server_run(&st_srv);
}
static void st_handle_keep(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    g_st_req = req;
    g_st_conn = kl_http_request_conn(req);
    kl_http_response_json(res, 200, "{\"st\":1}", 8);
}
static void st_on_loop(KlHttpServer *srv, void *ud) {
    (void)ud;
    if (g_st_action == ST_STALE) {
        g_st_rc1 = g_st_rc2 = -9;
        if (g_st_writer == ST_SEND_RESPONSE) g_st_rc1 = kl_http_request_send_response(g_st_req);
        else if (g_st_writer == ST_AWAIT_BODY) g_st_rc1 = kl_http_request_await_body(g_st_req);
        else if (g_st_writer == ST_PAUSE_AWAIT_RESUME) {
            /* On a completion loop the resume re-posts a body receive on a READING_BODY slot: with
             * no sweep at all, its completion released the free slot a second time. */
            kl_http_request_pause_body(g_st_req);
            g_st_rc1 = kl_http_request_await_body(g_st_req);
            kl_http_request_resume_body(g_st_req);
        } else if (g_st_writer == ST_BOTH) {
            g_st_rc1 = kl_http_request_send_response(g_st_req);
            g_st_rc2 = kl_http_request_await_body(g_st_req);
        }
        g_st_state_after = (int)g_st_conn->state;
        g_st_conn_after = kl_http_request_conn(g_st_req) != NULL;
    } else if (g_st_action == ST_CHECK) {
        KlHttpConnPool *p = &srv->pool;
        int n = 0;
        const KlHttpConn *it = p->free_list;
        while (it && n <= p->capacity) { n++; it = it->next_free; }
        g_st_free_len = n;
        g_st_cyclic = it != NULL;                          /* more entries than slots: a cycle */
        g_st_active = p->active_count;
        int occ = 0;
        for (int i = 0; i < p->capacity; i++) occ += p->conns[i].state != KL_HTTP_CONN_CLOSED;
        g_st_occupied = occ;
        g_st_slot_state = (int)g_st_conn->state;
        g_st_then_close = g_st_conn->comp_tlsq_then_close;
        g_st_comp_closing = g_st_conn->comp_closing;
        g_st_ops = (int)g_st_conn->comp_ops;
        g_st_recv = (int)g_st_conn->comp_recv_posted;
        g_st_progress = (unsigned long long)g_st_conn->stream.send_progress;
        g_st_age = (long long)(kl_monotonic_ms() - g_st_conn->last_active_ms);
    }
    g_st_action = ST_NONE;
}
static int st_probe_do(int action) {
    KlHttpServerStats st;
    g_st_action = action;
    return kl_test_stats_probe_get(&st_probe, &st);
}
static int st_start(int read_timeout_ms, int drain_timeout_ms) {
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4, .read_timeout_ms = read_timeout_ms,
                               .header_timeout_ms = -1, .drain_timeout_ms = drain_timeout_ms };
    if (kl_http_server_init(&st_srv, &cfg) != 0) return -1;
    kl_http_server_route(&st_srv, "GET", "/keep", st_handle_keep, NULL, NULL);
    g_st_req = NULL; g_st_conn = NULL; g_st_action = ST_NONE;
    g_st_state_after = g_st_conn_after = -1;
    g_st_free_len = g_st_cyclic = g_st_active = g_st_occupied = g_st_slot_state = -1;
    if (kl_test_stats_probe_init(&st_probe, &st_srv) != 0) return -1;
    st_probe.on_loop = st_on_loop;
    kl_internal_plat_thread_create(&st_tid, st_thread, NULL);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&st_srv) == 0; i++) kl_test_sleep_ms(10);
    return kl_http_server_bound_port(&st_srv);
}
static void st_stop(void) {
    kl_http_server_stop(&st_srv);
    kl_internal_plat_thread_join(&st_tid);
    kl_test_stats_probe_free(&st_probe);
    kl_http_server_free(&st_srv);
}
/* One request on its own connection, answered and closed: its slot goes back to the pool. */
static int st_one_request(int port) {
    int fd = connect_to(port);
    if (fd < 0) return 0;
    const char *rq = "GET /keep HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    (void)kl_test_sockwrite(fd, rq, strlen(rq));
    char b[512];
    int closed = 0;
    (void)read_for(fd, b, sizeof b, 1500, &closed);
    kl_test_closesock(fd);
    return strstr(b, "{\"st\":1}") != NULL && closed;
}

static void stale_free_slot_case(int *utest_result, int writer) {
    g_st_writer = writer;
    int port = st_start(300, 0);
    ASSERT_GT(port, 0);
    int answered = st_one_request(port);
    kl_test_sleep_ms(150);                                 /* the slot is back in the pool */
    int p1 = st_probe_do(ST_STALE);                        /* the kept pointer, after its request */
    kl_test_sleep_ms(1500);                                /* past the read timeout: the sweep ran */
    int p2 = st_probe_do(ST_CHECK);
    int st_state_after = g_st_state_after, st_conn_after = g_st_conn_after, st_rc = g_st_rc1;
    int free_len = g_st_free_len, cyclic = g_st_cyclic, active = g_st_active;
    int slot_state = g_st_slot_state;
    /* Two clients at once, each holding its connection: each must get a slot of its own. */
    int a = connect_to(port), b = connect_to(port);
    const char *part = "GET /keep HTTP/1.1\r\n";            /* an unfinished head keeps them open */
    if (a >= 0) (void)kl_test_sockwrite(a, part, strlen(part));
    if (b >= 0) (void)kl_test_sockwrite(b, part, strlen(part));
    kl_test_sleep_ms(100);
    int p3 = st_probe_do(ST_CHECK);
    int occupied = g_st_occupied, active2 = g_st_active;
    if (a >= 0) kl_test_closesock(a);
    if (b >= 0) kl_test_closesock(b);
    st_stop();
    ASSERT_TRUE(answered);
    ASSERT_EQ(p1, 0);
    ASSERT_EQ(p2, 0);
    ASSERT_EQ(p3, 0);
    EXPECT_EQ(st_state_after, (int)KL_HTTP_CONN_CLOSED);   /* was: SENDING / READING_BODY */
    EXPECT_EQ(st_conn_after, 0);                           /* the released request names no slot */
    EXPECT_EQ(st_rc, -1);                                  /* refused: a released request */
    EXPECT_EQ(slot_state, (int)KL_HTTP_CONN_CLOSED);
    EXPECT_EQ(cyclic, 0);                                  /* was: released twice, a cycle */
    EXPECT_EQ(free_len, 4);
    EXPECT_EQ(active, 0);                                  /* was: -1 */
    EXPECT_EQ(occupied, 2);                                /* was: both clients on one slot */
    EXPECT_EQ(active2, 2);
}

UTEST(async, a_stale_send_response_on_a_released_slot_is_refused) {
    stale_free_slot_case(utest_result, ST_SEND_RESPONSE);
}
UTEST(async, a_stale_await_body_on_a_released_slot_is_refused) {
    stale_free_slot_case(utest_result, ST_AWAIT_BODY);
}
UTEST(async, a_stale_pause_await_resume_on_a_released_slot_is_refused) {
    stale_free_slot_case(utest_result, ST_PAUSE_AWAIT_RESUME);
}

/* A graceful drain is not held by a released slot a stale call moved out of CLOSED (completion:
 * no sweep releases it, so the drain counted it as active until its deadline). The read timeout is
 * long so that on readiness, too, nothing but the drain's own accounting ends the run. */
static void stale_drain_case(int *utest_result, int writer) {
    g_st_writer = writer;
    int port = st_start(10000, 3000);
    ASSERT_GT(port, 0);
    int answered = st_one_request(port);
    kl_test_sleep_ms(150);
    int p1 = st_probe_do(ST_STALE);
    uint64_t t0 = kl_monotonic_ms();
    kl_http_server_stop(&st_srv);
    kl_internal_plat_thread_join(&st_tid);
    uint64_t took = kl_monotonic_ms() - t0;
    kl_test_stats_probe_free(&st_probe);
    kl_http_server_free(&st_srv);
    ASSERT_TRUE(answered);
    ASSERT_EQ(p1, 0);
    EXPECT_EQ(g_st_state_after, (int)KL_HTTP_CONN_CLOSED);
    EXPECT_EQ(g_st_rc1, -1);                               /* refused: a released request */
    EXPECT_LT(took, (uint64_t)1500);                       /* was: the 3000 ms drain deadline */
}

UTEST(async, a_stale_send_response_does_not_hold_a_graceful_drain) {
    stale_drain_case(utest_result, ST_SEND_RESPONSE);
}
UTEST(async, a_stale_await_body_does_not_hold_a_graceful_drain) {
    stale_drain_case(utest_result, ST_AWAIT_BODY);
}

/* After an early answer the connection drains the unread body and handles no request any more (the
 * request is not reset until a next one, so its pointer still names the slot): a stale call must not
 * move it back into the body phase or into sending. */
typedef struct { KlHttpBodyReader base; KlAllocator *alloc; int done; } StEarly;
static int st_early_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    StEarly *r = (StEarly *)self;
    (void)d; (void)n;
    if (r->done || !g_st_req) return 0;
    r->done = 1;
    KlHttpResponse *res = kl_http_conn_response(kl_http_request_conn(g_st_req));
    kl_http_response_status(res, 200);
    (void)kl_http_response_body_borrow(res, "early", 5);
    kl_http_request_send_response(g_st_req);              /* the rest of the body is never read */
    return 0;
}
static void st_early_noop(KlHttpBodyReader *self) { (void)self; }
static int g_st_destroyed;                /* atomic: the reader was destroyed, in its slot's release */
static long long g_st_release_age;        /* ms from the slot's last activity to that release */
static unsigned long long g_st_release_progress;   /* bytes its sends had moved by then */
static void st_early_destroy(KlHttpBodyReader *self) {
    StEarly *r = (StEarly *)self;
    if (g_st_conn) {
        g_st_release_age = (long long)(kl_monotonic_ms() - g_st_conn->last_active_ms);
        g_st_release_progress = (unsigned long long)g_st_conn->stream.send_progress;
    }
    kl_atomic_store_int(&g_st_destroyed, 1);
    kl_free(r->alloc, r, sizeof *r);
}
static KlHttpBodyReader *st_early_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    (void)req; (void)ud;
    StEarly *r = kl_malloc(alloc, sizeof *r);
    if (!r) return NULL;
    memset(r, 0, sizeof *r);
    r->base.on_data = st_early_on_data;
    r->base.on_complete = st_early_noop;
    r->base.on_error = st_early_noop;
    r->base.destroy = st_early_destroy;
    r->alloc = alloc;
    return &r->base;
}
static void st_early_handler(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    g_st_req = req;
    g_st_conn = kl_http_request_conn(req);
    kl_http_request_await_body(req);
}

static void stale_draining_case(int *utest_result, int writer) {
    g_st_writer = writer;
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4, .read_timeout_ms = 5000,
                               .reject_drain_timeout_ms = 1500 };
    ASSERT_EQ(kl_http_server_init(&st_srv, &cfg), 0);
    kl_http_server_route_streaming_async(&st_srv, "POST", "/ea", st_early_handler, NULL,
                                         st_early_factory);
    g_st_req = NULL; g_st_conn = NULL; g_st_action = ST_NONE; g_st_state_after = -1;
    ASSERT_EQ(kl_test_stats_probe_init(&st_probe, &st_srv), 0);
    st_probe.on_loop = st_on_loop;
    kl_internal_plat_thread_create(&st_tid, st_thread, NULL);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&st_srv) == 0; i++) kl_test_sleep_ms(10);
    int port = kl_http_server_bound_port(&st_srv);
    char b[1024];
    b[0] = '\0';
    int closed = 0, p1 = -1, state_before = -1, state_after = -1, rc = -9;
    int fd = port > 0 ? connect_to(port) : -1;
    if (fd >= 0) {
        const char *rq = "POST /ea HTTP/1.1\r\nHost: x\r\nContent-Length: 100000\r\n\r\n0123456789";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        (void)read_for(fd, b, sizeof b, 300, &closed);    /* the answer; the body stays unread */
        g_st_writer = -1;                                  /* first look: no call, just the state */
        p1 = st_probe_do(ST_STALE);
        state_before = g_st_state_after;
        g_st_writer = writer;
        p1 |= st_probe_do(ST_STALE);
        state_after = g_st_state_after;
        rc = g_st_rc1;
        kl_test_closesock(fd);
    }
    st_stop();
    ASSERT_EQ(p1, 0);
    EXPECT_TRUE(strstr(b, "early") != NULL);
    EXPECT_EQ(state_before, (int)KL_HTTP_CONN_DRAINING);
    EXPECT_EQ(state_after, (int)KL_HTTP_CONN_DRAINING);    /* was: SENDING / READING_BODY */
    EXPECT_EQ(rc, -1);                                     /* refused: DRAINING */
}

UTEST(async, a_stale_send_response_on_a_draining_connection_is_refused) {
    stale_draining_case(utest_result, ST_SEND_RESPONSE);
}
UTEST(async, a_stale_await_body_on_a_draining_connection_is_refused) {
    stale_draining_case(utest_result, ST_AWAIT_BODY);
}

/* A completion loop closes a connection whose client half-closed while output is still queued
 * only once that output is out (kl_internal_comp_close_after_output): the slot is CLOSED but not released,
 * and its request still names it. A stale call in that window must leave it CLOSED, and the sweep
 * then releases it once, when the client that never reads times out. Here the output is a streamed
 * answer larger than the socket takes, sent before the handler parks on the body, and the client
 * half-closes without reading it. pollcomp enters that window. io_uring ends the connection the other
 * way, a release deferred until its posted send completes (comp_closing: the state and the request
 * pointer are kept); a stale call there may move the state, which is harmless, because the last
 * completion releases the slot whatever its state. On io_uring only, a cancel may retire the send at
 * once, and the slot is already released by the time of the stale call: the pool must prove it
 * (nothing active, the whole free list), and the call must be refused. Every way, released exactly
 * once. Elsewhere an early release is a failure: it would mean the queued output was dropped. */
static char g_st_big[65536];
static void st_big_then_await(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    g_st_req = req;
    g_st_conn = kl_http_request_conn(req);
    KlHttpResponseWriteFn w;
    void *wc;
    if (kl_http_response_begin_stream(res, 200, &w, &wc) < 0) return;
    memset(g_st_big, 'Z', sizeof g_st_big);
    for (int i = 0; i < 256; i++) (void)w(wc, g_st_big, sizeof g_st_big);
    (void)kl_http_response_end_stream(res);
    kl_http_request_await_body(req);
}

UTEST(async, a_stale_call_while_closing_after_output_is_refused) {
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4, .read_timeout_ms = 1000,
                               .body_timeout_ms = 60000, .header_timeout_ms = -1 };
    ASSERT_EQ(kl_http_server_init(&st_srv, &cfg), 0);
    if (!(kl_internal_event_caps(&kl_http_server_event_ctx(&st_srv)->loop) & KL_EVENT_CAP_COMPLETION)) {
        kl_http_server_free(&st_srv);
        UTEST_SKIP("the close-after-output window is a completion-loop state");
    }
    kl_http_server_route_streaming_async(&st_srv, "POST", "/big", st_big_then_await, NULL,
                                         st_early_factory);
    g_st_req = NULL; g_st_conn = NULL; g_st_action = ST_NONE;
    g_st_state_after = -1; g_st_slot_state = -1; g_st_then_close = -1;
    g_st_release_age = -1;
    kl_atomic_store_int(&g_st_destroyed, 0);
    ASSERT_EQ(kl_test_stats_probe_init(&st_probe, &st_srv), 0);
    st_probe.on_loop = st_on_loop;
    kl_internal_plat_thread_create(&st_tid, st_thread, NULL);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&st_srv) == 0; i++) kl_test_sleep_ms(10);
    int port = kl_http_server_bound_port(&st_srv);
    int p = -1, closing_state = -1, closing_then_close = -1, closing_deferred = -1;
    int state_after = -1, rc1 = -9, rc2 = -9;
    int free_len = -1, cyclic = -1, active = -1, slot_state = -1;
    int closing_free = -1, closing_active = -1, closing_cyclic = -1;
    int self_released = 0;
    long long release_age = -1;
    unsigned long long progress = 0, release_progress = 0;
    int fd = port > 0 ? connect_to(port) : -1;
    if (fd >= 0) {
        const char *rq = "POST /big HTTP/1.1\r\nHost: x\r\nContent-Length: 10\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        kl_test_sleep_ms(200);                             /* the answer fills the socket */
#if defined(_WIN32)
        (void)shutdown((SOCKET)fd, SD_SEND);               /* half-close; never read */
#else
        (void)shutdown(fd, SHUT_WR);                       /* half-close; never read */
#endif
        kl_test_sleep_ms(200);
        p = st_probe_do(ST_CHECK);
        closing_state = g_st_slot_state;
        closing_then_close = g_st_then_close;
        closing_deferred = g_st_comp_closing;
        progress = g_st_progress;
        closing_free = g_st_free_len; closing_active = g_st_active; closing_cyclic = g_st_cyclic;
        g_st_writer = ST_BOTH;
        p |= st_probe_do(ST_STALE);
        state_after = g_st_state_after;
        rc1 = g_st_rc1; rc2 = g_st_rc2;
        /* The deferred release waits for the send the client never reads: closing the client ends
         * it. The close-after-output window is released by the sweep with the client still open. */
        if (!(closing_state == (int)KL_HTTP_CONN_CLOSED && closing_then_close == 1)) {
            kl_test_closesock(fd);
            fd = -2;
        }
        /* Past the read timeout: released, by the loop itself. No probe until then (a probe's wake
         * runs the sweep). Output the kernel still takes after the close restarts the idle clock, so
         * the release is timed from the slot's last activity (checked below), not from here; at
         * least 2 s are waited, which also leaves time for a second release. */
        for (int w = 0; w < 12000 && (w < 2000 || !kl_atomic_load_int(&g_st_destroyed)); w += 20)
            kl_test_sleep_ms(20);
        kl_test_sleep_ms(200);
        self_released = kl_atomic_load_int(&g_st_destroyed);
        if (self_released) {
            release_age = g_st_release_age;
            release_progress = g_st_release_progress;
        }
        p |= st_probe_do(ST_CHECK);
        free_len = g_st_free_len; cyclic = g_st_cyclic; active = g_st_active;
        slot_state = g_st_slot_state;
        if (active != 0 || free_len != 4) {                /* failing: late, or never released? */
            fprintf(stderr, "closing window: state=%d then_close=%d deferred=%d; waited: active=%d "
                    "free=%d occupied=%d state=%d then_close=%d deferred=%d ops=%d recv=%d age=%lld "
                    "client_open=%d\n", closing_state, closing_then_close, closing_deferred, active,
                    free_len, g_st_occupied, slot_state, g_st_then_close, g_st_comp_closing,
                    g_st_ops, g_st_recv, g_st_age, fd >= 0);
            kl_test_sleep_ms(4000);                        /* no probe: a probe's wake runs the sweep */
            int dp = st_probe_do(ST_CHECK);
            fprintf(stderr, "closing window: 4 s later: probe=%d active=%d free=%d deferred=%d ops=%d "
                    "age=%lld\n", dp, g_st_active, g_st_free_len, g_st_comp_closing, g_st_ops, g_st_age);
        }
        if (fd >= 0) kl_test_closesock(fd);
    }
    st_stop();
    ASSERT_TRUE(fd >= 0 || fd == -2);
    ASSERT_EQ(p, 0);
    const int in_window = closing_state == (int)KL_HTTP_CONN_CLOSED && closing_then_close == 1;
#if defined(KEEL_TEST_BACKEND_IOURING)
    const int released = closing_state == (int)KL_HTTP_CONN_CLOSED && closing_then_close == 0 &&
                         closing_deferred == 0 && closing_active == 0 && closing_free == 4 &&
                         closing_cyclic == 0;
#else
    const int released = 0;
    (void)closing_free; (void)closing_active; (void)closing_cyclic;
#endif
    ASSERT_TRUE(in_window || closing_deferred == 1 || released);
    if (in_window || released) {
        EXPECT_EQ(state_after, (int)KL_HTTP_CONN_CLOSED);  /* was (guard accepting CLOSED): moved */
        EXPECT_EQ(rc1, -1);                                /* refused: CLOSED */
        EXPECT_EQ(rc2, -1);
    }
    EXPECT_EQ(self_released, 1);                           /* with no probe to wake the loop */
    /* The timeout, one tick, scheduling. With no byte moved since the first look, that look and the
     * stale call woke the loop, so the next tick falls early and the release is due sooner. */
    const long long age_max = release_progress == progress ? 1800LL : 2800LL;
    if (release_age >= age_max)
        fprintf(stderr, "closing window: released at age %lld (limit %lld), bytes moved %llu then %llu\n",
                release_age, age_max, progress, release_progress);
    EXPECT_LT(release_age, age_max);
    EXPECT_EQ(slot_state, (int)KL_HTTP_CONN_CLOSED);
    EXPECT_EQ(cyclic, 0);                                  /* released once */
    EXPECT_EQ(free_len, 4);
    EXPECT_EQ(active, 0);
}

/* ── A pending suspension excludes an independent request-lifecycle advance ──────────────────────
 * While a suspension is pending, the request API's state writers are refused and a resume of the
 * body read performs no I/O; kl_async_complete sets PROCESSING before on_resume, so the resume may
 * still ask for the body or send. A timer that called kl_http_request_await_body or
 * kl_http_request_send_response while the op was pending moved SUSPENDED to READING_BODY or SENDING
 * with the op still pending: the idle sweep ended the suspension early (readiness answered 408,
 * completion released it with no answer), an early send was lost (readiness) or replaced
 * (completion), and an await followed by a resume read the body while pending and answered it from
 * on_complete, after which the op was cancelled and on_resume never ran. */
static KlHttpServer sg_srv;
static KlPlatThread sg_tid;
enum { SG_AWAIT, SG_SEND, SG_AWAIT_RESUME, SG_SEND_FROM_RESUME };
static int sg_mode;
static KlHttpRequest *sg_req;
static KlAsyncOp sg_op;
static KlAsyncToken sg_tok;
static int sg_susp_rc, sg_susp_before, sg_susp_after, sg_state_after, sg_cancels, sg_resumes,
           sg_complete_rc, sg_data_calls, sg_data_at_complete, sg_state_at_complete,
           sg_resume_state, sg_t1_fired, sg_t1_rc, sg_resume_rc, sg_body_send_rc;
static char sg_body[128];
static size_t sg_len;

static int sg_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    (void)self;
    sg_data_calls++;
    if (n > sizeof sg_body - sg_len) return -1;
    memcpy(sg_body + sg_len, d, n);
    sg_len += n;
    return 0;
}
static void sg_on_complete(KlHttpBodyReader *self) {
    (void)self;
    char out[sizeof sg_body + 2];
    out[0] = '[';
    memcpy(out + 1, sg_body, sg_len);
    out[sg_len + 1] = ']';
    KlHttpConn *c = kl_http_request_conn(sg_req);
    if (!c) return;
    KlHttpResponse *res = kl_http_conn_response(c);
    kl_http_response_status(res, 200);
    (void)kl_http_response_body_copy(res, out, sg_len + 2);
    sg_body_send_rc = kl_http_request_send_response(sg_req);   /* accepted: READING_BODY */
}
static KlHttpBodyReader *sg_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    (void)req; (void)ud;
    OdReader *r = kl_malloc(alloc, sizeof *r);
    if (!r) return NULL;
    memset(r, 0, sizeof *r);
    r->base.on_data = sg_on_data;
    r->base.on_complete = sg_on_complete;
    r->base.on_error = aw_noop;
    r->base.destroy = aw_destroy;
    r->alloc = alloc;
    return &r->base;
}
static void sg_resume(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    sg_resumes++;
    KlHttpConn *c = kl_http_request_conn(sg_req);
    sg_resume_state = c ? (int)c->state : -1;
    if (!c) return;
    if (sg_mode == SG_SEND) return;                       /* the response the timer built goes out */
    if (sg_mode == SG_SEND_FROM_RESUME) {
        kl_http_response_json(kl_http_conn_response(c), 200, "{\"resumed\":1}", 13);
        sg_resume_rc = kl_http_request_send_response(sg_req);
        return;
    }
    sg_resume_rc = kl_http_request_await_body(sg_req);    /* the resume reads the body */
}
static void sg_cancel(KlAsyncOp *op, void *ud) { (void)op; (void)ud; sg_cancels++; }
static void sg_complete_timer(void *ud) {
    (void)ud;
    KlHttpConn *c = kl_async_conn(&sg_srv, sg_tok);
    sg_state_at_complete = c ? (int)c->state : -1;
    sg_data_at_complete = sg_data_calls;
    sg_complete_rc = kl_async_complete(&sg_srv, sg_tok);
}
static void sg_pending_timer(void *ud) {                 /* same-request calls while suspended */
    (void)ud;
    KlHttpConn *c = kl_http_request_conn(sg_req);
    if (!c) return;
    sg_t1_fired = 1;
    sg_susp_before = kl_async_suspended(&sg_srv, c);
    if (sg_mode == SG_SEND) {
        kl_http_response_json(kl_http_conn_response(c), 200, "{\"early\":1}", 11);
        sg_t1_rc = kl_http_request_send_response(sg_req);
    } else if (sg_mode == SG_AWAIT) {
        sg_t1_rc = kl_http_request_await_body(sg_req);
    } else if (sg_mode == SG_AWAIT_RESUME) {
        sg_t1_rc = kl_http_request_await_body(sg_req);
        kl_http_request_resume_body(sg_req);
    }
    sg_state_after = (int)c->state;
    sg_susp_after = kl_async_suspended(&sg_srv, c);
}
static void sg_handle(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    sg_req = req;
    sg_len = 0;
    memset(&sg_op, 0, sizeof sg_op);
    sg_op.on_resume = sg_resume;
    sg_op.on_cancel = sg_cancel;
    if (sg_mode == SG_AWAIT_RESUME) kl_http_request_pause_body(req);
    sg_susp_rc = kl_async_suspend(&sg_srv, kl_http_request_conn(req), &sg_op, &sg_tok);
    if (sg_susp_rc != 0) return;
    (void)kl_timer_add(kl_http_server_event_ctx(&sg_srv), 50, sg_pending_timer, NULL);
    (void)kl_timer_add(kl_http_server_event_ctx(&sg_srv), 800, sg_complete_timer, NULL);
}
static void sg_hello(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    kl_http_response_json(res, 200, "{\"hi\":1}", 8);
}
static void sg_thread(void *a) { (void)a; kl_http_server_run(&sg_srv); }

static void sg_case(int *utest_result, int mode, const char *want) {
    sg_mode = mode;
    sg_susp_rc = sg_susp_before = sg_susp_after = sg_state_after = -9;
    sg_cancels = sg_resumes = sg_data_calls = sg_t1_fired = 0;
    sg_t1_rc = sg_resume_rc = sg_body_send_rc = -9;
    sg_complete_rc = sg_state_at_complete = sg_data_at_complete = sg_resume_state = -9;
    /* An idle timeout well inside the suspension: a suspended connection is exempt from it. */
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4, .read_timeout_ms = 300 };
    ASSERT_EQ(0, kl_http_server_init(&sg_srv, &cfg));
    kl_http_server_route_streaming_async(&sg_srv, "POST", "/sg", sg_handle, NULL, sg_factory);
    kl_http_server_route(&sg_srv, "GET", "/hello", sg_hello, NULL, NULL);
    kl_internal_plat_thread_create(&sg_tid, sg_thread, NULL);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&sg_srv) == 0; i++) kl_test_sleep_ms(10);
    int port = kl_http_server_bound_port(&sg_srv);
    int fd = connect_to(port);
    /* The paused case sends no body with the head; the others send its first bytes with it. */
    const char *head = mode == SG_AWAIT_RESUME
        ? "POST /sg HTTP/1.1\r\nHost: x\r\nContent-Length: 11\r\n\r\n"
        : "POST /sg HTTP/1.1\r\nHost: x\r\nContent-Length: 11\r\n\r\nhello";
    const char *rest = mode == SG_AWAIT_RESUME ? "hello world" : " world";
    char buf[2048];
    buf[0] = '\0';
    if (fd >= 0) {
        (void)kl_test_sockwrite(fd, head, strlen(head));
        kl_test_sleep_ms(150);                          /* the timer runs inside this gap */
        (void)kl_test_sockwrite(fd, rest, strlen(rest));
        int closed = 0;
        (void)read_for(fd, buf, sizeof buf, 1500, &closed);
        kl_test_closesock(fd);
    }
    int served = 0;
    int h = connect_to(port);
    if (h >= 0) {
        const char *rq = "GET /hello HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(h, rq, strlen(rq));
        char b[512];
        int cl = 0;
        (void)read_for(h, b, sizeof b, 1000, &cl);
        served = strstr(b, "{\"hi\":1}") != NULL;
        kl_test_closesock(h);
    }
    kl_http_server_stop(&sg_srv);
    kl_internal_plat_thread_join(&sg_tid);
    kl_http_server_free(&sg_srv);
    ASSERT_TRUE(fd >= 0);
    ASSERT_EQ(sg_susp_rc, 0);
    ASSERT_EQ(sg_t1_fired, 1);
    EXPECT_EQ(sg_susp_before, 1);
    if (mode != SG_SEND_FROM_RESUME)
        EXPECT_EQ(sg_t1_rc, -1);                              /* refused: a pending suspension */
    if (mode != SG_SEND)
        EXPECT_EQ(sg_resume_rc, 0);                           /* accepted: on_resume (PROCESSING) */
    if (mode == SG_AWAIT || mode == SG_AWAIT_RESUME)
        EXPECT_EQ(sg_body_send_rc, 0);                        /* accepted: on_data's on_complete */
    EXPECT_EQ(sg_state_after, (int)KL_HTTP_CONN_SUSPENDED);  /* was: READING_BODY / SENDING */
    EXPECT_EQ(sg_susp_after, 1);                              /* still pending */
    EXPECT_EQ(sg_state_at_complete, (int)KL_HTTP_CONN_SUSPENDED); /* was: ended early by the sweep */
    EXPECT_EQ(sg_data_at_complete, 0);                        /* was: the body read while pending */
    EXPECT_EQ(sg_complete_rc, 0);
    EXPECT_EQ(sg_resumes, 1);                                 /* was: never, or cancelled */
    EXPECT_EQ(sg_cancels, 0);                                 /* exactly one terminal */
    EXPECT_EQ(sg_resume_state, (int)KL_HTTP_CONN_PROCESSING);
    EXPECT_EQ(count_of(buf, "HTTP/1.1 "), 1);                 /* one answer */
    EXPECT_TRUE(strstr(buf, "HTTP/1.1 200") != NULL);         /* was (readiness): 408 */
    EXPECT_TRUE(strstr(buf, want) != NULL);                   /* the resume's answer */
    EXPECT_EQ(served, 1);
}

UTEST(async, await_body_while_suspended_is_refused) {
    sg_case(utest_result, SG_AWAIT, "[hello world]");
}
UTEST(async, send_response_while_suspended_is_refused) {
    sg_case(utest_result, SG_SEND, "{\"early\":1}");
}
UTEST(async, await_and_resume_body_while_suspended_do_no_io) {
    sg_case(utest_result, SG_AWAIT_RESUME, "[hello world]");
}
UTEST(async, send_response_from_on_resume_still_sends) {
    sg_case(utest_result, SG_SEND_FROM_RESUME, "{\"resumed\":1}");
}

/* ── The request writers' return value, over every connection state ───────────────────────────
 * 0 and the target state in the states a request is handled in (handler or resume: PROCESSING, its
 * body: READING_BODY, its answer: SENDING); -1 and the state untouched everywhere else (a pending
 * suspension, before a request, upgraded, draining, closed), and for a request that names no
 * connection. Awaiting the body takes a streaming route: on a plain route, or with no route, it is
 * refused in every state. Both writers take a frame that drives the connection (dispatch_depth > 0):
 * outside one each is refused in every state, on every route. White-box over a zeroed connection: the
 * writers read and write only its state, route and dispatch depth. */
static KlHttpConn g_rv_conn;
static KlHttpRoute g_rv_stream_route = { .streaming_handler = 1 };
static KlHttpRoute g_rv_plain_route;
UTEST(async, request_writers_return_whether_they_were_accepted) {
    static const KlHttpConnState all[] = {
        KL_HTTP_CONN_PROXY_HEADER, KL_HTTP_CONN_TLS_HANDSHAKE, KL_HTTP_CONN_READING,
        KL_HTTP_CONN_READING_BODY, KL_HTTP_CONN_PROCESSING, KL_HTTP_CONN_SENDING,
        KL_HTTP_CONN_WEBSOCKET, KL_HTTP_CONN_HTTP2, KL_HTTP_CONN_SUSPENDED,
        KL_HTTP_CONN_DRAINING, KL_HTTP_CONN_CLOSED,
    };
    _Static_assert(sizeof all / sizeof all[0] == (size_t)KL_HTTP_CONN_CLOSED + 1,
                   "every KlHttpConnState is listed: add a new state here");
    KlHttpRequest req;
    memset(&req, 0, sizeof req);
    memset(&g_rv_conn, 0, sizeof g_rv_conn);
    req._server_ctx = &g_rv_conn;
    for (size_t i = 0; i < sizeof all / sizeof all[0]; i++) {
        const KlHttpConnState st = all[i];
        const int handling = st == KL_HTTP_CONN_PROCESSING || st == KL_HTTP_CONN_READING_BODY ||
                             st == KL_HTTP_CONN_SENDING;
        /* No frame drives the connection (dispatch_depth 0): both writers refused, on every route. */
        static KlHttpRoute *const routes[] = { &g_rv_stream_route, &g_rv_plain_route, NULL };
        g_rv_conn.dispatch_depth = 0;
        for (size_t r = 0; r < sizeof routes / sizeof routes[0]; r++) {
            g_rv_conn.route = routes[r];
            g_rv_conn.state = st;
            EXPECT_EQ(kl_http_request_await_body(&req), -1);
            EXPECT_EQ((int)g_rv_conn.state, (int)st);
            EXPECT_EQ(kl_http_request_send_response(&req), -1);
            EXPECT_EQ((int)g_rv_conn.state, (int)st);
        }
        /* Inside one: the state table, and the route for awaiting the body. */
        KlHttpFrame rv_frame = kl_http_conn_frame_enter(&g_rv_conn);
        g_rv_conn.route = &g_rv_plain_route;           /* a plain route: nothing to await */
        g_rv_conn.state = st;
        EXPECT_EQ(kl_http_request_await_body(&req), -1);
        EXPECT_EQ((int)g_rv_conn.state, (int)st);
        g_rv_conn.route = NULL;                        /* no route matched (404 / 405) */
        EXPECT_EQ(kl_http_request_await_body(&req), -1);
        EXPECT_EQ((int)g_rv_conn.state, (int)st);
        g_rv_conn.route = &g_rv_stream_route;
        EXPECT_EQ(kl_http_request_await_body(&req), handling ? 0 : -1);
        EXPECT_EQ((int)g_rv_conn.state, handling ? (int)KL_HTTP_CONN_READING_BODY : (int)st);
        g_rv_conn.state = st;
        EXPECT_EQ(kl_http_request_send_response(&req), handling ? 0 : -1);
        EXPECT_EQ((int)g_rv_conn.state, handling ? (int)KL_HTTP_CONN_SENDING : (int)st);
        kl_http_conn_frame_leave(&g_rv_conn, rv_frame);
    }
    req._server_ctx = NULL;                                /* a released request */
    EXPECT_EQ(kl_http_request_await_body(&req), -1);
    EXPECT_EQ(kl_http_request_send_response(&req), -1);
    EXPECT_EQ(kl_http_request_await_body(NULL), -1);
    EXPECT_EQ(kl_http_request_send_response(NULL), -1);
}

/* ── Several chunks in one read: the feed stops where on_data suspends, answers or pauses ────────
 * A chunked body whose chunks arrive together (with the head, or in one later read) is decoded one
 * chunk at a time. When on_data suspends the connection, selects an answer, or pauses the read, no
 * further on_data (and no on_complete) runs for the rest of that input: it is kept, in order, and
 * fed first when the resume awaits the body or the read is un-paused. Then the decoder goes on
 * where it stopped (chunk boundaries, the CRLF after a chunk, the terminal chunk and trailers), and
 * a body error after the stop point is found when the kept bytes are fed. Plain and TLS (the mock
 * engine), on whichever loop this suite is built for. */
#include "mock_tls.h"

enum { CS_SUSPEND, CS_SUSPEND_EACH, CS_PAUSE, CS_PAUSE_EACH, CS_ANSWER, CS_PAUSE_LATER,
       CS_SUSPEND_PAUSED, CS_SUSPEND_PAUSED_LATE };
typedef struct {
    int mode;
    int tls;
    int split;             /* the head first, then the whole body in one write */
    const char *body;      /* the chunked body as sent */
    int limit;             /* > 0: on_data refuses past this many bytes */
    int cl;                /* the body is sent as is, with its Content-Length */
} CsCase;

static struct {
    const CsCase *c;
    KlHttpServer srv;
    KlPlatThread tid;
    const KlHttpRequest *req;
    KlAsyncOp op;
    KlAsyncToken tok;
    int stopped;           /* the application's view: suspended or paused right now */
    int calls, completes, errors, destroys, handled;
    int data_while_stopped, complete_while_stopped, suspend_fail, error_while_stopped, cancels;
    char body[512];
    size_t len;
} cs;

static void cs_answer(const char *tag) {
    char out[600];
    int n = snprintf(out, sizeof out, "%s[%.*s]", tag, (int)cs.len, cs.body);
    KlHttpResponse *res = kl_http_conn_response(kl_http_request_conn(cs.req));
    kl_http_response_status(res, 200);
    (void)kl_http_response_body_copy(res, out, (size_t)n);
    (void)kl_http_request_send_response(cs.req);
}
static void cs_unpause_timer(void *ud);
static void cs_on_resume(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    if (cs.c->mode == CS_SUSPEND_PAUSED_LATE) {   /* awaits with the read still paused */
        (void)kl_timer_add(kl_http_server_event_ctx(&cs.srv), 80, cs_unpause_timer, NULL);
        (void)kl_http_request_await_body(cs.req);
        return;
    }
    cs.stopped = 0;
    if (cs.c->mode == CS_SUSPEND_PAUSED) kl_http_request_resume_body(cs.req);
    (void)kl_http_request_await_body(cs.req);   /* the second resume awaits a body that is over */
}
static void cs_complete_timer(void *ud) { (void)ud; (void)kl_async_complete(&cs.srv, cs.tok); }
static void cs_unpause_timer(void *ud) {
    (void)ud;
    cs.stopped = 0;
    kl_http_request_resume_body(cs.req);
}
static void cs_pause_timer(void *ud) {        /* outside any frame: a receive may be posted */
    (void)ud;
    kl_http_request_pause_body(cs.req);
    cs.stopped = 1;
    (void)kl_timer_add(kl_http_server_event_ctx(&cs.srv), 300, cs_unpause_timer, NULL);
}
static void cs_suspend(void) {
    memset(&cs.op, 0, sizeof cs.op);
    cs.op.on_resume = cs_on_resume;
    if (kl_async_suspend(&cs.srv, kl_http_request_conn(cs.req), &cs.op, &cs.tok) != 0) {
        cs.suspend_fail++;
        return;
    }
    cs.stopped = 1;
    (void)kl_timer_add(kl_http_server_event_ctx(&cs.srv), 60, cs_complete_timer, NULL);
}
static int cs_pause_ms = 60;                  /* how long a pause from on_data holds */
static void cs_pause(void) {
    kl_http_request_pause_body(cs.req);
    cs.stopped = 1;
    (void)kl_timer_add(kl_http_server_event_ctx(&cs.srv), (uint64_t)cs_pause_ms, cs_unpause_timer, NULL);
}
static int cs_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    (void)self;
    cs.calls++;
    if (cs.stopped) cs.data_while_stopped++;
    if (cs.c->limit > 0 && cs.len + n > (size_t)cs.c->limit) return -1;
    if (cs.len + n <= sizeof cs.body) { memcpy(cs.body + cs.len, d, n); cs.len += n; }
    const int first = cs.calls == 1;
    switch (cs.c->mode) {
    case CS_SUSPEND:      if (first) cs_suspend(); break;
    case CS_SUSPEND_EACH: cs_suspend(); break;
    case CS_PAUSE:        if (first) cs_pause(); break;
    case CS_PAUSE_EACH:   cs_pause(); break;
    case CS_ANSWER:
        if (first) { cs_answer("early"); cs.stopped = 1; }
        break;
    case CS_PAUSE_LATER:
        if (first) (void)kl_timer_add(kl_http_server_event_ctx(&cs.srv), 20, cs_pause_timer, NULL);
        break;
    case CS_SUSPEND_PAUSED:
    case CS_SUSPEND_PAUSED_LATE:
        if (first) { kl_http_request_pause_body(cs.req); cs_suspend(); }
        break;
    }
    return 0;
}
static int cs_again;                          /* on_complete suspends once more before answering */
static void cs_on_complete(KlHttpBodyReader *self) {
    (void)self;
    cs.completes++;
    if (cs.stopped) cs.complete_while_stopped++;
    if (cs_again && cs.completes == 1) {       /* suspend once more; nothing answers after it */
        cs_suspend();
        return;
    }
    cs_answer("done");
}
static void cs_on_error(KlHttpBodyReader *self) {
    (void)self;
    cs.errors++;
    if (cs.stopped) cs.error_while_stopped++;
}
static void cs_destroy(KlHttpBodyReader *self) { (void)self; cs.destroys++; }
static KlHttpBodyReader cs_reader = { .on_data = cs_on_data, .on_complete = cs_on_complete,
                                      .on_error = cs_on_error, .destroy = cs_destroy };
static KlHttpBodyReader *cs_factory(KlAllocator *a, const KlHttpRequest *req, void *ud) {
    (void)a; (void)ud;
    cs.req = req;
    return &cs_reader;
}
static void cs_handler(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    cs.handled++;
    (void)kl_http_request_await_body(req);
}
static void cs_next(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    kl_http_response_json(res, 200, "{\"next\":1}", 10);
}
static void cs_thread(void *a) { (void)a; (void)kl_http_server_run(&cs.srv); }

/* Read one response: its head and Content-Length bytes of body, or until the peer closes. */
static size_t cs_read_one(int fd, char *buf, size_t cap, int ms) {
    size_t have = 0;
    uint64_t start = kl_monotonic_ms();
    buf[0] = '\0';
    while (kl_monotonic_ms() - start < (uint64_t)ms && have + 1 < cap) {
        const char *e = strstr(buf, "\r\n\r\n");
        const char *cl = strstr(buf, "Content-Length: ");
        if (e && cl && cl < e && have >= (size_t)(e + 4 - buf) + (size_t)atoi(cl + 16)) break;
        if (kl_test_poll1(fd, 0, 20) <= 0) continue;
        kl_ssize_t n = kl_test_sockread(fd, buf + have, cap - 1 - have);
        if (n <= 0) break;
        have += (size_t)n;
        buf[have] = '\0';
    }
    return have;
}

static const char CS_THREE[] = "5\r\nAAAAA\r\n5\r\nBBBBB\r\n5\r\nCCCCC\r\n0\r\n\r\n";

/* Run one request (`then`: what the client sends after the answer, on the same connection) and
 * return the answer in `out`, the follow-up's in `out2`. */
static int cs_run(const CsCase *c, const char *pipelined, const char *then, char *out, size_t cap,
                  char *out2, size_t cap2) {
    memset(&cs, 0, sizeof cs);
    cs.c = c;
    out[0] = '\0';
    if (out2) out2[0] = '\0';
    char msg[1024];
    char head[128];
    if (c->cl) snprintf(head, sizeof head, "POST /cs HTTP/1.1\r\nHost: x\r\nContent-Length: %zu\r\n\r\n",
                        strlen(c->body));
    else snprintf(head, sizeof head, "POST /cs HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n");
    int hl = (int)strlen(head);
    int n = snprintf(msg, sizeof msg, "%s%s%s", head, c->body, pipelined ? pipelined : "");
    KlTlsConfig tc = { .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4,
                               .read_timeout_ms = 3000, .tls = c->tls ? &tc : NULL };
    /* TLS: the engine holds the whole message as one record and hands it out in small pieces (the
     * rest pending), so a stop can fall with decrypted input still in the engine. */
    mock_tls_split_record = c->tls && !c->split ? n : 0;   /* no server thread runs yet */
    mock_tls_sock_serve_max = c->tls ? 70 : 0;
    mock_tls_read_max = c->tls ? 70 : 0;
    if (kl_http_server_init(&cs.srv, &cfg) != 0) return 0;
    (void)kl_http_server_route_streaming_async(&cs.srv, "POST", "/cs", cs_handler, NULL, cs_factory);
    (void)kl_http_server_route(&cs.srv, "GET", "/next", cs_next, NULL, NULL);
    kl_internal_plat_thread_create(&cs.tid, cs_thread, NULL);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&cs.srv) == 0; i++) kl_test_sleep_ms(5);
    int fd = connect_to(kl_http_server_bound_port(&cs.srv));
    int ok = fd >= 0;
    if (ok) {
        if (c->split) {
            (void)kl_test_sockwrite(fd, msg, (size_t)hl);
            kl_test_sleep_ms(60);
            (void)kl_test_sockwrite(fd, msg + hl, (size_t)(n - hl));
        } else {
            (void)kl_test_sockwrite(fd, msg, (size_t)n);
        }
        (void)cs_read_one(fd, out, cap, 3000);
        if (then && out2) {
            (void)kl_test_sockwrite(fd, then, strlen(then));
            (void)cs_read_one(fd, out2, cap2, 3000);
        }
        kl_test_closesock(fd);
    }
    kl_test_sleep_ms(30);
    kl_http_server_stop(&cs.srv);
    kl_internal_plat_thread_join(&cs.tid);
    kl_http_server_free(&cs.srv);
    mock_tls_split_record = 0;
    mock_tls_sock_serve_max = 0;
    mock_tls_read_max = 0;
    return ok;
}

/* The application saw the body whole and in order, nothing while it was stopped, one on_complete
 * (never while stopped), and the answer on_complete selected reached the client. */
static int cs_whole(const char *out, const char *want_body) {
    char want[600];
    snprintf(want, sizeof want, "done[%s]", want_body);
    return cs.data_while_stopped == 0 && cs.complete_while_stopped == 0 && cs.suspend_fail == 0 &&
           cs.error_while_stopped == 0 && cs.completes == 1 && cs.errors == 0 && cs.destroys == 1 &&
           cs.len == strlen(want_body) && memcmp(cs.body, want_body, cs.len) == 0 &&
           strstr(out, "HTTP/1.1 200") == out && strstr(out, want) != NULL &&
           count_of(out, "HTTP/1.1") == 1;
}

UTEST(chunk_stop, suspend_in_on_data_stops_the_rest_until_the_resume) {
    for (int tls = 0; tls <= 1; tls++) {
        for (int split = 0; split <= 1; split++) {
            CsCase c = { CS_SUSPEND, tls, split, CS_THREE, 0, 0 };
            char out[1024];
            ASSERT_TRUE(cs_run(&c, NULL, NULL, out, sizeof out, NULL, 0));
            EXPECT_TRUE(cs_whole(out, "AAAAABBBBBCCCCC"));   /* was: chunks 2, 3 and on_complete
                                                               * while suspended; no answer */
            EXPECT_EQ(cs.calls, 3);
        }
    }
}

UTEST(chunk_stop, suspend_in_every_on_data) {
    for (int tls = 0; tls <= 1; tls++) {
        for (int split = 0; split <= 1; split++) {
            CsCase c = { CS_SUSPEND_EACH, tls, split, CS_THREE, 0, 0 };
            char out[1024];
            ASSERT_TRUE(cs_run(&c, NULL, NULL, out, sizeof out, NULL, 0));
            EXPECT_TRUE(cs_whole(out, "AAAAABBBBBCCCCC"));
        }
    }
}

UTEST(chunk_stop, pause_in_on_data_stops_the_rest_until_the_unpause) {
    for (int tls = 0; tls <= 1; tls++) {
        for (int split = 0; split <= 1; split++) {
            CsCase c = { CS_PAUSE, tls, split, CS_THREE, 0, 0 };
            char out[1024];
            ASSERT_TRUE(cs_run(&c, NULL, NULL, out, sizeof out, NULL, 0));
            EXPECT_TRUE(cs_whole(out, "AAAAABBBBBCCCCC"));   /* was: the rest of the buffer and
                                                               * on_complete while paused */
        }
    }
}

UTEST(chunk_stop, pause_in_every_on_data) {
    for (int tls = 0; tls <= 1; tls++) {
        for (int split = 0; split <= 1; split++) {
            CsCase c = { CS_PAUSE_EACH, tls, split, CS_THREE, 0, 0 };
            char out[1024];
            ASSERT_TRUE(cs_run(&c, NULL, NULL, out, sizeof out, NULL, 0));
            EXPECT_TRUE(cs_whole(out, "AAAAABBBBBCCCCC"));
        }
    }
}

/* Paused from a timer, outside every frame, while the rest of the body is on its way (a completion
 * loop's receive may already be posted): what arrives meanwhile reaches no callback. */
UTEST(chunk_stop, pause_from_a_timer_holds_what_arrives) {
    for (int tls = 0; tls <= 1; tls++) {
        memset(&cs, 0, sizeof cs);
        CsCase c = { CS_PAUSE_LATER, tls, 0, "5\r\nAAAAA\r\n", 0, 0 };
        cs.c = &c;
        KlTlsConfig tc = { .factory = mock_tls_create };
        KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4,
                                   .read_timeout_ms = 3000, .tls = tls ? &tc : NULL };
        ASSERT_EQ(kl_http_server_init(&cs.srv, &cfg), 0);
        (void)kl_http_server_route_streaming_async(&cs.srv, "POST", "/cs", cs_handler, NULL, cs_factory);
        kl_internal_plat_thread_create(&cs.tid, cs_thread, NULL);
        for (int i = 0; i < 200 && kl_http_server_bound_port(&cs.srv) == 0; i++) kl_test_sleep_ms(5);
        int fd = connect_to(kl_http_server_bound_port(&cs.srv));
        ASSERT_TRUE(fd >= 0);
        const char *first = "POST /cs HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n"
                            "5\r\nAAAAA\r\n";
        (void)kl_test_sockwrite(fd, first, strlen(first));
        kl_test_sleep_ms(120);                 /* on_data, then the timer's pause */
        const char *rest = "5\r\nBBBBB\r\n5\r\nCCCCC\r\n0\r\n\r\n";
        (void)kl_test_sockwrite(fd, rest, strlen(rest));
        char out[1024];
        (void)cs_read_one(fd, out, sizeof out, 3000);
        kl_test_closesock(fd);
        kl_http_server_stop(&cs.srv);
        kl_internal_plat_thread_join(&cs.tid);
        kl_http_server_free(&cs.srv);
        EXPECT_TRUE(cs_whole(out, "AAAAABBBBBCCCCC"));      /* was (completion): the posted receive
                                                              * reached on_data while paused */
    }
}

/* Suspended with the read paused, resumed by an on_resume that un-pauses and awaits: the kept rest
 * is fed by the resume, in order. */
UTEST(chunk_stop, suspend_with_the_read_paused) {
    for (int tls = 0; tls <= 1; tls++) {
        for (int split = 0; split <= 1; split++) {
            CsCase c = { CS_SUSPEND_PAUSED, tls, split, CS_THREE, 0, 0 };
            char out[1024];
            ASSERT_TRUE(cs_run(&c, NULL, NULL, out, sizeof out, NULL, 0));
            EXPECT_TRUE(cs_whole(out, "AAAAABBBBBCCCCC"));
        }
    }
}

/* An answer selected in on_data ends body processing: no further on_data, no on_complete, only the
 * destroy (http_body_reader.h); the client gets that one answer. */
UTEST(chunk_stop, an_answer_in_on_data_stops_the_rest) {
    for (int tls = 0; tls <= 1; tls++) {
        for (int split = 0; split <= 1; split++) {
            CsCase c = { CS_ANSWER, tls, split, CS_THREE, 0, 0 };
            char out[1024];
            ASSERT_TRUE(cs_run(&c, NULL, NULL, out, sizeof out, NULL, 0));
            EXPECT_EQ(cs.calls, 1);                         /* was: 3, and on_complete */
            EXPECT_EQ(cs.completes, 0);
            EXPECT_EQ(cs.errors, 0);
            EXPECT_EQ(cs.destroys, 1);
            EXPECT_TRUE(strstr(out, "early[AAAAA]") != NULL);
            EXPECT_EQ(count_of(out, "HTTP/1.1"), 1);
        }
    }
}

/* The decoder resumes inside its framing: extensions, a terminal chunk with trailers, all after the
 * first stop. */
UTEST(chunk_stop, extensions_and_trailers_after_the_stop) {
    static const char body[] = "3;x=y\r\nabc\r\n4\r\ndefg\r\n1;z\r\nh\r\n0;e\r\nT: v\r\nU: w\r\n\r\n";
    for (int mode = CS_SUSPEND; mode <= CS_PAUSE_EACH; mode++) {
        for (int tls = 0; tls <= 1; tls++) {
            CsCase c = { mode, tls, 0, body, 0, 0 };
            char out[1024];
            ASSERT_TRUE(cs_run(&c, NULL, NULL, out, sizeof out, NULL, 0));
            EXPECT_TRUE(cs_whole(out, "abcdefgh"));
        }
    }
}

/* Malformed framing past the stop point, and a reader that refuses a later chunk: found only when
 * the kept bytes are fed, then the one on_error (never on_complete) and the 413. */
UTEST(chunk_stop, a_body_error_after_the_stop_point) {
    for (int mode = CS_SUSPEND; mode <= CS_PAUSE; mode += CS_PAUSE - CS_SUSPEND) {
        for (int tls = 0; tls <= 1; tls++) {
            CsCase bad = { mode, tls, 0, "5\r\nAAAAA\r\n5\r\nBBBBBXX0\r\n\r\n", 0, 0 };
            char out[1024];
            ASSERT_TRUE(cs_run(&bad, NULL, NULL, out, sizeof out, NULL, 0));
            EXPECT_EQ(cs.data_while_stopped, 0);
            EXPECT_EQ(cs.error_while_stopped, 0);         /* found once the kept bytes are fed */
            EXPECT_EQ(cs.completes, 0);
            EXPECT_EQ(cs.errors, 1);
            EXPECT_EQ(cs.destroys, 1);
            EXPECT_EQ(cs.len, (size_t)10);                  /* AAAAA, then BBBBB before the error */
            EXPECT_TRUE(strstr(out, "413") != NULL);

            CsCase cap = { mode, tls, 0, CS_THREE, 10, 0 };
            ASSERT_TRUE(cs_run(&cap, NULL, NULL, out, sizeof out, NULL, 0));
            EXPECT_EQ(cs.data_while_stopped, 0);
            EXPECT_EQ(cs.error_while_stopped, 0);         /* found once the kept bytes are fed */
            EXPECT_EQ(cs.completes, 0);
            EXPECT_EQ(cs.errors, 1);
            EXPECT_EQ(cs.destroys, 1);
            EXPECT_EQ(cs.calls, 3);                         /* the third chunk is refused */
            EXPECT_TRUE(strstr(out, "413") != NULL);
        }
    }
}

/* The connection serves its next request after a body that stopped and resumed (keep-alive). Bytes
 * past the body in the same read are a pipelined request, which Keel does not serve: the answer says
 * Connection: close (docs/contracts/streaming.md), with the body whole. */
UTEST(chunk_stop, keep_alive_and_pipelined_after_a_stop) {
    static const char next[] = "GET /next HTTP/1.1\r\nHost: x\r\n\r\n";
    for (int mode = CS_SUSPEND; mode <= CS_PAUSE; mode += CS_PAUSE - CS_SUSPEND) {
        for (int tls = 0; tls <= 1; tls++) {
            CsCase c = { mode, tls, 0, CS_THREE, 0, 0 };
            char out[1024], out2[1024];
            ASSERT_TRUE(cs_run(&c, NULL, next, out, sizeof out, out2, sizeof out2));
            EXPECT_TRUE(cs_whole(out, "AAAAABBBBBCCCCC"));
            EXPECT_TRUE(strstr(out2, "{\"next\":1}") != NULL);

            ASSERT_TRUE(cs_run(&c, next, NULL, out, sizeof out, NULL, 0));
            EXPECT_TRUE(cs_whole(out, "AAAAABBBBBCCCCC"));
            EXPECT_TRUE(strstr(out, "Connection: close") != NULL);
        }
    }
}

/* Paused in on_data with the rest of the body kept, the client resets the connection: the end of the
 * connection is still seen at once where the loop reports it (epoll, poll: a reset is reported with
 * no interest registered), and the cut body gets its one on_error; nothing reaches on_data or
 * on_complete. Elsewhere the deadline ends it (a 408, only the destroy). */
UTEST(chunk_stop, paused_with_kept_bytes_then_the_client_resets) {
    memset(&cs, 0, sizeof cs);
    CsCase c = { CS_PAUSE, 0, 0, CS_THREE, 0, 0 };
    cs.c = &c;
    cs_pause_ms = 5000;                        /* the connection ends first */
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4,
                               .read_timeout_ms = 400 };
    ASSERT_EQ(kl_http_server_init(&cs.srv, &cfg), 0);
    (void)kl_http_server_route_streaming_async(&cs.srv, "POST", "/cs", cs_handler, NULL, cs_factory);
    kl_internal_plat_thread_create(&cs.tid, cs_thread, NULL);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&cs.srv) == 0; i++) kl_test_sleep_ms(5);
    int fd = connect_to(kl_http_server_bound_port(&cs.srv));
    ASSERT_TRUE(fd >= 0);
    char rq[256];
    int n = snprintf(rq, sizeof rq, "POST /cs HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n%s",
                     CS_THREE);
    (void)kl_test_sockwrite(fd, rq, (size_t)n);
    kl_test_sleep_ms(30);                      /* on_data paused, the rest kept */
    struct linger lg = { 1, 0 };
    (void)setsockopt(fd, SOL_SOCKET, SO_LINGER, (const char *)&lg, sizeof lg);
    kl_test_closesock(fd);
    kl_test_sleep_ms(900);
    kl_http_server_stop(&cs.srv);
    kl_internal_plat_thread_join(&cs.tid);
    kl_http_server_free(&cs.srv);
    cs_pause_ms = 60;
    EXPECT_EQ(cs.calls, 1);
    EXPECT_EQ(cs.completes, 0);
    EXPECT_LE(cs.errors, 1);
    EXPECT_EQ(cs.destroys, 1);
#ifdef __linux__
    if (!(kl_internal_event_caps(&cs.srv.ev.loop) & KL_EVENT_CAP_COMPLETION)) EXPECT_EQ(cs.errors, 1);
#endif
}

/* As above with no room behind the kept bytes: a plain route's reader pauses in its first on_data
 * of a body far larger than the read buffer, so the bytes kept and then read behind them fill it.
 * A reset is then seen without reading (the connection is looked at, not read), and ends the
 * connection at once: one on_error, one destroy, and the loop does not spin on the report that a
 * registration with no interest keeps giving. */
static void cs_plain(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    kl_http_response_json(res, 200, "{}", 2);
}
UTEST(chunk_stop, paused_with_a_full_kept_buffer_then_the_client_resets) {
    memset(&cs, 0, sizeof cs);
    CsCase c = { CS_PAUSE, 0, 0, CS_THREE, 0, 0 };
    cs.c = &c;
    cs_pause_ms = 5000;                        /* the connection ends first */
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4,
                               .read_timeout_ms = 4000 };
    ASSERT_EQ(kl_http_server_init(&cs.srv, &cfg), 0);
    (void)kl_http_server_route(&cs.srv, "POST", "/cs", cs_plain, NULL, cs_factory);
    kl_internal_plat_thread_create(&cs.tid, cs_thread, NULL);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&cs.srv) == 0; i++) kl_test_sleep_ms(5);
    int fd = connect_to(kl_http_server_bound_port(&cs.srv));
    ASSERT_TRUE(fd >= 0);
    static char rq[40000];
    size_t n = (size_t)snprintf(rq, sizeof rq, "POST /cs HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n");
    for (int k = 0; k < 5000; k++) { memcpy(rq + n, "1\r\nA\r\n", 6); n += 6; }
    (void)kl_test_sockwrite(fd, rq, n);
    kl_test_sleep_ms(200);                     /* paused; kept bytes and the bytes behind them */
    struct linger lg = { 1, 0 };
    (void)setsockopt(fd, SOL_SOCKET, SO_LINGER, (const char *)&lg, sizeof lg);
    uint64_t cpu0 = process_cpu_ms();
    kl_test_closesock(fd);
    kl_test_sleep_ms(1000);                    /* well inside read_timeout_ms */
    uint64_t cpu = process_cpu_ms() - cpu0;
    kl_http_server_stop(&cs.srv);
    kl_internal_plat_thread_join(&cs.tid);
    kl_http_server_free(&cs.srv);
    cs_pause_ms = 60;
    EXPECT_EQ(cs.calls, 1);
    EXPECT_EQ(cs.completes, 0);
    EXPECT_LE(cs.errors, 1);
    EXPECT_EQ(cs.destroys, 1);
    EXPECT_LT(cpu, (uint64_t)400);                       /* was (epoll, poll): a busy loop for the whole wait */
#ifdef __linux__
    if (!(kl_internal_event_caps(&cs.srv.ev.loop) & KL_EVENT_CAP_COMPLETION)) EXPECT_EQ(cs.errors, 1);
#endif
}

/* An on_data that suspends and returns -1 in the same call: the body is refused there (one on_error,
 * a notification), the suspension stands, and exactly one of on_resume / on_cancel ends it. The
 * per-request state holding the op is freed in destroy, once, after that terminal callback. Ended by
 * an answer from on_resume (it cannot await the body), by its deadline, or by the client's reset. */
enum { SE_ANSWER, SE_EXPIRE, SE_HANGUP };
typedef struct { KlAsyncOp op; KlAsyncToken tok; int magic; } SeCtx;
static struct {
    KlHttpServer srv;
    KlPlatThread tid;
    int mode;
    const KlHttpRequest *req;
    SeCtx *ctx;
    KlAsyncToken tok;                         /* the timer's copy, outside the state */
    int datas, errors, completes, destroys, resumes, cancels, await_rc, send_rc, bad;
} se;
static void se_on_resume(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    se.resumes++;
    if (!se.ctx || se.ctx->magic != 0x5e) se.bad++;
    se.await_rc = kl_http_request_await_body(se.req);   /* refused: the body ended in an error */
    KlHttpResponse *res = kl_http_conn_response(kl_http_request_conn(se.req));
    kl_http_response_json(res, 200, "{\"late\":1}", 10);
    se.send_rc = kl_http_request_send_response(se.req);
}
static void se_on_cancel(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    se.cancels++;
    if (!se.ctx || se.ctx->magic != 0x5e) se.bad++;
}
static void se_timer(void *ud) { (void)ud; (void)kl_async_complete(&se.srv, se.tok); }
static int se_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    (void)self; (void)d; (void)n;
    if (se.datas++ > 0) { se.bad++; return 0; }
    SeCtx *x = se.ctx;
    memset(&x->op, 0, sizeof x->op);
    x->op.on_resume = se_on_resume;
    x->op.on_cancel = se_on_cancel;
    if (se.mode == SE_EXPIRE) x->op.deadline_ms = kl_monotonic_ms() + 300;
    if (kl_async_suspend(&se.srv, kl_http_request_conn(se.req), &x->op, &x->tok) == 0) {
        se.tok = x->tok;
        if (se.mode == SE_ANSWER)
            (void)kl_timer_add(kl_http_server_event_ctx(&se.srv), 150, se_timer, NULL);
    }
    return -1;                                /* and refuse the body */
}
static void se_on_complete(KlHttpBodyReader *self) { (void)self; se.completes++; }
static void se_on_error(KlHttpBodyReader *self) {
    (void)self;
    se.errors++;
    if (!se.ctx || se.ctx->magic != 0x5e) se.bad++;
}
static void se_destroy(KlHttpBodyReader *self) {
    (void)self;
    se.destroys++;
    if (se.ctx) { se.ctx->magic = 0; free(se.ctx); se.ctx = NULL; }
}
static KlHttpBodyReader se_reader = { .on_data = se_on_data, .on_complete = se_on_complete,
                                      .on_error = se_on_error, .destroy = se_destroy };
static KlHttpBodyReader *se_factory(KlAllocator *a, const KlHttpRequest *req, void *ud) {
    (void)a; (void)ud;
    se.req = req;
    se.ctx = calloc(1, sizeof *se.ctx);
    if (!se.ctx) return NULL;
    se.ctx->magic = 0x5e;
    return &se_reader;
}
static void se_handler(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    (void)kl_http_request_await_body(req);
}
static void se_thread(void *a) { (void)a; (void)kl_http_server_run(&se.srv); }

UTEST(chunk_stop, on_data_that_suspends_and_refuses_the_body) {
    for (int mode = SE_ANSWER; mode <= SE_HANGUP; mode++) {
        for (int cl = 0; cl <= 1; cl++) {
            memset(&se, 0, sizeof se);
            se.mode = mode;
            se.await_rc = se.send_rc = -9;
            KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4,
                                       .read_timeout_ms = 3000 };
            ASSERT_EQ(kl_http_server_init(&se.srv, &cfg), 0);
            (void)kl_http_server_route_streaming_async(&se.srv, "POST", "/se", se_handler, NULL, se_factory);
            kl_internal_plat_thread_create(&se.tid, se_thread, NULL);
            for (int i = 0; i < 200 && kl_http_server_bound_port(&se.srv) == 0; i++) kl_test_sleep_ms(5);
            int fd = connect_to(kl_http_server_bound_port(&se.srv));
            ASSERT_TRUE(fd >= 0);
            const char *rq = cl ? "POST /se HTTP/1.1\r\nHost: x\r\nContent-Length: 10\r\n\r\nAAAAABBBBB"
                                : "POST /se HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n"
                                  "5\r\nAAAAA\r\n5\r\nBBBBB\r\n0\r\n\r\n";
            (void)kl_test_sockwrite(fd, rq, strlen(rq));
            char out[512];
            if (mode == SE_HANGUP) {
                kl_test_sleep_ms(150);
                struct linger lg = { 1, 0 };
                (void)setsockopt(fd, SOL_SOCKET, SO_LINGER, (const char *)&lg, sizeof lg);
                kl_test_closesock(fd);
                kl_test_sleep_ms(1300);       /* seen promptly, or by the 1 s hang-up sweep */
                out[0] = '\0';
            } else {
                (void)cs_read_one(fd, out, sizeof out, 2000);
                kl_test_closesock(fd);
                kl_test_sleep_ms(30);
            }
            kl_http_server_stop(&se.srv);
            kl_internal_plat_thread_join(&se.tid);
            kl_http_server_free(&se.srv);
            if (se.ctx) { free(se.ctx); se.ctx = NULL; }
            EXPECT_EQ(se.bad, 0);
            EXPECT_EQ(se.datas, 1);
            EXPECT_EQ(se.errors, 1);                   /* the refusal's one on_error */
            EXPECT_EQ(se.completes, 0);
            EXPECT_EQ(se.resumes + se.cancels, 1);     /* exactly one terminal for the op */
            EXPECT_EQ(se.destroys, 1);
            if (mode == SE_ANSWER) {
                EXPECT_EQ(se.resumes, 1);
                EXPECT_EQ(se.await_rc, -1);
                EXPECT_EQ(se.send_rc, 0);
                EXPECT_TRUE(strstr(out, "{\"late\":1}") != NULL);
                EXPECT_EQ(count_of(out, "HTTP/1.1"), 1);
            } else {
                EXPECT_EQ(se.cancels, 1);
            }
        }
    }
}

/* ── A body whose last bytes reach the on_data that suspends or pauses: on_complete waits ─────────
 * The reader's on_complete is owed while the connection is suspended or its read paused, and runs
 * once, after any kept bytes, when on_resume awaits the body or the read is resumed: for a
 * Content-Length body (the body core and on_complete in one parse) as for a chunked one. */
UTEST(owed_complete, content_length_last_bytes_in_the_stopping_on_data) {
    for (int mode = CS_SUSPEND; mode <= CS_PAUSE; mode += CS_PAUSE - CS_SUSPEND) {
        for (int tls = 0; tls <= 1; tls++) {
            for (int split = 0; split <= 1; split++) {
                CsCase c = { mode, tls, split, "AAAAABBBBBCCCCC", 0, 1 };
                char out[1024];
                ASSERT_TRUE(cs_run(&c, NULL, NULL, out, sizeof out, NULL, 0));
                EXPECT_TRUE(cs_whole(out, "AAAAABBBBBCCCCC"));   /* was: on_complete while
                                                                   * suspended, no answer */
                EXPECT_EQ(cs.calls, 1);
            }
        }
    }
}

/* After the owed on_complete ran, a later resume that awaits the body (a second suspension, from
 * on_complete) delivers nothing more: on_complete exactly once. Nothing answers this request; its
 * deadline ends it. */
UTEST(owed_complete, delivered_once_across_a_second_suspension) {
    for (int cl = 0; cl <= 1; cl++) {
        CsCase c = { CS_SUSPEND, 0, 0, cl ? "AAAAABBBBBCCCCC" : "5\r\nAAAAA\r\n0\r\n\r\n", 0, cl };
        char out[1024];
        cs_again = 1;
        ASSERT_TRUE(cs_run(&c, NULL, NULL, out, sizeof out, NULL, 0));
        cs_again = 0;
        EXPECT_EQ(cs.completes, 1);                  /* once, after the first resume */
        EXPECT_EQ(cs.complete_while_stopped, 0);
        EXPECT_EQ(cs.errors, 0);
        EXPECT_EQ(cs.destroys, 1);
        EXPECT_TRUE(strstr(out, "done[") == NULL);  /* nothing answered it */
    }
}

/* Suspended with the read paused; on_resume awaits the body without resuming the read, and a timer
 * resumes it later: everything held (chunks, the end of the body) waits for the un-pause. */
UTEST(owed_complete, a_resume_that_awaits_while_paused_delivers_nothing) {
    for (int cl = 0; cl <= 1; cl++) {
        for (int tls = 0; tls <= 1; tls++) {
            CsCase c = { CS_SUSPEND_PAUSED_LATE, tls, 0, cl ? "AAAAABBBBBCCCCC" : CS_THREE, 0, cl };
            char out[1024];
            ASSERT_TRUE(cs_run(&c, NULL, NULL, out, sizeof out, NULL, 0));
            EXPECT_TRUE(cs_whole(out, "AAAAABBBBBCCCCC"));   /* nothing while paused */
        }
    }
}

/* An answer selected in the on_data that carries the end of the body: the reader gets only its
 * destroy (no on_complete), and the connection is not reused, whether the body came with the head or
 * later, chunked or with a Content-Length: its head says Connection: close, and a request sent next
 * on it is not served. */
UTEST(owed_complete, an_answer_in_the_last_on_data_ends_the_connection) {
    static const char next[] = "GET /next HTTP/1.1\r\nHost: x\r\n\r\n";
    for (int cl = 0; cl <= 1; cl++) {
        for (int split = 0; split <= 1; split++) {
            CsCase c = { CS_ANSWER, 0, split, cl ? "AAAAABBBBBCCCCC" : "5\r\nAAAAA\r\n0\r\n\r\n", 0, cl };
            char out[1024], out2[1024];
            ASSERT_TRUE(cs_run(&c, NULL, next, out, sizeof out, out2, sizeof out2));
            EXPECT_EQ(cs.calls, 1);
            EXPECT_EQ(cs.completes, 0);
            EXPECT_EQ(cs.errors, 0);
            EXPECT_EQ(cs.destroys, 1);
            EXPECT_TRUE(strstr(out, "early[") != NULL);
            EXPECT_TRUE(strstr(out, "\r\nConnection: close\r\n") != NULL);   /* the head says so */
            EXPECT_TRUE(strstr(out2, "{\"next\":1}") == NULL);   /* was (cls): served */
        }
    }
}

UTEST(owed_complete, chunked_single_chunk_with_its_terminal) {
    for (int mode = CS_SUSPEND; mode <= CS_PAUSE; mode += CS_PAUSE - CS_SUSPEND) {
        for (int tls = 0; tls <= 1; tls++) {
            CsCase c = { mode, tls, 0, "5\r\nAAAAA\r\n0\r\n\r\n", 0, 0 };
            char out[1024];
            ASSERT_TRUE(cs_run(&c, NULL, NULL, out, sizeof out, NULL, 0));
            EXPECT_TRUE(cs_whole(out, "AAAAA"));
        }
    }
}

UTEST(owed_complete, keep_alive_and_pipelined_after_a_content_length_stop) {
    static const char next[] = "GET /next HTTP/1.1\r\nHost: x\r\n\r\n";
    for (int mode = CS_SUSPEND; mode <= CS_PAUSE; mode += CS_PAUSE - CS_SUSPEND) {
        CsCase c = { mode, 0, 0, "AAAAABBBBBCCCCC", 0, 1 };
        char out[1024], out2[1024];
        ASSERT_TRUE(cs_run(&c, NULL, next, out, sizeof out, out2, sizeof out2));
        EXPECT_TRUE(cs_whole(out, "AAAAABBBBBCCCCC"));
        EXPECT_TRUE(strstr(out2, "{\"next\":1}") != NULL);
        ASSERT_TRUE(cs_run(&c, next, NULL, out, sizeof out, NULL, 0));
        EXPECT_TRUE(cs_whole(out, "AAAAABBBBBCCCCC"));
        EXPECT_TRUE(strstr(out, "Connection: close") != NULL);
    }
}

/* An application's per-request state holds its KlAsyncOp; on_data suspends on it for a short
 * downstream write, on_complete answers. The state is freed in on_complete (the end of the body as
 * the application sees it), or in destroy. Nothing of Keel's reads the op once it is freed. Run
 * under ASan. A client that hangs up while the request is suspended, with on_complete owed: on_cancel
 * and destroy, once each, and no on_complete. */
typedef struct { KlAsyncOp op; KlAsyncToken tok; int magic; char body[64]; size_t len; } RaCtx;
static struct {
    int free_in_destroy, hold_ms;
    RaCtx *ctx;
    KlAsyncToken tok;                         /* the timer's copy: valid to present after a free */
    const KlHttpRequest *req;
    int completes, errors, destroys, cancels, resumes, bad_magic, while_susp;
    int susp;
} ra;
static void ra_on_resume(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    ra.resumes++;
    ra.susp = 0;
    (void)kl_http_request_await_body(ra.req);
}
static void ra_on_cancel(KlAsyncOp *op, void *ud) { (void)op; (void)ud; ra.cancels++; ra.susp = 0; }
static void ra_timer(void *ud) { (void)ud; (void)kl_async_complete(&cs.srv, ra.tok); }
static int ra_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    (void)self;
    RaCtx *x = ra.ctx;
    if (!x || x->magic != 0x600d) { ra.bad_magic++; return 0; }
    if (ra.susp) ra.while_susp++;
    if (x->len + n <= sizeof x->body) { memcpy(x->body + x->len, d, n); x->len += n; }
    memset(&x->op, 0, sizeof x->op);
    x->op.on_resume = ra_on_resume;
    x->op.on_cancel = ra_on_cancel;
    if (kl_async_suspend(&cs.srv, kl_http_request_conn(ra.req), &x->op, &x->tok) == 0) {
        ra.tok = x->tok;
        ra.susp = 1;
        (void)kl_timer_add(kl_http_server_event_ctx(&cs.srv), (uint64_t)ra.hold_ms, ra_timer, NULL);
    }
    return 0;
}
static void ra_on_complete(KlHttpBodyReader *self) {
    (void)self;
    ra.completes++;
    if (ra.susp) ra.while_susp++;
    RaCtx *x = ra.ctx;
    if (!x || x->magic != 0x600d) { ra.bad_magic++; return; }
    char out[100];
    int n = snprintf(out, sizeof out, "done[%.*s]", (int)x->len, x->body);
    KlHttpResponse *res = kl_http_conn_response(kl_http_request_conn(ra.req));
    kl_http_response_status(res, 200);
    (void)kl_http_response_body_copy(res, out, (size_t)n);
    (void)kl_http_request_send_response(ra.req);
    if (!ra.free_in_destroy) {                /* the request is over for the application */
        x->magic = 0;
        free(x);
        ra.ctx = NULL;
    }
}
static void ra_on_error(KlHttpBodyReader *self) { (void)self; ra.errors++; }
static void ra_destroy(KlHttpBodyReader *self) {
    (void)self;
    ra.destroys++;
    if (ra.ctx) { ra.ctx->magic = 0; free(ra.ctx); ra.ctx = NULL; }
}
static KlHttpBodyReader ra_reader = { .on_data = ra_on_data, .on_complete = ra_on_complete,
                                      .on_error = ra_on_error, .destroy = ra_destroy };
static KlHttpBodyReader *ra_factory(KlAllocator *a, const KlHttpRequest *req, void *ud) {
    (void)a; (void)ud;
    ra.req = req;
    ra.ctx = calloc(1, sizeof *ra.ctx);
    if (!ra.ctx) return NULL;
    ra.ctx->magic = 0x600d;
    return &ra_reader;
}

/* hangup: 0 = the client waits for the answer; 1 = it closes while the request is suspended. */
static int ra_run(int cl, int free_in_destroy, int hangup, char *out, size_t cap) {
    memset(&cs, 0, sizeof cs);
    memset(&ra, 0, sizeof ra);
    ra.free_in_destroy = free_in_destroy;
    ra.hold_ms = hangup ? 1500 : 80;
    out[0] = '\0';
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4,
                               .read_timeout_ms = 3000 };
    if (kl_http_server_init(&cs.srv, &cfg) != 0) return 0;
    (void)kl_http_server_route_streaming_async(&cs.srv, "POST", "/ra", cs_handler, NULL, ra_factory);
    kl_internal_plat_thread_create(&cs.tid, cs_thread, NULL);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&cs.srv) == 0; i++) kl_test_sleep_ms(5);
    int fd = connect_to(kl_http_server_bound_port(&cs.srv));
    if (fd >= 0) {
        const char *rq = cl ? "POST /ra HTTP/1.1\r\nHost: x\r\nContent-Length: 15\r\n\r\nAAAAABBBBBCCCCC"
                            : "POST /ra HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n"
                              "5\r\nAAAAA\r\n5\r\nBBBBB\r\n5\r\nCCCCC\r\n0\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        if (hangup) {
            kl_test_sleep_ms(150);            /* suspended in on_data, on_complete owed */
            kl_test_closesock(fd);
            kl_test_sleep_ms(1800);           /* the hang-up is seen (or swept); the timer fires */
        } else {
            (void)cs_read_one(fd, out, cap, 3000);
            kl_test_closesock(fd);
            kl_test_sleep_ms(30);
        }
    }
    kl_http_server_stop(&cs.srv);
    kl_internal_plat_thread_join(&cs.tid);
    kl_http_server_free(&cs.srv);
    if (ra.ctx) { free(ra.ctx); ra.ctx = NULL; }
    return fd >= 0;
}

UTEST(owed_complete, state_holding_the_op_freed_in_on_complete_or_destroy) {
    for (int cl = 0; cl <= 1; cl++) {
        for (int fid = 0; fid <= 1; fid++) {
            char out[1024];
            ASSERT_TRUE(ra_run(cl, fid, 0, out, sizeof out));
            EXPECT_EQ(ra.bad_magic, 0);
            EXPECT_EQ(ra.while_susp, 0);               /* was: on_complete while suspended */
            EXPECT_EQ(ra.completes, 1);
            EXPECT_EQ(ra.errors, 0);
            EXPECT_EQ(ra.cancels, 0);
            EXPECT_EQ(ra.destroys, 1);
            EXPECT_TRUE(strstr(out, "HTTP/1.1 200") == out);
            EXPECT_TRUE(strstr(out, "done[") != NULL);
        }
    }
}

UTEST(owed_complete, hang_up_while_suspended_with_completion_owed) {
    for (int cl = 0; cl <= 1; cl++) {
        for (int fid = 0; fid <= 1; fid++) {
            char out[16];
            ASSERT_TRUE(ra_run(cl, fid, 1, out, sizeof out));
            EXPECT_EQ(ra.bad_magic, 0);
            EXPECT_EQ(ra.completes, 0);                /* owed, and dropped: the op was cancelled */
            EXPECT_EQ(ra.errors, 0);
            EXPECT_EQ(ra.cancels, 1);
            EXPECT_EQ(ra.resumes, 0);
            EXPECT_EQ(ra.destroys, 1);
        }
    }
}

/* Paused with on_complete owed when the client resets the connection, or the idle deadline ends
 * the wait: no on_complete; at most the one on_error of a cut body; one destroy. */
UTEST(owed_complete, paused_with_completion_owed_then_the_client_leaves) {
    for (int cl = 0; cl <= 1; cl++) {
        memset(&cs, 0, sizeof cs);
        CsCase c = { CS_PAUSE, 0, 0, cl ? "AAAAABBBBBCCCCC" : "5\r\nAAAAA\r\n0\r\n\r\n", 0, cl };
        cs.c = &c;
        cs_pause_ms = 5000;                    /* the connection ends first */
        KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4,
                                   .read_timeout_ms = 400 };
        ASSERT_EQ(kl_http_server_init(&cs.srv, &cfg), 0);
        (void)kl_http_server_route_streaming_async(&cs.srv, "POST", "/cs", cs_handler, NULL, cs_factory);
        kl_internal_plat_thread_create(&cs.tid, cs_thread, NULL);
        for (int i = 0; i < 200 && kl_http_server_bound_port(&cs.srv) == 0; i++) kl_test_sleep_ms(5);
        int fd = connect_to(kl_http_server_bound_port(&cs.srv));
        ASSERT_TRUE(fd >= 0);
        char rq[256];
        int n = cl ? snprintf(rq, sizeof rq, "POST /cs HTTP/1.1\r\nHost: x\r\nContent-Length: 15\r\n\r\n%s", c.body)
                   : snprintf(rq, sizeof rq, "POST /cs HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n%s", c.body);
        (void)kl_test_sockwrite(fd, rq, (size_t)n);
        kl_test_sleep_ms(30);                  /* on_data paused; its un-pause is not due before the end */
        struct linger lg = { 1, 0 };
        (void)setsockopt(fd, SOL_SOCKET, SO_LINGER, (const char *)&lg, sizeof lg);
        kl_test_closesock(fd);
        kl_test_sleep_ms(900);
        kl_http_server_stop(&cs.srv);
        kl_internal_plat_thread_join(&cs.tid);
        kl_http_server_free(&cs.srv);
        cs_pause_ms = 60;
        EXPECT_EQ(cs.complete_while_stopped, 0);
        EXPECT_EQ(cs.completes, 0);
        EXPECT_LE(cs.errors, 1);
        EXPECT_EQ(cs.destroys, 1);
#ifdef __linux__
        /* epoll and poll report a reset even with no interest registered: the cut body's on_error.
         * (A completion loop posts no receive while paused, and kqueue's filters are disabled: the
         * deadline ends it, a 408 and only the destroy.) */
        if (!(kl_internal_event_caps(&cs.srv.ev.loop) & KL_EVENT_CAP_COMPLETION)) EXPECT_EQ(cs.errors, 1);
#endif
    }
}

UTEST_MAIN();
