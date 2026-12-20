/*
 * completion_io.h: INTERNAL. The NEUTRAL, consumer-facing completion seam. Substrate.
 *
 * Declares only the protocol-neutral completion surface a caller reaches without pulling the whole
 * backend contract (completion.h): the generic completion tick (kl_internal_comp_run), the datagram post
 * descriptors + ops, neutral cancellation, and outbound connect. It names KlEventCtx / KlStream /
 * KlSocketHandle / KlCompLife only; never an HTTP type. (completion.h is the backend CONTRACT:
 * KlCompletionEvent / KlCompletionOps + the neutral kl_internal_comp_*_raw dispatch decls; this is the neutral
 * CONSUMER seam over it.)
 *
 * The HTTP run-loop orchestration (kl_internal_http_comp_*) lives in
 * src/protocols/http/completion_http.h (docs/archive/freezes/protocols_restructure_freeze.md §4.8). Each
 * neutral op below is defined per-backend, selected by the Makefile (no #ifdef in shared code): a
 * readiness build links the completion_readiness_stub.c stub (never called: the server enters the
 * completion branch only when the loop advertises KL_EVENT_CAP_COMPLETION); a completion backend links
 * the real impls. See docs/archive/phases/phase8_iocp_design.md.
 */
#ifndef KEEL_SRC_COMPLETION_IO_H
#define KEEL_SRC_COMPLETION_IO_H

#include <stddef.h>   /* size_t (kl_internal_comp_post_dgram_send) */
#include <keel/handle.h>   /* KlSocketHandle (kl_internal_comp_cancel) */
#include <keel/sockaddr.h> /* KlSockAddr (kl_internal_comp_post_dgram_send) */
#include "completion_life.h" /* KlCompLife: the completion-lifetime token the datagram ops carry */

struct KlEventCtx;
struct sockaddr;

/* Which side of a datagram op a completion-axis cancel/retire query targets. Shared by the
 * completion backend seam (KlCompletionOps.cancel_dgram/retire_dgram) and the datagram close
 * coordinator (datagram_close.h KlDgramRetireFn). Datagram vocabulary, so it lives here beside the
 * datagram op descriptors rather than on the transport-neutral token (completion_life.h). */
typedef enum { KL_DGRAM_OP_RECV = 0, KL_DGRAM_OP_SEND } KlDgramOpKind;

/* Per-op retirement classification a completion backend reports to the close coordinator.
 * PENDING keeps the object CLOSING (a cancelled completion op not yet drained); RETIRED = physically
 * done (storage safe to free); QUARANTINED = could NOT be confirmed retired (EFI unconfirmed op →
 * fail-closed, ref abandoned). `transport_err` (out) is 1 iff a terminal transport error occurred on
 * the op; it becomes CLOSE_ERROR ONLY when every op is RETIRED (never under quarantine). */
typedef enum {
    KL_DGRAM_RETIRE_PENDING = 0,
    KL_DGRAM_RETIRE_RETIRED,
    KL_DGRAM_RETIRE_QUARANTINED
} KlDgramRetireResult;

/* ── Neutral datagram completion-op descriptors ───────────────────────────────────────
 * post_dgram_send/recv are CORE-NATIVE: they carry everything the op needs by value, so the public
 * KlDatagram/KlDgramCore builds them from its own state; the backend never dereferences a
 * transport object. OWNERSHIP (frozen §2.5.1): the caller
 * retains one `life` ref and TRANSFERS it into the op ONLY on a SUCCESSFUL post; on failure the post
 * takes nothing and the CALLER releases its ref (the backend must not retain/release it). A send op's
 * payload AND dest/src/tos are COPIED before a successful return; a recv op's `buf` is LENT (the
 * life-owned inbound slot: the backend writes it, never frees it). */
