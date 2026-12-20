/*
 * socket_dgram_win.c: the Winsock datagram data-plane (KlDatagramOps) for the
 * built-in Winsock socket provider. Primitive-only: every op takes (ctx, fd, …) and
 * speaks KlSockAddr, with no datagram machine state: the send-queue walk, delivery,
 * and interest tracking stay in the datagram core, which dispatches through
 * KlSocketProvider.dgram.
 *
 * Winsock has no recvmmsg/sendmmsg batching, no UDP GSO, and no UDP GRO, so the
 * batch ops are NULL (the datagram core uses the per-datagram loop) and send_gso reports
 * unsupported. The WSARecvMsg/WSARecvFrom recv always attaches a control buffer
 * and parses opportunistically, so the primitive needs no per-socket capture flags.
 */

#include <keel/datagram.h>     /* KlDatagramSocketConfig (configure) + KlDatagramOps */
#include <keel/socket.h>
#include "sockaddr_native.h"   /* KlSockAddr <-> Winsock sockaddr at the boundary */
#include "udp_cmsg_win.h"
#include "sockcompat.h"        /* kl_internal_wsa_set_errno: the seam's Winsock errno translation */
#include "platform_socket.h"   /* kl_internal_plat_socket_runtime_init: the PAL socket-runtime invariant */      /* kl_internal_udp_win_get_recvmsg / kl_internal_udp_win_parse_local (shared w/ IOCP) */

#include <windows.h>
#include <mswsock.h>           /* WSAID_WSASENDMSG, LPFN_WSASENDMSG */
#include <ws2tcpip.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>

/* TX control buffer: a source-pin pktinfo cmsg + a TOS/Traffic-Class cmsg. */
#define DGRAM_TX_CMSG_SPACE (WSA_CMSG_SPACE(sizeof(IN6_PKTINFO)) + WSA_CMSG_SPACE(sizeof(int)))

#if !defined(IPV6_JOIN_GROUP) && defined(IPV6_ADD_MEMBERSHIP)
#define IPV6_JOIN_GROUP  IPV6_ADD_MEMBERSHIP
#define IPV6_LEAVE_GROUP IPV6_DROP_MEMBERSHIP
#endif

/* ── Extension fetch + errno + cmsg helpers (self-contained statics) ────── */

/* Shared with the IOCP backend (udp_cmsg_win.c): one cached WSASendMsg fetch, no drift. */
static LPFN_WSASENDMSG dgram_get_sendmsg(SOCKET s) { return kl_internal_udp_win_get_sendmsg(s); }

/* WSAEWOULDBLOCK -> EWOULDBLOCK (the datagram core queues); anything else through the seam's Winsock
 * errno translation, so a send refused for one datagram (WSAENETUNREACH, WSAEACCES, WSAENOBUFS, ...)
 * keeps its identity for the per-datagram classification; an unknown code becomes EIO (fatal). */
static void dgram_set_errno_from_wsa(void) {
    int e = WSAGetLastError();
    if (e == WSAEWOULDBLOCK || e == WSAEINPROGRESS) errno = EWOULDBLOCK;
    else                                            kl_internal_wsa_set_errno();
}

/* Delegates to the shared Winsock builder (udp_cmsg_win.c): one implementation shared with the
 * IOCP backend (no drift). Returns 0 with *out set, or -1 if a requested cmsg could not be built. */
static int dgram_build_control(unsigned char *buf, size_t bufsz,
                               const struct sockaddr *src, int tos, int family, ULONG *out) {
    return kl_internal_udp_win_build_control(buf, bufsz, src, tos, family, out);
}

