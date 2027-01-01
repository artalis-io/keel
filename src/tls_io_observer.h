/* Private, lifetime-owned TLS I/O observations for HTTP clients. */
#ifndef KEEL_TLS_IO_OBSERVER_H
#define KEEL_TLS_IO_OBSERVER_H
#include "socket.h"
#include <keel/tls.h>
#include <keel/event.h>
#include <keel/socket_dgram.h>
#include <string.h>

extern const char kl_internal_tls_observer_identity[];

typedef struct {
    const KlSocketProvider *base;
    KlSocketProvider provider;
    KlSocketOps ops;
    KlDatagramOps dgram;
    KlEventMask blocked, failed;
    size_t input, output;
    unsigned calls;
} KlTlsIoObservation;

static inline void tls_observe_result(KlTlsIoObservation *o, kl_ssize_t n,
                                      KlEventMask direction, size_t requested, int consumed) {
    ++o->calls;
    if (n < 0) { o->failed = direction; return; }
    o->failed = 0;
    if (direction == KL_EVENT_WRITE && n > 0 && (size_t)n < requested)
        o->blocked |= direction;
    else o->blocked &= ~direction;
    if (n > 0 && direction == KL_EVENT_WRITE && (size_t)n <= SIZE_MAX-o->output)
        o->output += (size_t)n;
    if (n > 0 && direction == KL_EVENT_READ && consumed && (size_t)n <= SIZE_MAX-o->input)
        o->input += (size_t)n;
}
/* SPI callbacks keep their mutable context signature; pure forwarders recover
 * that concrete context type before borrowing it through a read-only alias. */
