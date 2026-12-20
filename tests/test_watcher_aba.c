/*
 * test_watcher_aba.c: deterministic regression for the watcher pointer-reuse ABA
 * (remedy: deferred node reclamation).
 *
 * The bug: kl_event_dispatch matches a watcher by POINTER IDENTITY against ctx->watchers. If a
 * watcher B is deleted DURING a drained batch and its freed node address is reused by a new watcher
 * C before B's already-captured stale event is dispatched, the pointer scan finds C at B's address
 * and MISDELIVERS B's event to C. Single-shot does not help (the stale event is B's one legitimate
 * completion).
 *
 * These tests force DETERMINISTIC same-address reuse via a fixture allocator (a LIFO free-list keyed
 * on sizeof(KlWatcher): a freed watcher node is handed back to the very next watcher allocation), and
 * drive all three internal dispatch loops:
 *   - readiness  (kl_event_ctx_run over a mock loop whose .wait returns a scripted [A, staleB] batch)
 *   - completion (kl_event_ctx_run → kl_internal_comp_run over a mock .drain returning [A, staleB] as
 *                 KL_COMP_WATCHER)
 *   - server     (a real kl_http_server_run: a pre-armed watcher runs a probe INSIDE the server's batch)
 * plus unit checks for nested brackets, unmatched end, overflow refusal, and depth-0 reclamation.
 *
 * Pre-fix behaviour (kl_watcher_del freeing immediately even inside a batch) fails these: the deleted
 * node's address is reused and the stale event is misdelivered. Post-fix (deferred reclamation) the
 * address is NOT reused mid-batch, so the stale event finds no live node and is dropped.
 */
#include "utest.h"
/* White-box: this ABA regression drives a fixture allocator keyed on sizeof(KlWatcher) to force
 * deterministic same-address node reuse, so it needs the substrate-private KlWatcher layout. */
#include "../src/event_ctx_internal.h"
#include <keel/keel.h>
#include <keel/event_ctx.h>
#include <keel/event.h>
#include "../src/completion.h"   /* KlCompletionOps, KlCompletionEvent, KL_COMP_WATCHER */
#include "../src/completion_io.h"     /* kl_internal_comp_post_connect: the deleted-watcher connect cases below */
#include "../src/watcher_internal.h"  /* kl_internal_watcher_add_detached: the connect's watcher */
#include "../src/event_builtin.h"     /* the compiled-in backend's ops, forwarded by the deleted-watcher recorder */
#include "../src/socket.h"            /* kl_sockdef_*: the listener and the connecting socket */
#include "../src/event_caps.h"        /* kl_internal_event_caps */
#include "net_compat.h"
#include <string.h>
#include <limits.h>
#include <stdlib.h>
#include "platform_thread.h"   /* Keel PAL threads: portable to MSVC */
#include "kl_atomic.h"         /* the seam, not GCC __atomic builtins */
#include <time.h>

/* ── fixture allocator: deterministic same-size reuse for KlWatcher nodes ───────────────────────── */
#define WSZ (sizeof(KlWatcher))
static struct FA {
    void *lifo[256]; int lifo_n;      /* freed WSZ blocks, LIFO (most-recent reused first) */
    void *handed[256]; int handed_n;  /* every WSZ block handed out, in order */
    void *last;                       /* most-recent WSZ block handed out */
    int   wsz_free_calls;             /* # of kl_free(size==WSZ) actually performed (not deferred) */
} g_fa;

