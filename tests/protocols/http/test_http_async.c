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
#include "../../../src/protocols/http/http_internal.h"   /* kl_async_sweep_deadlines */
#include <keel/clock.h>
#include <keel/keel.h>
#include <keel/async.h>
#include <keel/timer.h>
#include "net_compat.h"
#include "event_caps.h"          /* kl_event_caps: completion vs readiness expectations */
#include <string.h>
#include "platform_thread.h"   /* Keel PAL threads: portable to MSVC */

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
    kl_http_conn_pool_free(&s->pool);
}

/* These unit tests drive a connection by hand, with no server loop and so no frame driving it and no
 * request being handled. kl_async_suspend is accepted only inside such a frame (the handler, a body
 * callback, an on_resume) of a connection handling a request: suspend as from its handler. */
static int frame_suspend(KlHttpServer *s, KlHttpConn *c, KlAsyncOp *op) {
    if (c->state == KL_HTTP_CONN_READING) c->state = KL_HTTP_CONN_PROCESSING;   /* as its handler finds it */
    KlHttpConn *outer = kl_http_conn_frame_enter(c);
    int rc = kl_async_suspend(s, c, op);
    kl_http_conn_frame_leave(c, outer);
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
    if (ctx->server)
        kl_async_complete(ctx->server, op);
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
    ASSERT_EQ(kl_http_conn_pool_init(&s.pool, 4, &s.alloc_storage), 0);
    for (int i = 0; i < 4; i++) {
        s.pool.conns[i].parser = kl_http1_parser_llhttp(&s.alloc_storage);
        s.pool.conns[i].stream.ctx = &s.ev;   /* mirror http_server.c:419: a conn must know its event ctx */
    }

    int fds[2];
    ASSERT_EQ(kl_test_socketpair(fds), 0);
    set_nonblocking(fds[0]);
    set_nonblocking(fds[1]);

    /* Use fds[1] as the "server side" connection */
    KlHttpConn *c = kl_http_conn_acquire(&s.pool, fds[1]);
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

    ASSERT_EQ(frame_suspend(&s, c, &op), 0);

    /* Verify state */
    ASSERT_EQ(c->state, KL_HTTP_CONN_SUSPENDED);
    ASSERT_TRUE(c->async_op == &op);
    ASSERT_TRUE(c->suspend_start_ms > 0);

    /* Verify op is in the active list */
    ASSERT_TRUE(s.async_ops == &op);

    /* Suspending again should fail */
    KlAsyncOp op2 = {0};
    ASSERT_EQ(frame_suspend(&s, c, &op2), -1);

    /* Clean up: complete the op before releasing */
    kl_async_complete(&s, &op);
    c->stream.fd = -1;
    kl_test_closesock(fds[0]);
    kl_test_closesock(fds[1]);
    cleanup_test_server(&s);
}

UTEST(async, complete_calls_on_resume) {
    KlHttpServer s;
    init_test_server(&s);
    ASSERT_EQ(kl_event_ctx_init(&s.ev, &s.alloc_storage), 0);
    ASSERT_EQ(kl_http_conn_pool_init(&s.pool, 4, &s.alloc_storage), 0);
    for (int i = 0; i < 4; i++) {
        s.pool.conns[i].parser = kl_http1_parser_llhttp(&s.alloc_storage);
        s.pool.conns[i].stream.ctx = &s.ev;   /* mirror http_server.c:419: a conn must know its event ctx */
    }

    int fds[2];
    ASSERT_EQ(kl_test_socketpair(fds), 0);
    set_nonblocking(fds[0]);
    set_nonblocking(fds[1]);

    KlHttpConn *c = kl_http_conn_acquire(&s.pool, fds[1]);
    ASSERT_TRUE(c != NULL);
    ASSERT_EQ(kl_event_add(&s.ev.loop, fds[1], KL_EVENT_READ, c), 0);

    /* Need response initialized for kl_http_conn_on_writable to work */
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

    ASSERT_EQ(frame_suspend(&s, c, &op), 0);
    ASSERT_EQ(c->state, KL_HTTP_CONN_SUSPENDED);

    /* Complete the op */
    kl_async_complete(&s, &op);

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
    ASSERT_EQ(kl_http_conn_pool_init(&s.pool, 4, &s.alloc_storage), 0);
    for (int i = 0; i < 4; i++) {
        s.pool.conns[i].parser = kl_http1_parser_llhttp(&s.alloc_storage);
        s.pool.conns[i].stream.ctx = &s.ev;   /* mirror http_server.c:419: a conn must know its event ctx */
    }

    int fds[2];
    ASSERT_EQ(kl_test_socketpair(fds), 0);
    set_nonblocking(fds[0]);
    set_nonblocking(fds[1]);

    KlHttpConn *c = kl_http_conn_acquire(&s.pool, fds[1]);
    ASSERT_TRUE(c != NULL);
    ASSERT_EQ(kl_event_add(&s.ev.loop, fds[1], KL_EVENT_READ, c), 0);

    c->res.alloc = &s.alloc_storage;
    kl_http_response_init(&c->res, c->res.alloc);
    kl_http_response_json(&c->res, 200, "{}", 2);
    c->res.conn_fd = fds[1];

    AsyncCtx actx = {.server = &s};
    KlAsyncOp op = {
        .conn = c,
        .deadline_ms = kl_monotonic_ms() + 10,  /* 10ms deadline */
        .on_resume = test_resume_cb,
        .on_deadline = test_deadline_cb,
        .on_cancel = test_cancel_cb,
        .user_data = &actx,
    };

    ASSERT_EQ(frame_suspend(&s, c, &op), 0);

    /* Wait for the deadline to pass */
    kl_test_sleep_ms(30);  /* 30ms */

    /* Run the deadline sweep both run loops use */
    kl_async_sweep_deadlines(&s, kl_monotonic_ms());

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
    kl_async_cancel(g_sw_srv, g_sw_victim);   /* the op after this one in the list */
    kl_async_complete(g_sw_srv, op);
}
static void sw_noop(KlAsyncOp *op, void *ud) { (void)op; (void)ud; }

static KlHttpConn *sw_conn(KlHttpServer *s, int fds[2]) {
    if (kl_test_socketpair(fds) != 0) return NULL;
    set_nonblocking(fds[0]);
    set_nonblocking(fds[1]);
    KlHttpConn *c = kl_http_conn_acquire(&s->pool, fds[1]);
    if (!c) return NULL;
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
    ASSERT_EQ(kl_http_conn_pool_init(&s.pool, 4, &s.alloc_storage), 0);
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
    KlAsyncOp a = { .deadline_ms = past, .on_resume = sw_noop, .on_deadline = sw_a_deadline,
                    .on_cancel = sw_noop };
    g_sw_victim = &b;
    ASSERT_EQ(frame_suspend(&s, cb, &b), 0);   /* B first: the list is A -> B */
    ASSERT_EQ(frame_suspend(&s, ca, &a), 0);
    ASSERT_TRUE(s.async_ops == &a && a.next == &b);

    kl_async_sweep_deadlines(&s, kl_monotonic_ms());

    EXPECT_EQ(g_sw_a_fired, 1);
    EXPECT_EQ(g_sw_b_cancelled, 1);
    EXPECT_EQ(g_sw_stale_fired, 0);            /* the released B was never touched */
    EXPECT_TRUE(s.async_ops == NULL);

    kl_test_closesock(fa[0]);
    kl_test_closesock(fb[0]);
    cleanup_test_server(&s);
}

