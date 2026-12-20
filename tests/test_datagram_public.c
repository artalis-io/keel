/*
 * test_datagram_public.c: the PUBLIC KlDatagram surface over a scripted completion mock.
 *
 * No live backend: a hand-built KlEventCtx whose loop advertises KL_EVENT_CAP_COMPLETION and whose
 * completion vtable is a scripted double records the posted send/recv ops (by their KlCompLife token)
 * and lets the test drive completions exactly as the real driver would: life->dispatch(target, ev).
 * This proves the public surface + ABI + ownership (init/reuse/free-refusal, fixed-slot send geometry,
 * copy-before-accept, recv delivery, strict pause/resume, confirmed-detachment close + terminal result)
 * with ZERO live-backend risk. Live-backend rows are exercised by the live suites.
 */

/* Match the POSIX provider's feature-test preamble (socket_dgram_posix.c) BEFORE any system header, so
 * the m2_posix_provider_caps_per_family test sees the SAME IP_PKTINFO/IPV6_* macro visibility the
 * provider compiled against, and can build the expected capability mask under the identical guards. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__APPLE__) && !defined(__APPLE_USE_RFC_3542)
#define __APPLE_USE_RFC_3542
#endif

#include "../vendor/utest.h"
#include "net_compat.h"
#include "platform_socket.h"   /* kl_internal_plat_socket_runtime_init: this harness calls socket() itself */

#if !defined(_WIN32)
#endif

#include <keel/datagram.h>
#include <keel/datagram_detail.h>
#include <keel/event_ctx.h>
#include <keel/allocator.h>
#include <keel/sockaddr.h>
#include <keel/error.h>

#include "../src/completion.h"      /* KlCompletionEvent + KL_COMP_DGRAM_* */
#include "../src/completion_life.h"   /* kl_internal_comp_life_dispatch/_target: drive completions like the driver */
#include "../src/socket.h"          /* KlSocketProvider / KlSocketOps: the close-ordering mock provider */
#include "../src/datagram_open.h"   /* kl_internal_datagram_teardown: synchronous owner-destruction (Option A) */
#if !defined(_MSC_VER)
#include <unistd.h>                 /* close() */
#endif   /* MSVC has no <unistd.h>; close replaced by kl_test_closesock */

#include <string.h>

/* ── scripted completion double ───────────────────────────────────────────────────────────────── */
typedef struct {
    /* last posted send op */
    struct KlCompLife *send_life;
    unsigned char       send_copy[2048];   /* COPY the payload at submit (copy-before-accept contract) */
    size_t              send_len;
    KlSockAddr          send_dest;
    int                 send_posted;        /* count of send posts */
    int                 send_fail;          /* 1 → next post_dgram_send returns -1 (took nothing) */
    int                 send_post_rc;       /* nonzero → post_dgram_send returns it (took nothing) */
    /* last posted recv op */
    struct KlCompLife *recv_life;
    void               *recv_buf;
    size_t              recv_cap;
    int                 recv_posted;
    /* retire scripting */
    KlDgramRetireResult retire_result;
    int                 cancels;
    /* fd↔loop registration (kl_event_add/del) + lifecycle ordering (monotonic seq) */
    int                 add_calls, del_calls, add_fail;
    int                 seq, add_seq, first_post_seq, del_seq, close_seq;
} MockComp;
static MockComp g_mc;

static int mc_post_send(struct KlEventCtx *ctx, const KlDgramSendOp *op) {
    (void)ctx;
    if (g_mc.send_fail) return -1;   /* transfer-only-on-success: caller releases its ref */
    if (g_mc.send_post_rc) return g_mc.send_post_rc;
    if (!g_mc.first_post_seq) g_mc.first_post_seq = ++g_mc.seq;
    g_mc.send_life = op->life;       /* the transferred ref rides the op */
    g_mc.send_len  = op->len < sizeof(g_mc.send_copy) ? op->len : sizeof(g_mc.send_copy);
    memcpy(g_mc.send_copy, op->data, g_mc.send_len);   /* copy-before-accept (provider contract) */
    if (op->dest) g_mc.send_dest = *op->dest;
    g_mc.send_posted++;
    return 0;
}
static int mc_post_recv(struct KlEventCtx *ctx, const KlDgramRecvOp *op) {
    (void)ctx;
    if (!g_mc.first_post_seq) g_mc.first_post_seq = ++g_mc.seq;
    g_mc.recv_life = op->life; g_mc.recv_buf = op->buf; g_mc.recv_cap = op->cap;
    g_mc.recv_posted++;
    return 0;
}
static int mc_cancel(struct KlEventCtx *ctx, struct KlCompLife *life, KlDgramOpKind kind) {
    (void)ctx; (void)life; (void)kind; g_mc.cancels++; return 0;
}
static KlDgramRetireResult mc_retire(struct KlEventCtx *ctx, struct KlCompLife *life,
                                     KlDgramOpKind kind, int *terr) {
    (void)ctx; (void)life; (void)kind; if (terr) *terr = 0; return g_mc.retire_result;
}
static const KlCompletionOps MC_COMP = {
    .post_dgram_send = mc_post_send, .post_dgram_recv = mc_post_recv,
    .cancel_dgram = mc_cancel, .retire_dgram = mc_retire,
};
static unsigned mc_caps(const KlEventLoop *loop) { (void)loop; return KL_EVENT_CAP_COMPLETION; }
/* The facade registers/deregisters the fd with the loop via the generic kl_event_add/del; the
 * mock records them + can force a registration failure. `add` records BEFORE any post; `del` before close. */
static int mc_add(KlEventLoop *loop, KlSocketHandle fd, KlEventMask mask, void *udata) {
    (void)loop; (void)fd; (void)mask; (void)udata;
    if (g_mc.add_fail) return -1;
    g_mc.add_calls++; g_mc.add_seq = ++g_mc.seq; return 0;
}
static int mc_del(KlEventLoop *loop, KlSocketHandle fd) {
    (void)loop; (void)fd; g_mc.del_calls++; g_mc.del_seq = ++g_mc.seq; return 0;
}
static const KlEventOps MC_EVOPS = { .caps = mc_caps, .completion = &MC_COMP, .add = mc_add, .del = mc_del };

/* A mock socket provider whose only job is to record the close ordering (del must precede close). It
 * actually closes the fd so no descriptor leaks. Completion mode never calls its dgram send/recv. */
static int mc_sock_close(void *pctx, KlSocketHandle fd) {
    (void)pctx; g_mc.close_seq = ++g_mc.seq; return kl_test_closesock((int)fd);
}
static const KlSocketOps MC_SOCK_OPS = { .close = mc_sock_close };
static const KlSocketProvider MC_SP = { .ops = &MC_SOCK_OPS };

/* Drive the pending SEND / RECV completion exactly as the real driver: life->dispatch(target, ev). */
static void drive_send(int ok) {
    struct KlCompLife *life = g_mc.send_life;
    KlCompletionEvent ev; memset(&ev, 0, sizeof(ev));
    ev.kind = KL_COMP_DGRAM_SEND; ev.ok = ok; ev.life = life;
    kl_internal_comp_life_dispatch(life)(kl_internal_comp_life_target(life), &ev);
}
/* A failed send the backend judged a refusal of that one datagram (ev.dropped). */
static void drive_send_dropped(void) {
    struct KlCompLife *life = g_mc.send_life;
    KlCompletionEvent ev; memset(&ev, 0, sizeof(ev));
    ev.kind = KL_COMP_DGRAM_SEND; ev.ok = 0; ev.dropped = 1; ev.life = life;
    kl_internal_comp_life_dispatch(life)(kl_internal_comp_life_target(life), &ev);
}
static void drive_recv(const void *data, size_t len, const KlSockAddr *peer, int truncated) {
    struct KlCompLife *life = g_mc.recv_life;
    if (g_mc.recv_buf && len) memcpy(g_mc.recv_buf, data, len <= g_mc.recv_cap ? len : g_mc.recv_cap);
    KlCompletionEvent ev; memset(&ev, 0, sizeof(ev));
    ev.kind = KL_COMP_DGRAM_RECV; ev.ok = 1; ev.bytes = len; ev.buf = g_mc.recv_buf;
    ev.truncated = truncated; ev.life = life;
    if (peer) ev.peer = *peer;
    kl_internal_comp_life_dispatch(life)(kl_internal_comp_life_target(life), &ev);
}
/* Drive a recv completion carrying a received-TOS byte, like a completion backend that parsed
 * the RX TOS cmsg into ev->tos. The facade's dispatch only trusts it when the socket's accepted_rx_caps
 * carry RX_TOS. */
static void drive_recv_tos(const void *data, size_t len, const KlSockAddr *peer, int tos) {
    struct KlCompLife *life = g_mc.recv_life;
    if (g_mc.recv_buf && len) memcpy(g_mc.recv_buf, data, len <= g_mc.recv_cap ? len : g_mc.recv_cap);
    KlCompletionEvent ev; memset(&ev, 0, sizeof(ev));
    ev.kind = KL_COMP_DGRAM_RECV; ev.ok = 1; ev.bytes = len; ev.buf = g_mc.recv_buf;
    ev.tos = tos; ev.life = life;
    if (peer) ev.peer = *peer;
    kl_internal_comp_life_dispatch(life)(kl_internal_comp_life_target(life), &ev);
}

/* The cancelled (terminal) completion of an outstanding recv op, as the driver would drain it after a
 * cancel at close. Retires the recv machine + releases the op's life ref so the close coordinator joins. */
static void drive_recv_cancelled(void) {
    struct KlCompLife *life = g_mc.recv_life;
    KlCompletionEvent ev; memset(&ev, 0, sizeof(ev));
    ev.kind = KL_COMP_DGRAM_RECV; ev.ok = 0; ev.life = life;
    kl_internal_comp_life_dispatch(life)(kl_internal_comp_life_target(life), &ev);
}

/* ── fixture ──────────────────────────────────────────────────────────────────────────────────── */
static KlEventCtx g_ctx;
static KlAllocator g_alloc;
static int mk_ctx(void) {   /* a completion-capable mock loop; sockets=NULL → kl_sockdef_close on teardown */
    memset(&g_ctx, 0, sizeof(g_ctx));
    g_alloc = kl_allocator_default();
    g_ctx.loop.ops = &MC_EVOPS;
    g_ctx.alloc = &g_alloc;
    return 0;
}
/* A real UDP descriptor handed to Keel as if by an embedder. This is the suite's FIRST native
 * socket call, and it is the harness making it, not Keel, so it states the PAL socket-runtime
 * invariant itself (src/platform_socket.h). It used to be satisfied for free by the load-time
 * Winsock constructor in socket_winsock.c, which no longer exists. */
static KlSocketHandle mk_fd(void) {
    if (kl_internal_plat_socket_runtime_init() != 0) return KL_INVALID_SOCKET;
    return (KlSocketHandle)socket(AF_INET, SOCK_DGRAM, 0);
}
static KlSockAddr addr4(int a, int b, int c, int d, int port) {
    uint8_t ip[4] = { (uint8_t)a, (uint8_t)b, (uint8_t)c, (uint8_t)d };
    KlSockAddr s; kl_sockaddr_from_ipv4(&s, ip, (uint16_t)port); return s;
}
static void mc_reset(void) { memset(&g_mc, 0, sizeof(g_mc)); g_mc.retire_result = KL_DGRAM_RETIRE_RETIRED; }