static void *fa_malloc(void *ctx, size_t sz) {
    (void)ctx;
    if (sz == WSZ) {
        void *p = (g_fa.lifo_n > 0) ? g_fa.lifo[--g_fa.lifo_n] : malloc(sz);
        g_fa.last = p;
        if (g_fa.handed_n < 256) g_fa.handed[g_fa.handed_n++] = p;
        return p;
    }
    return malloc(sz);
}
static void *fa_realloc(void *ctx, void *p, size_t oldsz, size_t newsz) {
    (void)ctx; (void)oldsz; return realloc(p, newsz);
}
static void fa_free(void *ctx, void *p, size_t sz) {
    (void)ctx;
    if (!p) return;
    if (sz == WSZ) {                         /* keep for reuse (LIFO), do not return to libc yet */
        g_fa.wsz_free_calls++;
        if (g_fa.lifo_n < 256) { g_fa.lifo[g_fa.lifo_n++] = p; return; }
    }
    free(p);
}
static KlAllocator fa_alloc(void) {
    KlAllocator a; memset(&a, 0, sizeof(a));
    a.malloc = fa_malloc; a.realloc = fa_realloc; a.free = fa_free; a.ctx = NULL;
    return a;
}
static void fa_reset(void) {
    for (int i = 0; i < g_fa.lifo_n; i++) free(g_fa.lifo[i]);   /* drain reuse pool; no leak */
    memset(&g_fa, 0, sizeof(g_fa));
}
static void *tag(void *node) { return (void *)((uintptr_t)node | 1u); }

/* ── shared ABA actors: watcher A deletes B and adds C inside the batch; C must never be called ──── */
static KlEventCtx   *g_ctx;
static KlSocketHandle g_fdB, g_fdC;
static void         *g_Bnode, *g_Cnode;
static int           g_c_called;

static void c_cb(KlSocketHandle fd, KlEventMask r, void *ud) { (void)fd; (void)r; (void)ud; g_c_called++; }
static void a_cb(KlSocketHandle fd, KlEventMask r, void *ud) {
    (void)fd; (void)r; (void)ud;
    kl_watcher_del(g_ctx, g_fdB);                                  /* delete B mid-batch */
    kl_watcher_add(g_ctx, g_fdC, KL_EVENT_READ, c_cb, NULL);       /* add C (would reuse B pre-fix) */
    g_Cnode = g_fa.last;
}

/* ── mock readiness loop: .wait returns a scripted batch once ───────────────────────────────────── */
static int noop_init(KlEventLoop *l) { (void)l; return 0; }
static int noop_add(KlEventLoop *l, KlSocketHandle fd, KlEventMask m, void *u) { (void)l;(void)fd;(void)m;(void)u; return 0; }
static int noop_del(KlEventLoop *l, KlSocketHandle fd) { (void)l;(void)fd; return 0; }
static int noop_mod(KlEventLoop *l, KlSocketHandle fd, KlEventMask m, void *u) { (void)l;(void)fd;(void)m;(void)u; return 0; }
static void noop_close(KlEventLoop *l) { (void)l; }
static unsigned rdy_caps(const KlEventLoop *l) { (void)l; return KL_EVENT_CAP_READINESS | KL_EVENT_CAP_NATIVE_FD; }

static struct { KlEvent evs[8]; int n; int served; int calls; } g_wait;
static int rdy_wait(KlEventLoop *l, KlEvent *out, int max, int timeout) {
    (void)l; (void)timeout;
    g_wait.calls++;                       /* proves .wait was (not) reached; begin-before-acquire */
    if (g_wait.served) return 0;
    g_wait.served = 1;
    int n = g_wait.n < max ? g_wait.n : max;
    for (int i = 0; i < n; i++) out[i] = g_wait.evs[i];
    return n;
}
static const KlEventOps RDY_OPS = {
    .add = noop_add, .del = noop_del, .mod = noop_mod, .wait = rdy_wait, .close = noop_close, .caps = rdy_caps
};

/* ── mock completion loop: .completion->drain returns a scripted KL_COMP_WATCHER batch once ──────── */
static unsigned cmp_caps(const KlEventLoop *l) { (void)l; return KL_EVENT_CAP_COMPLETION; }
static struct { KlCompletionEvent evs[8]; int n; int served; int calls; } g_drain;
static int cmp_drain(struct KlEventCtx *ctx, KlCompletionEvent *out, int max, int timeout) {
    (void)ctx; (void)timeout;
    g_drain.calls++;                      /* proves .drain was (not) reached; begin-before-acquire */
    if (g_drain.served) return 0;
    g_drain.served = 1;
    int n = g_drain.n < max ? g_drain.n : max;
    for (int i = 0; i < n; i++) out[i] = g_drain.evs[i];
    return n;
}
static const KlCompletionOps CMP_COMP = { .drain = cmp_drain };
static const KlEventOps CMP_OPS = {
    .add = noop_add, .del = noop_del, .mod = noop_mod, .close = noop_close, .caps = cmp_caps, .completion = &CMP_COMP
};