/* An on_deadline that sets a past deadline again (on its own op, still pending) fires once per sweep,
 * not in a loop, and does not starve the due ops after it. */
static int g_sw_rearm_fired;
static void sw_rearm_deadline(KlAsyncOp *op, void *ud) { (void)ud; g_sw_rearm_fired++; op->deadline_ms = 1; }

UTEST(async, deadline_sweep_fires_a_rearmed_deadline_once_per_sweep) {
    KlHttpServer s;
    init_test_server(&s);
    ASSERT_EQ(kl_event_ctx_init(&s.ev, &s.alloc_storage), 0);
    ASSERT_EQ(kl_http_conn_pool_init(&s.pool, 2, &s.alloc_storage), 0);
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
    ASSERT_EQ(frame_suspend(&s, c, &op), 0);
    kl_async_sweep_deadlines(&s, kl_monotonic_ms());
    EXPECT_EQ(g_sw_rearm_fired, 1);
    kl_async_sweep_deadlines(&s, kl_monotonic_ms());
    EXPECT_EQ(g_sw_rearm_fired, 2);
    kl_async_cancel(&s, &op);
    kl_test_closesock(f[0]);
    cleanup_test_server(&s);
}

static int g_sw_other_fired;
static void sw_other_deadline(KlAsyncOp *op, void *ud) { (void)op; (void)ud; g_sw_other_fired++; op->deadline_ms = 1; }

UTEST(async, deadline_sweep_rearm_does_not_starve_the_next_op) {
    KlHttpServer s;
    init_test_server(&s);
    ASSERT_EQ(kl_event_ctx_init(&s.ev, &s.alloc_storage), 0);
    ASSERT_EQ(kl_http_conn_pool_init(&s.pool, 2, &s.alloc_storage), 0);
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
    KlAsyncOp a = { .deadline_ms = 1, .on_resume = sw_noop, .on_deadline = sw_rearm_deadline,
                    .on_cancel = sw_noop };
    ASSERT_EQ(frame_suspend(&s, cb, &b), 0);
    ASSERT_EQ(frame_suspend(&s, ca, &a), 0);   /* the list is A -> B; both due, both re-arm */
    for (int i = 0; i < 5; i++)
        kl_async_sweep_deadlines(&s, kl_monotonic_ms());
    EXPECT_EQ(g_sw_rearm_fired, 5);
    EXPECT_EQ(g_sw_other_fired, 5);
    kl_async_cancel(&s, &a);
    kl_async_cancel(&s, &b);
    kl_test_closesock(fa[0]);
    kl_test_closesock(fb[0]);
    cleanup_test_server(&s);
}

UTEST(async, cancel_on_server_free) {
    KlHttpServer s;
    init_test_server(&s);
    ASSERT_EQ(kl_event_ctx_init(&s.ev, &s.alloc_storage), 0);
    ASSERT_EQ(kl_http_conn_pool_init(&s.pool, 4, &s.alloc_storage), 0);
    for (int i = 0; i < 4; i++) {
        s.pool.conns[i].parser = kl_http1_parser_llhttp(&s.alloc_storage);
        s.pool.conns[i].stream.ctx = &s.ev;   /* mirror http_server.c:419: a conn must know its event ctx */
    }

    int fds[2];
    ASSERT_EQ(kl_test_socketpair(fds), 0);
    set_nonblocking(fds[0]);
    set_nonblocking(fds[1]);

    KlHttpConn *c = kl_http_conn_acquire(&s.pool, fds[1]);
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

    ASSERT_EQ(frame_suspend(&s, c, &op), 0);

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
    ASSERT_EQ(kl_http_conn_pool_init(&s.pool, 4, &s.alloc_storage), 0);
    for (int i = 0; i < 4; i++) {
        s.pool.conns[i].parser = kl_http1_parser_llhttp(&s.alloc_storage);
        s.pool.conns[i].stream.ctx = &s.ev;   /* mirror http_server.c:419: a conn must know its event ctx */
    }

    int fds[2];
    ASSERT_EQ(kl_test_socketpair(fds), 0);
    set_nonblocking(fds[0]);
    set_nonblocking(fds[1]);

    KlHttpConn *c = kl_http_conn_acquire(&s.pool, fds[1]);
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

    ASSERT_EQ(frame_suspend(&s, c, &op), 0);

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
    kl_async_complete(&s, &op);
    c->stream.fd = -1;
    kl_test_closesock(fds[0]);
    kl_test_closesock(fds[1]);
    cleanup_test_server(&s);
}

/* ── Integration: watcher completes suspended conn ────────────────── */

typedef struct {
    KlHttpServer *server;
    KlAsyncOp *op;
    int pipe_read_fd;
} WatcherCompleteCtx;

static void watcher_complete_cb(KlSocketHandle fd, KlEventMask ready, void *user_data) {
    (void)ready;
    WatcherCompleteCtx *ctx = user_data;

    /* Drain the pipe */
    char buf[16];
    (void)kl_test_sockread(fd, buf, sizeof(buf));

    /* Complete the async op: resumes the connection */
    kl_async_complete(ctx->server, ctx->op);
}

