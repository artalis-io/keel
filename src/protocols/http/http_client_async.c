/*
 * http_client_async.c: HTTP/1.1 client, async (event-driven) API
 *
 * The non-blocking state machine driven by KlEventCtx
 * watchers lives here: Happy Eyeballs (RFC 8305) racing connect, the
 * completion-connect path, async DNS, the SENDING/RECEIVING/TLS/proxy
 * states, and the public kl_http_client_start[_s] + kl_http_client_start_pooled entry
 * points. The async path uses kl_sock_send/kl_sock_recv through the provider +
 * watchers, so this TU links without the blocking sync path (http_client_sync.c).
 *
 * All allocation through KlAllocator. No Hull dependencies.
 */

#include "tls_io_observer.h"
#include <keel/http_client.h>
#include <keel/http_client_pool.h>
#include <keel/decompress.h>
#include <keel/dns_resolver.h>
#include <keel/http1_parser.h>
#include <keel/timer.h>

#include <limits.h>
#include <stdint.h>
#include <string.h>
#include <stddef.h>
#include <sys/types.h>

#include "socket.h"     /* seam: kl_sock_* + KlSockAddr (no direct sockaddr) */
#include "../../allocator_validate.h"   /* kl_allocator_ops_valid: valid-allocator gate */
#include "resolve_sync.h" /* kl_resolve_sync: blocking name resolution -> KlSockAddr */
#include "event_caps.h" /* event↔socket capability negotiation */
#include "completion_io.h"  /* kl_internal_comp_post_connect: completion connect */
#include "watcher_internal.h" /* kl_internal_watcher_add_detached: completion connect */
#include "http_client_internal.h"
#include "../dns/dns_resolver_internal.h" /* kl_internal_dns_resolver_create_sp: the resolver on the client's provider */
#include "http_client_proxy.h" /* shared CONNECT serialization + status (no sync/async drift) */
#include "kl_cstr.h"    /* locale-free append builders + bounded find (no snprintf) */

/* Forward declarations */
static void async_on_event(KlSocketHandle fd, KlEventMask ready, void *user_data);
static void async_complete_success(KlHttpClient *c);
static void async_complete_error(KlHttpClient *c);
static void async_handle_tls_handshake(KlHttpClient *c);
static void async_handle_sending_stream(KlHttpClient *c);
static void async_handle_proxy_connecting(KlHttpClient *c);
static void async_handle_proxy_handshake(KlHttpClient *c);
static int  start_connect(KlHttpClient *c, const KlSockAddr *addr);
/* Happy Eyeballs via KlConnectOp (6C): hooks + entry-point wrappers defined below start_connect */
static void he_proceed_after_connect(KlHttpClient *c);
static void he_win(KlHttpClient *c, KlSocketHandle fd);
static void he_on_writable(KlHttpClient *c, KlSocketHandle fd);
static void he_on_connect_result(KlHttpClient *c, KlSocketHandle fd, KlEventMask ready);
static void he_cancel_timers(KlHttpClient *c);
static void cli_cancel_recv_timers(KlHttpClient *c);
static void he_on_deadline(void *user_data);
static void he_on_delay(void *user_data);
static void dns_resolved(KlResolveReq *req, const KlResolveResult *result,
                          int error, void *user_data);

/* ── Build CONNECT request into heap buffer ──────────────────────── */

static int build_connect_request(KlHttpClient *c, const char *host,
                                   uint16_t port, const char *auth)
{
    char buf[KL_PROXY_RESPONSE_MAX];
    size_t n = 0;
    /* Shared serialization (http_client_proxy.c): one definition for sync + async. */
    if (kl_internal_proxy_build_connect(buf, sizeof(buf), &n, host, port, auth) != 0)
        return -1;

    c->connect_buf = kl_malloc(c->alloc, (size_t)n);
    if (!c->connect_buf)
        return -1;
    memcpy(c->connect_buf, buf, (size_t)n);
    c->connect_len = (size_t)n;
    c->connect_sent = 0;
    return 0;
}

/* ── Post-DNS: create socket, connect, register watcher ──────────── */

/* True when the client's loop is a completion loop (IOCP / io_uring / pollcomp): connect is
 * driven over the completion axis (kl_internal_comp_post_connect) instead of a readiness WRITE watcher.
 * Readiness loops (epoll/kqueue/poll) return 0 → the existing watcher path is used unchanged. */
static int client_loop_is_completion(const KlHttpClient *c)
{
    return (kl_internal_event_caps(&c->ev_ctx->loop) & KL_EVENT_CAP_COMPLETION) != 0;
}

/* Arm one nonblocking connect on a completion loop: register a DETACHED watcher (so the
 * connect completion's tagged pointer resolves to async_on_event, without a parallel readiness
 * watch on the connecting fd), then post the connect. On completion the backend fires
 * KL_COMP_CONNECT → the driver → async_on_event (CONNECTING), which reads the win/fail result
 * the backend encoded in the delivered mask (KL_EVENT_WRITE = connected). Returns 0 if posted,
 * -1 on a hard local failure. */
static int client_comp_connect(KlHttpClient *c, KlSocketHandle fd, const KlSockAddr *addr)
{
    void *tag = kl_internal_watcher_add_detached(c->ev_ctx, fd, async_on_event, c);
    if (!tag)
        return -1;
    if (kl_internal_comp_post_connect(c->ev_ctx, fd, addr, tag) != 0) {
        kl_watcher_del(c->ev_ctx, fd);
        return -1;
    }
    return 0;
}

/* Tear down one racing connect fd (loser/failure/deadline): delete its watcher, then close the
 * fd. On a completion loop a connect still posted on the fd is cancelled by kl_watcher_del itself,
 * before the watcher goes away (event_ctx.h), so no stale completion dispatches against the freed
 * watcher and none outlives the descriptor. On a readiness loop this is just watcher_del + close. */
static void client_drop_connect_fd(KlHttpClient *c, KlSocketHandle fd)
{
    kl_watcher_del(c->ev_ctx, fd);
    kl_sock_close(c->sockets, fd);
}

/* Release the request's own connection (c->fd and c->tls): the one teardown every path that ends
 * the request takes (success, error, cancel). The watcher is deleted before the socket goes away;
 * while the request is CONNECTING on a completion loop its connect may still be posted on c->fd,
 * and kl_watcher_del cancels it first, as for a racing attempt (client_drop_connect_fd): no connect
 * operation may outlive the descriptor it names, whose number the next socket can take. (A racing
 * attempt is never c->fd; KlConnectOp drops those through cli_co_cancel_attempt.) A pooled
 * connection is offered back to its pool only when `reuse` is set (a complete response on a
 * reusable connection) and is discarded otherwise. Leaves c->fd invalid and c->tls NULL; a no-op
 * when there is nothing held. */
static void client_release_transport(KlHttpClient *c, int reuse)
{
    if (kl_handle_valid(c->fd))
        kl_watcher_del(c->ev_ctx, c->fd);

    if (c->pool) {
        c->pool_conn.fd = c->fd;
        c->pool_conn.tls = c->tls;
        if (reuse)
            kl_internal_http_client_pool_release_sp(c->pool, c->sockets, &c->pool_conn,
                                           c->host_buf, c->pool_port,
                                           c->pool_is_tls ? c->tls_cfg : NULL, NULL, 0);
        else
            kl_internal_http_client_pool_discard_sp(c->sockets, &c->pool_conn);
    } else {
        if (c->tls) {
            if (kl_handle_valid(c->fd))
                c->tls->shutdown(c->tls, c->fd);
            c->tls->destroy(c->tls);
        }
        if (kl_handle_valid(c->fd))
            kl_sock_close(c->sockets, c->fd);
    }
    c->tls = NULL;
    c->fd = KL_INVALID_SOCKET;
}

static int start_connect(KlHttpClient *c, const KlSockAddr *addr)
{
    int family = (kl_sockaddr_family(addr) == KL_AF_INET6) ? AF_INET6 :
                 (kl_sockaddr_family(addr) == KL_AF_UNIX)  ? AF_UNIX : AF_INET;
    KlSocketHandle fd = kl_sock_socket(c->sockets, family, SOCK_STREAM, 0);
    if (!kl_handle_valid(fd))
        return -1;

    kl_sock_set_cloexec(c->sockets, fd);   /* never inherited by an embedder's children */
    kl_sock_set_nosigpipe(c->sockets, fd);
    if (kl_sock_set_nonblocking(c->sockets, fd) < 0) {
        kl_sock_close(c->sockets, fd);
        return -1;
    }

    /* Completion loop: drive connect over the completion axis (no readiness WRITE watcher). */
    if (client_loop_is_completion(c)) {
        c->fd = fd;
        c->state = KL_HTTP_CLIENT_CONNECTING;   /* the connect completion advances us */
        if (client_comp_connect(c, fd, addr) != 0) {
            kl_sock_close(c->sockets, fd);
            c->fd = KL_INVALID_SOCKET;
            return -1;
        }
        return 0;
    }

    int rc = kl_sock_connect(c->sockets, fd, addr);
    if (rc < 0 && kl_sock_io_status(c->sockets) != KL_IO_PENDING) {
        kl_sock_close(c->sockets, fd);
        return -1;
    }

    c->fd = fd;
    /* Always CONNECTING, even when the connect completed at once (an AF_UNIX connect usually does):
     * the writable event arrives immediately, and async_handle_connecting then takes the same
     * post-connect path as a racing winner (proxy CONNECT tunnel, then TLS, then send). Jumping
     * straight to SENDING skipped both, sending an https request in plaintext. */
    (void)rc;
    c->state = KL_HTTP_CLIENT_CONNECTING;

    if (kl_watcher_add(c->ev_ctx, fd, KL_EVENT_WRITE, async_on_event, c) != 0) {
        kl_sock_close(c->sockets, fd);
        c->fd = KL_INVALID_SOCKET;
        return -1;
    }

    return 0;
}

/* ── Happy Eyeballs via KlConnectOp: racing connect over the resolved list (RFC 8305) ── 6C ──
 * KlConnectOp (connect_op.c) owns the resolve + racing cursor + attempt-delay stagger + winner
 * selection + loser cancellation + terminal-once + confirmed detachment. The client provides the
 * adapter hooks below and drives the on_* entry points from the resolver callback, the connect-
 * writable event, and the delay timer. The overall request DEADLINE stays CLIENT-owned (it must
 * outlive the connect terminal to bound the post-connect TLS/send/recv), so it is not a KlConnectOp
 * timer; only the Connection Attempt Delay is. The post-connect path is entered via he_win. */

/* Cancel the (client-owned) overall deadline timer. The Connection Attempt Delay is a KlConnectOp
 * timer disarmed via cli_co_cancel_delay at the connect terminal; dropped defensively here too. */
static void he_cancel_timers(KlHttpClient *c)
{
    if (c->conn_delay_timer >= 0) {
        kl_timer_cancel(c->ev_ctx, c->conn_delay_timer);
        c->conn_delay_timer = -1;
    }
    if (c->deadline_timer >= 0) {
        kl_timer_cancel(c->ev_ctx, c->deadline_timer);
        c->deadline_timer = -1;
    }
}

/* Drop a pending deferred error completion (async_complete_error). Every path that completes the
 * request, cancels it or frees the client calls this, so the deferred one can never fire after. */
static void cli_cancel_done_timer(KlHttpClient *c)
{
    if (c->done_timer >= 0) {
        kl_timer_cancel(c->ev_ctx, c->done_timer);
        c->done_timer = -1;
    }
}

/* Drop a scheduled pause continuation (kl_http_client_resume) and a scheduled receive continuation
 * (a spent read budget, cli_recv_yield). Every path that completes the request, cancels it or frees
 * the client calls this, so neither can fire after. */
static void cli_cancel_recv_timers(KlHttpClient *c)
{
    if (c->resume_timer >= 0) {
        kl_timer_cancel(c->ev_ctx, c->resume_timer);
        c->resume_timer = -1;
    }
    if (c->recv_timer >= 0) {
        kl_timer_cancel(c->ev_ctx, c->recv_timer);
        c->recv_timer = -1;
    }
}