/* ── readiness-loop ABA ─────────────────────────────────────────────────────────────────────────── */
UTEST(watcher_aba, readiness_loop_no_misdelivery) {
    fa_reset();
    KlAllocator a = fa_alloc();
    KlEventCtx ctx; memset(&ctx, 0, sizeof(ctx));
    ctx.loop.ops = &RDY_OPS; ctx.alloc = &a;
    g_ctx = &ctx; g_c_called = 0; g_Cnode = NULL;
    g_fdB = (KlSocketHandle)101; g_fdC = (KlSocketHandle)102;

    ASSERT_EQ(kl_watcher_add(&ctx, (KlSocketHandle)100, KL_EVENT_READ, a_cb, NULL), 0);
    void *Anode = g_fa.handed[0];
    ASSERT_EQ(kl_watcher_add(&ctx, g_fdB, KL_EVENT_READ, c_cb, NULL), 0);
    g_Bnode = g_fa.handed[1];

    g_wait.served = 0; g_wait.n = 2;
    g_wait.evs[0].udata = tag(Anode);   g_wait.evs[0].ready = KL_EVENT_READ;   /* A: dispatched first */
    g_wait.evs[1].udata = tag(g_Bnode); g_wait.evs[1].ready = KL_EVENT_READ;   /* stale B, later in batch */

    ASSERT_TRUE(kl_event_ctx_run(&ctx, 8, 0) >= 0);

    ASSERT_NE((uintptr_t)g_Cnode, (uintptr_t)g_Bnode);   /* C did NOT reuse B's address */
    ASSERT_EQ(g_c_called, 0);                            /* B's stale event was NOT misdelivered to C */

    kl_event_ctx_free(&ctx);
    fa_reset();
}

/* ── completion-loop ABA ────────────────────────────────────────────────────────────────────────── */
UTEST(watcher_aba, completion_loop_no_misdelivery) {
    fa_reset();
    KlAllocator a = fa_alloc();
    KlEventCtx ctx; memset(&ctx, 0, sizeof(ctx));
    ctx.loop.ops = &CMP_OPS; ctx.alloc = &a;
    g_ctx = &ctx; g_c_called = 0; g_Cnode = NULL;
    g_fdB = (KlSocketHandle)101; g_fdC = (KlSocketHandle)102;

    ASSERT_EQ(kl_watcher_add(&ctx, (KlSocketHandle)100, KL_EVENT_READ, a_cb, NULL), 0);
    void *Anode = g_fa.handed[0];
    ASSERT_EQ(kl_watcher_add(&ctx, g_fdB, KL_EVENT_READ, c_cb, NULL), 0);
    g_Bnode = g_fa.handed[1];

    g_drain.served = 0; g_drain.n = 2;
    memset(g_drain.evs, 0, sizeof(g_drain.evs));
    g_drain.evs[0].kind = KL_COMP_WATCHER; g_drain.evs[0].target = tag(Anode);   g_drain.evs[0].bytes = KL_EVENT_READ;
    g_drain.evs[1].kind = KL_COMP_WATCHER; g_drain.evs[1].target = tag(g_Bnode); g_drain.evs[1].bytes = KL_EVENT_READ;

    ASSERT_TRUE(kl_event_ctx_run(&ctx, 8, 0) >= 0);   /* delegates to kl_internal_comp_run (caps=COMPLETION) */

    ASSERT_NE((uintptr_t)g_Cnode, (uintptr_t)g_Bnode);
    ASSERT_EQ(g_c_called, 0);

    kl_event_ctx_free(&ctx);
    fa_reset();
}