/* Runt-cmsg-safe (see kl_internal_udp_win_parse_local): stop the walk on a zero-len cmsg. */
static int dgram_parse_tos(WSAMSG *msg) {
#if defined(IP_TOS) || defined(IPV6_TCLASS)
    for (WSACMSGHDR *cm = WSA_CMSG_FIRSTHDR(msg); cm; cm = WSA_CMSG_NXTHDR(msg, cm)) {
        if (cm->cmsg_len < sizeof(WSACMSGHDR)) break;
        int is_tos = 0;
#if defined(IP_TOS)
        if (cm->cmsg_level == IPPROTO_IP && cm->cmsg_type == IP_TOS) is_tos = 1;
#endif
#if defined(IPV6_TCLASS)
        if (cm->cmsg_level == IPPROTO_IPV6 && cm->cmsg_type == IPV6_TCLASS) is_tos = 1;
#endif
        if (is_tos) {
            if (cm->cmsg_len >= WSA_CMSG_LEN(sizeof(int))) {
                int v; memcpy(&v, WSA_CMSG_DATA(cm), sizeof(v)); return v & 0xff;
            }
            if (cm->cmsg_len >= WSA_CMSG_LEN(1))
                return ((unsigned char *)WSA_CMSG_DATA(cm))[0];
        }
    }
#else
    (void)msg;
#endif
    return -1;
}

/* ── Per-datagram send/recv ───────────────────────────────────────────── */

static kl_ssize_t wdg_send(void *ctx, KlSocketHandle fd, const void *data, size_t len,
                           const KlSockAddr *dest, const KlSockAddr *src, int tos) {
    if (kl_internal_plat_socket_runtime_init() != 0) return -1;   /* PAL invariant */
    (void)ctx;
    SOCKET s = (SOCKET)fd;
    struct sockaddr_storage ds, ss;
    socklen_t dest_len = (dest && kl_sockaddr_family(dest) != KL_AF_UNSPEC)
                         ? kl_sockaddr_to_native(dest, &ds) : 0;
    socklen_t src_len  = (src && kl_sockaddr_family(src) != KL_AF_UNSPEC)
                         ? kl_sockaddr_to_native(src, &ss) : 0;

    if (src_len || tos >= 0) {
        LPFN_WSASENDMSG fn = dgram_get_sendmsg(s);
        if (!fn) { errno = EIO; return -1; }
        /* _Alignas: the builder makes typed WSACMSGHDR accesses into this buffer (WSACMSGHDR alignment
         * required); a plain unsigned char[] is only byte-aligned. */
        _Alignas(WSACMSGHDR) unsigned char control[DGRAM_TX_CMSG_SPACE];
        memset(control, 0, sizeof(control));
        /* Family for the TOS cmsg level: dest, else src, else getsockname; never defaulted to v4. */
        int family = kl_internal_udp_win_send_family(s, dest_len ? (struct sockaddr *)&ds : NULL,
                                            src_len ? (struct sockaddr *)&ss : NULL);
        if (family < 0) { errno = EIO; return -1; }
        ULONG clen;
        if (dgram_build_control(control, sizeof(control),
                                src_len ? (struct sockaddr *)&ss : NULL, tos, family, &clen) != 0) {
            errno = EIO; return -1;   /* requested source-pin/TOS could not be built → fail the send */
        }
        WSABUF buf = { (ULONG)len, (CHAR *)data };
        WSAMSG msg;
        memset(&msg, 0, sizeof(msg));
        msg.name = dest_len ? (LPSOCKADDR)&ds : NULL;
        msg.namelen = (INT)dest_len;
        msg.lpBuffers = &buf;
        msg.dwBufferCount = 1;
        if (clen) { msg.Control.buf = (CHAR *)control; msg.Control.len = clen; }
        DWORD sent = 0;
        if (fn(s, &msg, 0, &sent, NULL, NULL) == SOCKET_ERROR) { dgram_set_errno_from_wsa(); return -1; }
        return (kl_ssize_t)sent;
    }

    int n;
    if (dest_len == 0) n = send(s, (const char *)data, (int)len, 0);
    else               n = sendto(s, (const char *)data, (int)len, 0, (struct sockaddr *)&ds, (int)dest_len);
    if (n == SOCKET_ERROR) { dgram_set_errno_from_wsa(); return -1; }
    return n;
}

/* PAL-gate: dominated-by wdg_recv
 * One receive attempt, called only from wdg_recv (which states the PAL invariant). On failure sets
 * errno as the seam expects and *wsa_err to the Winsock code. */