UTEST(async, watcher_completes_suspended_conn) {
    KlHttpServer s;
    init_test_server(&s);
    ASSERT_EQ(kl_event_ctx_init(&s.ev, &s.alloc_storage), 0);
    ASSERT_EQ(kl_http_conn_pool_init(&s.pool, 4, &s.alloc_storage), 0);
    for (int i = 0; i < 4; i++) {
        s.pool.conns[i].parser = kl_http1_parser_llhttp(&s.alloc_storage);
        s.pool.conns[i].stream.ctx = &s.ev;   /* mirror http_server.c:419: a conn must know its event ctx */
    }

    /* Create a connection with socketpair */
    int conn_fds[2];
    ASSERT_EQ(kl_test_socketpair(conn_fds), 0);
    set_nonblocking(conn_fds[0]);
    set_nonblocking(conn_fds[1]);

    KlHttpConn *c = kl_http_conn_acquire(&s.pool, conn_fds[1]);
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
    ASSERT_EQ(frame_suspend(&s, c, &op), 0);
    ASSERT_EQ(c->state, KL_HTTP_CONN_SUSPENDED);

    /* Register a watcher on the pipe read end: when the pipe is written to,
     * the watcher fires and completes the async op */
    WatcherCompleteCtx wctx = {
        .server = &s,
        .op = &op,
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
    ASSERT_EQ(kl_http_conn_pool_init(&pool, 2, &a), 0);
    for (int i = 0; i < 2; i++)
        pool.conns[i].parser = kl_http1_parser_llhttp(&a);

    KlHttpConn *c = kl_http_conn_acquire(&pool, 100);
    ASSERT_TRUE(c != NULL);

    /* _server_ctx should be NULL after acquire (request memset to 0) */
    ASSERT_TRUE(c->req._server_ctx == NULL);

    /* async_op should be NULL after acquire */
    ASSERT_TRUE(c->async_op == NULL);
    ASSERT_EQ(c->suspend_start_ms, (uint64_t)0);

    c->stream.fd = -1;
    kl_http_conn_pool_free(&pool);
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
    kl_async_complete(ctx->server, &ctx->op);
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
    kl_async_suspend(srv, conn, &sctx.op);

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

    kl_plat_thread_create(&async_server_tid, async_server_thread, NULL);
    for (int i = 0; i < 200 && async_server.bound_port == 0; i++) kl_test_sleep_ms(10);
    int port = async_server.bound_port;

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
    kl_plat_thread_join(&async_server_tid);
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
    kl_async_complete(ctx->server, &ctx->op);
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

    kl_async_suspend(srv, conn, &nostate_ctx.op);
    (void)kl_test_sockwrite(nostate_ctx.signal_fds[1], "!", 1);
}

UTEST(async, e2e_resume_without_state_still_sends) {
    KlHttpServerConfig cfg = {.port = 0};
    kl_http_server_init(&async_server, &cfg);
    kl_http_server_route(&async_server, "GET", "/nostate",
                    handle_async_nostate, &async_server, NULL);

    kl_plat_thread_create(&async_server_tid, async_server_thread, NULL);
    for (int i = 0; i < 200 && async_server.bound_port == 0; i++) kl_test_sleep_ms(10);

    int fd = connect_to(async_server.bound_port);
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
    kl_plat_thread_join(&async_server_tid);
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
    ASSERT_EQ(kl_http_conn_pool_init(&s.pool, 4, &s.alloc_storage), 0);             \
    for (int i = 0; i < 4; i++) {                                              \
        s.pool.conns[i].parser = kl_http1_parser_llhttp(&s.alloc_storage);          \
        s.pool.conns[i].stream.ctx = &s.ev;   /* mirror http_server.c:419 */               \
    }                                                                          \
    int fds[2]; ASSERT_EQ(kl_test_socketpair(fds), 0);                         \
    set_nonblocking(fds[0]); set_nonblocking(fds[1]);                          \
    KlHttpConn *c = kl_http_conn_acquire(&s.pool, fds[1]);                              \
    ASSERT_TRUE(c != NULL);                                                    \
    ASSERT_EQ(kl_event_add(&s.ev.loop, fds[1], KL_EVENT_READ, c), 0);          \
    c->res.alloc = &s.alloc_storage;                                           \
    ASSERT_EQ(kl_http_response_init(&c->res, c->res.alloc), 0);                \
    kl_http_response_json(&c->res, 200, "{}", 2);                              \
    c->res.conn_fd = fds[1];                                                   \
    c->req.keep_alive = 1;  /* a completed send parks in READING, not CLOSED */\
    AsyncCtx actx = {0};                                                       \
    KlAsyncOp op = { .conn = c, .on_resume = terminal_resume_cb,              \
                     .on_cancel = test_cancel_cb, .user_data = &actx };        \
    ASSERT_EQ(frame_suspend(&s, c, &op), 0)

#define RFC_TERMINAL_TEARDOWN()                                                \
    c->stream.fd = -1; kl_test_closesock(fds[0]); kl_test_closesock(fds[1]);          \
    cleanup_test_server(&s)

/* A: double complete fires on_resume exactly once. */
UTEST(async, complete_twice_is_idempotent) {
    RFC_TERMINAL_SETUP();
    kl_async_complete(&s, &op);
    kl_async_complete(&s, &op);                 /* second call: no-op */
    ASSERT_EQ(actx.resume_called, 1);
    ASSERT_EQ(actx.cancel_called, 0);
    ASSERT_TRUE(s.async_ops == NULL);
    ASSERT_TRUE(op._terminal == 1);
    RFC_TERMINAL_TEARDOWN();
}

/* Cancel is idempotent: on_cancel fires exactly once. */
UTEST(async, cancel_twice_is_idempotent) {
    RFC_TERMINAL_SETUP();
    kl_async_cancel(&s, &op);
    kl_async_cancel(&s, &op);                   /* second call: no-op */
    ASSERT_EQ(actx.cancel_called, 1);
    ASSERT_EQ(actx.resume_called, 0);
    ASSERT_TRUE(s.async_ops == NULL);
    ASSERT_TRUE(c->async_op == NULL);
    RFC_TERMINAL_TEARDOWN();
}

/* C, cancel racing a completion: complete wins, later cancel is a no-op. */
UTEST(async, cancel_after_complete_is_noop) {
    RFC_TERMINAL_SETUP();
    kl_async_complete(&s, &op);
    kl_async_cancel(&s, &op);                   /* already terminal → no-op */
    ASSERT_EQ(actx.resume_called, 1);
    ASSERT_EQ(actx.cancel_called, 0);
    RFC_TERMINAL_TEARDOWN();
}

/* C (other order): cancel wins, later completion is a no-op (no resume). */
UTEST(async, complete_after_cancel_is_noop) {
    RFC_TERMINAL_SETUP();
    kl_async_cancel(&s, &op);
    kl_async_complete(&s, &op);                 /* already terminal → no-op */
    ASSERT_EQ(actx.cancel_called, 1);
    ASSERT_EQ(actx.resume_called, 0);
    RFC_TERMINAL_TEARDOWN();
}

/* Op reuse: after a terminal transition, a fresh suspend makes it pending again. */
UTEST(async, resuspend_after_terminal_is_pending) {
    RFC_TERMINAL_SETUP();
    kl_async_complete(&s, &op);
    ASSERT_EQ(actx.resume_called, 1);
    ASSERT_TRUE(op._terminal == 1);
    /* Reuse the same op struct for a new suspension. On a readiness loop the answer went out and the
     * connection waits for its next request, whose handler suspends it. On a completion loop the
     * answer is still being sent (no loop runs here), and a connection sending its answer is not
     * handling a request, so it cannot be suspended: the op is reused on another connection. */
    int fds2[2] = { -1, -1 };
    KlHttpConn *c2 = c;
    if (c->state != KL_HTTP_CONN_READING) {
        ASSERT_EQ(kl_test_socketpair(fds2), 0);
        set_nonblocking(fds2[0]); set_nonblocking(fds2[1]);
        c2 = kl_http_conn_acquire(&s.pool, fds2[1]);
        ASSERT_TRUE(c2 != NULL);
        ASSERT_EQ(kl_event_add(&s.ev.loop, fds2[1], KL_EVENT_READ, c2), 0);
        c2->res.alloc = &s.alloc_storage;
        ASSERT_EQ(kl_http_response_init(&c2->res, c2->res.alloc), 0);
        kl_http_response_json(&c2->res, 200, "{}", 2);
        c2->res.conn_fd = fds2[1];
        c2->req.keep_alive = 1;
    }
    ASSERT_EQ(frame_suspend(&s, c2, &op), 0);
    ASSERT_TRUE(op._terminal == 0);             /* suspend re-armed it */
    kl_async_complete(&s, &op);
    ASSERT_EQ(actx.resume_called, 2);           /* fired again on reuse */
    if (c2 != c) {
        c2->stream.fd = -1;
        kl_test_closesock(fds2[0]);
        kl_test_closesock(fds2[1]);
    }
    RFC_TERMINAL_TEARDOWN();
}

/* ── Ending an op inside the handler, or by cancel ──────────────────────────────────────────────
 * Two call patterns the API allows. A handler may suspend and then end the op before it returns
 * (the work could not be started, say): kl_async_complete drove the connection, and then the
 * dispatch drove it again, which sent a second response (keep-alive) or released the slot twice
 * (close). And kl_async_cancel, documented for deadline-as-failure, only retired the op: the
 * connection stayed suspended, out of the loop, exempt from the sweep, until the server was freed. */
static KlHttpServer end_srv;
static KlPlatThread end_tid;
static int g_end_cancels;

static void end_server_thread(void *arg) {
    (void)arg;
    kl_http_server_run(&end_srv);
}
static void end_noop_resume(KlAsyncOp *op, void *ud) { (void)op; (void)ud; }
static void end_count_cancel(KlAsyncOp *op, void *ud) { (void)op; (void)ud; g_end_cancels++; }

static KlAsyncOp g_end_op;

/* Suspend, then complete before returning (the response is already built). */
static void handle_suspend_then_complete(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    kl_http_response_json(res, 200, "{\"sc\":1}", 8);
    memset(&g_end_op, 0, sizeof g_end_op);
    g_end_op.on_resume = end_noop_resume;
    if (kl_async_suspend(&end_srv, kl_http_request_conn(req), &g_end_op) < 0) return;
    kl_async_complete(&end_srv, &g_end_op);
}

/* Suspend, then cancel before returning. */
static void handle_suspend_then_cancel(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    memset(&g_end_op, 0, sizeof g_end_op);
    g_end_op.on_resume = end_noop_resume;
    g_end_op.on_cancel = end_count_cancel;
    if (kl_async_suspend(&end_srv, kl_http_request_conn(req), &g_end_op) < 0) return;
    kl_async_cancel(&end_srv, &g_end_op);
}

/* Suspend; a timer cancels it later (a deadline handled as failure). */
static void end_cancel_timer(void *ud) {
    (void)ud;
    kl_async_cancel(&end_srv, &g_end_op);
}
static void handle_suspend_cancel_later(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    memset(&g_end_op, 0, sizeof g_end_op);
    g_end_op.on_resume = end_noop_resume;
    g_end_op.on_cancel = end_count_cancel;
    if (kl_async_suspend(&end_srv, kl_http_request_conn(req), &g_end_op) < 0) return;
    (void)kl_timer_add(kl_http_server_event_ctx(&end_srv), 50, end_cancel_timer, NULL);
}

static void handle_end_hello(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    kl_http_response_json(res, 200, "{\"hi\":1}", 8);
}

static void handle_chain(KlHttpRequest *req, KlHttpResponse *res, void *ud);
static void handle_nest(KlHttpRequest *req, KlHttpResponse *res, void *ud);
static void handle_od(KlHttpRequest *req, KlHttpResponse *res, void *ud);
static KlHttpBodyReader *od_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud);
static void handle_aw(KlHttpRequest *req, KlHttpResponse *res, void *ud);
static KlHttpBodyReader *aw_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud);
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
    g_end_cancels = 0;
    kl_plat_thread_create(&end_tid, end_server_thread, NULL);
    for (int i = 0; i < 200 && end_srv.bound_port == 0; i++) kl_test_sleep_ms(10);
}
static void end_start(void) { end_start_with(0); }
static void end_stop(void) {
    kl_http_server_stop(&end_srv);
    kl_plat_thread_join(&end_tid);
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
    int port = end_srv.bound_port;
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
    kl_http_server_stats(&end_srv, &st);
    int served = end_hellos(port);
    end_stop();
    ASSERT_EQ(responses, 1);                               /* was 2 (keep-alive): a phantom response */
    ASSERT_EQ(st.active_connections, 0);
    ASSERT_EQ(served, 4);                                  /* was: two accepts shared one slot */
}