/* Map a racing fd back to its address index (the client owns the idx->fd map). -1 if not found. */
static int he_idx_of_fd(const KlHttpClient *c, KlSocketHandle fd)
{
    for (int i = 0; i < c->conn_addrs.naddrs; i++)
        if (c->conn_attempts[i].active && c->conn_attempts[i].fd == fd)
            return i;
    return -1;
}

/* ── KlConnectOp adapter hooks (ctx = the KlHttpClient) ───────────────────────────────────────────── */

/* Begin name resolution: kick the (already-selected) resolver. dns_resolved drives on_resolved/
 * on_resolve_failed: possibly INLINE for a sync-completion-capable resolver, in which case the op
 * has already advanced past RESOLVING and the returned req is moot. If resolve() could NOT start
 * (returns NULL, no inline completion), flag it so cli_co_on_done suppresses the request callback
 * for the resulting terminal FAILED; the setup then frees the client and returns NULL, preserving
 * the "no callback on a start failure" contract while the op still retires cleanly (terminal +
 * detach).
 *
 * With no resolver the name was resolved before the op started (blocking name resolution) and
 * conn_addrs already holds the list: complete inline, as a sync-completion-capable resolver does. */
static int cli_co_start_resolve(void *ctx)
{
    KlHttpClient *c = ctx;
    if (!c->resolver) {
        KlResolveResult r = c->conn_addrs;
        dns_resolved(NULL, &r, 0, c);
        return 0;
    }
    KlResolveReq *rq = c->resolver->resolve(c->resolver, c->ev_ctx,
                                            c->resolve_host, c->resolve_port,
                                            dns_resolved, c);
    if (kl_connect_op_state(&c->connect_op) != KL_CONNECT_OP_STATE_RESOLVING)
        return 0;                     /* dns_resolved ran inline: op already advanced */
    c->resolve_req = rq;
    if (!rq) { c->connect_start_failed = 1; return -1; }   /* → terminal FAILED, callback suppressed */
    return 0;
}

static void cli_co_cancel_resolve(void *ctx)
{
    KlHttpClient *c = ctx;
    if (c->resolve_req && c->resolver && c->resolver->cancel)
        c->resolver->cancel(c->resolve_req);
    c->resolve_req = NULL;
    /* KEEL resolvers cancel by freeing the request and do NOT then invoke done_fn; so the machine
     * would never see the resolve retire. Report it synchronously now (the op is already terminal
     * when this hook runs, so this just clears resolve_inflight; reentrancy is guarded). */
    kl_connect_op_on_resolve_failed(&c->connect_op, KL_ERR_DNS);
}

/* Start one nonblocking connect to conn_addrs.addrs[idx]. 0 = in flight (or decided inline),
 * -1 = hard local failure (*out_err set; advance to the next address). */
static int cli_co_start_attempt(void *ctx, int idx, int *out_err)
{
    KlHttpClient *c = ctx;
    const KlSockAddr *sa = &c->conn_addrs.addrs[idx];
    int fam = (kl_sockaddr_family(sa) == KL_AF_INET6) ? AF_INET6 : AF_INET;

    /* Always TCP: a resolver's socket type and protocol describe its lookup, not this connection. */
    KlSocketHandle fd = kl_sock_socket(c->sockets, fam, SOCK_STREAM, 0);
    if (!kl_handle_valid(fd)) { *out_err = KL_ERR_CONNECT; return -1; }
    kl_sock_set_cloexec(c->sockets, fd);   /* never inherited by an embedder's children */
    kl_sock_set_nosigpipe(c->sockets, fd);
    if (kl_sock_set_nonblocking(c->sockets, fd) < 0) {
        kl_sock_close(c->sockets, fd);
        *out_err = KL_ERR_CONNECT;
        return -1;
    }

    /* Completion loop: post the connect over the completion axis (several may race natively). The
     * completion always arrives on a later drain: no inline-success shortcut. */
    if (client_loop_is_completion(c)) {
        if (client_comp_connect(c, fd, sa) != 0) {
            kl_sock_close(c->sockets, fd);
            *out_err = KL_ERR_CONNECT;
            return -1;
        }
        c->conn_attempts[idx].fd = fd;
        c->conn_attempts[idx].active = 1;
        return 0;
    }

    int rc = kl_sock_connect(c->sockets, fd, sa);
    if (rc < 0 && kl_sock_io_status(c->sockets) != KL_IO_PENDING) {
        kl_sock_close(c->sockets, fd);
        *out_err = KL_ERR_CONNECT;
        return -1;
    }
    if (kl_watcher_add(c->ev_ctx, fd, KL_EVENT_WRITE, async_on_event, c) != 0) {
        kl_sock_close(c->sockets, fd);
        *out_err = KL_ERR_CONNECT;
        return -1;
    }
    c->conn_attempts[idx].fd = fd;
    c->conn_attempts[idx].active = 1;
    if (rc == 0)   /* connected immediately (e.g. loopback), decide this attempt inline */
        kl_connect_op_on_attempt_connected(&c->connect_op, idx, fd);
    return 0;
}

/* Abort an in-flight (not-yet-connected) racing attempt: drop its socket, then REPORT the retirement
 * to the machine. The provider op + fd are removed synchronously here; kl_connect_op_on_attempt_
 * failed clears attempt_active[idx] + pending so the op can reach confirmed detachment (the machine
 * never observes the drop otherwise). Reentrancy is guarded: this hook runs inside the machine's
 * terminal/cancel dispatch. */
static void cli_co_cancel_attempt(void *ctx, int idx)
{
    KlHttpClient *c = ctx;
    if (c->conn_attempts[idx].active) {
        client_drop_connect_fd(c, c->conn_attempts[idx].fd);
        c->conn_attempts[idx].active = 0;
        c->conn_attempts[idx].fd = KL_INVALID_SOCKET;
    }
    kl_connect_op_on_attempt_failed(&c->connect_op, idx, KL_ERR_CONNECT);
}

/* Dispose a connected non-winner descriptor (straggler / out-of-range / duplicate). */
static void cli_co_dispose_fd(void *ctx, KlSocketHandle fd)
{
    KlHttpClient *c = ctx;
    int idx = he_idx_of_fd(c, fd);
    if (idx >= 0) { c->conn_attempts[idx].active = 0; c->conn_attempts[idx].fd = KL_INVALID_SOCKET; }
    client_drop_connect_fd(c, fd);
}

/* Arm / disarm the Connection Attempt Delay (RFC 8305 §5 stagger). arm returns -1 (no timer) when
 * the delay is 0, so the machine fast-starts the next address without staggering. */
static int cli_co_arm_delay(void *ctx)
{
    KlHttpClient *c = ctx;
    if (c->connect_delay_ms <= 0) return -1;
    c->conn_delay_timer = kl_timer_add(c->ev_ctx, (uint64_t)c->connect_delay_ms, he_on_delay, c);
    return (c->conn_delay_timer >= 0) ? 0 : -1;
}
static void cli_co_cancel_delay(void *ctx)
{
    KlHttpClient *c = ctx;
    if (c->conn_delay_timer >= 0) {
        kl_timer_cancel(c->ev_ctx, c->conn_delay_timer);
        c->conn_delay_timer = -1;
    }
}

/* A winner has connected: adopt its fd + enter the shared post-connect path. The losers are
 * cancelled by the machine (co_request_cancels → cli_co_cancel_attempt) right after this returns;
 * the overall deadline stays armed (client-owned) to bound the remaining TLS/send/recv. */
static void he_win(KlHttpClient *c, KlSocketHandle fd)
{
    int idx = he_idx_of_fd(c, fd);
    if (idx >= 0) { c->conn_attempts[idx].active = 0; c->conn_attempts[idx].fd = KL_INVALID_SOCKET; }
    c->fd = fd;
    he_proceed_after_connect(c);
}

/* Terminal: SUCCESS adopts the winner via he_win; FAILED completes the request with the error.
 * CANCELLED is the client's own doing (deadline / teardown) and completes separately. */
static void cli_co_on_done(void *ctx, KlConnectResult result, KlSocketHandle fd, int error)
{
    KlHttpClient *c = ctx;
    if (result == KL_CONNECT_SUCCESS) {
        he_win(c, fd);
    } else if (result == KL_CONNECT_FAILED) {
        /* A resolver-start failure (resolve()==NULL) retires the op cleanly but must NOT fire the
         * request callback; the setup detects connect_start_failed and returns NULL instead. */
        if (c->connect_start_failed)
            return;
        c->error = error ? (KlError)error : KL_ERR_CONNECT;
        async_complete_error(c);
    }
    /* CANCELLED: the client itself requested the cancel (deadline / teardown) and completes
     * separately; nothing to do here. */
}

static void cli_co_on_detach(void *ctx)
{
    KlHttpClient *c = ctx;
    c->conn_racing = 0;   /* the connect op is fully retired: reusable */
}

static const KlConnectOpHooks CLI_CONNECT_HOOKS = {
    .start_resolve  = cli_co_start_resolve,
    .cancel_resolve = cli_co_cancel_resolve,
    .start_attempt  = cli_co_start_attempt,
    .cancel_attempt = cli_co_cancel_attempt,
    .dispose_fd     = cli_co_dispose_fd,
    .arm_delay      = cli_co_arm_delay,
    .cancel_delay   = cli_co_cancel_delay,
    .on_done        = cli_co_on_done,
    .on_detach      = cli_co_on_detach,
};

/* A racing socket became writable: SO_ERROR==0 wins the race, else it failed. Map the fd to its
 * attempt index and drive the connect op; the client owns the failed socket, so drop it before
 * reporting the failure (the machine does not dispose a not-yet-connected attempt). */
static void he_on_writable(KlHttpClient *c, KlSocketHandle fd)
{
    int idx = he_idx_of_fd(c, fd);
    if (idx < 0) return;
    int err = 0;
    kl_sock_get_so_error(c->sockets, fd, &err);
    if (err == 0) {
        kl_connect_op_on_attempt_connected(&c->connect_op, idx, fd);
    } else {
        c->conn_attempts[idx].active = 0; c->conn_attempts[idx].fd = KL_INVALID_SOCKET;
        client_drop_connect_fd(c, fd);
        kl_connect_op_on_attempt_failed(&c->connect_op, idx, KL_ERR_CONNECT);
    }
}

/* Completion-loop connect result: the backend delivered win/fail in the watcher mask
 * (KL_EVENT_WRITE = connected) rather than SO_ERROR (io_uring does not preserve it after a failed
 * IORING_OP_CONNECT). Mirrors he_on_writable's win/fail branch. */
static void he_on_connect_result(KlHttpClient *c, KlSocketHandle fd, KlEventMask ready)
{
    int idx = he_idx_of_fd(c, fd);
    if (idx < 0) return;
    if (ready & KL_EVENT_WRITE) {
        kl_connect_op_on_attempt_connected(&c->connect_op, idx, fd);
    } else {
        c->conn_attempts[idx].active = 0; c->conn_attempts[idx].fd = KL_INVALID_SOCKET;
        client_drop_connect_fd(c, fd);
        kl_connect_op_on_attempt_failed(&c->connect_op, idx, KL_ERR_CONNECT);
    }
}

/* Connection Attempt Delay fired: advance to the next address (the KEEL one-shot timer retired). */
static void he_on_delay(void *user_data)
{
    KlHttpClient *c = user_data;
    c->conn_delay_timer = -1;
    kl_connect_op_on_delay(&c->connect_op);
}

/* Overall request deadline fired: fail the whole request. Cancel the connect op (aborts any racing
 * attempts once + detaches it) then complete with TIMEOUT. Covers connect racing and the otherwise-
 * untimed post-connect TLS handshake / send / recv. */
static void he_on_deadline(void *user_data)
{
    KlHttpClient *c = user_data;
    c->deadline_timer = -1;
    if (c->state == KL_HTTP_CLIENT_DONE)
        return;
    kl_connect_op_cancel(&c->connect_op);   /* drop any racing sockets (idempotent if terminal) */
    c->error = KL_ERR_TIMEOUT;
    async_complete_error(c);
}

/* ── Async DNS resolve callback ──────────────────────────────────── */

