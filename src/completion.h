/*
 * completion.h: INTERNAL. The platform-independent completion event axis.
 *
 * Completion is an event *concept*, a peer to readiness: just as <keel/event.h> is
 * the abstract readiness axis with epoll/kqueue/poll/Windows select() as interchangeable
 * implementations, this is the abstract completion axis with IOCP as ONE
 * implementation (io_uring-completion / POSIX AIO are future siblings). It names
 * WHAT a completion transport does (post an async op, drain finished ops), never
 * HOW; no platform (Win32/OVERLAPPED/WSA*) type appears here or in its generic
 * consumer (completion_core.c). A backend TU (event_iocp.c) implements it.
 *
 * The generic driver (completion_core.c) consumes KlCompletionEvent's and drives
 * connections via the model-blind protocol core (http_conn_internal.h /
 * http_response_internal.h) + these post primitives, platform-independently. See
 * docs/archive/phases/phase8b_iocp_breadth_design.md.
 */
#ifndef KEEL_SRC_COMPLETION_H
#define KEEL_SRC_COMPLETION_H

#include <keel/stream.h>       /* KlStream (READ/WRITE/sendfile target, neutral) */
#include <keel/socket.h>       /* KlIoVec, KlSocketHandle */
#include <keel/sockaddr.h>     /* KlSockAddr (event addrs + KlCompletionOps.post_dgram_send) */
#include "completion_io.h"         /* KlDgramSendOp / KlDgramRecvOp: the neutral datagram post descriptors */
#include <stdint.h>            /* uint64_t (KlCompletionOps.post_sendfile) */
#include <stddef.h>

/* This axis is protocol-NEUTRAL: it names KlEventCtx / KlStream / KlSocketHandle only, never an HTTP
 * type. The HTTP wrappers over the accept/sendfile/recv/send ops (KlHttpServer/KlHttpConn form) live in
 * src/protocols/http/completion_http.h; see docs/archive/freezes/protocols_restructure_freeze.md §4.8. */

/* Platform-independent completion op kinds. */
typedef enum {
    KL_COMP_ACCEPT,                                /* TCP accept (server recovered from ctx) */
    KL_COMP_READ, KL_COMP_WRITE,                   /* TCP conn (target = KlStream*). READ: ok=1 with
                                                    * bytes > 0 = data landed in the posted buffer;
                                                    * ok=1 with bytes == 0 = the orderly end of the
                                                    * peer's input (its FIN; a half-close leaves the
                                                    * send direction open); ok=0 = the receive failed
                                                    * (a reset, any other error, a cancel), bytes 0.
                                                    * Every backend reports these three alike, so the
                                                    * driver can keep sending after a FIN and stop at
                                                    * once on a failure. */
    KL_COMP_DGRAM_RECV, KL_COMP_DGRAM_SEND,            /* datagram (target = KlDgramCore*) */
    KL_COMP_CONNECT,  /* an outbound connect finished. The completion mirror of
                       * KL_COMP_ACCEPT for the OUTBOUND direction: pollcomp does a real
                       * connect()+POLLOUT+SO_ERROR, io_uring an IORING_OP_CONNECT, IOCP a
                       * ConnectEx, lwip-raw a tcp_connect+connected_cb. The consumer is
                       * the async KlHttpClient, NOT the server driver; so, like KL_COMP_WATCHER,
                       * the result is routed to a tagged KlWatcher (target = the tagged
                       * KlWatcher udata the client registered; `bytes` carries KL_EVENT_WRITE,
                       * `ok` reflects connect success) and dispatched, as kl_event_dispatch
                       * does, to the client's connect watcher (he_on_writable), whose posted
                       * connect is cleared first (keel__event_dispatch_connect). The backend leaves the
                       * socket so getsockopt(SO_ERROR) reports the truth, so the client's
                       * existing win/fail logic is unchanged. See
                       * docs/archive/phases/phase10_lwip_raw_client_design.md §3 / §8. */
    KL_COMP_WATCHER,  /* a readiness FD watch fired (target = the tagged KlWatcher udata,
                       * `bytes` carries the ready KlEventMask). Lets a completion
                       * loop relay generic FD watchers (thread-pool wakeup, timers) through
                       * the same abstract axis; the driver routes it to kl_event_dispatch.
                       * How a backend watches a readiness fd alongside its completions is
                       * the backend's business, not part of this abstract contract. */
    KL_COMP_PIPE_READ, KL_COMP_PIPE_WRITE, KL_COMP_PIPE_ACCEPT
                      /* named-pipe op finished (completion_pipe.h). Routed like the datagram
                       * kinds: by `life`, never `target`. READ: `bytes` landed in the token-owned
                       * buffer, ok=0 = EOF / broken pipe / cancelled / error (one terminal, as the
                       * KlStream contract has no close taxonomy). WRITE: ok=1 iff every byte went
                       * out. ACCEPT: ok=1 iff a client connected to the server instance. Only the
                       * IOCP backend emits them. */
} KlCompKind;

