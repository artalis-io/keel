/*
 * event_iocp.c - IOCP: the Windows *implementation* of the completion event axis.
 * Compiled ONLY on Windows under `BACKEND=iocp` (Makefile selection).
 *
 * This TU is purely the platform layer: the KlEventLoop lifecycle over an IOCP
 * port, and the completion.h backend contract: post overlapped AcceptEx/WSARecv/
 * WSASend and drain GetQueuedCompletionStatusEx into platform-independent
 * KlCompletionEvent's. The connection-driving logic lives in the
 * platform-independent completion_core.c; the Win32/OVERLAPPED/WSA* mechanics
 * live only here, so a future io_uring-completion / POSIX-AIO backend implements the
 * same completion.h and reuses the driver unchanged. See docs/archive/phases/phase8b_iocp_breadth_design.md.
 */
#include <keel/event.h>
#include "diag_trace.h"
#include <keel/clock.h>
#include "event_builtin.h"
#include <keel/event_ctx.h>      /* KlEventCtx (->loop._backend): neutral accept/dgram ctx */
#include <keel/stream_detail.h>  /* KlStream layout: fd / alloc / ctx (recv/send/sendfile) */
#include "event_caps.h"
#include "socket.h"              /* KlSocketProvider + KL_SOCK_CAP_OVERLAPPED */
#include "sockaddr_native.h"     /* KlSockAddr -> Winsock sockaddr for the overlapped UDP send */
#include "completion.h"          /* the abstract axis this TU implements */
#include "completion_life.h"       /* stable-liveness token for completion ops (neutral) */
#include "completion_pipe.h"     /* named-pipe ReadFile/WriteFile seam (this TU implements it) */

#include "sockcompat.h"
#include "platform_socket.h"   /* kl_plat_socket_runtime_init: the PAL socket-runtime invariant */          /* winsock2.h */
#include <windows.h>             /* IOCP */
#include <mswsock.h>             /* AcceptEx / GetAcceptExSockaddrs / TransmitFile */
#include "udp_cmsg_win.h"        /* WSARecvMsg fetch + pktinfo parse: UDP local addr (shared) */
#include "dgram_recv_classify.h" /* platform-agnostic completed-recv classification (unit-tested) */
#include <io.h>                  /* _get_osfhandle (CRT fd → file HANDLE) */
#include <limits.h>              /* INT_MAX: the saturating watcher retry count */
#include <string.h>
#ifdef KEEL_IOCP_TEST_HOOKS
#include <stdlib.h>              /* getenv / strtol: TransmitFile chunk-cap test seam */
#endif

#define KL_IOCP_ACCEPT_BACKLOG 8
#define KL_IOCP_ADDR_LEN       (sizeof(struct sockaddr_storage) + 16)
/* TransmitFile's documented maximum bytes per single call (~2 GiB, MSDN). A larger file body
 * is sent as several offset-advancing TransmitFile chunks capped at this size, re-posted from
 * the KL_IOCP_SENDFILE completion (iocp_post_transmitfile_chunk). */
#define KL_IOCP_TRANSMITFILE_MAX 0x7FFFFFFEu
/* The longest single WSASend: WSABUF.len is a ULONG, so a send of 4 GiB or more would be truncated
 * (exactly 4 GiB to 0). A longer send goes out as several, by the partial-send re-post. */
#define KL_IOCP_SEND_MAX         0x7FFFF000u

struct KlIocpOp;
/* A registered readiness watch. The completion port cannot readiness-watch an
 * arbitrary fd, but the KlWatcher fds KEEL uses (the thread-pool wakeup) are loopback
 * sockets, so we post a persistent overlapped WSARecv: the wakeup write completes it,
 * surfacing a KL_COMP_WATCHER. Tracked so kl_event_del can cancel it. */
typedef struct KlIocpWatch {
    struct KlIocpWatch *next;
    SOCKET              fd;
    struct KlIocpOp    *op;   /* the pending WSARecv op */
} KlIocpWatch;

/* A tracked in-flight ConnectEx op. Tracked so iocp_comp_cancel(fd) can mark the
 * client's connect op aborted before the client frees its (detached) watcher + closes the
 * socket; the aborted completion is then dropped in the drain instead of dispatching
 * against freed memory. (The IOCP backend doesn't otherwise track conn ops; connect is the
 * one op with no KlHttpConn owner.) */
typedef struct KlIocpConnect {
    struct KlIocpConnect *next;
    SOCKET                fd;
    struct KlIocpOp      *op;
} KlIocpConnect;

/* In-flight AcceptEx tracker. AcceptEx PRE-creates its accept socket (op->accept_sock)
 * before the op completes; tracking every posted accept lets kl_event_close_builtin() forcibly
 * reclaim the ones a (delayed/failed) cancellation never retired (closing the pre-created socket
 * and freeing the op), so teardown never leaks an accept socket or op. Mirrors KlIocpConnect. */
typedef struct KlIocpAccept {
    struct KlIocpAccept *next;
    struct KlIocpOp     *op;
} KlIocpAccept;

typedef struct {
    HANDLE                    port;
    LPFN_ACCEPTEX             acceptex;
    LPFN_GETACCEPTEXSOCKADDRS get_sockaddrs;
    int                       started;
    int                       accept_family;
    SOCKET                    listen_fd;   /* stored at prime; drain is ctx-scoped */
    KlIocpWatch              *watches;     /* registered readiness watches */
    KlIocpConnect            *connects;    /* in-flight ConnectEx ops */
    KlIocpAccept             *accepts;     /* in-flight AcceptEx ops */
    struct KlIocpOp          *ops;         /* global registry of ALL outstanding ops */
    int                       quiescing;   /* teardown: drain must not re-post any op */
    KlAllocator              *alloc;
    /* Registration identity (see "Watch ownership"): the handles this port associated itself, each
     * with the serial of that association. ERROR_INVALID_PARAMETER from CreateIoCompletionPort says
     * only "associated with SOME port"; a handle is taken to be on this one only if it is here. */
    struct KlIocpAssoc       *assoc;
    size_t                    assoc_cap;   /* power of two (0 = not allocated) */
    size_t                    assoc_n;
    uint64_t                  assoc_serial;
    /* Owner tag every op carries (op->owner / op->owner_gen): a packet this port dequeues for an op
     * it does not own (another loop's probe that reached it) is dropped untouched. gen is unique per
     * state in the process, so a new state at a freed one's address does not match its ops. */
    uint64_t                  gen;
    /* The ctx this loop is driven by, learned at the first drain (every watcher dispatch comes from
     * one), so kl_event_mod can tell the re-arm of an unchanged registration (ctx->rearming) from
     * a new registration. NULL for a loop never drained through a ctx. */
    const KlEventCtx         *ctx;
} KlIocpState;

typedef struct KlIocpAssoc {
    SOCKET   s;
    uint64_t serial;   /* 0 = empty slot */
} KlIocpAssoc;

typedef enum {
    KL_IOCP_ACCEPT, KL_IOCP_READ, KL_IOCP_WRITE, KL_IOCP_SENDFILE,
    KL_IOCP_DGRAM_RECV, KL_IOCP_DGRAM_SEND,
    KL_IOCP_WATCHER,                           /* WSARecv on a KlWatcher socket */
    KL_IOCP_CONNECT,                           /* ConnectEx outbound connect */
    KL_IOCP_PIPE_READ, KL_IOCP_PIPE_WRITE,     /* ReadFile / WriteFile on a named-pipe HANDLE */
    KL_IOCP_PIPE_ACCEPT                        /* ConnectNamedPipe on a server pipe instance */
} KlIocpOpType;

/* One in-flight overlapped op. `ov` MUST be first (CONTAINING_RECORD round-trip). */
typedef struct KlIocpOp {
    OVERLAPPED    ov;
    KlIocpOpType  type;
    KlAllocator  *alloc;
    KlStream     *stream;                      /* READ / WRITE / SENDFILE target (raw transport) */
    /* Datagram ops (DGRAM_RECV/_SEND): the transport-neutral stable-liveness token, retained at post
     * so the op NEVER dereferences the transport owner afterwards (the owner may be freed while this op is in
     * flight). The recv buffer + capacity + pktinfo flag are COPIED at post (buf/buflen/dg_pktinfo) so
     * the completion touches only the op; op_sock already carries the socket (CancelIoEx / GetOverlappedResult). */
    KlCompLife  *life;
    void         *buf;                         /* UDP_RECV: receive buffer (pinned by `life`) */
    size_t        buflen;                      /* UDP_RECV: capacity at post time */
    int           dg_pktinfo;                  /* UDP_RECV: capture pktinfo local addr */
    SOCKET        accept_sock;                 /* ACCEPT */
    char          accept_buf[2 * KL_IOCP_ADDR_LEN];  /* ACCEPT: local+remote addr */
    struct sockaddr_storage src;               /* UDP_RECV: source addr (WSARecvMsg name) */
    int           src_len;                     /* UDP_RECV: source addr length */
    WSAMSG        umsg;                         /* UDP_RECV: WSARecvMsg header (name + buf + control) */
    WSABUF        ubuf;                         /* UDP_RECV: single recv iovec into dg->recv_buf */
    /* _Alignas: typed WSACMSGHDR accesses (recv pktinfo parse + send control build) require WSACMSGHDR
     * alignment; a plain char[] is only byte-aligned. Dual-use (recv pktinfo / send source-pin+TOS). */
    _Alignas(WSACMSGHDR) char uctrl[KL_UDP_WIN_RX_CMSG_SPACE]; /* UDP recv pktinfo / send cmsg buffer */
    int           via_recvmsg;                 /* UDP_RECV: 1 = WSARecvMsg (has control), 0 = WSARecvFrom */
    char         *sendbuf;                     /* WRITE/SENDFILE: contiguous response (head) copy */
    size_t        send_total, send_done;       /* WRITE: partial-send tracking; SENDFILE: head len */
    HANDLE        file_h;                       /* SENDFILE: file handle for chunked re-posts */
    uint64_t      file_total, file_done;        /* SENDFILE: total file bytes / bytes transmitted */
    uint64_t      file_chunk;                   /* SENDFILE: bytes in the in-flight TransmitFile */
    union {
        void              *watcher_udata;   /* WATCHER/CONNECT: the tagged KlWatcher pointer */
    };
    /* WATCHER state. A watch op is in exactly one of these states (see "Watch ownership" below):
     *   PENDING   watch_rearm == 0: its zero-byte probe is in the kernel (kernel-owned OVERLAPPED);
     *   IDLE      watch_rearm == 1: it owns NO kernel I/O. Sub-states: waiting for its owner's re-arm
     *             after a dispatch (no flag), a transient post failure to retry (watch_retry), a
     *             live socket in error (watch_dead), or a closed socket (watch_orphan);
     *   REMOVED   watcher_removed == 1: deleted or retargeted while PENDING; its cancelled completion
     *             frees it. */
    int           watcher_removed;             /* WATCHER: kl_event_del'd; free, don't re-post */
    int           watch_dead;                  /* WATCHER: its post failed on a live socket (a reset):
                                                * reported ready on every drain, level-triggered,
                                                * until kl_event_del; each re-arm tries the post again */
    int           watch_orphan;                /* WATCHER: its socket was closed without kl_event_del
                                                * (the probe was cancelled by the close, or the post
                                                * found no socket). Never posted, never reported
                                                * again: the handle value may name another socket by
                                                * now. Only an explicit re-registration (kl_event_add /
                                                * kl_event_mod naming the handle) revives it */
    int           watch_rearm;                 /* WATCHER: IDLE (owns no kernel I/O); see above */
    int           watch_retry;                 /* WATCHER: a transient post failure; the drain retries */
    int           watch_retries;               /* WATCHER: consecutive transient re-post failures
                                                * (diagnostic; a transient failure never kills it) */
    KlEventMask   watch_mask;                  /* WATCHER: the interest this probe covers */
    /* Global outstanding-op registry: EVERY posted op is linked here so teardown
     * (kl_event_close_builtin) can cancel + dequeue every kernel-owned OVERLAPPED before freeing it
     * (including the otherwise-untracked READ/WRITE/SENDFILE/UDP ops). op_sock is the socket the
     * overlapped I/O runs on (CancelIoEx target). g_link points at the pointer that points to this
     * op (O(1) unlink). Registered by iocp_op_register at post; unlinked by iocp_op_free. */
    SOCKET             op_sock;
    /* PIPE_READ/_WRITE: the pipe HANDLE the I/O runs on. A pipe is not a socket, so it gets its own
     * field rather than riding op_sock; iocp_op_cancel_target picks whichever the op carries.
     * pipe_err is a failure the OS reported AT ISSUE (no packet queued): the post queues one itself
     * with PostQueuedCompletionStatus so the op still completes exactly once, and the drain reads
     * the result from here instead of from the OVERLAPPED. */
    HANDLE             op_handle;
    DWORD              pipe_err;
    int                pipe_cancelled;   /* cancel requested: finish, never re-issue */
    /* WRITE/SENDFILE: iocp_comp_cancel ran while this op was registered. A completion that
     * succeeded part-way (its packet may already have been queued when the cancel came, so
     * CancelIoEx found nothing to abort) then ends the op as a failed write instead of re-posting the
     * rest: a re-post issued after the cancel would be reached by no cancel, and to a client that
     * stopped reading it would never complete. Kept on the op, not keyed by the socket value: the op
     * record is this send's own identity for its whole life (a re-post reuses it). */
    int                send_cancelled;
    int                dg_cancelled;     /* DGRAM_RECV: cancel requested; an ICMP report then
                                          * completes the op instead of re-issuing it */
    int                dg_requeued;      /* DGRAM_RECV: no receive is outstanding; the op queued its
                                          * own zero-byte packet so the drain issues it again */
    struct KlIocpOp   *g_next;
    struct KlIocpOp  **g_link;
    /* Owner tag, set by iocp_op_register: the state that posted this op and its generation. A drain
     * reads these two fields of every dequeued op BEFORE anything else and drops (never frees,
     * never dispatches) one that is not its own. */
    const void        *owner;
    uint64_t           owner_gen;
    uint64_t           assoc_serial;   /* WATCHER: the association of its handle it was posted under */
} KlIocpOp;

/* The object CancelIoEx must name for this op: the pipe HANDLE for a pipe op, else the socket. */
static HANDLE iocp_op_cancel_target(const KlIocpOp *op) {
    return op->op_handle ? op->op_handle : (HANDLE)(uintptr_t)op->op_sock;
}

/* ── KlEventLoop lifecycle over an IOCP port ─────────────────────────── */

int kl_event_init_builtin(KlEventLoop *loop) {
    if (kl_plat_socket_runtime_init() != 0) return -1;   /* PAL invariant */
    HANDLE port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 0);
    if (port == NULL)
        return -1;
    KlIocpState *st = kl_malloc(loop->alloc, sizeof(*st));
    if (!st) { CloseHandle(port); return -1; }
    memset(st, 0, sizeof(*st));
    st->port = port;
    st->alloc = loop->alloc;
    static volatile LONG64 g_iocp_gen;
    st->gen = (uint64_t)InterlockedIncrement64(&g_iocp_gen);
    loop->_backend = st;
    return 0;
}