/* Reserve the mandatory overall request deadline before starting asynchronous work. */
static int he_arm_deadline(KlHttpClient *c)
{
    if (c->timeout_ms > 0)
        c->deadline_timer = kl_timer_add(c->ev_ctx, (uint64_t)c->timeout_ms,
                                         he_on_deadline, c);
    return c->deadline_timer >= 0 ? 0 : -1;
}

static void dns_resolved(KlResolveReq *req, const KlResolveResult *result,
                          int error, void *user_data)
{
    KlHttpClient *c = user_data;
    (void)req;
    c->resolve_req = NULL;

    if (error || !result || result->naddrs < 1) {
        kl_connect_op_on_resolve_failed(&c->connect_op, KL_ERR_DNS);   /* → terminal FAILED */
        return;
    }

    /* Copy the whole (family-interleaved, preferred-first) list; KlConnectOp races it by index. */
    c->conn_addrs = *result;
    if (c->conn_addrs.naddrs > KL_RESOLVE_MAX_ADDRS)
        c->conn_addrs.naddrs = KL_RESOLVE_MAX_ADDRS;
    for (int i = 0; i < KL_RESOLVE_MAX_ADDRS; i++) {
        c->conn_attempts[i].active = 0;
        c->conn_attempts[i].fd = KL_INVALID_SOCKET;
    }
    c->conn_racing = 1;
    c->state = KL_HTTP_CLIENT_CONNECTING;

    /* The whole-request deadline is required before resolution starts. */
    kl_connect_op_on_resolved(&c->connect_op, c->conn_addrs.naddrs);
}

/* Select the resolver for an async request. Precedence: explicit cfg->resolver
 * (borrowed) → cfg->system_dns (NULL → blocking sync name resolution) → auto-created
 * built-in async resolver (owned; *owned = 1), whose sockets go through `sp` (the client's
 * provider), so they share the handle domain of the client's connections. Returns NULL to fall back
 * to sync name resolution (also on auto-create failure, better than failing the request). */
static KlResolver *client_pick_resolver(const KlHttpClientConfig *cfg,
                                        KlEventCtx *ev_ctx, const KlSocketProvider *sp,
                                        int *owned) {
    *owned = 0;
    if (cfg && cfg->resolver)
        return cfg->resolver;
    if (cfg && cfg->system_dns)
        return NULL;
#ifdef KEEL_FREESTANDING
    /* Freestanding (UEFI): the built-in DNS-over-UDP resolver pulls the UDP +
     * dns_resolver stack, which is out of the minimal completion-client archive
     * (docs/archive/phases/phase10_uefi_feasibility_design.md §8, IPv4/numeric first).
     * A freestanding consumer supplies cfg->resolver or a numeric address; here we
     * fall back to sync name resolution (kl_resolve_sync), same as cfg->system_dns. */
    (void)ev_ctx; (void)sp;
    return NULL;
#else
    KlResolver *r = kl_internal_dns_resolver_create_sp(ev_ctx, sp, NULL);   /* the client's provider, not the ctx's */
    if (r)
        *owned = 1;
    return r;
#endif
}

/* Connect over an address list from blocking name resolution: the same KlConnectOp racing as the
 * resolver path (cli_co_start_resolve hands the list over inline), so a refused or unreachable
 * address moves on to the next one instead of failing the request. The request may complete
 * (through on_done, deferred) before this returns. */
static int client_connect_resolved(KlHttpClient *c, const KlSockAddr *addrs, int naddr)
{
    memset(&c->conn_addrs, 0, sizeof(c->conn_addrs));
    if (naddr > KL_RESOLVE_MAX_ADDRS)
        naddr = KL_RESOLVE_MAX_ADDRS;
    for (int i = 0; i < naddr; i++)
        c->conn_addrs.addrs[i] = addrs[i];
    c->conn_addrs.naddrs = naddr;
    c->conn_addrs.ai_socktype = SOCK_STREAM;
    c->state = KL_HTTP_CLIENT_RESOLVING;
    if (he_arm_deadline(c) < 0) return -1;
    kl_connect_op_init(&c->connect_op, &CLI_CONNECT_HOOKS, c);
    kl_connect_op_start(&c->connect_op);
    return 0;
}

/* ── State: CONNECTING ───────────────────────────────────────────── */

/* Single-fd connect completion (the UNIX socket path). The
 * Happy Eyeballs path uses he_on_writable instead. */
static void async_handle_connecting(KlHttpClient *c)
{
    int err = 0;
    kl_sock_get_so_error(c->sockets, c->fd, &err);
    if (err != 0) {
        c->error = KL_ERR_CONNECT;
        async_complete_error(c);
        return;
    }
    he_proceed_after_connect(c);
}

/* Shared post-connect path: c->fd is a connected socket (Happy Eyeballs winner,
 * or the single-fd UNIX socket connect). Advances to the proxy /
 * TLS / sending state. */
static void he_proceed_after_connect(KlHttpClient *c)
{
    /* Proxy: HTTPS target needs CONNECT tunnel first */
    if (c->is_proxied && c->is_tunnel) {
        if (build_connect_request(c, c->host_buf, c->target_port,
                                    c->proxy_auth) != 0) {
            c->error = KL_ERR_ALLOC;
            async_complete_error(c);
            return;
        }
        c->state = KL_HTTP_CLIENT_PROXY_CONNECTING;
        kl_watcher_mod(c->ev_ctx, c->fd, KL_EVENT_WRITE);
        return;
    }

    /* Proxy: HTTP target; request already has absolute-form URL, send directly */
    if (c->is_proxied) {
        c->state = KL_HTTP_CLIENT_SENDING;
        kl_watcher_mod(c->ev_ctx, c->fd, KL_EVENT_WRITE);
        return;
    }

    if (c->tls_cfg && c->tls_cfg->factory) {
        c->tls = c->tls_cfg->factory(c->tls_cfg->ctx, c->alloc);
        if (!c->tls) {
            c->error = KL_ERR_TLS_INIT;
            async_complete_error(c);
            return;
        }

        /* Route the TLS socket-BIO through the client's socket provider (e.g. lwIP). */
        c->tls = kl_internal_tls_observer_wrap(c->tls, c->sockets, c->alloc);
        if (!c->tls) {
            c->error = KL_ERR_TLS_INIT;
            async_complete_error(c);
            return;
        }
        /* FAIL CLOSED on set_hostname failure: without hostname verification a
         * cert for the wrong host would verify against the CA chain alone.
         * async_complete_error owns c->tls teardown (incl. the pool-discard path). */
        if (c->host_buf[0] &&
            (!c->tls->set_hostname || c->tls->set_hostname(c->tls, c->host_buf) != 0)) {
            c->error = KL_ERR_TLS_INIT;
            async_complete_error(c);
            return;
        }

        c->state = KL_HTTP_CLIENT_TLS_HANDSHAKE;
        async_handle_tls_handshake(c);
    } else {
        c->state = KL_HTTP_CLIENT_SENDING;
        kl_watcher_mod(c->ev_ctx, c->fd, KL_EVENT_WRITE);
    }
}

/* ── State: PROXY_CONNECTING (send CONNECT request) ──────────────── */

static void async_handle_proxy_connecting(KlHttpClient *c)
{
    while (c->connect_sent < c->connect_len) {
        /* Send the CONNECT request over the provider (not raw write) so the proxy
         * path also works over a non-OS-fd provider; classify -1 via io_status. */
        kl_ssize_t w = kl_sock_send(c->sockets, c->fd,
                                    c->connect_buf + c->connect_sent,
                                    c->connect_len - c->connect_sent);
        if (w < 0) {
            KlIoStatus st = kl_sock_io_status(c->sockets);
            if (st == KL_IO_WOULD_BLOCK) {
                kl_watcher_rearm(c->ev_ctx, c->fd);
                return;
            }
            if (st == KL_IO_INTERRUPTED)
                continue;
            c->error = KL_ERR_IO;
            async_complete_error(c);
            return;
        }
        if (w == 0) {
            c->error = KL_ERR_IO;
            async_complete_error(c);
            return;
        }
        c->connect_sent += (size_t)w;
    }

    /* CONNECT request fully sent: switch to reading proxy response */
    kl_free(c->alloc, c->connect_buf, c->connect_len);
    c->connect_buf = NULL;

    /* Allocate proxy response buffer */
    c->proxy_recv = kl_malloc(c->alloc, KL_PROXY_RESPONSE_MAX);
    if (!c->proxy_recv) {
        c->error = KL_ERR_ALLOC;
        async_complete_error(c);
        return;
    }
    c->proxy_recv_len = 0;

    c->state = KL_HTTP_CLIENT_PROXY_HANDSHAKE;
    kl_watcher_mod(c->ev_ctx, c->fd, KL_EVENT_READ);
}

/* ── State: PROXY_HANDSHAKE (read proxy 200 response) ────────────── */

static void async_handle_proxy_handshake(KlHttpClient *c)
{
    for (;;) {
        if (c->proxy_recv_len >= KL_PROXY_RESPONSE_MAX - 1) {
            c->error = KL_ERR_PROXY;
            async_complete_error(c);
            return;
        }

        /* Read the proxy response over the provider (not raw read); classify -1. */
        kl_ssize_t r = kl_sock_recv(c->sockets, c->fd,
                                    c->proxy_recv + c->proxy_recv_len,
                                    KL_PROXY_RESPONSE_MAX - 1 - c->proxy_recv_len);
        if (r < 0) {
            KlIoStatus st = kl_sock_io_status(c->sockets);
            if (st == KL_IO_WOULD_BLOCK) {
                kl_watcher_rearm(c->ev_ctx, c->fd);
                return;
            }
            if (st == KL_IO_INTERRUPTED)
                continue;
            c->error = KL_ERR_IO;
            async_complete_error(c);
            return;
        }
        if (r == 0) {
            c->error = KL_ERR_PROXY;
            async_complete_error(c);
            return;
        }

        c->proxy_recv_len += (size_t)r;
        c->proxy_recv[c->proxy_recv_len] = '\0';

        /* Shared status check (http_client_proxy.c): 0 = need more, 1 = tunnel up, -1 = error. */
        int st = kl_internal_proxy_connect_status(c->proxy_recv, c->proxy_recv_len);
        if (st == 0)
            continue;
        if (st < 0) {
            c->error = KL_ERR_PROXY;
            async_complete_error(c);
            return;
        }

        /* CONNECT tunnel established: free buffer, start TLS */
        kl_free(c->alloc, c->proxy_recv, KL_PROXY_RESPONSE_MAX);
        c->proxy_recv = NULL;

        /* Create TLS session over the tunnel */
        if (!c->tls_cfg || !c->tls_cfg->factory) {
            c->error = KL_ERR_TLS_INIT;
            async_complete_error(c);
            return;
        }

        c->tls = c->tls_cfg->factory(c->tls_cfg->ctx, c->alloc);
        if (!c->tls) {
            c->error = KL_ERR_TLS_INIT;
            async_complete_error(c);
            return;
        }

        /* Route the TLS socket-BIO through the client's socket provider (e.g. lwIP). */
        c->tls = kl_internal_tls_observer_wrap(c->tls, c->sockets, c->alloc);
        if (!c->tls) {
            c->error = KL_ERR_TLS_INIT;
            async_complete_error(c);
            return;
        }
        /* FAIL CLOSED on set_hostname failure (see the direct-connect path);
         * async_complete_error owns c->tls teardown. */
        if (c->host_buf[0] &&
            (!c->tls->set_hostname || c->tls->set_hostname(c->tls, c->host_buf) != 0)) {
            c->error = KL_ERR_TLS_INIT;
            async_complete_error(c);
            return;
        }

        c->state = KL_HTTP_CLIENT_TLS_HANDSHAKE;
        async_handle_tls_handshake(c);
        return;
    }
}

/* ── State: TLS_HANDSHAKE ────────────────────────────────────────── */

static void async_handle_tls_handshake(KlHttpClient *c)
{
    KlTlsResult r = c->tls->handshake(c->tls, c->fd);
    if (r == KL_TLS_OK) {
        c->state = KL_HTTP_CLIENT_SENDING;
        kl_watcher_mod(c->ev_ctx, c->fd, KL_EVENT_WRITE);
        return;
    }
    if (r == KL_TLS_WANT_READ) {
        kl_watcher_mod(c->ev_ctx, c->fd, KL_EVENT_READ);
        return;
    }
    if (r == KL_TLS_WANT_WRITE) {
        kl_watcher_mod(c->ev_ctx, c->fd, KL_EVENT_WRITE);
        return;
    }
    c->error = KL_ERR_TLS_HANDSHAKE;
    async_complete_error(c);
}