/* One finished async op, handed from a completion backend to the generic driver.
 * The backend has already done any platform post-processing (address extraction,
 * partial-write re-posting); the driver sees only high-level, completed events.
 * `target` is the consumer the event belongs to, disambiguated by `kind`:
 * KlStream* for READ/WRITE (the HTTP adapter recovers the KlHttpConn). ACCEPT carries no target (the
 * generic tick recovers the server from its KlEventCtx). UDP kinds use `life`, not `target`. */
typedef struct KlCompletionEvent {
    void          *target;     /* KlStream* (READ/WRITE); the HTTP adapter recovers the containing
                                * KlHttpConn (kl_http_conn_of_stream). A completion backend never holds/derefs
                                * a KlHttpConn. UNUSED for UDP kinds; they carry `life` (below). */
    KlCompKind     kind;
    size_t         bytes;      /* transferred (READ / WRITE) */
    int            ok;         /* 0 = failed (READ: reset / error / cancelled; an orderly end of
                                * input is ok=1 with bytes 0, see KL_COMP_READ) */
    KlSocketHandle accepted_fd;              /* ACCEPT: the new socket */
    void          *buf;                      /* UDP_RECV: the datagram buffer */
    KlSockAddr     peer;                      /* ACCEPT peer / UDP_RECV source; family
                                              * KL_AF_UNSPEC = unavailable. The backend
                                              * converts its native address once at the seam. */
    KlSockAddr     local;                     /* UDP_RECV local (dest) addr via pktinfo;
                                              * family KL_AF_UNSPEC = unavailable. */
    int            gro_seg;                  /* UDP_RECV: GRO coalesced segment size, 0 = none */
    int            truncated;                /* UDP_RECV: 1 if the datagram was truncated (MSG_TRUNC) */
    int            tos;                      /* UDP_RECV: received TOS/Traffic-Class byte, or -1 = none.
                                              * A backend that captures it (RX_TOS requested)
                                              * MUST set -1 when the cmsg was absent; one that does not
                                              * capture TOS leaves it 0; the dispatch gates on the
                                              * socket's accepted RX_TOS mask, so an uncaptured 0 is
                                              * never surfaced as a real TOS. */
    /* DGRAM_RECV/_SEND and PIPE_READ/_WRITE stable-liveness token (transport-neutral;
     * src/completion_life.h). A datagram or pipe completion outlives the transport owner, so rather than dereferencing possibly-freed socket state,
     * the dispatch adapter recovers the owner via this token and touches it only while live. The posting
     * op transferred its reference to this event; the adapter releases it after dispatch UNLESS
     * `retain_life` (below). ALL completion backends set this for datagram kinds
     * (pollcomp/io_uring/IOCP/lwIP-raw/EFI); a datagram completion with life == NULL yields a NULL owner
     * and is safely dropped; there is no `target`-deref fallback. */
    struct KlCompLife *life;
    /* A BORROWED life ref: the event routes/retires but its ref is NOT released after dispatch.
     * Set (==1) only by the EFI drain for a QUARANTINED recv terminal: the backend op keeps the ref
     * forever (fail-closed: the abandoned firmware op may still write the inbound storage). Default 0
     * (transferred ref, released after dispatch: the invariant for every other event). This governs ref
     * ownership at EVERY release site BEFORE routing: kl_internal_comp_run's no-handler fallback AND the owner
     * dispatch handler (kl_internal_datagram_comp_dispatch) release iff !retain_life.
     * MUST default 0; every backend zero-inits the event; only the EFI QUARANTINED branch sets it. */
    int            retain_life;
    /* ACCEPT with ok == 0 only: 1 when the accept failed for lack of a descriptor or kernel memory
     * (EMFILE / ENFILE / ENOBUFS / ENOMEM). The connection is still queued, so an accept posted again
     * at once fails the same way; the consumer waits before it posts another. 0 for every other
     * failure (a cancel, a reset peer). Defaults 0: every backend zero-inits the event. */
    int            resource_exhausted;
    /* DGRAM_SEND with ok == 0 only: 1 when the send failed for a reason of that one datagram (no route
     * to its destination, an ICMP report about an earlier datagram, a full queue, a refusal, a path
     * MTU); the socket is fine and the datagram machine drops it instead of failing the send side.
     * The backend classifies its own native error. 0 for every other failure (a cancel, a dead
     * socket, an unknown error). Defaults 0: every backend zero-inits the event. */
    int            dropped;
} KlCompletionEvent;