static kl_ssize_t wdg_recv_once(SOCKET s, void *buf, size_t buflen,
                                KlSockAddr *src, KlDgramRxMeta *meta, int *wsa_err) {
    *wsa_err = 0;
    memset(meta, 0, sizeof(*meta));
    meta->tos = -1;
    memset(src, 0, sizeof(*src));
    struct sockaddr_storage from;
    memset(&from, 0, sizeof(from));   /* kernel fills it; zero-init keeps analyzers happy */
    LPFN_WSARECVMSG fn = kl_internal_udp_win_get_recvmsg(s);

    if (fn) {
        union { WSACMSGHDR align; unsigned char b[KL_UDP_WIN_RX_CMSG_SPACE]; } ctrl;
        WSABUF iov = { (ULONG)buflen, (CHAR *)buf };
        WSAMSG msg;
        memset(&msg, 0, sizeof(msg));
        msg.name = (LPSOCKADDR)&from;
        msg.namelen = (INT)sizeof(from);
        msg.lpBuffers = &iov;
        msg.dwBufferCount = 1;
        msg.Control.buf = (CHAR *)ctrl.b;
        msg.Control.len = (ULONG)sizeof(ctrl.b);
        DWORD got = 0;
        if (fn(s, &msg, &got, NULL, NULL) == SOCKET_ERROR) {
            int e = WSAGetLastError();
            if (e == WSAEMSGSIZE) {   /* truncated; control indeterminate: skip parse */
                meta->truncated = 1;
                if (msg.namelen > 0)
                    (void)kl_sockaddr_from_native(src, (struct sockaddr *)&from, (socklen_t)msg.namelen);
                return (kl_ssize_t)buflen;
            }
            *wsa_err = e;
            errno = (e == WSAEWOULDBLOCK) ? EWOULDBLOCK : EIO;
            return -1;
        }
        if (msg.namelen > 0)
            (void)kl_sockaddr_from_native(src, (struct sockaddr *)&from, (socklen_t)msg.namelen);
        struct sockaddr_storage local;
        socklen_t ll = kl_internal_udp_win_parse_local(&msg, &local);
        if (ll && kl_sockaddr_from_native(&meta->local, (struct sockaddr *)&local, ll) == 0)
            meta->has_local = 1;
        meta->tos = dgram_parse_tos(&msg);
        if (msg.dwFlags & MSG_TRUNC) meta->truncated = 1;
        return (kl_ssize_t)got;
    }

    /* No WSARecvMsg extension: plain recvfrom, source only. */
    int fromlen = (int)sizeof(from);
    int r = recvfrom(s, (char *)buf, (int)buflen, 0, (struct sockaddr *)&from, &fromlen);
    if (r == SOCKET_ERROR) {
        int e = WSAGetLastError();
        if (e == WSAEMSGSIZE) {
            meta->truncated = 1;
            if (fromlen > 0)
                (void)kl_sockaddr_from_native(src, (struct sockaddr *)&from, (socklen_t)fromlen);
            return (kl_ssize_t)buflen;
        }
        *wsa_err = e;
        errno = (e == WSAEWOULDBLOCK) ? EWOULDBLOCK : EIO;
        return -1;
    }
    if (fromlen > 0)
        (void)kl_sockaddr_from_native(src, (struct sockaddr *)&from, (socklen_t)fromlen);
    return r;
}

/* ICMP reports skipped per call before the receive yields as would-block (bounds the loop; a socket
 * still flooded with reports is simply reported readable again). */
#define WDG_ICMP_REPORT_SKIP_MAX 16

static kl_ssize_t wdg_recv(void *ctx, KlSocketHandle fd, void *buf, size_t buflen,
                           KlSockAddr *src, KlDgramRxMeta *meta) {
    if (kl_internal_plat_socket_runtime_init() != 0) return -1;   /* PAL invariant */
    (void)ctx;
    SOCKET s = (SOCKET)fd;
    for (int skipped = 0;; skipped++) {
        int e;
        kl_ssize_t n = wdg_recv_once(s, buf, buflen, src, meta, &e);
        if (n >= 0 || !kl_udp_win_is_icmp_report(e))
            return n;
        /* An ICMP report about an earlier send (a socket adopted without configure, or the ioctl
         * refused): this receive yielded nothing, so take the next datagram instead of failing. */
        if (skipped + 1 >= WDG_ICMP_REPORT_SKIP_MAX) {
            errno = EWOULDBLOCK;
            return -1;
        }
    }
}