/* ── nested brackets: reclaim only at the OUTERMOST close ───────────────────────────────────────── */
UTEST(watcher_aba, nested_reclaim_at_outermost) {
    fa_reset();
    KlAllocator a = fa_alloc();
    KlEventCtx ctx; memset(&ctx, 0, sizeof(ctx));
    ctx.loop.ops = &RDY_OPS; ctx.alloc = &a;
    ASSERT_EQ(kl_watcher_add(&ctx, (KlSocketHandle)200, KL_EVENT_READ, c_cb, NULL), 0);

    ASSERT_EQ(kl_event_ctx_dispatch_begin(&ctx), 0);   /* depth 1 */
    ASSERT_EQ(kl_event_ctx_dispatch_begin(&ctx), 0);   /* depth 2 */
    int before = g_fa.wsz_free_calls;
    kl_watcher_del(&ctx, (KlSocketHandle)200);          /* deferred (depth > 0) */
    ASSERT_EQ(g_fa.wsz_free_calls, before);             /* not yet freed */
    kl_event_ctx_dispatch_end(&ctx);                    /* depth 1; not outermost */
    ASSERT_EQ(g_fa.wsz_free_calls, before);             /* still deferred */
    kl_event_ctx_dispatch_end(&ctx);                    /* depth 0; reclaim now */
    ASSERT_EQ(g_fa.wsz_free_calls, before + 1);

    kl_event_ctx_free(&ctx);
    fa_reset();
}

/* ── depth-0 (unbatched) del frees immediately; the fast path is unchanged ─────────────────────── */
UTEST(watcher_aba, depth_zero_immediate_free) {
    fa_reset();
    KlAllocator a = fa_alloc();
    KlEventCtx ctx; memset(&ctx, 0, sizeof(ctx));
    ctx.loop.ops = &RDY_OPS; ctx.alloc = &a;
    ASSERT_EQ(kl_watcher_add(&ctx, (KlSocketHandle)201, KL_EVENT_READ, c_cb, NULL), 0);
    int before = g_fa.wsz_free_calls;
    kl_watcher_del(&ctx, (KlSocketHandle)201);          /* depth 0 → immediate free */
    ASSERT_EQ(g_fa.wsz_free_calls, before + 1);
    kl_event_ctx_free(&ctx);
    fa_reset();
}

/* ── unmatched end is a no-op (underflow guard) ─────────────────────────────────────────────────── */
UTEST(watcher_aba, unmatched_end_is_noop) {
    KlEventCtx ctx; memset(&ctx, 0, sizeof(ctx));
    kl_event_ctx_dispatch_end(&ctx);       /* depth already 0 */
    ASSERT_EQ(ctx.dispatch_depth, 0);      /* no underflow */
}

/* ── begin refuses to overflow, consuming no depth ──────────────────────────────────────────────── */
UTEST(watcher_aba, overflow_refusal) {
    KlEventCtx ctx; memset(&ctx, 0, sizeof(ctx));
    ctx.dispatch_depth = INT_MAX;
    ASSERT_EQ(kl_event_ctx_dispatch_begin(&ctx), -1);    /* refuses rather than overflowing */
    ASSERT_EQ(ctx.dispatch_depth, INT_MAX);              /* unchanged */
    ctx.dispatch_depth = 0;
}

/* An overflow refusal at the READINESS loop entry must acquire NOTHING: begin precedes the wait, so
 * .wait is never called and no scripted event is consumed. */
UTEST(watcher_aba, overflow_refusal_readiness_acquires_nothing) {
    KlAllocator a = kl_allocator_default();
    KlEventCtx ctx; memset(&ctx, 0, sizeof(ctx));
    ctx.loop.ops = &RDY_OPS; ctx.alloc = &a;
    ctx.dispatch_depth = INT_MAX;
    g_wait.served = 0; g_wait.calls = 0; g_wait.n = 1;
    g_wait.evs[0].udata = tag((void *)0x10); g_wait.evs[0].ready = KL_EVENT_READ;

    ASSERT_EQ(kl_event_ctx_run(&ctx, 8, 0), -1);   /* begin-before-acquire refuses */
    ASSERT_EQ(g_wait.calls, 0);                    /* .wait never reached */
    ASSERT_EQ(g_wait.served, 0);                   /* no event consumed */
    ctx.dispatch_depth = 0;
}

