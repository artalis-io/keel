/*
 * event_lwip_raw.c: lwIP raw-API COMPLETION event backend.
 *
 * This is the completion-model counterpart of the *readiness* lwIP provider
 * (event_lwip.c, which polls lwIP's sockets layer via lwip_poll). It drives lwIP's
 * native, lightest interface: the raw `tcp_*` callback API in NO_SYS=1 mode: no
 * tcpip thread, no sockets/netconn.
 *
 * The crux: lwIP's raw callbacks are not thread-safe and
 * must run on a single bare mainloop. KEEL's KlEventCtx run loop IS that mainloop:
 * each completion tick (kl_internal_comp_drain) calls sys_check_timeouts() (retransmit /
 * TIME-WAIT / etc.) + netif_poll(loopif) (drains queued loopback/TX pbufs), and the
 * raw tcp_* callbacks fire inline on that one thread, so no locking is needed and
 * they map cleanly onto the completion driver (completion_core.c).
 *
 * RUNTIME PROVIDER over a STOCK libkeel: the completion axis is runtime-dispatchable
 * (completion_dispatch.c honours loop->ops->completion), so this TU is a PURE runtime
 * provider, exactly like the readiness event_lwip.c: static ops grouped in a
 * KlEventProvider, NO kl_event_*_builtin / kl_comp_ops_builtin symbols. It links cleanly
 * next to a STOCK libkeel (whose default backend already defines those _builtin symbols)
 * and is installed at runtime via kl_event_provider_lwip_raw() (KlHttpServerConfig.event_provider /
 * kl_event_ctx_init_ex). The always-linked driver+dispatch in the stock lib reach this
 * backend's primitives through loop->ops->completion.
 *
 * Division of labour (mirrors event_pollcomp.c, the SIMPLEST completion backend):
 *   - THIS TU defines the completion.h/completion_io.h BACKEND primitives:
 *       kl_internal_comp_drain / kl_internal_comp_prime_accepts / kl_internal_comp_post_{recv,send,accept,sendfile}
 *       / kl_internal_comp_cancel / kl_comp_post_udp_{recv,send}
 *   - completion_core.c defines the GENERIC tick + seam entry points on top of them:
 *       kl_internal_comp_run / kl_internal_http_comp_run / kl_internal_http_comp_resume /
 *       kl_internal_http_comp_post_read
 *
 * CAPABILITIES (IPv4, loopback): listen/accept + recv/send/sendfile completion for a TCP
 * server, an outbound TCP client connect, and a UDP datagram data-plane
 * (datagram over raw): SOCK_DGRAM sockets create a udp_pcb, kl_internal_comp_post_dgram_recv/send arm/send via
 * the glue, and the drain surfaces KL_COMP_DGRAM_RECV/SEND. The socket-provider primitives operate
 * on real tcp_pcb/udp_pcb handles via the glue. Unsupported operations fail EARLY and CLEARLY
 * (see the socket ops below): outbound connect on the READINESS path returns -1/ENOTSUP (the raw
 * client rides the completion post_connect), and non-IPv4 bind returns -1 (IPv4-only loopif). See
 * the Supported / Unsupported matrix in keel_lwip_raw.h.
 *
 * SEND: BOUNDED, zero-allocation send + backpressure + file send. kl_internal_comp_post_send translates
 * the response iovec into the seam-neutral KlLwrIoVec and hands it to the glue, which stores a
 * bounded COPY of the iov ARRAY (data referenced in place, small transient segments snapshotted)
 * and pumps it through a fixed PREALLOCATED per-conn TX window (KL_LWR_TX_WIN) across many
 * tcp_write/tcp_sent rounds honouring tcp_sndbuf (ERR_MEM = backpressure, resumed on tcp_sent).
 * kl_internal_comp_post_sendfile passes the head the same way and the glue preads the file body
 * chunk-by-chunk into that same window, never reading the file into memory whole. Transmit
 * memory is bounded by conn_cap * KL_LWR_TX_WIN, INDEPENDENT of response/file size, so response
 * size is unbounded-by-design. Either way the driver sees a SINGLE fully-completed KL_COMP_WRITE.
 * The NO_SYS=1 raw loop has no pollable OS fd, so KlEventLoop.fd is -1 (backend-private; no
 * shared code reads it).
 *
 * Header-clash seam discipline (preserved): this TU includes NO lwIP header; lwIP's
 * def.h redefines htons/ntohs and its arch.h typedefs ssize_t, which clash with the host
 * <sys/socket.h>/<netinet/in.h> that the KEEL socket seam below pulls in. All lwIP contact
 * goes through lwip_raw_glue.h (opaque void* pcb/netif + neutral KlLwrRecord), whose
 * implementation (lwip_raw_glue.c) is the lwIP-only TU.
 *
 * BYO lwIP (LWIP_DIR), NO_SYS=1 build (lwipopts_raw.h). See integrations/platform/lwip/Makefile.
 *
 * SPDX-License-Identifier: MIT
 */
#include <keel/event.h>
#include <keel/event_ctx.h>    /* KlEventCtx: kl_internal_comp_drain reaches loop._backend */
#include <keel/stream_detail.h>     /* KlStream layout: fd / ctx (opt-in, unstable provider detail) */
#include <keel/http_server.h>       /* KlHttpServer: listen_fd (prime accepts) */
#include <keel/allocator.h>    /* kl_malloc / kl_free */
#include <keel/sockaddr.h>     /* KlSockAddr marshalling at the seam boundary */
#include <keel/datagram.h>     /* KlDatagramOps (datagram data-plane) */
#include "keel_lwip_raw.h"     /* kl_event_provider_lwip_raw / kl_socket_provider_lwip_raw */
#include "lwip_raw_glue.h"     /* the lwIP seam (no lwIP types) */
#include "socket.h"            /* KlSocketProvider + KL_SOCK_CAP_OVERLAPPED (src/) */
#include "completion.h"        /* the abstract completion axis this TU implements (src/) */
#include "completion_io.h"         /* kl_internal_comp_post_dgram_* decls */
#include "completion_life.h"     /* kl_internal_comp_life_release: drop the caller-transferred ref */

#include <string.h>
#include <time.h>
#include <errno.h>       /* ENOTSUP / EOPNOTSUPP for the fail-early connect */

/* One lwIP tick's bounded idle wait when no completions are ready, in nanoseconds.
 * The mainloop must keep turning to drive sys_check_timeouts()/netif_poll() even with
 * nothing pending, so a caller timeout is honoured as a coarse sleep (there is no fd to
 * block on in NO_SYS=1). 1 ms matches the spike's tick granularity. */
#define KL_LWR_TICK_SLEEP_NS  1000000L
#define KL_LWR_NS_PER_MS      1000000L
/* The longest idle sleep in one drain: lwIP's timers (sys_check_timeouts) only run between drains,
 * so a long caller timeout is served as several short sleeps, never one that freezes the stack. */
#define KL_LWR_MAX_SLEEP_MS   10

/* Stack buffer size for one drain's worth of glue records (bounded by the caller's `max`,
 * which completion_core.c caps at KL_COMP_MAX_EVENTS = 64). */