static kl_ssize_t wdg_send_gso(void *ctx, KlSocketHandle fd, const void *data, size_t len,
                               uint16_t seg, const KlSockAddr *dest) {
    if (kl_internal_plat_socket_runtime_init() != 0) return -1;   /* PAL invariant */
    (void)ctx; (void)fd; (void)data; (void)len; (void)seg; (void)dest;
    errno = EIO;   /* no UDP GSO on Winsock; the datagram core falls back to per-segment sends */
    return -1;
}

/* ── Socket options (configure folds the three init-time setups) ──────── */

static uint32_t wdg_configure(void *ctx, KlSocketHandle fd, int family,
                              const struct KlDatagramSocketConfig *cfg) {
    if (kl_internal_plat_socket_runtime_init() != 0) return 0;   /* PAL invariant: no capture option accepted */
    (void)ctx;
    SOCKET s = (SOCKET)fd;
    uint32_t caps = 0;

    /* An ICMP unreachable answering one of our sends must not fail a later receive (it would stop
     * the datagram for good). Best-effort; the receive paths also skip the report if it gets through. */
    kl_internal_udp_win_disable_icmp_reports(s);

    if (cfg->reuse_addr) { int o = 1; (void)setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (char *)&o, sizeof(o)); }
    /* No SO_REUSEPORT on Winsock (SO_REUSEADDR already permits multiple binds). */
    if (cfg->so_rcvbuf > 0) { int v = cfg->so_rcvbuf; (void)setsockopt(s, SOL_SOCKET, SO_RCVBUF, (char *)&v, sizeof(v)); }
    if (cfg->so_sndbuf > 0) { int v = cfg->so_sndbuf; (void)setsockopt(s, SOL_SOCKET, SO_SNDBUF, (char *)&v, sizeof(v)); }

    if (cfg->broadcast) { int o = 1; (void)setsockopt(s, SOL_SOCKET, SO_BROADCAST, (char *)&o, sizeof(o)); }
    if (cfg->tos) {
        if (family == AF_INET) {
#if defined(IP_TOS)
            int v = cfg->tos & 0xff; (void)setsockopt(s, IPPROTO_IP, IP_TOS, (char *)&v, sizeof(v));
#endif
        } else if (family == AF_INET6) {
#if defined(IPV6_TCLASS)
            int v = cfg->tos & 0xff; (void)setsockopt(s, IPPROTO_IPV6, IPV6_TCLASS, (char *)&v, sizeof(v));
#endif
        }
    }
    if (family == AF_INET) {
#if defined(IP_MULTICAST_TTL)
        if (cfg->multicast_ttl > 0) { DWORD ttl = (DWORD)cfg->multicast_ttl; (void)setsockopt(s, IPPROTO_IP, IP_MULTICAST_TTL, (char *)&ttl, sizeof(ttl)); }
#endif
#if defined(IP_MULTICAST_LOOP)
        if (cfg->multicast_disable_loop) { DWORD off = 0; (void)setsockopt(s, IPPROTO_IP, IP_MULTICAST_LOOP, (char *)&off, sizeof(off)); }
#endif
    } else if (family == AF_INET6) {
#if defined(IPV6_MULTICAST_HOPS)
        if (cfg->multicast_ttl > 0) { DWORD h = (DWORD)cfg->multicast_ttl; (void)setsockopt(s, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, (char *)&h, sizeof(h)); }
#endif
#if defined(IPV6_MULTICAST_LOOP)
        if (cfg->multicast_disable_loop) { DWORD off = 0; (void)setsockopt(s, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, (char *)&off, sizeof(off)); }
#endif
#if defined(IPV6_MULTICAST_IF)
        if (cfg->multicast_iface > 0) { DWORD idx = cfg->multicast_iface; (void)setsockopt(s, IPPROTO_IPV6, IPV6_MULTICAST_IF, (char *)&idx, sizeof(idx)); }
#endif
    }

    /* Per-datagram capture (no UDP GRO on Windows). */
    if (cfg->recv_pktinfo) {
        DWORD o = 1; (void)o;   /* used only inside the IP_PKTINFO/IPV6_PKTINFO blocks */
        if (family == AF_INET) {
#if defined(IP_PKTINFO)
            if (setsockopt(s, IPPROTO_IP, IP_PKTINFO, (char *)&o, sizeof(o)) == 0) caps |= KL_DGRAM_RX_PKTINFO;
#endif
        } else if (family == AF_INET6) {
#if defined(IPV6_PKTINFO)
            if (setsockopt(s, IPPROTO_IPV6, IPV6_PKTINFO, (char *)&o, sizeof(o)) == 0) caps |= KL_DGRAM_RX_PKTINFO;
#endif
        }
    }
    if (cfg->recv_tos) {
        if (family == AF_INET) {
#if defined(IP_RECVTOS)
            DWORD o = 1; if (setsockopt(s, IPPROTO_IP, IP_RECVTOS, (char *)&o, sizeof(o)) == 0) caps |= KL_DGRAM_RX_TOS;
#endif
        } else if (family == AF_INET6) {
#if defined(IPV6_RECVTCLASS)
            DWORD o = 1; if (setsockopt(s, IPPROTO_IPV6, IPV6_RECVTCLASS, (char *)&o, sizeof(o)) == 0) caps |= KL_DGRAM_RX_TOS;
#endif
        }
    }
    return caps;
}