/* Same for the COMPLETION loop entry: begin precedes the drain, so .drain is never called. */
UTEST(watcher_aba, overflow_refusal_completion_acquires_nothing) {
    KlAllocator a = kl_allocator_default();
    KlEventCtx ctx; memset(&ctx, 0, sizeof(ctx));
    ctx.loop.ops = &CMP_OPS; ctx.alloc = &a;
    ctx.dispatch_depth = INT_MAX;
    g_drain.served = 0; g_drain.calls = 0; g_drain.n = 1;
    memset(g_drain.evs, 0, sizeof(g_drain.evs));
    g_drain.evs[0].kind = KL_COMP_WATCHER; g_drain.evs[0].target = tag((void *)0x10); g_drain.evs[0].bytes = KL_EVENT_READ;

    ASSERT_EQ(kl_event_ctx_run(&ctx, 8, 0), -1);   /* delegates to kl_internal_comp_run; begin precedes drain */
    ASSERT_EQ(g_drain.calls, 0);                   /* .drain never reached */
    ASSERT_EQ(g_drain.served, 0);                  /* no event consumed */
    ctx.dispatch_depth = 0;
}

/* ── server-loop ABA: the REAL kl_http_server_run loop receives a scripted [A, stale-B] readiness batch ─
 * A scripted readiness KlEventProvider is injected into KlHttpServer (cfg.event_provider). Its .wait
 * returns [tag(A), tag(stale-B)] once; the server dispatches them inside its own deferred-reclamation bracket, so A
 * deletes B + adds C, and B's already-captured stale event must NOT be misdelivered to C; the exact
 * ABA sequence, driven through the server loop (not a probe). */
static KlHttpServer      g_srv;
static int  g_srv_batch_dispatched;   /* ordering comes from kl_atomic_*, not volatile */

static int srv_wait(KlEventLoop *l, KlEvent *out, int max, int timeout) {
    (void)l; (void)timeout;
    if (!g_wait.served) {                       /* first tick: deliver the scripted batch */
        g_wait.served = 1;
        int n = g_wait.n < max ? g_wait.n : max;
        for (int i = 0; i < n; i++) out[i] = g_wait.evs[i];
        return n;
    }
    /* Second tick onward: the batch was fully dispatched last iteration. Signal + idle so
     * kl_http_server_stop (running=0) is observed at the loop top without a hot spin. */
    kl_atomic_store_int(&g_srv_batch_dispatched, 1);
    kl_test_sleep_ms(2);
    return 0;
}
static const KlEventOps SRV_RDY_OPS = {
    .init = noop_init, .add = noop_add, .del = noop_del, .mod = noop_mod,
    .wait = srv_wait, .close = noop_close, .caps = rdy_caps
};
static const KlEventProvider SRV_RDY_PROV = { &SRV_RDY_OPS, "aba-srv" };
static void srv_thread(void *arg) { (void)arg; kl_http_server_run(&g_srv); return; }

