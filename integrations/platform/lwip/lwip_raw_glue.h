/*
 * lwip_raw_glue.h: INTERNAL seam between the KEEL completion backend and lwIP raw.
 *
 * Why a seam at all: lwIP's headers (lwip/def.h) redefine htons/ntohs as macros and its
 * arch.h typedefs ssize_t; both clash with the host <sys/socket.h>/<netinet/in.h> that
 * KEEL's internal socket seam (src/socket.h → sockcompat.h) and keel/net.h pull in. A
 * single TU cannot include BOTH the lwIP raw headers AND the KEEL socket headers. So the
 * lwIP-touching code lives in lwip_raw_glue.c (lwIP headers ONLY, no KEEL socket headers)
 * and the completion backend lives in event_lwip_raw.c (KEEL headers only, no lwIP). They
 * meet across this tiny, type-neutral header: the "put platform-only helpers behind a
 * seam, keep #ifdef/foreign types out of the shared TU" pattern.
 *
 * The lwIP netif and every tcp_pcb are passed as opaque `void *` so this header pulls no
 * lwIP type. Addresses cross as raw IPv4 bytes + host-order port (marshalled to/from
 * KlSockAddr on the KEEL side); no `struct sockaddr` (which would drag in a socket header).
 *
 * ── Per-context data model ─────────────────────────────────
 * The backend state is not global: the glue owns a per-context KlLwrCtx (opaque here) that
 * holds a KlAllocator, the listen pcb, the loop netif, and a conn_cap-sized array of
 * per-connection slots. The backend creates ONE ctx (kl_lwr_ctx_create, taking the
 * allocator + conn_cap derived from KlHttpServerConfig.max_connections) and threads its opaque handle
 * through every entry point. Under NO_SYS=1 the lwIP core (single loop netif + one timer
 * wheel) is a process-global singleton, so at most one raw ctx can be live at a time: a
 * second concurrent kl_lwr_ctx_create is rejected (returns NULL); sequential
 * create->destroy->create works (the guard clears on destroy).
 *
 * Completions are not a shared ring (which could silently drop). Each slot carries
 * its own pending-completion flags (accept / write); the drain SCANS all slots and emits at
 * most one KlLwrRecord per pending item, bounded by conn_cap, so it can never overflow and a
 * failed completion is always deliverable. READs are surfaced from the per-slot
 * retained-pbuf receive queue, not a flag.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef KEEL_LWIP_RAW_GLUE_H
#define KEEL_LWIP_RAW_GLUE_H

#include <stddef.h>   /* size_t */
#include <stdint.h>   /* uint8_t / uint16_t */

/* The glue allocates its per-ctx state through KEEL's KlAllocator (no raw malloc).
 * The allocator crosses the seam as an opaque `void *` (cast back to
 * KlAllocator* inside lwip_raw_glue.c) so this header pulls in no KEEL type at all, keeping the
 * seam maximally neutral. */

/* ── per-context lifecycle ─────────────────────────────────────────────────────
 * A KlLwrCtx bundles all per-backend raw state (listen pcb, loop netif, per-conn slots).
 * The lwIP CORE (lwip_init) is still a process-global one-time init, separate from this
 * per-ctx state; see the notes in lwip_raw_glue.c. */

/* Create the per-context backend state. `alloc` is used for ALL glue-owned
 * allocations (the slot array); `conn_cap` sizes the per-conn slot table (the authoritative
 * Keel capacity, KlHttpServerConfig.max_connections). Also brings up NO_SYS=1 lwIP (once per process)
 * and attaches the loopback netif; the returned opaque handle carries the loop netif.
 *
 * Returns an opaque KlLwrCtx* on success, or NULL on failure OR if a raw ctx is already
 * live (NO_SYS=1 forbids two simultaneous raw stacks; sequential create/destroy is fine).
 * `alloc` is a KEEL KlAllocator* passed as an opaque void* across the neutral seam. */
void *kl_lwr_ctx_create(void *alloc, int conn_cap);