static KlDatagramConfig cfg_for(KlSocketHandle fd, size_t slots, size_t slot_cap) {
    KlDatagramConfig c; memset(&c, 0, sizeof(c));
    c.ctx = &g_ctx; c.alloc = &g_alloc; c.sockets = NULL; c.fd = fd;
    c.send_slots = slots; c.send_slot_cap = slot_cap; c.recv_cap = 2048; c.want_caps = 0;
    return c;
}

/* recv recorder */
static int   g_recv_calls; static unsigned char g_recv_buf[2048]; static size_t g_recv_len;
static unsigned g_recv_flags; static int g_recv_has_peer;
static void on_recv(void *ud, const void *data, size_t len, const KlSockAddr *peer,
                    const KlSockAddr *local, unsigned flags) {
    (void)ud; (void)local;
    g_recv_calls++; g_recv_len = len; g_recv_flags = flags; g_recv_has_peer = (peer != NULL);
    if (len) memcpy(g_recv_buf, data, len <= sizeof(g_recv_buf) ? len : sizeof(g_recv_buf));
}
/* recv-tos recorder: reads kl_datagram_recv_tos DURING on_recv (its only valid window). */
static const KlDatagram *g_rt_dg; static int g_rt_tos;
static void on_recv_rt(void *ud, const void *data, size_t len, const KlSockAddr *peer,
                       const KlSockAddr *local, unsigned flags) {
    (void)ud; (void)data; (void)len; (void)peer; (void)local; (void)flags;
    g_recv_calls++; g_rt_tos = kl_datagram_recv_tos(g_rt_dg);
}
/* close recorder */
static int g_close_calls; static KlDatagramCloseResult g_close_result;
static void on_close(void *ud, KlDatagramCloseResult r) { (void)ud; g_close_calls++; g_close_result = r; }

UTEST(datagram_public, init_success_and_free_refusal) {
    mk_ctx(); mc_reset();
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlSocketHandle fd = mk_fd();
    KlDatagramConfig c = cfg_for(fd, 4, 1500);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    ASSERT_EQ((int)KL_DGRAM_CLOSE_OPEN, (int)kl_datagram_close_state(&dg));
    ASSERT_EQ((int)KL_DGRAM_CLOSE_NONE, (int)kl_datagram_close_result(&dg));   /* NONE until CLOSED */
    ASSERT_EQ(-1, kl_datagram_free(&dg));   /* refused before CLOSED */
    /* graceful close with no outstanding ops → DETACHED, then free succeeds */
    kl_datagram_on_close(&dg, on_close, NULL); g_close_calls = 0;
    ASSERT_EQ(0, kl_datagram_close_begin(&dg));
    ASSERT_EQ((int)KL_DGRAM_CLOSE_CLOSED, (int)kl_datagram_close_state(&dg));
    ASSERT_EQ(1, g_close_calls);
    ASSERT_EQ((int)KL_DGRAM_DETACHED, (int)kl_datagram_close_result(&dg));
    ASSERT_EQ(0, kl_datagram_free(&dg));
    /* reuse: the fully-detached (memset-zero) object re-inits */
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    ASSERT_EQ(0, kl_datagram_close_cancel(&dg));
    ASSERT_EQ(0, kl_datagram_free(&dg));
}

UTEST(datagram_public, init_failure_keeps_fd) {
    mk_ctx(); mc_reset();
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlSocketHandle fd = mk_fd();
    KlDatagramConfig c = cfg_for(fd, 0 /*bad*/, 1500);   /* send_slots 0 → core init fails */
    ASSERT_EQ(-1, kl_datagram_init(&dg, &c));
    ASSERT_NE((int)KL_ERR_NONE, (int)kl_datagram_last_error(&dg));   /* error set, fd NOT adopted */
    (void)kl_test_closesock((int)fd);   /* caller still owns the fd */
}

UTEST(datagram_public, send_fixed_slot_geometry_and_fifo) {
    mk_ctx(); mc_reset();
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_for(mk_fd(), 2 /*slots*/, 1500);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));

    KlSockAddr dA = addr4(10,0,0,1, 53), dB = addr4(10,0,0,2, 5353), dC = addr4(10,0,0,3, 1);
    KlDatagramMessage m1 = { .data = "AAAA", .len = 4, .peer = &dA, .tos = -1 };
    KlDatagramMessage m2 = { .data = "BB",   .len = 2, .peer = &dB, .tos = -1 };
    KlDatagramMessage m3 = { .data = "C",    .len = 1, .peer = &dC, .tos = -1 };

    ASSERT_EQ((int)KL_DATAGRAM_ACCEPTED, (int)kl_datagram_send(&dg, &m1));  /* submits (single-flight) */
    ASSERT_EQ(1, g_mc.send_posted);
    ASSERT_EQ((size_t)1, kl_datagram_send_inflight(&dg));
    ASSERT_EQ((int)KL_DATAGRAM_ACCEPTED, (int)kl_datagram_send(&dg, &m2));  /* queued behind (2 slots) */
    ASSERT_EQ(1, g_mc.send_posted);                                        /* still single-flight */
    ASSERT_EQ((size_t)2, kl_datagram_send_queued(&dg));
    /* count-based backpressure: both slots occupied → WOULD_BLOCK, nothing taken */
    ASSERT_EQ((int)KL_DATAGRAM_WOULD_BLOCK, (int)kl_datagram_send(&dg, &m3));
    ASSERT_EQ((size_t)2, kl_datagram_send_queued(&dg));

    drive_send(1);                              /* #1 retires → FIFO pumps #2 (dest B) */
    ASSERT_EQ(2, g_mc.send_posted);
    ASSERT_EQ(5353, (int)kl_sockaddr_port(&g_mc.send_dest));   /* B, not C; FIFO */
    drive_send(1);
    ASSERT_EQ((size_t)0, kl_datagram_send_queued(&dg));

    ASSERT_EQ(0, kl_datagram_close_cancel(&dg));
    ASSERT_EQ(0, kl_datagram_free(&dg));
}

/* ── kl_datagram_on_writable: the send full->non-full edge callback ─────────── */
static int g_wr_calls;
static void on_writable_rec(void *ud) { (void)ud; g_wr_calls++; }
static void drain_sends(KlDatagram *dg) {   /* complete every outstanding send so free() is permitted */
    while (kl_datagram_send_queued(dg) > 0) drive_send(1);
}

/* The callback fires exactly once when the send queue crosses full -> non-full, and the state
 * transition is observable: a send that was WOULD_BLOCK becomes ACCEPTED after the edge. */
UTEST(datagram_public, on_writable_edge_and_state_transition) {
    mk_ctx(); mc_reset();
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlSocketHandle fd = mk_fd();
    KlDatagramConfig c = cfg_for(fd, 2, 1500);   /* two send slots */
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    g_wr_calls = 0;
    kl_datagram_on_writable(&dg, on_writable_rec, NULL);

    KlSockAddr d = addr4(10,0,0,1, 53);
    KlDatagramMessage m = { .data = "X", .len = 1, .peer = &d, .tos = -1 };
    ASSERT_EQ((int)KL_DATAGRAM_ACCEPTED,    (int)kl_datagram_send(&dg, &m));   /* slot 1 */
    ASSERT_EQ((int)KL_DATAGRAM_ACCEPTED,    (int)kl_datagram_send(&dg, &m));   /* slot 2 -> full */
    ASSERT_EQ((int)KL_DATAGRAM_WOULD_BLOCK, (int)kl_datagram_send(&dg, &m));   /* full: not writable */
    ASSERT_EQ(0, g_wr_calls);                                                  /* no edge while filling */

    drive_send(1);                    /* one completion frees a slot: full -> non-full edge */
    ASSERT_EQ(1, g_wr_calls);         /* fired exactly once, on the edge */
    ASSERT_EQ((int)KL_DATAGRAM_ACCEPTED, (int)kl_datagram_send(&dg, &m));      /* now writable again */

    drain_sends(&dg);
    ASSERT_EQ(0, kl_datagram_close_cancel(&dg));
    ASSERT_EQ(0, kl_datagram_free(&dg));
}

/* A queue that never fills produces no spurious writable notification. */
UTEST(datagram_public, on_writable_no_spurious_when_never_full) {
    mk_ctx(); mc_reset();
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlSocketHandle fd = mk_fd();
    KlDatagramConfig c = cfg_for(fd, 2, 1500);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    g_wr_calls = 0;
    kl_datagram_on_writable(&dg, on_writable_rec, NULL);

    KlSockAddr d = addr4(10,0,0,1, 53);
    KlDatagramMessage m = { .data = "X", .len = 1, .peer = &d, .tos = -1 };
    ASSERT_EQ((int)KL_DATAGRAM_ACCEPTED, (int)kl_datagram_send(&dg, &m));      /* 1 of 2: never full */
    drive_send(1);                    /* drains to empty; queue was never full -> no edge */
    ASSERT_EQ(0, g_wr_calls);

    ASSERT_EQ(0, kl_datagram_close_cancel(&dg));
    ASSERT_EQ(0, kl_datagram_free(&dg));
}

/* A non-edge drain (already non-full) does not re-fire; a fresh full->non-full transition fires again. */
UTEST(datagram_public, on_writable_repeats_only_on_a_new_edge) {
    mk_ctx(); mc_reset();
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlSocketHandle fd = mk_fd();
    KlDatagramConfig c = cfg_for(fd, 2, 1500);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    g_wr_calls = 0;
    kl_datagram_on_writable(&dg, on_writable_rec, NULL);

    KlSockAddr d = addr4(10,0,0,1, 53);
    KlDatagramMessage m = { .data = "X", .len = 1, .peer = &d, .tos = -1 };
    kl_datagram_send(&dg, &m); kl_datagram_send(&dg, &m);   /* full */
    drive_send(1);                    /* edge #1 */
    ASSERT_EQ(1, g_wr_calls);
    drive_send(1);                    /* drains the pumped one; already non-full -> NO new edge */
    ASSERT_EQ(1, g_wr_calls);

    kl_datagram_send(&dg, &m); kl_datagram_send(&dg, &m);   /* full again */
    drive_send(1);                    /* a distinct full->non-full transition -> edge #2 */
    ASSERT_EQ(2, g_wr_calls);

    drain_sends(&dg);
    ASSERT_EQ(0, kl_datagram_close_cancel(&dg));
    ASSERT_EQ(0, kl_datagram_free(&dg));
}

UTEST(datagram_public, copy_before_accept_facade) {
    mk_ctx(); mc_reset();
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_for(mk_fd(), 2, 1500);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    char buf[4] = { 'A','A','A','A' };
    KlSockAddr d = addr4(10,0,0,1, 53);
    KlDatagramMessage m = { .data = buf, .len = 4, .peer = &d, .tos = -1 };
    ASSERT_EQ((int)KL_DATAGRAM_ACCEPTED, (int)kl_datagram_send(&dg, &m));
    memcpy(buf, "BBBB", 4);          /* mutate the CALLER buffer right after ACCEPTED */
    drive_send(1);
    ASSERT_EQ((size_t)4, g_mc.send_len);
    ASSERT_EQ(0, memcmp(g_mc.send_copy, "AAAA", 4));   /* transmitted bytes are the ORIGINAL (facade copied) */
    ASSERT_EQ(0, kl_datagram_close_cancel(&dg));
    ASSERT_EQ(0, kl_datagram_free(&dg));
}

