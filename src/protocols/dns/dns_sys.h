/*
 * dns_sys.h: platform config-discovery seam for the built-in DNS resolver.
 *
 * The resolver's datagram + TCP-fallback I/O already runs over the udp and
 * socket.h seams, both cross-platform, so dns_resolver.c itself is
 * platform-#ifdef-free. Only *config discovery* is OS-specific: where the
 * system nameservers, search domains, and hosts file come from. POSIX reads
 * /etc/resolv.conf + /etc/hosts (dns_sys_posix.c); Windows uses iphlpapi
 * (dns_sys_win.c). The Makefile selects one impl per platform via DNS_SYS_SRC,
 * mirroring UDP_IO_SRC / SOCKET_SRC / PLATFORM_SRC.
 */
#ifndef KL_DNS_SYS_H
#define KL_DNS_SYS_H

#include <stdio.h>    /* FILE: kl_internal_dns_sys_fopen_read */
#include <keel/allocator.h>

/* Max nameserver token, "IP" or "IP#port" (matches dns_resolver.c's nsbuf). */
#define KL_DNS_SYS_NS_STRMAX  80
/* Max search-domain string; must equal dns_resolver.c's DNS_NAME_MAX. */
#define KL_DNS_SYS_NAME_MAX   256

/* Collect up to @p max system nameserver address strings ("IP" or "IP#port")
 * into @p out. @p resolv_conf_path is the POSIX resolv.conf path, or NULL for
 * the platform default (/etc/resolv.conf); it is ignored on Windows, where the
 * nameservers come from iphlpapi. @p alloc backs any transient OS-query buffer
 * (the Windows GetAdaptersAddresses list); the POSIX impl ignores it. Returns
 * the count (0 if none found). */
int kl_internal_dns_sys_nameservers(KlAllocator *alloc, const char *resolv_conf_path,
                           char out[][KL_DNS_SYS_NS_STRMAX], int max);

/* Fill the search-domain list + ndots for name expansion. POSIX parses
 * resolv.conf `search`/`domain` and `options ndots:`; Windows uses the iphlpapi
 * suffix list. @p resolv_conf_path / @p alloc are as above. @p search is a
 * caller array of @p max_s strings, each KL_DNS_SYS_NAME_MAX wide. On return
 * *nsearch is the number filled and *ndots the threshold (default 1). */
void kl_internal_dns_sys_resolv_options(KlAllocator *alloc, const char *resolv_conf_path,
                               char search[][KL_DNS_SYS_NAME_MAX], int max_s,
                               int *nsearch, int *ndots);

/* Write the platform's default hosts-file path (/etc/hosts, or the Windows
 * %SystemRoot%\System32\drivers\etc\hosts path) into `out` (NUL-terminated, truncated to
 * `cap`). Built per call: resolvers may be created on different threads (one loop per thread),
 * and a shared static filled on first use was a data race. */
void kl_internal_dns_sys_default_hosts_path(char *out, size_t cap);

/* fopen(path, "r"), but the descriptor is close-on-exec (POSIX O_CLOEXEC, Windows _O_NOINHERIT),
 * so a child the embedder spawns does not inherit it. stdio's fopen cannot portably ask for that;
 * check-cloexec (R4) keeps fopen out of src/. NULL if the file cannot be opened. */
FILE *kl_internal_dns_sys_fopen_read(const char *path);

#endif /* KL_DNS_SYS_H */