/* ── Registration identity ─────────────────────────────────────────────────────────────────── */

static size_t assoc_slot(SOCKET s, size_t cap) {
    uint64_t x = (uint64_t)(uintptr_t)s;
    x ^= x >> 33; x *= 0xff51afd7ed558ccdULL; x ^= x >> 33;
    return (size_t)x & (cap - 1);
}

/* The serial under which this port associated `s`, or 0 if it has no record of doing so. */
static uint64_t assoc_find(const KlIocpState *st, SOCKET s) {
    if (!st->assoc_cap) return 0;
    for (size_t i = assoc_slot(s, st->assoc_cap); st->assoc[i].serial; i = (i + 1) & (st->assoc_cap - 1))
        if (st->assoc[i].s == s) return st->assoc[i].serial;
    return 0;
}

static int assoc_grow(KlIocpState *st) {
    size_t ncap = st->assoc_cap ? st->assoc_cap * 2 : 64;
    if (ncap > SIZE_MAX / sizeof(KlIocpAssoc)) return -1;
    KlIocpAssoc *n = kl_malloc(st->alloc, ncap * sizeof(*n));
    if (!n) return -1;
    memset(n, 0, ncap * sizeof(*n));
    for (size_t i = 0; i < st->assoc_cap; i++) {
        if (!st->assoc[i].serial) continue;
        size_t j = assoc_slot(st->assoc[i].s, ncap);
        while (n[j].serial) j = (j + 1) & (ncap - 1);
        n[j] = st->assoc[i];
    }
    if (st->assoc) kl_free(st->alloc, st->assoc, st->assoc_cap * sizeof(*st->assoc));
    st->assoc = n;
    st->assoc_cap = ncap;
    return 0;
}

/* Make room for one more record, so the assoc_put that follows a successful association cannot fail
 * (a socket on the port with no record would have every later registration refused). */
static int assoc_reserve(KlIocpState *st) {
    return ((st->assoc_n + 1) * 2 > st->assoc_cap) ? assoc_grow(st) : 0;
}

/* Record a fresh association of `s` with this port (replacing any older record of the value: it
 * named a socket that is gone). Returns its serial; cannot fail after a successful assoc_reserve. */
static uint64_t assoc_put(KlIocpState *st, SOCKET s) {
    if (!assoc_find(st, s) && assoc_reserve(st) < 0) return 0;   /* an existing slot needs no room */
    size_t i = assoc_slot(s, st->assoc_cap);
    while (st->assoc[i].serial && st->assoc[i].s != s) i = (i + 1) & (st->assoc_cap - 1);
    if (!st->assoc[i].serial) st->assoc_n++;
    st->assoc[i].s = s;
    st->assoc[i].serial = ++st->assoc_serial;
    return st->assoc[i].serial;
}

/* Forget the association of `s`, if it is still the one made under `serial` (the socket it named
 * is known to be closed). Backward-shift deletion keeps every probe sequence intact. */
static void assoc_drop(KlIocpState *st, SOCKET s, uint64_t serial) {
    if (!st->assoc_cap || !serial) return;
    const size_t mask = st->assoc_cap - 1;
    size_t i = assoc_slot(s, st->assoc_cap);
    while (st->assoc[i].serial && st->assoc[i].s != s) i = (i + 1) & mask;
    if (!st->assoc[i].serial || st->assoc[i].serial != serial) return;
    st->assoc[i].serial = 0;
    st->assoc_n--;
    for (size_t j = (i + 1) & mask; st->assoc[j].serial; j = (j + 1) & mask) {
        size_t home = assoc_slot(st->assoc[j].s, st->assoc_cap);
        /* Move j into the hole at i unless its home lies cyclically in (i, j]. */
        int stays = (i <= j) ? (home > i && home <= j) : (home > i || home <= j);
        if (stays) continue;
        st->assoc[i] = st->assoc[j];
        st->assoc[j].serial = 0;
        i = j;
    }
}

/* Forget whatever association of `s` is recorded (the owner removed its registration). */
static void assoc_forget(KlIocpState *st, SOCKET s) {
    assoc_drop(st, s, assoc_find(st, s));
}

/* Try to put `s` on this port. 1: freshly associated (it was on no port, so it is a socket nobody
 * else's port knows) and recorded, *serial set; 0: already on SOME port (ERROR_INVALID_PARAMETER,
 * which cannot say whose); -1: no socket, or an unrecorded handle with no memory for its record. */
static int iocp_try_fresh(KlIocpState *st, SOCKET s, ULONG_PTR key, uint64_t *serial) {
    /* A recorded value has its slot already (assoc_put updates it in place), so the association is
     * still tried when the table cannot grow: a stale entry must not stand in for the check. Only an
     * unrecorded handle with no room for its record is refused, so a socket is never left on the
     * port unrecorded. */
    if (assoc_reserve(st) < 0 && !assoc_find(st, s)) return -1;
    if (CreateIoCompletionPort((HANDLE)(uintptr_t)s, st->port, key, 0)) {
        *serial = assoc_put(st, s);
        return 1;
    }
    return GetLastError() == ERROR_INVALID_PARAMETER ? 0 : -1;
}

/* Put `s` on this port, or confirm this port put it there. Returns the association serial, or 0
 * when the handle cannot be shown to be on this port: no socket, out of memory, or associated with
 * a port this one has no live record of associating (possibly another loop's: a probe posted on it
 * would complete there).
 *
 * What the record guarantees, precisely: an entry means this port associated a socket with this
 * handle value and has not since learned that socket is gone. It learns that from closure evidence
 * on a watch (the watch is orphaned) and from kl_event_del of a handle that has no watch (a
 * connection leaving). It does NOT learn of a connection or watched socket closed silently, so an
 * entry can outlive its socket; a later registration of another loop's socket on that value would
 * then be accepted, which takes a del-before-close breach or a socket registered on the wrong loop.
 * kl_event_del of a WATCH keeps the entry: the socket usually lives on (a pooled client
 * connection is watched again later). The record only turns such mistakes into refusals where it
 * can; memory safety rests on the owner tag and on retention (see "Watch ownership"). */
static uint64_t iocp_associate(KlIocpState *st, SOCKET s, ULONG_PTR key) {
    uint64_t serial = 0;
    const int r = iocp_try_fresh(st, s, key, &serial);
    if (r > 0) return serial;
    return r == 0 ? assoc_find(st, s) : 0;
}

static void iocp_op_free(KlIocpOp *op);
static void iocp_op_register(KlIocpState *st, KlIocpOp *op, SOCKET op_sock);
/* Cancel + dequeue every tracked outstanding overlapped op before free; below. */
static void iocp_quiesce_port_for_close(KlIocpState *st);

/* Retarget a tracked watch onto a new interest mask (defined below kl_event_add_builtin). */
struct KlIocpWatch;
static int iocp_watch_reinterest(KlIocpState *st, struct KlIocpWatch *w, KlEventMask mask, void *udata);

/* Post (or re-post) the readiness probe for a watcher socket, per op->watch_mask.
 *
 * The completion port has no poll primitive, so readiness is expressed as ZERO-BYTE overlapped
 * I/O, the standard IOCP idiom: a zero-byte WSARecv completes when the socket becomes readable, a
 * zero-byte WSASend when it becomes writable, and neither moves payload. Zero-byte is required,
 * not just tidier: this used to WSARecv into op->accept_buf, which CONSUMES what arrived. That was
 * invisible while the only watcher was the thread-pool wakeup (a byte the watcher exists to
 * discard), but the async client watches its own connection socket, and a consuming probe would
 * eat response bytes. WRITE is tested first: a watcher carries one interest at a time.
 *
 * A probe is re-posted only after its callback has run (the dispatch re-arm, kl_event_mod), so a
 * socket the callback drained does not complete again at once and report the same readiness twice
 * (tests/test_wakeup.c drained_channel_stops_firing). */
static int iocp_watch_post(KlIocpOp *op) {
    WSABUF b = { 0, NULL };   /* zero-byte: readiness only, consumes nothing */
    DWORD n = 0, flags = 0;
    memset(&op->ov, 0, sizeof(op->ov));
    int rc = (op->watch_mask & KL_EVENT_WRITE)
             ? WSASend(op->accept_sock, &b, 1, &n, 0, &op->ov, NULL)
             : WSARecv(op->accept_sock, &b, 1, &n, &flags, &op->ov, NULL);
    if (rc != SOCKET_ERROR) return 0;
    int err = WSAGetLastError();
    if (err == WSA_IO_PENDING) return 0;
    /* Out of buffers or memory for the moment: the socket itself is fine, so try again later
     * rather than declaring it dead. */
    if (err == WSAENOBUFS || err == WSA_NOT_ENOUGH_MEMORY || err == WSAEINTR ||
        err == WSAEINPROGRESS || err == WSAEWOULDBLOCK || err == ERROR_NO_SYSTEM_RESOURCES)
        return -2;
    /* No socket behind the handle: it was closed without kl_event_del. */
    if (err == WSAENOTSOCK || err == WSA_INVALID_HANDLE)
        return -3;
    return -1;   /* a live socket in error (a reset): permanent for this socket */
}

/* ── Watch ownership ─────────────────────────────────────────────────────────────────────────
 *
 * A watch probe is a zero-byte WSARecv/WSASend whose OVERLAPPED lives in its KlIocpOp. While it is
 * PENDING the kernel owns that OVERLAPPED: it writes the completion status into it, and the packet
 * that carries its address is queued to the port of the SOCKET THE PROBE WAS POSTED ON. Only after
 * the packet is dequeued from this port may the op be freed or posted again.
 *
 * A probe names its socket by handle value, and Winsock reuses handle values. A socket closed
 * without kl_event_del (the caller's contract is del-before-close) leaves its watch behind, and the
 * value may then name an unrelated socket: one no port knows (a probe on it completes on no port),
 * one another loop's port owns (that loop would dequeue an OVERLAPPED it does not own), or one this
 * loop associated for something else (the stale watcher would fire on it). Four rules keep that
 * from reaching freed memory or the wrong owner:
 *
 *  1. Identity: a registration posts a probe only on a handle verifiably on THIS port: freshly
 *     associated by that call (CreateIoCompletionPort succeeded: no port had the socket), or
 *     recorded in this port's identity record (st->assoc: the handles it associated itself, with a
 *     serial per association; what an entry guarantees is spelled out at iocp_associate).
 *     ERROR_INVALID_PARAMETER alone ("some port") is never enough. The exception is the IDLE
 *     period below.
 *  2. Naming: a probe is posted only when its owner names the handle: kl_event_add (a new watch),
 *     kl_event_mod / a repeat kl_event_add (every explicit re-registration, and the dispatch re-arm
 *     after the owner's own callback), or the drain's retry of a transient post failure. The drain
 *     never re-posts on a value nobody named since the last completion.
 *  3. Orphaning: evidence the socket is gone (a probe ended by the close, iocp_watch_closed, or a
 *     post that finds no socket) makes the watch ORPHANED: no kernel I/O, never posted or reported
 *     again (the select() backend's behaviour for the same breach), revived only by a registration
 *     that passes rule 1. A registration of a NEW socket on the value that arrives while the old
 *     probe is still PENDING (the close not yet dequeued) is recognised by a fresh association
 *     succeeding, and gets a new probe; the old one is retired by its own completion.
 *  4. Owner tag: every op carries its state and that state's generation (iocp_op_owned). A drain
 *     that dequeues an op it does not own drops it untouched: not freed, not dispatched.
 *
 * What rules 1 and 2 cannot see is the IDLE period: from the dequeue of a probe's completion (or a
 * failed post) to the next post. Three posts in it repeat an earlier registration without
 * re-checking the handle, because checking would cost a failing CreateIoCompletionPort each time:
 * the re-arm of an unchanged registration (kl_watcher_rearm, which the dispatch calls after the
 * watcher's callback), that re-arm after each report of a watch in error (watch_dead, which may
 * stay IDLE across many ticks), and the drain's retry of a transient post failure. Any other
 * registration made while IDLE is checked, the same interest included. If the socket was closed
 * without del and the value reused during that period (in the watcher's own callback, in an earlier
 * callback of the same batch, or between ticks), that post lands on the new socket, and the probe
 * may complete on no port or on another loop's. An
 * interest change on a PENDING watch (iocp_watch_reinterest) relies on the record alone, which a
 * silently closed socket leaves stale (see iocp_associate). In all of these kl_event_close gives up
 * on what cannot reach this port (iocp_quiesce_port_for_close) and retains (leaks) the op record,
 * never frees it: the kernel may still write its OVERLAPPED, and another port's drain, which may
 * dequeue it at any later time, reads only its tag (rule 4). No other kind of op is ever given up
 * on, and every one of these needs a del-before-close breach. */

/* Post the probe of an IDLE watch (it owns no kernel I/O) on behalf of the owner who just named its
 * handle. Updates the IDLE sub-state on failure; a successful post makes it PENDING. */
static void iocp_watch_arm(KlIocpState *st, KlIocpOp *op) {
    if (st->quiescing) return;   /* teardown: never post; close frees it as IDLE */
    int pr = iocp_watch_post(op);
    if (pr == 0) {
        op->watch_rearm = 0;
        op->watch_dead = op->watch_orphan = op->watch_retry = 0;
        op->watch_retries = 0;
        return;
    }
    op->watch_rearm = 1;
    if (pr == -2) {
        /* Transient (no buffers or memory for now): the socket is healthy, so it is neither
         * reported (that would spin the loop on a socket with nothing to read) nor given up on. The
         * next drain tries again, and comes within a short wait while the pressure lasts. A count of
         * attempts used to mark it dead after 64 failures, which a busy loop burns through in
         * milliseconds; the dead watcher was then reported on every drain, a 100% CPU spin for good,
         * since nothing deletes a wakeup or pool watcher. */
        if (op->watch_retries < INT_MAX) op->watch_retries++;   /* saturates */
        op->watch_retry = 1;
        return;
    }
    op->watch_retry = 0;
    if (pr == -3) {
        op->watch_orphan = 1;   /* closed without kl_event_del: see "Watch ownership" */
        assoc_drop(st, op->accept_sock, op->assoc_serial);   /* the socket it was recorded for is gone */
        op->watch_dead = 0;
    } else {
        op->watch_dead = 1;     /* a live socket in error: reported on every drain */
    }
}

/* Did this dequeued (not removed) probe end because its socket was closed under it? A closesocket
 * completes a pending probe with STATUS_LOCAL_DISCONNECT, and a CancelIoEx nobody here issued (the
 * loop's own ones mark the op removed first) with STATUS_CANCELLED; a peer reset is
 * STATUS_REMOTE_DISCONNECT, a live socket in error, and is reported as readiness (measured on
 * Windows 10.0.26300). Read from the OVERLAPPED's status rather than with WSAGetOverlappedResult,
 * which would consult the handle value, and that may already name another socket. */
static int iocp_watch_closed(const KlIocpOp *op) {
    const DWORD status = (DWORD)op->ov.Internal;
    return status == (DWORD)0xC000013BL ||   /* STATUS_LOCAL_DISCONNECT: closed locally */
           status == (DWORD)0xC0000120L;     /* STATUS_CANCELLED */
}