#define KL_LWR_MAX_DRAIN  64

/* Per-loop backend state stashed in loop->_backend. All connection state, including the
 * recv-arm flag and the per-conn pending completions, lives in the glue's per-context/
 * per-conn slots (fix #2: ONE authoritative capacity, conn_cap == max_connections). The
 * backend no longer carries a separate armed table. `lwrctx` is the opaque KlLwrCtx the glue
 * owns; the backend threads it through every glue call so no lwIP state is global here. */
typedef struct {
    KlAllocator     *alloc;
    void            *lwrctx;   /* opaque KlLwrCtx (glue-owned; carries loopif + conn slots) */
    void            *loopif;   /* cached loop netif (kl_lwr_ctx_loopif) for the tick */
    int              primed;   /* accept backlog primed (idempotent latch) */
} KlLwrState;

/* ── recv-arming ───────────────────────────────────────────────────────────────
 * lwIP recv is passive: the tcp_recv callback retains received pbufs in the owning conn's slot
 * whenever data arrives. But the completion contract is pull-shaped; the driver posts one recv
 * (kl_internal_comp_post_recv) and expects exactly one READ. So the backend gates: a READ is surfaced to
 * the driver only when the owning conn is recv-armed (a per-conn slot flag, kl_lwr_conn_arm),
 * and arming is consumed on delivery (kl_lwr_conn_disarm). Because the arm flag lives in the
 * slot (fix #2), its capacity IS the slot capacity; no second, smaller limit. The drain
 * enumerates armed-and-ready conns by asking the glue (kl_lwr_next_readable), so the backend
 * needs no conn list of its own and stays lwIP-free. */

/* ── KlEventLoop lifecycle ─────────────────────────────────────────────
 * Pure-provider form: these are static lwr_ev_* ops referenced only by the
 * KlEventOps literal below (which the KlEventProvider hangs off). No kl_event_*_builtin
 * surface; the backend is reached at runtime via loop->ops, never the compiled-in
 * default path. Mirrors event_lwip.c. */

/* Default per-conn slot capacity when the loop is created without a server (a standalone
 * KlEventCtx tick). A server sizes it AUTHORITATIVELY to KlHttpServerConfig.max_connections at prime
 * (kl_lwr_ctx_ensure_cap). Matches KEEL's default max_connections so a default server needs no
 * regrow. */
#define KL_LWR_DEFAULT_CONN_CAP 256

static int lwr_ev_init(KlEventLoop *loop) {
    KlLwrState *st = kl_malloc(loop->alloc, sizeof(*st));
    if (!st) return -1;
    memset(st, 0, sizeof(*st));
    st->alloc = loop->alloc;
    /* Create the glue's per-context state (fix #5: no global lwIP state in the backend). This
     * brings up NO_SYS=1 lwIP + the loopback netif and allocates the conn-slot table through
     * KlAllocator. Rejects a 2nd simultaneous ctx (NO_SYS=1 single-stack invariant). */
    st->lwrctx = kl_lwr_ctx_create(loop->alloc, KL_LWR_DEFAULT_CONN_CAP);
    if (!st->lwrctx) { kl_free(loop->alloc, st, sizeof(*st)); return -1; }
    st->loopif = kl_lwr_ctx_loopif(st->lwrctx);
    loop->_backend = st;
    return 0;
}

/* SERVER connection I/O is driven by posted completions (recv/send via the tcp_* callbacks), not
 * readiness watches, so for server conns add/mod/del are inert, matching the IOCP model.
 *
 * CLIENT data plane, however, rides a readiness watcher: the async KlHttpClient arms a
 * KL_EVENT_WRITE/READ watcher on its connect pcb for the send/recv phase (it has no KlHttpConn, so it
 * cannot use the server-side completion post path). Since a NO_SYS=1 raw loop has no pollable fd,
 * add/mod RECORD the armed watcher (fd == the client's handle; udata == the tagged KlWatcher) into
 * the glue's client slot, and lwr_comp_drain relays it as KL_COMP_WATCHER when the connection is
 * writable/readable. The recording is a no-op for a non-client (server) connection. This keeps the
 * client's readiness-shaped I/O working over the raw loop without any lwIP type reaching the HTTP
 * client, the design doc's "reach the backend only through the completion contract + the tagged
 * watcher". The mask is passed through as KlEventMask (numerically == the KL_LWR_EV_* seam bits,
 * asserted below). */
_Static_assert((unsigned)KL_EVENT_READ  == KL_LWR_EV_READ,  "KlEventMask READ must match seam bit");
_Static_assert((unsigned)KL_EVENT_WRITE == KL_LWR_EV_WRITE, "KlEventMask WRITE must match seam bit");

static int lwr_ev_add(KlEventLoop *loop, KlSocketHandle fd, KlEventMask mask, void *udata) {
    KlLwrState *st = loop ? loop->_backend : NULL;
    if (st && kl_handle_valid(fd))
        kl_lwr_client_watch(st->lwrctx, (void *)fd, (unsigned)mask, udata);
    return 0;
}
static int lwr_ev_mod(KlEventLoop *loop, KlSocketHandle fd, KlEventMask mask, void *udata) {
    KlLwrState *st = loop ? loop->_backend : NULL;
    if (st && kl_handle_valid(fd))
        kl_lwr_client_watch(st->lwrctx, (void *)fd, (unsigned)mask, udata);
    return 0;
}
static int lwr_ev_del(KlEventLoop *loop, KlSocketHandle fd) {
    KlLwrState *st = loop ? loop->_backend : NULL;
    if (st && kl_handle_valid(fd))
        kl_lwr_client_unwatch(st->lwrctx, (void *)fd);
    return 0;
}

/* A completion loop drives via kl_internal_comp_drain (the completion seam), not this readiness
 * wait: defined only because the KlEventLoop API requires it (same as event_pollcomp).
 * A NO_SYS=1 raw loop cannot block on an fd, so a positive timeout is a coarse sleep. */
static int lwr_ev_wait(KlEventLoop *loop, KlEvent *out, int max, int timeout_ms) {
    (void)loop; (void)out; (void)max;
    if (timeout_ms > 0) {
        struct timespec sl = { timeout_ms / 1000, (long)(timeout_ms % 1000) * KL_LWR_NS_PER_MS };
        nanosleep(&sl, NULL);
    }
    return 0;
}

static void lwr_ev_close(KlEventLoop *loop) {
    KlLwrState *st = loop->_backend;
    if (!st) return;
    /* Destroy the glue ctx: frees every per-conn rx pbuf chain + send buffer, closes the
     * listener, and CLEARS the single-active-ctx guard so a subsequent (sequential) ctx can be
     * created. The lwIP core (loop netif + timer wheel) persists process-globally (no
     * lwip_deinit in NO_SYS=1) but carries no per-ctx state. */
    kl_lwr_ctx_destroy(st->lwrctx);
    kl_free(st->alloc, st, sizeof(*st));
    loop->_backend = NULL;
}