UTEST(async, cancel_inside_the_handler_closes_the_connection) {
    end_start();
    int port = end_srv.bound_port;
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
    kl_http_server_stats(&end_srv, &st);
    int cancels = g_end_cancels;
    end_stop();
    ASSERT_EQ(cancels, 1);
    ASSERT_TRUE(closed);                                   /* was: left suspended, never closed */
    ASSERT_EQ(st.active_connections, 0);
}

UTEST(async, a_cancelled_op_releases_its_connection) {
    end_start();
    int port = end_srv.bound_port;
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
    kl_http_server_stats(&end_srv, &st);
    int cancels = g_end_cancels;
    end_stop();
    ASSERT_EQ(cancels, 1);
    ASSERT_TRUE(closed);                                   /* was: the slot and fd leaked */
    ASSERT_EQ(st.active_connections, 0);
}

/* ── A cancel inside on_resume releases the connection once ─────────────────────────────────────
 * A resume may suspend again on a second op; when that op's work cannot be started it is cancelled
 * at once. The cancel closed the connection, and then the kl_async_complete that called on_resume
 * closed it again: the slot went onto the free list twice and two later connections shared it. */
static KlAsyncOp g_chain_op2;

static void chain_resume(KlAsyncOp *op, void *ud) {
    (void)ud;
    memset(&g_chain_op2, 0, sizeof g_chain_op2);
    g_chain_op2.on_resume = end_noop_resume;
    g_chain_op2.on_cancel = end_count_cancel;
    if (kl_async_suspend(&end_srv, op->conn, &g_chain_op2) < 0) return;
    kl_async_cancel(&end_srv, &g_chain_op2);              /* the second op could not be started */
}
static void chain_complete_timer(void *ud) {
    (void)ud;
    kl_async_complete(&end_srv, &g_end_op);
}
static void handle_chain(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    memset(&g_end_op, 0, sizeof g_end_op);
    g_end_op.on_resume = chain_resume;
    if (kl_async_suspend(&end_srv, kl_http_request_conn(req), &g_end_op) < 0) return;
    (void)kl_timer_add(kl_http_server_event_ctx(&end_srv), 50, chain_complete_timer, NULL);
}

UTEST(async, a_cancel_inside_on_resume_releases_once) {
    end_start();
    int port = end_srv.bound_port;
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
    kl_http_server_stats(&end_srv, &st);
    int served = end_hellos(port);
    int cancels = g_end_cancels;
    end_stop();
    ASSERT_EQ(cancels, 1);
    ASSERT_TRUE(closed);
    ASSERT_EQ(st.active_connections, 0);                   /* was: released twice */
    ASSERT_EQ(served, 4);
}

/* ── A nested complete inside on_resume keeps the connection ────────────────────────────────────
 * A resume that suspends on a second op and completes it at once: the inner complete re-registered
 * the fd, and the outer one registered it again. epoll refuses a second add, and that refusal
 * released the live connection: the keep-alive connection was dropped after its response. */
static KlAsyncOp g_nest_op2;