/* The opaque loop netif for a ctx (pass to kl_lwr_lwip_tick). NULL-safe. */
void *kl_lwr_ctx_loopif(void *lwrctx);

/* The currently-live raw ctx (the one enforced by the single-active-ctx guard), or NULL. Used
 * by the overlapped socket provider's ops (which are called via a shared static provider with
 * no per-instance context) to reach the ctx for listen/close. Legitimate under NO_SYS=1: at
 * most one ctx is ever live, so this is unambiguous. */
void *kl_lwr_active_ctx(void);

/* Ensure the ctx's slot table holds at least `conn_cap` slots (grow if smaller). Called by the
 * backend at prime time, once the AUTHORITATIVE Keel capacity (KlHttpServerConfig.max_connections) is
 * known, unifying arm/slot capacity on that single limit. Safe only before any accept (no live
 * slots to relocate). Returns 0 on success, -1 on allocation failure. A no-op if already >=. */
int kl_lwr_ctx_ensure_cap(void *lwrctx, int conn_cap);

/* Destroy a ctx: drain+free every per-conn rx pbuf queue + send buffer, close the listener,
 * clear the active-ctx guard, free the slot array + ctx. Idempotent on NULL. */
void kl_lwr_ctx_destroy(void *lwrctx);

/* ── mainloop ──────────────────────────────────────────────────────────────── */

/* Drive one lwIP mainloop tick: sys_check_timeouts() (lwIP timers) + netif_poll(loopif)
 * (drain the loopback TX queue into RX so raw tcp_* callbacks fire). `loopif` is the
 * opaque handle from kl_lwr_ctx_loopif(); a NULL handle only fires the timers. */
void kl_lwr_lwip_tick(void *loopif);

/* ── completion kinds surfaced to the backend (neutral mirror of KlCompKind) ──
 * ACCEPT + WRITE are surfaced as completions the drain emits; READ is delivered separately from
 * the per-slot receive queue (kl_lwr_next_readable / kl_lwr_take_staged).
 *
 * Every posted op on an accepted connection completes exactly once, also when the connection
 * dies (peer reset, abort, cancel): a posted send with a WRITE (ok=0 if it could not finish), an
 * armed recv with a READ (once nothing is left to deliver: an orderly end after the peer's FIN on
 * a live conn, a failure when it errored or died). A connection with both posted gets both.
 * Nothing completes for an op that was not posted.
 *
 * ── connection handles ──
 * Every connection is named by an opaque slot handle (index + generation), never by its pcb:
 * an accepted one's is the KlSocketHandle the backend hands the driver (ACCEPT's `accepted`); a
 * socket's (an outbound client, or a listener until kl_lwr_tcp_listen) is what kl_lwr_tcp_new
 * returns. Every connection entry point below takes it as `conn`, and an outbound client's lwIP
 * err callback is keyed by it. A handle that outlived its connection matches nothing, even after
 * lwIP reused the pcb's address for a new accept or tcp_new. Only the listen pcb is passed as a
 * pcb pointer. */
typedef enum {
    KL_LWR_ACCEPT,   /* a new connection was accepted */
    KL_LWR_WRITE,    /* a posted send completed (ok=1) or failed (ok=0, nbytes=0) */
    KL_LWR_CONNECT,  /* an outbound connect finished: ok=1 connected, ok=0 failed. `owner`
                      * carries the tagged KlWatcher udata the client registered (NOT a KlHttpConn*);
                      * the backend routes it to KL_COMP_CONNECT against that watcher, mask-encoded
                      * (KL_EVENT_WRITE = connected, 0 = failed). */
} KlLwrKind;

/* One finished ACCEPT/WRITE/CONNECT op, emitted by kl_lwr_drain and translated into a
 * KlCompletionEvent. `pcb`/`accepted` are connection handles; `owner` is the KlStream* the backend
 * stored via kl_lwr_set_owner. Addresses are raw IPv4 bytes + host-order port (peer). */