/* Completion loop over lwIP-raw. COMPLETION makes the capability negotiation
 * (kl_internal_caps_compatible) require an OVERLAPPED socket provider: kl_socket_provider_lwip_raw
 * below. NOT native-fd: the raw loop has no OS descriptor to poll. */
static unsigned lwr_ev_caps(const KlEventLoop *loop) {
    (void)loop;
    return KL_EVENT_CAP_COMPLETION;
}

static const struct KlSocketProvider *lwr_ev_native_provider(const KlEventLoop *loop) {
    (void)loop;
    return kl_socket_provider_lwip_raw();
}

/* ── Runtime KlEventProvider packaging (parallel to event_lwip.c) ────────────── */
/* The completion sub-vtable is defined below (after the completion primitives); forward-
 * declare it so the KlEventOps literal can carry it: a runtime-injected lwip-raw
 * provider then advertises the completion axis too. */
static const KlCompletionOps lwip_raw_completion_ops;
static const KlEventOps lwip_raw_event_ops = {
    .init = lwr_ev_init, .add = lwr_ev_add, .mod = lwr_ev_mod,
    .del = lwr_ev_del, .wait = lwr_ev_wait, .close = lwr_ev_close,
    .caps = lwr_ev_caps, .native_provider = lwr_ev_native_provider,
    .completion = &lwip_raw_completion_ops,
};
static const KlEventProvider lwip_raw_event_provider = { &lwip_raw_event_ops, "lwip-raw" };

const KlEventProvider *kl_event_provider_lwip_raw(void) { return &lwip_raw_event_provider; }

/* ── Overlapped socket provider ─────────────────────────────────────────────────
 * Handles: a TCP socket (an outbound client, or a listener until listen) and an ACCEPTED
 * connection are glue slot handles (index + generation, see lwip_raw_glue.h), never their pcb:
 * lwIP reuses a freed pcb's address for the next tcp_new or accept, and a close, cancel, send or
 * peek by a dead connection's pcb pointer would reach the new one. The relocated listen pcb and
 * datagram sockets are their tcp_pcb * / udp_pcb * cast to KlSocketHandle. Every op below routes
 * a handle to the glue, which tells the kinds apart (a handle is odd, a pcb is not).
 *
 * IPv4-only. The socket lifecycle (tcp_new/bind/listen/close as
 * socket/bind/listen/close; get_local_addr for the bound-port readback) rides real tcp_pcb
 * handles via the glue. Data-plane I/O (recv/send) goes through the completion post path, not
 * these ops, so send/recv are no-op errors. Two ops fail EARLY + CLEARLY because this backend
 * cannot support them: `connect` (outbound client, server-only, returns -1/ENOTSUP) and a
 * non-IPv4 `bind` (the loopif is IPv4, returns -1). `accept` returns KL_INVALID_SOCKET because
 * accepts arrive via the tcp_accept callback → drain, not this pull op. Control-plane no-ops
 * (set_nonblocking etc.) succeed because a raw pcb needs no fcntl-style setup. `shutdown` is
 * unsupported (-1, best-effort by contract) rather than left NULL, which would fall back to the
 * host shutdown() on a value that is not a host descriptor. */
static int lwr_sock_shutdown(void *c, KlSocketHandle fd, KlShutdownHow how) {
    (void)c; (void)fd; (void)how;
#ifdef ENOTSUP
    errno = ENOTSUP;
#else
    errno = EOPNOTSUPP;
#endif
    return -1;
}
static int lwr_sock_noop_fd(void *c, KlSocketHandle fd) { (void)c; (void)fd; return 0; }
static void lwr_sock_void_fd(void *c, KlSocketHandle fd) { (void)c; (void)fd; }
static int lwr_sock_opt(void *c, KlSocketHandle fd, int on) { (void)c; (void)fd; (void)on; return 0; }

static KlSocketHandle lwr_sock_socket(void *c, int d, int t, int p) {
    (void)c; (void)d; (void)p;
    /* SOCK_DGRAM → a udp_pcb; anything else → a tcp_pcb. The glue tracks each in its own
     * slot table, so bind/close can later route to the right lwIP call via kl_lwr_is_udp. */
    void *h = (t == SOCK_DGRAM) ? kl_lwr_udp_new() : kl_lwr_tcp_new();
    return h ? (KlSocketHandle)h : KL_INVALID_SOCKET;
}

/* bind: marshal the neutral KlSockAddr's IPv4 bytes + port to the glue (which builds an
 * lwIP ip_addr_t). IPv4-ONLY: a non-IPv4 (e.g. IPv6) address is REJECTED with -1; the raw
 * backend's loopback netif is IPv4, so there is no IPv6 to bind. This is the explicit
 * unsupported-family fail-early gate. */
static int lwr_sock_bind(void *c, KlSocketHandle fd, const KlSockAddr *a) {
    (void)c;
    if (!a || kl_sockaddr_family(a) != KL_AF_INET) {   /* IPv6 unsupported */
        errno = EINVAL;
        return -1;
    }
    /* Route a datagram handle to udp_bind, a stream handle to tcp_bind. */
    int r = kl_lwr_is_udp(kl_lwr_active_ctx(), (void *)fd)
                ? kl_lwr_udp_bind((void *)fd, a->u.ip, kl_sockaddr_port(a))
                : kl_lwr_tcp_bind((void *)fd, a->u.ip, kl_sockaddr_port(a));
    if (r < 0) errno = EIO;                            /* lwIP's err_t does not reach errno */
    return r;
}

/* connect: UNSUPPORTED. lwip-raw is a SERVER-ONLY backend; no outbound connect. Fail EARLY
 * and CLEARLY (errno = ENOTSUP + return -1) so a KlHttpClient on this provider aborts deterministically
 * at connect rather than silently hanging. For an lwIP CLIENT, use the readiness socket-API lwIP
 * integration (kl_socket_provider_lwip / kl_event_provider_lwip in keel_lwip.h). */
static int lwr_sock_connect(void *c, KlSocketHandle fd, const KlSockAddr *a) {
    (void)c; (void)fd; (void)a;
#ifdef ENOTSUP
    errno = ENOTSUP;
#else
    errno = EOPNOTSUPP;   /* nearest portable equivalent */
#endif
    return -1;
}

/* listen: tcp_listen relocates the pcb (frees the passed-in one, returns a smaller LISTEN
 * pcb) and the glue arms the accept callback + tracks the relocated pcb, releasing the socket's
 * slot. http_server.c still holds the socket's now-stale handle in s->listen_fd;
 * kl_internal_comp_prime_accepts adopts the relocated pcb (kl_lwr_listen_pcb) so close() later targets the
 * live listener (a close through the stale handle would be a no-op). */
static int lwr_sock_listen(void *c, KlSocketHandle fd, int backlog) {
    (void)c; (void)backlog;
    return kl_lwr_tcp_listen(kl_lwr_active_ctx(), (void *)fd) ? 0 : -1;
}

static KlSocketHandle lwr_sock_accept(void *c, KlSocketHandle fd, KlSockAddr *peer) {
    (void)c; (void)fd; (void)peer;
    return KL_INVALID_SOCKET;   /* accept arrives via the tcp_accept callback → drain */
}