/* A new probe op for watch handle `fd`, posted under association `serial`. NULL on failure (nothing
 * left behind). */
static KlIocpOp *iocp_watch_new_op(KlIocpState *st, SOCKET fd, KlEventMask mask, void *udata,
                                   uint64_t serial) {
    KlIocpOp *op = kl_malloc(st->alloc, sizeof(*op));
    if (!op) return NULL;
    memset(op, 0, sizeof(*op));
    op->type = KL_IOCP_WATCHER;
    op->alloc = st->alloc;
    op->accept_sock = fd;
    op->watcher_udata = udata;
    op->watch_mask = mask;
    op->assoc_serial = serial;
    iocp_op_register(st, op, fd);
    if (iocp_watch_post(op) < 0) { iocp_op_free(op); return NULL; }
    return op;
}

/* kl_event_mod, or a kl_event_add of an already watched handle, for watch `w`: its owner names the
 * handle. */
static int iocp_watch_update(KlIocpState *st, KlIocpWatch *w, KlEventMask mask, void *udata) {
    KlIocpOp *op = w->op;
    if (op->watch_orphan) {
        /* The socket the watch was made for was closed without kl_event_del; the handle value now
         * names some other socket. Post on it only if it is verifiably on THIS port: freshly
         * associated now, or associated by this port since (iocp_associate). A socket another
         * loop's port owns is refused, and the watch stays orphaned. */
        const uint64_t serial = iocp_associate(st, w->fd, (ULONG_PTR)udata);
        if (!serial) return -1;
        op->watch_orphan = 0;
        op->assoc_serial = serial;
        op->watch_mask = mask;
        op->watcher_udata = udata;
        iocp_watch_arm(st, op);
        return op->watch_orphan ? -1 : 0;
    }
    if (op->watch_rearm) {
        /* IDLE: between a dispatched completion and its re-arm (or retrying, or in error). Arm the
         * probe for the (possibly new) interest now: this call is the owner naming the handle, after
         * its callback has consumed what it was told about.
         *
         * The re-arm of an unchanged registration (kl_watcher_rearm: the dispatch re-arm after a
         * callback, ctx->rearming) is not checked: that would cost a failing CreateIoCompletionPort
         * on every dispatch. Every other registration (kl_watcher_mod, or kl_watcher_add upserting
         * the node, even with the same interest: typically a callback that closed the socket without
         * del and registered a new one on the reused value) is held to rule 1: a fresh association
         * (the value now names a socket no port had) or this port's record. A handle that passes
         * neither is refused and the watch orphaned, rather than a probe posted where it may never
         * complete. */
        const int repeat = st->ctx && st->ctx->rearming &&
                           mask == op->watch_mask && udata == op->watcher_udata;
        if (!repeat) {
            const uint64_t serial = iocp_associate(st, w->fd, (ULONG_PTR)udata);
            if (!serial) {
                op->watch_orphan = 1;
                op->watch_dead = op->watch_retry = 0;
                return -1;
            }
            op->assoc_serial = serial;
        }
        op->watcher_udata = udata;
        op->watch_mask = mask;
        iocp_watch_arm(st, op);
        return 0;
    }
    /* PENDING, and this is kl_watcher_rearm repeating the unchanged registration (the callback
     * already re-armed it): nothing to do, and no CreateIoCompletionPort call. A close and reuse
     * since that post is caught by the old probe's own completion (it ends with the close). */
    if (st->ctx && st->ctx->rearming && mask == op->watch_mask && udata == op->watcher_udata)
        return 0;
    op->watcher_udata = udata;
    /* PENDING. A fresh association succeeding proves the handle now names a NEW socket: the one the
     * probe sits on (associated with this port) was closed without kl_event_del, and the close's
     * completion has not been dequeued yet. The owner is registering the new socket: post a probe on
     * it and retire the old op, whose completion (it arrives here) frees it instead of orphaning the
     * watch. Otherwise (ERROR_INVALID_PARAMETER) it is the same socket, and only an interest change
     * acts. */
    uint64_t serial = 0;
    const int fr = iocp_try_fresh(st, w->fd, (ULONG_PTR)udata, &serial);
    if (fr < 0) return -1;
    if (fr > 0) {
        KlIocpOp *fresh = st->quiescing ? NULL : iocp_watch_new_op(st, w->fd, mask, udata, serial);
        if (!fresh) return -1;
        w->op = fresh;
        op->watcher_removed = 1;   /* its socket is gone; the pending completion frees it */
        return 0;
    }
    return iocp_watch_reinterest(st, w, mask, udata);
}

int kl_event_add_builtin(KlEventLoop *loop, KlSocketHandle fd, KlEventMask mask, void *udata) {
    if (!kl_handle_valid(fd))
        return -1;
    KlIocpState *st = loop->_backend;

    /* A TAGGED udata is a KlWatcher (thread-pool wakeup etc.). Associate its socket with
     * the port and post a persistent WSARecv, so the wakeup write surfaces a completion
     * the driver relays as KL_COMP_WATCHER. Untagged = a connection: its posted
     * overlapped ops complete on the port; no watch op. Keys on the shared LSB watcher
     * tag, not on any IOCP specific. */
    if ((uintptr_t)udata & 1) {
        for (KlIocpWatch *w = st->watches; w; w = w->next)
            if (w->fd == (SOCKET)fd)     /* idempotent re-add; the interest may have changed */
                return iocp_watch_update(st, w, mask, udata);
        /* A socket the completion connect already posted ConnectEx on (or that this port associated
         * as a connection) is ALREADY associated, and a repeat association fails with
         * ERROR_INVALID_PARAMETER; that the client's detached connect watcher must still be armed
         * for the send phase is why the error is not fatal. But the error says only "some port", so
         * it is accepted only for a handle this port's identity record holds (iocp_associate): a
         * probe on another loop's socket would complete on that loop's port. */
        const uint64_t serial = iocp_associate(st, (SOCKET)fd, (ULONG_PTR)udata);
        if (!serial) return -1;
        KlIocpOp *op = iocp_watch_new_op(st, (SOCKET)fd, mask, udata, serial);
        if (!op) return -1;
        KlIocpWatch *w = kl_malloc(st->alloc, sizeof(*w));
        if (!w) { op->watcher_removed = 1; CancelIoEx((HANDLE)(uintptr_t)fd, &op->ov); return -1; }
        w->fd = (SOCKET)fd;
        w->op = op;
        w->next = st->watches;
        st->watches = w;
        return 0;
    }

    /* A connection: associate it, and record that (so a later watch on it is accepted). It must be a
     * fresh association, as it always had to be: a handle already on some port is refused, since
     * the connection's receives and sends would complete on that port. */
    uint64_t serial = 0;
    return iocp_try_fresh(st, (SOCKET)fd, (ULONG_PTR)udata, &serial) > 0 ? 0 : -1;
}

/* Retarget a PENDING watch onto a new interest. The outstanding probe covers the OLD mask and would
 * never fire for the new one (a pending zero-byte WSARecv on a socket that is writable but not
 * readable never completes), so cancel it and post a fresh one on the same socket (same association).
 * The cancelled probe still completes later, aborted; watcher_removed makes the drain retire it
 * instead of dispatching or re-posting, the same retirement kl_event_del uses. An unchanged mask
 * needs nothing: the probe already covers it and the dispatch re-arm keeps re-posting it. (An IDLE
 * watch never gets here: iocp_watch_update retargets it in place.) */
static int iocp_watch_reinterest(KlIocpState *st, KlIocpWatch *w, KlEventMask mask, void *udata) {
    KlIocpOp *old = w->op;
    old->watcher_udata = udata;
    if (old->watch_mask == mask) return 0;
    if (st->quiescing) return -1;
    /* The same socket, as far as anything can tell (the association attempt just said "some port"):
     * post on it only while this port's record still holds the handle. */
    const uint64_t serial = assoc_find(st, w->fd);
    if (!serial) return -1;
    KlIocpOp *op = iocp_watch_new_op(st, w->fd, mask, udata, serial);
    if (!op) return -1;
    /* Retarget the watch BEFORE cancelling, so the aborted completion cannot match this watch
     * and unlink it during teardown. */
    w->op = op;
    old->watcher_removed = 1;
    CancelIoEx((HANDLE)(uintptr_t)w->fd, &old->ov);
    return 0;
}

int kl_event_mod_builtin(KlEventLoop *loop, KlSocketHandle fd, KlEventMask mask, void *udata) {
    if (!((uintptr_t)udata & 1)) return 0;
    KlIocpState *st = loop->_backend;
    for (KlIocpWatch *w = st->watches; w; w = w->next)
        if (w->fd == (SOCKET)fd)
            return iocp_watch_update(st, w, mask, udata);
    /* No watch yet: a DETACHED watcher being armed for the first time. kl_watcher_add_detached
     * registers the ctx node with no kl_event_add, because the completion connect fires its tagged
     * pointer directly; its contract is that a later kl_watcher_mod arms the real relay for the
     * send/recv phase. Returning 0 here left the async client with no relay at all after connect.
     * event_pollcomp.c's kl_pollcomp_ev_mod does the same add-if-absent. */
    return kl_event_add_builtin(loop, fd, mask, udata);
}

int kl_event_del_builtin(KlEventLoop *loop, KlSocketHandle fd) {
    KlIocpState *st = loop->_backend;
    for (KlIocpWatch **link = &st->watches; *link; link = &(*link)->next)
        if ((*link)->fd == (SOCKET)fd) {
            KlIocpWatch *w = *link;
            *link = w->next;
            if (w->op->watch_rearm) {
                /* Between a dispatched completion and its re-arm the op owns NO kernel I/O, so
                 * CancelIoEx would cancel nothing and no completion would ever arrive to free it.
                 * Free it here instead; leaving it tracked made kl_event_close_builtin's quiesce
                 * loop wait forever for a completion that could not come. */
                iocp_op_free(w->op);
            } else {
                w->op->watcher_removed = 1;   /* on the (aborted) completion: free, don't re-post */
                CancelIoEx((HANDLE)(uintptr_t)fd, &w->op->ov);
            }
            kl_free(st->alloc, w, sizeof(*w));
            return 0;
        }
    /* Not a watch: a connection leaving its registration. Its socket stays on the port until it
     * closes, but this loop no longer vouches for the handle value (see iocp_associate). */
    assoc_forget(st, (SOCKET)fd);
    return 0;   /* a connection socket leaves the port when closed */
}

int kl_event_wait_builtin(KlEventLoop *loop, KlEvent *out, int max, int timeout_ms) {
    /* Driven by the completion tick (completion_core.c) via kl_comp_drain, not
     * this readiness call. Defined because the KlEventLoop API requires it. */
    (void)loop; (void)out; (void)max;
    if (timeout_ms > 0)
        Sleep((DWORD)timeout_ms);
    return 0;
}

void kl_event_close_builtin(KlEventLoop *loop) {
    KlIocpState *st = loop->_backend;
    if (st) {
        /* Every tracked op (watch / connect / accept) may still own a kernel OVERLAPPED. Cancel +
         * DEQUEUE each before freeing it: freeing an OVERLAPPED the kernel is still writing is a
         * use-after-free. iocp_quiesce_port_for_close drains the port until the
         * tracked lists empty (cancelled I/O always completes → terminating). */
        st->quiescing = 1;
        iocp_quiesce_port_for_close(st);
        /* Anything still tracked here is a watch probe the quiesce gave up on (its completion cannot
         * reach this port): free our tracker nodes but intentionally LEAK each op record: its
         * OVERLAPPED was never dequeued, so the kernel may still write it and another port may
         * still dequeue it (and read its owner tag). Memory-safe over leak-free on that path. */
        KlIocpWatch *w = st->watches;
        while (w) { KlIocpWatch *n = w->next; kl_free(st->alloc, w, sizeof(*w)); w = n; }
        KlIocpConnect *tr = st->connects;
        while (tr) { KlIocpConnect *n = tr->next; kl_free(st->alloc, tr, sizeof(*tr)); tr = n; }
        KlIocpAccept *at = st->accepts;
        while (at) { KlIocpAccept *n = at->next; closesocket(at->op->accept_sock);
                     kl_free(st->alloc, at, sizeof(*at)); at = n; }
        st->watches = NULL; st->connects = NULL; st->accepts = NULL;
        if (st->port) CloseHandle(st->port);
        if (st->assoc) kl_free(st->alloc, st->assoc, st->assoc_cap * sizeof(*st->assoc));
        kl_free(st->alloc, st, sizeof(*st));
        loop->_backend = NULL;
    }
}

/* A completion loop over native OS handles (SOCKETs on the port). COMPLETION makes
 * the capability negotiation require an OVERLAPPED provider (kl_caps_compatible). */
unsigned kl_event_caps_builtin(const KlEventLoop *loop) {
    (void)loop;
    return KL_EVENT_CAP_COMPLETION | KL_EVENT_CAP_NATIVE_FD;
}

/* The overlapped provider this completion loop needs: auto-wired by the server/client
 * when the caller configured none, so the IOCP backend is a source-compatible drop-in. */
const struct KlSocketProvider *kl_event_native_provider_builtin(const KlEventLoop *loop) {
    (void)loop;
    return kl_socket_provider_iocp();
}

/* The overlapped socket provider: Winsock control-plane defaults (NULL ops) + the
 * OVERLAPPED capability the negotiation keys on. */
static const KlSocketOps IOCP_OPS = { .name = "iocp" };
/* The Winsock datagram ops (socket_dgram_win.c): reused for UDP config/opts on the
 * completion loop; the readiness dgram send/recv are unused here (comp path drives). */
extern const struct KlDatagramOps kl_socket_winsock_dgram_ops;
static const KlSocketProvider IOCP_PROVIDER = {
    &IOCP_OPS, NULL, KL_SOCK_CAP_NATIVE_FD | KL_SOCK_CAP_OVERLAPPED | KL_SOCK_CAP_DATAGRAM,
    &kl_socket_winsock_dgram_ops,   /* present, so advertised (dgram iff KL_SOCK_CAP_DATAGRAM) */
};
/* PAL-gate: dominated-by kl_event_init_builtin
 * The overlapped op handlers below all complete against the completion port that
 * kl_event_init_builtin created, and the provider ops are reached either through it (via
 * kl_event_native_provider_builtin) or through kl_socket_provider_iocp, which carries its own gate.
 * Either way the PAL gate has run before any of this TU touches ws2_32. kl_socket_provider_iocp is
 * gated despite only handing back a static vtable, because unlike the handlers it is callable with
 * no loop in existence. */
const KlSocketProvider *kl_socket_provider_iocp(void) {
    (void)kl_plat_socket_runtime_init();   /* cannot report: public signature, callers expect non-NULL */
    return &IOCP_PROVIDER;
}

/* ── completion.h implementation (the overlapped mechanics) ──────────── */

/* Register a freshly-allocated + zeroed op in the global outstanding-op registry,
 * recording the socket its overlapped I/O runs on (for CancelIoEx at teardown). Call once, right
 * after memset, at every post site. O(1). */
