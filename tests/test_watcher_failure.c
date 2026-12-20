/*
 * test_watcher_failure.c: what a refused kl_watcher_add / kl_watcher_mod leaves behind (the failure
 * contract on both, include/keel/event_ctx.h).
 *
 *   - a refused add of a new watcher leaves no watcher and no registration that can report, also to
 *     a later watcher that takes the freed node's storage;
 *   - a refused upsert (kl_watcher_add of a watched FD) keeps the old callback and user_data;
 *   - a refused kl_watcher_mod keeps the old interest, in the node and in the backend, and the
 *     dispatch re-arm after a callback re-installs the old interest, never the refused one.
 *
 * The refusals come from two sources. A forwarding event provider (the compiled-in backend's ops,
 * with add and mod able to refuse before the backend is reached) makes an atomic refusal on every
 * backend, readiness and completion alike. The backends' own refusals are reached where they can be
 * produced on demand: kqueue (a kqueue descriptor has a read filter and no write filter, so a change
 * list that needs a write filter fails part-way) and IOCP (an allocation failure on an interest
 * change while the probe is pending). io_uring's submission-queue exhaustion is in
 * test_iouring_sqe_fail.c, which links the hooked backend.
 *
 * A fixture allocator hands a freed watcher node back to the next watcher allocation (LIFO keyed on
 * sizeof(KlWatcher)), so a registration left behind by a refused add would report to the watcher
 * that takes the node's address; it can also fail a chosen allocation.
 */
#include "utest.h"
/* White-box: the node layout, to check what the node holds after a refusal and to key the fixture
 * allocator on its size. */
#include "../src/event_ctx_internal.h"
#include <keel/keel.h>
#include <keel/event_ctx.h>
#include <keel/event.h>
#include "../src/event_builtin.h"   /* the compiled-in backend's ops, forwarded by the refusing provider */
#include "../src/event_caps.h"
#ifndef KEEL_NO_COMPLETION
#include "../src/completion.h"      /* kl_comp_ops_builtin: forwarded on a completion backend */
#endif
#include "net_compat.h"
#include <string.h>
#include <stdlib.h>
#if defined(KEEL_TEST_BACKEND_KQUEUE)
#include <sys/event.h>
#include <unistd.h>
#endif

/* ── fixture allocator ─────────────────────────────────────────────────────────────────────────── */
#define WSZ (sizeof(KlWatcher))
static struct {
    void *lifo[64]; int lifo_n;   /* freed watcher nodes, reused most recent first */
    void *last;                   /* the last watcher node handed out */
    int   fail_at;                /* fail the allocation with this index since arming (-1: none) */
    int   since_arm;
    int   injected;               /* the armed failure happened */
} g_fa = { .fail_at = -1 };

static int fa_should_fail(void) {
    if (g_fa.fail_at < 0) return 0;
    if (g_fa.since_arm++ == g_fa.fail_at) { g_fa.fail_at = -1; g_fa.injected = 1; return 1; }
    return 0;
}
static void fa_fail_nth(int nth) { g_fa.fail_at = nth; g_fa.since_arm = 0; g_fa.injected = 0; }
static void fa_disarm(void) { g_fa.fail_at = -1; }
static void *fa_malloc(void *c, size_t sz) {
    (void)c;
    if (fa_should_fail()) return NULL;
    void *p = (sz == WSZ && g_fa.lifo_n > 0) ? g_fa.lifo[--g_fa.lifo_n] : malloc(sz);
    if (sz == WSZ) g_fa.last = p;
    return p;
}
static void *fa_realloc(void *c, void *p, size_t o, size_t n) {
    (void)c; (void)o;
    if (fa_should_fail()) return NULL;
    return realloc(p, n);
}
static void fa_free(void *c, void *p, size_t sz) {
    (void)c;
    if (!p) return;
    if (sz == WSZ && g_fa.lifo_n < 64) { g_fa.lifo[g_fa.lifo_n++] = p; return; }
    free(p);
}
static KlAllocator g_alloc = { fa_malloc, fa_realloc, fa_free, NULL };
static void fa_reset(void) {
    for (int i = 0; i < g_fa.lifo_n; i++) free(g_fa.lifo[i]);
    memset(&g_fa, 0, sizeof(g_fa));
    g_fa.fail_at = -1;
}