static void nest_resume(KlAsyncOp *op, void *ud) {
    (void)ud;
    memset(&g_nest_op2, 0, sizeof g_nest_op2);
    g_nest_op2.on_resume = end_noop_resume;
    if (kl_async_suspend(&end_srv, op->conn, &g_nest_op2) < 0) return;
    kl_http_response_json(kl_http_conn_response(op->conn), 200, "{\"nest\":1}", 10);
    kl_async_complete(&end_srv, &g_nest_op2);             /* the second op finished at once */
}
static void handle_nest(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    memset(&g_end_op, 0, sizeof g_end_op);
    g_end_op.on_resume = nest_resume;
    if (kl_async_suspend(&end_srv, kl_http_request_conn(req), &g_end_op) < 0) return;
    (void)kl_timer_add(kl_http_server_event_ctx(&end_srv), 50, chain_complete_timer, NULL);
}

UTEST(async, a_nested_complete_inside_on_resume_keeps_the_connection) {
    end_start();
    int port = end_srv.bound_port;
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
    if (kl_async_suspend(&end_srv, kl_http_request_conn(g_end_req), &g_end_op) < 0) return 0;
    if (g_od_cancel_now) {
        kl_async_cancel(&end_srv, &g_end_op);              /* the work could not be started */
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
    kl_http_request_await_body(req);                       /* on_data resumes "us" */
}

static void od_case(int *utest_result, int cancel_now) {
    g_od_cancel_now = cancel_now;
    end_start();
    int port = end_srv.bound_port;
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
    kl_http_server_stats(&end_srv, &st);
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
    ASSERT_EQ(st.active_connections, 0);                   /* was (cancel): released twice */
    ASSERT_EQ(served, 4);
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
    int port = end_srv.bound_port;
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
    kl_http_server_stats(&end_srv, &st);
    int served = end_hellos(port);
    end_stop();
    ASSERT_TRUE(answered);
    ASSERT_TRUE(closed);
    ASSERT_LT(used, (uint64_t)300);                        /* was (poll): ~800 ms spinning */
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
static int g_aw_pause;                                   /* pause at dispatch, resume in on_resume */
static KlAsyncOp g_aw_op;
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
        if (kl_async_suspend(&end_srv, op->conn, &g_aw_op2) == 0)
            kl_async_complete(&end_srv, &g_aw_op2);
    }
    kl_http_request_await_body(g_aw_req);
    if (g_aw_pause && g_aw_hold_ms > 0)
        (void)kl_timer_add(kl_http_server_event_ctx(&end_srv), (uint64_t)g_aw_hold_ms, aw_unpause,
                           NULL);
    else if (g_aw_pause)
        kl_http_request_resume_body(g_aw_req);
    (void)kl_timer_add(kl_http_server_event_ctx(&end_srv), 100, aw_tick, NULL);
}
static void aw_complete_timer(void *ud) {
    (void)ud;
    kl_async_complete(&end_srv, &g_aw_op);
}
static void handle_aw(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    g_aw_req = req;
    g_aw_len = 0;
    memset(&g_aw_op, 0, sizeof g_aw_op);
    g_aw_op.on_resume = aw_resume;
    if (g_aw_pause) kl_http_request_pause_body(req);
    if (kl_async_suspend(&end_srv, kl_http_request_conn(req), &g_aw_op) < 0) return;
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
    int ok = aw_exchange(end_srv.bound_port,
                         "POST /aw HTTP/1.1\r\nHost: x\r\nContent-Length: 11\r\n\r\nhello", 300,
                         " world", "[hello world]", buf, sizeof buf);
    kl_test_sleep_ms(100);
    KlHttpServerStats st;
    kl_http_server_stats(&end_srv, &st);
    end_stop();
    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);           /* was (readiness): no response; 408 */
    ASSERT_TRUE(ok);                                       /* was (completion): "hello" dropped */
    ASSERT_EQ(st.active_connections, 0);
}

UTEST(async, suspend_at_dispatch_then_await_chunked_body) {
    g_aw_delay_ms = 50;
    g_aw_pause = 0;
    end_start();
    char buf[1024], buf2[1024];
    const char *head = "POST /aw HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n";
    const char *rest = "6\r\n world\r\n0\r\n\r\n";
    int first = aw_exchange(end_srv.bound_port, head, 300, rest, "[hello world]", buf, sizeof buf);
    /* The slot is reused: its decoder ended the previous request DONE. */
    int second = aw_exchange(end_srv.bound_port, head, 300, rest, "[hello world]", buf2, sizeof buf2);
    end_stop();
    ASSERT_TRUE(first);                                    /* was: "hello" dropped, or no response */
    ASSERT_TRUE(second);                                   /* was: the decoder ran from DONE */
}

UTEST(async, time_suspended_is_not_charged_to_the_body_deadline) {
    g_aw_delay_ms = 900;                                   /* suspended longer than the deadline */
    g_aw_pause = 0;
    end_start_with(600);
    char buf[1024];
    int ok = aw_exchange(end_srv.bound_port,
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
    int cl = aw_exchange(end_srv.bound_port,
                         "POST /aw HTTP/1.1\r\nHost: x\r\nContent-Length: 11\r\n\r\nhello", 300,
                         " world", "[hello world]", buf, sizeof buf);
    int ch = aw_exchange(end_srv.bound_port,
                         "POST /aw HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n",
                         300, "6\r\n world\r\n0\r\n\r\n", "[hello world]", buf2, sizeof buf2);
    end_stop();
    g_aw_pause = 0;
    ASSERT_TRUE(cl);                                       /* was (completion): "[hellohello ]" */
    ASSERT_TRUE(ch);                                       /* was (completion): "[hellohello world]" */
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
    int cl = aw_exchange(end_srv.bound_port,
                         "POST /aw HTTP/1.1\r\nHost: x\r\nContent-Length: 11\r\n\r\n", 300,
                         "hello world", "[hello world]", buf, sizeof buf);
    int ch = aw_exchange(end_srv.bound_port,
                         "POST /aw HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n", 300,
                         "5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n", "[hello world]", buf2,
                         sizeof buf2);
    end_stop();
    g_aw_pause = 0;
    ASSERT_TRUE(cl);                                       /* was (completion): the head echoed */
    ASSERT_TRUE(ch);                                       /* was (completion): 413 */
}

/* ── A large answer after the read was resumed inside on_resume ────────────────────────────────────
 * on_data pauses the read and suspends; on_resume calls kl_http_request_resume_body, then answers
 * with more than the socket buffers hold. The suspension had removed the fd from the loop, and the
 * resume re-registers it for READ; the drive then asks for WRITE. On kqueue the earlier registration
 * left the write filter added but disabled, and a plain add does not enable it: the answer stopped
 * once the socket buffer was full. The re-arm now enables exactly the interest it asks for. Plain
 * and TLS (the mock engine), on whichever loop this suite is built for. */
#include "mock_tls.h"

#define RR_BIG (2u * 1024u * 1024u)
enum { RR_CONTROL, RR_RESUME, RR_AWAIT_RESUME };
typedef struct { KlHttpBodyReader base; KlAsyncOp op; const KlHttpRequest *req; int calls; } RrRd;
static struct {
    KlHttpServer srv;
    KlPlatThread tid;
    int mode;
    RrRd *rd;
    char *big;
    int resumes, destroys;
} rr;
static void rr_answer(const KlHttpRequest *req) {
    KlHttpResponse *res = kl_http_conn_response(kl_http_request_conn(req));
    kl_http_response_status(res, 200);
    (void)kl_http_response_body_copy(res, rr.big, RR_BIG);
    kl_http_request_send_response(req);
}
static void rr_on_resume(KlAsyncOp *op, void *ud) {
    (void)op;
    RrRd *r = ud;
    rr.resumes++;
    if (rr.mode == RR_AWAIT_RESUME) {   /* the documented order; the owed on_complete answers */
        kl_http_request_await_body(r->req);
        kl_http_request_resume_body(r->req);
        return;
    }
    if (rr.mode == RR_RESUME) kl_http_request_resume_body(r->req);
    rr_answer(r->req);
}
static void rr_timer(void *ud) { (void)ud; if (rr.rd) kl_async_complete(&rr.srv, &rr.rd->op); }
static int rr_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    (void)d; (void)n;
    RrRd *r = (RrRd *)self;
    if (r->calls++) return 0;
    kl_http_request_pause_body(r->req);
    r->op.on_resume = rr_on_resume;
    r->op.user_data = r;
    if (kl_async_suspend(&rr.srv, kl_http_request_conn(r->req), &r->op) == 0)
        (void)kl_timer_add(kl_http_server_event_ctx(&rr.srv), 60, rr_timer, NULL);
    return 0;
}
static int rr_completes;
static void rr_on_complete(KlHttpBodyReader *self) {
    rr_completes++;
    if (rr.mode == RR_AWAIT_RESUME) rr_answer(((RrRd *)self)->req);
}
static void rr_on_error(KlHttpBodyReader *self) { (void)self; }
static void rr_destroy(KlHttpBodyReader *self) {
    rr.destroys++;
    if ((RrRd *)self == rr.rd) rr.rd = NULL;
    free(self);
}
static KlHttpBodyReader *rr_factory(KlAllocator *a, const KlHttpRequest *req, void *ud) {
    (void)a; (void)ud;
    RrRd *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->base.on_data = rr_on_data; r->base.on_complete = rr_on_complete;
    r->base.on_error = rr_on_error; r->base.destroy = rr_destroy;
    r->req = req;
    rr.rd = r;
    return &r->base;
}
static void rr_handler(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    kl_http_request_await_body(req);
}
static void rr_thread(void *a) { (void)a; (void)kl_http_server_run(&rr.srv); }