/* ── State: SENDING ──────────────────────────────────────────────── */

/* A TLS write can need input before accepting any application bytes. Keep
 * the exact write arguments pending, and wait on the observed dependency.
 * Opaque providers retain the historical writable fallback. */
static void cli_wait_tls_write(KlHttpClient *c)
{
    KlEventMask want = kl_internal_tls_observer_want(c->tls);
    if (!want) want = KL_EVENT_WRITE;
    if (kl_watcher_mod(c->ev_ctx, c->fd, want) < 0) {
        c->error = KL_ERR_IO;
        async_complete_error(c);
    }
}

static void async_handle_sending(KlHttpClient *c)
{
    while (c->request_sent < c->request_len) {
        kl_ssize_t w = kl_internal_http_client_io_write(c->sockets, c->fd, c->tls,
                              c->request_buf + c->request_sent,
                              c->request_len - c->request_sent);
        if (w == 0 && c->tls) {
            cli_wait_tls_write(c);
            return;
        }
        if (w < 0) {
            /* A TLS -1 is an error or a close, never would-block (that is 0, above). */
            if (!c->tls && kl_sock_io_status(c->sockets) == KL_IO_WOULD_BLOCK) {
                kl_watcher_rearm(c->ev_ctx, c->fd);
                return;
            }
            c->error = KL_ERR_IO;
            async_complete_error(c);
            return;
        }
        if (w == 0) {
            c->error = KL_ERR_IO;
            async_complete_error(c);
            return;
        }
        c->request_sent += (size_t)w;
    }

    /* If streaming body, transition to chunk-send state */
    if (c->body_read) {
        c->state = KL_HTTP_CLIENT_SENDING_STREAM;
        c->chunk_phase = 0;
        async_handle_sending_stream(c);
        return;
    }

    c->state = KL_HTTP_CLIENT_RECEIVING;
    kl_watcher_mod(c->ev_ctx, c->fd, KL_EVENT_READ);
}

/* ── State: SENDING_STREAM (chunked body from body_read) ─────────── */

static void async_handle_sending_stream(KlHttpClient *c)
{
    for (;;) {
        switch (c->chunk_phase) {
        case 0: {
            /* Read next chunk from body_read */
            kl_ssize_t nr = c->body_read(c->chunk_buf, sizeof(c->chunk_buf),
                                       c->stream_user_data);
            if (nr < 0 || (size_t)nr > sizeof(c->chunk_buf)) {   /* never send past the buffer */
                async_complete_error(c);
                return;
            }
            if (nr == 0) {
                /* EOF: send final chunk */
                memcpy(c->chunk_hdr, "0\r\n\r\n", KL_HTTP_CLIENT_FINAL_CHUNK_LEN);
                c->chunk_hdr_len = KL_HTTP_CLIENT_FINAL_CHUNK_LEN;
                c->chunk_hdr_sent = 0;
                c->chunk_phase = 4;
                continue;
            }
            c->chunk_len = (size_t)nr;
            c->chunk_sent = 0;
            /* Format chunk header: lowercase-hex size + CRLF (was "%zx\r\n") */
            size_t hoff = 0;
            if (kl_internal_buf_append_hex(c->chunk_hdr, sizeof(c->chunk_hdr), &hoff,
                                  (uint64_t)nr) != 0 ||
                kl_internal_buf_append_n(c->chunk_hdr, sizeof(c->chunk_hdr), &hoff,
                                "\r\n", 2) != 0) {
                async_complete_error(c);
                return;
            }
            c->chunk_hdr_len = hoff;
            c->chunk_hdr_sent = 0;
            c->chunk_phase = 1;
        }
            /* fall through */

        case 1:
            /* Send chunk header */
            while (c->chunk_hdr_sent < c->chunk_hdr_len) {
                kl_ssize_t w = kl_internal_http_client_io_write(c->sockets, c->fd, c->tls,
                                      c->chunk_hdr + c->chunk_hdr_sent,
                                      c->chunk_hdr_len - c->chunk_hdr_sent);
                if (w == 0 && c->tls) { cli_wait_tls_write(c); return; }
                if (w < 0) {
                    if (!c->tls && kl_sock_io_status(c->sockets) == KL_IO_WOULD_BLOCK) {
                        kl_watcher_rearm(c->ev_ctx, c->fd);
                        return;
                    }
                    async_complete_error(c);
                    return;
                }
                if (w == 0) { async_complete_error(c); return; }
                c->chunk_hdr_sent += (size_t)w;
            }
            c->chunk_phase = 2;
            /* fall through */

        case 2:
            /* Send chunk data */
            while (c->chunk_sent < c->chunk_len) {
                kl_ssize_t w = kl_internal_http_client_io_write(c->sockets, c->fd, c->tls,
                                      c->chunk_buf + c->chunk_sent,
                                      c->chunk_len - c->chunk_sent);
                if (w == 0 && c->tls) { cli_wait_tls_write(c); return; }
                if (w < 0) {
                    if (!c->tls && kl_sock_io_status(c->sockets) == KL_IO_WOULD_BLOCK) {
                        kl_watcher_rearm(c->ev_ctx, c->fd);
                        return;
                    }
                    async_complete_error(c);
                    return;
                }
                if (w == 0) { async_complete_error(c); return; }
                c->chunk_sent += (size_t)w;
            }
            /* Reuse chunk_hdr for trailing \r\n */
            c->chunk_hdr[0] = '\r';
            c->chunk_hdr[1] = '\n';
            c->chunk_hdr_len = 2;
            c->chunk_hdr_sent = 0;
            c->chunk_phase = 3;
            /* fall through */

        case 3:
            /* Send trailing \r\n */
            while (c->chunk_hdr_sent < c->chunk_hdr_len) {
                kl_ssize_t w = kl_internal_http_client_io_write(c->sockets, c->fd, c->tls,
                                      c->chunk_hdr + c->chunk_hdr_sent,
                                      c->chunk_hdr_len - c->chunk_hdr_sent);
                if (w == 0 && c->tls) { cli_wait_tls_write(c); return; }
                if (w < 0) {
                    if (!c->tls && kl_sock_io_status(c->sockets) == KL_IO_WOULD_BLOCK) {
                        kl_watcher_rearm(c->ev_ctx, c->fd);
                        return;
                    }
                    async_complete_error(c);
                    return;
                }
                if (w == 0) { async_complete_error(c); return; }
                c->chunk_hdr_sent += (size_t)w;
            }
            /* Next chunk */
            c->chunk_phase = 0;
            continue;

        case 4:
            /* Send final chunk (0\r\n\r\n) */
            while (c->chunk_hdr_sent < c->chunk_hdr_len) {
                kl_ssize_t w = kl_internal_http_client_io_write(c->sockets, c->fd, c->tls,
                                      c->chunk_hdr + c->chunk_hdr_sent,
                                      c->chunk_hdr_len - c->chunk_hdr_sent);
                if (w == 0 && c->tls) { cli_wait_tls_write(c); return; }
                if (w < 0) {
                    if (!c->tls && kl_sock_io_status(c->sockets) == KL_IO_WOULD_BLOCK) {
                        kl_watcher_rearm(c->ev_ctx, c->fd);
                        return;
                    }
                    async_complete_error(c);
                    return;
                }
                if (w == 0) { async_complete_error(c); return; }
                c->chunk_hdr_sent += (size_t)w;
            }
            /* Done sending: switch to receiving */
            c->state = KL_HTTP_CLIENT_RECEIVING;
            kl_watcher_mod(c->ev_ctx, c->fd, KL_EVENT_READ);
            return;

        default:
            async_complete_error(c);
            return;
        }
    }
}

/* ── State: RECEIVING ────────────────────────────────────────────── */

/* Wait for more response bytes: re-register the watcher a pause removed, else re-arm it. Returns 0,
 * or -1 after failing the request (the watcher could not be registered again). */
static int cli_wait_readable(KlHttpClient *c)
{
    if (!c->watch_parked) {
        kl_watcher_rearm(c->ev_ctx, c->fd);
        return 0;
    }
    if (kl_watcher_add(c->ev_ctx, c->fd, KL_EVENT_READ, async_on_event, c) != 0) {
        c->error = KL_ERR_ALLOC;
        async_complete_error(c);
        return -1;
    }
    c->watch_parked = 0;
    return 0;
}

/* A body callback paused. Stop reading the connection: the watcher is removed outright, which is
 * the one way to drop read interest that behaves the same on every engine (a zero mask still
 * reports hang-ups on epoll/poll/io_uring and still probes for reads on IOCP). Nothing is posted on
 * a completion engine either: the client's socket is relayed as readiness there too. The kernel
 * buffer fills and TCP flow control holds the peer back. */
static void cli_pause(KlHttpClient *c)
{
    c->paused = 1;
    c->parse_pending = 1;   /* the resume parses the residual first, even an empty one */
    if (!c->watch_parked && kl_handle_valid(c->fd)) {
        kl_watcher_del(c->ev_ctx, c->fd);
        c->watch_parked = 1;
    }
    if (c->resume_req) {   /* the callback that paused already asked to resume */
        c->resume_req = 0;
        (void)kl_http_client_resume(c);   /* on failure the client stays paused; the caller retries */
    }
}

/* The response is complete (parse OK or end of stream). A decompressor that was paused while
 * flushing still holds output and the user's on_complete: success waits for the resume. */
static void cli_response_done(KlHttpClient *c)
{
    if (c->decomp_wrap && c->decomp_wrap->complete_pending) {
        c->complete_pending = 1;
        cli_pause(c);
        return;
    }
    async_complete_success(c);
}

/* Reads (of up to KL_HTTP_CLIENT_RECV_BUF_SIZE bytes each, from TLS or the socket) one receive
 * callback makes before it hands the loop back: 16 reads, 128 KiB. A peer that sends faster than
 * the response is parsed and delivered (an endless body, a stream of interim responses, a slow
 * streaming callback) would otherwise keep the callback reading for as long as it keeps sending, and
 * no timer (the request deadline included) and no other watcher on the event context would run. */
#define KL_HTTP_CLIENT_RECV_READ_BUDGET 16

static void async_handle_receiving(KlHttpClient *c);

/* The receive continuation scheduled by cli_recv_yield. A pause in between owns the continuation
 * (cli_on_resume reads again), and a finished request, or one whose failure is already scheduled
 * (done_timer), has nothing to read. */
static void cli_recv_continue(void *user_data)
{
    KlHttpClient *c = user_data;
    c->recv_timer = -1;
    if (c->state != KL_HTTP_CLIENT_RECEIVING || c->paused || c->done_timer >= 0)
        return;
    async_handle_receiving(c);
}

/* The read budget is spent: continue on a later loop tick, after the timers and the other watchers
 * that are due. A 0 ms timer, not the watcher: the rest may already sit in the TLS engine, which no
 * readiness report announces, and an edge-triggered engine reports no new edge for bytes that were
 * already in the socket buffer. Every byte read so far was parsed (rbuf holds no residual), so the
 * continuation reads on in byte order. Returns 0 if the continuation is scheduled (or already was),
 * -1 if it could not be (the caller then reads on: never worse than having no budget). */
static int cli_recv_yield(KlHttpClient *c)
{
    if (c->recv_timer < 0)
        c->recv_timer = kl_timer_add(c->ev_ctx, 0, cli_recv_continue, c);
    return c->recv_timer >= 0 ? 0 : -1;
}