typedef struct {
    KlLwrKind kind;
    void     *pcb;         /* WRITE / CONNECT: the connection handle */
    void     *accepted;    /* ACCEPT: the new connection's handle */
    void     *owner;       /* KlStream* set via kl_lwr_set_owner (WRITE) */
    size_t    nbytes;      /* WRITE: bytes acked */
    int       ok;          /* WRITE ok flag (0 = the send failed) */
    uint8_t   peer_ip[4];  /* ACCEPT: peer IPv4 (network order) */
    uint16_t  peer_port;   /* ACCEPT: peer port (host order) */
} KlLwrRecord;

/* ── UDP datagram completion path (datagram over raw) ──────────────────────────
 * The datagram counterpart of the tcp_* path: a udp_pcb is created + bound + recv-armed via the
 * glue, and its inbound datagrams / completed sends surface as KlLwrUdpRecord's the backend
 * translates into KL_COMP_DGRAM_RECV / KL_COMP_DGRAM_SEND. All lwIP contact stays in the glue;
 * addresses cross as raw IPv4 bytes + host-order port, payloads as byte buffers; no lwIP type. */

typedef enum {
    KL_LWR_DGRAM_RECV,   /* a datagram arrived (data/len + src ip/port); one per armed recv */
    KL_LWR_DGRAM_SEND,   /* a posted send completed (len bytes) */
} KlLwrUdpKind;

/* One finished UDP op. For UDP_RECV, `data` points into the udp slot's `staged` buffer and stays
 * valid until the NEXT kl_lwr_udp_drain on that ctx (the backend delivers it inline before then).
 * `life` is the stable-liveness token (KlCompLife*) the op retained at post; the drain TRANSFERS it
 * to the completion event (ev->life), so the backend recovers the owner through the token and never
 * dereferences the possibly-freed transport owner. See src/completion_life.h + docs/contracts/datagram.md §5. */
typedef struct {
    KlLwrUdpKind kind;
    void        *life;        /* KlCompLife*: token ref transferred op → event */
    const void  *data;        /* UDP_RECV: datagram payload (in the slot's staged buffer) */
    size_t       len;         /* UDP_RECV: payload len / UDP_SEND: bytes sent */
    int          truncated;   /* UDP_RECV: 1 if the datagram was truncated to the buffer */
    int          terminal;    /* UDP_RECV: 1 = a cancelled/terminal recv (ok=0, no data) */
    uint8_t      src_ip[4];   /* UDP_RECV: source IPv4 (network order) */
    uint16_t     src_port;    /* UDP_RECV: source port (host order) */
} KlLwrUdpRecord;

/* udp_new() → opaque udp_pcb, or NULL (allocation / udp-slot table full). Reserves a udp slot in
 * the active ctx (so kl_lwr_is_udp can later distinguish it from a tcp_pcb at the socket seam). */
void *kl_lwr_udp_new(void);
/* 1 if `pcb` is a udp_pcb the glue tracks (vs a tcp_pcb), else 0. Lets the socket provider route
 * bind/close to the udp path for a datagram handle without pulling an lwIP type. */
int   kl_lwr_is_udp(void *lwrctx, void *pcb);
/* udp_bind(pcb, ip4, port). ip4 NULL / all-zero = IP_ADDR_ANY. Returns 0 / -1. */
int   kl_lwr_udp_bind(void *pcb, const uint8_t ip4[4], uint16_t port);
/* pcb->local_port (host order) for a bound udp pcb: bound-port readback. */
uint16_t kl_lwr_udp_local_port(void *pcb);
/* Arm ONE recv on a udp pcb (wires udp_recv on first call), taking a `life` token reference for the
 * posted op. The drain surfaces one queued datagram per armed slot as KL_LWR_DGRAM_RECV and transfers
 * the ref to it. `life` is the KlCompLife* (opaque here). Returns 0, -1 if no slot. */
