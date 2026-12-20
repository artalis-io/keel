/*
 * raw_connect_cancel_test.c: a cancelled outbound connect on the lwIP-raw completion provider is
 * never reported.
 *
 * The provider's cancel (KlCompletionOps.cancel, reached through kl_internal_comp_cancel) must meet the
 * cancel requirement in src/completion.h: once it returns, no later drain surfaces a
 * KL_COMP_CONNECT for a connect posted on that handle, even when the result is already owed.
 * On this provider the result is owed as soon as lwIP has run the connect's callback on a tick
 * whose drain has not reported it yet: the connect succeeded (a live slot), or it was refused and
 * the slot is dead.
 *
 *   G1  owed success. Post a connect to a listener on the loopback netif, tick lwIP (no drain)
 *       until the slot is connected and its result owed, cancel, drive the loop: the connect's
 *       watcher is never called.
 *   G2  owed failure. As G1, to a port with no listener: the RST leaves the slot dead with a
 *       failure owed; cancel, drive: never called.
 *   G3  control. The same connect, not cancelled, is reported exactly once (so G1 and G2 observe
 *       the path they claim to).
 *   G4  a connect posted on a deleted watcher. Post a connect to the listener, delete its watcher
 *       at once (no cancel by the caller, no tick between), add a watcher on another socket that
 *       takes the freed node's address (a LIFO allocator for watcher nodes), drive the loop: no
 *       report to either watcher, and the provider surfaces no KL_COMP_CONNECT at all, because
 *       kl_watcher_del cancelled the posted connect itself. The context runs the lwIP-raw provider
 *       behind a forwarding provider that counts the cancels and the drained CONNECTs.
 *
 * Everything runs on this thread over a standalone KlEventCtx on the lwIP-raw provider (NO_SYS=1).
 * Must be ASan+UBSan+LSan-clean.
 *
 * SPDX-License-Identifier: MIT
 */
#include <keel/keel.h>
#include <keel/event_ctx.h>
#include <keel/allocator.h>
#include <keel/sockaddr.h>

#include "keel_lwip_raw.h"
#include "lwip_raw_glue.h"     /* kl_lwr_active_ctx, kl_lwr_lwip_tick, kl_lwr_tcp_*: the glue */
#include "completion_io.h"     /* kl_internal_comp_post_connect, kl_internal_comp_cancel: the completion seam */
#include "watcher_internal.h"  /* kl_internal_watcher_add_detached: the connect's watcher */
#include "completion.h"        /* KlCompletionOps: the forwarding provider */

#include <stdlib.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CC_LISTEN_PORT  7890
#define CC_REFUSED_PORT 7891    /* nothing listens: the SYN is answered by an RST */
#define CC_TICKS        64

static const uint8_t LO[4] = { 127, 0, 0, 1 };

static int g_fail;
#define CHECK(cond, ...)                                                                       \
    do {                                                                                       \
        if (!(cond)) { printf("FAIL "); printf(__VA_ARGS__); printf("\n"); g_fail++; }         \
        else         { printf("ok   "); printf(__VA_ARGS__); printf("\n"); }                  \
    } while (0)

static KlEventCtx g_ev;
static void *g_lwr;             /* the provider's glue ctx */

/* Watcher nodes come from a LIFO free list, so a freed node is the next watcher's; every other
 * size is plain malloc. The node's size is learned from the first watcher the test creates (the
 * only allocation kl_internal_watcher_add_detached makes), so the opaque layout is never needed. */
static struct { void *lifo[64]; int n; void *last; size_t wsz; int learn; } g_fa;
#define WSZ (g_fa.wsz)
static void *fa_malloc(void *c, size_t sz) {
    (void)c;
    if (g_fa.learn) { g_fa.wsz = sz; g_fa.learn = 0; }
    void *p = (WSZ && sz == WSZ && g_fa.n > 0) ? g_fa.lifo[--g_fa.n] : malloc(sz);
    if (WSZ && sz == WSZ) g_fa.last = p;
    return p;
}
static void *fa_realloc(void *c, void *p, size_t o, size_t n) { (void)c; (void)o; return realloc(p, n); }
static void fa_free(void *c, void *p, size_t sz) {
    (void)c;
    if (!p) return;
    if (WSZ && sz == WSZ && g_fa.n < 64) { g_fa.lifo[g_fa.n++] = p; return; }
    free(p);
}
static void fa_drain(void) { while (g_fa.n > 0) free(g_fa.lifo[--g_fa.n]); }

/* The forwarding provider: the lwIP-raw provider's ops, with cancel and drain counted. */
static KlEventOps      g_fwd_ops;
static KlCompletionOps g_fwd_comp;
static const KlCompletionOps *g_raw_comp;
static KlSocketHandle g_count_fd = KL_INVALID_SOCKET;
static int g_cancels;           /* cancels of g_count_fd */
static int g_connects_drained;  /* KL_COMP_CONNECT events the provider's drain returned */
static void fwd_cancel(struct KlEventCtx *ctx, KlSocketHandle fd) {
    if (fd == g_count_fd) g_cancels++;
    g_raw_comp->cancel(ctx, fd);
}
static int fwd_drain(struct KlEventCtx *ctx, KlCompletionEvent *out, int max, int timeout_ms) {
    int n = g_raw_comp->drain(ctx, out, max, timeout_ms);
    for (int i = 0; i < n; i++)
        if (out[i].kind == KL_COMP_CONNECT) g_connects_drained++;
    return n;
}