UTEST(watcher_aba, server_loop_no_misdelivery) {
    fa_reset();
    KlAllocator a = fa_alloc();
    KlHttpServerConfig cfg; memset(&cfg, 0, sizeof(cfg));
    cfg.port = 0; cfg.bind_addr = "127.0.0.1"; cfg.alloc = &a;
    cfg.event_provider = &SRV_RDY_PROV;        /* scripted readiness backend → deterministic batch */
    ASSERT_EQ(kl_http_server_init(&g_srv, &cfg), 0);

    g_ctx = &g_srv.ev; g_c_called = 0; g_Cnode = NULL;
    g_fdB = (KlSocketHandle)101; g_fdC = (KlSocketHandle)102;

    /* Add A and B to the server's ctx BEFORE the loop starts (thread-safe). */
    ASSERT_EQ(kl_watcher_add(&g_srv.ev, (KlSocketHandle)100, KL_EVENT_READ, a_cb, NULL), 0);
    void *Anode = g_fa.last;
    ASSERT_EQ(kl_watcher_add(&g_srv.ev, g_fdB, KL_EVENT_READ, c_cb, NULL), 0);
    g_Bnode = g_fa.last;

    g_wait.served = 0; g_wait.calls = 0; g_wait.n = 2;
    g_wait.evs[0].udata = tag(Anode);   g_wait.evs[0].ready = KL_EVENT_READ;   /* A first */
    g_wait.evs[1].udata = tag(g_Bnode); g_wait.evs[1].ready = KL_EVENT_READ;   /* stale B, same batch */
    g_srv_batch_dispatched = 0;

    KlPlatThread th;
    ASSERT_EQ(kl_internal_plat_thread_create(&th, srv_thread, NULL), 0);
    for (int i = 0; i < 1000 && !kl_atomic_load_int(&g_srv_batch_dispatched); i++) {
        kl_test_sleep_ms(2);
    }
    int dispatched = kl_atomic_load_int(&g_srv_batch_dispatched);
    kl_http_server_stop(&g_srv);
    kl_internal_plat_thread_join(&th);

    ASSERT_TRUE(dispatched);
    ASSERT_NE((uintptr_t)g_Cnode, (uintptr_t)g_Bnode);   /* C did not reuse B's address */
    ASSERT_EQ(g_c_called, 0);                            /* B's stale event NOT misdelivered to C */

    kl_http_server_free(&g_srv);
    fa_reset();
}

/* ── a connect posted on a deleted watcher: the substrate cancels it ──────────────────────────
 * A completion connect reports to the tagged watcher it was posted with. kl_watcher_del cancels a
 * connect still posted on the watcher's fd before it unlinks the watcher (no caller cancel), so the
 * connect can never report to a later watcher that takes the freed node's address. The loop here is
 * the compiled-in COMPLETION backend (pollcomp, io_uring, IOCP) behind a forwarding provider that
 * counts the cancels of the connect's fd and every KL_COMP_CONNECT the backend's drain surfaces; a
 * readiness build posts no connect and skips. The fixture allocator hands the freed node to the
 * next watcher, which watches another, quiet socket. */
static struct {
    KlSocketHandle fd;      /* the connecting socket */
    int cancels;            /* cancels of fd */
    int connects_drained;   /* KL_COMP_CONNECT events the backend's drain returned */
    int old_calls;          /* the connect's (deleted) watcher */
    int new_calls;          /* the watcher at the freed node's address */
} g_dw;

static KlEventOps      g_dw_ops;
static KlCompletionOps g_dw_comp;

static void dw_cancel(struct KlEventCtx *ctx, KlSocketHandle fd) {
    if (fd == g_dw.fd) g_dw.cancels++;
    kl_comp_ops_builtin()->cancel(ctx, fd);
}
static int dw_drain(struct KlEventCtx *ctx, KlCompletionEvent *out, int max, int timeout_ms) {
    int n = kl_comp_ops_builtin()->drain(ctx, out, max, timeout_ms);
    for (int i = 0; i < n; i++)
        if (out[i].kind == KL_COMP_CONNECT) g_dw.connects_drained++;
    return n;
}
static void dw_old_cb(KlSocketHandle fd, KlEventMask r, void *ud) { (void)fd; (void)r; (void)ud; g_dw.old_calls++; }
static void dw_new_cb(KlSocketHandle fd, KlEventMask r, void *ud) { (void)fd; (void)r; (void)ud; g_dw.new_calls++; }

/* 1: `ev` is up on the compiled-in completion backend behind the recorder; 0: a readiness backend
 * (nothing left initialised); -1: error. */