static int wdg_set_tos(void *ctx, KlSocketHandle fd, int family, int tos) {
    if (kl_internal_plat_socket_runtime_init() != 0) return -1;   /* PAL invariant */
    (void)ctx;
#if defined(IP_TOS) || defined(IPV6_TCLASS)
    SOCKET s = (SOCKET)fd; int rc = -1;
    if (family == AF_INET) {
#if defined(IP_TOS)
        int v = tos & 0xff; rc = setsockopt(s, IPPROTO_IP, IP_TOS, (char *)&v, sizeof(v));
#endif
    } else if (family == AF_INET6) {
#if defined(IPV6_TCLASS)
        int v = tos & 0xff; rc = setsockopt(s, IPPROTO_IPV6, IPV6_TCLASS, (char *)&v, sizeof(v));
#endif
    }
    return rc == 0 ? 0 : -1;
#else
    (void)fd; (void)family; (void)tos;
    return -1;
#endif
}

static int wdg_mcast(void *ctx, KlSocketHandle fd, int family,
                     const char *group, unsigned iface_index, int join) {
    if (kl_internal_plat_socket_runtime_init() != 0) return -1;   /* PAL invariant */
    (void)ctx;
    SOCKET s = (SOCKET)fd;
    if (family == AF_INET) {
        struct in_addr maddr;
        if (inet_pton(AF_INET, group, &maddr) != 1 || (ntohl(maddr.s_addr) >> 28) != 0xE)
            return -1;
        (void)iface_index;   /* IPv4 by-index not portable on Winsock; default interface */
        struct ip_mreq mreq;
        memset(&mreq, 0, sizeof(mreq));
        mreq.imr_multiaddr = maddr;
        mreq.imr_interface.s_addr = htonl(INADDR_ANY);
        return setsockopt(s, IPPROTO_IP, join ? IP_ADD_MEMBERSHIP : IP_DROP_MEMBERSHIP,
                          (char *)&mreq, sizeof(mreq)) == 0 ? 0 : -1;
    } else if (family == AF_INET6) {
        struct in6_addr maddr;
        if (inet_pton(AF_INET6, group, &maddr) != 1 || maddr.s6_addr[0] != 0xff)
            return -1;
        struct ipv6_mreq mreq;
        memset(&mreq, 0, sizeof(mreq));
        mreq.ipv6mr_multiaddr = maddr;
        mreq.ipv6mr_interface = iface_index;
        return setsockopt(s, IPPROTO_IPV6, join ? IPV6_JOIN_GROUP : IPV6_LEAVE_GROUP,
                          (char *)&mreq, sizeof(mreq)) == 0 ? 0 : -1;
    }
    return -1;
}