typedef struct {
    KlSocketHandle      fd;
    const void         *data;
    size_t              len;
    const KlSockAddr   *dest;   /* NULL/UNSPEC = connected send */
    const KlSockAddr   *src;    /* NULL/UNSPEC = no source pin */
    int                 tos;    /* -1 = no mark */
    struct KlCompLife *life;   /* token ref: transferred into the op on success */
} KlDgramSendOp;

typedef struct {
    KlSocketHandle      fd;
    void               *buf;    /* the inbound slot: LENT (life-owned); the backend writes it */
    size_t              cap;
    unsigned            capture; /* KL_DGRAM_RX_* metadata-capture flags */
    struct KlCompLife *life;
} KlDgramRecvOp;

/* Is the completion axis compiled into this build? 1 when the driver + dispatch are
 * linked (any completion or readiness build), 0 under KEEL_NO_COMPLETION (the axis is
 * stubbed out). Defined by the axis TU selected by the Makefile: completion_dispatch.c
 * (present) → 1; completion_absent.c → 0. The capability negotiation (async.c) consults
 * it to reject a KL_EVENT_CAP_COMPLETION provider fail-loud when the axis is absent,
 * keeping that #ifdef out of the shared negotiation code (no-#ifdef-in-shared). */
int kl_internal_completion_axis_available(void);

/* The generic completion tick: drain the ctx's completion loop and route each op to
 * its consumer (connections; datagrams). Shared by the server run loop (via the HTTP
 * orchestration kl_internal_http_comp_run, completion_http.h) and the standalone kl_event_ctx_run, so
 * standalone consumers (UDP/DNS) run on a completion loop. Defined per-backend, selected by the
 * Makefile (no #ifdef in shared code): the completion driver (completion_core.c) provides the real
 * tick; the completion_readiness_stub.c stub is linked on readiness builds and never called (no
 * readiness backend advertises COMPLETION). Returns events processed (>= 0), or -1. */
int kl_internal_comp_run(struct KlEventCtx *ctx, int max, int timeout_ms);

/* Cancel any pending completion ops on `fd` (PAL hardening: completion-path idle
 * timeout). On a completion loop a conn waiting on an overlapped read holds that op
 * indefinitely; the server's idle-timeout sweep calls this to abort it. The op then
 * completes with an error, and the driver releases the connection through its normal
 * completion path (so there is never a dangling op or a double release). One call is enough:
 * every stream op (receive, send, sendfile) posted on `fd` when it runs reaches its terminal
 * completion without a second cancel, including a send the backend would otherwise re-post from
 * a part-way completion (it is ended there instead, as a failed write; one whose completion was
 * already whole may still report it whole). A pending connect op on `fd` is different: it is
 * dropped with no completion at all, because kl_watcher_del makes this call for it just before it
 * unlinks the connect's watcher, and the socket may be closed right after. Backend-defined (event_pollcomp.c marks the ops
 * aborted; event_iouring.c marks them and submits a cancel; event_iocp.c marks its sends and
 * CancelIoEx's every op on the socket); stubbed in completion_readiness_stub.c on readiness
 * builds, where it is never called. */
void kl_internal_comp_cancel(struct KlEventCtx *ctx, KlSocketHandle fd);

/* 1 when the loop's completion provider implements what a completion-driven server needs:
 * prime_accepts, post_accept, post_recv, post_send and cancel (the idle sweep and release abort a
 * posted receive through cancel; without it the connection could never be released). Those slots
 * are optional (a client-only or datagram-only provider leaves them NULL), so the HTTP server
 * checks this before it runs on a completion loop. Returns 0 on non-completion builds. */
int kl_internal_comp_stream_server_available(const struct KlEventCtx *ctx);

/* 1 when the loop's completion provider implements the whole datagram seam (post_dgram_recv,
 * post_dgram_send, cancel_dgram and retire_dgram), else 0. Those slots are optional (a stream-only
 * provider leaves them NULL), so a datagram must check this before it binds to a completion loop.
 * Returns 0 on non-completion builds. */
