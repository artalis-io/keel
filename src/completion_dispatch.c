/*
 * completion_dispatch.c: the kl_internal_comp_* completion-primitive call surface, dispatched
 * to either the compiled-in backend (default, no indirection) or a runtime-installed
 * provider. The completion-axis counterpart of event_dispatch.c.
 *
 * When loop->ops is NULL (the common case) each call goes straight to the backend's
 * completion vtable via kl_comp_ops_builtin() (the same table the backend also hangs
 * off its KlEventOps.completion). When a bring-your-own event backend is installed
 * (KlEventCtx.event_provider → loop->ops), the same calls route through
 * loop->ops->completion instead, so the completion axis is runtime-injectable without a
 * core recompile. The default (loop->ops == NULL) path reaches the identical backend impls.
 *
 * These definitions OWN the kl_internal_comp_* names; each completion backend renames its
 * own impls (static) and exposes them through kl_comp_ops_builtin(). The generic driver
 * (completion_core.c) and the completion callers (async.c / http_server.c) call
 * these free functions unchanged. See completion.h / event_dispatch.c.
 */
#include <keel/event_ctx.h>   /* KlEventCtx (->loop) */
#include <keel/stream_detail.h>   /* KlStream layout (stream->ctx->loop in the raw routers) */
#include "completion.h"
#include "completion_io.h"        /* kl_internal_completion_axis_available */
#include "watcher_internal.h"     /* keel__watcher_connect_posted: a posted connect marks its watcher */

/* The completion axis IS compiled in this build (completion_absent.c returns 0). */
int kl_internal_completion_axis_available(void) { return 1; }

/* Resolve the completion vtable for a loop: the runtime provider's completion table
 * when a provider is installed, else the compiled-in backend's. Mirrors event_dispatch's
 * kl_event_* branch (loop->ops ? provider : builtin). */
static inline const KlCompletionOps *kl_comp_ops(const KlEventLoop *loop) {
    return loop->ops ? (const KlCompletionOps *)loop->ops->completion
                     : kl_comp_ops_builtin();
}

int kl_internal_comp_drain(struct KlEventCtx *ctx, KlCompletionEvent *out, int max, int timeout_ms) {
    return kl_comp_ops(&ctx->loop)->drain(ctx, out, max, timeout_ms);
}

int kl_internal_comp_prime_accepts_raw(struct KlEventCtx *ctx, KlSocketHandle listen_fd) {
    return kl_comp_ops(&ctx->loop)->prime_accepts(ctx, listen_fd);
}

int kl_internal_comp_shutdown_accepts_raw(struct KlEventCtx *ctx) {
    const KlCompletionOps *ops = kl_comp_ops(&ctx->loop);
    /* ops is NULL on a readiness builtin (never reached: the caller gates on KL_EVENT_CAP_
     * COMPLETION); shutdown_accepts is NULL on an autonomous/no-accept backend. Both → success. */
    if (ops && ops->shutdown_accepts) return ops->shutdown_accepts(ctx);
    return 0;
}

void kl_internal_comp_teardown_begin_raw(struct KlEventCtx *ctx) {
    const KlCompletionOps *ops = kl_comp_ops(&ctx->loop);
    if (ops && ops->teardown_begin) ops->teardown_begin(ctx);
}

/* Raw transport routers (all neutral: KlEventCtx/KlStream). The HTTP-adapter wrappers
 * (kl_internal_comp_prime_accepts / post_accept / shutdown_accepts / post_recv / post_send / post_sendfile, in
 * KlHttpServer/KlHttpConn form) live in completion_http_server.c and forward the neutral arg here; the
 * backend behind the vtable does raw I/O only and never sees an HTTP type. */
int kl_internal_comp_post_recv_raw(KlStream *stream, void *buf, size_t cap) {
    return kl_comp_ops(&stream->ctx->loop)->post_recv(stream, buf, cap);
}

int kl_internal_comp_post_send_raw(KlStream *stream, const KlIoVec *iov, int iovcnt, size_t total) {
    return kl_comp_ops(&stream->ctx->loop)->post_send(stream, iov, iovcnt, total);
}

size_t kl_internal_comp_send_max_raw(const KlStream *stream) {
    return kl_comp_ops(&stream->ctx->loop)->send_max;
}