static void iocp_op_register(KlIocpState *st, KlIocpOp *op, SOCKET op_sock) {
    op->owner = st;
    op->owner_gen = st->gen;
    op->op_sock = op_sock;
    op->g_next  = st->ops;
    op->g_link  = &st->ops;
    if (st->ops) st->ops->g_link = &op->g_next;
    st->ops = op;
}

/* Is a dequeued op this state's own? Reads only the two tag fields. A packet for another loop's op
 * (a watch probe it posted on a handle value that, by a del-before-close breach, named a socket on
 * this port) is not this drain's to free or dispatch: its owner either still tracks it or, having
 * given up on it at teardown, leaked it (never freed it), so reading the tag is safe. */
static int iocp_op_owned(const KlIocpState *st, const KlIocpOp *op) {
    return op->owner == (const void *)st && op->owner_gen == st->gen;
}

/* The longest single WSASend (KL_IOCP_SEND_MAX). A test build of this file (-DKEEL_IOCP_TEST_HOOKS,
 * linked only into the IOCP test binaries) may lower it with kl_iocp_test_set_send_cap, so a send
 * longer than the cap completes in part and the partial-send re-post runs on a small buffer. */
#ifdef KEEL_IOCP_TEST_HOOKS
static size_t g_iocp_test_send_cap;   /* 0 = KL_IOCP_SEND_MAX */
void kl_iocp_test_set_send_cap(size_t cap);
void kl_iocp_test_set_send_cap(size_t cap) { g_iocp_test_send_cap = cap; }
#endif
static size_t iocp_send_cap(void) {
#ifdef KEEL_IOCP_TEST_HOOKS
    if (g_iocp_test_send_cap > 0 && g_iocp_test_send_cap < KL_IOCP_SEND_MAX) return g_iocp_test_send_cap;
#endif
    return KL_IOCP_SEND_MAX;
}

static void iocp_op_free(KlIocpOp *op) {
    if (op->g_link) {                          /* unlink from the global registry (if registered) */
        *op->g_link = op->g_next;
        if (op->g_next) op->g_next->g_link = op->g_link;
        op->g_link = NULL;
    }
    /* A datagram op that still owns its token reference (dropped WITHOUT emitting an event: post-
     * failure unwind, or loop teardown where iocp_quiesce_port_for_close / the drain's quiescing
     * branch cancel + free the op) releases it here. Its final release frees the receive storage. The
     * drain transfers the ref to the event and NULLs op->life first, so an emitted op does not
     * double-release. Non-datagram ops carry op->life == NULL. */
    if (op->life) kl_comp_life_release(op->life);
    /* send_total is the sendbuf allocation size for WRITE/SENDFILE (the send total, or 1 when
     * total==0, the alloc is `total ? total : 1`). Fall back to 1 for a zero-length send so a
     * sized custom allocator frees the right bucket. Receives no longer own a buffer. */
    if (op->sendbuf) kl_free(op->alloc, op->sendbuf, op->send_total ? op->send_total : 1);
    kl_free(op->alloc, op, sizeof(*op));
}

/* Raw receive: WSARecv up to `cap` bytes into the caller-supplied `buf` on `stream`. No TLS /
 * connection-state knowledge: the HTTP adapter chose the buffer. */
static int iocp_comp_post_recv(KlStream *stream, void *buf_in, size_t cap) {
    if (!buf_in || cap == 0) return -1;
    if (cap > (size_t)0xFFFFFFFFu) cap = 0xFFFFFFFFu;   /* clamp to WSABUF ULONG len */
    KlIocpOp *op = kl_malloc(stream->alloc, sizeof(*op));
    if (!op) return -1;
    memset(op, 0, sizeof(*op));
    op->alloc = stream->alloc;
    op->stream = stream;
    op->type = KL_IOCP_READ;
    iocp_op_register(stream->ctx->loop._backend, op, (SOCKET)stream->fd);

    WSABUF buf;
    buf.len = (ULONG)cap;
    buf.buf = (char *)buf_in;

    DWORD flags = 0, received = 0;
    int rc = WSARecv((SOCKET)stream->fd, &buf, 1, &received, &flags, &op->ov, NULL);
    if (rc == SOCKET_ERROR && WSAGetLastError() != WSA_IO_PENDING) {
        iocp_op_free(op);
        return -1;
    }
    return 0;
}

static int iocp_comp_post_send(KlStream *stream, const KlIoVec *iov, int iovcnt, size_t total) {
    KlIocpOp *op = kl_malloc(stream->alloc, sizeof(*op));
    if (!op) return -1;
    memset(op, 0, sizeof(*op));
    op->type = KL_IOCP_WRITE;
    op->alloc = stream->alloc;
    op->stream = stream;
    op->send_total = total;
    iocp_op_register(stream->ctx->loop._backend, op, (SOCKET)stream->fd);

    op->sendbuf = kl_malloc(stream->alloc, total ? total : 1);
    if (!op->sendbuf) { op->send_total = 0; iocp_op_free(op); return -1; }
    size_t off = 0;
    for (int i = 0; i < iovcnt; i++) {
        memcpy(op->sendbuf + off, iov[i].base, iov[i].len);
        off += iov[i].len;
    }

    const size_t cap = iocp_send_cap();
    WSABUF buf = { (ULONG)(total > cap ? cap : total), op->sendbuf };
    DWORD sent = 0;
    int rc = WSASend((SOCKET)stream->fd, &buf, 1, &sent, 0, &op->ov, NULL);
    if (rc == SOCKET_ERROR && WSAGetLastError() != WSA_IO_PENDING) {
        iocp_op_free(op);
        return -1;
    }
    return 0;
}