static inline int tls_observe_set_nonblocking(void *ctx, KlSocketHandle fd) {
    const KlTlsIoObservation *o = (KlTlsIoObservation *)ctx;
    return kl_sock_set_nonblocking(o->base, fd);
}
static inline int tls_observe_set_blocking(void *ctx, KlSocketHandle fd) {
    const KlTlsIoObservation *o = (KlTlsIoObservation *)ctx;
    return kl_sock_set_blocking(o->base, fd);
}
static inline void tls_observe_set_cloexec(void *ctx, KlSocketHandle fd) {
    const KlTlsIoObservation *o = (KlTlsIoObservation *)ctx;
    kl_sock_set_cloexec(o->base, fd);
}
static inline void tls_observe_set_nosigpipe(void *ctx, KlSocketHandle fd) {
    const KlTlsIoObservation *o = (KlTlsIoObservation *)ctx;
    kl_sock_set_nosigpipe(o->base, fd);
}
static inline int tls_observe_set_reuseaddr(void *ctx, KlSocketHandle fd, int on) {
    const KlTlsIoObservation *o = (KlTlsIoObservation *)ctx;
    return kl_sock_set_reuseaddr(o->base, fd, on);
}
static inline int tls_observe_set_reuseport(void *ctx, KlSocketHandle fd, int on) {
    const KlTlsIoObservation *o = (KlTlsIoObservation *)ctx;
    return kl_sock_set_reuseport(o->base, fd, on);
}
static inline int tls_observe_set_ipv6only(void *ctx, KlSocketHandle fd, int on) {
    const KlTlsIoObservation *o = (KlTlsIoObservation *)ctx;
    return kl_sock_set_ipv6only(o->base, fd, on);
}
static inline int tls_observe_set_tcp_nodelay(void *ctx, KlSocketHandle fd, int on) {
    const KlTlsIoObservation *o = (KlTlsIoObservation *)ctx;
    return kl_sock_set_tcp_nodelay(o->base, fd, on);
}
static inline int tls_observe_set_cork(void *ctx, KlSocketHandle fd, int on) {
    const KlTlsIoObservation *o = (KlTlsIoObservation *)ctx;
    return kl_sock_set_cork(o->base, fd, on);
}
static inline KlSocketHandle tls_observe_socket(void *ctx, int domain, int type, int protocol) {
    const KlTlsIoObservation *o = (KlTlsIoObservation *)ctx;
    return kl_sock_socket(o->base, domain, type, protocol);
}
static inline int tls_observe_connect(void *ctx, KlSocketHandle fd, const KlSockAddr *addr) {
    const KlTlsIoObservation *o = (KlTlsIoObservation *)ctx;
    return kl_sock_connect(o->base, fd, addr);
}
static inline int tls_observe_bind(void *ctx, KlSocketHandle fd, const KlSockAddr *addr) {
    const KlTlsIoObservation *o = (KlTlsIoObservation *)ctx;
    return kl_sock_bind(o->base, fd, addr);
}
static inline int tls_observe_listen(void *ctx, KlSocketHandle fd, int backlog) {
    const KlTlsIoObservation *o = (KlTlsIoObservation *)ctx;
    return kl_sock_listen(o->base, fd, backlog);
}
static inline KlSocketHandle tls_observe_accept(void *ctx, KlSocketHandle fd, KlSockAddr *peer) {
    const KlTlsIoObservation *o = (KlTlsIoObservation *)ctx;
    return kl_sock_accept(o->base, fd, peer);
}
static inline int tls_observe_close(void *ctx, KlSocketHandle fd) {
    const KlTlsIoObservation *o = (KlTlsIoObservation *)ctx;
    return kl_sock_close(o->base, fd);
}
static inline int tls_observe_get_local_addr(void *ctx, KlSocketHandle fd, KlSockAddr *addr) {
    const KlTlsIoObservation *o = (KlTlsIoObservation *)ctx;
    return kl_sock_get_local_addr(o->base, fd, addr);
}
static inline int tls_observe_get_so_error(void *ctx, KlSocketHandle fd, int *out_err) {
    const KlTlsIoObservation *o = (KlTlsIoObservation *)ctx;
    return kl_sock_get_so_error(o->base, fd, out_err);
}
static inline kl_ssize_t tls_observe_recv_peek(void *ctx, KlSocketHandle fd, void *buf, size_t len) {
    KlTlsIoObservation *o = ctx;
    kl_ssize_t n = kl_sock_recv_peek(o->base, fd, buf, len);
    tls_observe_result(o, n, KL_EVENT_READ, len, 0);
    return n;
}
static inline kl_ssize_t tls_observe_writev(void *ctx, KlSocketHandle fd, const KlIoVec *iov, int count) {
    KlTlsIoObservation *o = ctx;
    size_t requested = 0;
    for (int i=0; i<count; i++) {
        if (iov[i].len > SIZE_MAX-requested) { requested=SIZE_MAX; break; }
        requested += iov[i].len;
    }
    kl_ssize_t n = kl_sock_writev(o->base, fd, iov, count);
    tls_observe_result(o, n, KL_EVENT_WRITE, requested, 0);
    return n;
}
static inline kl_ssize_t tls_observe_sendfile(void *ctx, KlSocketHandle fd, int input, uint64_t *offset, size_t count) {
    KlTlsIoObservation *o = ctx;
    kl_ssize_t n = kl_sock_sendfile(o->base, fd, input, offset, count);
    tls_observe_result(o, n, KL_EVENT_WRITE, count, 0);
    return n;
}
static inline int tls_observe_shutdown(void *ctx, KlSocketHandle fd, KlShutdownHow how) {
    const KlTlsIoObservation *o = (KlTlsIoObservation *)ctx;
    return kl_sock_shutdown(o->base, fd, how);
}
static inline kl_ssize_t tls_observe_dgram_send(void *ctx, KlSocketHandle fd, const void *data, size_t len, const KlSockAddr *dest, const KlSockAddr *src, int tos) {
    KlTlsIoObservation *o = ctx;
    return o->base->dgram->send(o->base->context, fd, data, len, dest, src, tos);
}
static inline kl_ssize_t tls_observe_dgram_recv(void *ctx, KlSocketHandle fd, void *buf, size_t len, KlSockAddr *src, KlDgramRxMeta *meta) {
    KlTlsIoObservation *o = ctx;
    return o->base->dgram->recv(o->base->context, fd, buf, len, src, meta);
}
static inline kl_ssize_t tls_observe_dgram_send_gso(void *ctx, KlSocketHandle fd, const void *data, size_t len, uint16_t seg, const KlSockAddr *dest) {
    KlTlsIoObservation *o = ctx;
    return o->base->dgram->send_gso(o->base->context, fd, data, len, seg, dest);
}
static inline uint32_t tls_observe_dgram_configure(void *ctx, KlSocketHandle fd, int family, const struct KlDatagramSocketConfig *cfg) {
    KlTlsIoObservation *o = ctx;
    return o->base->dgram->configure(o->base->context, fd, family, cfg);
}
static inline int tls_observe_dgram_set_tos(void *ctx, KlSocketHandle fd, int family, int tos) {
    KlTlsIoObservation *o = ctx;
    return o->base->dgram->set_tos(o->base->context, fd, family, tos);
}
static inline int tls_observe_dgram_mcast_membership(void *ctx, KlSocketHandle fd, int family, const char *group, unsigned iface, int join) {
    KlTlsIoObservation *o = ctx;
    return o->base->dgram->mcast_membership(o->base->context, fd, family, group, iface, join);
}
static inline unsigned tls_observe_dgram_caps(void *ctx, KlSocketHandle fd) {
    KlTlsIoObservation *o = ctx;
    return o->base->dgram->caps(o->base->context, fd);
}
static inline int tls_observe_dgram_recv_batch(void *ctx, KlSocketHandle fd, void *batch, KlDgramRxSlot *slots, int max) {
    KlTlsIoObservation *o = ctx;
    return o->base->dgram->recv_batch(o->base->context, fd, batch, slots, max);
}
static inline int tls_observe_dgram_send_batch(void *ctx, KlSocketHandle fd, void *batch, const KlDgramTxDesc *descs, int n) {
    KlTlsIoObservation *o = ctx;
    return o->base->dgram->send_batch(o->base->context, fd, batch, descs, n);
}