UTEST(datagram_public, recv_deliver_and_truncated) {
    mk_ctx(); mc_reset();
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_for(mk_fd(), 2, 1500);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    g_recv_calls = 0;
    ASSERT_EQ(0, kl_datagram_recv_start(&dg, on_recv, NULL));
    ASSERT_EQ(1, g_mc.recv_posted);   /* the machine armed a completion recv */
    KlSockAddr peer = addr4(192,168,0,9, 40000);
    drive_recv("hello", 5, &peer, 0);
    ASSERT_EQ(1, g_recv_calls);
    ASSERT_EQ((size_t)5, g_recv_len);
    ASSERT_TRUE(g_recv_has_peer);
    ASSERT_EQ(0, memcmp(g_recv_buf, "hello", 5));
    ASSERT_EQ(2, g_mc.recv_posted);   /* re-armed after delivery */
    /* a truncated datagram delivers once with the flag + bumps the counter */
    drive_recv("toolong", 7, &peer, 1);
    ASSERT_EQ(2, g_recv_calls);
    ASSERT_TRUE((g_recv_flags & KL_DGRAM_TRUNCATED) != 0);
    ASSERT_EQ((uint64_t)1, kl_datagram_truncated(&dg));
    ASSERT_EQ(0, kl_datagram_close_cancel(&dg));
    drive_recv_cancelled();   /* the cancelled recv op's terminal completion → close joins CLOSED */
    ASSERT_EQ((int)KL_DGRAM_CLOSE_CLOSED, (int)kl_datagram_close_state(&dg));
    ASSERT_EQ(0, kl_datagram_free(&dg));
}

UTEST(datagram_public, pause_holds_one_then_resume_delivers) {
    mk_ctx(); mc_reset();
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_for(mk_fd(), 2, 1500);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    g_recv_calls = 0;
    ASSERT_EQ(0, kl_datagram_recv_start(&dg, on_recv, NULL));
    kl_datagram_pause(&dg);
    KlSockAddr peer = addr4(192,168,0,9, 40000);
    drive_recv("held", 4, &peer, 0);       /* a posted recv completes while paused → HELD, not delivered */
    ASSERT_EQ(0, g_recv_calls);
    ASSERT_EQ(0, kl_datagram_resume(&dg));  /* resume delivers the held datagram exactly once */
    ASSERT_EQ(1, g_recv_calls);
    ASSERT_EQ(0, memcmp(g_recv_buf, "held", 4));
    ASSERT_EQ(0, kl_datagram_close_cancel(&dg));
    drive_recv_cancelled();
    ASSERT_EQ(0, kl_datagram_free(&dg));
}

/* A completion transport registers its fd with the loop (kl_event_add) before posting. A
 * registration FAILURE must fail init cleanly: nothing adopted, posted, or closed; the caller keeps
 * the fd. (The generic fd↔loop lifecycle; inert on io_uring/pollcomp, CreateIoCompletionPort on IOCP.) */
UTEST(datagram_public, registration_failure_keeps_fd) {
    mk_ctx(); mc_reset();
    g_mc.add_fail = 1;   /* the loop refuses to register the fd */
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlSocketHandle fd = mk_fd();
    KlDatagramConfig c = cfg_for(fd, 4, 1500);
    ASSERT_EQ(-1, kl_datagram_init(&dg, &c));
    ASSERT_EQ((int)KL_ERR_EVENT_ADD, (int)kl_datagram_last_error(&dg));
    ASSERT_EQ(0, g_mc.add_calls);     /* add returned -1, recorded nothing */
    ASSERT_EQ(0, g_mc.recv_posted);   /* nothing posted (init never reached the core) */
    ASSERT_EQ(0, g_mc.send_posted);
    ASSERT_EQ(0, g_mc.close_seq);      /* fd NOT closed; the caller retains it */
    (void)kl_test_closesock((int)fd);
}

/* Lifecycle ordering: register BEFORE the first post; on close, deregister BEFORE the socket close
 * (retire → kl_event_del → close, exactly once). Uses the mock socket provider to observe the close. */
UTEST(datagram_public, registration_ordering) {
    mk_ctx(); mc_reset();
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_for(mk_fd(), 4, 1500);
    c.sockets = &MC_SP;   /* observe the close ordering */
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    ASSERT_EQ(1, g_mc.add_calls);     /* registered exactly once at init */
    ASSERT_EQ(0, g_mc.recv_posted);   /* ...before any post */
    kl_datagram_on_close(&dg, on_close, NULL); g_close_calls = 0;
    ASSERT_EQ(0, kl_datagram_recv_start(&dg, on_recv, NULL));
    ASSERT_TRUE(g_mc.add_seq > 0 && g_mc.first_post_seq > 0);
    ASSERT_TRUE(g_mc.add_seq < g_mc.first_post_seq);   /* register BEFORE posting */
    ASSERT_EQ(0, kl_datagram_close_begin(&dg));
    drive_recv_cancelled();
    ASSERT_EQ((int)KL_DGRAM_CLOSE_CLOSED, (int)kl_datagram_close_state(&dg));
    ASSERT_EQ((int)KL_DGRAM_DETACHED, (int)kl_datagram_close_result(&dg));
    ASSERT_EQ(1, g_mc.del_calls);     /* deregistered exactly once */
    ASSERT_TRUE(g_mc.del_seq > 0 && g_mc.close_seq > 0);
    ASSERT_TRUE(g_mc.del_seq < g_mc.close_seq);   /* deregister BEFORE the socket close */
    ASSERT_EQ(0, kl_datagram_free(&dg));
}

/* A failing allocator: forwards to the default, but the Nth malloc returns NULL: to force an
 * allocation failure DURING core preparation, BEFORE the pre-adoption registration hook. */
static KlAllocator g_dfl; static int g_fail_at, g_alloc_n;
static void *fa_malloc(void *ctx, size_t size) {
    (void)ctx; if (++g_alloc_n == g_fail_at) return NULL; return g_dfl.malloc(g_dfl.ctx, size);
}
static void *fa_realloc(void *ctx, void *p, size_t o, size_t n) { (void)ctx; return g_dfl.realloc(g_dfl.ctx, p, o, n); }
static void  fa_free(void *ctx, void *p, size_t s) { (void)ctx; g_dfl.free(g_dfl.ctx, p, s); }
static KlAllocator failing_alloc(int fail_at) {
    g_dfl = kl_allocator_default(); g_fail_at = fail_at; g_alloc_n = 0;
    KlAllocator a = { fa_malloc, fa_realloc, fa_free, NULL }; return a;
}

/* An allocation failure DURING core preparation must leave the fd UN-registered: proving
 * registration is gated behind successful prep (the pre-adoption hook), not rolled back by kl_event_del
 * (which on IOCP is a no-op and cannot detach an ordinary socket from its port). The failing allocator
 * fails the first core-internal allocation (#2: the facade's KlDgramCore struct is #1), which is before
 * the registration hook; so kl_event_add must NEVER be called and the caller keeps a clean fd. */
UTEST(datagram_public, alloc_failure_during_prep_leaves_fd_unregistered) {
    mk_ctx(); mc_reset();
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlSocketHandle fd = mk_fd();
    KlAllocator fa = failing_alloc(2);
    KlDatagramConfig c = cfg_for(fd, 4, 1500);
    c.alloc = &fa;   /* the core allocates through this; the ctx keeps its own allocator */
    ASSERT_EQ(-1, kl_datagram_init(&dg, &c));
    ASSERT_EQ(0, g_mc.add_calls);   /* registration NEVER ran; prep failed first → fd NOT associated */
    ASSERT_EQ(0, g_mc.del_calls);   /* and no del-as-rollback was relied upon */
    ASSERT_NE((int)KL_ERR_NONE, (int)kl_datagram_last_error(&dg));
    (void)kl_test_closesock((int)fd);           /* the caller keeps a clean, un-associated fd */
}

/* Terminal QUARANTINE classification (the fail-closed leak of the life-owned inbound storage) is proven
 * at the core/backend layer where the arena teardown keeps it LSan-clean; test_dgram_core and
 * the EFI host-mock (retire_dgram override). The public test stays on the clean DETACHED paths so
 * it is leak-free under container ASan/UBSan/LSan. */

/* ── Option A: synchronous owner-destruction teardown (kl_internal_datagram_teardown) ──────────────────────
 *
 * kl_internal_datagram_teardown abandons any in-flight op and reclaims the object IMMEDIATELY (no loop pump),
 * for a consumer bound to a synchronous free contract (the DNS resolver). These drive the scripted
 * completion mock exactly like the real driver: the op's late terminal completion is delivered AFTER the
 * teardown; it must dispatch against the now-dead token (NULL owner), drop, and release the op's ref so
 * the life-owned rx storage is reclaimed; all UAF/leak-clean (ASan/UBSan; LSan on Linux). Silent: no
 * on_close callback fires and no public terminal is reported (§4a). See
 * docs/archive/designs/datagram_sync_teardown_design.md. */

UTEST(datagram_public, teardown_recv_only_then_late_terminal) {
    mk_ctx(); mc_reset();
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_for(mk_fd(), 2, 1500);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    kl_datagram_on_close(&dg, on_close, NULL); g_close_calls = 0;
    ASSERT_EQ(0, kl_datagram_recv_start(&dg, on_recv, NULL));   /* posts a recv (holds a token ref) */

    ASSERT_EQ(0, kl_internal_datagram_teardown(&dg, NULL, NULL));                    /* synchronous abandon + free */
    ASSERT_EQ(0, g_close_calls);                               /* SILENT: no on_close fired (§4a) */
    ASSERT_EQ((int)KL_DGRAM_CLOSE_CLOSED, (int)kl_datagram_close_state(&dg));  /* handle memset → CLOSED */

    /* the posted recv's cancel terminal drains LATER → dead token → drop + release ref → rx freed */
    drive_recv_cancelled();
}

UTEST(datagram_public, teardown_send_inflight_then_late_terminal) {
    mk_ctx(); mc_reset();
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_for(mk_fd(), 2, 1500);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    KlSockAddr peer = addr4(10, 0, 0, 1, 53);
    KlDatagramMessage m = { .data = "query", .len = 5, .peer = &peer, .local = NULL, .tos = -1, .flags = 0 };
    ASSERT_EQ((int)KL_DATAGRAM_ACCEPTED, (int)kl_datagram_send(&dg, &m));   /* send in-flight (holds a ref) */
    ASSERT_EQ(1, g_mc.send_posted);

    ASSERT_EQ(0, kl_internal_datagram_teardown(&dg, NULL, NULL));   /* abandons the in-flight send + frees the ring (the 64B case) */

    drive_send(1);   /* the send's late completion → dead token → drop (no send_on_complete) + release ref */
}

UTEST(datagram_public, teardown_recv_and_send_simultaneous) {
    mk_ctx(); mc_reset();
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_for(mk_fd(), 2, 1500);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    ASSERT_EQ(0, kl_datagram_recv_start(&dg, on_recv, NULL));
    KlSockAddr peer = addr4(10, 0, 0, 1, 53);
    KlDatagramMessage m = { .data = "q", .len = 1, .peer = &peer, .local = NULL, .tos = -1, .flags = 0 };
    ASSERT_EQ((int)KL_DATAGRAM_ACCEPTED, (int)kl_datagram_send(&dg, &m));

    ASSERT_EQ(0, kl_internal_datagram_teardown(&dg, NULL, NULL));   /* both a recv AND a send in-flight at destroy */

    drive_send(1);            /* late send terminal drops */
    drive_recv_cancelled();   /* late recv terminal drops → last ref → rx storage reclaimed */
}