static int iocp_comp_post_accept(struct KlEventCtx *ctx) {
    if (!ctx) return -1;
    KlIocpState *st = ctx->loop._backend;
    /* Not inheritable (WSA_FLAG_NO_HANDLE_INHERIT): an embedder's children never get accepted sockets. */
    SOCKET a = WSASocketW(st->accept_family, SOCK_STREAM, IPPROTO_TCP, NULL, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (a == INVALID_SOCKET) return -1;

    KlIocpOp *op = kl_malloc(st->alloc, sizeof(*op));
    if (!op) { closesocket(a); return -1; }
    memset(op, 0, sizeof(*op));
    op->type = KL_IOCP_ACCEPT;
    op->alloc = st->alloc;
    op->accept_sock = a;
    /* op_sock = the LISTEN socket: AcceptEx's overlapped I/O runs there (CancelIoEx target). */
    iocp_op_register(st, op, (SOCKET)st->listen_fd);

    /* Track the op BEFORE posting so a synchronous completion (or teardown close) can always find
     * it. On a hard post failure we untrack + free below. */
    KlIocpAccept *tr = kl_malloc(st->alloc, sizeof(*tr));
    if (!tr) { closesocket(a); iocp_op_free(op); return -1; }
    tr->op = op; tr->next = st->accepts; st->accepts = tr;

    DWORD bytes = 0;
    BOOL ok = st->acceptex((SOCKET)st->listen_fd, a, op->accept_buf,
                           0, (DWORD)KL_IOCP_ADDR_LEN, (DWORD)KL_IOCP_ADDR_LEN,
                           &bytes, &op->ov);
    if (!ok && WSAGetLastError() != WSA_IO_PENDING) {
        st->accepts = tr->next;                 /* unlink (it is the head we just pushed) */
        kl_free(st->alloc, tr, sizeof(*tr));
        closesocket(a);
        iocp_op_free(op);
        return -1;
    }
    return 0;
}

/* Unlink the AcceptEx tracker for `op` (on completion). Returns whether it was found + freed. */
static void iocp_accept_untrack(KlIocpState *st, const KlIocpOp *op) {
    for (KlIocpAccept **link = &st->accepts; *link; link = &(*link)->next)
        if ((*link)->op == op) {
            KlIocpAccept *tr = *link;
            *link = tr->next;
            kl_free(st->alloc, tr, sizeof(*tr));
            return;
        }
}

/* TransmitFile's per-call byte cap: the documented ~2 GiB maximum. A test build of this file
 * (-DKEEL_IOCP_TEST_HOOKS, linked only into the IOCP smoke and the engine suite) may lower it
 * through kl_iocp_test_set_tf_chunk or the KEEL_IOCP_TF_CHUNK environment variable to exercise the
 * chunked (offset-advancing) path on a small file without a >2 GiB fixture; the library itself
 * never reads the environment here. The variable is read + cached once (single-threaded loop; same
 * value across servers in a process). */
#ifdef KEEL_IOCP_TEST_HOOKS
static unsigned long g_iocp_test_tf_chunk;   /* 0 = the environment / KL_IOCP_TRANSMITFILE_MAX */
void kl_iocp_test_set_tf_chunk(unsigned long chunk);
void kl_iocp_test_set_tf_chunk(unsigned long chunk) { g_iocp_test_tf_chunk = chunk; }
#endif
static DWORD iocp_tf_chunk_cap(void) {
#ifndef KEEL_IOCP_TEST_HOOKS
    return (DWORD)KL_IOCP_TRANSMITFILE_MAX;
#else
    static long cap = 0;
    if (g_iocp_test_tf_chunk > 0 && g_iocp_test_tf_chunk <= KL_IOCP_TRANSMITFILE_MAX)
        return (DWORD)g_iocp_test_tf_chunk;
    if (cap == 0) {
        const char *e = getenv("KEEL_IOCP_TF_CHUNK");
        long v = e ? strtol(e, NULL, 10) : 0;
        cap = (v > 0 && (unsigned long)v <= KL_IOCP_TRANSMITFILE_MAX)
                  ? v : (long)KL_IOCP_TRANSMITFILE_MAX;
    }
    return (DWORD)cap;
#endif
}

/* Post one chunk of a (possibly multi-chunk) TransmitFile: file bytes
 * [file_done, file_done+chunk) at the OVERLAPPED file offset, with the response head
 * prepended only on the first chunk. Re-armed by the KL_IOCP_SENDFILE completion until the
 * whole file is out, so the driver still sees ONE KL_COMP_WRITE (head+file as a unit) and
 * memory stays bounded (one op, ≤1 in flight). Returns 0 on posted/pending, -1 on error. */
static int iocp_post_transmitfile_chunk(KlIocpOp *op) {
    uint64_t remaining = op->file_total - op->file_done;
    DWORD    cap = iocp_tf_chunk_cap();
    DWORD    chunk = (remaining < (uint64_t)cap) ? (DWORD)remaining : cap;
    op->file_chunk = chunk;

    memset(&op->ov, 0, sizeof(op->ov));   /* fresh op state; carry the file offset in it */
    op->ov.Offset     = (DWORD)(op->file_done & 0xFFFFFFFFu);
    op->ov.OffsetHigh = (DWORD)(op->file_done >> 32);

    TRANSMIT_FILE_BUFFERS tb;
    memset(&tb, 0, sizeof(tb));
    if (op->file_done == 0 && op->send_total > 0) {   /* head rides only the first chunk */
        tb.Head = op->sendbuf;
        tb.HeadLength = (DWORD)op->send_total;
    }
    /* TransmitFile reads a byte count of 0 as "the whole file": with nothing to send from the
     * file, pass no file at all, so only the head goes out. */
    BOOL ok = TransmitFile((SOCKET)op->stream->fd, chunk ? op->file_h : NULL, chunk, 0, &op->ov,
                           &tb, 0);
    if (!ok && WSAGetLastError() != WSA_IO_PENDING)
        return -1;
    return 0;
}

static int iocp_comp_post_sendfile(KlStream *stream, const KlIoVec *head_iov, int head_n,
                          size_t head_total, int file_fd, uint64_t count) {
    HANDLE hfile = (HANDLE)_get_osfhandle(file_fd);
    if (hfile == INVALID_HANDLE_VALUE) return -1;

    KlIocpOp *op = kl_malloc(stream->alloc, sizeof(*op));
    if (!op) return -1;
    memset(op, 0, sizeof(*op));
    op->type = KL_IOCP_SENDFILE;
    op->alloc = stream->alloc;
    op->stream = stream;
    op->file_h = hfile;
    op->file_total = count;
    op->file_done = 0;
    iocp_op_register(stream->ctx->loop._backend, op, (SOCKET)stream->fd);

    /* Copy the response head: TransmitFile's head buffer must outlive the op. */
    op->send_total = head_total;
    op->sendbuf = kl_malloc(stream->alloc, head_total ? head_total : 1);
    if (!op->sendbuf) { op->send_total = 0; iocp_op_free(op); return -1; }
    size_t off = 0;
    for (int i = 0; i < head_n; i++) {
        memcpy(op->sendbuf + off, head_iov[i].base, head_iov[i].len);
        off += head_iov[i].len;
    }

    /* A file larger than TransmitFile's ~2 GiB per-call cap is sent as several
     * offset-advancing chunks, each re-posted from the KL_IOCP_SENDFILE completion (the
     * head rides only the first). Post the first chunk here. */
    if (iocp_post_transmitfile_chunk(op) < 0) { iocp_op_free(op); return -1; }
    return 0;
}

/* Post one overlapped UDP receive on the completion loop. Prefers WSARecvMsg
 * (WSAID_WSARECVMSG) so an IP_PKTINFO control message yields the datagram's local
 * (destination) address (KlCompletionEvent.local, used for source-pinned reply-from):
 * the Winsock analogue of the io_uring/pollcomp recvmsg path, sharing the fetch + parse with
 * the readiness Windows recv (udp_cmsg_win.h). Falls back to WSARecvFrom (source address
 * only, local left 0) if the extension is unavailable. Either way the completion surfaces a
 * KL_COMP_DGRAM_RECV event. */
/* ICMP reports skipped per issue before the receive yields to the rest of the loop (bounds the
 * re-issue loop; the receive is issued again from the next drain, never failed for it). */
#define KL_IOCP_ICMP_REPORT_SKIP_MAX 16

/* Issue (or re-issue) the op's overlapped datagram receive on op->op_sock, from fresh op state.
 * Returns 0 when a completion packet will follow, else the Winsock error the call failed with at
 * issue (no packet queued). A failure that is an ICMP report about an earlier send (see
 * kl_udp_win_is_icmp_report) yielded nothing, so the receive is simply issued again. Past
 * KL_IOCP_ICMP_REPORT_SKIP_MAX reports in one call the op posts its own zero-byte packet
 * (dg_requeued) and returns 0: the drain then issues it again, after whatever else is ready, so a
 * socket flooded with reports neither stalls the loop nor loses its receive (the readiness receive
 * reports would-block at the same bound and is readable again next poll). */
static int iocp_dgram_recv_issue(KlIocpState *st, KlIocpOp *op) {
    for (int skipped = 0;; skipped++) {
        memset(&op->ov, 0, sizeof(op->ov));
        op->src_len = (int)sizeof(op->src);
        int rc;
        if (op->via_recvmsg) {
            LPFN_WSARECVMSG recvmsg = kl_udp_win_get_recvmsg(op->op_sock);
            if (!recvmsg) return WSAEINVAL;
            op->ubuf.len = (ULONG)op->buflen;
            op->ubuf.buf = (char *)op->buf;
            op->umsg.name = (SOCKADDR *)&op->src;
            op->umsg.namelen = (INT)sizeof(op->src);
            op->umsg.lpBuffers = &op->ubuf;
            op->umsg.dwBufferCount = 1;
            op->umsg.Control.len = (ULONG)sizeof(op->uctrl);
            op->umsg.Control.buf = op->uctrl;
            op->umsg.dwFlags = 0;
            DWORD recvd = 0;
            rc = recvmsg(op->op_sock, &op->umsg, &recvd, &op->ov, NULL);
        } else {
            /* Fallback: no WSARecvMsg extension, source address only. The WSABUF array is
             * captured by the call, so a stack WSABUF is fine here. */
            WSABUF buf = { (ULONG)op->buflen, (char *)op->buf };
            DWORD flags = 0, recvd = 0;
            rc = WSARecvFrom(op->op_sock, &buf, 1, &recvd, &flags,
                             (struct sockaddr *)&op->src, &op->src_len, &op->ov, NULL);
        }
        if (rc != SOCKET_ERROR) return 0;
        int e = WSAGetLastError();
        if (e == WSA_IO_PENDING) return 0;
        if (!kl_udp_win_is_icmp_report(e)) return e;
        if (skipped + 1 >= KL_IOCP_ICMP_REPORT_SKIP_MAX) {
            memset(&op->ov, 0, sizeof(op->ov));
            op->dg_requeued = 1;
            if (PostQueuedCompletionStatus(st->port, 0, 0, &op->ov)) return 0;
            op->dg_requeued = 0;
            return e;                    /* the port refused the packet: report the receive failed */
        }
    }
}

static int iocp_comp_post_dgram_recv(struct KlEventCtx *ctx, const KlDgramRecvOp *rop) {
    KlIocpState *st = ctx->loop._backend;
    KlIocpOp *op = kl_malloc(st->alloc, sizeof(*op));
    if (!op) return -1;                 /* nothing taken → caller releases its retained token ref */
    memset(op, 0, sizeof(*op));
    op->type = KL_IOCP_DGRAM_RECV;
    op->alloc = st->alloc;
    /* The receive buffer + capture flags travel in the descriptor; the op never dereferences a transport.
     * The buffer stays valid because the token ref (transferred below) pins it past the op's lifetime. */
    op->buf        = rop->buf;
    op->buflen     = rop->cap;
    op->dg_pktinfo = (rop->capture & KL_DGRAM_RX_PKTINFO) != 0;
    iocp_op_register(st, op, (SOCKET)rop->fd);
    op->via_recvmsg = kl_udp_win_get_recvmsg((SOCKET)rop->fd) != NULL;

    if (iocp_dgram_recv_issue(st, op) != 0) {
        iocp_op_free(op);                      /* life unset → no release */
        return -1;
    }
    op->life = rop->life;      /* TRANSFERRED into the op (no retain) */
    return 0;
}

/* Post one overlapped WSASendTo for a UDP socket. Copies the datagram + its
 * destination into the op (owned until completion); surfaces KL_COMP_DGRAM_SEND. */
static int iocp_comp_post_dgram_send(struct KlEventCtx *ctx, const KlDgramSendOp *sop) {
    KlIocpState *st = ctx->loop._backend;
    /* No memory for the op or its payload copy is a passing shortage that concerns this datagram
     * only: KL_COMP_POST_DROPPED drops it and keeps the send side. */
    KlIocpOp *op = kl_malloc(st->alloc, sizeof(*op));
    if (!op) return KL_COMP_POST_DROPPED;   /* nothing taken → caller releases its ref */
    memset(op, 0, sizeof(*op));
    op->type = KL_IOCP_DGRAM_SEND;
    op->alloc = st->alloc;
    op->send_total = sop->len;
    iocp_op_register(st, op, (SOCKET)sop->fd);

    op->sendbuf = kl_malloc(st->alloc, sop->len ? sop->len : 1);
    if (!op->sendbuf) {                     /* life unset → caller releases */
        op->send_total = 0; iocp_op_free(op); return KL_COMP_POST_DROPPED;
    }
    memcpy(op->sendbuf, sop->data, sop->len);   /* COPY payload before accept */
    /* Marshal the neutral dest to a Winsock sockaddr (op->src holds the send dest here). */
    if (sop->dest && kl_sockaddr_family(sop->dest) != KL_AF_UNSPEC)
        op->src_len = (int)kl_sockaddr_to_native(sop->dest, &op->src);
    /* The WSABUF lives in the op: overlapped WSASend calls retain the buffer array until completion. */
    op->ubuf.len = (ULONG)sop->len;
    op->ubuf.buf = op->sendbuf;

    /* Source-pin / per-packet TOS → overlapped WSASendMsg with a control message; ALL descriptor objects
     * (WSAMSG, WSABUF, name, control) live in the op and survive until the terminal completion (§1b).
     * Plain sends keep overlapped WSASendTo. */
    int want_ctrl = (sop->src && kl_sockaddr_family(sop->src) != KL_AF_UNSPEC) || sop->tos >= 0;
    LPFN_WSASENDMSG fn = want_ctrl ? kl_udp_win_get_sendmsg((SOCKET)sop->fd) : NULL;
    /* A REQUESTED control send with no WSASendMsg extension must FAIL; never fall back to WSASendTo and
     * silently drop the source-pin/TOS (the seam must be correct for custom providers / runtime
     * extension failure, not just the capability-gated built-in provider). */
    if (want_ctrl && !fn) { iocp_op_free(op); return -1; }
    DWORD sent = 0;
    int rc;
    if (fn) {
        struct sockaddr_storage sss;
        const struct sockaddr *src_sa = NULL;
        if (sop->src && kl_sockaddr_family(sop->src) != KL_AF_UNSPEC && kl_sockaddr_to_native(sop->src, &sss))
            src_sa = (const struct sockaddr *)&sss;
        int fam = kl_udp_win_send_family((SOCKET)sop->fd,
                                         op->src_len ? (struct sockaddr *)&op->src : NULL, src_sa);
        if (fam < 0) { iocp_op_free(op); return -1; }   /* undeterminable family → fail the post */
        ULONG clen;
        if (kl_udp_win_build_control((unsigned char *)op->uctrl, sizeof(op->uctrl),
                                     src_sa, sop->tos, fam, &clen) != 0) {
            iocp_op_free(op); return -1;   /* requested source-pin/TOS could not be built → fail the post */
        }
        memset(&op->umsg, 0, sizeof(op->umsg));
        op->umsg.name = op->src_len ? (SOCKADDR *)&op->src : NULL;
        op->umsg.namelen = op->src_len;
        op->umsg.lpBuffers = &op->ubuf;
        op->umsg.dwBufferCount = 1;
        if (clen) { op->umsg.Control.buf = op->uctrl; op->umsg.Control.len = clen; }
        rc = fn((SOCKET)sop->fd, &op->umsg, 0, &sent, &op->ov, NULL);
    } else {
        rc = WSASendTo((SOCKET)sop->fd, &op->ubuf, 1, &sent, 0,
                       (struct sockaddr *)&op->src, op->src_len, &op->ov, NULL);
    }
    if (rc == SOCKET_ERROR) {
        int e = WSAGetLastError();
        if (e != WSA_IO_PENDING) {
            iocp_op_free(op);                  /* life unset → caller releases */
            /* Failed at issue, so no packet follows. A refusal of this one datagram (no route, a
             * broadcast without SO_BROADCAST, a full buffer, ...) leaves the socket usable. */
            return kl_udp_win_send_err_is_per_datagram(e) ? KL_COMP_POST_DROPPED : -1;
        }
    }
    op->life = sop->life;               /* TRANSFERRED into the op (no retain) */
    return 0;
}

/* Cancel the outstanding datagram op(s) of `kind` for `life`: CancelIoEx the matching
 * overlapped(s); the forced ERROR_OPERATION_ABORTED completion drains + releases the token ref (the
 * same mechanism the per-fd cancel relies on). Idempotent; NO ref release here. */
static int iocp_comp_cancel_dgram(struct KlEventCtx *ctx, KlCompLife *life, KlDgramOpKind kind) {
    KlIocpState *st = ctx->loop._backend;
    KlIocpOpType want = (kind == KL_DGRAM_OP_SEND) ? KL_IOCP_DGRAM_SEND : KL_IOCP_DGRAM_RECV;
    for (KlIocpOp *o = st->ops; o; o = o->g_next)
        if (o->life == life && o->type == want) {
            o->dg_cancelled = 1;   /* a report completing now must finish the op, not re-issue it */
            CancelIoEx((HANDLE)(uintptr_t)o->op_sock, &o->ov);
        }
    return 0;
}

/* ── Named-pipe byte I/O (completion_pipe.h) ─────────────────────────────────────────────────
 *
 * ReadFile / WriteFile on an overlapped pipe HANDLE, on the same port and through the same op
 * registry, teardown quiesce and life-token routing as every other op. No readiness is involved:
 * The Windows readiness backend (select()) cannot watch a HANDLE, and nothing here pretends it can. */

/* One Win32 call per issue; pipe I/O lengths are DWORD, so a larger write goes out in pieces the
 * drain re-posts (like a partial WSASend). */
#define KL_IOCP_PIPE_IO_MAX 0x40000000u

/* Issue (or re-issue) the op's ReadFile/WriteFile/ConnectNamedPipe. Every return of 0 guarantees EXACTLY ONE
 * completion packet for this issue: the OS queues one for success and for ERROR_IO_PENDING, and for
 * a failure it reports at once (ERROR_BROKEN_PIPE on a disconnected pipe, ...) it queues none, so we
 * queue one ourselves carrying the error in op->pipe_err. That keeps EOF and errors on the ordinary
 * asynchronous path rather than failing the post synchronously, which the stream would treat as an
 * arm failure with no terminal delivery. -1 only if even the self-queue failed (nothing pending). */
static int iocp_pipe_issue(KlIocpState *st, KlIocpOp *op) {
    memset(&op->ov, 0, sizeof(op->ov));
    op->pipe_err = 0;
    BOOL r;
    if (op->type == KL_IOCP_PIPE_READ) {
        r = ReadFile(op->op_handle, op->buf, (DWORD)op->buflen, NULL, &op->ov);
    } else if (op->type == KL_IOCP_PIPE_ACCEPT) {
        /* A client that connected before this call yields ERROR_PIPE_CONNECTED with NO packet; it
         * falls through to the self-queue below and the drain treats it as a successful accept. */
        r = ConnectNamedPipe(op->op_handle, &op->ov);
    } else {
        size_t left = op->send_total - op->send_done;
        if (left > KL_IOCP_PIPE_IO_MAX) left = KL_IOCP_PIPE_IO_MAX;
        r = WriteFile(op->op_handle, op->sendbuf + op->send_done, (DWORD)left, NULL, &op->ov);
    }
    if (r) return 0;
    DWORD e = GetLastError();
    if (e == ERROR_IO_PENDING) return 0;
    op->pipe_err = e ? e : ERROR_GEN_FAILURE;
    return PostQueuedCompletionStatus(st->port, 0, 0, &op->ov) ? 0 : -1;
}

/* Turn one dequeued pipe completion into (at most) one KL_COMP_PIPE_* event. Returns 1 if `ev` was
 * filled (the caller counts it), 0 if the op was re-issued or dropped. The op is freed here unless it
 * was re-issued. The token ref moves op → event; iocp_op_free releases it when no event is emitted. */
static int iocp_pipe_complete(KlIocpState *st, KlIocpOp *op, DWORD bytes, KlCompletionEvent *ev) {
    DWORD err = op->pipe_err;
    DWORD xfer = bytes;
    if (!err) {
        DWORD x = 0;
        if (GetOverlappedResult(op->op_handle, &op->ov, &x, FALSE)) xfer = x;
        else err = GetLastError();
    }
    /* Byte read mode never reports it, but a message-mode server can still hand a byte-mode reader a
     * whole buffer and flag the rest as more to come; the bytes are good. */
    if (err == ERROR_MORE_DATA) err = 0;

    if (st->quiescing) { iocp_op_free(op); return 0; }   /* teardown: no re-issue, no event */

    memset(ev, 0, sizeof(*ev));
    if (op->type == KL_IOCP_PIPE_ACCEPT) {
        /* ERROR_PIPE_CONNECTED is a client that won the race to the instance: connected, success. */
        if (err == ERROR_PIPE_CONNECTED) err = 0;
        ev->kind = KL_COMP_PIPE_ACCEPT;
        ev->ok   = err ? 0 : 1;
    } else if (op->type == KL_IOCP_PIPE_READ) {
        /* A successful ZERO-byte read is a peer's zero-length WriteFile, not EOF: re-issue it rather
         * than hand the stream an empty delivery. EOF is ERROR_BROKEN_PIPE (all server handles
         * closed or disconnected), which surfaces as ok=0 below like every other failure. */
        if (!err && xfer == 0) {
            if (!op->pipe_cancelled && iocp_pipe_issue(st, op) == 0) return 0;
            err = ERROR_GEN_FAILURE;
        }
        ev->kind  = KL_COMP_PIPE_READ;
        ev->bytes = err ? 0 : (size_t)xfer;
        ev->ok    = err ? 0 : 1;
    } else {
        if (!err) op->send_done += xfer;
        if (!err && xfer > 0 && op->send_done < op->send_total) {
            if (!op->pipe_cancelled && iocp_pipe_issue(st, op) == 0)
                return 0;                                 /* partial: send the rest first */
            err = ERROR_GEN_FAILURE;
        }
        ev->kind  = KL_COMP_PIPE_WRITE;
        ev->bytes = op->send_done;
        ev->ok    = (!err && op->send_done == op->send_total) ? 1 : 0;
    }
    ev->life = op->life; op->life = NULL;   /* transfer; released by the owner's dispatch */
    iocp_op_free(op);
    return 1;
}

int kl_comp_pipe_available(const struct KlEventCtx *ctx) {
    /* The compiled-in IOCP engine only: a runtime-installed provider (loop.ops) has no pipe ops. */
    return (ctx && !ctx->loop.ops && ctx->loop._backend) ? 1 : 0;
}

int kl_comp_pipe_attach(struct KlEventCtx *ctx, KlPipeHandle *h) {
    if (!kl_comp_pipe_available(ctx) || !h) return -1;
    KlIocpState *st = ctx->loop._backend;
    return CreateIoCompletionPort((HANDLE)h, st->port, 0, 0) ? 0 : -1;
}

int kl_comp_pipe_post(struct KlEventCtx *ctx, const KlPipeIoOp *pop) {
    if (!kl_comp_pipe_available(ctx) || !pop || !pop->h) return -1;
    KlIocpState *st = ctx->loop._backend;
    int is_accept = (pop->kind == KL_PIPE_OP_ACCEPT);
    int is_read = (pop->kind == KL_PIPE_OP_READ);
    if (!is_accept && (pop->len == 0 || (is_read ? !pop->buf : !pop->data))) return -1;

    KlIocpOp *op = kl_malloc(st->alloc, sizeof(*op));
    if (!op) return -1;                           /* nothing taken → caller releases its ref */
    memset(op, 0, sizeof(*op));
    op->type      = is_accept ? KL_IOCP_PIPE_ACCEPT : is_read ? KL_IOCP_PIPE_READ : KL_IOCP_PIPE_WRITE;
    op->alloc     = st->alloc;
    op->op_handle = (HANDLE)pop->h;
    if (is_accept) {
        /* no buffer: the completion only reports whether a client connected */
    } else if (is_read) {
        op->buf    = pop->buf;                    /* LENT: the token owns it past this op */
        op->buflen = pop->len > KL_IOCP_PIPE_IO_MAX ? KL_IOCP_PIPE_IO_MAX : pop->len;
    } else {
        op->sendbuf = kl_malloc(st->alloc, pop->len);
        if (!op->sendbuf) { kl_free(st->alloc, op, sizeof(*op)); return -1; }
        memcpy(op->sendbuf, pop->data, pop->len);  /* COPIED before a successful return */
        op->send_total = pop->len;
    }
    iocp_op_register(st, op, INVALID_SOCKET);
    if (iocp_pipe_issue(st, op) < 0) {
        iocp_op_free(op);                         /* life unset → caller releases */
        return -1;
    }
    op->life = pop->life;                         /* TRANSFERRED into the op (no retain) */
    return 0;
}

void kl_comp_pipe_cancel(struct KlEventCtx *ctx, const struct KlCompLife *life, KlPipeOpKind kind) {
    if (!kl_comp_pipe_available(ctx) || !life) return;
    KlIocpState *st = ctx->loop._backend;
    KlIocpOpType want = (kind == KL_PIPE_OP_WRITE)  ? KL_IOCP_PIPE_WRITE
                      : (kind == KL_PIPE_OP_ACCEPT) ? KL_IOCP_PIPE_ACCEPT : KL_IOCP_PIPE_READ;
    /* An op whose error was self-queued has no kernel I/O left, so CancelIoEx finds nothing; its
     * packet is already on the port and completes it regardless. */
    for (KlIocpOp *o = st->ops; o; o = o->g_next)
        if (o->life == life && o->type == want) {
            o->pipe_cancelled = 1;   /* a zero-byte read or partial write must not re-issue now */
            CancelIoEx(o->op_handle, &o->ov);
        }
}

/* Classify retirement (§4.3): a matching op still in the global registry is PENDING (its aborted
 * completion has not yet drained + released); none tracked means it physically retired. IOCP never
 * quarantines: a posted overlapped always yields a completion the drain reaps. */
static KlDgramRetireResult iocp_comp_retire_dgram(struct KlEventCtx *ctx, KlCompLife *life,
                                                  KlDgramOpKind kind, int *transport_err) {
    const KlIocpState *st = ctx->loop._backend;
    KlIocpOpType want = (kind == KL_DGRAM_OP_SEND) ? KL_IOCP_DGRAM_SEND : KL_IOCP_DGRAM_RECV;
    if (transport_err) *transport_err = 0;
    for (const KlIocpOp *o = st->ops; o; o = o->g_next)
        if (o->life == life && o->type == want) return KL_DGRAM_RETIRE_PENDING;
    return KL_DGRAM_RETIRE_RETIRED;
}

/* Fetch the ConnectEx extension pointer for `s` (per-socket WSAIoctl, as MSDN requires). */
static LPFN_CONNECTEX iocp_get_connectex(SOCKET s) {
    LPFN_CONNECTEX fn = NULL;
    GUID guid = WSAID_CONNECTEX;
    DWORD b = 0;
    if (WSAIoctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER, &guid, sizeof(guid),
                 &fn, sizeof(fn), &b, NULL, NULL) == SOCKET_ERROR)
        return NULL;
    return fn;
}