int kl_internal_comp_post_accept_raw(struct KlEventCtx *ctx) {
    return kl_comp_ops(&ctx->loop)->post_accept(ctx);
}

int kl_internal_comp_post_sendfile_raw(KlStream *stream, const KlIoVec *head_iov, int head_n,
                              size_t head_total, int file_fd, uint64_t count) {
    return kl_comp_ops(&stream->ctx->loop)->post_sendfile(stream, head_iov, head_n, head_total,
                                                          file_fd, count);
}

/* The slots below are OPTIONAL in KlCompletionOps: a provider leaves out what it does not do (a
 * stream-only provider has no datagram ops; a server-only one no connect). The routers never call a
 * NULL slot: a post fails (-1, nothing taken), a cancel is a no-op, and a retire query reports
 * RETIRED (no op of that kind can have been posted). The datagram facade refuses a loop without the
 * whole datagram seam up front (kl_internal_comp_dgram_available), and the HTTP server one without the
 * stream-server seam (kl_internal_comp_stream_server_available), so these guards are the backstop. */
void kl_internal_comp_cancel(struct KlEventCtx *ctx, KlSocketHandle fd) {
    const KlCompletionOps *ops = kl_comp_ops(&ctx->loop);
    if (ops && ops->cancel) ops->cancel(ctx, fd);
}

int kl_internal_comp_stream_server_available(const struct KlEventCtx *ctx) {
    const KlCompletionOps *ops = kl_comp_ops(&ctx->loop);
    return ops && ops->prime_accepts && ops->post_accept && ops->post_recv &&
           ops->post_send && ops->cancel;
}

int kl_internal_comp_dgram_available(const struct KlEventCtx *ctx) {
    const KlCompletionOps *ops = kl_comp_ops(&ctx->loop);
    return ops && ops->post_dgram_recv && ops->post_dgram_send &&
           ops->cancel_dgram && ops->retire_dgram;
}

int kl_internal_comp_post_dgram_recv(struct KlEventCtx *ctx, const KlDgramRecvOp *op) {
    const KlCompletionOps *ops = kl_comp_ops(&ctx->loop);
    return (ops && ops->post_dgram_recv) ? ops->post_dgram_recv(ctx, op) : -1;
}

int kl_internal_comp_post_dgram_send(struct KlEventCtx *ctx, const KlDgramSendOp *op) {
    const KlCompletionOps *ops = kl_comp_ops(&ctx->loop);
    return (ops && ops->post_dgram_send) ? ops->post_dgram_send(ctx, op) : -1;
}

int kl_internal_comp_cancel_dgram(struct KlEventCtx *ctx, struct KlCompLife *life, KlDgramOpKind kind) {
    const KlCompletionOps *ops = kl_comp_ops(&ctx->loop);
    return (ops && ops->cancel_dgram) ? ops->cancel_dgram(ctx, life, kind) : 0;
}

KlDgramRetireResult kl_internal_comp_retire_dgram(struct KlEventCtx *ctx, struct KlCompLife *life,
                                         KlDgramOpKind kind, int *transport_err) {
    const KlCompletionOps *ops = kl_comp_ops(&ctx->loop);
    if (ops && ops->retire_dgram) return ops->retire_dgram(ctx, life, kind, transport_err);
    if (transport_err) *transport_err = 0;
    return KL_DGRAM_RETIRE_RETIRED;
}

/* A posted connect is the substrate's to cancel: the watcher its tag names is marked, so
 * kl_watcher_del cancels the connect before it unlinks that watcher, and the completion tick clears
 * the mark when the connect reports (keel__event_dispatch_connect). Marked only when the backend
 * accepted the post: a refused one owes no completion. */
int kl_internal_comp_post_connect(struct KlEventCtx *ctx, KlSocketHandle fd,
                         const KlSockAddr *addr, void *watcher_udata) {
    const KlCompletionOps *ops = kl_comp_ops(&ctx->loop);
    if (!ops || !ops->post_connect)
        return -1;
    int r = ops->post_connect(ctx, fd, addr, watcher_udata);
    if (r == 0)
        keel__watcher_connect_posted(ctx, watcher_udata);
    return r;
}
