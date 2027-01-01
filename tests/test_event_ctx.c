#include "utest.h"
#include <keel/keel.h>
#include "net_compat.h"
#include "../src/watcher_internal.h" /* tagged detached watcher for direct dispatch */

/* ── Helpers ─────────────────────────────────────────────────────── */

static int set_nonblocking(int fd) {
    return kl_test_set_nonblock(fd);
}

typedef struct {
    int called;
    KlSocketHandle got_fd;
    KlEventMask got_mask;
} WatcherCtx;

static void test_watcher_cb(KlSocketHandle fd, KlEventMask ready, void *user_data) {
    WatcherCtx *ctx = user_data;
    ctx->called++;
    ctx->got_fd = fd;
    ctx->got_mask = ready;
}

struct event_ctx {
    KlEventCtx ev;
    KlAllocator alloc;
    int fds[2];
};

UTEST_F_SETUP(event_ctx) {
    utest_fixture->alloc = kl_allocator_default();
    utest_fixture->fds[0] = utest_fixture->fds[1] = -1;
    ASSERT_EQ(kl_event_ctx_init(&utest_fixture->ev, &utest_fixture->alloc), 0);
}

UTEST_F_TEARDOWN(event_ctx) {
    kl_event_ctx_free(&utest_fixture->ev);
    EXPECT_TRUE(utest_fixture->ev.loop._backend == NULL);
    for (int i = 0; i < 2; i++)
        if (utest_fixture->fds[i] >= 0)
            EXPECT_EQ(kl_test_closesock(utest_fixture->fds[i]), 0);
}

/* ── kl_event_dispatch tests ─────────────────────────────────────── */

UTEST_F(event_ctx, dispatch_watcher_returns_1) {
    KlEventCtx *ev = &utest_fixture->ev;
    int *fds = utest_fixture->fds;
    ASSERT_EQ(kl_test_socketpair(fds), 0);
    set_nonblocking(fds[0]);
    set_nonblocking(fds[1]);

    WatcherCtx ctx = {0};
    /* Direct dispatch is independent of backend waiting. The live watcher test below
     * exercises readiness or completion through kl_event_ctx_run. */
    void *tag = kl_internal_watcher_add_detached(ev, fds[0], test_watcher_cb, &ctx);
    ASSERT_TRUE(tag != NULL);
    KlEvent ready = { .ready = KL_EVENT_READ, .udata = tag };
    int dispatched = kl_event_dispatch(ev, &ready);
    ASSERT_EQ(dispatched, 1);
    ASSERT_EQ(ctx.called, 1);
    ASSERT_EQ(ctx.got_fd, fds[0]);

    kl_watcher_del(ev, fds[0]);
}

UTEST(event_ctx, dispatch_non_watcher_returns_0) {
    /* An event with udata=NULL (listen socket, connection) should return 0 */
    KlAllocator alloc = kl_allocator_default();
    KlEventCtx ev;
    ASSERT_EQ(kl_event_ctx_init(&ev, &alloc), 0);

    KlEvent fake_event = {.udata = NULL, .ready = KL_EVENT_READ};
    ASSERT_EQ(kl_event_dispatch(&ev, &fake_event), 0);

    kl_event_ctx_free(&ev);
}

UTEST(event_ctx, dispatch_connection_ptr_returns_0) {
    /* A non-tagged pointer (even address) should return 0 */
    KlAllocator alloc = kl_allocator_default();
    KlEventCtx ev;
    ASSERT_EQ(kl_event_ctx_init(&ev, &alloc), 0);

    /* Simulate a connection pointer (any even address) */
    int dummy;
    KlEvent fake_event = {.udata = &dummy, .ready = KL_EVENT_READ};
    ASSERT_EQ(kl_event_dispatch(&ev, &fake_event), 0);

    kl_event_ctx_free(&ev);
}

/* ── kl_event_ctx_run tests ──────────────────────────────────────── */

UTEST_F(event_ctx, run_dispatches_watcher) {
    KlEventCtx *ev = &utest_fixture->ev;
    int *fds = utest_fixture->fds;
    ASSERT_EQ(kl_test_socketpair(fds), 0);
    set_nonblocking(fds[0]);
    set_nonblocking(fds[1]);

    WatcherCtx ctx = {0};
    ASSERT_EQ(kl_watcher_add(ev, fds[0], KL_EVENT_READ, test_watcher_cb, &ctx), 0);

    (void)kl_test_sockwrite(fds[1], "hello", 5);

    int n = kl_event_ctx_run(ev, 8, 100);
    ASSERT_TRUE(n > 0);
    ASSERT_EQ(ctx.called, 1);
    ASSERT_EQ(ctx.got_fd, fds[0]);
    ASSERT_TRUE(ctx.got_mask & KL_EVENT_READ);

    kl_watcher_del(ev, fds[0]);
}