/* ── the refusing provider: the compiled-in backend, with add / mod refusable ─────────────────── */
static int g_refuse_add, g_refuse_mod;
static int shim_add(KlEventLoop *l, KlSocketHandle fd, KlEventMask m, void *u) {
    if (g_refuse_add > 0) { g_refuse_add--; return -1; }
    return kl_event_add_builtin(l, fd, m, u);
}
static int shim_mod(KlEventLoop *l, KlSocketHandle fd, KlEventMask m, void *u) {
    if (g_refuse_mod > 0) { g_refuse_mod--; return -1; }
    return kl_event_mod_builtin(l, fd, m, u);
}
static KlEventOps g_shim_ops;

/* A ctx on the compiled-in backend: behind the refusing provider (shim) or directly. 0 on success. */
static int ctx_open(KlEventCtx *ctx, int shim) {
    fa_reset();
    g_refuse_add = g_refuse_mod = 0;
    memset(ctx, 0, sizeof(*ctx));
    if (!shim) return kl_event_ctx_init(ctx, &g_alloc);
    KlEventCtx probe;
    if (kl_event_ctx_init(&probe, &g_alloc) != 0) return -1;
    const unsigned caps = kl_internal_event_caps(&probe.loop);
    kl_event_ctx_free(&probe);
    memset(&g_shim_ops, 0, sizeof(g_shim_ops));
    g_shim_ops.init = kl_event_init_builtin;
    g_shim_ops.add = shim_add;
    g_shim_ops.mod = shim_mod;
    g_shim_ops.del = kl_event_del_builtin;
    g_shim_ops.wait = kl_event_wait_builtin;
    g_shim_ops.close = kl_event_close_builtin;
    g_shim_ops.caps = kl_event_caps_builtin;
    g_shim_ops.native_provider = kl_event_native_provider_builtin;
#ifndef KEEL_NO_COMPLETION
    if (caps & KL_EVENT_CAP_COMPLETION) g_shim_ops.completion = kl_comp_ops_builtin();
#else
    (void)caps;
#endif
    static KlEventProvider prov;
    prov.ops = &g_shim_ops;
    prov.name = "refusing";
    return kl_event_ctx_init_ex(ctx, &g_alloc, &prov);
}

/* ── recording callbacks ───────────────────────────────────────────────────────────────────────── */
typedef struct { int calls; KlEventMask ready_or; KlSocketHandle last_fd; } Rec;
static Rec r1, r2;
static void rec_reset(void) { memset(&r1, 0, sizeof(r1)); memset(&r2, 0, sizeof(r2)); }
static void drain_sock(KlSocketHandle fd) {
    char b[256];
    for (int i = 0; i < 16; i++) if (kl_test_sockread(fd, b, sizeof b) <= 0) break;
}
static void cb(KlSocketHandle fd, KlEventMask ready, void *ud) {
    Rec *r = ud;
    r->calls++; r->ready_or |= ready; r->last_fd = fd;
    if (ready & KL_EVENT_READ) drain_sock(fd);
}
static void cb_alt(KlSocketHandle fd, KlEventMask ready, void *ud) { cb(fd, ready, ud); }

static void ticks(KlEventCtx *ctx, int n) { for (int i = 0; i < n; i++) (void)kl_event_ctx_run(ctx, 16, 20); }
static int pair(KlSocketHandle *a, KlSocketHandle *b) {
    int sv[2];
    if (kl_test_socketpair(sv) != 0) return -1;
    kl_test_set_nonblock(sv[0]); kl_test_set_nonblock(sv[1]);
    *a = sv[0]; *b = sv[1];
    return 0;
}
static void poke(KlSocketHandle b) { (void)kl_test_sockwrite(b, "x", 1); }
static const KlWatcher *node_of(const KlEventCtx *ctx, KlSocketHandle fd) {
    for (const KlWatcher *w = ctx->watchers; w; w = w->next) if (w->fd == fd) return w;
    return NULL;
}