struct KlEventCtx;

/* The generic completion tick kl_internal_comp_run() is declared in completion_io.h (the event-
 * model seam), so async.c's kl_event_ctx_run can reach it without pulling the whole
 * completion backend contract. */

/* ── Completion sub-vtable (runtime-injectable completion axis) ──────
 *
 * The per-backend completion primitives, grouped so they can be reached through a
 * runtime-installed event provider (loop->ops->completion) exactly as the readiness
 * primitives are reached through loop->ops (event_dispatch.c). On the compiled-in path
 * (loop->ops == NULL) the dispatchers in completion_dispatch.c fall back to
 * kl_comp_ops_builtin() (the backend's own table), so that path stays a single,
 * perfectly-predicted branch with no behavioral change.
 *
 * The `kl_internal_comp_*` free functions below remain the call surface used by callers + the
 * generic driver; completion_dispatch.c OWNS those names and routes each through this
 * vtable. Each completion backend renames its impls (static, e.g. iou_post_recv) and
 * exposes them via kl_comp_ops_builtin(). See docs/archive/designs/event_provider_design.md. */
typedef struct KlCompletionOps {
    /* Universal required entry: installing COMPLETION caps without drain is rejected.
     * Other entries are feature-specific requirements of the caller using them. */
    int  (*drain)(struct KlEventCtx *ctx, KlCompletionEvent *out, int max, int timeout_ms);
    /* Accept ops are NEUTRAL: they take the event ctx + the listen fd, not any HTTP type. The
     * backend latches `listen_fd` on prime and reaches its state via ctx->loop._backend; the HTTP
     * accept policy (pool credit, listener) lives in the HTTP adapter. prime_accepts is a one-time
     * SETUP call that RETURNS the backend's accept window and does NOT post:
     *   >=1  post-driven: the completion KlListener drives accepts with this window, reserving one
     *        pool credit per posted accept and PAUSING (not accept-and-dropping) when the pool is
     *        full. window 1 for io_uring/pollcomp; KL_IOCP_ACCEPT_BACKLOG for IOCP.
     *    0   autonomous: the backend generates accepts itself under its own capacity gate (EFI's
     *        drain gates on pool.active_count; lwip's tcp_accept fills a slot table == pool cap).
     *        The listener is NOT installed; prime_accepts is re-called each tick to top the gate up.
     *   <0   fatal setup error.
     * post_accept posts exactly ONE accept op (post-driven backends). See
     * docs/archive/audits/generic_transport_audit.md + docs/archive/freezes/protocols_restructure_freeze.md §4.8. */
    int  (*prime_accepts)(struct KlEventCtx *ctx, KlSocketHandle listen_fd);
    /* Raw transport I/O: the backend gets a KlStream and a caller-chosen buffer; it does
     * NOT inspect TLS/HTTP/connection state (that lives in the HTTP adapter). READ/WRITE
     * completions target the KlStream. */
    int  (*post_recv)(KlStream *stream, void *buf, size_t cap);
    int  (*post_send)(KlStream *stream, const KlIoVec *iov, int iovcnt, size_t total);
    int  (*post_accept)(struct KlEventCtx *ctx);
    /* post_sendfile is neutral over KlStream but HTTP/file-transfer-specific in POLICY; NOT part
     * of the generic stream seam (file transfer is an Optional capability; the generic
     * KlStream promises byte reads/writes only). See docs/archive/audits/generic_transport_audit.md §8. */
    int  (*post_sendfile)(KlStream *stream, const KlIoVec *head_iov, int head_n,
                          size_t head_total, int file_fd, uint64_t count);
    /* Cancel every op posted on `fd`. For a connect posted on `fd` (post_connect) the requirement is
     * strict: once cancel returns, no KL_COMP_CONNECT for it is surfaced by any later drain, a
     * completion already queued (in the kernel, on the port, or in the backend's own list) included;
     * only an event a drain had already returned before the call is excepted. The substrate makes
     * this call itself: kl_watcher_del cancels a connect posted on `fd` that has not reported, before
     * it unlinks the connect's watcher (event_ctx.h), and the owner of `fd` may close it right after
     * the delete. pollcomp frees the connect op; io_uring and IOCP mark it aborted and their drain
     * frees its completion unreported; EFI drops the queued op; lwIP raw aborts the connection and
     * clears the result it may already owe the watcher (kl_lwr_client_drop_connect), live slot or
     * dead. The substrate relies on two more provider assumptions here:
     *   A-d1-1  cancel invokes no callback and does not re-enter the event context (kl_watcher_del
     *           calls it with the watcher still linked and goes on walking the watcher list);
     *   A-d1-2  while a connect is posted on `fd`, it is the only op posted on `fd` (nothing else
     *           is cancelled with it; the async client posts nothing else on a connecting socket
     *           and arms its readiness watch only after the connect has reported). */
    void (*cancel)(struct KlEventCtx *ctx, KlSocketHandle fd);
    /* Neutral datagram post seam: descriptors carry fd + payload/buffer + KlCompLife, so the
     * backend never dereferences a transport. See completion_io.h KlDgramSendOp/KlDgramRecvOp + ownership.
     * post_dgram_send may also return KL_COMP_POST_DROPPED (completion_io.h): refused at issue for a
     * reason of that one datagram; a backend that never does so returns only 0 / -1. */
    int  (*post_dgram_recv)(struct KlEventCtx *ctx, const KlDgramRecvOp *op);
    int  (*post_dgram_send)(struct KlEventCtx *ctx, const KlDgramSendOp *op);
    /* Datagram cancel/retire seam: key an op by its KlCompLife token + kind (no transport
     * deref). cancel_dgram requests cancellation (idempotent, no ref release: the terminal completion
     * releases); retire_dgram is a pure §4.3 classifier query (PENDING/RETIRED/QUARANTINED). The public
     * facade binds the KlDgramClose cancel/retire hooks to these. See completion_io.h kl_internal_comp_cancel_dgram. */
    int  (*cancel_dgram)(struct KlEventCtx *ctx, struct KlCompLife *life, KlDgramOpKind kind);
    KlDgramRetireResult (*retire_dgram)(struct KlEventCtx *ctx, struct KlCompLife *life,
                                        KlDgramOpKind kind, int *transport_err);
    /* Post one outbound connect on `fd` (a nonblocking socket the client created + owns)
     * to `addr`; its completion is surfaced as KL_COMP_CONNECT targeting `watcher_udata`
     * (the tagged KlWatcher the client registered on `fd`): the client-side
     * outbound counterpart of post_accept. Returns 0 only when the connect is posted (it then
     * reports exactly once, unless cancelled); on -1 it owes no completion. kl_internal_comp_post_connect
     * marks the watcher only on 0, and that mark is what makes kl_watcher_del cancel (A-d1-1,
     * A-d1-2 at cancel). See completion.h KL_COMP_CONNECT + the async HTTP client (http_client_async.c). */
    int  (*post_connect)(struct KlEventCtx *ctx, KlSocketHandle fd,
                         const KlSockAddr *addr, void *watcher_udata);
    /* Teardown accept-side FORCE-COMPLETION. Called once at server teardown, AFTER
     * kl_listener_close() and AFTER the listen socket has been closed. GUARANTEE, by construction,
     * that every posted accept WILL complete promptly, so the caller's subsequent kl_internal_comp_run drain
     * is certain to reap + retire each: io_uring UNCONDITIONALLY submits a cancel per posted accept
     * (not relying on iou_comp_cancel having found an SQE; a full SQ could have skipped it) and
     * flushes them; pollcomp marks each posted accept aborted (its next drain emits the abort);
     * IOCP relies on the already-closed listen socket (its AcceptEx are all completing). This does
     * NOT itself reap or dispatch; the SERVER drives the drain through the normal completion path
     * (kl_internal_comp_run), so every dequeued entry (accept / read / write / udp / watcher) gets its
     * ordinary routing and NONE is lost. Returns 0 on success, -1 if the force could not be
     * guaranteed (the caller then skips the reap loop rather than risk an unbounded wait). Post-
     * driven backends only; an autonomous backend (EFI/lwip) never installs a listener → NULL slot,
     * treated as success (0) by kl_internal_comp_shutdown_accepts_raw. */
    int (*shutdown_accepts)(struct KlEventCtx *ctx);
    /* 0, or the largest `total` the backend wants in one post_send. On a backend with a bounded
     * send buffer it is a hard limit: post_send fails a longer post (EFI: KL_EFI_SNDBUF). On
     * io_uring it is a hint: one SQE's worth (KL_IOU_SEND_MAX); a longer post is still accepted
     * and sent in parts. Callers therefore never post more than this: the HTTP output queue posts
     * at most this much at a time, and a buffered response larger than it goes through that queue
     * instead of one direct post. */
    size_t send_max;
    /* Optional (NULL = nothing to do): teardown is beginning on `ctx` (kl_event_ctx_teardown_begin),
     * before any application callback a free runs. A backend whose loop can be inherited by a
     * fork()ed child (io_uring: the ring is shared) establishes here, once, whether this process
     * owns the loop, and from then on refuses every submission from a process that does not. The
     * owner's teardown is unchanged. Idempotent. Last on purpose: tables initialised positionally
     * leave it NULL. */
    void (*teardown_begin)(struct KlEventCtx *ctx);
} KlCompletionOps;