UTEST(datagram_public, teardown_is_silent_no_callback) {
    mk_ctx(); mc_reset();
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_for(mk_fd(), 2, 1500);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    kl_datagram_on_close(&dg, on_close, NULL); g_close_calls = 0;
    ASSERT_EQ(0, kl_datagram_recv_start(&dg, on_recv, NULL));

    ASSERT_EQ(0, kl_internal_datagram_teardown(&dg, NULL, NULL));
    ASSERT_EQ(0, g_close_calls);   /* the user close callback must NEVER fire during owner-destruction */
    drive_recv_cancelled();
    ASSERT_EQ(0, g_close_calls);   /* nor when the late terminal drains */
}

UTEST(datagram_public, teardown_then_reuse_late_terminal_drops) {
    mk_ctx(); mc_reset();
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_for(mk_fd(), 2, 1500);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    ASSERT_EQ(0, kl_datagram_recv_start(&dg, on_recv, NULL));
    struct KlCompLife *old_recv_life = g_mc.recv_life;   /* the FIRST datagram's recv op */

    ASSERT_EQ(0, kl_internal_datagram_teardown(&dg, NULL, NULL));

    /* Re-init a NEW datagram on the same ctx (the handle was memset → reusable). */
    KlDatagramConfig c2 = cfg_for(mk_fd(), 2, 1500);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c2));
    ASSERT_EQ(0, kl_datagram_recv_start(&dg, on_recv, NULL));

    /* The OLD op's late terminal drains now; it must drop against its own dead token and NOT touch the
     * new object. Drive it explicitly by the OLD life (not g_mc.recv_life, which is now the new op's). */
    {
        KlCompletionEvent ev; memset(&ev, 0, sizeof(ev));
        ev.kind = KL_COMP_DGRAM_RECV; ev.ok = 0; ev.life = old_recv_life;
        kl_internal_comp_life_dispatch(old_recv_life)(kl_internal_comp_life_target(old_recv_life), &ev);
    }

    /* Tear the new one down cleanly too. */
    ASSERT_EQ(0, kl_internal_datagram_teardown(&dg, NULL, NULL));
    drive_recv_cancelled();   /* the new op's late terminal (g_mc.recv_life is the new one) */
}

/* ── Option A §4a: reentrancy (teardown from within a delivery frame) + idempotence ───────────────
 *
 * When kl_internal_datagram_teardown is invoked from on_recv / on_writable / on_drain, the datagram's own machine
 * frame is still unwinding (close.busy > 0). The teardown must DEFER the silent terminal + reclamation to
 * the outermost frame leave (still within the same top-level dispatch) so recv_leave/send_leave never run
 * against freed state, the owner reclaim fires exactly once, and there is no UAF (ASan/UBSan; LSan). */
static int g_owner_reclaimed;
static int g_reclaimed_in_frame;   /* snapshot of g_owner_reclaimed taken just after the in-frame teardown */
static void owner_reclaim_cb(void *ctx) { (void)ctx; g_owner_reclaimed++; }

static void on_recv_teardown(void *ud, const void *data, size_t len, const KlSockAddr *peer,
                             const KlSockAddr *local, unsigned flags) {
    (void)data; (void)len; (void)peer; (void)local; (void)flags;
    g_recv_calls++;
    /* Tear down from WITHIN delivery (busy > 0). Must defer: the reclaim runs at the outermost leave. */
    kl_internal_datagram_teardown((KlDatagram *)ud, owner_reclaim_cb, NULL);
    g_reclaimed_in_frame = g_owner_reclaimed;   /* must still be 0 here (deferred), asserted in the body */
}

UTEST(datagram_public, teardown_from_within_on_recv_defers) {
    mk_ctx(); mc_reset();
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_for(mk_fd(), 2, 1500);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    g_recv_calls = 0; g_owner_reclaimed = 0; g_reclaimed_in_frame = -1;
    ASSERT_EQ(0, kl_datagram_recv_start(&dg, on_recv_teardown, &dg));
    KlSockAddr peer = addr4(1, 2, 3, 4, 53);
    drive_recv("x", 1, &peer, 0);   /* deliver → on_recv → teardown (deferred to recv_leave) */
    ASSERT_EQ(1, g_recv_calls);
    ASSERT_EQ(0, g_reclaimed_in_frame);   /* deferred: NOT reclaimed while the delivery frame was active */
    ASSERT_EQ(1, g_owner_reclaimed);      /* reclaim ran exactly once, at the outermost leave */
}

/* Same, from the SEND side: teardown from within on_drain (fired on the non-empty→empty edge, inside the
 * send op's busy frame). The reclaim, which frees the SEND machine, must defer to send_leave. */
static void on_drain_teardown(void *ud) {
    kl_internal_datagram_teardown((KlDatagram *)ud, owner_reclaim_cb, NULL);
    g_reclaimed_in_frame = g_owner_reclaimed;   /* deferred → still 0 here */
}
UTEST(datagram_public, teardown_from_within_on_drain_defers) {
    mk_ctx(); mc_reset();
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_for(mk_fd(), 2, 1500);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    g_owner_reclaimed = 0; g_reclaimed_in_frame = -1;
    kl_datagram_on_drain(&dg, on_drain_teardown, &dg);
    KlSockAddr peer = addr4(1, 2, 3, 4, 53);
    KlDatagramMessage m = { .data = "q", .len = 1, .peer = &peer, .local = NULL, .tos = -1, .flags = 0 };
    ASSERT_EQ((int)KL_DATAGRAM_ACCEPTED, (int)kl_datagram_send(&dg, &m));
    drive_send(1);   /* retire the send → queue non-empty→empty → on_drain → teardown (deferred) */
    ASSERT_EQ(0, g_reclaimed_in_frame);   /* deferred while the send frame was active */
    ASSERT_EQ(1, g_owner_reclaimed);      /* reclaim ran once, at send_leave */
}

/* §4b deferred-window idempotence: a SECOND teardown while the first is still deferred (inside the same
 * active frame), the shape a nested cancellation callback would take, must NOT replace the first
 * request's owner reclaim (nor NULL it out and leak the owner). The ORIGINAL owner runs exactly once. */
static int g_owner_a, g_owner_b;
static void owner_a(void *c) { (void)c; g_owner_a++; }
static void owner_b(void *c) { (void)c; g_owner_b++; }
static void on_recv_teardown_twice(void *ud, const void *data, size_t len, const KlSockAddr *peer,
                                   const KlSockAddr *local, unsigned flags) {
    (void)data; (void)len; (void)peer; (void)local; (void)flags;
    KlDatagram *dg = ud;
    kl_internal_datagram_teardown(dg, owner_a, NULL);   /* first request → owner_a (deferred) */
    kl_internal_datagram_teardown(dg, owner_b, NULL);   /* second, deferred window: must be a no-op, keep owner_a */
    kl_internal_datagram_teardown(dg, NULL, NULL);      /* third with NULL owner: must NOT null the armed reclaim */
    g_reclaimed_in_frame = g_owner_a + g_owner_b;   /* both still 0; deferred */
}
UTEST(datagram_public, teardown_twice_in_frame_keeps_first_owner) {
    mk_ctx(); mc_reset();
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_for(mk_fd(), 2, 1500);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    g_owner_a = 0; g_owner_b = 0; g_reclaimed_in_frame = -1;
    ASSERT_EQ(0, kl_datagram_recv_start(&dg, on_recv_teardown_twice, &dg));
    KlSockAddr peer = addr4(1, 2, 3, 4, 53);
    drive_recv("x", 1, &peer, 0);
    ASSERT_EQ(0, g_reclaimed_in_frame);   /* deferred: nothing ran while the frame was active */
    ASSERT_EQ(1, g_owner_a);              /* the ORIGINAL owner ran exactly once */
    ASSERT_EQ(0, g_owner_b);              /* the deferred-window replacement was ignored (no owner leak) */
}

UTEST(datagram_public, teardown_idempotent_twice) {
    mk_ctx(); mc_reset();
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_for(mk_fd(), 2, 1500);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    ASSERT_EQ(0, kl_datagram_recv_start(&dg, on_recv, NULL));
    g_owner_reclaimed = 0;
    ASSERT_EQ(0, kl_internal_datagram_teardown(&dg, owner_reclaim_cb, NULL));   /* synchronous (not in a frame) */
    ASSERT_EQ(1, g_owner_reclaimed);
    /* Second teardown on the now-cleared handle → no-op success, reclaim NOT re-invoked. */
    ASSERT_EQ(0, kl_internal_datagram_teardown(&dg, owner_reclaim_cb, NULL));
    ASSERT_EQ(1, g_owner_reclaimed);
    drive_recv_cancelled();   /* the posted recv's late terminal drops → rx storage reclaimed */
}

UTEST(datagram_public, teardown_then_free_idempotent) {
    mk_ctx(); mc_reset();
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_for(mk_fd(), 2, 1500);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    ASSERT_EQ(0, kl_datagram_recv_start(&dg, on_recv, NULL));
    ASSERT_EQ(0, kl_internal_datagram_teardown(&dg, NULL, NULL));
    ASSERT_EQ(0, kl_datagram_free(&dg));   /* free after teardown → no-op success (was -1) */
    drive_recv_cancelled();
}

/* ══ BOTH byte-gate policy through the PUBLIC facade (§10.10) ══════════════════════════════════════
 * kl_datagram_init_ex(send_byte_budget > 0) selects BOTH end-to-end over the scripted completion mock:
 * the byte gate binds before the slot count, an oversize datagram is a permanent TOO_LARGE (completion
 * mode refuses upfront), and a retirement reopens admission. */
UTEST(datagram_public, m1_both_budget_via_init_ex) {
    mk_ctx(); mc_reset();
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_for(mk_fd(), 4 /*slots*/, 1500 /*slot_cap*/);
    ASSERT_EQ(0, kl_datagram_init_ex(&dg, &c, 20 /*byte_budget*/));   /* BOTH, budget 20 */

    KlSockAddr d = addr4(10,0,0,1, 53);
    KlDatagramMessage m10 = { .data = "0123456789", .len = 10, .peer = &d, .tos = -1 };
    ASSERT_EQ((int)KL_DATAGRAM_ACCEPTED, (int)kl_datagram_send(&dg, &m10));  /* in flight (bytes 10) */
    ASSERT_EQ((int)KL_DATAGRAM_ACCEPTED, (int)kl_datagram_send(&dg, &m10));  /* queued (bytes 20) */
    ASSERT_EQ(1, g_mc.send_posted);                                         /* single-flight */
    /* case (b): budget full though slots remain free */
    ASSERT_EQ((int)KL_DATAGRAM_WOULD_BLOCK, (int)kl_datagram_send(&dg, &m10));
    ASSERT_EQ((size_t)2, kl_datagram_send_queued(&dg));
    /* case (a): a datagram larger than the WHOLE budget (30 > 20, ≤ slot_cap) → permanent TOO_LARGE,
     * refused upfront in completion mode (never posted). */
    char big[30]; memset(big, 'X', sizeof(big));
    KlDatagramMessage m30 = { .data = big, .len = 30, .peer = &d, .tos = -1 };
    ASSERT_EQ((int)KL_DATAGRAM_TOO_LARGE, (int)kl_datagram_send(&dg, &m30));
    ASSERT_EQ(1, g_mc.send_posted);                                         /* not posted */
    ASSERT_EQ((size_t)2, kl_datagram_send_queued(&dg));                    /* queue unchanged */
    /* retire the in-flight head → budget frees → admission reopens */
    drive_send(1);
    ASSERT_EQ((int)KL_DATAGRAM_ACCEPTED, (int)kl_datagram_send(&dg, &m10));

    drive_send(1); drive_send(1);                /* drain the remaining in-flight+queued sends */
    ASSERT_EQ((size_t)0, kl_datagram_send_queued(&dg));
    ASSERT_EQ(0, kl_datagram_close_cancel(&dg));
    ASSERT_EQ(0, kl_datagram_free(&dg));
}