static int lwr_sock_close(void *c, KlSocketHandle fd) {
    (void)c;
    if (!kl_handle_valid(fd)) return 0;
    /* Route a datagram handle to udp_remove, a stream handle to tcp_close. */
    if (kl_lwr_is_udp(kl_lwr_active_ctx(), (void *)fd))
        kl_lwr_udp_close(kl_lwr_active_ctx(), (void *)fd);
    else
        kl_lwr_tcp_close(kl_lwr_active_ctx(), (void *)fd);
    return 0;
}

static int lwr_sock_getaddr(void *c, KlSocketHandle fd, KlSockAddr *out) {
    (void)c;
    if (!out || !kl_handle_valid(fd)) { errno = EIO; return -1; }   /* a failure, never a stale errno */
    /* Datagram handle → udp local port; stream handle → tcp local port. */
    uint16_t port = kl_lwr_is_udp(kl_lwr_active_ctx(), (void *)fd)
                        ? kl_lwr_udp_local_port((void *)fd)
                        : kl_lwr_tcp_local_port((void *)fd);
    /* Loopback IPv4: the address family/port is all callers read (bound_port). */
    static const uint8_t lo[4] = { 127, 0, 0, 1 };
    return kl_sockaddr_from_ipv4(out, lo, port);
}

static int lwr_sock_soerror(void *c, KlSocketHandle fd, int *out_err) {
    (void)c; (void)fd; if (out_err) *out_err = 0; return 0;
}

/* Return -1 with errno = EAGAIN; the client's io_read/io_write treat EAGAIN as "re-arm the
 * readiness watcher" (which, on the raw loop, means the drain relays it again when ready). */
static kl_ssize_t lwr_io_eagain(void) {
#ifdef EAGAIN
    errno = EAGAIN;
#else
    errno = EWOULDBLOCK;
#endif
    return -1;
}

/* Return -1 with errno = EIO: a hard failure. This provider has no io_status op, so Keel classifies
 * its failures from errno; a -1 that left errno alone would be read as whatever the previous call
 * left there (an EAGAIN, say: a retry instead of a failure). */
static kl_ssize_t lwr_io_fail(void) {
    errno = EIO;
    return -1;
}

/* CLIENT send: route to the glue's real client send. Server conns never call this (server
 * I/O rides the completion post path), so a non-client handle falls through to a hard error.
 * `would_block` (no tcp_sndbuf headroom / ERR_MEM) maps to EAGAIN so the client re-arms the WRITE
 * watcher. A short write (chunk < n) is a normal partial send; the client loops. */
static kl_ssize_t lwr_sock_send(void *c, KlSocketHandle fd, const void *b, size_t n) {
    (void)c;
    if (!kl_handle_valid(fd)) return lwr_io_fail();
    void *lctx = kl_lwr_active_ctx();
    int wb = 0;
    long r = kl_lwr_client_send(lctx, (void *)fd, b, n, &wb);
    /* r<0 = not a connected CLIENT handle. The completion-TLS handshake flush (comp_tls_flush)
     * sends server ciphertext through this same socket send op on a SERVER-accepted connection's
     * handle; route that to the server sync-send. If neither claims the handle it is a genuine
     * hard error. */
    if (r < 0) {
        r = kl_lwr_srv_sync_send(lctx, (void *)fd, b, n, &wb);
        if (r < 0) return lwr_io_fail();
    }
    if (r == 0 && wb) return lwr_io_eagain();
    return (kl_ssize_t)r;
}

/* CLIENT recv: route to the glue's real client recv (drains the retained rx queue). Returns
 * 0 on peer close (EOF), >0 bytes, or EAGAIN when connected with no data yet. */
static kl_ssize_t lwr_sock_recv(void *c, KlSocketHandle fd, void *b, size_t n) {
    (void)c;
    if (!kl_handle_valid(fd)) return lwr_io_fail();
    int wb = 0;
    long r = kl_lwr_client_recv(kl_lwr_active_ctx(), (void *)fd, b, n, &wb);
    if (r < 0) return wb ? lwr_io_eagain() : lwr_io_fail();
    return (kl_ssize_t)r;   /* 0 = EOF, >0 = bytes */
}

/* recv_peek: an honest, non-consuming peek for a CLIENT handle (the pooled client's
 * test-on-borrow): the bytes at the front of its retained rx queue, 0 once the peer closed with
 * nothing queued, or would-block (EAGAIN) while it is open and idle. A server-accepted connection
 * has no peek here (its reads ride the completion post path): a failure (EIO), which the
 * suspended-op sweep reads as indeterminate. */
static kl_ssize_t lwr_sock_io(void *c, KlSocketHandle fd, void *b, size_t n) {
    (void)c;
    if (!kl_handle_valid(fd)) return lwr_io_fail();
    int wb = 0;
    long r = kl_lwr_client_peek(kl_lwr_active_ctx(), (void *)fd, b, n, &wb);
    if (r < 0) return wb ? lwr_io_eagain() : lwr_io_fail();
    return (kl_ssize_t)r;
}

/* ── Datagram data-plane (KlDatagramOps) ────────────────────────────────────
 * On a COMPLETION loop, udp.c drives recv/send through the completion primitives
 * (kl_internal_comp_post_dgram_recv/send), NOT these ops, so send/recv are fail-stubs (the readiness /
 * source-pinned / TOS path that would call them never runs on this loop). The ONE op the machine
 * needs at init is configure(): kl_datagram_socket_init calls it to set socket options + learn which
 * per-datagram capture options (pktinfo/GRO/TOS) the stack accepted. For the raw loopback stack
 * NONE are supported, so configure accepts nothing and returns 0 (no KL_DGRAM_RX_* bits); the
 * machine then runs with pktinfo/GRO/TOS all off, exactly matching a stack without them.
 * set_tos/mcast_membership/batch are unsupported (NULL / -1). All are neutral (fd + KlSockAddr). */
static uint32_t lwr_dg_configure(void *ctx, KlSocketHandle fd, int family,
                                 const struct KlDatagramSocketConfig *cfg) {
    (void)ctx; (void)fd; (void)family; (void)cfg;
    return 0;   /* loopback: no pktinfo/GRO/TOS capture; accept nothing */
}
static kl_ssize_t lwr_dg_send(void *ctx, KlSocketHandle fd, const void *data, size_t len,
                              const KlSockAddr *dest, const KlSockAddr *src, int tos) {
    (void)ctx; (void)fd; (void)data; (void)len; (void)dest; (void)src; (void)tos;
    return -1;   /* completion loop uses kl_internal_comp_post_dgram_send, not this readiness-path send */
}
static kl_ssize_t lwr_dg_recv(void *ctx, KlSocketHandle fd, void *buf, size_t buflen,
                              KlSockAddr *src, KlDgramRxMeta *meta) {
    (void)ctx; (void)fd; (void)buf; (void)buflen; (void)src; (void)meta;
    return -1;   /* completion loop uses kl_internal_comp_post_dgram_recv → drain, not this recv */
}
static const KlDatagramOps lwip_raw_dgram_ops = {
    .send = lwr_dg_send, .recv = lwr_dg_recv,
    .send_gso = NULL, .configure = lwr_dg_configure,
    .set_tos = NULL, .mcast_membership = NULL,
    .rx_batch_new = NULL, .tx_batch_new = NULL,
    .rx_batch_free = NULL, .tx_batch_free = NULL,
    .recv_batch = NULL, .send_batch = NULL,
};