static void async_handle_receiving(KlHttpClient *c)
{
    char stack_buf[KL_HTTP_CLIENT_RECV_BUF_SIZE];
    /* A streaming client reads into its own rbuf so the unparsed rest of a read survives a pause. */
    char *buf = c->rbuf ? c->rbuf : stack_buf;
    int reads = 0;

    for (;;) {
        const char *data;
        size_t n;
        if (c->rbuf && (c->parse_pending || c->rbuf_off < c->rbuf_len)) {
            /* Bytes left over from a pause come before anything still in TLS or on the socket. */
            c->parse_pending = 0;
            data = c->rbuf + c->rbuf_off;
            n = c->rbuf_len - c->rbuf_off;
        } else {
            if (reads == KL_HTTP_CLIENT_RECV_READ_BUDGET) {
                if (cli_recv_yield(c) == 0)
                    return;
                reads = 0;
            }
            reads++;
            KlEventMask tls_want = KL_EVENT_READ;
            kl_ssize_t nread = c->tls ?
                kl_internal_tls_observed_read(c->tls, c->sockets, c->fd, buf,
                                             KL_HTTP_CLIENT_RECV_BUF_SIZE, &tls_want) :
                kl_internal_http_client_io_read(c->sockets, c->fd, NULL, buf,
                                               KL_HTTP_CLIENT_RECV_BUF_SIZE);
            if (nread < 0) {
                /* A TLS -1 is an error or a close (WANT_READ is 0, below): never consult a stale errno. */
                if (!c->tls && kl_sock_io_status(c->sockets) == KL_IO_WOULD_BLOCK) {
                    (void)cli_wait_readable(c);
                    return;
                }
                /* A clean TLS shutdown surfaces as read()==-1 (the vtable read contract
                 * has no distinct EOF code). Treat it like a socket EOF so a close-
                 * delimited response (HTTP/1.0 / Connection: close, no Content-Length)
                 * is finalized rather than reported as KL_ERR_IO. This is the REAL TLS
                 * EOF signal: finalize here directly (do NOT fall through to the
                 * nread==0 rearm below, which is for the WANT_READ 0 only). */
                if (c->tls && c->tls->at_eof && c->tls->at_eof(c->tls))
                    goto eof;
                async_complete_error(c);
                return;
            }
            if (nread == 0) {
                if (c->tls) {
                    /* Over TLS, read()==0 means the vtable returned WANT_READ (mbedTLS
                     * WANT_READ maps to 0), NOT end-of-stream: e.g. a non-blocking recv
                     * returned would-block mid-record. Re-arm and wait for more ciphertext.
                     * A real TLS EOF arrives via read()==-1 + at_eof() (handled above),
                     * never via 0. */
                    int armed = c->watch_parked ?
                        kl_watcher_add(c->ev_ctx, c->fd, tls_want, async_on_event, c) :
                        kl_watcher_mod(c->ev_ctx, c->fd, tls_want);
                    if (armed < 0) {
                        c->error = KL_ERR_IO;
                        async_complete_error(c);
                    } else {
                        c->watch_parked = 0;
                        /* A completed output flight can make the engine readable
                         * without a new socket edge. Yield once after actual
                         * transport progress; an all-would-block retry creates no
                         * further continuation. Keep the provider's blocked IO
                         * interest as well. */
                        if (kl_internal_tls_observer_output(c->tls) > 0 && cli_recv_yield(c) < 0) {
                            c->error = KL_ERR_ALLOC;
                            async_complete_error(c);
                        }
                    }
                    return;
                }
            eof:
                {
                    /* End of stream before the parser reported a complete message: only a
                     * close-delimited body legitimately ends here. A parser with finish decides;
                     * without one, keep the older rule (a status line arrived). A truncated
                     * response is an error, never a success missing its headers or part of its
                     * body. finish may run on_complete (a streaming callback). */
                    c->in_delivery = 1;
                    int ok = c->parser->finish && !c->eof_rule_status_only
                                 ? c->parser->finish(c->parser, &c->resp) == KL_HTTP1_PARSE_OK
                                 : c->resp.status > 0;
                    c->in_delivery = 0;
                    if (c->state == KL_HTTP_CLIENT_DONE)
                        return;   /* cancelled from on_complete */
                    if (ok)
                        cli_response_done(c);
                    else {
                        c->error = KL_ERR_PARSE;
                        async_complete_error(c);
                    }
                }
                return;
            }
            if (c->rbuf) {
                c->rbuf_off = 0;
                c->rbuf_len = (size_t)nread;
            }
            data = buf;
            n = (size_t)nread;
        }

        size_t consumed = 0;
        c->in_delivery = 1;
        KlHttp1ParseResult pr = c->parser->parse(c->parser, &c->resp, data, n, &consumed);
        c->in_delivery = 0;
        if (c->state == KL_HTTP_CLIENT_DONE)
            return;   /* a streaming callback cancelled the request: nothing more is touched */
        if (consumed > n)
            consumed = n;
        if (c->rbuf)
            c->rbuf_off += (pr == KL_HTTP1_PARSE_INCOMPLETE) ? n : consumed;
        if (pr == KL_HTTP1_PARSE_PAUSED) {
            cli_pause(c);
            return;
        }
        if (pr == KL_HTTP1_PARSE_OK) {
            /* Bytes after the response (in this read, or still buffered in TLS) belong to nothing we
             * asked for; a pooled connection carrying them would hand them to the next request as
             * the start of its response. Such a connection is not reused. */
            c->conn_reusable = c->resp.status != 101 &&   /* the connection now speaks another protocol */
                               consumed == n &&
                               !(c->tls && c->tls->pending && c->tls->pending(c->tls) > 0) &&
                               /* A bounded pending lookahead may generate wire.
                                * No idle service owns it after completion: retire
                                * this connection rather than silently pooling it. */
                               !(c->tls && (kl_internal_tls_observer_want(c->tls) & KL_EVENT_WRITE));
            cli_response_done(c);
            return;
        }
        if (pr == KL_HTTP1_PARSE_ERROR) {
            c->error = KL_ERR_PARSE;
            async_complete_error(c);
            return;
        }
        /* KL_HTTP1_PARSE_INCOMPLETE: try to read more (non-blocking). A resume asked for by a
         * callback that did not pause is dropped here. Not on the OK path: a pause during the
         * decompressor's final flush ends parse with OK, and cli_response_done honours its resume. */
        c->resume_req = 0;
    }
}

/* The scheduled continuation of a pause. It runs from the timer heap, never from inside
 * kl_http_client_resume, and resumes in byte order: output the decoder already produced, compressed
 * input it had not taken, the response the parser had not parsed, and only then TLS and the socket
 * (async_handle_receiving reads, and re-registers the watcher once it needs the network). */
static void cli_on_resume(void *user_data)
{
    KlHttpClient *c = user_data;
    c->resume_timer = -1;
    if (c->state != KL_HTTP_CLIENT_RECEIVING || !c->paused)
        return;
    c->paused = 0;

    if (c->decomp_wrap) {
        c->in_delivery = 1;
        int r = kl_internal_http_client_decomp_resume(c->decomp_wrap);
        c->in_delivery = 0;
        if (c->state == KL_HTTP_CLIENT_DONE)
            return;   /* cancelled from a callback */
        if (r < 0) {
            c->error = KL_ERR_PARSE;   /* as the same failure inside parse would report */
            async_complete_error(c);
            return;
        }
        if (r > 0) {
            cli_pause(c);              /* paused again: parse_pending stays for the next resume */
            return;
        }
    }
    c->resume_req = 0;
    if (c->complete_pending) {
        c->complete_pending = 0;
        async_complete_success(c);
        return;
    }
    async_handle_receiving(c);
}

int kl_http_client_resume(KlHttpClient *client)
{
    if (!client || client->state != KL_HTTP_CLIENT_RECEIVING)
        return -1;
    if (client->in_delivery && !client->paused) {
        client->resume_req = 1;   /* honoured once the callback returns, if it returned PAUSE */
        return 0;
    }
    if (!client->paused)
        return -1;
    if (client->resume_timer >= 0)
        return 0;
    client->resume_timer = kl_timer_add(client->ev_ctx, 0, cli_on_resume, client);
    return client->resume_timer >= 0 ? 0 : -1;
}

/* ── Streaming callback trampolines ──────────────────────────────── */

/* Every streaming callback reaches the caller through these, so a callback that cancels the request
 * stops all further delivery (the parser and the decompressor are told to abort), whichever of them
 * was delivering. */
static int cli_on_body(const char *data, size_t len, void *user_data)
{
    KlHttpClient *c = user_data;
    if (c->state == KL_HTTP_CLIENT_DONE)
        return KL_HTTP_CLIENT_BODY_ABORT;
    c->resume_req = 0;   /* only a resume from the callback that pauses counts */
    int r = c->user_on_body(data, len, c->stream_user_data);
    if (c->state == KL_HTTP_CLIENT_DONE)
        return KL_HTTP_CLIENT_BODY_ABORT;
    if (r == KL_HTTP_CLIENT_BODY_PAUSE)
        return KL_HTTP_CLIENT_BODY_PAUSE;
    c->resume_req = 0;
    return r == KL_HTTP_CLIENT_BODY_CONTINUE ? KL_HTTP_CLIENT_BODY_CONTINUE
                                             : KL_HTTP_CLIENT_BODY_ABORT;
}

static int cli_on_headers(int status, const KlHttpClientHeader *headers, int num_headers,
                          void *user_data)
{
    KlHttpClient *c = user_data;
    if (c->state == KL_HTTP_CLIENT_DONE)
        return -1;
    int r = c->user_on_headers ? c->user_on_headers(status, headers, num_headers,
                                                    c->stream_user_data) : 0;
    return c->state == KL_HTTP_CLIENT_DONE ? -1 : r;
}

static void cli_on_complete(void *user_data)
{
    KlHttpClient *c = user_data;
    if (c->state == KL_HTTP_CLIENT_DONE || !c->user_on_complete)
        return;
    c->user_on_complete(c->stream_user_data);
}

/* ── KlWatcher callback ─────────────────────────────────────────── */

static void async_on_event(KlSocketHandle fd, KlEventMask ready, void *user_data)
{
    KlHttpClient *c = user_data;

    /* An error is already waiting to be reported (the deferred completion, see done_timer): the
     * request is over, so the socket's events are not acted on. Running the state machine again
     * here could repeat a step (a second TLS session over the first) before the error lands. */
    if (c->done_timer >= 0)
        return;

    switch (c->state) {
    case KL_HTTP_CLIENT_RESOLVING:
        break;  /* DNS resolution handled by resolver callback, not watcher */
    case KL_HTTP_CLIENT_CONNECTING:
        /* Happy Eyeballs races several fds; dispatch by the fd that fired.
         * The single-fd UNIX socket path uses c->fd directly.
         * On a completion loop the connect result is carried in `ready` (KL_EVENT_WRITE =
         * connected); the backend already resolved win/fail (SO_ERROR isn't preserved after a
         * failed io_uring connect), so trust the delivered result instead of re-reading it. */
        if (client_loop_is_completion(c)) {
            if (c->conn_racing)
                he_on_connect_result(c, fd, ready);
            else if (ready & KL_EVENT_WRITE)
                he_proceed_after_connect(c);
            else { c->error = KL_ERR_CONNECT; async_complete_error(c); }
        } else if (c->conn_racing) {
            he_on_writable(c, fd);
        } else {
            async_handle_connecting(c);
        }
        break;
    case KL_HTTP_CLIENT_PROXY_CONNECTING:
        async_handle_proxy_connecting(c);
        break;
    case KL_HTTP_CLIENT_PROXY_HANDSHAKE:
        async_handle_proxy_handshake(c);
        break;
    case KL_HTTP_CLIENT_TLS_HANDSHAKE:
        async_handle_tls_handshake(c);
        break;
    case KL_HTTP_CLIENT_SENDING:
        async_handle_sending(c);
        break;
    case KL_HTTP_CLIENT_SENDING_STREAM:
        async_handle_sending_stream(c);
        break;
    case KL_HTTP_CLIENT_RECEIVING:
        async_handle_receiving(c);
        break;
    case KL_HTTP_CLIENT_DONE:
        break;
    }
}

/* ── Completion helpers ──────────────────────────────────────────── */

/* A HEAD response has no body whatever its framing headers say. Tell the parser; one that cannot be
 * told would take the missing body for a truncation at end of stream, so fall back to the status
 * rule there instead. */
static void client_note_head(KlHttpClient *c, const char *method)
{
    if (strlen(method) != 4 || memcmp(method, "HEAD", 4) != 0)   /* freestanding: mem* + strlen */
        return;
    if (c->parser->expect_no_body)
        c->parser->expect_no_body(c->parser);
    else
        c->eof_rule_status_only = 1;
}

