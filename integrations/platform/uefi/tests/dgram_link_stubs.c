/*
 * dgram_link_stubs.c: datagram/passive socket-seam link residuals for the
 * stock-dns_resolver-over-EFI_UDP4 self-test (build_dgram_dns.sh).
 *
 * u1_link_stubs.c supplies the complete default stream socket seam and the
 * event/completion builtins. The datagram defaults below are still needed by
 * the datagram core. The EFI provider supplies the actual operations; these
 * residual defaults fail closed and must have exactly one definition.
 */

#include "../../../../src/socket.h"   /* KlSocketHandle / KlSockAddr + kl_sockdef_* + KlDatagramOps */

const struct KlDatagramOps *kl_sockdef_dgram(void) { return (const struct KlDatagramOps *)0; }
int            kl_sockdef_dgram_send_dropped(void) { return 0; }