/* The connect's watcher: counts every report it receives and records the last mask. The report
 * re-arms it (the dispatch's re-arm records a WRITE watch on the slot), so it clears its interest:
 * any later report is then another connect report, never a writability relay. */
static int g_reports;
static KlEventMask g_last_mask;
static void connect_cb(KlSocketHandle fd, KlEventMask ready, void *ud) {
    (void)ud;
    g_reports++;
    g_last_mask = ready;
    (void)kl_watcher_mod(&g_ev, fd, 0);
}

/* Tick lwIP only: callbacks run and owe results, but nothing is drained. */
static void tick_only(int n) {
    for (int i = 0; i < n; i++) kl_lwr_lwip_tick(kl_lwr_ctx_loopif(g_lwr));
}
static void drive(int n) {
    for (int i = 0; i < n; i++) (void)kl_event_ctx_run(&g_ev, 16, 0);
}

/* Post a connect to `port` on a new client socket under a detached watcher. Returns the handle;
 * *tag_out is the watcher's tag, the udata the connect reports to. */
static KlSocketHandle post_connect(uint16_t port, void **tag_out) {
    void *h = kl_lwr_tcp_new();
    if (!h) return KL_INVALID_SOCKET;
    KlSocketHandle fd = (KlSocketHandle)h;
    void *tag = kl_internal_watcher_add_detached(&g_ev, fd, connect_cb, NULL);
    KlSockAddr to;
    if (!tag || kl_sockaddr_from_ipv4(&to, LO, port) != 0 ||
        kl_internal_comp_post_connect(&g_ev, fd, &to, tag) != 0) {
        if (tag) kl_watcher_del(&g_ev, fd);
        kl_lwr_tcp_close(g_lwr, h);
        return KL_INVALID_SOCKET;
    }
    *tag_out = tag;
    return fd;
}

static void release(KlSocketHandle fd) {
    kl_watcher_del(&g_ev, fd);
    kl_lwr_tcp_close(g_lwr, (void *)fd);
}

/* Tick lwIP (never draining) until the connect's result is owed. Refused: the RST left the slot
 * dead, so a recv is EOF. Connected: the slot relays writability, which needs the connection up;
 * the probe arms the relay under the connect's own tag (the udata the slot keeps) and disarms it
 * again, so the slot ends as it was, its connect result still owed. */
static int tick_until_owed(KlSocketHandle fd, void *tag, int refused) {
    for (int t = 0; t < CC_TICKS; t++) {
        tick_only(1);
        if (refused) {
            char b[1];
            int wb = 0;
            if (kl_lwr_client_recv(g_lwr, (void *)fd, b, sizeof b, &wb) == 0) return 1;
        } else {
            kl_lwr_client_watch(g_lwr, (void *)fd, KL_LWR_EV_WRITE, tag);
            int cursor = 0, hit = 0;
            void *w = NULL;
            unsigned m = 0;
            while (kl_lwr_next_client_ready(g_lwr, &cursor, &w, &m))
                if (w == tag && (m & KL_LWR_EV_WRITE)) hit = 1;
            kl_lwr_client_unwatch(g_lwr, (void *)fd);
            if (hit) return 1;
        }
    }
    return 0;
}