/* The compiled-in completion backend's vtable (one per completion backend TU). A
 * readiness build links a stub returning NULL (never dereferenced: a readiness loop
 * lacks KL_EVENT_CAP_COMPLETION so the server never enters the completion branch).
 * Supported porting interface for platform integrations; not part of the public application API.
 * See compatibility.md for stability guarantees. */
const KlCompletionOps *kl_comp_ops_builtin(void);

/* ── Backend contract (implemented once per completion platform) ──────── */

/* Drain up to `max` finished ops into `out`, waiting at most `timeout_ms`. Server-
 * agnostic (keyed on the ctx's loop); accept priming is separate (kl_comp_prime).
 * Returns the number of events (>= 0), or -1 on a fatal loop error. */
int kl_internal_comp_drain(struct KlEventCtx *ctx, KlCompletionEvent *out, int max, int timeout_ms);

/* Prime a completion loop's accept backlog from `listen_fd` (idempotent: the backend latches after
 * the first call). Neutral: the HTTP wrapper kl_internal_comp_prime_accepts(KlHttpServer*) in
 * completion_http.h passes &s->ev + s->listen_fd. Keeps kl_internal_comp_drain loop-agnostic. */
int kl_internal_comp_prime_accepts_raw(struct KlEventCtx *ctx, KlSocketHandle listen_fd);