/* kl_datagram_init is the SLOT policy: the byte budget is inert, so admission is count-bounded only:
 * two 1000-byte datagrams (2000 bytes, far above any small budget) both admit; the slot count refuses. */
UTEST(datagram_public, m1_init_is_slot_policy) {
    mk_ctx(); mc_reset();
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_for(mk_fd(), 2 /*slots*/, 1500);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));                                /* SLOT (budget 0) */

    KlSockAddr d = addr4(10,0,0,1, 53);
    char big[1000]; memset(big, 'Z', sizeof(big));
    KlDatagramMessage m = { .data = big, .len = 1000, .peer = &d, .tos = -1 };
    ASSERT_EQ((int)KL_DATAGRAM_ACCEPTED, (int)kl_datagram_send(&dg, &m));   /* in flight */
    ASSERT_EQ((int)KL_DATAGRAM_ACCEPTED, (int)kl_datagram_send(&dg, &m));   /* queued: no byte gate */
    ASSERT_EQ((int)KL_DATAGRAM_WOULD_BLOCK, (int)kl_datagram_send(&dg, &m)); /* refused by SLOTS only */
    ASSERT_EQ((size_t)2, kl_datagram_send_queued(&dg));

    drive_send(1); drive_send(1);                /* drain in-flight+queued before close */
    ASSERT_EQ((size_t)0, kl_datagram_send_queued(&dg));
    ASSERT_EQ(0, kl_datagram_close_cancel(&dg));
    ASSERT_EQ(0, kl_datagram_free(&dg));
}

/* ══ Capability derivation + multicast (docs/archive/designs/datagram_m2_capability_design.md §9) ════════════
 * A scriptable mock socket provider whose dgram vtable reports caps + records mcast_membership, so the
 * FACADE gate/routing can be tested independently of any real provider. */
static unsigned g_mock_caps;                     /* what mock caps() returns */
static int      g_mock_caps_null;                /* 1 → present a NULL caps op */
static int      g_mcast_calls, g_mcast_family, g_mcast_join; static unsigned g_mcast_iface;
static char     g_mcast_group[64]; static int g_mcast_ret;
static unsigned mock_dg_caps(void *ctx, KlSocketHandle fd) { (void)ctx; (void)fd; return g_mock_caps; }
static int mock_dg_mcast(void *ctx, KlSocketHandle fd, int family, const char *group,
                         unsigned iface, int join) {
    (void)ctx; (void)fd;
    g_mcast_calls++; g_mcast_family = family; g_mcast_join = join; g_mcast_iface = iface;
    snprintf(g_mcast_group, sizeof(g_mcast_group), "%s", group ? group : "");
    return g_mcast_ret;
}
/* set_tos recorder (socket-default TOS routing). g_settos_present toggles whether the mock exposes
 * a set_tos op (to exercise the UNSUPPORTED path). The mock provider's close op also serves get_local_addr
 * so kl_datagram_set_tos can derive the family (returns an AF_INET addr). */
static int g_settos_calls, g_settos_family, g_settos_val, g_settos_ret;
static int mock_dg_set_tos(void *ctx, KlSocketHandle fd, int family, int tos) {
    (void)ctx; (void)fd; g_settos_calls++; g_settos_family = family; g_settos_val = tos; return g_settos_ret;
}
static int g_local_unspec;   /* 1 → get_local_addr yields an UNSPECIFIED-family addr (unknown-family test) */
static int mc_sock_local_addr(void *pctx, KlSocketHandle fd, KlSockAddr *out) {
    (void)pctx; (void)fd;
    if (g_local_unspec) { memset(out, 0, sizeof(*out)); return 0; }   /* KL_AF_UNSPEC → set_tos must refuse */
    *out = addr4(127,0,0,1, 0); return 0;                             /* AF_INET → set_tos derives IPv4 */
}
static const KlDatagramOps MOCK_DG_WITH_CAPS = { .caps = mock_dg_caps, .mcast_membership = mock_dg_mcast,
                                                 .set_tos = mock_dg_set_tos };
static const KlDatagramOps MOCK_DG_NO_CAPS   = { .caps = NULL,         .mcast_membership = mock_dg_mcast };
/* A dgram vtable WITH caps but WITHOUT a set_tos op: the UNSUPPORTED path. */
static const KlDatagramOps MOCK_DG_NO_SETTOS = { .caps = mock_dg_caps, .mcast_membership = mock_dg_mcast,
                                                 .set_tos = NULL };
static const KlSocketOps MC_SOCK_OPS_ADDR = { .close = mc_sock_close, .get_local_addr = mc_sock_local_addr };
static const KlSocketProvider MOCK_SP_CAPS    = { .ops = &MC_SOCK_OPS_ADDR, .dgram = &MOCK_DG_WITH_CAPS };
static const KlSocketProvider MOCK_SP_NOCAPS  = { .ops = &MC_SOCK_OPS, .dgram = &MOCK_DG_NO_CAPS };
static const KlSocketProvider MOCK_SP_NOSETTOS = { .ops = &MC_SOCK_OPS_ADDR, .dgram = &MOCK_DG_NO_SETTOS };

static KlDatagramConfig cfg_caps(KlSocketHandle fd, unsigned want_caps) {
    KlDatagramConfig c; memset(&c, 0, sizeof(c));
    c.ctx = &g_ctx; c.alloc = &g_alloc;
    c.sockets = g_mock_caps_null ? &MOCK_SP_NOCAPS : &MOCK_SP_CAPS;
    c.fd = fd; c.send_slots = 4; c.send_slot_cap = 1500; c.recv_cap = 2048; c.want_caps = want_caps;
    return c;
}
/* no ops outstanding → DETACHED → free (macro: utest ASSERTs must expand inside a UTEST body) */
#define m2_close(dg) do { ASSERT_EQ(0, kl_datagram_close_begin(dg)); ASSERT_EQ(0, kl_datagram_free(dg)); } while (0)

/* §9.1: kl_datagram_provider_caps() = provider set; kl_datagram_caps() = granted (want_caps). */
UTEST(datagram_public, m2_caps_derivation) {
    mk_ctx(); mc_reset(); g_mock_caps_null = 0;
    g_mock_caps = KL_DGRAM_CAP_SOURCE_PIN | KL_DGRAM_CAP_MULTICAST;
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_caps(mk_fd(), KL_DGRAM_CAP_SOURCE_PIN);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    ASSERT_EQ((unsigned)(KL_DGRAM_CAP_SOURCE_PIN | KL_DGRAM_CAP_MULTICAST), kl_datagram_provider_caps(&dg));
    ASSERT_EQ((unsigned)KL_DGRAM_CAP_SOURCE_PIN, kl_datagram_caps(&dg));   /* granted, not the full set */
    m2_close(&dg);
}

/* §9.2: want_caps init gate is fail-loud, fd not adopted. */
UTEST(datagram_public, m2_want_caps_gate_failloud) {
    mk_ctx(); mc_reset(); g_mock_caps_null = 0;
    g_mock_caps = KL_DGRAM_CAP_SOURCE_PIN;   /* provider lacks TOS */
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlSocketHandle fd = mk_fd();
    KlDatagramConfig bad = cfg_caps(fd, KL_DGRAM_CAP_SOURCE_PIN | KL_DGRAM_CAP_TOS);
    ASSERT_EQ(-1, kl_datagram_init(&dg, &bad));
    ASSERT_EQ((int)KL_ERR_UNSUPPORTED, (int)kl_datagram_last_error(&dg));
    (void)kl_test_closesock((int)fd);   /* caller still owns the fd (not adopted) */
    /* a subset request succeeds */
    KlDatagram dg2; memset(&dg2, 0, sizeof(dg2));
    KlDatagramConfig ok = cfg_caps(mk_fd(), KL_DGRAM_CAP_SOURCE_PIN);
    ASSERT_EQ(0, kl_datagram_init(&dg2, &ok));
    m2_close(&dg2);
}

/* §9.3: NULL caps op ⇒ no optional caps; any non-zero want_caps fails init. */
UTEST(datagram_public, m2_null_caps_no_optional) {
    mk_ctx(); mc_reset(); g_mock_caps_null = 1;   /* MOCK_SP_NOCAPS: caps == NULL */
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c0 = cfg_caps(mk_fd(), 0);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c0));               /* want_caps 0 → ok */
    ASSERT_EQ((unsigned)0, kl_datagram_provider_caps(&dg)); /* no optional caps */
    m2_close(&dg);
    KlDatagram dg2; memset(&dg2, 0, sizeof(dg2));
    KlSocketHandle fd = mk_fd();
    KlDatagramConfig cc = cfg_caps(fd, KL_DGRAM_CAP_CONNECTED);
    ASSERT_EQ(-1, kl_datagram_init(&dg2, &cc));             /* any cap → fail */
    ASSERT_EQ((int)KL_ERR_UNSUPPORTED, (int)kl_datagram_last_error(&dg2));
    (void)kl_test_closesock((int)fd);
    g_mock_caps_null = 0;
}

/* §9.4: a family-limited report makes an unavailable requested cap fail INIT. */
UTEST(datagram_public, m2_family_limited_rejects_at_init) {
    mk_ctx(); mc_reset(); g_mock_caps_null = 0;
    /* model an IPv6 fd: everything BUT the IPv4-only BROADCAST */
    g_mock_caps = KL_DGRAM_CAP_SOURCE_PIN | KL_DGRAM_CAP_TOS |
                  KL_DGRAM_CAP_CONNECTED | KL_DGRAM_CAP_MULTICAST;
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlSocketHandle fd = mk_fd();
    KlDatagramConfig c = cfg_caps(fd, KL_DGRAM_CAP_BROADCAST);
    ASSERT_EQ(-1, kl_datagram_init(&dg, &c));               /* BROADCAST not usable on this fd */
    ASSERT_EQ((int)KL_ERR_UNSUPPORTED, (int)kl_datagram_last_error(&dg));
    (void)kl_test_closesock((int)fd);
    /* model an IPv4 fd: BROADCAST now present → granted */
    g_mock_caps |= KL_DGRAM_CAP_BROADCAST;
    KlDatagram dg2; memset(&dg2, 0, sizeof(dg2));
    KlDatagramConfig c2 = cfg_caps(mk_fd(), KL_DGRAM_CAP_BROADCAST);
    ASSERT_EQ(0, kl_datagram_init(&dg2, &c2));
    m2_close(&dg2);
}