/* T1. A refused add of a new watcher leaves nothing: no node, a delete of the FD is a no-op, and the
 * watcher that next takes the freed node's storage receives nothing for the refused FD. Kills: a
 * refused add that keeps the node linked, or that leaves its registration (the kqueue case is T4). */
UTEST(watcher_failure, refused_add_leaves_nothing) {
    KlEventCtx ctx;
    ASSERT_EQ(ctx_open(&ctx, 1), 0);
    rec_reset();
    KlSocketHandle a, b, c, d;
    ASSERT_EQ(pair(&a, &b), 0);
    ASSERT_EQ(pair(&c, &d), 0);

    g_refuse_add = 1;
    EXPECT_EQ(kl_watcher_add(&ctx, a, KL_EVENT_READ, cb, &r1), -1);
    void *refused_node = g_fa.last;
    EXPECT_TRUE(ctx.watchers == NULL);
    kl_watcher_del(&ctx, a);                                      /* nothing to delete */

    ASSERT_EQ(kl_watcher_add(&ctx, c, KL_EVENT_READ, cb, &r2), 0);
    EXPECT_TRUE(g_fa.last == refused_node);                       /* the same storage */
    poke(b);
    ticks(&ctx, 4);
    EXPECT_EQ(r1.calls, 0);
    EXPECT_EQ(r2.calls, 0);                                       /* c is quiet: nothing for a */

    kl_watcher_del(&ctx, c);
    kl_event_ctx_free(&ctx);
    kl_test_closesock(a); kl_test_closesock(b); kl_test_closesock(c); kl_test_closesock(d);
    fa_reset();
}

/* T2. A refused upsert keeps the old binding: the next event goes to the old callback with the old
 * user_data, and the node never held the new one. Kills: writing the node before kl_event_mod
 * (event_ctx.c before this contract: the new callback received the old registration's events). */
UTEST(watcher_failure, refused_upsert_keeps_the_old_binding) {
    KlEventCtx ctx;
    ASSERT_EQ(ctx_open(&ctx, 1), 0);
    rec_reset();
    KlSocketHandle a, b;
    ASSERT_EQ(pair(&a, &b), 0);

    ASSERT_EQ(kl_watcher_add(&ctx, a, KL_EVENT_READ, cb, &r1), 0);
    g_refuse_mod = 1;
    EXPECT_EQ(kl_watcher_add(&ctx, a, KL_EVENT_READ | KL_EVENT_WRITE, cb_alt, &r2), -1);
    const KlWatcher *w = node_of(&ctx, a);
    ASSERT_TRUE(w != NULL);
    EXPECT_TRUE(w->on_ready == cb);
    EXPECT_TRUE(w->user_data == &r1);
    EXPECT_EQ((int)w->mask, (int)KL_EVENT_READ);

    poke(b);
    ticks(&ctx, 4);
    EXPECT_GE(r1.calls, 1);
    EXPECT_EQ(r2.calls, 0);
    EXPECT_FALSE(r1.ready_or & KL_EVENT_WRITE);                   /* the refused interest is not armed */

    kl_watcher_del(&ctx, a);
    kl_event_ctx_free(&ctx);
    kl_test_closesock(a); kl_test_closesock(b);
    fa_reset();
}

/* T3. A refused kl_watcher_mod keeps the old interest. The socket is writable throughout, so a
 * WRITE interest would report on every tick; READ reports only after the poke. After the READ event
 * the dispatch re-arms the node's mask: the old interest, never the refused WRITE. Kills: writing
 * w->mask before kl_event_mod (the re-arm then installed the refused mask). */