/* Post an outbound connect via ConnectEx. ConnectEx requires: (1) the socket bound
 * (to the wildcard address of the dest's family), (2) the socket associated with the IOCP
 * port so its completion is delivered, and (3) SO_UPDATE_CONNECT_CONTEXT set after success
 * (done in the drain). The dest is marshalled into the op's `src` storage; the completion
 * surfaces KL_COMP_CONNECT against the client's tagged watcher (he_on_writable re-checks
 * SO_ERROR, which is valid after SO_UPDATE_CONNECT_CONTEXT). Returns 0 posted, -1 on failure. */
static int iocp_comp_post_connect(struct KlEventCtx *ctx, KlSocketHandle fd,
                                  const KlSockAddr *addr, void *watcher_udata) {
    KlIocpState *st = ctx->loop._backend;
    SOCKET s = (SOCKET)fd;

    struct sockaddr_storage dst;
    int dstlen = (addr && kl_sockaddr_family(addr) != KL_AF_UNSPEC)
                     ? (int)kl_sockaddr_to_native(addr, &dst) : 0;
    if (dstlen == 0) return -1;

    /* ConnectEx requires an explicitly-bound socket. Bind to the wildcard addr of the same
     * family (port 0 = ephemeral). */
    struct sockaddr_storage any;
    memset(&any, 0, sizeof(any));
    any.ss_family = dst.ss_family;
    int anylen = (dst.ss_family == AF_INET6)
                     ? (int)sizeof(struct sockaddr_in6) : (int)sizeof(struct sockaddr_in);
    if (bind(s, (struct sockaddr *)&any, anylen) == SOCKET_ERROR &&
        WSAGetLastError() != WSAEINVAL)   /* WSAEINVAL = already bound, fine */
        return -1;

    LPFN_CONNECTEX connectex = iocp_get_connectex(s);
    if (!connectex) return -1;

    /* Associate the connecting socket with the port (untagged key is fine; dispatch is by
     * OVERLAPPED/CONTAINING_RECORD, not key; use the watcher for symmetry). */
    /* Recorded too, so the client's watcher on it is accepted later. */
    uint64_t serial = 0;
    if (iocp_try_fresh(st, s, (ULONG_PTR)watcher_udata, &serial) <= 0)
        return -1;

    KlIocpOp *op = kl_malloc(st->alloc, sizeof(*op));
    if (!op) return -1;
    memset(op, 0, sizeof(*op));
    op->type = KL_IOCP_CONNECT;
    op->alloc = st->alloc;
    op->accept_sock = s;                 /* the connecting socket */
    op->watcher_udata = watcher_udata;
    memcpy(&op->src, &dst, (size_t)dstlen);
    op->src_len = dstlen;
    iocp_op_register(st, op, s);         /* ConnectEx overlapped runs on the connecting socket */

    /* Track the op so a later iocp_comp_cancel(fd) can mark it aborted. */
    KlIocpConnect *tr = kl_malloc(st->alloc, sizeof(*tr));
    if (!tr) { iocp_op_free(op); return -1; }
    tr->fd = s;
    tr->op = op;
    tr->next = st->connects;
    st->connects = tr;

    DWORD sent = 0;
    BOOL ok = connectex(s, (struct sockaddr *)&op->src, dstlen, NULL, 0, &sent, &op->ov);
    if (!ok && WSAGetLastError() != WSA_IO_PENDING) {
        st->connects = tr->next;
        kl_free(st->alloc, tr, sizeof(*tr));
        iocp_op_free(op);
        return -1;
    }
    return 0;
}

/* Unlink + free the connect tracker for `op` (if present). Returns whether it was aborted. */
static int iocp_connect_untrack(KlIocpState *st, const KlIocpOp *op) {
    int aborted = 0;
    for (KlIocpConnect **link = &st->connects; *link; link = &(*link)->next)
        if ((*link)->op == op) {
            KlIocpConnect *tr = *link;
            *link = tr->next;
            aborted = op->watcher_removed;   /* set by iocp_comp_cancel */
            kl_free(st->alloc, tr, sizeof(*tr));
            break;
        }
    return aborted;
}

/* First-drain setup: load the extension fn pointers off the listen socket, learn
 * its address family, and store it. Idempotent: latches on st->started so the server
 * may call it every tick. Server-scoped (needs the listen socket); keeps kl_comp_drain
 * ctx-scoped/server-agnostic. Post-driven: returns the AcceptEx window
 * (KL_IOCP_ACCEPT_BACKLOG) and posts NOTHING; the completion KlListener posts that many
 * AcceptEx ops, one reserved pool credit each, and replenishes one per accept completion. */
static int iocp_comp_prime_accepts(struct KlEventCtx *ctx, KlSocketHandle listen_fd) {
    if (!ctx) return -1;
    KlIocpState *st = ctx->loop._backend;
    if (st->started)
        return KL_IOCP_ACCEPT_BACKLOG;

    SOCKET lst = (SOCKET)listen_fd;
    st->listen_fd = lst;
    GUID g_accept = WSAID_ACCEPTEX;
    GUID g_addrs  = WSAID_GETACCEPTEXSOCKADDRS;
    DWORD b = 0;
    if (WSAIoctl(lst, SIO_GET_EXTENSION_FUNCTION_POINTER, &g_accept, sizeof(g_accept),
                 &st->acceptex, sizeof(st->acceptex), &b, NULL, NULL) == SOCKET_ERROR)
        return -1;
    if (WSAIoctl(lst, SIO_GET_EXTENSION_FUNCTION_POINTER, &g_addrs, sizeof(g_addrs),
                 &st->get_sockaddrs, sizeof(st->get_sockaddrs), &b, NULL, NULL) == SOCKET_ERROR)
        return -1;

    struct sockaddr_storage sa;
    int salen = (int)sizeof(sa);
    st->accept_family = AF_INET;
    if (getsockname(lst, (struct sockaddr *)&sa, &salen) == 0)
        st->accept_family = sa.ss_family;

    st->started = 1;
    return KL_IOCP_ACCEPT_BACKLOG;   /* window; the listener posts the AcceptEx ops */
}

/* Cancel outstanding overlapped ops on `fd` (idle-timeout sweep, release). CancelIoEx aborts the
 * pending WSARecv/WSASend/TransmitFile; each aborted op still completes via GetQueuedCompletionStatus
 * with an error, so the driver releases the connection through its normal completion path
 * (no dangling op, no double release).
 *
 * A send can be between kernel I/Os when the cancel comes: its last WSASend or TransmitFile chunk
 * succeeded part-way and that packet is queued, not yet drained, so CancelIoEx finds nothing to
 * abort. Every WRITE/SENDFILE op registered on `fd` is therefore marked (send_cancelled), and the
 * drain ends a marked op that is not complete as a failed write instead of re-posting its rest. So
 * one cancel ends every send in every interleaving: a pending one is aborted, a queued partial one
 * is not re-posted, and a re-post already issued is pending, so the CancelIoEx below aborts it.
 * The mark lives on the op, which is that send's identity until its terminal completion frees it.
 * `fd` only selects the ops at the moment of the cancel: an op is marked when both the socket it was
 * posted on and its stream's socket are `fd`. The caller still holds the socket open then, so no
 * other socket can have that value, and no op from an earlier socket of that value is still
 * registered: the HTTP driver closes a connection's socket only once its posted ops have all
 * completed (comp_ops / comp_closing). Were that broken, such an op was ended by its socket's close,
 * and the mark would only keep it from being re-posted. A per-op generation carried through the
 * cancel would make the backend independent of that rule, but needs a seam change (the cancel names
 * only a socket), which nothing needs today.
 *
 * The NULL OVERLAPPED cancels ALL outstanding I/O the loop thread issued on `fd`, which is
 * exactly what we want when tearing a connection down (recv and, if any, an in-flight send).
 * Each cancelled op posts its own completion, and the driver releases the conn from the last
 * one; the ≤N-completions-then-release accounting lives in the driver, so cancelling all of a
 * dying fd's ops here is safe. Single-loop-thread, so no cross-thread cancel race. */
static void iocp_comp_cancel(struct KlEventCtx *ctx, KlSocketHandle fd) {
    KlIocpState *st = ctx->loop._backend;
    /* A tracked ConnectEx op on this fd: mark it aborted so its (CancelIoEx-forced)
     * completion is DROPPED in the drain; the client frees the detached watcher + closes the
     * socket right after this, so the completion must not dispatch against freed memory. */
    for (KlIocpConnect *tr = st->connects; tr; tr = tr->next)
        if (tr->fd == (SOCKET)fd) tr->op->watcher_removed = 1;
    for (KlIocpOp *o = st->ops; o; o = o->g_next)
        if ((o->type == KL_IOCP_WRITE || o->type == KL_IOCP_SENDFILE) && o->op_sock == (SOCKET)fd &&
            o->stream && o->stream->fd == fd)   /* posted on this socket, for the stream that owns it */
            o->send_cancelled = 1;   /* a part-way completion ends the send: never re-posted */
    BOOL cx = CancelIoEx((HANDLE)(uintptr_t)fd, NULL);
    kl_diag("CANCEL fd,ok,gle", (long long)fd, cx, cx ? 0 : (long long)GetLastError(), 0);
}

#ifdef KEEL_IOCP_TEST_HOOKS
/* Test seams, so a test can place a cancel exactly between kernel events of a send.
 * kl_iocp_test_send_registered: 1 while a send op posted on `stream` is registered (in the kernel,
 * or its packet not yet drained), 0 once the drain retired it.
 * kl_iocp_test_send_queued: waits up to `timeout_ms` for the completion packet of that send to be on
 * the port, and returns 1 with it (and every packet dequeued on the way) queued again, in order,
 * for the drain; 0 if none arrived. The packet carries its bytes, and the send's status is already
 * in its OVERLAPPED, so the drain sees exactly what it would have. The kernel I/O is complete then,
 * so a cancel issued next finds nothing to abort: the interleaving a cancel racing a part-way
 * completion produces. */
int kl_iocp_test_send_registered(struct KlEventCtx *ctx, const KlStream *stream);
int kl_iocp_test_send_registered(struct KlEventCtx *ctx, const KlStream *stream) {
    const KlIocpState *st = ctx->loop._backend;
    for (const KlIocpOp *o = st->ops; o; o = o->g_next)
        if ((o->type == KL_IOCP_WRITE || o->type == KL_IOCP_SENDFILE) && o->stream == stream)
            return 1;
    return 0;
}
int kl_iocp_test_send_queued(struct KlEventCtx *ctx, const KlStream *stream, int timeout_ms);
int kl_iocp_test_send_queued(struct KlEventCtx *ctx, const KlStream *stream, int timeout_ms) {
    KlIocpState *st = ctx->loop._backend;
    OVERLAPPED_ENTRY held[64];
    ULONG nheld = 0;
    int found = 0;
    const ULONGLONG until = GetTickCount64() + (ULONGLONG)(timeout_ms > 0 ? timeout_ms : 0);
    while (!found && nheld < 64) {
        const ULONGLONG now = GetTickCount64();
        ULONG got = 0;
        if (now >= until ||
            !GetQueuedCompletionStatusEx(st->port, &held[nheld], 1, &got, (DWORD)(until - now), FALSE) ||
            got == 0)
            break;
        const KlIocpOp *op = CONTAINING_RECORD(held[nheld].lpOverlapped, KlIocpOp, ov);
        nheld++;
        if (iocp_op_owned(st, op) && (op->type == KL_IOCP_WRITE || op->type == KL_IOCP_SENDFILE) &&
            op->stream == stream)
            found = 1;
    }
    for (ULONG i = 0; i < nheld; i++)
        (void)PostQueuedCompletionStatus(st->port, held[i].dwNumberOfBytesTransferred,
                                         held[i].lpCompletionKey, held[i].lpOverlapped);
    return found;
}
#endif