static inline kl_ssize_t tls_observe_send(void *ctx, KlSocketHandle fd, const void *buf, size_t len) {
    KlTlsIoObservation *o = ctx;
    kl_ssize_t n = kl_sock_send(o->base, fd, buf, len);
    tls_observe_result(o, n, KL_EVENT_WRITE, len, 0);
    return n;
}
static inline kl_ssize_t tls_observe_recv(void *ctx, KlSocketHandle fd, void *buf, size_t len) {
    KlTlsIoObservation *o = ctx;
    kl_ssize_t n = kl_sock_recv(o->base, fd, buf, len);
    tls_observe_result(o, n, KL_EVENT_READ, len, 1);
    return n;
}
static inline KlIoStatus tls_observe_status(void *ctx) {
    KlTlsIoObservation *o = ctx;
    /* Exactly the classifier the provider itself requested. No extra query or
     * hosted errno inspection is inserted between its I/O and this result. */
    KlIoStatus status = kl_sock_io_status(o->base);
    if (status == KL_IO_WOULD_BLOCK) o->blocked |= o->failed;
    else o->blocked &= ~o->failed;
    return status;
}
static inline void tls_observe_init(KlTlsIoObservation *o, const KlSocketProvider *base) {
    memset(o, 0, sizeof(*o));
    o->base = base;
    if (base) o->ops = *base->ops;
    o->ops.send = tls_observe_send;
    o->ops.recv = tls_observe_recv;
    o->ops.io_status = tls_observe_status;
    o->ops.name = kl_internal_tls_observer_identity;
    o->ops.destroy = NULL; /* observation borrows, never releases its base */
    if (base && base->ops->set_nonblocking) o->ops.set_nonblocking = tls_observe_set_nonblocking;
    if (base && base->ops->set_blocking) o->ops.set_blocking = tls_observe_set_blocking;
    if (base && base->ops->set_cloexec) o->ops.set_cloexec = tls_observe_set_cloexec;
    if (base && base->ops->set_nosigpipe) o->ops.set_nosigpipe = tls_observe_set_nosigpipe;
    if (base && base->ops->set_reuseaddr) o->ops.set_reuseaddr = tls_observe_set_reuseaddr;
    if (base && base->ops->set_reuseport) o->ops.set_reuseport = tls_observe_set_reuseport;
    if (base && base->ops->set_ipv6only) o->ops.set_ipv6only = tls_observe_set_ipv6only;
    if (base && base->ops->set_tcp_nodelay) o->ops.set_tcp_nodelay = tls_observe_set_tcp_nodelay;
    if (base && base->ops->set_cork) o->ops.set_cork = tls_observe_set_cork;
    if (base && base->ops->socket) o->ops.socket = tls_observe_socket;
    if (base && base->ops->connect) o->ops.connect = tls_observe_connect;
    if (base && base->ops->bind) o->ops.bind = tls_observe_bind;
    if (base && base->ops->listen) o->ops.listen = tls_observe_listen;
    if (base && base->ops->accept) o->ops.accept = tls_observe_accept;
    if (base && base->ops->close) o->ops.close = tls_observe_close;
    if (base && base->ops->get_local_addr) o->ops.get_local_addr = tls_observe_get_local_addr;
    if (base && base->ops->get_so_error) o->ops.get_so_error = tls_observe_get_so_error;
    if (!base || (base->capabilities & KL_SOCK_CAP_NATIVE_FD) || base->ops->recv_peek)
        o->ops.recv_peek = tls_observe_recv_peek;
    if (!base || (base->capabilities & KL_SOCK_CAP_NATIVE_FD) || base->ops->writev)
        o->ops.writev = tls_observe_writev;
    if (!base || (base->capabilities & KL_SOCK_CAP_NATIVE_FD) || base->ops->sendfile)
        o->ops.sendfile = tls_observe_sendfile;
    if (base && base->ops->shutdown) o->ops.shutdown = tls_observe_shutdown;
    o->provider.ops = &o->ops;
    o->provider.context = o;
    o->provider.capabilities = base ? base->capabilities : KL_SOCK_CAP_NATIVE_FD;
    if (base && base->dgram) {
        o->dgram = *base->dgram;
        if (base->dgram->send) o->dgram.send = tls_observe_dgram_send;
        if (base->dgram->recv) o->dgram.recv = tls_observe_dgram_recv;
        if (base->dgram->send_gso) o->dgram.send_gso = tls_observe_dgram_send_gso;
        if (base->dgram->configure) o->dgram.configure = tls_observe_dgram_configure;
        if (base->dgram->set_tos) o->dgram.set_tos = tls_observe_dgram_set_tos;
        if (base->dgram->mcast_membership) o->dgram.mcast_membership = tls_observe_dgram_mcast_membership;
        if (base->dgram->caps) o->dgram.caps = tls_observe_dgram_caps;
        if (base->dgram->recv_batch) o->dgram.recv_batch = tls_observe_dgram_recv_batch;
        if (base->dgram->send_batch) o->dgram.send_batch = tls_observe_dgram_send_batch;
        o->provider.dgram = &o->dgram;
    }
}