/* §9.5: multicast gated on the capability; no provider call when ungranted. */
UTEST(datagram_public, m2_multicast_gated) {
    mk_ctx(); mc_reset(); g_mock_caps_null = 0;
    g_mock_caps = KL_DGRAM_CAP_CONNECTED;   /* no MULTICAST */
    g_mcast_calls = 0; g_mcast_ret = 0;
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_caps(mk_fd(), 0);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    ASSERT_EQ(-1, kl_datagram_multicast_join(&dg, "239.1.2.3", 0));
    ASSERT_EQ((int)KL_ERR_UNSUPPORTED, (int)kl_datagram_last_error(&dg));
    ASSERT_EQ(0, g_mcast_calls);            /* provider NOT called */
    m2_close(&dg);
}

/* §9.6: deterministic multicast error outcomes. */
UTEST(datagram_public, m2_multicast_error_outcomes) {
    mk_ctx(); mc_reset(); g_mock_caps_null = 0;
    g_mock_caps = KL_DGRAM_CAP_MULTICAST;
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_caps(mk_fd(), 0);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    /* malformed group → INVALID_ARG, no provider call */
    g_mcast_calls = 0;
    ASSERT_EQ(-1, kl_datagram_multicast_join(&dg, "not-an-ip", 0));
    ASSERT_EQ((int)KL_ERR_INVALID_ARG, (int)kl_datagram_last_error(&dg));
    ASSERT_EQ(0, g_mcast_calls);
    /* valid but NON-multicast IP → INVALID_ARG, still no provider call */
    ASSERT_EQ(-1, kl_datagram_multicast_join(&dg, "8.8.8.8", 0));
    ASSERT_EQ((int)KL_ERR_INVALID_ARG, (int)kl_datagram_last_error(&dg));
    ASSERT_EQ(0, g_mcast_calls);
    /* provider/syscall failure → IO */
    g_mcast_ret = -1;
    ASSERT_EQ(-1, kl_datagram_multicast_join(&dg, "239.1.2.3", 0));
    ASSERT_EQ((int)KL_ERR_IO, (int)kl_datagram_last_error(&dg));
    ASSERT_EQ(1, g_mcast_calls);
    m2_close(&dg);
}

/* §9.7: join/leave route to mcast_membership with the family derived from the group literal. */
UTEST(datagram_public, m2_multicast_routes) {
    mk_ctx(); mc_reset(); g_mock_caps_null = 0;
    g_mock_caps = KL_DGRAM_CAP_MULTICAST; g_mcast_ret = 0;
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_caps(mk_fd(), 0);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    g_mcast_calls = 0;
    ASSERT_EQ(0, kl_datagram_multicast_join(&dg, "239.1.2.3", 7));
    ASSERT_EQ(1, g_mcast_calls);
    ASSERT_EQ(AF_INET, g_mcast_family);       /* IPv4 group → AF_INET */
    ASSERT_EQ(1, g_mcast_join);
    ASSERT_EQ((unsigned)7, g_mcast_iface);
    ASSERT_EQ(0, strcmp(g_mcast_group, "239.1.2.3"));
    ASSERT_EQ(0, kl_datagram_multicast_leave(&dg, "ff02::fb", 0));
    ASSERT_EQ(AF_INET6, g_mcast_family);      /* IPv6 group → AF_INET6 */
    ASSERT_EQ(0, g_mcast_join);
    m2_close(&dg);
}

/* Per-provider verification: the REAL POSIX provider (sockets = NULL) reports its true per-fd-family
 * set. The expected mask is built under the SAME family-specific compile guards the provider uses (so
 * this passes on reduced-capability POSIX builds where a macro is absent), with explicit assertions for
 * the always-available CONNECTED and the IPv4-only BROADCAST. */
/* POSIX-provider specific: it mirrors socket_dgram_posix.c's pdg_caps bit for bit. The Windows
 * provider (socket_dgram_win.c) grants a different set, so this asserts nothing meaningful there. */
#if !defined(_WIN32)
UTEST(datagram_public, m2_posix_provider_caps_per_family) {
    mk_ctx(); mc_reset();
    unsigned exp4 = KL_DGRAM_CAP_CONNECTED;      /* connect()+send: always */
#if defined(IP_PKTINFO)
    exp4 |= KL_DGRAM_CAP_SOURCE_PIN;
#endif
#if defined(IP_TOS)
    exp4 |= KL_DGRAM_CAP_TOS;
#endif
#if defined(IP_ADD_MEMBERSHIP)
    exp4 |= KL_DGRAM_CAP_MULTICAST;
#endif
#if defined(SO_BROADCAST)
    exp4 |= KL_DGRAM_CAP_BROADCAST;              /* IPv4-only */
#endif
    unsigned exp6 = KL_DGRAM_CAP_CONNECTED;
#if defined(IPV6_PKTINFO)
    exp6 |= KL_DGRAM_CAP_SOURCE_PIN;
#endif
#if defined(IPV6_TCLASS)
    exp6 |= KL_DGRAM_CAP_TOS;
#endif
#if defined(IPV6_JOIN_GROUP) || defined(IPV6_ADD_MEMBERSHIP)
    exp6 |= KL_DGRAM_CAP_MULTICAST;
#endif
    /* High-throughput SUPPORT is family-independent and, in the POSIX provider, gated on __linux__
     * (recvmmsg/sendmmsg + the always-defined-on-Linux UDP_SEGMENT/UDP_GRO fallbacks): so all four are
     * present on Linux and absent elsewhere. Mirror the provider (socket_dgram_posix.c pdg_caps). */
#if defined(__linux__)
    unsigned m5 = KL_DGRAM_CAP_RX_BATCH | KL_DGRAM_CAP_TX_BATCH | KL_DGRAM_CAP_GSO | KL_DGRAM_CAP_GRO;
    exp4 |= m5; exp6 |= m5;
#endif
    /* AF_INET */
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_for(mk_fd(), 4, 1500);   /* sockets = NULL → posix ops, AF_INET fd */
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    ASSERT_EQ(exp4, kl_datagram_provider_caps(&dg));
    ASSERT_TRUE((kl_datagram_provider_caps(&dg) & KL_DGRAM_CAP_CONNECTED));   /* explicit: always */
#if defined(SO_BROADCAST)
    ASSERT_TRUE((kl_datagram_provider_caps(&dg) & KL_DGRAM_CAP_BROADCAST));   /* explicit: IPv4 has it where compiled */
#else
    ASSERT_EQ((unsigned)0, (kl_datagram_provider_caps(&dg) & KL_DGRAM_CAP_BROADCAST));
#endif
    m2_close(&dg);
    /* AF_INET6 (skip if unavailable) */
    /* Same harness-owned native call as mk_fd(), for the v6 family. */
    ASSERT_EQ(0, kl_internal_plat_socket_runtime_init());
    KlSocketHandle fd6 = (KlSocketHandle)socket(AF_INET6, SOCK_DGRAM, 0);
    if (kl_handle_valid(fd6)) {
        KlDatagram dg6; memset(&dg6, 0, sizeof(dg6));
        KlDatagramConfig c6 = cfg_for(fd6, 4, 1500);
        ASSERT_EQ(0, kl_datagram_init(&dg6, &c6));
        ASSERT_EQ(exp6, kl_datagram_provider_caps(&dg6));
        ASSERT_TRUE((kl_datagram_provider_caps(&dg6) & KL_DGRAM_CAP_CONNECTED));          /* explicit: always */
        ASSERT_EQ((unsigned)0, (kl_datagram_provider_caps(&dg6) & KL_DGRAM_CAP_BROADCAST)); /* explicit: no IPv6 broadcast */
        m2_close(&dg6);
    }
}
#endif

/* kl_datagram_fd/local_port require a LIVE core: a zeroed handle, a failed init, and a freed
 * datagram all report the invalid fd / port 0 (never a zeroed or stale-closed descriptor). */
UTEST(datagram_public, m4_fd_accessors_require_live_core) {
    mk_ctx(); mc_reset();
    /* before init: a memset-zero handle */
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    ASSERT_EQ(KL_INVALID_SOCKET, kl_datagram_fd(&dg));
    ASSERT_EQ((uint16_t)0, kl_datagram_local_port(&dg));
    /* failed init (send_slots 0 → core not created): fd not adopted → still invalid */
    KlSocketHandle bfd = mk_fd();
    KlDatagramConfig bad = cfg_for(bfd, 0 /*bad*/, 1500);
    ASSERT_EQ(-1, kl_datagram_init(&dg, &bad));
    ASSERT_EQ(KL_INVALID_SOCKET, kl_datagram_fd(&dg));
    ASSERT_EQ((uint16_t)0, kl_datagram_local_port(&dg));
    (void)close((int)bfd);   /* caller still owns the unadopted fd */
    /* success → live fd; then free → core NULL → invalid again */
    KlDatagram dg2; memset(&dg2, 0, sizeof(dg2));
    KlDatagramConfig c = cfg_for(mk_fd(), 4, 1500);
    ASSERT_EQ(0, kl_datagram_init(&dg2, &c));
    ASSERT_TRUE(kl_handle_valid(kl_datagram_fd(&dg2)));
    m2_close(&dg2);
    ASSERT_EQ(KL_INVALID_SOCKET, kl_datagram_fd(&dg2));   /* after free: core NULL */
    ASSERT_EQ((uint16_t)0, kl_datagram_local_port(&dg2));
}

/* A control (source-pinned) send whose completion is a TERMINAL ERROR retires the single in-flight op
 * exactly once (sticky error, no re-post, no queued-without-op state): the completion guarantee. */
/* Needs KL_DGRAM_CAP_SOURCE_PIN, which the POSIX provider grants on a real fd and the Windows
 * provider does not, so kl_datagram_init_ex refuses the want_caps up front. */
#if !defined(_WIN32)
UTEST(datagram_public, m_control_send_terminal_error_retires_once) {
    mk_ctx(); mc_reset();
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_for(mk_fd(), 2, 1500);
    c.want_caps = KL_DGRAM_CAP_SOURCE_PIN;                 /* the posix provider grants it on a real fd */
    ASSERT_EQ(0, kl_datagram_init_ex(&dg, &c, 0));

    KlSockAddr d = addr4(10,0,0,1, 53), loc = addr4(127,0,0,1, 0);
    KlDatagramMessage m = { .data = "AAAA", .len = 4, .peer = &d, .local = &loc, .tos = -1 };
    ASSERT_EQ((int)KL_DATAGRAM_ACCEPTED, (int)kl_datagram_send(&dg, &m));   /* one posted op */
    ASSERT_EQ(1, g_mc.send_posted);
    ASSERT_EQ((size_t)1, kl_datagram_send_inflight(&dg));

    drive_send(0);                                          /* TERMINAL ERROR completion */
    ASSERT_EQ((size_t)0, kl_datagram_send_inflight(&dg));  /* retired exactly once */
    ASSERT_EQ((size_t)0, kl_datagram_send_queued(&dg));    /* no queued-without-op state */
    ASSERT_EQ(1, g_mc.send_posted);                        /* not re-posted after the error */
    /* the send error is STICKY: a subsequent send is refused with ERROR (no new op posted). */
    ASSERT_EQ((int)KL_DATAGRAM_ERROR, (int)kl_datagram_send(&dg, &m));
    ASSERT_EQ(1, g_mc.send_posted);

    ASSERT_EQ(0, kl_datagram_close_cancel(&dg));
    ASSERT_EQ(0, kl_datagram_free(&dg));
}
#endif