int   kl_lwr_udp_post_recv(void *lwrctx, void *pcb, void *life);
/* Send one datagram out `pcb` to dest ip4:port (udp_sendto; ip4 NULL = ANY). Records a pending
 * KL_LWR_DGRAM_SEND (len bytes) the drain reports, taking a `life` token ref for it. Returns 0 / -1. */
/* kl_lwr_udp_send's result for a datagram lwIP refused on its own account (no route: ERR_RTE; no
 * pbuf / buffer: ERR_MEM / ERR_BUF): nothing was recorded and the pcb is fine. */
#define KL_LWR_UDP_SEND_DROPPED (-2)
int   kl_lwr_udp_send(void *lwrctx, void *pcb, void *life, const void *data, size_t len,
                      const uint8_t dest_ip[4], uint16_t dest_port);
/* Close a udp pcb: detach the recv cb, udp_remove, free the slot. Idempotent on an unknown/NULL. */
void  kl_lwr_udp_close(void *lwrctx, void *pcb);
/* Scan udp slots + emit up to `max` pending UDP_RECV/UDP_SEND records. Returns the count (>=0). */
int   kl_lwr_udp_drain(void *lwrctx, KlLwrUdpRecord *out, int max);

/* Cancel the armed recv for `life` (KlCompLife*). Removes the arm (so a held datagram can no
 * longer complete) and moves it to a CONTEXT-owned pending-terminal record that SURVIVES kl_lwr_udp_close;
 * the drain later emits ONE terminal KL_LWR_DGRAM_RECV (terminal=1) transferring the arm's token ref,
 * so a KlDatagram completion-close retires recv_inflight. No allocation. Idempotent (a second call, or a
 * life with no armed recv, is a no-op, no duplicate terminal). Only KlDatagram calls this, so its
 * close/teardown path is unchanged. */
void  kl_lwr_udp_cancel_recv(void *lwrctx, void *life);
/* 1 while a pending recv terminal is queued for `life` (retire → PENDING), 0 once it has drained
 * (retire → RETIRED). */
int   kl_lwr_udp_recv_pending(void *lwrctx, void *life);

/* ── socket-provider primitives on tcp_pcb (all handles opaque) ────────────── */

/* tcp_new() on the active ctx, reserving a slot for it: returns its connection handle, or NULL
 * on failure (no ctx, no pcb, or the slot table full). */
void *kl_lwr_tcp_new(void);

/* ── outbound connect ──────────────────────────────────────────────────
 * Begin an outbound connect for a CLIENT socket `conn` (the handle kl_lwr_tcp_new returned via
 * lwr_sock_socket; its slot, reserved there, carries the response on the SAME retained-recv path
 * as an accepted connection). Records `owner_watcher` (the tagged KlWatcher udata the client
 * registered) as the slot's watcher, tags tcp_arg with the slot handle (so lwIP's err callback
 * resolves this connection whatever watcher the client records later), sets tcp_err, and issues
 * tcp_connect(pcb, &ip4, port, connected_cb). On the later mainloop tick the connected_cb fires:
 *   - err==ERR_OK: mark the slot connected, wire tcp_recv/tcp_sent, enqueue a per-slot
 *     pend_connect (ok=1), surfaced by kl_lwr_drain as a KL_LWR_CONNECT record.
 *   - err!=ERR_OK (or tcp_err before connect): the pcb is freed by lwIP; enqueue a FAILED
 *     connect completion (ok=0) to the slot's current watcher.
 * `owner_watcher` is an opaque void* (the tagged KlWatcher udata); no lwIP/KEEL type crosses.
 * Returns 0 if the connect was issued, -1 on a hard failure (not a live client socket / tcp_connect
 * refused, which aborts the pcb); the caller still closes `conn` then. */
int kl_lwr_connect(void *lwrctx, void *conn, const uint8_t ip4[4], uint16_t port,
                   void *owner_watcher);

/* Neutral readiness-mask bits crossing the seam for the client data-plane watcher relay.
 * They mirror KEEL's KlEventMask (KL_EVENT_READ=1, KL_EVENT_WRITE=2) numerically (a stable public
 * ABI) so the backend can pass a KlEventMask straight through as `unsigned` without pulling a KEEL
 * type into the glue and the glue can test the bits without a KEEL header. Asserted equal to the
 * KlEventMask values on the backend side. */