static int dw_ctx_init(KlEventCtx *ev, KlAllocator *a) {
    KlEventCtx probe;
    if (kl_event_ctx_init(&probe, a) != 0)
        return -1;
    int completion = (kl_internal_event_caps(&probe.loop) & KL_EVENT_CAP_COMPLETION) != 0;
    kl_event_ctx_free(&probe);
    if (!completion)
        return 0;
    memset(&g_dw, 0, sizeof(g_dw));
    g_dw.fd = KL_INVALID_SOCKET;
    g_dw_comp = *kl_comp_ops_builtin();
    g_dw_comp.cancel = dw_cancel;
    g_dw_comp.drain = dw_drain;
    memset(&g_dw_ops, 0, sizeof(g_dw_ops));
    g_dw_ops.init = kl_event_init_builtin;
    g_dw_ops.add = kl_event_add_builtin;
    g_dw_ops.mod = kl_event_mod_builtin;
    g_dw_ops.del = kl_event_del_builtin;
    g_dw_ops.wait = kl_event_wait_builtin;
    g_dw_ops.close = kl_event_close_builtin;
    g_dw_ops.caps = kl_event_caps_builtin;
    g_dw_ops.native_provider = kl_event_native_provider_builtin;
    g_dw_ops.completion = &g_dw_comp;
    static KlEventProvider prov;
    prov.ops = &g_dw_ops;
    prov.name = "dw-recorder";
    return kl_event_ctx_init_ex(ev, a, &prov) == 0 ? 1 : -1;
}

/* A loopback listener; *to is its address. */
static KlSocketHandle dw_listen(KlSockAddr *to) {
    static const uint8_t lo[4] = { 127, 0, 0, 1 };
    KlSockAddr any;
    KlSocketHandle l = kl_sockdef_socket(AF_INET, SOCK_STREAM, 0);
    if (!kl_handle_valid(l)) return l;
    kl_sockaddr_from_ipv4(&any, lo, 0);
    if (kl_sockdef_bind(l, &any) != 0 || kl_sockdef_listen(l, 8) != 0 ||
        kl_sockdef_get_local_addr(l, to) != 0) {
        kl_sockdef_close(l);
        return KL_INVALID_SOCKET;
    }
    return l;
}

static void dw_drive(KlEventCtx *ev, int ticks) {
    for (int i = 0; i < ticks; i++) {
        (void)kl_event_ctx_run(ev, 16, 5);
        kl_test_sleep_ms(2);
    }
}

/* Post, delete (no cancel by the caller, no tick between), re-add at the freed address,
 * drive: the connect reports nowhere and the backend surfaces no CONNECT for it. */
UTEST(watcher_aba, connect_posted_on_a_deleted_watcher_is_cancelled_by_the_delete) {
    fa_reset();
    KlAllocator a = fa_alloc();
    KlEventCtx ev;
    int r = dw_ctx_init(&ev, &a);
    if (r != 1) {
        fa_reset();
        ASSERT_EQ(0, r);
        UTEST_SKIP("a readiness backend posts no connect");
    }
    KlSockAddr to;
    KlSocketHandle lis = dw_listen(&to);
    ASSERT_TRUE(kl_handle_valid(lis));
    KlSocketHandle cs = kl_sockdef_socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_TRUE(kl_handle_valid(cs));
    ASSERT_EQ(0, kl_sockdef_set_nonblocking(cs));
    g_dw.fd = cs;

    void *tagp = kl_internal_watcher_add_detached(&ev, cs, dw_old_cb, NULL);
    ASSERT_TRUE(tagp != NULL);
    void *node = (void *)((uintptr_t)tagp & ~(uintptr_t)1);
    ASSERT_EQ(0, kl_internal_comp_post_connect(&ev, cs, &to, tagp));

    kl_watcher_del(&ev, cs);                 /* no kl_internal_comp_cancel here, and no tick before it */
    int cancels_by_del = g_dw.cancels;

    int sv[2];
    ASSERT_EQ(0, kl_test_socketpair(sv));    /* quiet: nothing is ever written to it */
    ASSERT_EQ(0, kl_watcher_add(&ev, (KlSocketHandle)sv[0], KL_EVENT_READ, dw_new_cb, NULL));
    void *new_node = g_fa.last;

    dw_drive(&ev, 40);                       /* a live connect to the listener settles well within */

    int old_calls = g_dw.old_calls, new_calls = g_dw.new_calls, drained = g_dw.connects_drained;
    kl_watcher_del(&ev, (KlSocketHandle)sv[0]);
    kl_test_closesock((KlSocketHandle)sv[0]);
    kl_test_closesock((KlSocketHandle)sv[1]);
    kl_sockdef_close(cs);
    kl_sockdef_close(lis);
    dw_drive(&ev, 3);
    kl_event_ctx_free(&ev);
    fa_reset();

    ASSERT_EQ((uintptr_t)node, (uintptr_t)new_node);   /* the new watcher took the freed node */
    EXPECT_EQ(1, cancels_by_del);   /* kl_watcher_del cancelled the posted connect, once */
    EXPECT_EQ(0, old_calls);        /* no CONNECT callback */
    EXPECT_EQ(0, new_calls);        /* no spurious readiness to the new watcher */
    EXPECT_EQ(0, drained);          /* the backend surfaced no CONNECT: it holds no connect op */
}