/* ══ Additive KlDatagram prerequisites (optional_caps + send_queued_bytes) ════════════════════════ */

/* optional_caps are granted opportunistically = intersected with provider support. A provider that has
 * only a SUBSET of the requested optional caps grants exactly that subset (never fails init). This is what
 * lets a consumer request every cap it may use (CONNECTED|SOURCE_PIN|TOS|MULTICAST) unconditionally. */
UTEST(datagram_public, m6a_optional_caps_granted_intersection) {
    mk_ctx(); mc_reset(); g_mock_caps_null = 0;
    g_mock_caps = KL_DGRAM_CAP_SOURCE_PIN | KL_DGRAM_CAP_MULTICAST;   /* provider has 2 of the 4 */
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_caps(mk_fd(), 0 /*want*/);
    c.optional_caps = KL_DGRAM_CAP_CONNECTED | KL_DGRAM_CAP_SOURCE_PIN |
                      KL_DGRAM_CAP_TOS | KL_DGRAM_CAP_MULTICAST;      /* request all 4 optionally */
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));                          /* never fails on optional caps */
    ASSERT_EQ((unsigned)(KL_DGRAM_CAP_SOURCE_PIN | KL_DGRAM_CAP_MULTICAST), kl_datagram_caps(&dg));
    m2_close(&dg);
}

/* A REDUCED provider (NULL caps op ⇒ provider_caps == 0) still initializes when the wrapper requests caps
 * ONLY optionally: the granted set is empty, but ordinary unconnected send_to keeps working. This is the
 * expected behavior: opportunistic optional caps never regress a reduced/freestanding provider. */
UTEST(datagram_public, m6a_optional_caps_reduced_provider_inits) {
    mk_ctx(); mc_reset(); g_mock_caps_null = 1;   /* MOCK_SP_NOCAPS: caps == NULL → provider_caps 0 */
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_caps(mk_fd(), 0 /*want*/);
    c.optional_caps = KL_DGRAM_CAP_CONNECTED | KL_DGRAM_CAP_SOURCE_PIN |
                      KL_DGRAM_CAP_TOS | KL_DGRAM_CAP_MULTICAST;
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));       /* init SUCCEEDS: nothing was demanded */
    ASSERT_EQ((unsigned)0, kl_datagram_caps(&dg)); /* nothing granted (provider supports none) */
    m2_close(&dg);
    g_mock_caps_null = 0;
}

/* optional_caps do NOT relax the fail-loud want_caps gate: a REQUIRED cap the provider lacks still fails
 * init even alongside satisfiable optional caps. The two masks are independent. */
UTEST(datagram_public, m6a_optional_caps_dont_relax_want_gate) {
    mk_ctx(); mc_reset(); g_mock_caps_null = 0;
    g_mock_caps = KL_DGRAM_CAP_SOURCE_PIN;   /* provider lacks TOS */
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlSocketHandle fd = mk_fd();
    KlDatagramConfig c = cfg_caps(fd, KL_DGRAM_CAP_TOS /*required, unsupported*/);
    c.optional_caps = KL_DGRAM_CAP_SOURCE_PIN;   /* satisfiable optional: must not rescue the bad want */
    ASSERT_EQ(-1, kl_datagram_init(&dg, &c));
    ASSERT_EQ((int)KL_ERR_UNSUPPORTED, (int)kl_datagram_last_error(&dg));
    (void)kl_test_closesock((int)fd);
}

/* kl_datagram_set_tos routes the socket-default TOS to the provider's set_tos op with the fd's family
 * (derived via get_local_addr → AF_INET here), and maps a provider failure to KL_ERR_SOCKET. */
UTEST(datagram_public, m6a_set_tos_routes_to_provider) {
    mk_ctx(); mc_reset(); g_mock_caps_null = 0;
    g_mock_caps = KL_DGRAM_CAP_TOS;
    g_settos_calls = 0; g_settos_ret = 0;
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_caps(mk_fd(), 0);       /* MOCK_SP_CAPS has a set_tos op */
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    ASSERT_EQ(0, kl_datagram_set_tos(&dg, 0x28));    /* DSCP AF11-ish mark */
    ASSERT_EQ(1, g_settos_calls);
    ASSERT_EQ(AF_INET, g_settos_family);             /* derived from get_local_addr (127.0.0.1) */
    ASSERT_EQ(0x28, g_settos_val);
    /* out-of-range → INVALID_ARG, no provider call */
    ASSERT_EQ(-1, kl_datagram_set_tos(&dg, 256));
    ASSERT_EQ((int)KL_ERR_INVALID_ARG, (int)kl_datagram_last_error(&dg));
    ASSERT_EQ(1, g_settos_calls);
    /* provider failure → SOCKET */
    g_settos_ret = -1;
    ASSERT_EQ(-1, kl_datagram_set_tos(&dg, 0x10));
    ASSERT_EQ((int)KL_ERR_SOCKET, (int)kl_datagram_last_error(&dg));
    m2_close(&dg);
}

/* Capability truthfulness: a provider that EXPOSES set_tos but does NOT advertise KL_DGRAM_CAP_TOS
 * for this fd must fail KL_ERR_UNSUPPORTED WITHOUT invoking the provider (exact-fd contract). */
UTEST(datagram_public, m6a_set_tos_cap_absent_not_invoked) {
    mk_ctx(); mc_reset(); g_mock_caps_null = 0;
    g_mock_caps = KL_DGRAM_CAP_SOURCE_PIN;   /* NO TOS cap, though MOCK_SP_CAPS has a set_tos op */
    g_settos_calls = 0;
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_caps(mk_fd(), 0);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    ASSERT_EQ(-1, kl_datagram_set_tos(&dg, 0x28));
    ASSERT_EQ((int)KL_ERR_UNSUPPORTED, (int)kl_datagram_last_error(&dg));
    ASSERT_EQ(0, g_settos_calls);            /* provider NOT called: cap absent */
    m2_close(&dg);
}

/* Never guess a family: an unspecified/non-IP local address must fail KL_ERR_INVALID_ARG WITHOUT
 * calling set_tos (else the wrong socket-option level could be applied). */
UTEST(datagram_public, m6a_set_tos_unknown_family_refused) {
    mk_ctx(); mc_reset(); g_mock_caps_null = 0;
    g_mock_caps = KL_DGRAM_CAP_TOS;          /* cap present, so we reach the family switch */
    g_settos_calls = 0; g_local_unspec = 1;  /* get_local_addr yields KL_AF_UNSPEC */
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_caps(mk_fd(), 0);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    ASSERT_EQ(-1, kl_datagram_set_tos(&dg, 0x28));
    ASSERT_EQ((int)KL_ERR_INVALID_ARG, (int)kl_datagram_last_error(&dg));
    ASSERT_EQ(0, g_settos_calls);            /* provider NOT called: family undeterminable */
    g_local_unspec = 0;
    m2_close(&dg);
}

/* A provider without a set_tos op → KL_ERR_UNSUPPORTED (no crash on the NULL op). */
UTEST(datagram_public, m6a_set_tos_unsupported_without_op) {
    mk_ctx(); mc_reset(); g_mock_caps_null = 0;
    g_mock_caps = KL_DGRAM_CAP_TOS;
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c; memset(&c, 0, sizeof(c));
    c.ctx = &g_ctx; c.alloc = &g_alloc; c.sockets = &MOCK_SP_NOSETTOS;
    c.fd = mk_fd(); c.send_slots = 4; c.send_slot_cap = 1500; c.recv_cap = 2048;
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    ASSERT_EQ(-1, kl_datagram_set_tos(&dg, 0x28));
    ASSERT_EQ((int)KL_ERR_UNSUPPORTED, (int)kl_datagram_last_error(&dg));
    m2_close(&dg);
}

/* kl_datagram_send_queued_bytes reports the Σ payload bytes of queued+in-flight datagrams (the byte view
 * of the backlog), distinct from the slot COUNT. Driven over the completion mock so sends stay occupied. */
UTEST(datagram_public, m6a_send_queued_bytes_tracks_payload) {
    mk_ctx(); mc_reset();
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_for(mk_fd(), 3 /*slots*/, 1500);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    ASSERT_EQ((size_t)0, kl_datagram_send_queued_bytes(&dg));   /* empty */

    KlSockAddr d = addr4(10,0,0,1, 53);
    KlDatagramMessage m10 = { .data = "0123456789", .len = 10, .peer = &d, .tos = -1 };
    KlDatagramMessage m6  = { .data = "ABCDEF",     .len = 6,  .peer = &d, .tos = -1 };
    ASSERT_EQ((int)KL_DATAGRAM_ACCEPTED, (int)kl_datagram_send(&dg, &m10));  /* in-flight: 10 bytes */
    ASSERT_EQ((size_t)10, kl_datagram_send_queued_bytes(&dg));
    ASSERT_EQ((int)KL_DATAGRAM_ACCEPTED, (int)kl_datagram_send(&dg, &m6));   /* queued: +6 → 16 bytes */
    ASSERT_EQ((size_t)16, kl_datagram_send_queued_bytes(&dg));
    ASSERT_EQ((size_t)2, kl_datagram_send_queued(&dg));                      /* 2 slots occupied (count) */

    drive_send(1);   /* head (10) retires → FIFO pumps the 6-byte datagram */
    ASSERT_EQ((size_t)6, kl_datagram_send_queued_bytes(&dg));
    drive_send(1);   /* the 6-byte datagram retires → empty */
    ASSERT_EQ((size_t)0, kl_datagram_send_queued_bytes(&dg));
    ASSERT_EQ((size_t)0, kl_datagram_send_queued(&dg));

    ASSERT_EQ(0, kl_datagram_close_cancel(&dg));
    ASSERT_EQ(0, kl_datagram_free(&dg));
}

/* Receive-TOS dispatch GATE: the facade trusts ev->tos ONLY when the socket's accepted_rx_caps carry
 * RX_TOS. A backend that does not capture TOS leaves ev->tos == 0 (a valid byte), so without the gate a
 * spurious 0 would be reported. Driven over the completion mock for determinism (the live capture-seam
 * exercise is in test_datagram_live.recv_tos_capture_verifies). */
UTEST(datagram_public, m6a_recv_tos_gated_on_accepted_caps) {
    /* case 1: RX_TOS accepted → ev->tos surfaced */
    mk_ctx(); mc_reset();
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_for(mk_fd(), 2, 1500);
    c.accepted_rx_caps = KL_DGRAM_RX_TOS;
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    g_recv_calls = 0; g_rt_tos = -2; g_rt_dg = &dg;
    ASSERT_EQ(0, kl_datagram_recv_start(&dg, on_recv_rt, NULL));
    KlSockAddr peer = addr4(192,168,0,9, 40000);
    drive_recv_tos("hi", 2, &peer, 0x28);
    ASSERT_EQ(1, g_recv_calls);
    ASSERT_EQ(0x28, g_rt_tos);            /* surfaced (RX_TOS accepted) */
    ASSERT_EQ(0, kl_datagram_close_cancel(&dg));
    drive_recv_cancelled();
    ASSERT_EQ(0, kl_datagram_free(&dg));

    /* case 2: RX_TOS NOT accepted → a backend's ev->tos (even a real byte) is IGNORED → -1 */
    mk_ctx(); mc_reset();
    KlDatagram dg2; memset(&dg2, 0, sizeof(dg2));
    KlDatagramConfig c2 = cfg_for(mk_fd(), 2, 1500);   /* accepted_rx_caps == 0 */
    ASSERT_EQ(0, kl_datagram_init(&dg2, &c2));
    g_recv_calls = 0; g_rt_tos = -2; g_rt_dg = &dg2;
    ASSERT_EQ(0, kl_datagram_recv_start(&dg2, on_recv_rt, NULL));
    drive_recv_tos("hi", 2, &peer, 0x28);   /* backend reports 0x28 but capture was not enabled */
    ASSERT_EQ(1, g_recv_calls);
    ASSERT_EQ(-1, g_rt_tos);              /* gated out → none */
    ASSERT_EQ(0, kl_datagram_close_cancel(&dg2));
    drive_recv_cancelled();
    ASSERT_EQ(0, kl_datagram_free(&dg2));
}