#define KL_LWR_EV_READ   1u
#define KL_LWR_EV_WRITE  2u

/* Record the armed readiness watcher for a CLIENT connection (captured by the backend at kl_event
 * add/mod), live or already dead (a watcher re-added after a reset still sees the EOF). `mask` is
 * KL_LWR_EV_READ|WRITE; `watcher_udata` is the tagged KlWatcher udata the drain relays as
 * KL_COMP_WATCHER. A no-op (returns without effect) if `conn` names no client slot: server conns
 * drive I/O via the completion post path, not readiness watchers. */
void kl_lwr_client_watch(void *lwrctx, void *conn, unsigned mask, void *watcher_udata);
/* Drop the recorded watcher for `conn` (kl_event del). Idempotent. */
void kl_lwr_client_unwatch(void *lwrctx, void *conn);
/* Drop the connect result owed to `conn`'s watcher, if any (the backend's connect cancel, after
 * kl_lwr_tcp_abort): no KL_LWR_CONNECT record for that connect is produced by a later
 * kl_lwr_drain. A client slot, live or dead; a no-op for any other handle. Idempotent. */
void kl_lwr_client_drop_connect(void *lwrctx, void *conn);

/* Scan client slots for one whose armed readiness watcher condition is met (writable = connected +
 * sndbuf headroom; readable = rx queued or peer-closed). Starts at *cursor (advanced past the hit).
 * Returns 1 and fills *watcher_udata + *mask (the ready subset of the armed mask) for a ready client,
 * or 0 when none remain this pass. The backend relays each as KL_COMP_WATCHER to that watcher. */
int kl_lwr_next_client_ready(void *lwrctx, int *cursor, void **watcher_udata, unsigned *mask);

/* Client data-plane I/O on a connected client connection (real send/recv, unlike the server's
 * completion post path). Both are non-blocking:
 *   kl_lwr_client_send: tcp_write(COPY) up to `len` bytes bounded by tcp_sndbuf + tcp_output; returns
 *     bytes queued (> 0), 0 if no sndbuf headroom (caller re-arms WRITE = EAGAIN), or -1 on a hard
 *     error / not-connected. Sets *would_block=1 for the 0 (no-headroom) case.
 *   kl_lwr_client_recv: copy up to `cap` bytes from the retained rx queue (tcp_recved acks them);
 *     returns bytes copied (> 0), 0 on peer close/EOF, or -1 with *would_block=1 when connected but
 *     no data yet (caller re-arms READ = EAGAIN). A connection the peer reset is at EOF.
 * `conn` is the client's handle; a stale one (its connection closed) fails (-1). */
long kl_lwr_client_send(void *lwrctx, void *conn, const void *buf, size_t len, int *would_block);
long kl_lwr_client_recv(void *lwrctx, void *conn, void *dst, size_t cap, int *would_block);
/* kl_lwr_client_peek: kl_lwr_client_recv without consuming: copies up to `cap` bytes from the front of
 * the retained rx queue and leaves them queued (no tcp_recved). Same returns: bytes (> 0), 0 on peer
 * close/EOF with nothing queued, -1 with *would_block=1 when connected but nothing has arrived, -1
 * otherwise (not a client connection). The pooled client's test-on-borrow is the caller. */
long kl_lwr_client_peek(void *lwrctx, void *conn, void *dst, size_t cap, int *would_block);
/* Synchronous send on a SERVER-accepted live connection (`conn` is its handle): a socket send op on
 * an accepted connection. The raw backend has no blocking send, so this mirrors kl_lwr_client_send:
 * tcp_write(COPY) bounded by tcp_sndbuf + tcp_output. Returns bytes queued (> 0), 0 with
 * *would_block=1 if no sndbuf headroom, or -1 on a hard error / dead or unknown connection / a send
 * already posted (the HTTP response rides the async completion send-pump). */