UTEST(event_ctx, run_returns_0_on_timeout) {
    KlAllocator alloc = kl_allocator_default();
    KlEventCtx ev;
    ASSERT_EQ(kl_event_ctx_init(&ev, &alloc), 0);

    /* No FDs registered: should timeout and return 0 */
    int n = kl_event_ctx_run(&ev, 8, 1);
    ASSERT_EQ(n, 0);

    kl_event_ctx_free(&ev);
}

UTEST(event_ctx, run_null_ctx_returns_minus_1) {
    ASSERT_EQ(kl_event_ctx_run(NULL, 8, 100), -1);
}

UTEST(event_ctx, run_zero_max_events_returns_minus_1) {
    KlAllocator alloc = kl_allocator_default();
    KlEventCtx ev;
    ASSERT_EQ(kl_event_ctx_init(&ev, &alloc), 0);

    ASSERT_EQ(kl_event_ctx_run(&ev, 0, 100), -1);

    kl_event_ctx_free(&ev);
}

/* F2-B accessor: kl_event_ctx_loop[_const] return the embedded loop, NULL on NULL input. */
UTEST(event_ctx, loop_accessor) {
    KlAllocator alloc = kl_allocator_default();
    KlEventCtx ev;
    ASSERT_EQ(kl_event_ctx_init(&ev, &alloc), 0);

    ASSERT_EQ((void *)kl_event_ctx_loop(&ev), (void *)&ev.loop);
    ASSERT_EQ((const void *)kl_event_ctx_loop_const(&ev), (const void *)&ev.loop);
    ASSERT_TRUE(kl_event_ctx_loop(NULL) == NULL);
    ASSERT_TRUE(kl_event_ctx_loop_const(NULL) == NULL);

    kl_event_ctx_free(&ev);
}

#ifndef _WIN32
#include <signal.h>
#include <string.h>
#include <sys/time.h>

static volatile sig_atomic_t eintr_hits;
static void eintr_handler(int sig) { (void)sig; eintr_hits++; }

/* A signal that lands while the loop waits (SIGCHLD, a profiler's SIGPROF) interrupts the wait
 * syscall. That is a tick with no events, not a loop failure: a caller's
 * `while (kl_event_ctx_run(...) >= 0)` must keep running. The handler is installed WITHOUT
 * SA_RESTART so the wait really returns EINTR. */
UTEST(event_ctx, run_interrupted_by_signal_is_an_empty_tick) {
    struct sigaction sa, old;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = eintr_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    ASSERT_EQ(0, sigaction(SIGALRM, &sa, &old));

    KlAllocator alloc = kl_allocator_default();
    KlEventCtx ev;
    ASSERT_EQ(kl_event_ctx_init(&ev, &alloc), 0);

    eintr_hits = 0;
    struct itimerval it;
    memset(&it, 0, sizeof(it));
    it.it_value.tv_usec = 50000;                  /* fires 50 ms into a 2 s wait */
    ASSERT_EQ(0, setitimer(ITIMER_REAL, &it, NULL));
    int rc = kl_event_ctx_run(&ev, 8, 2000);

    struct itimerval off;
    memset(&off, 0, sizeof(off));
    (void)setitimer(ITIMER_REAL, &off, NULL);
    (void)sigaction(SIGALRM, &old, NULL);
    kl_event_ctx_free(&ev);

    ASSERT_EQ(1, (int)eintr_hits);                /* the signal arrived during the wait */
    ASSERT_GE(rc, 0);                             /* an interrupted wait is not an error */
}
#endif

#if defined(KEEL_DEBUG) && !defined(KEEL_FREESTANDING)
/* ── KEEL_DEBUG: kl_watcher_del reports a backend removal it could not confirm ──
 * A provider wrapping the built-in readiness backend records what its del returned, and can be told
 * to report a refusal after removing. Readiness only: a completion backend's built-in table carries
 * the completion driver too and cannot be wrapped this way (and its del never refuses). */
