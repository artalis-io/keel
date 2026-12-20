/*
 * datagram_open.c: the provider-neutral datagram socket-preparation helper.
 *
 * A standalone function that does the datagram socket create/configure/bind prep with per-step error
 * cleanup, but WITHOUT the send/receive machine and WITHOUT the completion-loop association
 * (kl_datagram_init owns that). It is transport INFRASTRUCTURE: it legitimately creates and binds a
 * platform datagram socket through the socket seam, exactly like listener.c / connect_op.c, so it
 * lives below the Tier-1 facade (datagram.c) and is on the TIER1_INFRA allowlist. See
 * src/datagram_open.h for the ownership-handoff contract and docs/archive/designs/datagram_consolidation_design.md §2.
 */

#include "datagram_open.h"

#include <keel/datagram.h>   /* KlDatagramSocketConfig + KlDatagramOps: the provider datagram data-plane (configure) */
#include <keel/sockaddr.h>   /* kl_sockaddr_parse / kl_sockaddr_family / KL_AF_INET6 */

#include "socket.h"          /* seam: kl_sock_socket/_bind/_close/_set_*, KlSocketProvider, kl_sockdef_dgram
                              *       (transitively supplies SOCK_DGRAM / AF_INET / AF_INET6 via sockcompat.h) */

int kl_internal_datagram_open(const struct KlSocketProvider *sockets,
                     const struct KlDatagramSocketConfig *cfg,
                     KlDatagramPrep *out) {
    const KlDatagramOps *dg;
    void *sp_ctx;
    int family;
    KlSockAddr bind_sa;
    int have_bind = 0;
    int bind_required = 0;   /* the CALLER asked for this address; a failure is fatal */

    if (!out)
        return -1;   /* the fd is returned through out; nothing to do without it */
    out->fd = KL_INVALID_SOCKET;
    out->rx_caps = 0;
    out->err = KL_ERR_INVALID_ARG;   /* default: the early-reject (bad-arg) reason */

    if (!cfg)
        return -1;   /* nothing created; the caller reclaims nothing */

    /* The datagram data-plane the provider supplies. NULL sockets = the built-in default provider (its
     * default datagram ops), mirroring the datagram initializer's NULL handling. Reject BEFORE creating an fd a
     * provider that either has no datagram vtable OR a partial one missing the required configure() op:
     * a partial vtable would otherwise crash at the configure() call. */
    dg = sockets ? sockets->dgram : kl_sockdef_dgram();
    sp_ctx = sockets ? sockets->context : NULL;
    if (!dg || !dg->configure)
        return -1;   /* KL_ERR_INVALID_ARG: no/partial datagram data-plane */

    /* Resolve family + optional bind address. A bind address is numeric (no DNS), so this stays pure
     * and works on lwIP too; its family wins. */
    family = cfg->family;
    if (cfg->bind_addr) {
        if (kl_sockaddr_parse(&bind_sa, cfg->bind_addr, cfg->bind_port) != 0)
            return -1;   /* KL_ERR_INVALID_ARG: bad bind address; nothing created */
        family = (kl_sockaddr_family(&bind_sa) == KL_AF_INET6) ? AF_INET6 : AF_INET;
        have_bind = 1;
        bind_required = 1;
    } else if (family != AF_INET && family != AF_INET6) {
        family = AF_INET;
    }

    /* No bind address given: bind the WILDCARD on an ephemeral port anyway. An unbound UDP socket
     * resolves to exactly that on first use, so this changes no observable behaviour, but it removes
     * a real difference between the axes: POSIX lets a receive wait on an unbound socket, while
     * Windows refuses a POSTED receive on one with WSAEINVAL. A completion-mode kl_datagram_recv_start
     * therefore failed on IOCP for any caller that wanted an ephemeral source port (the built-in DNS
     * resolver is one), while the readiness path worked because it only polls for readability and the
     * first send binds implicitly. Doing it here keeps the fix in the shared prep step rather than in
     * a Windows branch or in each caller. A parse failure leaves the socket unbound, as before. */
    if (!have_bind &&
        kl_sockaddr_parse(&bind_sa, (family == AF_INET6) ? "::" : "0.0.0.0", 0) == 0)
        have_bind = 1;

    /* 1. create */
    out->fd = kl_sock_socket(sockets, family, SOCK_DGRAM, 0);
    if (!kl_handle_valid(out->fd)) {
        out->fd = KL_INVALID_SOCKET;   /* nothing to close */
        out->err = KL_ERR_SOCKET;
        return -1;
    }

    /* 2. cloexec (best-effort) + nonblocking (required) */
    kl_sock_set_cloexec(sockets, out->fd);
    if (kl_sock_set_nonblocking(sockets, out->fd) < 0) {
        out->err = KL_ERR_SOCKET;
        goto fail_close;
    }

    /* 3. provider datagram socket-option setup (reuse/bufs, broadcast/TOS/multicast, per-datagram
     *    capture). Best-effort and folded into one call before bind (best-effort), which never
     *    fails here. Its return value is the bitmask of KL_DGRAM_RX_* capture options the kernel
     *    accepted; surface it (it cannot be reconstructed later). */
    out->rx_caps = dg->configure(sp_ctx, out->fd, family, cfg);

    /* 4. bind (the requested address, or the wildcard ephemeral default above) */
    if (have_bind && kl_sock_bind(sockets, out->fd, &bind_sa) < 0 && bind_required) {
        out->err = KL_ERR_BIND;
        goto fail_close;
    }
    /* An implicit wildcard bind is BEST EFFORT: a provider with no bind concept (lwIP raw, EFI) must
     * keep working exactly as before, so only a bind the caller actually asked for is fatal. */

    out->err = KL_ERR_NONE;
    return 0;   /* out->fd prepared + (optionally) bound; ownership transfers to the caller */

fail_close:
    /* A post-create step failed: close the fd we own so the caller reclaims nothing. */
    kl_sock_close(sockets, out->fd);
    out->fd = KL_INVALID_SOCKET;
    out->rx_caps = 0;
    return -1;
}