/* Teardown accept-side force-completion: guarantee every posted accept will
 * complete so the caller's kl_internal_comp_run drain reaps + retires each. See
 * KlCompletionOps.shutdown_accepts. Returns 0 (incl. a NULL/autonomous/readiness no-op), -1 if the
 * force could not be guaranteed. Call only after kl_listener_close() + closing the listen socket. */
int kl_internal_comp_shutdown_accepts_raw(struct KlEventCtx *ctx);
/* KlCompletionOps.teardown_begin, or nothing when the backend has none. */
void kl_internal_comp_teardown_begin_raw(struct KlEventCtx *ctx);

/* Raw receive (dispatch router, completion_dispatch.c): post one async recv of up to `cap`
 * bytes into `buf` on `stream`. buf != NULL and cap > 0 are validated by the backend. On
 * completion a KL_COMP_READ targeting `stream` reports the byte count. The HTTP-adapter helper
 * kl_internal_comp_post_recv(KlHttpConn*) (completion_http.h) chooses the buffer, then calls this. */
int kl_internal_comp_post_recv_raw(KlStream *stream, void *buf, size_t cap);

/* Raw send (dispatch router): post one async send of the (already-serialized) iovec on `stream`.
 * The backend handles partial completion internally, so the driver sees only a fully-completed WRITE
 * event targeting `stream`. The HTTP wrapper kl_internal_comp_post_send(KlHttpConn*) (completion_http.h) forwards
 * &c->stream here.
 *
 * RESPONSE-SEGMENT LIFETIME CONTRACT. A backend MAY defensively copy the iov bytes for
 * the op's lifetime (IOCP/io_uring/pollcomp do), OR it MAY reference the iov segments in
 * place until the KL_COMP_WRITE is delivered (lwip-raw does, to keep transmit memory
 * bounded). The latter is safe because the generic driver keeps the response's serialized
 * segments valid until the completion: comp_send_response() builds the iovec from the LIVE
 * c->res (res->hdr_buf, res->body) + static literals + a small stack Content-Length scratch,
 * and the driver does NOT reset or reuse c->res between the send post and comp_on_write()
 * (it only resets in kl_internal_http_conn_send_complete, which runs FROM comp_on_write). The one transient
 * segment (the stack Content-Length scratch) is tiny; a backend that references in place must
 * snapshot small segments itself. Copying backends are unaffected by this note. */