/* Source (peer) of a completed datagram receive: WSARecvMsg fills umsg.namelen, WSARecvFrom fills
 * src_len. Filled by the kernel even for a ZERO-BYTE datagram, so parse it independent of byte count. */
static void iocp_dgram_parse_source(KlIocpOp *op, KlCompletionEvent *ev) {
    int slen = op->via_recvmsg ? (int)op->umsg.namelen : op->src_len;
    if (slen > 0)
        (void)kl_sockaddr_from_native(&ev->peer, (struct sockaddr *)&op->src, (socklen_t)slen);
}
/* Local (destination) address from the pktinfo control message: WSARecvMsg path only. */
static void iocp_dgram_parse_local(KlIocpOp *op, KlCompletionEvent *ev) {
    if (op->via_recvmsg && op->dg_pktinfo) {
        struct sockaddr_storage local_ss;
        socklen_t local_len = kl_udp_win_parse_local(&op->umsg, &local_ss);
        if (local_len)
            (void)kl_sockaddr_from_native(&ev->local, (struct sockaddr *)&local_ss, local_len);
    }
}

/* The drain's part in the watch lifecycle (see "Watch ownership"): retry the transient post
 * failures, and report the watches whose socket is in error. A watch waiting for its owner's re-arm
 * is left alone: the dispatch re-arm (kl_event_mod) posts it, and an orphan is never posted. Returns
 * the number of KL_COMP_WATCHER events written to `out` (at most `max`). */
static int iocp_watch_service(KlIocpState *st, KlCompletionEvent *out, int max, int *retry_pending) {
    *retry_pending = 0;
    if (st->quiescing) return 0;
    int count = 0;
    for (KlIocpWatch *w = st->watches; w; w = w->next) {
        KlIocpOp *op = w->op;
        if (!op || !op->watch_rearm || op->watcher_removed || op->watch_orphan) continue;
        if (op->watch_retry) {
            iocp_watch_arm(st, op);
            if (op->watch_retry) *retry_pending = 1;
            if (!op->watch_dead) continue;   /* posted, retrying, or found orphaned */
        }
        /* A socket in error is reported ready on every drain, as a readiness backend reports one
         * (level-triggered), so its owner's next read or write sees the error. Retiring it silently
         * left the owner waiting for an event that would never come. */
        if (op->watch_dead && count < max) {
            memset(&out[count], 0, sizeof(out[count]));
            out[count].kind = KL_COMP_WATCHER;
            out[count].target = op->watcher_udata;
            out[count].bytes = (size_t)op->watch_mask;
            out[count].ok = 1;
            count++;
        }
    }
    return count;
}

#include <stdio.h>
typedef struct { LONGLONG t; unsigned long long ms; const char *tag; long long a, b, c, d; } KlDiagRec;
static KlDiagRec g_diag[16384];
static volatile LONG g_diag_n;
void kl_diag(const char *tag, long long a, long long b, long long c, long long d) {
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    LONG n = InterlockedIncrement(&g_diag_n) - 1;
    KlDiagRec *r = &g_diag[(unsigned)n % 16384u];
    r->t = q.QuadPart; r->ms = (unsigned long long)kl_monotonic_ms(); r->tag = tag;
    r->a = a; r->b = b; r->c = c; r->d = d;
}
void kl_diag_dump(void) {
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    LONG n = g_diag_n, k = n > 600 ? n - 600 : 0;
    LONGLONG t0 = g_diag[(unsigned)k % 16384u].t;
    for (; k < n; k++) {
        const KlDiagRec *r = &g_diag[(unsigned)k % 16384u];
        fprintf(stderr, "DIAG %10lld us ms=%llu %s: %lld %lld %lld %lld\n",
                (long long)((r->t - t0) * 1000000 / f.QuadPart), r->ms, r->tag, r->a, r->b, r->c, r->d);
    }
    fflush(stderr);
}

static int iocp_comp_drain(struct KlEventCtx *ctx, KlCompletionEvent *out, int max, int timeout_ms) {
    KlIocpState *st = ctx->loop._backend;
    st->ctx = ctx;   /* watcher dispatches come from here: see KlIocpState.ctx */

    int retry_pending = 0;
    int count = iocp_watch_service(st, out, max, &retry_pending);
    if (count >= max) return count;
    if (count > 0) timeout_ms = 0;   /* events are already due: do not wait for more */
    else if (retry_pending && (timeout_ms < 0 || timeout_ms > 10))
        timeout_ms = 10;             /* a watcher re-post to retry: come back for it soon */

    OVERLAPPED_ENTRY entries[64];
    ULONG got = 0;
    ULONG want = ((ULONG)(max - count) < 64) ? (ULONG)(max - count) : 64;
    kl_diag("WAIT timeout", timeout_ms, 0, 0, 0);
    BOOL ok = GetQueuedCompletionStatusEx(st->port, entries, want, &got,
                                          (DWORD)timeout_ms, FALSE);
    { DWORD ge = ok ? 0 : GetLastError(); kl_diag("WAKE ok,got,gle", ok, got, ge, 0); SetLastError(ge); }
    if (!ok) {
        /* Distinguish an idle tick from a fatal loop error. WAIT_TIMEOUT is the normal
         * "no completions this tick" case. Anything else (e.g. ERROR_ABANDONED_WAIT_0
         * or ERROR_INVALID_HANDLE if the port is closed during shutdown) is a real error →
         * -1, so the run loop stops instead of silently spinning on a dead port. */
        return (GetLastError() == WAIT_TIMEOUT) ? count : -1;
    }

    for (ULONG i = 0; i < got && count < max; i++) {
        KlIocpOp *op = CONTAINING_RECORD(entries[i].lpOverlapped, KlIocpOp, ov);
        if (!iocp_op_owned(st, op)) continue;   /* another loop's op: drop it untouched */
        DWORD bytes = entries[i].dwNumberOfBytesTransferred;

        if (op->type == KL_IOCP_ACCEPT) {
            SOCKET lst = st->listen_fd;
            /* Whether this AcceptEx actually succeeded: a cancelled one (CancelIoEx on the listen
             * socket at listener close) completes here with an error status. On failure,
             * close the PRE-created accept socket (AcceptEx allocates it up front, no leak) and
             * deliver ok=0 so the completion listener retires this posted accept (returns its
             * credit). The overlapped is associated with the listen socket, so query it there. */
            iocp_accept_untrack(st, op);   /* completing: no longer close's responsibility */
            DWORD xfer = 0, flags = 0;
            if (!WSAGetOverlappedResult(lst, &op->ov, &xfer, FALSE, &flags)) {
                closesocket(op->accept_sock);   /* pre-created socket never handed off: close it */
                memset(&out[count], 0, sizeof(out[count]));
                out[count].kind = KL_COMP_ACCEPT;
                out[count].target = NULL;
                out[count].ok = 0;
                count++;
                iocp_op_free(op);
                continue;
            }
            setsockopt(op->accept_sock, SOL_SOCKET, SO_UPDATE_ACCEPT_CONTEXT,
                       (char *)&lst, sizeof(lst));
            struct sockaddr *local = NULL, *remote = NULL;
            int llen = 0, rlen = 0;
            st->get_sockaddrs(op->accept_buf, 0, (DWORD)KL_IOCP_ADDR_LEN,
                              (DWORD)KL_IOCP_ADDR_LEN, &local, &llen, &remote, &rlen);
            memset(&out[count], 0, sizeof(out[count]));
            out[count].kind = KL_COMP_ACCEPT;
            out[count].target = NULL;   /* ACCEPT: server recovered from ctx at dispatch */
            out[count].ok = 1;
            out[count].accepted_fd = (KlSocketHandle)op->accept_sock;
            if (rlen > 0 && remote)              /* native → neutral once, at the seam */
                (void)kl_sockaddr_from_native(&out[count].peer, remote,
                                              (socklen_t)rlen);
            count++;
            iocp_op_free(op);
        } else if (op->type == KL_IOCP_READ) {
            /* Raw bytes landed in the caller's buffer. For a TLS conn that buffer is the
             * HTTP adapter's per-conn ciphertext scratch; the adapter (comp_on_read) feeds
             * it to the engine. The backend has no TLS knowledge. */
            memset(&out[count], 0, sizeof(out[count]));
            out[count].kind = KL_COMP_READ;
            out[count].target = op->stream;
            out[count].bytes = bytes;
            out[count].ok = 1;
            count++;
            iocp_op_free(op);
        } else if (op->type == KL_IOCP_WRITE) {
            kl_diag("WRITE fd,bytes,status,cancelled", (long long)op->op_sock, bytes, (long long)op->ov.Internal, op->send_cancelled);
            op->send_done += bytes;
            op->stream->send_progress += (uint64_t)bytes;   /* a long send that moves is not idle */
            if (st->quiescing) { iocp_op_free(op); continue; }   /* teardown: no re-post */
            /* The send's own status (the OVERLAPPED's Internal NTSTATUS, read without touching a socket
             * that may already be closed). A failed or cancelled send (CancelIoEx at close completes
             * ABORTED, possibly having moved some bytes) is never re-posted: re-posting it to a client
             * that stopped reading left an op that never completed, and the closing connection's slot
             * with it. Nor is one cancelled after this part of it succeeded (send_cancelled): its
             * packet was queued when the cancel came, so the cancel aborted nothing, and a re-post
             * would be reached by none. Short of its total, it ends as a failed write. */
            int failed = op->ov.Internal != 0 ||
                         (op->send_cancelled && op->send_done < op->send_total);
            if (!failed && bytes > 0 && op->send_done < op->send_total) {
                /* Partial send: re-post the remainder; do NOT surface an event
                 * until the whole response is out (the driver sees full writes). */
                size_t rest = op->send_total - op->send_done;
                const size_t cap = iocp_send_cap();
                WSABUF buf = { (ULONG)(rest > cap ? cap : rest),
                               op->sendbuf + op->send_done };
                DWORD sent = 0;
                int rc = WSASend((SOCKET)op->stream->fd, &buf, 1, &sent, 0, &op->ov, NULL);
                if (rc == SOCKET_ERROR && WSAGetLastError() != WSA_IO_PENDING) {
                    memset(&out[count], 0, sizeof(out[count]));
                    out[count].kind = KL_COMP_WRITE;
                    out[count].target = op->stream;
                    out[count].ok = 0;
                    count++;
                    iocp_op_free(op);
                }
                continue;
            }
            memset(&out[count], 0, sizeof(out[count]));
            out[count].kind = KL_COMP_WRITE;
            out[count].target = op->stream;
            out[count].bytes = bytes;
            out[count].ok = !failed && bytes > 0;
            count++;
            iocp_op_free(op);
        } else if (op->type == KL_IOCP_DGRAM_RECV) {
            /* Teardown: a recv cancelled by iocp_quiesce_port_for_close completes here (ABORTED).
             * Drop it (the teardown reaper discards non-accept events anyway) and avoid touching a
             * socket that is about to be closed. */
            if (st->quiescing) { iocp_op_free(op); continue; }

            /* An ICMP report about an earlier send (WSAECONNRESET / WSAENETRESET) completed this
             * receive with no datagram. It is not a receive failure, so re-issue the same op (its
             * token ref and buffer stay with it) and surface nothing; a cancelled op is not re-issued,
             * and a re-issue that fails outright falls through as the failed receive it now is. */
            int reissue_failed = 0;   /* the OVERLAPPED was reset by the attempt: never re-read it */
            int requeue_cancelled = 0;   /* the op's own packet, after a cancel: it ends here */
            if (op->dg_requeued) {
                /* The op's own zero-byte packet (no receive was outstanding): issue it now, unless
                 * it was cancelled meanwhile, which ends it as the aborted receive it would have been. */
                op->dg_requeued = 0;
                if (op->dg_cancelled) {
                    requeue_cancelled = 1;
                } else {
                    if (iocp_dgram_recv_issue(st, op) == 0) continue;
                    reissue_failed = 1;
                }
            } else {
                DWORD rx = 0, rf = 0;
                if (!op->dg_cancelled &&
                    !WSAGetOverlappedResult(op->op_sock, &op->ov, &rx, FALSE, &rf) &&
                    kl_udp_win_is_icmp_report(WSAGetLastError())) {
                    if (iocp_dgram_recv_issue(st, op) == 0) continue;
                    reissue_failed = 1;
                }
            }

            /* The buffer + flags were COPIED at post; the token ref pins the buffer past this op.
             * Transfer the token ref op → event (released after dispatch); NULL op->life so
             * iocp_op_free does not double-release. Never dereference the transport owner. */
            memset(&out[count], 0, sizeof(out[count]));
            out[count].kind = KL_COMP_DGRAM_RECV;
            out[count].life = op->life; op->life = NULL;
            out[count].buf = op->buf;

            /* Classify the completed overlapped recv EXPLICITLY via the actual operation result (do
             * NOT assume success by byte count): a zero-length datagram is a real receive; a truncated
             * one is a captured-prefix success; a cancelled/failed one delivers nothing. The decision
             * itself is platform-agnostic + unit-tested (dgram_recv_classify.h); here we supply the
             * Winsock result and then parse the metadata it says is valid. */
            DWORD xfer = 0, wflags = 0;
            BOOL wok = (reissue_failed || requeue_cancelled)
                           ? FALSE
                           : WSAGetOverlappedResult(op->op_sock, &op->ov, &xfer, FALSE, &wflags);
            int werr = wok ? 0 : reissue_failed ? WSAECONNRESET
                               : requeue_cancelled ? WSA_OPERATION_ABORTED : WSAGetLastError();
            unsigned mflags = op->via_recvmsg ? op->umsg.dwFlags : wflags;
            KlDgramRecvClass cl = kl_dgram_recv_classify(wok, werr, WSAEMSGSIZE,
                                                         (size_t)xfer, mflags, MSG_TRUNC,
                                                         op->buflen);
            out[count].ok = cl.ok;
            out[count].tos = -1;   /* IOCP does not yet capture the RX TOS cmsg; surface
                                    * "none" explicitly, never a bogus 0. */
            if (cl.ok) {
                out[count].bytes = (DWORD)cl.bytes;
                out[count].truncated = cl.truncated;
                if (cl.parse_source) iocp_dgram_parse_source(op, &out[count]);
                if (cl.parse_local)  iocp_dgram_parse_local(op, &out[count]);
            }
            count++;
            iocp_op_free(op);
        } else if (op->type == KL_IOCP_DGRAM_SEND) {
            /* Whole datagram send done: surface the original len so the driver
             * releases exactly the reserved outstanding bytes (success or not). Transfer the token
             * ref op → event (released after dispatch); NULL op->life so iocp_op_free does not
             * double-release. */
            memset(&out[count], 0, sizeof(out[count]));
            out[count].kind = KL_COMP_DGRAM_SEND;
            out[count].life = op->life; op->life = NULL;
            out[count].bytes = op->send_total;
            /* Success is the operation's own result, not a byte count: a zero-length datagram is a
             * real, successful send with bytes == 0, which "bytes > 0" reported as a failure and so
             * poisoned the send path. A datagram goes whole or not at all. */
            {
                DWORD xfer = 0, sflags = 0;
                BOOL sok = WSAGetOverlappedResult(op->op_sock, &op->ov, &xfer, FALSE, &sflags);
                out[count].ok = sok && (size_t)xfer == op->send_total;
                /* A send that failed for a reason of that one datagram drops it, not the send side. */
                if (!sok) out[count].dropped = kl_udp_win_send_err_is_per_datagram(WSAGetLastError());
            }
            count++;
            iocp_op_free(op);
        } else if (op->type == KL_IOCP_PIPE_READ || op->type == KL_IOCP_PIPE_WRITE ||
                   op->type == KL_IOCP_PIPE_ACCEPT) {
            if (iocp_pipe_complete(st, op, bytes, &out[count]))
                count++;
        } else if (op->type == KL_IOCP_WATCHER) {
            /* A watcher socket became readable (wakeup write). Surface KL_COMP_WATCHER for
             * the driver to route to kl_event_dispatch, then re-post the WSARecv to keep
             * watching. If kl_event_del'd it (watcher_removed), this is the aborted
             * completion: just free the op. */
            if (op->watcher_removed) { iocp_op_free(op); continue; }
            /* Teardown: do NOT re-post; a fresh WSARecv would leave this op
             * kernel-owned when kl_event_close_builtin frees it (use-after-free). This completion
             * dequeued the op, so it is no longer kernel-owned: unlink it from st->watches and free
             * it now. Not surfaced (the teardown reaper drops non-accept events anyway). */
            if (st->quiescing) {
                for (KlIocpWatch **l = &st->watches; *l; l = &(*l)->next)
                    if ((*l)->op == op) {
                        KlIocpWatch *w = *l; *l = w->next; kl_free(st->alloc, w, sizeof(*w)); break;
                    }
                iocp_op_free(op);
                continue;
            }
            op->watch_rearm = 1;   /* dequeued: the op owns no kernel I/O from here */
            if (iocp_watch_closed(op)) {
                /* Ended by a close (or a cancel) that was not kl_event_del or an interest change
                 * (watcher_removed): the socket was closed without kl_event_del. Orphan the watch,
                 * silently: the handle value may already name another socket, so it is neither
                 * reported nor posted again. */
                op->watch_orphan = 1;
                assoc_drop(st, op->accept_sock, op->assoc_serial);
                continue;
            }
            memset(&out[count], 0, sizeof(out[count]));
            out[count].kind = KL_COMP_WATCHER;
            out[count].target = op->watcher_udata;
            out[count].bytes = (size_t)op->watch_mask;
            out[count].ok = 1;
            count++;
            /* Do NOT re-post here. This completion has only been QUEUED into `out`; the driver
             * dispatches it to the watcher callback after this drain returns, and the callback is
             * what consumes the readable bytes. A zero-byte WSARecv posted now would find the socket
             * still readable and complete immediately, delivering the same readiness a second time.
             * A readiness backend reports a level-triggered fd once per wait, not twice, so the probe
             * is re-armed by the dispatch's own re-arm (kl_watcher_rearm -> kl_event_mod), after the
             * callback. The op stays IDLE (no kernel I/O) across the gap, which is safe. */
        } else if (op->type == KL_IOCP_CONNECT) {
            /* ConnectEx finished. Untrack it; if the client aborted the attempt
             * (watcher_removed, set by iocp_comp_cancel) drop it silently; the detached
             * watcher is gone. Otherwise apply SO_UPDATE_CONNECT_CONTEXT (required after
             * ConnectEx so getsockopt/shutdown work) and surface KL_COMP_CONNECT against the
             * client's tagged watcher; he_on_writable re-checks SO_ERROR. A non-successful
             * overlapped completion (ok field) also reports via SO_ERROR to the client. */
            int aborted = iocp_connect_untrack(st, op);
            if (aborted) { iocp_op_free(op); continue; }
            SOCKET cs = op->accept_sock;
            /* ConnectEx signals failure via the overlapped completion status (bytes==0 +
             * error); on success apply SO_UPDATE_CONNECT_CONTEXT. Decide the result from the
             * OVERLAPPED status (GetOverlappedResult); SO_ERROR is checked as a backstop.
             * Encode it in the delivered mask (KL_EVENT_WRITE = connected, 0 = failed); the
             * client's connect watcher trusts the mask, uniform with io_uring. */
            DWORD xfer = 0, flags = 0;
            BOOL cok = WSAGetOverlappedResult(cs, &op->ov, &xfer, FALSE, &flags);
            int connected = cok ? 1 : 0;
            if (connected) {
                setsockopt(cs, SOL_SOCKET, SO_UPDATE_CONNECT_CONTEXT, NULL, 0);
                int soerr = 0, slen = (int)sizeof(soerr);
                if (getsockopt(cs, SOL_SOCKET, SO_ERROR, (char *)&soerr, &slen) == 0 && soerr != 0)
                    connected = 0;
            }
            memset(&out[count], 0, sizeof(out[count]));
            out[count].kind = KL_COMP_CONNECT;
            out[count].target = op->watcher_udata;
            out[count].ok = connected;
            out[count].bytes = connected ? (size_t)KL_EVENT_WRITE : 0;
            count++;
            iocp_op_free(op);
        } else { /* KL_IOCP_SENDFILE: one chunk of a (possibly multi-chunk) TransmitFile. */
            /* What this chunk was asked to send: the head rides the first chunk only. A completion
             * short of it means the file ended early (it shrank after the response was sized): the
             * body can no longer match its Content-Length, so the write fails and the connection
             * closes, rather than being reported complete and left waiting on bytes never sent. */
            uint64_t expect = (uint64_t)op->file_chunk + (op->file_done == 0 ? op->send_total : 0);
            int short_chunk = (uint64_t)bytes < expect;
            op->file_done += op->file_chunk;
            op->stream->send_progress += (uint64_t)bytes;   /* a long send that moves is not idle */
            if (st->quiescing) { iocp_op_free(op); continue; }   /* teardown: no re-post */
            if (short_chunk) bytes = 0;
            /* Cancelled with file left to send (send_cancelled; see iocp_comp_cancel): the next
             * chunk is not posted, and the write ends failed. */
            if (op->send_cancelled && op->file_done < op->file_total) bytes = 0;
            if (bytes > 0 && op->file_done < op->file_total) {
                /* More file to send: re-post the next offset-advancing chunk (file-only);
                 * do NOT surface until the whole head+file is out (the driver sees full
                 * writes). On a re-post error, surface a failed write so the conn closes. */
                if (iocp_post_transmitfile_chunk(op) < 0) {
                    memset(&out[count], 0, sizeof(out[count]));
                    out[count].kind = KL_COMP_WRITE;
                    out[count].target = op->stream;
                    out[count].ok = 0;
                    count++;
                    iocp_op_free(op);
                }
                continue;
            }
            /* Whole file out (or a failed/short completion): surface the completed write. */
            memset(&out[count], 0, sizeof(out[count]));
            out[count].kind = KL_COMP_WRITE;
            out[count].target = op->stream;
            out[count].bytes = bytes;
            out[count].ok = (bytes > 0 || expect == 0);   /* expect 0: an empty head and no file */
            count++;
            iocp_op_free(op);
        }
    }
    return count;
}