long kl_lwr_srv_sync_send(void *lwrctx, void *conn, const void *buf, size_t len, int *would_block);
/* tcp_bind of the socket `conn` (a kl_lwr_tcp_new handle, active ctx). ip4 NULL / all-zero =
 * IP_ADDR_ANY. Returns 0 / -1. */
int   kl_lwr_tcp_bind(void *conn, const uint8_t ip4[4], uint16_t port);
/* tcp_listen of the socket `conn` on `lwrctx`: returns the (relocated) listen pcb, or NULL. Also
 * arms the tcp_accept callback so accepts surface KL_LWR_ACCEPT. NOTE: lwIP's tcp_listen
 * frees the socket's pcb and returns a smaller LISTEN pcb; the socket's slot is released, so
 * `conn` is stale afterwards and the caller must adopt the returned pcb. The ctx tracks it. */
void *kl_lwr_tcp_listen(void *lwrctx, void *conn);
/* local_port (host order) of a live connection or socket handle, or of the listen pcb (0 if the
 * connection is gone, or for any other pointer): bound-port readback. */
uint16_t kl_lwr_tcp_local_port(void *sock);

/* The ctx's current LISTEN pcb (the relocated handle from kl_lwr_tcp_listen), or NULL.
 * Lets the backend adopt the relocated listen handle after tcp_listen freed the original. */
void *kl_lwr_listen_pcb(void *lwrctx);
/* Close a connection's handle (accepted or client) or the listen pcb on `lwrctx`:
 * tcp_close, with the tcp_abort fallback lwIP requires when it fails (data still queued). Frees
 * the slot's rx queue and detaches the callbacks first. A dead connection (its pcb already freed
 * by lwIP) only has its slot cleared, the freed pcb is never touched. A stale handle (its
 * connection closed already, its slot possibly reused since) is a no-op. Safe on NULL. */
void  kl_lwr_tcp_close(void *lwrctx, void *sock);

/* Forcibly abort a live connection (idle timeout / kl_internal_comp_cancel) on `lwrctx`: an accepted
 * or client connection's handle. Marks the slot dead and detaches the callbacks first (so
 * lwIP's err callback is not re-entered), then tcp_abort. The connection's posted ops complete as
 * failures (the send's WRITE ok=0, an armed recv's READ ok=0). Idempotent: on a dead connection
 * (whose ops already have their failed completions owed), a stale handle or NULL it does nothing. */
void  kl_lwr_tcp_abort(void *lwrctx, void *pcb);

/* Associate the backend's owner (the KlStream*) with an accepted connection; WRITE records and
 * READs carry it as their target. The pcb's tcp_arg stays the slot. */
void  kl_lwr_set_owner(void *lwrctx, void *conn, void *owner);

/* Arm a live connection for a single pending recv (the completion contract's one-in-flight
 * recv). Returns 0, or non-zero if the handle names no live connection (the backend then fails
 * the post and the driver closes it). Once armed, the recv completes exactly once: with data, with
 * the orderly end after the peer's FIN, or failed when the connection errored or died. */
int   kl_lwr_conn_arm(void *lwrctx, void *conn, void *buf, size_t cap);
/* Disarm a connection (its READ was surfaced). Idempotent. */
void  kl_lwr_conn_disarm(void *lwrctx, void *conn);

/* What an armed recv completes with (kl_lwr_next_readable's *closed). */
#define KL_LWR_READ_DATA   0   /* retained bytes: take them (kl_lwr_take_staged) */
#define KL_LWR_READ_FAILED 1   /* the connection errored, was reset or died: a failed READ */
#define KL_LWR_READ_EOF    2   /* the peer's FIN, every byte before it delivered: an orderly end */

/* Find the next ARMED connection whose recv can complete: data waiting, or the peer closed /
 * the connection died (starting the scan at slot index *cursor, which is advanced past the
 * returned slot). Returns 1 and fills *owner / *conn (the handle) / *closed (a KL_LWR_READ_*
 * value) for it, or 0 when none remain this pass. Bounded by conn_cap, cannot lose a READ. */