/* Only private transport wrappers which own actual pending ciphertext may add
 * this hint. No TLS operation or socket I/O is performed by the notification. */
void kl_internal_tls_observer_pending_output(const KlSocketProvider *provider);

/* Private lifetime-owned adapter. wrap consumes inner on allocation failure and
 * otherwise transfers its destruction to the returned facade. Missing routing
 * hooks retain the legacy provider unchanged; no observability is invented. */
KlTls *kl_internal_tls_observer_wrap(KlTls *inner, const KlSocketProvider *base, KlAllocator *alloc);
int kl_internal_tls_observer_is(const KlTls *tls);
int kl_internal_tls_observer_reusable(KlTls *tls, const KlSocketProvider *base);
KlTls *kl_internal_tls_observer_inner(KlTls *tls);
KlTls *kl_internal_tls_observer_take_inner(KlTls *tls);
void kl_internal_tls_observer_replace_inner(KlTls *tls, KlTls *inner);
const KlSocketProvider *kl_internal_tls_observer_provider(KlTls *tls);
KlEventMask kl_internal_tls_observer_want(KlTls *tls);
/* Bytes actually taken by transport during the current observed operation,
 * never staged provider bytes or an opaque zero outcome. */
size_t kl_internal_tls_observer_output(KlTls *tls);
kl_ssize_t kl_internal_tls_observed_read(KlTls *tls, const KlSocketProvider *base,
                           KlSocketHandle fd, void *buf, size_t len, KlEventMask *want);
#endif