/* Runs one request; returns the bytes the client received (head included) within 5 s. */
static size_t rr_run(int mode, int tls) {
    memset(&rr.srv, 0, sizeof rr.srv);
    rr.mode = mode;
    rr.rd = NULL;
    rr.resumes = rr.destroys = 0;
    rr_completes = 0;
    rr.big = malloc(RR_BIG);
    if (!rr.big) return 0;
    memset(rr.big, 'x', RR_BIG);
    KlTlsConfig tc = { .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4,
                               .read_timeout_ms = 5000, .tls = tls ? &tc : NULL };
    size_t got = 0;
    if (kl_http_server_init(&rr.srv, &cfg) != 0) { free(rr.big); return 0; }
    (void)kl_http_server_route_streaming_async(&rr.srv, "POST", "/rr", rr_handler, NULL, rr_factory);
    kl_plat_thread_create(&rr.tid, rr_thread, NULL);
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
    kl_plat_thread_join(&rr.tid);
    kl_http_server_free(&rr.srv);
    free(rr.big);
    rr.big = NULL;
    return got;
}

UTEST(async, a_large_answer_after_the_read_is_resumed_inside_on_resume) {
    for (int tls = 0; tls <= 1; tls++) {
        for (int mode = RR_CONTROL; mode <= RR_RESUME; mode++) {
            const size_t got = rr_run(mode, tls);
            printf(" tls=%d mode=%d got=%zu\n", tls, mode, got);
            EXPECT_EQ(rr.resumes, 1);
            EXPECT_EQ(rr.destroys, 1);
            EXPECT_TRUE(got > (size_t)RR_BIG);     /* the whole body, and its head */
        }
    }
}

/* The body's last bytes reached the on_data that paused and suspended, so on_complete is owed;
 * on_resume awaits the body and resumes the read (the documented order), and the owed on_complete
 * answers with more than the socket buffers hold. The resume's drive sends it after the read was
 * registered again inside on_resume. */