int kl_lwr_next_readable(void *lwrctx, int *cursor, void **owner, void **conn,
                         void **recv_buf, size_t *recv_cap, int *closed);

/* Copy up to `cap` received bytes for a live connection's handle (accepted or client) into
 * `dst` from the retained pbuf queue; returns the count copied. tcp_recved() is issued HERE (as
 * whole head pbufs are consumed, never before delivery) and consumed pbufs are pbuf_free'd. The
 * backend calls this while building a READ event (rx queue → c->read_buf). */
size_t kl_lwr_take_staged(void *lwrctx, void *conn, void *dst, size_t cap);

/* ── bounded, zero-allocation send with backpressure + file send ───────────
 * The completion contract (src/completion.h) surfaces a SINGLE fully-completed WRITE per send.
 * The send path streams a payload of ANY size through a fixed PREALLOCATED per-connection transmit
 * window (KL_LWR_TX_WIN). NO per-response malloc, NO whole-payload copy, NO whole-file read:
 *   - The slot stores a bounded COPY of the iov ARRAY; the DATA is referenced in PLACE, relying
 *     on the driver keeping the response's serialized segments valid until the KL_COMP_WRITE.
 *     Small (possibly transient) segments are snapshotted into a tiny preallocated head buffer.
 *   - The pump copies min(tcp_sndbuf, KL_LWR_TX_WIN, remaining) bytes into the window and
 *     tcp_write(COPY)s them; tcp_sent advances + re-pumps; ERR_MEM = backpressure.
 *   - A file send preads the file body chunk-by-chunk into the same window (never into memory
 *     whole); a file read error aborts the connection, failing the WRITE (ok=0) so the driver
 *     closes.
 * Transmit memory is bounded by conn_cap * KL_LWR_TX_WIN, INDEPENDENT of response/file size, so
 * response size is unbounded-by-design.
 *
 * KlLwrIoVec is a type-neutral mirror of the driver's KlIoVec (pointer + length) so the seam
 * pulls in no KEEL socket type; the backend translates KlIoVec -> KlLwrIoVec at the boundary.
 * The `base` pointers must remain valid until the KL_COMP_WRITE (the response-segment lifetime
 * contract) EXCEPT for segments the glue snapshots (any segment <= 256 bytes is snapshotted
 * regardless, covering the driver's transient stack Content-Length scratch). */
typedef struct { const void *base; size_t len; } KlLwrIoVec;

/* Begin a buffered send on a live connection (`conn` is its handle): `iov`/`iovcnt` (<= 8)
 * describe the already-serialized response. Returns 0 on posted (one WRITE follows), -1 on
 * failure (no live connection / iov-count over the bound / snapshot overflow). */
int   kl_lwr_send_begin(void *lwrctx, void *conn, const KlLwrIoVec *iov, int iovcnt);
/* Begin a file send: `head`/`head_n` (<= 8) is the serialized response head; then `count` bytes
 * are pread from `file_fd` (borrowed; the response layer owns closing it). Returns 0 / -1. */
int   kl_lwr_sendfile_begin(void *lwrctx, void *conn, const KlLwrIoVec *head, int head_n,
                            int file_fd, uint64_t count);
/* Reset any in-flight send offsets for `conn` (idempotent). No heap to release. */
void  kl_lwr_send_release(void *lwrctx, void *conn);

/* ── drain ─────────────────────────────────────────────────────────────────── */

/* Scan the ctx's slots and emit up to `max` pending ACCEPT/WRITE/CONNECT completions into
 * `out`; returns the count (>= 0). Per-slot pending state is bounded by conn_cap, so this can
 * never lose a completion. READs are surfaced separately (kl_lwr_next_readable/take_staged). */
int   kl_lwr_drain(void *lwrctx, KlLwrRecord *out, int max);

#endif /* KEEL_LWIP_RAW_GLUE_H */