int kl_internal_comp_post_send_raw(KlStream *stream, const KlIoVec *iov, int iovcnt, size_t total);

/* The backend's KlCompletionOps.send_max: 0, or the largest total a caller may post in one
 * post_send (a hard limit where the backend sets it as one; see KlCompletionOps.send_max). */
size_t kl_internal_comp_send_max_raw(const KlStream *stream);

/* Post one async accept on the loop's latched listen socket (refill the backlog). Neutral:
 * the HTTP wrapper kl_internal_comp_post_accept(KlHttpServer*) passes &s->ev. */
int kl_internal_comp_post_accept_raw(struct KlEventCtx *ctx);

/* Post one async file send: the serialized response head (`head_iov`) followed by `count` bytes from
 * `file_fd` at offset 0, on `stream`. On IOCP this is a single TransmitFile (head as the transmit
 * head-buffer, offset via OVERLAPPED); a future backend uses its own zero-copy file send. Reports a
 * KL_COMP_WRITE on completion. Neutral: the HTTP wrapper kl_internal_comp_post_sendfile(KlHttpConn*)
 * forwards &c->stream. */
int kl_internal_comp_post_sendfile_raw(KlStream *stream, const KlIoVec *head_iov, int head_n,
                              size_t head_total, int file_fd, uint64_t count);

/* Post one outbound connect. Declared in completion_io.h (the shared event-model seam)
 * so the async client reaches it without pulling the whole backend contract, mirroring
 * kl_internal_comp_run / kl_comp_post_udp_*. See completion_io.h + KL_COMP_CONNECT above. */

#endif /* KEEL_SRC_COMPLETION_H */