static const KlSocketOps lwip_raw_sock_ops = {
    .set_nonblocking = lwr_sock_noop_fd, .set_blocking = lwr_sock_noop_fd,
    .set_cloexec = lwr_sock_void_fd, .set_nosigpipe = lwr_sock_void_fd,
    .set_reuseaddr = lwr_sock_opt, .set_reuseport = lwr_sock_opt,
    .set_ipv6only = lwr_sock_opt, .set_tcp_nodelay = lwr_sock_opt,
    .set_cork = lwr_sock_opt,
    .socket = lwr_sock_socket, .connect = lwr_sock_connect, .bind = lwr_sock_bind,
    .listen = lwr_sock_listen, .accept = lwr_sock_accept, .close = lwr_sock_close,
    .get_local_addr = lwr_sock_getaddr, .get_so_error = lwr_sock_soerror,
    .send = lwr_sock_send, .recv = lwr_sock_recv, .recv_peek = lwr_sock_io,
    .shutdown = lwr_sock_shutdown,
    .writev = NULL, .sendfile = NULL, .destroy = NULL,
    .name = "lwip-raw",
};

/* Advertise KL_SOCK_CAP_DATAGRAM + the datagram ops, so kl_datagram_socket_init accepts this provider
 * (udp_dg() non-NULL) and a KlDatagram runs over the raw completion loop. */
static const KlSocketProvider lwip_raw_provider = {
    &lwip_raw_sock_ops, NULL, KL_SOCK_CAP_OVERLAPPED | KL_SOCK_CAP_DATAGRAM, &lwip_raw_dgram_ops,
};

const KlSocketProvider *kl_socket_provider_lwip_raw(void) { return &lwip_raw_provider; }

/* ── completion.h backend primitives ─────────────────────────────────────────── */


/* Returns 0 = AUTONOMOUS accept model: accepts arrive via the passive tcp_accept
 * callback and surface through drain's per-slot scan (below), bounded by the per-conn slot table
 * (sized to max_connections == pool capacity), NOT by posted ops. No completion KlListener is
 * installed; this one-time setup latches the relocated listen pcb. */
static int lwr_comp_prime_accepts(struct KlEventCtx *ctx, KlSocketHandle listen_fd) {
    if (!ctx) return -1;
    (void)listen_fd;   /* lwIP relocates + adopts its own listen pcb below (writes s->listen_fd) */
    /* Neutral accept ops. lwIP is an AUTONOMOUS backend that needs s->config + MUTATES
     * s->listen_fd, so this integration adapter recovers the owning KlHttpServer from its embedded
     * event ctx via containerof (integrations may know KlHttpServer; only src/ substrate must not). */
    KlHttpServer *s = (KlHttpServer *)((char *)ctx - offsetof(KlHttpServer, ev));
    KlLwrState *st = s->ev.loop._backend;
    if (st->primed) return 0;
    /* fix #2: unify capacity on the AUTHORITATIVE Keel limit. Size the glue's per-conn slot
     * table to max_connections (the same value that sizes s->pool) so arm/slot/accept capacity
     * are ONE number; no second, smaller limit. Grown here (before any accept); a default
     * server needs no regrow (both default to KL_HTTP_SERVER_DEFAULT_MAX_CONNS). Fails init with a clear
     * error if the slot table can't be sized to the requested capacity. */
    int cap = s->config.max_connections;
    if (cap > 0 && kl_lwr_ctx_ensure_cap(st->lwrctx, cap) < 0) return -1;
    st->primed = 1;
    /* tcp_listen relocated the listen pcb (freeing the one http_server.c bound); adopt the live
     * handle so s->listen_fd is valid for the eventual close (kl_internal_http_server_close_listener). */
    void *lp = kl_lwr_listen_pcb(st->lwrctx);
    if (lp) s->listen_fd = (KlSocketHandle)lp;
    /* The accept callback was armed by tcp_listen; accepts surface KL_LWR_ACCEPT via the drain's
     * per-slot scan. Nothing more to post (passive raw accept). */
    return 0;
}

static int lwr_comp_post_accept(struct KlEventCtx *ctx) {
    /* Passive raw accept: the tcp_accept callback keeps the backlog filled on its own;
     * no per-accept op to re-post (unlike pollcomp's one accept op). Idempotent no-op. */
    (void)ctx;
    return 0;
}

/* Post one async receive: raw recv is passive (the tcp_recv callback retains received pbufs in
 * the conn's slot), so "posting" associates the owning conn with its pcb (first call) and arms
 * the slot; the READ surfaces via drain when data (or peer-close) arrives. fix #2: arming is a
 * per-conn slot flag; kl_lwr_conn_arm returns non-zero if the pcb has NO slot (a conn that was
 * accepted must always have a slot; if not, the driver closes it rather than leaving it
 * accepted-but-unable-to-receive). */
static int lwr_comp_post_recv(KlStream *stream, void *buf, size_t cap) {
    if (!buf || cap == 0) return -1;
    KlLwrState *st = stream->ctx->loop._backend;
    if (!kl_handle_valid(stream->fd)) return -1;
    kl_lwr_set_owner(st->lwrctx, (void *)stream->fd, stream);   /* recv/sent/err callbacks tag this stream */
    if (kl_lwr_conn_arm(st->lwrctx, (void *)stream->fd, buf, cap) != 0) return -1;
    return 0;
}

/* Post one async send of the (already-serialized) response iovec. NO allocation, NO
 * whole-payload copy: translate the driver's KlIoVec array into the seam-neutral KlLwrIoVec and
 * hand it to the glue, which stores a BOUNDED copy of the iov ARRAY and pumps the referenced-in-
 * place segments through a fixed preallocated per-conn TX window across many tcp_write/tcp_sent
 * rounds (tcp_sndbuf backpressure). The driver sees a SINGLE KL_COMP_WRITE only once the WHOLE
 * payload is acknowledged; response size is UNBOUNDED-by-design (bounded transmit memory; the
 * old 16 MiB KL_LWR_POST_SEND_MAX cap is gone).
 *
 * The iov DATA is referenced in place and MUST stay valid until the KL_COMP_WRITE. That holds:
 * comp_send_response (completion_core.c) builds the iovec from the live c->res segments
 * (res->hdr_buf, res->body) + static literals + a small stack Content-Length scratch (`cl_buf`);
 * the driver cannot reset c->res until comp_on_write. The glue snapshots any segment <= 256 B
 * (which covers cl_buf) into a preallocated head buffer, so even the transient scratch is safe.
 *
 * The translation array is a fixed KL_LWR_MAX_SEND_IOV stack buffer (the driver caps the iovec
 * at 7); no heap, no per-send allocation. */