/* Control: the same connect, its watcher kept, reports exactly once through the same recorder, and
 * a delete after that report cancels nothing (so the case above observes the path it claims to). */
UTEST(watcher_aba, connect_posted_reports_once_and_its_later_delete_cancels_nothing) {
    fa_reset();
    KlAllocator a = fa_alloc();
    KlEventCtx ev;
    int r = dw_ctx_init(&ev, &a);
    if (r != 1) {
        fa_reset();
        ASSERT_EQ(0, r);
        UTEST_SKIP("a readiness backend posts no connect");
    }
    KlSockAddr to;
    KlSocketHandle lis = dw_listen(&to);
    ASSERT_TRUE(kl_handle_valid(lis));
    KlSocketHandle cs = kl_sockdef_socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_TRUE(kl_handle_valid(cs));
    ASSERT_EQ(0, kl_sockdef_set_nonblocking(cs));
    g_dw.fd = cs;

    void *tagp = kl_internal_watcher_add_detached(&ev, cs, dw_old_cb, NULL);
    ASSERT_TRUE(tagp != NULL);
    ASSERT_EQ(0, kl_internal_comp_post_connect(&ev, cs, &to, tagp));
    for (int i = 0; i < 200 && g_dw.old_calls == 0; i++)
        dw_drive(&ev, 1);
    int calls = g_dw.old_calls, drained = g_dw.connects_drained;
    kl_watcher_del(&ev, cs);
    int cancels = g_dw.cancels;
    kl_sockdef_close(cs);
    kl_sockdef_close(lis);
    dw_drive(&ev, 3);
    kl_event_ctx_free(&ev);
    fa_reset();

    ASSERT_EQ(1, calls);
    ASSERT_EQ(1, drained);
    ASSERT_EQ(0, cancels);
}

/* A refused post marks nothing: a connect the backend did not accept (here an unspecified address,
 * which pollcomp, io_uring and IOCP refuse) owes no completion, so the delete of its watcher cancels
 * nothing. */
UTEST(watcher_aba, refused_connect_post_leaves_nothing_for_the_delete_to_cancel) {
    fa_reset();
    KlAllocator a = fa_alloc();
    KlEventCtx ev;
    int r = dw_ctx_init(&ev, &a);
    if (r != 1) {
        fa_reset();
        ASSERT_EQ(0, r);
        UTEST_SKIP("a readiness backend posts no connect");
    }
    KlSocketHandle cs = kl_sockdef_socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_TRUE(kl_handle_valid(cs));
    ASSERT_EQ(0, kl_sockdef_set_nonblocking(cs));
    g_dw.fd = cs;

    void *tagp = kl_internal_watcher_add_detached(&ev, cs, dw_old_cb, NULL);
    ASSERT_TRUE(tagp != NULL);
    KlSockAddr none;
    memset(&none, 0, sizeof(none));   /* KL_AF_UNSPEC */
    int posted = kl_internal_comp_post_connect(&ev, cs, &none, tagp);
    kl_watcher_del(&ev, cs);
    int cancels = g_dw.cancels;
    dw_drive(&ev, 3);
    kl_sockdef_close(cs);
    kl_event_ctx_free(&ev);
    fa_reset();

    ASSERT_NE(0, posted);        /* refused */
    ASSERT_EQ(0, cancels);       /* the delete found no posted connect */
    ASSERT_EQ(0, g_dw.old_calls);
    ASSERT_EQ(0, g_dw.connects_drained);
}

UTEST_MAIN();