static void async_complete_success(KlHttpClient *c)
{
    he_cancel_timers(c);
    cli_cancel_done_timer(c);
    cli_cancel_recv_timers(c);

    /* A pooled connection goes back to its pool unless it is not reusable: bytes followed the
     * response, or it ended at end of stream (the server closed, so the connection is dead whatever
     * its headers said), or the server asked to close it. */
    client_release_transport(c, c->conn_reusable && !kl_internal_http_client_server_wants_close(&c->resp));

    if (c->request_buf) {
        kl_free(c->alloc, c->request_buf, c->request_len);
        c->request_buf = NULL;
    }
    if (c->parser) {
        c->parser->destroy(c->parser);
        c->parser = NULL;
    }

    /* Decompress buffered response body if applicable. A failure fails the request: never a
     * "success" carrying a body still encoded, or larger than max_response_size. */
    KlError derr = KL_ERR_NONE;
    if (!c->decomp_wrap) {
        int drc = kl_internal_http_client_decompress_response_body(&c->resp, c->decompress_cfg, c->max_resp);
        if (drc == -2) derr = KL_ERR_TOO_LARGE;
        else if (drc < 0) derr = KL_ERR_COMPRESS;
    } else if (c->decomp_wrap->failed) {
        derr = KL_ERR_COMPRESS;
    }

    c->state = KL_HTTP_CLIENT_DONE;
    c->error = derr;
    if (c->on_done)
        c->on_done(c, c->user_data);
}

static void async_deferred_error(void *user_data)
{
    KlHttpClient *c = user_data;
    c->done_timer = -1;
    if (c->state == KL_HTTP_CLIENT_DONE) return;   /* already completed: exactly one on_done */
    c->done_deferred = 1;
    async_complete_error(c);   /* the loop tick, not the connect op, is now on the stack */
}

static void async_complete_error(KlHttpClient *c)
{
    /* The connect op's terminal dispatch is on the stack while it is DONE but not yet detached: a
     * DNS or connect failure reaches here from cli_co_on_done, and a TLS setup failure from he_win,
     * both inside co_terminal. The user's on_done may free the client, and with it the connect op
     * that frame is still using (and an owned resolver, from inside its own callback). So complete
     * on the next loop tick instead, where nothing of the connect phase is on the stack. */
    if (!c->done_deferred &&
        kl_connect_op_state(&c->connect_op) == KL_CONNECT_OP_STATE_DONE) {
        /* Retire the request deadline BEFORE scheduling its replacement. Every request reserves
         * that timer before starting asynchronous work, so this releases a heap slot and the deferred completion
         * needs no allocation, even when the heap is full and its allocator now fails. A fired
         * deadline likewise already released its slot. Never invoke on_done from this frame: it
         * may free the client and its connect op while co_terminal still borrows them. */
        he_cancel_timers(c);
        cli_cancel_recv_timers(c);   /* nothing may drive the receive of a failing request again */
        if (c->done_timer < 0)
            c->done_timer = kl_timer_add(c->ev_ctx, 0, async_deferred_error, c);
        return;
    }
    he_cancel_timers(c);
    cli_cancel_done_timer(c);
    cli_cancel_recv_timers(c);
    /* A failed request never returns its connection to a pool. A request that fails while
     * connecting (its deadline, say) releases its pending connect operation here. */
    client_release_transport(c, 0);

    if (c->request_buf) {
        kl_free(c->alloc, c->request_buf, c->request_len);
        c->request_buf = NULL;
    }
    if (c->parser) {
        c->parser->destroy(c->parser);
        c->parser = NULL;
    }

    /* Free proxy buffers */
    if (c->connect_buf) {
        kl_free(c->alloc, c->connect_buf, c->connect_len);
        c->connect_buf = NULL;
    }
    if (c->proxy_recv) {
        kl_free(c->alloc, c->proxy_recv, KL_PROXY_RESPONSE_MAX);
        c->proxy_recv = NULL;
    }

    c->state = KL_HTTP_CLIENT_DONE;
    /* error already set by caller; fallback if not set */
    if (c->error == KL_ERR_NONE)
        c->error = KL_ERR_IO;
    if (c->on_done)
        c->on_done(c, c->user_data);
}

/* ── Async public API ────────────────────────────────────────────── */

/* True iff a caller-supplied resolver is usable: `resolve` and `cancel` (resolver.h requires both).
 * Without cancel, a request that times out, or is cancelled or freed, while resolving cannot stop
 * the resolution, and the resolver's later callback reaches a freed client. A borrowed resolver's
 * `destroy` is never called by Keel. A malformed table is rejected at acceptance as bad input,
 * rather than being presented later as a DNS lookup failure. */
static int client_resolver_valid(const KlResolver *r) {
    return r && r->resolve && r->cancel;
}

/* Choose the socket provider for one client: the configured one, else the ctx's own; on a
 * completion loop the backend's native overlapped provider when that one is incompatible, so a
 * completion backend is a drop-in for the client too (the event axis stays masked). The async
 * client's loop must be able to drive the provider's handles: an incoherent pairing is refused up
 * front. The choice is the client's alone (*out): the caller's shared ctx is only read, never
 * written, so neither another client nor a server on the same ctx is moved onto this provider,
 * whether this start succeeds or fails. Returns 0, or -1 when refused. */
static int client_select_provider(const KlEventCtx *ev_ctx, const KlHttpClientConfig *cfg,
                                  const KlSocketProvider **out)
{
    unsigned caps = kl_internal_event_caps(&ev_ctx->loop);
    const KlSocketProvider *sp = (cfg && cfg->sockets) ? cfg->sockets : ev_ctx->sockets;
    if (!kl_internal_caps_compatible(caps, sp)) {
        const struct KlSocketProvider *np = kl_internal_event_native_provider(&ev_ctx->loop);
        if (np && kl_socket_provider_ops_valid(np)) sp = np;
    }
    if (!kl_internal_caps_compatible(caps, sp))
        return -1;
    *out = sp;
    return 0;
}