UTEST(owed_complete, a_large_answer_from_the_owed_on_complete_after_await_and_resume) {
    for (int tls = 0; tls <= 1; tls++) {
        const size_t got = rr_run(RR_AWAIT_RESUME, tls);
        printf(" tls=%d got=%zu\n", tls, got);
        EXPECT_EQ(rr.resumes, 1);
        EXPECT_EQ(rr_completes, 1);
        EXPECT_EQ(rr.destroys, 1);
        EXPECT_TRUE(got > (size_t)RR_BIG);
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
    int ok = aw_exchange(end_srv.bound_port,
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
    int stopped;           /* the application's view: suspended or paused right now */
    int calls, completes, errors, destroys, handled;
    int data_while_stopped, complete_while_stopped, suspend_fail, error_while_stopped, cancels;
    int error_flag_unset;  /* on_error entered before the connection recorded the body error */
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
static void cs_complete_timer(void *ud) { (void)ud; kl_async_complete(&cs.srv, &cs.op); }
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
    if (kl_async_suspend(&cs.srv, kl_http_request_conn(cs.req), &cs.op) != 0) {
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
    if (cs.req && !kl_http_request_conn(cs.req)->body_error) cs.error_flag_unset++;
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
    kl_plat_thread_create(&cs.tid, cs_thread, NULL);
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
    kl_plat_thread_join(&cs.tid);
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
        kl_plat_thread_create(&cs.tid, cs_thread, NULL);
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
        kl_plat_thread_join(&cs.tid);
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
            EXPECT_EQ(cs.error_flag_unset, 0);              /* recorded where it is found */
            EXPECT_TRUE(strstr(out, "413") != NULL);

            CsCase cap = { mode, tls, 0, CS_THREE, 10, 0 };
            ASSERT_TRUE(cs_run(&cap, NULL, NULL, out, sizeof out, NULL, 0));
            EXPECT_EQ(cs.data_while_stopped, 0);
            EXPECT_EQ(cs.error_while_stopped, 0);         /* found once the kept bytes are fed */
            EXPECT_EQ(cs.completes, 0);
            EXPECT_EQ(cs.errors, 1);
            EXPECT_EQ(cs.destroys, 1);
            EXPECT_EQ(cs.calls, 3);                         /* the third chunk is refused */
            EXPECT_EQ(cs.error_flag_unset, 0);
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
    kl_plat_thread_create(&cs.tid, cs_thread, NULL);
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
    kl_plat_thread_join(&cs.tid);
    kl_http_server_free(&cs.srv);
    cs_pause_ms = 60;
    EXPECT_EQ(cs.calls, 1);
    EXPECT_EQ(cs.completes, 0);
    EXPECT_LE(cs.errors, 1);
    EXPECT_EQ(cs.destroys, 1);
#ifdef __linux__
    if (!(kl_event_caps(&cs.srv.ev.loop) & KL_EVENT_CAP_COMPLETION)) EXPECT_EQ(cs.errors, 1);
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
    kl_plat_thread_create(&cs.tid, cs_thread, NULL);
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
    kl_plat_thread_join(&cs.tid);
    kl_http_server_free(&cs.srv);
    cs_pause_ms = 60;
    EXPECT_EQ(cs.calls, 1);
    EXPECT_EQ(cs.completes, 0);
    EXPECT_LE(cs.errors, 1);
    EXPECT_EQ(cs.destroys, 1);
    EXPECT_LT(cpu, (uint64_t)400);                       /* was (epoll, poll): a busy loop for the whole wait */
#ifdef __linux__
    if (!(kl_event_caps(&cs.srv.ev.loop) & KL_EVENT_CAP_COMPLETION)) EXPECT_EQ(cs.errors, 1);
#endif
}

/* An on_data that suspends and returns -1 in the same call: the body is refused there (one on_error,
 * a notification), the suspension stands, and exactly one of on_resume / on_cancel ends it. The
 * per-request state holding the op is freed in destroy, once, after that terminal callback. Ended by
 * an answer from on_resume (it cannot await the body), by its deadline, or by the client's reset. */
enum { SE_ANSWER, SE_EXPIRE, SE_HANGUP };
typedef struct { KlAsyncOp op; int magic; } SeCtx;
static struct {
    KlHttpServer srv;
    KlPlatThread tid;
    int mode;
    const KlHttpRequest *req;
    SeCtx *ctx;
    int datas, errors, completes, destroys, resumes, cancels, await_rc, send_rc, bad;
} se;
static void se_on_resume(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    se.resumes++;
    if (!se.ctx || se.ctx->magic != 0x5e) se.bad++;
    kl_http_request_await_body(se.req);       /* refused: the body ended in an error */
    se.await_rc = kl_http_request_conn(se.req)->await_refused ? -1 : 0;
    KlHttpResponse *res = kl_http_conn_response(kl_http_request_conn(se.req));
    kl_http_response_json(res, 200, "{\"late\":1}", 10);
    kl_http_request_send_response(se.req);
    se.send_rc = kl_http_request_conn(se.req)->state == KL_HTTP_CONN_SENDING ? 0 : -1;
}
static void se_on_cancel(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    se.cancels++;
    if (!se.ctx || se.ctx->magic != 0x5e) se.bad++;
}
static void se_timer(void *ud) { (void)ud; if (se.ctx) kl_async_complete(&se.srv, &se.ctx->op); }
static int se_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    (void)self; (void)d; (void)n;
    if (se.datas++ > 0) { se.bad++; return 0; }
    SeCtx *x = se.ctx;
    memset(&x->op, 0, sizeof x->op);
    x->op.on_resume = se_on_resume;
    x->op.on_cancel = se_on_cancel;
    if (se.mode == SE_EXPIRE) x->op.deadline_ms = kl_monotonic_ms() + 300;
    if (kl_async_suspend(&se.srv, kl_http_request_conn(se.req), &x->op) == 0) {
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
    if (!kl_http_request_conn(se.req)->body_error) se.bad++;   /* recorded before the notification */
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
            kl_plat_thread_create(&se.tid, se_thread, NULL);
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
            kl_plat_thread_join(&se.tid);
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

/* An owed on_complete and the refused-body fallback: on_data receives the body's last bytes and
 * suspends; on_resume (from a timer) awaits the body and builds no answer. The owed on_complete runs
 * after on_resume returns, in a frame of the connection, and the answer it selects (201) is the one
 * sent: never an empty 200, never the fallback's status (the body did not fail). The variant whose
 * on_resume also builds a 200 and only awaits gets on_complete's 201 as well. */
typedef struct { KlAsyncOp op; } OoCtx;
static struct {
    KlHttpServer srv;
    KlPlatThread tid;
    int build_in_resume;
    const KlHttpRequest *req;
    OoCtx ctx;
    int datas, completes, errors, destroys, resumes, cancels, seq, resume_at, complete_at, in_frame;
} oo;
static void oo_on_resume(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    oo.resumes++;
    oo.resume_at = ++oo.seq;
    if (oo.build_in_resume)
        kl_http_response_json(kl_http_conn_response(kl_http_request_conn(oo.req)), 200, "\"resumed\"", 9);
    kl_http_request_await_body(oo.req);
}
static void oo_on_cancel(KlAsyncOp *op, void *ud) { (void)op; (void)ud; oo.cancels++; }
static void oo_timer(void *ud) { (void)ud; kl_async_complete(&oo.srv, &oo.ctx.op); }
static int oo_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    (void)self; (void)d; (void)n;
    if (oo.datas++) return 0;
    oo.ctx.op.on_resume = oo_on_resume;
    oo.ctx.op.on_cancel = oo_on_cancel;
    if (kl_async_suspend(&oo.srv, kl_http_request_conn(oo.req), &oo.ctx.op) == 0)
        (void)kl_timer_add(kl_http_server_event_ctx(&oo.srv), 80, oo_timer, NULL);
    return 0;
}
static void oo_on_complete(KlHttpBodyReader *self) {
    (void)self;
    oo.completes++;
    oo.complete_at = ++oo.seq;
    KlHttpConn *c = kl_http_request_conn(oo.req);
    kl_http_response_json(kl_http_conn_response(c), 201, "\"from-complete\"", 15);
    kl_http_request_send_response(oo.req);
    oo.in_frame = c->state == KL_HTTP_CONN_SENDING;   /* accepted: a frame drove the request */
}
static void oo_on_error(KlHttpBodyReader *self) { (void)self; oo.errors++; }
static void oo_destroy(KlHttpBodyReader *self) { (void)self; oo.destroys++; }
static KlHttpBodyReader oo_reader = { .on_data = oo_on_data, .on_complete = oo_on_complete,
                                      .on_error = oo_on_error, .destroy = oo_destroy };
static KlHttpBodyReader *oo_factory(KlAllocator *a, const KlHttpRequest *req, void *ud) {
    (void)a; (void)ud;
    oo.req = req;
    return &oo_reader;
}
static void oo_handler(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    kl_http_request_await_body(req);
}
static void oo_thread(void *a) { (void)a; (void)kl_http_server_run(&oo.srv); }

UTEST(owed_complete, delivered_after_on_resume_before_the_refused_body_fallback) {
    for (int build = 0; build <= 1; build++) {
        for (int cl = 0; cl <= 1; cl++) {
            memset(&oo, 0, sizeof oo);
            oo.build_in_resume = build;
            KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4,
                                       .read_timeout_ms = 3000 };
            ASSERT_EQ(kl_http_server_init(&oo.srv, &cfg), 0);
            (void)kl_http_server_route_streaming_async(&oo.srv, "POST", "/oo", oo_handler, NULL, oo_factory);
            kl_plat_thread_create(&oo.tid, oo_thread, NULL);
            for (int i = 0; i < 200 && kl_http_server_bound_port(&oo.srv) == 0; i++) kl_test_sleep_ms(5);
            int fd = connect_to(kl_http_server_bound_port(&oo.srv));
            ASSERT_TRUE(fd >= 0);
            const char *rq = cl ? "POST /oo HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\nAAAAA"
                                : "POST /oo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n"
                                  "5\r\nAAAAA\r\n0\r\n\r\n";
            (void)kl_test_sockwrite(fd, rq, strlen(rq));
            char out[512];
            (void)cs_read_one(fd, out, sizeof out, 2000);
            kl_test_closesock(fd);
            kl_test_sleep_ms(30);
            kl_http_server_stop(&oo.srv);
            kl_plat_thread_join(&oo.tid);
            kl_http_server_free(&oo.srv);
            EXPECT_EQ(oo.datas, 1);
            EXPECT_EQ(oo.resumes, 1);
            EXPECT_EQ(oo.cancels, 0);
            EXPECT_EQ(oo.completes, 1);                 /* owed, delivered once */
            EXPECT_EQ(oo.errors, 0);
            EXPECT_EQ(oo.destroys, 1);
            EXPECT_TRUE(oo.complete_at > oo.resume_at); /* after on_resume returned */
            EXPECT_EQ(oo.in_frame, 1);
            EXPECT_TRUE(strstr(out, " 201 ") != NULL);
            EXPECT_TRUE(strstr(out, "from-complete") != NULL);
            EXPECT_TRUE(strstr(out, " 413 ") == NULL);
            EXPECT_EQ(count_of(out, "HTTP/1.1"), 1);
        }
    }
}

/* An owed on_complete is never delivered while kl_http_server_free cancels the suspended ops: there
 * an on_cancel completes the other connection's op, whose on_resume awaits the body (its last bytes
 * reached the on_data that suspended). That request is being torn down: its reader gets only its
 * destroy, and each op exactly one terminal callback. */
typedef struct { KlHttpBodyReader base; KlAsyncOp op; const KlHttpRequest *req; int idx; } FpRd;
static struct {
    KlHttpServer srv;
    KlPlatThread tid;
    FpRd rd[2];
    int n, pending[2];
    int datas, completes, errors, destroys, resumes, cancels, in_free, complete_in_free;
} fp;
static void fp_on_resume(KlAsyncOp *op, void *ud) {
    (void)op;
    FpRd *r = ud;
    fp.resumes++;
    fp.pending[r->idx] = 0;
    kl_http_request_await_body(r->req);
}
static void fp_on_cancel(KlAsyncOp *op, void *ud) {
    (void)op;
    FpRd *r = ud;
    fp.cancels++;
    fp.pending[r->idx] = 0;
    const int o = 1 - r->idx;
    if (fp.pending[o]) kl_async_complete(&fp.srv, &fp.rd[o].op);   /* the other one resumes */
}
static int fp_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    (void)d; (void)n;
    FpRd *r = (FpRd *)self;
    fp.datas++;
    r->op.on_resume = fp_on_resume;
    r->op.on_cancel = fp_on_cancel;
    r->op.user_data = r;
    if (kl_async_suspend(&fp.srv, kl_http_request_conn(r->req), &r->op) == 0) fp.pending[r->idx] = 1;
    return 0;
}
static void fp_on_complete(KlHttpBodyReader *self) { (void)self; fp.completes++; if (fp.in_free) fp.complete_in_free++; }
static void fp_on_error(KlHttpBodyReader *self) { (void)self; fp.errors++; }
static void fp_destroy(KlHttpBodyReader *self) { (void)self; fp.destroys++; }
static KlHttpBodyReader *fp_factory(KlAllocator *a, const KlHttpRequest *req, void *ud) {
    (void)a; (void)ud;
    if (fp.n >= 2) return NULL;
    FpRd *r = &fp.rd[fp.n];
    r->idx = fp.n++;
    r->req = req;
    r->base.on_data = fp_on_data; r->base.on_complete = fp_on_complete;
    r->base.on_error = fp_on_error; r->base.destroy = fp_destroy;
    return &r->base;
}
static void fp_handler(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    kl_http_request_await_body(req);
}
static void fp_thread(void *a) { (void)a; (void)kl_http_server_run(&fp.srv); }

UTEST(owed_complete, not_delivered_while_the_server_is_freed) {
    memset(&fp, 0, sizeof fp);
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4,
                               .read_timeout_ms = 5000 };
    ASSERT_EQ(kl_http_server_init(&fp.srv, &cfg), 0);
    (void)kl_http_server_route_streaming_async(&fp.srv, "POST", "/fp", fp_handler, NULL, fp_factory);
    kl_plat_thread_create(&fp.tid, fp_thread, NULL);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&fp.srv) == 0; i++) kl_test_sleep_ms(5);
    const char *rq = "POST /fp HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\nAAAAA";
    int fds[2];
    for (int k = 0; k < 2; k++) {
        fds[k] = connect_to(kl_http_server_bound_port(&fp.srv));
        ASSERT_TRUE(fds[k] >= 0);
        (void)kl_test_sockwrite(fds[k], rq, strlen(rq));
        for (int i = 0; i < 200 && fp.datas < k + 1; i++) kl_test_sleep_ms(5);
    }
    kl_test_sleep_ms(50);
    kl_http_server_stop(&fp.srv);
    kl_plat_thread_join(&fp.tid);
    EXPECT_EQ(fp.datas, 2);
    EXPECT_EQ(fp.pending[0] + fp.pending[1], 2);          /* both suspended, on_complete owed */
    fp.in_free = 1;
    kl_http_server_free(&fp.srv);
    fp.in_free = 0;
    for (int k = 0; k < 2; k++) kl_test_closesock(fds[k]);
    EXPECT_EQ(fp.cancels, 1);
    EXPECT_EQ(fp.resumes, 1);                             /* completed from the other's on_cancel */
    EXPECT_EQ(fp.complete_in_free, 0);
    EXPECT_EQ(fp.completes, 0);
    EXPECT_EQ(fp.errors, 0);
    EXPECT_EQ(fp.destroys, 2);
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
typedef struct { KlAsyncOp op; int magic; char body[64]; size_t len; } RaCtx;
static struct {
    int free_in_destroy, hold_ms;
    RaCtx *ctx;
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
/* The 3.6 API completes by op pointer: never once the op was cancelled (its state is freed). */
static void ra_timer(void *ud) { (void)ud; if (ra.ctx && !ra.cancels) kl_async_complete(&cs.srv, &ra.ctx->op); }
static int ra_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    (void)self;
    RaCtx *x = ra.ctx;
    if (!x || x->magic != 0x600d) { ra.bad_magic++; return 0; }
    if (ra.susp) ra.while_susp++;
    if (x->len + n <= sizeof x->body) { memcpy(x->body + x->len, d, n); x->len += n; }
    memset(&x->op, 0, sizeof x->op);
    x->op.on_resume = ra_on_resume;
    x->op.on_cancel = ra_on_cancel;
    if (kl_async_suspend(&cs.srv, kl_http_request_conn(ra.req), &x->op) == 0) {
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
    kl_plat_thread_create(&cs.tid, cs_thread, NULL);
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
    kl_plat_thread_join(&cs.tid);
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
        kl_plat_thread_create(&cs.tid, cs_thread, NULL);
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
        kl_plat_thread_join(&cs.tid);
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
        if (!(kl_event_caps(&cs.srv.ev.loop) & KL_EVENT_CAP_COMPLETION)) EXPECT_EQ(cs.errors, 1);
#endif
    }
}

UTEST_MAIN();