/* Teardown's wait for cancelled ops to complete: polled in slices. A cancelled op on this port
 * completes in microseconds; only a probe whose completion cannot reach this port stalls it. */
#define KL_IOCP_QUIESCE_SLICE_MS 100
#define KL_IOCP_QUIESCE_STALL_MS 2000

/* Cancel + DEQUEUE every tracked outstanding overlapped op, then free it; so kl_event_close_builtin
 * never frees an OVERLAPPED the kernel still owns. CancelIoEx forces each pending
 * watcher/connect I/O to complete; the listen socket is already closed so AcceptEx are completing
 * too. Then drain the port until the tracked lists empty, freeing each op AFTER its completion is
 * dequeued. Untracked conn read/write completions that happen to arrive are freed too (dequeued →
 * safe). Cancelled/closed I/O always completes, but its packet goes to the port of the socket it was
 * posted on, which for a probe posted on a reused handle value (see "Watch ownership") may not be
 * this one. So when nothing is dequeued for KL_IOCP_QUIESCE_STALL_MS (or the port fails) AND only
 * watch probes are left, it returns with them still registered; the caller then frees the tracker
 * nodes and the state but RETAINS (leaks) those op records: never freed, so the kernel's write and a
 * foreign drain's tag check (iocp_op_owned) only ever touch live memory. While any other op is
 * outstanding it keeps waiting. No dispatch/callbacks: pure teardown. */
/* Is every op this state still has outstanding a watch probe? */
static int iocp_only_probes_left(const KlIocpState *st) {
    for (const KlIocpOp *op = st->ops; op; op = op->g_next)
        if (op->type != KL_IOCP_WATCHER) return 0;
    return 1;
}

static void iocp_quiesce_port_for_close(KlIocpState *st) {
    /* Cancel EVERY outstanding op (the global registry covers conn READ/WRITE/SENDFILE + UDP too,
     * not just watch/connect/accept) on its owning socket, so all their completions post. The
     * conn/udp sockets are still open at this point (kl_http_conn_pool_free runs after), so CancelIoEx
     * reaches them; the listen socket is already closed (its AcceptEx are completing regardless). */
    /* First retire every watcher op that is waiting to be re-armed: it owns no kernel I/O, so
     * CancelIoEx cannot make it complete and the drain below would spin on it forever. */
    for (KlIocpOp *op = st->ops, *next = NULL; op; op = next) {
        next = op->g_next;
        if (op->type == KL_IOCP_WATCHER && op->watch_rearm) {
            for (KlIocpWatch **l = &st->watches; *l; l = &(*l)->next)
                if ((*l)->op == op) {
                    KlIocpWatch *w = *l; *l = w->next; kl_free(st->alloc, w, sizeof(*w)); break;
                }
            iocp_op_free(op);
        }
    }
    for (KlIocpOp *op = st->ops; op; op = op->g_next)
        CancelIoEx(iocp_op_cancel_target(op), &op->ov);
    /* Dequeue every completion before freeing its op: no OVERLAPPED freed while kernel-owned.
     * Terminating: cancelled/closed I/O always completes → posts. Per-type teardown cleanup
     * (free the tracker node, close a pre-created accept socket) then free the op (which unlinks it
     * from the registry). No dispatch/callbacks. */
    DWORD stalled = 0;   /* ms waited since the last completion was dequeued */
    while (st->ops) {
        OVERLAPPED_ENTRY entries[KL_IOCP_ACCEPT_BACKLOG];
        ULONG got = 0;
        if (!GetQueuedCompletionStatusEx(st->port, entries,
                                         (ULONG)(sizeof entries / sizeof entries[0]),
                                         &got, KL_IOCP_QUIESCE_SLICE_MS, FALSE)) {
            const int fatal = GetLastError() != WAIT_TIMEOUT;
            if (!fatal) stalled += KL_IOCP_QUIESCE_SLICE_MS;
            /* Give up only when (a) the port is broken or nothing has been dequeued for a whole
             * stall budget, AND (b) every op still outstanding is a watch probe. A probe is the only
             * op that can complete on another port (it is the only one ever posted on a handle this
             * port did not just associate; see "Watch ownership"), and the only one whose loss is
             * memory-safe: it moves no data, so the kernel can write nothing but its own OVERLAPPED,
             * inside the op record, which is then retained (leaked), never freed. Any other op (a
             * receive into a caller's buffer, a send, an accept, a connect) completes on this port,
             * and its caller frees that buffer after the close, so the wait for it never gives up. */
            if ((fatal || stalled >= KL_IOCP_QUIESCE_STALL_MS) && iocp_only_probes_left(st))
                return;   /* caller frees the trackers and leaks the remaining probe ops */
            if (fatal) Sleep(KL_IOCP_QUIESCE_SLICE_MS);
            continue;
        }
        stalled = 0;   /* progress: a slow but live teardown keeps its full budget */
        for (ULONG i = 0; i < got; i++) {
            KlIocpOp *op = CONTAINING_RECORD(entries[i].lpOverlapped, KlIocpOp, ov);
            if (!iocp_op_owned(st, op)) continue;   /* another loop's op: drop it untouched */
            if (op->type == KL_IOCP_WATCHER) {
                for (KlIocpWatch **l = &st->watches; *l; l = &(*l)->next)
                    if ((*l)->op == op) {
                        KlIocpWatch *w = *l; *l = w->next; kl_free(st->alloc, w, sizeof(*w)); break;
                    }
            } else if (op->type == KL_IOCP_CONNECT) {
                iocp_connect_untrack(st, op);
            } else if (op->type == KL_IOCP_ACCEPT) {
                iocp_accept_untrack(st, op);
                closesocket(op->accept_sock);   /* aborted → never handed off */
            }
            iocp_op_free(op);                   /* unlinks from the global registry */
        }
    }
}

/* Teardown accept-side force-completion. Does NOT reap. The server closed the
 * listen socket BEFORE calling this, and closesocket cancels every pending overlapped AcceptEx on
 * it; so all posted accepts are already completing (their completions will post to the port). The
 * server then drives the reap through the NORMAL path (kl_comp_run → iocp_comp_drain), which
 * DEQUEUES every completion (accept OR read/write/udp/watcher) before freeing it (no OVERLAPPED is
 * freed while the kernel may still be writing → no use-after-free) and routes each ordinarily (no
 * completion lost); accept completions untrack + retire the listener. Nothing more to force here. */
static int iocp_shutdown_accepts(struct KlEventCtx *ctx) {
    KlIocpState *st = ctx->loop._backend;
    st->quiescing = 1;   /* from now, iocp_comp_drain frees fired watchers instead of re-posting */
    return 0;
}

/* ── Completion sub-vtable ─────────────────────────────────────────
 * Group this backend's completion primitives so the dispatch (completion_dispatch.c)
 * reaches them on the compiled-in path (kl_comp_ops_builtin) or through a runtime
 * provider (loop->ops->completion). No behavior change: same funcs, one hop away. */
static const KlCompletionOps iocp_completion_ops = {
    iocp_comp_drain, iocp_comp_prime_accepts, iocp_comp_post_recv, iocp_comp_post_send,
    iocp_comp_post_accept, iocp_comp_post_sendfile, iocp_comp_cancel,
    iocp_comp_post_dgram_recv, iocp_comp_post_dgram_send,
    iocp_comp_cancel_dgram, iocp_comp_retire_dgram, iocp_comp_post_connect,
    iocp_shutdown_accepts,
    0,      /* send_max: no limit (a post of any size is taken) */
    NULL,   /* teardown_begin: no fork, and nothing is queued unsubmitted */
};

const KlCompletionOps *kl_comp_ops_builtin(void) { return &iocp_completion_ops; }