/* Report ONLY the caps usable on THIS fd. Source-pin AND per-packet TOS both ride WSASendMsg
 * (wdg_send returns EIO if the extension is absent), so both are gated on a successful runtime probe
 * of WSASendMsg for this socket AND the family's cmsg macro. Multicast/broadcast are gated on their
 * family-specific macros; broadcast is IPv4-only; connected-mode send is always available. If the
 * family cannot be determined, grant nothing (fail-loud). */
/* Report the address family WITHOUT getsockname(). On Winsock getsockname() fails with
 * WSAEINVAL on an UNBOUND socket, where POSIX happily reports the family with port 0, and a
 * sender-side datagram socket is normally never bound. Returning 0 caps in that case refused
 * connect, source-pin, per-packet TOS, multicast and broadcast on exactly the common client
 * shape: kl_datagram_connect answered KL_ERR_UNSUPPORTED for every unbound socket on Windows.
 * SO_PROTOCOL_INFO reports iAddressFamily whether or not the socket is bound; getsockname stays
 * as the fallback for a provider handle that does not answer the option. */
static int wdg_family(SOCKET s) {
    if (kl_internal_plat_socket_runtime_init() != 0) return -1;   /* PAL invariant */
    WSAPROTOCOL_INFOW pi;
    int pil = (int)sizeof(pi);
    if (getsockopt(s, SOL_SOCKET, SO_PROTOCOL_INFOW, (char *)&pi, &pil) == 0)
        return pi.iAddressFamily;
    struct sockaddr_storage ss;
    int sl = (int)sizeof(ss);
    if (getsockname(s, (struct sockaddr *)&ss, &sl) == 0)
        return (int)ss.ss_family;
    return AF_UNSPEC;
}

static unsigned wdg_caps(void *ctx, KlSocketHandle fd) {
    if (kl_internal_plat_socket_runtime_init() != 0) return 0;   /* PAL invariant: no datagram capability */
    (void)ctx;
    SOCKET s = (SOCKET)fd;
    int fam = wdg_family(s);
    if (fam != AF_INET && fam != AF_INET6)
        return 0;
    unsigned caps = KL_DGRAM_CAP_CONNECTED;
#if defined(IP_PKTINFO) || defined(IP_TOS) || defined(IPV6_PKTINFO) || defined(IPV6_TCLASS)
    int have_sendmsg = (dgram_get_sendmsg(s) != NULL);   /* probe the extension for THIS socket */
#endif
    if (fam == AF_INET) {
#if defined(IP_PKTINFO) || defined(IP_TOS)
        if (have_sendmsg) {   /* source-pin + per-packet TOS both ride WSASendMsg */
#if defined(IP_PKTINFO)
            caps |= KL_DGRAM_CAP_SOURCE_PIN;
#endif
#if defined(IP_TOS)
            caps |= KL_DGRAM_CAP_TOS;
#endif
        }
#endif
#if defined(IP_ADD_MEMBERSHIP)
        caps |= KL_DGRAM_CAP_MULTICAST;
#endif
#if defined(SO_BROADCAST)
        caps |= KL_DGRAM_CAP_BROADCAST;   /* IPv4-only */
#endif
    } else if (fam == AF_INET6) {
#if defined(IPV6_PKTINFO) || defined(IPV6_TCLASS)
        if (have_sendmsg) {
#if defined(IPV6_PKTINFO)
            caps |= KL_DGRAM_CAP_SOURCE_PIN;
#endif
#if defined(IPV6_TCLASS)
            caps |= KL_DGRAM_CAP_TOS;
#endif
        }
#endif
#if defined(IPV6_JOIN_GROUP)
        caps |= KL_DGRAM_CAP_MULTICAST;
#endif
    }
    return caps;
}

/* ── The ops table (no mmsg batching on Winsock) ──────────────────────── */

const KlDatagramOps kl_internal_socket_winsock_dgram_ops = {
    .send             = wdg_send,
    .recv             = wdg_recv,
    .send_gso         = wdg_send_gso,
    .configure        = wdg_configure,
    .set_tos          = wdg_set_tos,
    .mcast_membership = wdg_mcast,
    .caps             = wdg_caps,
    .rx_batch_new     = NULL,
    .tx_batch_new     = NULL,
    .rx_batch_free    = NULL,
    .tx_batch_free    = NULL,
    .recv_batch       = NULL,
    .send_batch       = NULL,
};