KlHttpClient *kl_http_client_start_s(KlEventCtx *ev_ctx, KlAllocator *alloc,
                              const KlHttpClientConfig *cfg,
                              const char *method, const char *url_str,
                              const KlHttpClientHeader *headers, int num_headers,
                              const char *body, size_t body_len,
                              const KlHttpClientStreamCfg *stream,
                              KlHttpClientDoneFn on_done, void *user_data)
{
    if (!ev_ctx || !kl_allocator_ops_valid(alloc) || !method || !url_str)
        return NULL;   /* NULL/malformed allocator is invalid on the async path (no default) */
    if (num_headers < 0 || num_headers > KL_HTTP_CLIENT_MAX_REQ_HEADERS)
        return NULL;
    if (num_headers > 0 && !headers)
        return NULL;
    /* A malformed socket provider (non-NULL, NULL ops) would fault the client's
     * kl_sock_* I/O; reject before allocating anything. NULL = built-in default. */
    if (cfg && !kl_socket_provider_ops_valid(cfg->sockets))
        return NULL;
    /* A malformed caller-supplied resolver (no resolve op) is bad input, not a DNS
     * failure: reject it here rather than letting it surface later as KL_ERR_DNS. */
    if (cfg && cfg->resolver && !client_resolver_valid(cfg->resolver))
        return NULL;

    KlUrl parsed;
    if (kl_url_parse(url_str, &parsed) != 0)
        return NULL;
    /* UNIX socket target: no host/port. Normalize the Host header to
     * "localhost" so all request building works unchanged; the connect
     * (below) goes to parsed.unix_path, bypassing DNS. Proxy is incompatible. */
    if (parsed.is_unix) {
        if (cfg && cfg->proxy && cfg->proxy->host)
            return NULL;
        parsed.host = "localhost";
        parsed.host_len = 9;
    }

    KlTlsConfig *tls_cfg = cfg ? cfg->tls : NULL;
    /* Fail closed: a TLS config with no factory cannot secure the connection. */
    if (parsed.is_https && (!tls_cfg || !tls_cfg->factory))
        return NULL;
    if (!parsed.is_https)
        tls_cfg = NULL;

    size_t max_resp = (cfg && cfg->max_response_size > 0) ? cfg->max_response_size
                                                            : (size_t)KL_HTTP_CLIENT_DEFAULT_MAX_RESP;

    /* Proxy routing */
    const KlHttpProxyConfig *proxy = cfg ? cfg->proxy : NULL;
    int is_proxied = (proxy && proxy->host);
    if (is_proxied && proxy->auth && kl_internal_http_client_has_crlf(proxy->auth, strlen(proxy->auth)))
        return NULL;   /* credentials with a line break would inject header lines */
    int is_tunnel = is_proxied && parsed.is_https;

    /* For HTTPS through proxy: tls_cfg stays set (used after CONNECT),
     * but we don't do TLS on initial connect to proxy */

    /* Build absolute-form URL for HTTP forwarding through proxy */
    char abs_url_buf[KL_HTTP_CLIENT_REQ_BUF_SIZE];
    const char *absolute_url = NULL;
    if (is_proxied && !parsed.is_https) {
        if (parsed.host_len >= KL_HTTP_CLIENT_HOSTNAME_MAX)
            return NULL;

        const char *path = (parsed.path_len > 0) ? parsed.path : "/";
        int path_len = (parsed.path_len > 0) ? (int)parsed.path_len : 1;

        /* "http://<authority><path>": the authority brackets an IPv6 literal and carries a
         * non-default port, built with bounded, locale-free append helpers. */
        char authority[KL_HTTP_CLIENT_HOSTNAME_MAX + 16];
        int alen = kl_internal_http_client_authority(&parsed, authority, sizeof authority);
        size_t n = 0;
        if (alen < 0 ||
            kl_internal_buf_append(abs_url_buf, sizeof(abs_url_buf), &n, "http://") != 0 ||
            kl_internal_buf_append_n(abs_url_buf, sizeof(abs_url_buf), &n, authority, (size_t)alen) != 0)
            return NULL;
        if (kl_internal_buf_append_n(abs_url_buf, sizeof(abs_url_buf), &n, path,
                            (size_t)path_len) != 0)
            return NULL;
        absolute_url = abs_url_buf;
    }

    /* Build request buffer: headers-only for streaming, full for buffered */
    size_t req_len = 0;
    char *req_buf;
    /* A plain-HTTP request through a proxy carries the proxy credentials itself (a CONNECT tunnel
     * carries them on the CONNECT instead). */
    KlHttpClientHeader *hdrs_owned = NULL;
    int nh = num_headers;
    const KlHttpClientHeader *hdrs = headers;
    if (absolute_url && proxy->auth) {
        hdrs = kl_internal_http_client_with_proxy_auth(alloc, headers, num_headers, proxy->auth,
                                              &hdrs_owned, &nh);
        if (!hdrs)
            return NULL;
    }
    if (stream && stream->body_read) {
        req_buf = kl_internal_http_client_build_request_headers_only(alloc, method, &parsed,
                                               hdrs, nh, &req_len, 0,
                                               absolute_url);
    } else {
        req_buf = kl_internal_http_client_build_request(alloc, method, &parsed,
                                 hdrs, nh, body, body_len,
                                 &req_len, 0, absolute_url);
    }
    if (hdrs_owned)
        kl_free(alloc, hdrs_owned, (size_t)nh * sizeof(KlHttpClientHeader));
    if (!req_buf)
        return NULL;

    /* Copy hostname for SNI (always the target host, not the proxy) */
    char host_buf[KL_HTTP_CLIENT_HOSTNAME_MAX];
    if (parsed.host_len >= sizeof(host_buf)) {
        kl_free(alloc, req_buf, req_len);
        return NULL;
    }
    memcpy(host_buf, parsed.host, parsed.host_len);
    host_buf[parsed.host_len] = '\0';

    /* Allocate client */
    KlHttpClient *c = kl_malloc(alloc, sizeof(KlHttpClient));
    if (!c) {
        kl_free(alloc, req_buf, req_len);
        return NULL;
    }
    memset(c, 0, sizeof(*c));

    c->fd = KL_INVALID_SOCKET;
    c->ev_ctx = ev_ctx;
    if (client_select_provider(ev_ctx, cfg, &c->sockets) < 0) {
        kl_free(alloc, req_buf, req_len);
        kl_free(alloc, c, sizeof(KlHttpClient));
        return NULL;
    }
    c->alloc = alloc;
    c->tls_cfg = is_tunnel ? tls_cfg : NULL;  /* only for CONNECT tunnels */
    c->request_buf = req_buf;
    c->request_len = req_len;
    c->request_sent = 0;
    c->on_done = on_done;
    c->user_data = user_data;
    memcpy(c->host_buf, host_buf, parsed.host_len + 1);

    /* Happy Eyeballs / deadline timer state (timer ids: -1 = unset). */
    c->conn_delay_timer = -1;
    c->deadline_timer = -1;
    c->done_timer = -1;
    c->resume_timer = -1;
    c->recv_timer = -1;
    c->timeout_ms = (cfg && cfg->timeout_ms > 0) ? cfg->timeout_ms
                                                 : KL_HTTP_CLIENT_DEFAULT_TIMEOUT_MS;
    c->connect_delay_ms = (cfg && cfg->connect_attempt_delay_ms > 0)
                              ? cfg->connect_attempt_delay_ms
                              : KL_HTTP_CLIENT_CONNECT_ATTEMPT_DELAY_MS;

    /* Proxy state */
    c->is_proxied = is_proxied;
    c->is_tunnel = is_tunnel;
    c->target_port = (uint16_t)parsed.port;
    c->proxy_auth = (proxy && proxy->auth) ? proxy->auth : NULL;

    /* Non-tunnel direct connections still need tls_cfg */
    if (!is_proxied)
        c->tls_cfg = tls_cfg;

    /* Response decompression config */
    KlDecompressConfig *dcfg = cfg ? cfg->decompress : NULL;
    c->decompress_cfg = dcfg;
    c->max_resp = max_resp;

    /* Request streaming */
    if (stream && stream->body_read) {
        c->body_read = stream->body_read;
        c->stream_user_data = stream->user_data;
    }

    /* Create response parser (streaming or buffered). Streaming callbacks reach the caller
     * through the client's trampolines (cli_on_*), behind the decompressor when there is one. */
    if (stream && stream->on_body) {
        c->user_on_body = stream->on_body;
        c->user_on_headers = stream->on_headers;
        c->user_on_complete = stream->on_complete;
        c->stream_user_data = stream->user_data;
        /* Its own receive buffer: the unparsed rest of a read survives a pause there. */
        c->rbuf = kl_malloc(alloc, KL_HTTP_CLIENT_RECV_BUF_SIZE);
        if (!c->rbuf) {
            kl_free(alloc, req_buf, req_len);
            kl_free(alloc, c, sizeof(KlHttpClient));
            return NULL;
        }
        /* Wrap streaming callbacks with decompression if configured */
        if (dcfg && dcfg->factory) {
            DecompStreamWrap *w = kl_malloc(alloc, sizeof(DecompStreamWrap));
            if (!w) {
                kl_free(alloc, c->rbuf, KL_HTTP_CLIENT_RECV_BUF_SIZE);
                kl_free(alloc, req_buf, req_len);
                kl_free(alloc, c, sizeof(KlHttpClient));
                return NULL;
            }
            memset(w, 0, sizeof(*w));
            w->user_on_body = cli_on_body;
            w->user_on_headers = cli_on_headers;
            w->user_on_complete = cli_on_complete;
            w->user_data = c;
            w->dcfg = dcfg;
            w->max = max_resp;
            w->ds.alloc = alloc;
            w->pausable = 1;
            c->decomp_wrap = w;

            c->parser = kl_http1_response_parser_llhttp_s(max_resp, alloc,
                                                      kl_internal_http_client_decomp_on_body,
                                                      kl_internal_http_client_decomp_on_headers,
                                                      kl_internal_http_client_decomp_on_complete,
                                                      w);
        } else {
            c->parser = kl_http1_response_parser_llhttp_s(max_resp, alloc,
                                                      cli_on_body, cli_on_headers,
                                                      cli_on_complete, c);
        }
    } else {
        c->parser = kl_http1_response_parser_llhttp(max_resp, alloc);
    }
    if (!c->parser) {
        if (c->decomp_wrap) {
            kl_free(alloc, c->decomp_wrap, sizeof(DecompStreamWrap));
        }
        if (c->rbuf)
            kl_free(alloc, c->rbuf, KL_HTTP_CLIENT_RECV_BUF_SIZE);
        kl_free(alloc, req_buf, req_len);
        kl_free(alloc, c, sizeof(KlHttpClient));
        return NULL;
    }
    client_note_head(c, method);

    /* UNIX socket: connect directly, bypassing DNS resolution entirely. */
    if (parsed.is_unix) {
        KlSockAddr un;
        if (kl_sockaddr_from_unix(&un, parsed.unix_path) != 0 ||
            start_connect(c, &un) < 0) {
            c->parser->destroy(c->parser);
            if (c->decomp_wrap)
                kl_free(alloc, c->decomp_wrap, sizeof(DecompStreamWrap));
            if (c->rbuf)
                kl_free(alloc, c->rbuf, KL_HTTP_CLIENT_RECV_BUF_SIZE);
            kl_free(alloc, req_buf, req_len);
            kl_free(alloc, c, sizeof(KlHttpClient));
            return NULL;
        }
        if (he_arm_deadline(c) < 0) { kl_http_client_free(c); return NULL; }
        return c;
    }

    /* DNS resolution: resolve proxy host when proxied, target host otherwise. The host itself is
     * taken from the persistent c->host_buf / borrowed proxy->host at the connect-op wiring below. */
    int resolve_port = is_proxied ? proxy->port : parsed.port;

    /* Async DNS resolver path (explicit, built-in default, or sync name resolution). */
    int res_owned = 0;
    KlResolver *resolver = client_pick_resolver(cfg, ev_ctx, c->sockets, &res_owned);
    if (resolver) {
        c->resolver = resolver;
        c->owns_resolver = res_owned;
        /* Persistent host for start_resolve: c->host_buf (already copied above) for the target, or
         * the borrowed proxy host (valid through the request) when proxied, no dangling local. */
        c->resolve_host = is_proxied ? proxy->host : c->host_buf;
        c->resolve_port = resolve_port;
        c->state = KL_HTTP_CLIENT_RESOLVING;
        /* Drive resolve + Happy Eyeballs via KlConnectOp (6C). kl_connect_op_start runs start_resolve
         * synchronously (which kicks resolver->resolve); a sync-completion-capable resolver may drive
         * the whole request to terminal inline. init/start are infallible (valid static hook table). */
        if (he_arm_deadline(c) < 0) { kl_http_client_free(c); return NULL; }
        kl_connect_op_init(&c->connect_op, &CLI_CONNECT_HOOKS, c);
        kl_connect_op_start(&c->connect_op);
        if (c->connect_start_failed) {
            he_cancel_timers(c);   /* the client is freed below: no timer may fire into it */
            /* resolver->resolve() could not start: the op retired terminal + detached with no user
             * callback. Free the client and report the start failure as a NULL return (contract). */
            if (res_owned)
                resolver->destroy(resolver);
            c->resolver = NULL;
            c->owns_resolver = 0;
            if (c->decomp_wrap)
                kl_free(alloc, c->decomp_wrap, sizeof(DecompStreamWrap));
            if (c->rbuf)
                kl_free(alloc, c->rbuf, KL_HTTP_CLIENT_RECV_BUF_SIZE);
            c->parser->destroy(c->parser);
            kl_free(alloc, req_buf, req_len);
            kl_free(alloc, c, sizeof(KlHttpClient));
            return NULL;
        }
        /* Otherwise: still RESOLVING (deferred; resolve_req stored by start_resolve) or the resolver
         * completed inline (op advanced/terminal, possibly firing on_done + taking ownership of c).
         * Both cases return c: the request is live or already completed via on_done. */
        return c;
    }

    /* Sync DNS fallback (blocking sync name resolution) */
    char dns_host_buf[KL_HTTP_CLIENT_HOSTNAME_MAX];
    if (is_proxied) {
        size_t phl = strlen(proxy->host);
        if (phl >= sizeof(dns_host_buf)) {
            if (c->decomp_wrap)
                kl_free(alloc, c->decomp_wrap, sizeof(DecompStreamWrap));
            if (c->rbuf)
                kl_free(alloc, c->rbuf, KL_HTTP_CLIENT_RECV_BUF_SIZE);
            c->parser->destroy(c->parser);
            kl_free(alloc, req_buf, req_len);
            kl_free(alloc, c, sizeof(KlHttpClient));
            return NULL;
        }
        memcpy(dns_host_buf, proxy->host, phl + 1);
    } else {
        memcpy(dns_host_buf, host_buf, parsed.host_len + 1);
    }

    KlSockAddr addrs[KL_RESOLVE_MAX_ADDRS];
    int naddr = 0;
    if (kl_resolve_sync(dns_host_buf, (uint16_t)resolve_port, SOCK_STREAM,
                        addrs, KL_RESOLVE_MAX_ADDRS, &naddr) != 0) {
        if (c->decomp_wrap)
            kl_free(alloc, c->decomp_wrap, sizeof(DecompStreamWrap));
        if (c->rbuf)
            kl_free(alloc, c->rbuf, KL_HTTP_CLIENT_RECV_BUF_SIZE);
        c->parser->destroy(c->parser);
        kl_free(alloc, req_buf, req_len);
        kl_free(alloc, c, sizeof(KlHttpClient));
        return NULL;
    }

    if (client_connect_resolved(c, addrs, naddr) < 0) {
        kl_http_client_free(c);
        return NULL;
    }
    return c;
}

KlHttpClient *kl_http_client_start(KlEventCtx *ev_ctx, KlAllocator *alloc,
                           const KlHttpClientConfig *cfg,
                           const char *method, const char *url_str,
                           const KlHttpClientHeader *headers, int num_headers,
                           const char *body, size_t body_len,
                           KlHttpClientDoneFn on_done, void *user_data)
{
    return kl_http_client_start_s(ev_ctx, alloc, cfg, method, url_str,
                              headers, num_headers, body, body_len,
                              NULL, on_done, user_data);
}

const KlHttpClientResponse *kl_http_client_response(const KlHttpClient *client)
{
    if (!client || client->error != KL_ERR_NONE)
        return NULL;
    return &client->resp;
}

int kl_http_client_error(const KlHttpClient *client)
{
    if (!client)
        return -1;
    return client->error != KL_ERR_NONE ? -1 : 0;
}

KlError kl_http_client_last_error(const KlHttpClient *client)
{
    if (!client)
        return KL_ERR_INVALID_ARG;
    return client->error;
}

void kl_http_client_cancel(KlHttpClient *client)
{
    if (!client)
        return;

    /* Abort the connect op (6C): cancels an in-flight resolve, drops every racing attempt socket
     * (cli_co_cancel_attempt), and disarms the Connection Attempt Delay: all exactly once. */
    kl_connect_op_cancel(&client->connect_op);
    /* The overall request deadline is client-owned (not a connect-op timer); cancel it here. */
    he_cancel_timers(client);
    /* A deferred error completion must not fire into a cancelled (or freed) client, nor a pause
     * continuation: cancellation takes precedence over a pause. */
    cli_cancel_done_timer(client);
    cli_cancel_recv_timers(client);

    /* The request's own connection, including a single-fd completion connect still in flight (the
     * racing attempts were already dropped by kl_connect_op_cancel above). */
    client_release_transport(client, 0);

    client->state = KL_HTTP_CLIENT_DONE;
    if (client->error == KL_ERR_NONE)
        client->error = KL_ERR_IO;
}