UTEST(watcher_failure, refused_mod_keeps_the_old_interest) {
    KlEventCtx ctx;
    ASSERT_EQ(ctx_open(&ctx, 1), 0);
    rec_reset();
    KlSocketHandle a, b;
    ASSERT_EQ(pair(&a, &b), 0);

    ASSERT_EQ(kl_watcher_add(&ctx, a, KL_EVENT_READ, cb, &r1), 0);
    ticks(&ctx, 2);
    EXPECT_EQ(r1.calls, 0);
    g_refuse_mod = 1;
    EXPECT_EQ(kl_watcher_mod(&ctx, a, KL_EVENT_WRITE), -1);
    const KlWatcher *w = node_of(&ctx, a);
    ASSERT_TRUE(w != NULL);
    EXPECT_EQ((int)w->mask, (int)KL_EVENT_READ);

    rec_reset();
    ticks(&ctx, 3);
    EXPECT_EQ(r1.calls, 0);                                       /* no WRITE interest */
    poke(b);
    ticks(&ctx, 2);
    EXPECT_GE(r1.calls, 1);                                       /* READ still armed */
    EXPECT_TRUE(r1.ready_or & KL_EVENT_READ);
    rec_reset();
    ticks(&ctx, 4);                                               /* after the re-arm */
    EXPECT_EQ(r1.calls, 0);
    EXPECT_FALSE(r1.ready_or & KL_EVENT_WRITE);
    poke(b);
    ticks(&ctx, 2);
    EXPECT_GE(r1.calls, 1);                                       /* and READ again */

    kl_watcher_del(&ctx, a);
    kl_event_ctx_free(&ctx);
    kl_test_closesock(a); kl_test_closesock(b);
    fa_reset();
}

/* T9. An interest change whose backend allocation fails. On IOCP, with the probe pending, the
 * retarget allocates a new probe; refused, the old probe stays and the change fails. On the other
 * backends an interest change allocates nothing and succeeds; then there is nothing to check. Kills
 * the same mask-before-mod mutant as T3, through a backend's own refusal. */
UTEST(watcher_failure, mod_with_a_backend_allocation_failure) {
    KlEventCtx ctx;
    ASSERT_EQ(ctx_open(&ctx, 0), 0);
    rec_reset();
    KlSocketHandle a, b;
    ASSERT_EQ(pair(&a, &b), 0);

    ASSERT_EQ(kl_watcher_add(&ctx, a, KL_EVENT_READ, cb, &r1), 0);
    ticks(&ctx, 1);                                               /* IOCP: the READ probe is pending */
    fa_fail_nth(0);
    const int rc = kl_watcher_mod(&ctx, a, KL_EVENT_WRITE);
    const int injected = g_fa.injected;
    fa_disarm();
#if defined(_WIN32)
    if (kl_internal_event_caps(&ctx.loop) & KL_EVENT_CAP_COMPLETION) {      /* IOCP: the refusal must happen */
        EXPECT_EQ(rc, -1);
        EXPECT_EQ(injected, 1);
    }
#else
    (void)injected;
#endif
    if (rc == -1) {
        const KlWatcher *w = node_of(&ctx, a);
        ASSERT_TRUE(w != NULL);
        EXPECT_EQ((int)w->mask, (int)KL_EVENT_READ);
        rec_reset();
        ticks(&ctx, 3);
        EXPECT_EQ(r1.calls, 0);
        poke(b);
        ticks(&ctx, 2);
        EXPECT_GE(r1.calls, 1);
        EXPECT_TRUE(r1.ready_or & KL_EVENT_READ);
        rec_reset();
        ticks(&ctx, 4);
        EXPECT_FALSE(r1.ready_or & KL_EVENT_WRITE);               /* the re-arm kept READ */
    }

    kl_watcher_del(&ctx, a);
    ticks(&ctx, 1);
    kl_event_ctx_free(&ctx);
    kl_test_closesock(a); kl_test_closesock(b);
    fa_reset();
}

#if defined(KEEL_TEST_BACKEND_KQUEUE)
/* ── kqueue: a change list that fails part-way ─────────────────────────────────────────────────────
 * A kqueue descriptor supports EVFILT_READ (readable when its own queue has an event) but not
 * EVFILT_WRITE. An inner kqueue with a user event is made readable on demand. */