int kl_internal_comp_dgram_available(const struct KlEventCtx *ctx);

/* Post one overlapped datagram receive on a completion loop from a neutral descriptor. The
 * completion surfaces a KL_COMP_DGRAM_RECV. Stubbed in completion_absent.c on non-completion builds. */
int kl_internal_comp_post_dgram_recv(struct KlEventCtx *ctx, const KlDgramRecvOp *op);

/* Post one overlapped datagram send on a completion loop from a neutral descriptor. The
 * backend COPIES the payload + dest/src/tos before a successful return; the completion surfaces a
 * KL_COMP_DGRAM_SEND. Ownership per KlDgramSendOp. Returns 0 (posted), -1 (failed: the send side is
 * unusable), or KL_COMP_POST_DROPPED: the send failed at issue for a reason of that one datagram (no
 * route, a refusal, a full queue, ...; the backend classifies its own error), nothing was taken and
 * no completion follows, and the socket is fine. Stubbed in completion_absent.c on non-completion builds. */
#define KL_COMP_POST_DROPPED 1
int kl_internal_comp_post_dgram_send(struct KlEventCtx *ctx, const KlDgramSendOp *op);

/* Request cancellation of the outstanding datagram op(s) of `kind` belonging to `life`. The
 * completion adapter binds a KlDgramClose cancel hook to this. Idempotent; does NOT release the
 * token ref; the op's terminal completion (even when cancelled) releases it. Stubbed on non-completion
 * builds. */
int kl_internal_comp_cancel_dgram(struct KlEventCtx *ctx, struct KlCompLife *life, KlDgramOpKind kind);

/* Classify the retirement of `life`'s datagram op(s) of `kind` for the close coordinator (§4.3).
 * Pure query (no ownership effect): PENDING while a cancelled completion op has not yet drained; RETIRED
 * once physically done; QUARANTINED when a backend cannot confirm retirement (EFI unconfirmed op).
 * `*transport_err` is set to 1 iff a terminal transport error occurred. Stubbed on non-completion
 * builds. */
KlDgramRetireResult kl_internal_comp_retire_dgram(struct KlEventCtx *ctx, struct KlCompLife *life,
                                         KlDgramOpKind kind, int *transport_err);

/* Post one outbound connect on a completion loop. `fd` is a nonblocking socket the
 * async KlHttpClient created and owns; `addr` is the destination; `watcher_udata` is the tagged
 * KlWatcher the client already registered on `fd` (kl_internal_watcher_add_detached). The backend performs the
 * native connect (pollcomp: connect()+POLLOUT+SO_ERROR; io_uring: IORING_OP_CONNECT; IOCP:
 * ConnectEx) and, on completion, surfaces a KL_COMP_CONNECT event targeting `watcher_udata`
 * (bytes = KL_EVENT_WRITE, ok = success), which the driver routes to the client's connect
 * watcher as kl_event_dispatch does, leaving the socket so getsockopt(SO_ERROR) reports the
 * truth, so the client's Happy-Eyeballs win/fail logic is unchanged. The client branches to
 * this only when the loop advertises KL_EVENT_CAP_COMPLETION; the readiness path uses a
 * KL_EVENT_WRITE watcher directly. Declared here (the shared seam) and stubbed in
 * completion_absent.c under KEEL_NO_COMPLETION, where it is never reached. Returns 0 on
 * posted, -1 on a hard local failure (caller closes the fd + tries the next address). On 0 the
 * watcher `watcher_udata` names is marked as having the connect posted, until the connect reports
 * (the mark is cleared before its callback runs) or kl_watcher_del cancels it (kl_internal_comp_cancel)
 * before unlinking the watcher: a caller never cancels a connect itself. */
int kl_internal_comp_post_connect(struct KlEventCtx *ctx, KlSocketHandle fd,
                         const KlSockAddr *addr, void *watcher_udata);

#endif /* KEEL_SRC_COMPLETION_IO_H */