void kl_http_client_free(KlHttpClient *client)
{
    if (!client)
        return;

    /* Cancel if still in-flight (cancels any pending resolve_req first). */
    if (client->state != KL_HTTP_CLIENT_DONE)
        kl_http_client_cancel(client);
    cli_cancel_done_timer(client);   /* never fire into the freed client, whatever the state */
    cli_cancel_recv_timers(client);

    /* Destroy the auto-created resolver (after any resolve_req was cancelled). */
    if (client->owns_resolver && client->resolver) {
        client->resolver->destroy(client->resolver);
        client->resolver = NULL;
        client->owns_resolver = 0;
    }

    if (client->request_buf) {
        kl_free(client->alloc, client->request_buf, client->request_len);
        client->request_buf = NULL;
    }

    if (client->parser) {
        client->parser->destroy(client->parser);
        client->parser = NULL;
    }

    kl_http_client_response_free(&client->resp);

    if (client->decomp_wrap) {
        kl_internal_http_client_decomp_release(client->decomp_wrap);   /* session + paused output */
        kl_free(client->alloc, client->decomp_wrap, sizeof(DecompStreamWrap));
        client->decomp_wrap = NULL;
    }
    if (client->rbuf) {
        kl_free(client->alloc, client->rbuf, KL_HTTP_CLIENT_RECV_BUF_SIZE);
        client->rbuf = NULL;
    }

    /* Free proxy buffers */
    if (client->connect_buf) {
        kl_free(client->alloc, client->connect_buf, client->connect_len);
        client->connect_buf = NULL;
    }
    if (client->proxy_recv) {
        kl_free(client->alloc, client->proxy_recv, KL_PROXY_RESPONSE_MAX);
        client->proxy_recv = NULL;
    }

    KlAllocator *alloc = client->alloc;
    kl_free(alloc, client, sizeof(KlHttpClient));
}

/* ══════════════════════════════════════════════════════════════════════
 * Pooled async client API: connection pool integration
 * ══════════════════════════════════════════════════════════════════════ */

KlHttpClient *kl_http_client_start_pooled(KlHttpClientPool *pool,
                                   KlEventCtx *ev_ctx, KlAllocator *alloc,
                                   const KlHttpClientConfig *cfg,
                                   const char *method, const char *url_str,
                                   const KlHttpClientHeader *headers, int num_headers,
                                   const char *body, size_t body_len,
                                   KlHttpClientDoneFn on_done, void *user_data)
{
    if (!pool || !ev_ctx || !kl_allocator_ops_valid(alloc) || !method || !url_str)
        return NULL;   /* NULL/malformed allocator is invalid on the async path (no default) */
    if (num_headers < 0 || num_headers > KL_HTTP_CLIENT_MAX_REQ_HEADERS)
        return NULL;
    if (num_headers > 0 && !headers)
        return NULL;
    /* A malformed socket provider (non-NULL, NULL ops) would fault the client's
     * kl_sock_* I/O; reject before allocating anything. NULL = built-in default. */
    if (cfg && !kl_socket_provider_ops_valid(cfg->sockets))
        return NULL;
    /* A malformed caller-supplied resolver (no resolve op) is bad input, not a DNS
     * failure: reject it here rather than letting it surface later as KL_ERR_DNS. */
    if (cfg && cfg->resolver && !client_resolver_valid(cfg->resolver))
        return NULL;

    KlUrl parsed;
    if (kl_url_parse(url_str, &parsed) != 0)
        return NULL;
    /* UNIX sockets are not pooled (no host:port key), and neither are proxied requests (the pool is
     * keyed by the target and connects to it directly, which would silently bypass the proxy):
     * start a normal non-pooled async request, which honours cfg->proxy. */
    if (parsed.is_unix || (cfg && cfg->proxy)) {
        return kl_http_client_start_s(ev_ctx, alloc, cfg, method, url_str,
                                 headers, num_headers, body, body_len,
                                 NULL, on_done, user_data);
    }

    KlTlsConfig *tls_cfg = cfg ? cfg->tls : NULL;
    int is_tls = parsed.is_https;
    /* Fail closed: a TLS config with no factory cannot secure the connection. */
    if (is_tls && (!tls_cfg || !tls_cfg->factory))
        return NULL;
    if (!is_tls)
        tls_cfg = NULL;

    size_t max_resp = (cfg && cfg->max_response_size > 0) ? cfg->max_response_size
                                                            : (size_t)KL_HTTP_CLIENT_DEFAULT_MAX_RESP;

    /* Build request buffer with keep-alive (pooled = no proxy in v1) */
    size_t req_len = 0;
    char *req_buf = kl_internal_http_client_build_request(alloc, method, &parsed,
                                   headers, num_headers, body, body_len,
                                   &req_len, 1, NULL);
    if (!req_buf)
        return NULL;

    /* Copy hostname for SNI + pool key */
    char host_buf[KL_HTTP_CLIENT_HOSTNAME_MAX];
    if (parsed.host_len >= sizeof(host_buf)) {
        kl_free(alloc, req_buf, req_len);
        return NULL;
    }
    memcpy(host_buf, parsed.host, parsed.host_len);
    host_buf[parsed.host_len] = '\0';

    /* Allocate client */
    KlHttpClient *c = kl_malloc(alloc, sizeof(KlHttpClient));
    if (!c) {
        kl_free(alloc, req_buf, req_len);
        return NULL;
    }
    memset(c, 0, sizeof(*c));
    c->done_timer = -1;
    c->resume_timer = -1;   /* no streaming here, but every terminal path cancels it */
    c->recv_timer = -1;

    c->fd = KL_INVALID_SOCKET;
    c->ev_ctx = ev_ctx;
    if (client_select_provider(ev_ctx, cfg, &c->sockets) < 0) {
        kl_free(alloc, req_buf, req_len);
        kl_free(alloc, c, sizeof(KlHttpClient));
        return NULL;
    }
    c->alloc = alloc;
    c->tls_cfg = tls_cfg;
    c->request_buf = req_buf;
    c->request_len = req_len;
    c->request_sent = 0;
    c->on_done = on_done;
    c->user_data = user_data;
    memcpy(c->host_buf, host_buf, parsed.host_len + 1);

    /* Happy Eyeballs / deadline timer state, as kl_http_client_start_s sets it (timer ids: -1 =
     * unset). Left at the memset's 0, every completion cancelled whichever timer held id 0, and the
     * request had no deadline at all. */
    c->conn_delay_timer = -1;
    c->deadline_timer = -1;
    c->timeout_ms = (cfg && cfg->timeout_ms > 0) ? cfg->timeout_ms
                                                 : KL_HTTP_CLIENT_DEFAULT_TIMEOUT_MS;
    c->connect_delay_ms = (cfg && cfg->connect_attempt_delay_ms > 0)
                              ? cfg->connect_attempt_delay_ms
                              : KL_HTTP_CLIENT_CONNECT_ATTEMPT_DELAY_MS;

    /* Pool integration */
    c->pool = pool;
    c->pool_port = parsed.port;
    c->pool_is_tls = is_tls;

    /* Response decompression config */
    c->decompress_cfg = cfg ? cfg->decompress : NULL;
    c->max_resp = max_resp;

    /* Create response parser */
    c->parser = kl_http1_response_parser_llhttp(max_resp, alloc);
    if (!c->parser) {
        kl_free(alloc, req_buf, req_len);
        kl_free(alloc, c, sizeof(KlHttpClient));
        return NULL;
    }
    client_note_head(c, method);

    /* Try pool acquire */
    KlHttpClientPoolConn pconn;
    memset(&pconn, 0, sizeof(pconn));
    pconn.fd = -1;
    int acq = kl_internal_http_client_pool_acquire_sp(pool, c->sockets, host_buf, parsed.port, tls_cfg,
                                             NULL, 0, &pconn);

    /* An externally authenticated transport only promises provider setup before
     * handshake. Retire a raw session rather than install a new borrowed facade
     * after authentication. Framework-owned observers were bound before their
     * handshake and may be reused; a raw provider without a setter keeps its
     * legacy route. Destruction precedes close and never retries unknown TLS IO. */
    if (acq == 0 && (!kl_internal_tls_observer_reusable(pconn.tls, c->sockets) ||
        (pconn.tls && pconn.tls->set_socket_provider && !kl_internal_tls_observer_is(pconn.tls)))) {
        pconn.tls->destroy(pconn.tls);
        pconn.tls = NULL;
        kl_internal_http_client_pool_discard_sp(c->sockets, &pconn);
        acq = 1;
    }
    if (acq == 0) {
        /* Pool hit: skip connect + TLS, go straight to sending */
        c->fd = pconn.fd;
        c->tls = pconn.tls;
        c->pool_conn = pconn;
        c->state = KL_HTTP_CLIENT_SENDING;
        c->tls = kl_internal_tls_observer_wrap(c->tls, c->sockets, c->alloc);
        c->pool_conn.tls = c->tls;
        pconn.tls = c->tls;
        if (c->pool_is_tls && !c->tls) { kl_http_client_free(c); return NULL; }

        if (kl_watcher_add(ev_ctx, c->fd, KL_EVENT_WRITE, async_on_event, c) != 0) {
            c->fd = KL_INVALID_SOCKET;
            c->tls = NULL;
            kl_internal_http_client_pool_discard_sp(c->sockets, &pconn);
            if (c->decomp_wrap)
                kl_free(alloc, c->decomp_wrap, sizeof(DecompStreamWrap));
            if (c->rbuf)
                kl_free(alloc, c->rbuf, KL_HTTP_CLIENT_RECV_BUF_SIZE);
            c->parser->destroy(c->parser);
            kl_free(alloc, req_buf, req_len);
            kl_free(alloc, c, sizeof(KlHttpClient));
            return NULL;
        }
        if (he_arm_deadline(c) < 0) { kl_http_client_free(c); return NULL; }
        return c;
    }

    /* Pool miss: normal connect flow */
    int res_owned = 0;
    KlResolver *resolver = client_pick_resolver(cfg, ev_ctx, c->sockets, &res_owned);
    if (resolver) {
        c->resolver = resolver;
        c->owns_resolver = res_owned;
        c->resolve_host = c->host_buf;   /* persistent copy (set above); no dangling local */
        c->resolve_port = parsed.port;
        c->state = KL_HTTP_CLIENT_RESOLVING;
        /* Drive resolve + Happy Eyeballs via KlConnectOp (6C), same as the non-streaming path:
         * kl_connect_op_start runs start_resolve (kicks resolver->resolve) synchronously; a
         * start failure retires cleanly + returns NULL, an inline completion advances the op. */
        if (he_arm_deadline(c) < 0) { kl_http_client_free(c); return NULL; }
        kl_connect_op_init(&c->connect_op, &CLI_CONNECT_HOOKS, c);
        kl_connect_op_start(&c->connect_op);
        if (c->connect_start_failed) {
            he_cancel_timers(c);   /* the client is freed below: no timer may fire into it */
            if (res_owned)
                resolver->destroy(resolver);
            c->resolver = NULL;
            c->owns_resolver = 0;
            if (c->decomp_wrap)
                kl_free(alloc, c->decomp_wrap, sizeof(DecompStreamWrap));
            if (c->rbuf)
                kl_free(alloc, c->rbuf, KL_HTTP_CLIENT_RECV_BUF_SIZE);
            c->parser->destroy(c->parser);
            kl_free(alloc, req_buf, req_len);
            kl_free(alloc, c, sizeof(KlHttpClient));
            return NULL;
        }
        return c;                 /* deferred (RESOLVING) or inline-completed: both return c */
    }

    /* Sync DNS fallback (blocking name resolution → KlSockAddr) */
    KlSockAddr addrs[KL_RESOLVE_MAX_ADDRS];
    int naddr = 0;
    if (kl_resolve_sync(host_buf, (uint16_t)parsed.port, SOCK_STREAM,
                        addrs, KL_RESOLVE_MAX_ADDRS, &naddr) != 0) {
        if (c->decomp_wrap)
            kl_free(alloc, c->decomp_wrap, sizeof(DecompStreamWrap));
        if (c->rbuf)
            kl_free(alloc, c->rbuf, KL_HTTP_CLIENT_RECV_BUF_SIZE);
        c->parser->destroy(c->parser);
        kl_free(alloc, req_buf, req_len);
        kl_free(alloc, c, sizeof(KlHttpClient));
        return NULL;
    }

    if (client_connect_resolved(c, addrs, naddr) < 0) {
        kl_http_client_free(c);
        return NULL;
    }
    return c;
}

/* Every object type this file places in memory obtained from a KlAllocator. */
KL_STATIC_ASSERT_ALLOC_ALIGN(DecompStreamWrap);
KL_STATIC_ASSERT_ALLOC_ALIGN(KlHttpClient);