#define KL_LWR_MAX_SEND_IOV 8
static int lwr_comp_post_send(KlStream *stream, const KlIoVec *iov, int iovcnt, size_t total) {
    (void)total;
    if (!kl_handle_valid(stream->fd)) return -1;
    if (iovcnt < 0 || iovcnt > KL_LWR_MAX_SEND_IOV) return -1;
    KlLwrIoVec lv[KL_LWR_MAX_SEND_IOV];
    for (int i = 0; i < iovcnt; i++) { lv[i].base = iov[i].base; lv[i].len = iov[i].len; }
    KlLwrState *st = stream->ctx->loop._backend;
    kl_lwr_set_owner(st->lwrctx, (void *)stream->fd, stream);   /* the WRITE's target */
    return kl_lwr_send_begin(st->lwrctx, (void *)stream->fd, lv, iovcnt);
}

/* Post one async file send: the serialized response head (`head_iov`) followed by
 * `count` bytes pread from file_fd. NO allocation, NO whole-file read: the head iov is passed
 * seam-neutrally (referenced in place / snapshotted like a buffered send) and the glue preads the
 * file body chunk-by-chunk into the same preallocated TX window (constant memory regardless of
 * file size). One KL_COMP_WRITE follows when the whole head+file is acked; a file read error
 * fails the WRITE (ok=0) so the driver closes. fd OWNERSHIP: the glue only READS
 * file_fd; the response layer closes res->file_fd (kl_http_response_reset/free), not here. */
static int lwr_comp_post_sendfile(KlStream *stream, const KlIoVec *head_iov, int head_n,
                          size_t head_total, int file_fd, uint64_t count) {
    (void)head_total;
    if (!kl_handle_valid(stream->fd)) return -1;
    if (head_n < 0 || head_n > KL_LWR_MAX_SEND_IOV) return -1;
    KlLwrIoVec lv[KL_LWR_MAX_SEND_IOV];
    for (int i = 0; i < head_n; i++) { lv[i].base = head_iov[i].base; lv[i].len = head_iov[i].len; }
    KlLwrState *st = stream->ctx->loop._backend;
    kl_lwr_set_owner(st->lwrctx, (void *)stream->fd, stream);   /* the WRITE's target */
    return kl_lwr_sendfile_begin(st->lwrctx, (void *)stream->fd, lv, head_n, file_fd, count);
}

/* Cancel pending ops on `fd` (idle-timeout sweep, a deferred release). Semantics mirror
 * event_pollcomp.c: the conn is released ONLY through completion events, so we do NOT free the
 * KlHttpConn here. Instead we abort the connection (kl_lwr_tcp_abort: marks the slot dead,
 * detaches callbacks so lwIP's internal tcp_err isn't re-entered, RSTs the peer). Every op posted
 * on it then completes on the next kl_internal_comp_drain: the send's WRITE fails, an armed recv's READ
 * fails, so the driver, which releases the conn after the last of them, always gets there. On a
 * connection that is already dead (or a stale handle) the abort is a no-op: its outstanding ops have
 * their failed completions owed already.
 *
 * A client's connect is the exception, as on pollcomp: it is dropped, not failed. Its result may
 * already be owed (the connect finished, or failed and left the slot dead, on a tick whose drain has
 * not reported it yet), and the abort does not clear that; kl_lwr_client_drop_connect does, so no
 * later drain reports a KL_COMP_CONNECT for a cancelled connect (the cancel requirement in
 * completion.h). The abort has detached the callbacks, so none can owe a new one. */
static void lwr_comp_cancel(struct KlEventCtx *ctx, KlSocketHandle fd) {
    KlLwrState *st = ctx ? ctx->loop._backend : NULL;
    if (!st || !kl_handle_valid(fd)) return;
    kl_lwr_tcp_abort(st->lwrctx, (void *)fd);
    kl_lwr_client_drop_connect(st->lwrctx, (void *)fd);
}

/* UDP datagram over the raw completion loop. udp.c drives these on a completion loop
 * (KL_EVENT_CAP_COMPLETION): post_dgram_recv arms one datagram recv on the udp pcb (surfaced as
 * KL_COMP_DGRAM_RECV via the drain when a datagram arrives), and post_dgram_send hands one datagram to
 * udp_sendto (surfaced as KL_COMP_DGRAM_SEND). The KlDgramCore* is the completion target; the udp pcb is
 * udp->fd. Raw recv is passive (the udp_recv callback retains datagrams into the glue's per-slot
 * ring), so "posting" a recv just associates the owner + arms the slot, mirroring the tcp recv-arm
 * model. IPv4-only (the loopif is IPv4). */
/* Ownership: the caller (udp.c / a facade) retained ONE token ref and TRANSFERRED it in the
 * descriptor. The lwIP GLUE keeps its OWN independent ref discipline (retain-at-arm/-send, transfer-at-
 * drain, release-at-close), so the transferred ref is redundant here: on a successful post the wrapper
 * RELEASES it (the glue's own ref carries the op); on failure it leaves it for the caller to release. */
static int lwr_comp_post_dgram_recv(struct KlEventCtx *ctx, const KlDgramRecvOp *rop) {
    KlLwrState *st = ctx->loop._backend;
    if (!st || !kl_handle_valid(rop->fd)) return -1;   /* caller releases its transferred ref */
    int rc = kl_lwr_udp_post_recv(st->lwrctx, (void *)rop->fd, rop->life);
    if (rc == 0) kl_internal_comp_life_release(rop->life);      /* glue took its own ref → drop the transferred one */
    return rc;
}
static int lwr_comp_post_dgram_send(struct KlEventCtx *ctx, const KlDgramSendOp *sop) {
    KlLwrState *st = ctx->loop._backend;
    if (!st || !kl_handle_valid(sop->fd)) return -1;   /* caller releases its transferred ref */
    /* Dest → raw IPv4 bytes + host-order port. A connected send (dest UNSPEC) is not exercised on
     * this loopback path; reject an unspecified/non-IPv4 dest fail-early. */
    if (!sop->dest) return -1;
    /* The raw provider is IPv4-only: a peer of another family is one this socket cannot use, for this
     * datagram only (the hosted providers report EAFNOSUPPORT). Drop it, keep the send side. */
    if (kl_sockaddr_family(sop->dest) != KL_AF_INET) return KL_COMP_POST_DROPPED;
    int rc = kl_lwr_udp_send(st->lwrctx, (void *)sop->fd, sop->life, sop->data, sop->len,
                             sop->dest->u.ip, kl_sockaddr_port(sop->dest));
    if (rc == 0) kl_internal_comp_life_release(sop->life);      /* glue took its own ref → drop the transferred one */
    if (rc == KL_LWR_UDP_SEND_DROPPED) return KL_COMP_POST_DROPPED;   /* this datagram only */
    return rc;
}