/* KL_TOS() composition + the DSCP/ECN constants (datagram-neutral, defined in
 * <keel/datagram.h>). Deterministic, no I/O. */
UTEST(datagram_public, kl_tos_macro_and_constants) {
    /* KL_TOS packs DSCP into the high 6 bits and ECN into the low 2. */
    ASSERT_EQ(187, KL_TOS(KL_DSCP_EF, KL_ECN_CE));         /* (46<<2)|3 */
    ASSERT_EQ(192, KL_TOS(KL_DSCP_CS6, KL_ECN_NOT_ECT));   /* 48<<2, no ECN */
    ASSERT_EQ(255, KL_TOS(0x3F, 0x3));                     /* both fields saturated */
    /* masking: out-of-range inputs are clamped to their field widths. */
    ASSERT_EQ(255, KL_TOS(0x7F /*7 bits -> 6*/, 0x7 /*3 bits -> 2*/));
    /* a spot-check of the constant values (RFC 2474 / 4594 / 3168). */
    ASSERT_EQ(46, KL_DSCP_EF);
    ASSERT_EQ(48, KL_DSCP_CS6);
    ASSERT_EQ(0, KL_ECN_NOT_ECT);
    ASSERT_EQ(3, KL_ECN_CE);
}

/* After close, the datagram's descriptor is gone (the core closed it) and its number may already
 * belong to another socket. The facade kept a copy: kl_datagram_fd returned it, and set_tos ran
 * setsockopt on it. They must report the datagram closed instead. */
UTEST(datagram_public, closed_datagram_does_not_use_its_old_fd) {
    mk_ctx(); mc_reset();
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlSocketHandle fd = mk_fd();
    KlDatagramConfig c = cfg_for(fd, 4, 1500);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    ASSERT_EQ(0, kl_datagram_close_begin(&dg));
    ASSERT_EQ((int)KL_DGRAM_CLOSE_CLOSED, (int)kl_datagram_close_state(&dg));
    KlSocketHandle after = kl_datagram_fd(&dg);
    int tos = kl_datagram_set_tos(&dg, 0x20);
    uint16_t port = kl_datagram_local_port(&dg);
    ASSERT_EQ(0, kl_datagram_free(&dg));
    ASSERT_FALSE(kl_handle_valid(after));        /* was: the old descriptor number */
    ASSERT_EQ(tos, -1);
    ASSERT_EQ((int)port, 0);
}

/* The multicast calls follow the same rule after close: report the datagram closed (INVALID_ARG,
 * like set_tos and connect) without handing the provider an invalid descriptor. */
UTEST(datagram_public, closed_datagram_multicast_is_refused_without_a_provider_call) {
    mk_ctx(); mc_reset(); g_mock_caps_null = 0;
    g_mock_caps = KL_DGRAM_CAP_MULTICAST;
    g_mcast_calls = 0; g_mcast_ret = 0;
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_caps(mk_fd(), 0);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    ASSERT_EQ(0, kl_datagram_close_begin(&dg));
    ASSERT_EQ((int)KL_DGRAM_CLOSE_CLOSED, (int)kl_datagram_close_state(&dg));
    int rc = kl_datagram_multicast_join(&dg, "239.1.2.3", 0);
    KlError err = kl_datagram_last_error(&dg);
    int calls = g_mcast_calls;
    ASSERT_EQ(0, kl_datagram_free(&dg));
    ASSERT_EQ(rc, -1);
    ASSERT_EQ(calls, 0);                         /* was 1: the provider got KL_INVALID_SOCKET */
    ASSERT_EQ((int)err, (int)KL_ERR_INVALID_ARG); /* was KL_ERR_IO */
}

/* ── A completion provider without the datagram seam ──────────────────────────────────────────────
 *
 * The datagram slots of KlCompletionOps (post_dgram_recv / post_dgram_send / cancel_dgram /
 * retire_dgram) are optional: a stream-only completion provider leaves them NULL. A datagram bound
 * to such a loop has no way to receive, send, cancel or retire, so init must refuse it with
 * KL_ERR_UNSUPPORTED and leave the fd with the caller, instead of accepting it and calling a NULL
 * slot at the first receive arm. Each slot is dropped in turn. */
static KlCompletionOps g_nodg_comp;
static KlEventOps      g_nodg_evops;
static void mk_nodg_ctx(int drop) {
    g_nodg_comp = MC_COMP;
    switch (drop) {
        case 0: g_nodg_comp.post_dgram_recv = NULL; break;
        case 1: g_nodg_comp.post_dgram_send = NULL; break;
        case 2: g_nodg_comp.cancel_dgram = NULL; break;
        case 3: g_nodg_comp.retire_dgram = NULL; break;
        default:
            g_nodg_comp.post_dgram_recv = NULL; g_nodg_comp.post_dgram_send = NULL;
            g_nodg_comp.cancel_dgram = NULL; g_nodg_comp.retire_dgram = NULL;
            break;
    }
    g_nodg_evops = MC_EVOPS;
    g_nodg_evops.completion = &g_nodg_comp;
    memset(&g_ctx, 0, sizeof(g_ctx));
    g_alloc = kl_allocator_default();
    g_ctx.loop.ops = &g_nodg_evops;
    g_ctx.alloc = &g_alloc;
}

UTEST(datagram_public, completion_without_dgram_seam_refuses_init) {
    for (int drop = 0; drop <= 4; drop++) {
        mk_nodg_ctx(drop); mc_reset();
        KlDatagram dg; memset(&dg, 0, sizeof(dg));
        KlSocketHandle fd = mk_fd();
        ASSERT_TRUE(kl_handle_valid(fd));
        KlDatagramConfig c = cfg_for(fd, 4, 1500);
        int rc = kl_datagram_init(&dg, &c);
        KlError err = kl_datagram_last_error(&dg);
        /* Accepted (the defect) is left as is: closing it would reach the NULL slot. Refused: the fd
         * was never adopted, so it is still the caller's. */
        if (rc != 0) (void)kl_test_closesock((int)fd);
        ASSERT_EQ(-1, rc);
        ASSERT_EQ((int)KL_ERR_UNSUPPORTED, (int)err);
        ASSERT_EQ(0, g_mc.add_calls);        /* never registered with the loop */
    }
}

UTEST(datagram_public, completion_without_dgram_seam_refuses_socket_init) {
    mk_nodg_ctx(4); mc_reset();
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramSocketConfig sc; memset(&sc, 0, sizeof(sc));
    sc.ctx = &g_ctx; sc.alloc = &g_alloc; sc.bind_addr = "127.0.0.1";
    int rc = kl_datagram_socket_init(&dg, &sc);
    KlError err = kl_datagram_last_error(&dg);
    ASSERT_EQ(-1, rc);                       /* accepted (the defect) is left as is, see above */
    ASSERT_EQ((int)KL_ERR_UNSUPPORTED, (int)err);
}

/* ── A completion send refused for one datagram is dropped, not the send side ──────────────────── */

/* The backend reports the posted send failed for a reason of that datagram (ev.dropped): it is counted
 * as a drop with last_error set, the queued datagram behind it is posted, and later sends go out. */
UTEST(datagram_public, completion_send_dropped_is_not_sticky) {
    mk_ctx(); mc_reset();
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_for(mk_fd(), 2, 1500);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    KlSockAddr d = addr4(10,0,0,1, 53);
    KlDatagramMessage m1 = { .data = "AAAA", .len = 4, .peer = &d, .tos = -1 };
    KlDatagramMessage m2 = { .data = "BB",   .len = 2, .peer = &d, .tos = -1 };
    ASSERT_EQ((int)KL_DATAGRAM_ACCEPTED, (int)kl_datagram_send(&dg, &m1));
    ASSERT_EQ((int)KL_DATAGRAM_ACCEPTED, (int)kl_datagram_send(&dg, &m2));
    ASSERT_EQ(1, g_mc.send_posted);

    drive_send_dropped();
    ASSERT_EQ((uint64_t)1, kl_datagram_dropped(&dg));
    ASSERT_EQ((int)KL_ERR_IO, (int)kl_datagram_last_error(&dg));
    ASSERT_EQ(2, g_mc.send_posted);                          /* the next one was posted */
    drive_send(1);
    ASSERT_EQ((int)KL_DATAGRAM_ACCEPTED, (int)kl_datagram_send(&dg, &m1));
    ASSERT_EQ(3, g_mc.send_posted);
    drive_send(1);

    ASSERT_EQ(0, kl_datagram_close_cancel(&dg));
    ASSERT_EQ(0, kl_datagram_free(&dg));
}

/* The backend refuses the datagram at the post (KL_COMP_POST_DROPPED: failed at issue for a reason of
 * that datagram, nothing taken): the datagram is dropped and reported; the next send is posted. */
UTEST(datagram_public, completion_post_dropped_is_not_sticky) {
    mk_ctx(); mc_reset();
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig c = cfg_for(mk_fd(), 2, 1500);
    ASSERT_EQ(0, kl_datagram_init(&dg, &c));
    KlSockAddr d = addr4(10,0,0,1, 53);
    KlDatagramMessage m = { .data = "AAAA", .len = 4, .peer = &d, .tos = -1 };

    g_mc.send_post_rc = KL_COMP_POST_DROPPED;
    ASSERT_EQ((int)KL_DATAGRAM_ACCEPTED, (int)kl_datagram_send(&dg, &m));   /* taken, then dropped */
    ASSERT_EQ((uint64_t)1, kl_datagram_dropped(&dg));
    ASSERT_EQ((size_t)0, kl_datagram_send_queued(&dg));
    ASSERT_EQ(0, g_mc.send_posted);

    g_mc.send_post_rc = 0;
    ASSERT_EQ((int)KL_DATAGRAM_ACCEPTED, (int)kl_datagram_send(&dg, &m));
    ASSERT_EQ(1, g_mc.send_posted);
    drive_send(1);

    g_mc.send_fail = 1;                                       /* -1: the send side itself failed */
    ASSERT_EQ((int)KL_DATAGRAM_ACCEPTED, (int)kl_datagram_send(&dg, &m));
    ASSERT_EQ((int)KL_DATAGRAM_ERROR, (int)kl_datagram_send(&dg, &m));    /* sticky */

    ASSERT_EQ(0, kl_datagram_close_cancel(&dg));
    ASSERT_EQ(0, kl_datagram_free(&dg));
}

UTEST_MAIN();