static int inner_kq(void) {
    int k = kqueue();
    struct kevent ev;
    EV_SET(&ev, 1, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, NULL);
    (void)kevent(k, &ev, 1, NULL, 0, NULL);
    return k;
}
static void kq_fire(int k) {
    struct kevent ev, out[4];
    struct timespec z = { 0, 0 };
    (void)kevent(k, NULL, 0, out, 4, &z);   /* consume, so it can become readable again */
    EV_SET(&ev, 1, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
    (void)kevent(k, &ev, 1, NULL, 0, NULL);
}

/* T4. READ|WRITE add on a kqueue descriptor: the read filter is accepted, the write filter refused.
 * The read filter is deleted again, so the watcher that next takes the freed node's storage receives
 * nothing when the kqueue descriptor becomes readable. Kills: a kevent without EV_RECEIPT and
 * rollback (the read filter stayed with the freed node's tag). */
UTEST(watcher_failure, kqueue_refused_add_rolls_back) {
    KlEventCtx ctx;
    ASSERT_EQ(ctx_open(&ctx, 0), 0);
    rec_reset();
    int k = inner_kq();
    ASSERT_GE(k, 0);
    KlSocketHandle c, d;
    ASSERT_EQ(pair(&c, &d), 0);

    EXPECT_EQ(kl_watcher_add(&ctx, k, KL_EVENT_READ | KL_EVENT_WRITE, cb, &r1), -1);
    void *refused_node = g_fa.last;
    EXPECT_TRUE(ctx.watchers == NULL);
    ASSERT_EQ(kl_watcher_add(&ctx, c, KL_EVENT_READ, cb, &r2), 0);
    EXPECT_TRUE(g_fa.last == refused_node);
    kq_fire(k);
    ticks(&ctx, 3);
    EXPECT_EQ(r1.calls, 0);
    EXPECT_EQ(r2.calls, 0);

    /* The rollback deleted exactly what it created: a READ watch of the kqueue descriptor works. */
    ASSERT_EQ(kl_watcher_add(&ctx, k, KL_EVENT_READ, cb, &r1), 0);
    kq_fire(k);
    ticks(&ctx, 3);
    EXPECT_GE(r1.calls, 1);
    EXPECT_EQ(r2.calls, 0);

    kl_watcher_del(&ctx, k);
    kl_watcher_del(&ctx, c);
    kl_event_ctx_free(&ctx);
    close(k); kl_test_closesock(c); kl_test_closesock(d);
    fa_reset();
}

/* T5. READ to WRITE (and to READ|WRITE) on a kqueue descriptor: refused, READ stays armed. Kills:
 * the single change list [READ disable, WRITE add] that disabled READ and then failed on WRITE,
 * leaving nothing armed. A mod that needs no new filter (READ to READ) now succeeds; it used to add a
 * disabled write filter and fail. */
UTEST(watcher_failure, kqueue_refused_mod_keeps_read) {
    KlEventCtx ctx;
    ASSERT_EQ(ctx_open(&ctx, 0), 0);
    rec_reset();
    int k = inner_kq();
    ASSERT_GE(k, 0);

    ASSERT_EQ(kl_watcher_add(&ctx, k, KL_EVENT_READ, cb, &r1), 0);
    kq_fire(k);
    ticks(&ctx, 2);
    EXPECT_GE(r1.calls, 1);

    EXPECT_EQ(kl_watcher_mod(&ctx, k, KL_EVENT_WRITE), -1);
    EXPECT_EQ((int)node_of(&ctx, k)->mask, (int)KL_EVENT_READ);
    rec_reset();
    kq_fire(k);
    ticks(&ctx, 2);
    EXPECT_GE(r1.calls, 1);
    EXPECT_TRUE(r1.ready_or & KL_EVENT_READ);

    EXPECT_EQ(kl_watcher_mod(&ctx, k, KL_EVENT_READ | KL_EVENT_WRITE), -1);
    rec_reset();
    kq_fire(k);
    ticks(&ctx, 2);
    EXPECT_GE(r1.calls, 1);

    EXPECT_EQ(kl_watcher_mod(&ctx, k, KL_EVENT_READ), 0);
    rec_reset();
    kq_fire(k);
    ticks(&ctx, 2);
    EXPECT_GE(r1.calls, 1);

    kl_watcher_del(&ctx, k);
    kl_event_ctx_free(&ctx);
    close(k);
    fa_reset();
}

/* T6. A refused mod keeps the hang-up mark. A hang-up registration reports only EV_EOF and swallows a
 * report for data; the refused HANGUP to WRITE change must not clear the mark (with READ still
 * registered, a cleared mark would report the kqueue descriptor's readability as READ to a watcher
 * that asked for hang-ups only). Kills: setting the mark before the kernel accepted the change. */
UTEST(watcher_failure, kqueue_refused_mod_keeps_the_hangup_mark) {
    KlEventCtx ctx;
    ASSERT_EQ(ctx_open(&ctx, 0), 0);
    rec_reset();
    int k = inner_kq();
    ASSERT_GE(k, 0);

    ASSERT_EQ(kl_watcher_add(&ctx, k, KL_EVENT_HANGUP, cb, &r1), 0);
    kq_fire(k);
    ticks(&ctx, 2);
    EXPECT_EQ(r1.calls, 0);                                       /* data alone: swallowed */

    EXPECT_EQ(kl_watcher_mod(&ctx, k, KL_EVENT_WRITE), -1);
    EXPECT_EQ((int)node_of(&ctx, k)->mask, (int)KL_EVENT_HANGUP);
    kq_fire(k);
    ticks(&ctx, 2);
    EXPECT_EQ(r1.calls, 0);                                       /* still a hang-up registration */

    kl_watcher_del(&ctx, k);
    kl_event_ctx_free(&ctx);
    close(k);
    fa_reset();
}
/* T10 (K1). A refused READ|WRITE add leaves nothing in the per-descriptor record either: a READ add
 * and then a READ mod of the same kqueue descriptor succeed and report. Kills: the record updated
 * before the kernel accepted the change (it would claim a write filter, and the mod would try to
 * disable a filter the descriptor does not have, and fail). */
UTEST(watcher_failure, kqueue_refused_add_leaves_the_record_unchanged) {
    KlEventCtx ctx;
    ASSERT_EQ(ctx_open(&ctx, 0), 0);
    rec_reset();
    int k = inner_kq();
    ASSERT_GE(k, 0);
    EXPECT_EQ(kl_watcher_add(&ctx, k, KL_EVENT_READ | KL_EVENT_WRITE, cb, &r1), -1);
    ASSERT_EQ(kl_watcher_add(&ctx, k, KL_EVENT_READ, cb, &r1), 0);
    EXPECT_EQ(kl_watcher_mod(&ctx, k, KL_EVENT_READ), 0);
    kq_fire(k);
    ticks(&ctx, 2);
    EXPECT_GE(r1.calls, 1);
    kl_watcher_del(&ctx, k);
    kl_event_ctx_free(&ctx);
    close(k);
    fa_reset();
}

/* T11 (K2). A mod from an empty interest that would create READ and WRITE, refused on WRITE, leaves
 * the registration empty: nothing reports, and a later READ mod creates READ and reports. Kills: a
 * single change list without receipts (READ enabled, then the refusal) and a mod that ignores the
 * receipts. */
UTEST(watcher_failure, kqueue_refused_mod_from_an_empty_interest) {
    KlEventCtx ctx;
    ASSERT_EQ(ctx_open(&ctx, 0), 0);
    rec_reset();
    int k = inner_kq();
    ASSERT_GE(k, 0);
    ASSERT_EQ(kl_watcher_add(&ctx, k, 0, cb, &r1), 0);
    EXPECT_EQ(kl_watcher_mod(&ctx, k, KL_EVENT_READ | KL_EVENT_WRITE), -1);
    kq_fire(k);
    ticks(&ctx, 2);
    EXPECT_EQ(r1.calls, 0);
    EXPECT_EQ(kl_watcher_mod(&ctx, k, KL_EVENT_READ), 0);
    kq_fire(k);
    ticks(&ctx, 2);
    EXPECT_GE(r1.calls, 1);
    kl_watcher_del(&ctx, k);
    kl_event_ctx_free(&ctx);
    close(k);
    fa_reset();
}
#endif /* KEEL_TEST_BACKEND_KQUEUE */

UTEST_MAIN()