/* Cancel/retire seam. A SEND completes synchronously in the drain (no in-kernel op) → cancel
 * is a no-op. A RECV, however, is an armed op the KlDatagram close coordinator must see RETIRE: cancel
 * moves the armed recv to a context-owned pending TERMINAL the drain surfaces as an ok=0 completion
 * (kl_lwr_udp_cancel_recv), so recv_inflight retires. retire reports PENDING while that terminal is
 * queued, RETIRED once it has drained (or when there was nothing armed). lwIP never quarantines. Only
 * KlDatagram drives this (the removed UDP object never used cancel_dgram). */
static int lwr_comp_cancel_dgram(struct KlEventCtx *ctx, KlCompLife *life, KlDgramOpKind kind) {
    if (kind != KL_DGRAM_OP_RECV) return 0;   /* sends drain synchronously; nothing to cancel */
    KlLwrState *st = ctx ? ctx->loop._backend : NULL;
    if (st) kl_lwr_udp_cancel_recv(st->lwrctx, life);
    return 0;
}
static KlDgramRetireResult lwr_comp_retire_dgram(struct KlEventCtx *ctx, KlCompLife *life,
                                                 KlDgramOpKind kind, int *transport_err) {
    if (transport_err) *transport_err = 0;
    if (kind == KL_DGRAM_OP_RECV) {
        KlLwrState *st = ctx ? ctx->loop._backend : NULL;
        if (st && kl_lwr_udp_recv_pending(st->lwrctx, life)) return KL_DGRAM_RETIRE_PENDING;
    }
    return KL_DGRAM_RETIRE_RETIRED;
}

/* ── drain: one lwIP tick, then translate per-slot pending state into completion events ──
 * fix #4: there is no global completion ring. First tick lwIP (so the tcp_* callbacks update
 * per-slot state), then (a) drain per-slot ACCEPT/WRITE completions via kl_lwr_drain, and (b)
 * surface READs by scanning armed-and-ready slots via kl_lwr_next_readable. Both are bounded by
 * conn_cap, so nothing can overflow / be silently dropped. A dead connection gets one failed
 * completion per op it has posted: a WRITE in (a), a READ in (b). */
static int lwr_comp_drain(struct KlEventCtx *ctx, KlCompletionEvent *out, int max, int timeout_ms) {
    KlLwrState *st = ctx->loop._backend;

    /* One lwIP mainloop tick: sys_check_timeouts() (retransmit, TCP fast/slow,
     * TIME-WAIT) + netif_poll(loopif) (drain the loopback TX queue so raw callbacks fire).
     * The tcp_accept/tcp_recv/tcp_sent callbacks run inline here and update per-slot state. */
    kl_lwr_lwip_tick(st ? st->loopif : NULL);

    int count = 0;

    /* (a) ACCEPT / WRITE / CONNECT completions from the per-slot scan. */
    KlLwrRecord recs[KL_LWR_MAX_DRAIN];
    int rmax = max < KL_LWR_MAX_DRAIN ? max : KL_LWR_MAX_DRAIN;
    int nr = kl_lwr_drain(st->lwrctx, recs, rmax);
    for (int i = 0; i < nr && count < max; i++) {
        KlLwrRecord *r = &recs[i];
        KlCompletionEvent *ev = &out[count];
        memset(ev, 0, sizeof(*ev));

        if (r->kind == KL_LWR_ACCEPT) {
            ev->kind = KL_COMP_ACCEPT;
            ev->target = NULL;   /* ACCEPT: server recovered from ctx at dispatch */
            ev->ok = 1;
            ev->accepted_fd = (KlSocketHandle)r->accepted;
            /* ev->peer is left zeroed (KL_AF_UNSPEC = "unavailable"); the driver keys on
             * kl_sockaddr_family(&ev->peer). For loopback the peer address is unused by the
             * handler, so we don't synthesize one. */
            count++;
            continue;
        }

        if (r->kind == KL_LWR_CONNECT) {
            /* An outbound client connect finished. The consumer is the async KlHttpClient, not
             * the server driver; route it exactly like KL_COMP_WATCHER (the driver dispatches it
             * via kl_event_dispatch to the client's tagged connect watcher). r->owner carries the
             * tagged KlWatcher udata; the result is mask-encoded (KL_EVENT_WRITE = connected, 0 =
             * failed) matching pollcomp/io_uring, so the HTTP client's connect branch is unchanged. */
            ev->kind = KL_COMP_CONNECT;
            ev->target = r->owner;
            ev->ok = r->ok;
            ev->bytes = r->ok ? (size_t)KL_EVENT_WRITE : 0;
            count++;
            continue;
        }

        /* KL_LWR_WRITE: a completed send (ok=1) or a failed one (ok=0). The slot owner is the
         * neutral KlStream transport target (set in lwr_comp_post_recv/send), matching the KL_COMP_READ
         * path below and the src/ backends (pollcomp sets ev->target = op->stream for READ+WRITE).
         * This TU never depends on the (opaque) KlHttpConn layout. */
        KlStream *stream = r->owner;
        if (!stream) continue;
        ev->kind = KL_COMP_WRITE;
        ev->target = stream;
        ev->ok = r->ok;
        ev->bytes = r->nbytes;
        /* A failed WRITE (the conn died under the send: reset, abort) completes the SEND
         * only. A recv armed on the same conn is NOT disarmed: it completes with its own failed
         * READ below (this drain or a later one). The driver releases a connection only once
         * every op it posted has completed, so suppressing that READ would leak the conn. */
        count++;
    }

    /* (b) READs for armed conns whose retained rx queue has data (or whose peer closed). Raw
     * recv is passive; bytes accumulate in the glue's per-conn slot independent of when the
     * driver posts a recv, so a READ is delivered here once the conn is armed (kl_internal_comp_post_
     * recv), consuming the arming. Also handles the fast-client race where data arrived in the
     * same tick as the accept, before the recv was posted: picked up on the next drain once
     * comp_on_accept has posted it. */
    int cursor = 0;
    void *owner = NULL, *pcb = NULL, *recv_buf = NULL;
    size_t recv_cap = 0;
    int closed = 0;
    while (count < max && kl_lwr_next_readable(st->lwrctx, &cursor, &owner, &pcb,
                                               &recv_buf, &recv_cap, &closed)) {
        KlStream *stream = owner;
        KlCompletionEvent *ev = &out[count];
        memset(ev, 0, sizeof(*ev));
        ev->kind = KL_COMP_READ;
        ev->target = stream;
        if (closed == KL_LWR_READ_DATA) {
            /* Raw recv: copy up to `recv_cap` retained bytes into the caller-chosen `recv_buf`
             * (the HTTP adapter picked it, plaintext read_buf slice or the TLS ciphertext
             * scratch). No TLS/state knowledge here; comp_on_read feeds the ciphertext to the
             * engine for a TLS conn. Remaining staged bytes surface on the next armed recv. */
            size_t got = kl_lwr_take_staged(st->lwrctx, pcb, recv_buf, recv_cap);
            ev->ok = 1;
            ev->bytes = got;
        } else {
            /* No pending data. The KL_COMP_READ contract: the peer's FIN on a live conn is an
             * orderly end (ok=1, bytes 0); an error, a reset or a dead conn fails (ok=0). The
             * driver's comp_on_read closes on either (after any queued output, for the orderly
             * end) → conn release (once its last posted op completed) → sock.close →
             * kl_lwr_tcp_close, freeing the slot (for a dead slot just the slot, no UAF on the
             * freed pcb). */
            ev->ok = (closed == KL_LWR_READ_EOF) ? 1 : 0;
            ev->bytes = 0;
        }
        kl_lwr_conn_disarm(st->lwrctx, pcb);   /* consumed the recv: exactly one READ per arm */
        count++;
    }

    /* (c) CLIENT data-plane readiness relay: the async KlHttpClient armed a KL_EVENT_WRITE/READ
     * watcher on its socket handle (recorded via lwr_ev_add/mod). Surface KL_COMP_WATCHER for each
     * client connection whose armed condition is met (writable = sndbuf headroom; readable = rx
     * queued or peer-closed). The driver routes it via kl_event_dispatch to the client's watcher
     * (async_on_event → send/recv over the real client send/recv ops). Bounded by conn_cap. */
    int ccursor = 0;
    void *cwatcher = NULL;
    unsigned cmask = 0;
    while (count < max &&
           kl_lwr_next_client_ready(st->lwrctx, &ccursor, &cwatcher, &cmask)) {
        KlCompletionEvent *ev = &out[count];
        memset(ev, 0, sizeof(*ev));
        ev->kind = KL_COMP_WATCHER;
        ev->target = cwatcher;          /* tagged KlWatcher udata → kl_event_dispatch */
        ev->ok = 1;
        ev->bytes = (size_t)cmask;       /* the ready readiness mask (KL_EVENT_READ/WRITE) */
        count++;
    }

    /* (d) UDP datagram completions: the glue's udp slots surface inbound datagrams
     * (KL_LWR_DGRAM_RECV) + completed sends (KL_LWR_DGRAM_SEND). Translate each into KL_COMP_DGRAM_RECV /
     * KL_COMP_DGRAM_SEND targeting the KlDgramCore the machine posted. For a RECV, store the raw source
     * IPv4 bytes + port directly as the neutral KlSockAddr ev->peer (no native round-trip), and
     * point ev->buf at the glue's staged payload (valid until the next udp drain). */
    KlLwrUdpRecord urecs[KL_LWR_MAX_DRAIN];
    int urmax = (max - count) < KL_LWR_MAX_DRAIN ? (max - count) : KL_LWR_MAX_DRAIN;
    if (urmax > 0) {
        int nu = kl_lwr_udp_drain(st->lwrctx, urecs, urmax);
        for (int i = 0; i < nu && count < max; i++) {
            KlLwrUdpRecord *u = &urecs[i];
            KlCompletionEvent *ev = &out[count];
            memset(ev, 0, sizeof(*ev));
            /* Token path: the ref transferred glue-op → record → event; udp_comp_dispatch
             * recovers the owner via the token and releases the ref after dispatch. No ev->target. */
            ev->life = u->life;
            if (u->kind == KL_LWR_DGRAM_RECV) {
                ev->kind = KL_COMP_DGRAM_RECV;
                ev->ok = u->terminal ? 0 : 1;   /* a cancelled/terminal recv retires with no delivery */
                ev->bytes = u->len;
                ev->buf = (void *)u->data;
                ev->truncated = u->truncated;
                /* ev->peer is the neutral KlSockAddr directly; no native round-trip. */
                if (!u->terminal) (void)kl_sockaddr_from_ipv4(&ev->peer, u->src_ip, u->src_port);
            } else {   /* KL_LWR_DGRAM_SEND */
                ev->kind = KL_COMP_DGRAM_SEND;
                ev->ok = 1;
                ev->bytes = u->len;
            }
            count++;
        }
    }

    /* No fd to block on in NO_SYS=1; if nothing completed, honour a positive timeout as a
     * bounded sleep so a caller's run loop doesn't busy-spin. When events fired, return
     * immediately so the loop processes them promptly. */
    if (count == 0 && timeout_ms != 0) {
        int ms = (timeout_ms > 0 && timeout_ms < KL_LWR_MAX_SLEEP_MS) ? timeout_ms
                                                                       : KL_LWR_MAX_SLEEP_MS;
        long ns = (timeout_ms > 0) ? (long)ms * KL_LWR_NS_PER_MS : KL_LWR_TICK_SLEEP_NS;
        struct timespec sl = { 0, ns };
        nanosleep(&sl, NULL);
    }

    return count;
}