#include "../src/event_builtin.h"        /* the built-in backend, wrapped below */
#include "../src/event_caps.h"           /* kl_internal_event_caps: readiness or completion */
#include "../src/event_ctx_internal.h"   /* keel__watcher_del_failures */

static int g_del_refuse, g_del_last;
static int recording_del(KlEventLoop *l, KlSocketHandle fd) {
    int r = kl_event_del_builtin(l, fd);
    if (g_del_refuse) r = -1;
    g_del_last = r;
    return r;
}
static const KlEventOps recording_ops = {
    kl_event_init_builtin, kl_event_add_builtin, kl_event_mod_builtin, recording_del,
    kl_event_wait_builtin, kl_event_close_builtin, kl_event_caps_builtin,
    kl_event_native_provider_builtin, NULL,
};
static const KlEventProvider recording_provider = { &recording_ops, "builtin-recording-del" };

static int readiness_build(void) {
    KlAllocator alloc = kl_allocator_default();
    KlEventLoop probe = { 0 };
    probe.alloc = &alloc;
    if (kl_event_init(&probe) != 0) return 0;
    const unsigned caps = kl_internal_event_caps(&probe);
    kl_event_close(&probe);
    return !(caps & KL_EVENT_CAP_COMPLETION);
}

/* A refused removal is reported once, and the watcher is removed anyway: it is no longer found, and
 * its callback does not run for readiness that follows. */
UTEST(event_ctx_debug, refused_removal_is_reported_and_the_watcher_still_removed) {
    if (!readiness_build()) UTEST_SKIP("the recording wrapper is readiness-only");
    KlAllocator alloc = kl_allocator_default();
    KlEventCtx ev;
    ASSERT_EQ(kl_event_ctx_init_ex(&ev, &alloc, &recording_provider), 0);
    int fds[2];
    ASSERT_EQ(kl_test_socketpair(fds), 0);
    set_nonblocking(fds[0]); set_nonblocking(fds[1]);
    WatcherCtx wc = {0};
    ASSERT_EQ(kl_watcher_add(&ev, fds[0], KL_EVENT_READ, test_watcher_cb, &wc), 0);

    const int before = keel__watcher_del_failures();
    g_del_refuse = 1;
    kl_watcher_del(&ev, fds[0]);
    g_del_refuse = 0;
    EXPECT_EQ(keel__watcher_del_failures(), before + 1);
    EXPECT_EQ(kl_watcher_mod(&ev, fds[0], KL_EVENT_READ), -1);   /* not found: removed */

    (void)kl_test_sockwrite(fds[1], "x", 1);
    for (int i = 0; i < 3; i++) (void)kl_event_ctx_run(&ev, 8, 10);
    EXPECT_EQ(wc.called, 0);

    kl_event_ctx_free(&ev);
    kl_test_closesock(fds[0]); kl_test_closesock(fds[1]);
}

/* The breach itself: the handle is closed before its watcher is deleted. The diagnostic fires exactly
 * when the backend refuses the removal (epoll and kqueue do for a closed descriptor; poll and Windows
 * select() still hold the stale entry and remove it), and the watcher is removed either way. */
UTEST(event_ctx_debug, close_before_delete_is_reported_when_the_backend_refuses) {
    if (!readiness_build()) UTEST_SKIP("the recording wrapper is readiness-only");
    KlAllocator alloc = kl_allocator_default();
    KlEventCtx ev;
    ASSERT_EQ(kl_event_ctx_init_ex(&ev, &alloc, &recording_provider), 0);
    int fds[2];
    ASSERT_EQ(kl_test_socketpair(fds), 0);
    set_nonblocking(fds[0]); set_nonblocking(fds[1]);
    WatcherCtx wc = {0};
    const KlSocketHandle h = fds[0];
    ASSERT_EQ(kl_watcher_add(&ev, h, KL_EVENT_READ, test_watcher_cb, &wc), 0);

    kl_test_closesock(fds[0]);                     /* the breach: closed while still watched */
    const int before = keel__watcher_del_failures();
    g_del_last = 0;
    kl_watcher_del(&ev, h);
    EXPECT_EQ(keel__watcher_del_failures(), before + (g_del_last < 0 ? 1 : 0));
    EXPECT_EQ(kl_watcher_mod(&ev, h, KL_EVENT_READ), -1);        /* removed whatever del reported */

    kl_event_ctx_free(&ev);
    kl_test_closesock(fds[1]);
}
#endif

UTEST_MAIN();