/* G4: see the file comment. */
static int g_old_calls, g_new_calls;
static void dw_old_cb(KlSocketHandle fd, KlEventMask r, void *ud) { (void)fd; (void)r; (void)ud; g_old_calls++; }
static void dw_new_cb(KlSocketHandle fd, KlEventMask r, void *ud) { (void)fd; (void)r; (void)ud; g_new_calls++; }
static void case_deleted_watcher(void) {
    const char *name = "G4 connect posted on a deleted watcher";
    printf("-- %s --\n", name);
    g_old_calls = g_new_calls = 0;
    void *h = kl_lwr_tcp_new();
    CHECK(h != NULL, "%s: socket", name);
    if (!h) return;
    KlSocketHandle fd = (KlSocketHandle)h;
    g_count_fd = fd;
    g_cancels = 0;
    g_connects_drained = 0;
    g_fa.learn = (WSZ == 0);   /* the first watcher of the test teaches the node size */
    void *tag = kl_internal_watcher_add_detached(&g_ev, fd, dw_old_cb, NULL);
    g_fa.learn = 0;
    if (tag) g_fa.last = (void *)((uintptr_t)tag & ~(uintptr_t)1);
    void *node = (void *)((uintptr_t)tag & ~(uintptr_t)1);
    KlSockAddr to;
    int posted = tag && kl_sockaddr_from_ipv4(&to, LO, CC_LISTEN_PORT) == 0 &&
                 kl_internal_comp_post_connect(&g_ev, fd, &to, tag) == 0;
    CHECK(posted, "%s: connect posted", name);

    kl_watcher_del(&g_ev, fd);                 /* no kl_internal_comp_cancel, no tick before it */
    int cancels_by_del = g_cancels;

    void *h2 = kl_lwr_tcp_new();               /* another socket, never connected: quiet */
    CHECK(h2 != NULL, "%s: second socket", name);
    int added = h2 && kl_watcher_add(&g_ev, (KlSocketHandle)h2, KL_EVENT_READ, dw_new_cb, NULL) == 0;
    CHECK(added && g_fa.last == node, "%s: the new watcher took the freed node", name);

    drive(32);                                 /* a live connect on the loopback netif settles in a few */
    CHECK(cancels_by_del == 1, "%s: kl_watcher_del cancelled the posted connect once (got %d)",
          name, cancels_by_del);
    CHECK(g_old_calls == 0, "%s: no CONNECT callback (got %d)", name, g_old_calls);
    CHECK(g_new_calls == 0, "%s: no spurious readiness to the new watcher (got %d)", name,
          g_new_calls);
    CHECK(g_connects_drained == 0, "%s: the provider surfaced no CONNECT (got %d)", name,
          g_connects_drained);

    if (added) kl_watcher_del(&g_ev, (KlSocketHandle)h2);
    if (h2) kl_lwr_tcp_close(g_lwr, h2);
    kl_lwr_tcp_close(g_lwr, h);
    g_count_fd = KL_INVALID_SOCKET;
    drive(4);
}

static void case_owed(const char *name, uint16_t port, int refused, int cancel) {
    printf("-- %s --\n", name);
    g_reports = 0;
    g_last_mask = 0;
    void *tag = NULL;
    KlSocketHandle fd = post_connect(port, &tag);
    CHECK(kl_handle_valid(fd), "%s: connect posted", name);
    if (!kl_handle_valid(fd)) return;
    CHECK(tick_until_owed(fd, tag, refused), "%s: the result is owed (%s), not yet drained", name,
          refused ? "refused, slot dead" : "connected");
    CHECK(g_reports == 0, "%s: nothing reported before the drain", name);
    if (cancel)
        kl_internal_comp_cancel(&g_ev, fd);
    drive(8);
    if (cancel) {
        CHECK(g_reports == 0, "%s: no KL_COMP_CONNECT after the cancel (got %d)", name, g_reports);
    } else {
        CHECK(g_reports == 1, "%s: reported exactly once (got %d)", name, g_reports);
        CHECK(g_last_mask == (refused ? 0 : KL_EVENT_WRITE), "%s: as %s (mask %d)", name,
              refused ? "failed" : "connected", (int)g_last_mask);
    }
    release(fd);
    drive(4);
}

int main(void) {
    KlAllocator alloc;
    memset(&alloc, 0, sizeof(alloc));
    alloc.malloc = fa_malloc;
    alloc.realloc = fa_realloc;
    alloc.free = fa_free;
    const KlEventProvider *raw = kl_event_provider_lwip_raw();
    g_fwd_ops = *raw->ops;
    g_raw_comp = raw->ops->completion;
    g_fwd_comp = *g_raw_comp;
    g_fwd_comp.cancel = fwd_cancel;
    g_fwd_comp.drain = fwd_drain;
    g_fwd_ops.completion = &g_fwd_comp;
    static KlEventProvider fwd;
    fwd.ops = &g_fwd_ops;
    fwd.name = "lwip-raw-counted";
    if (kl_event_ctx_init_ex(&g_ev, &alloc, &fwd) != 0) {
        printf("FAIL ctx init\n");
        return 1;
    }
    g_lwr = kl_lwr_active_ctx();
    void *ls = kl_lwr_tcp_new();
    void *lp = NULL;
    if (!g_lwr || !ls || kl_lwr_tcp_bind(ls, LO, CC_LISTEN_PORT) != 0 ||
        !(lp = kl_lwr_tcp_listen(g_lwr, ls))) {
        printf("FAIL listener\n");
        kl_event_ctx_free(&g_ev);
        return 1;
    }

    case_owed("G1 owed success, cancelled", CC_LISTEN_PORT, 0, 1);
    case_owed("G2 owed failure, cancelled", CC_REFUSED_PORT, 1, 1);
    case_owed("G3a control: owed success, not cancelled", CC_LISTEN_PORT, 0, 0);
    case_owed("G3b control: owed failure, not cancelled", CC_REFUSED_PORT, 1, 0);
    case_deleted_watcher();

    kl_lwr_tcp_close(g_lwr, lp);
    drive(4);
    kl_event_ctx_free(&g_ev);
    fa_drain();

    if (g_fail) { printf("raw_connect_cancel_test: %d FAILED\n", g_fail); return 1; }
    printf("raw_connect_cancel_test: ALL PASS\n");
    return 0;
}