/* ── Completion sub-vtable ─────────────────────────────────────
 * This backend's completion primitives, grouped so the dispatch (completion_dispatch.c)
 * reaches them exclusively through the runtime lwip-raw provider
 * (loop->ops->completion, the only way this backend runs). Forward-declared above
 * so the KlEventOps literal carries it. Static: there is NO kl_comp_ops_builtin here; a
 * pure runtime provider never binds the compiled-in default path, so it links cleanly
 * next to a stock libkeel (whose readiness kl_comp_ops_builtin stub owns that symbol). */
/* Outbound connect (completion CONNECT contract; raw impl): drive tcp_connect via the
 * glue. `fd` is the client socket's handle (lwr_sock_socket == kl_lwr_tcp_new); marshal the
 * KlSockAddr's IPv4 bytes + port and hand the tagged watcher udata to the glue, which records it
 * on the socket's slot, tags tcp_arg (the handle) + tcp_err, and issues tcp_connect(pcb, ip, port,
 * connected_cb). On the later tick the connected_cb enqueues a per-slot pend_connect that
 * lwr_comp_drain surfaces as KL_COMP_CONNECT to `watcher_udata` (mask-encoded win/fail). IPv4-only
 * (the loopif is IPv4). */
static int lwr_comp_post_connect(struct KlEventCtx *ctx, KlSocketHandle fd,
                                 const KlSockAddr *addr, void *watcher_udata) {
    KlLwrState *st = ctx ? ctx->loop._backend : NULL;
    if (!st || !addr || !kl_handle_valid(fd)) return -1;
    if (kl_sockaddr_family(addr) != KL_AF_INET) return -1;   /* IPv6 unsupported (loopif is IPv4) */
    return kl_lwr_connect(st->lwrctx, (void *)fd, addr->u.ip, kl_sockaddr_port(addr),
                          watcher_udata);
}

static const KlCompletionOps lwip_raw_completion_ops = {
    lwr_comp_drain, lwr_comp_prime_accepts, lwr_comp_post_recv, lwr_comp_post_send,
    lwr_comp_post_accept, lwr_comp_post_sendfile, lwr_comp_cancel,
    lwr_comp_post_dgram_recv, lwr_comp_post_dgram_send,
    lwr_comp_cancel_dgram, lwr_comp_retire_dgram, lwr_comp_post_connect,
    NULL,   /* shutdown_accepts: autonomous accept model (never installs a listener): no-op */
    0,      /* send_max: no limit (a post of any size is taken) */
    NULL,   /* teardown_begin: nothing to fence */
};

/* Every object type this file places in memory obtained from a KlAllocator. */
KL_STATIC_ASSERT_ALLOC_ALIGN(KlLwrState);
