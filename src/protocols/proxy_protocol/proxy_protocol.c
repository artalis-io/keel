#include <keel/proxy_protocol.h>
#include "http_proto_hooks.h"  /* PROXY seam registration */

#include <string.h>
#include <stdlib.h>
#include "sockcompat.h"   /* inet_pton / htons / struct in_addr: cross-platform */

/* ── PROXY protocol header parsing ───────────────────────────────────── */

static const uint8_t V2SIG[12] = {
    0x0D, 0x0A, 0x0D, 0x0A, 0x00, 0x0D, 0x0A, 0x51, 0x55, 0x49, 0x54, 0x0A
};
static const char V1SIG[6] = { 'P', 'R', 'O', 'X', 'Y', ' ' };

/* A v1 port: 1 to 5 ASCII digits, value 0..65535, no leading zero ("0" itself is fine). No sign,
 * no whitespace, nothing after. strtol would accept a leading '+', '-' or whitespace and any
 * number of leading zeros. */
static int v1_port(const char *s, uint16_t *out) {
    unsigned long v = 0;
    size_t n = 0;
    for (; s[n] != '\0'; n++) {
        if (n >= 5 || s[n] < '0' || s[n] > '9') return -1;
        v = v * 10u + (unsigned long)(s[n] - '0');
    }
    if (n == 0 || v > 65535u || (n > 1 && s[0] == '0')) return -1;
    *out = (uint16_t)v;
    return 0;
}

/* The next field of a v1 line: the bytes up to the next single space (or the end), which must be
 * non-empty. Advances *p past that space. NULL for an empty field, which a doubled, leading or
 * trailing separator produces. */
static const char *v1_field(char **p) {
    char *start = *p;
    if (!start || *start == '\0' || *start == ' ') return NULL;
    char *sp = strchr(start, ' ');
    if (sp) { *sp = '\0'; *p = sp + 1; }
    else    { *p = NULL; }
    return start;
}

static KlProxyResult parse_v1(const uint8_t *buf, size_t len, size_t *consumed,
                              KlSockAddr *peer) {
    /* Locate CRLF within the 107-byte cap. */
    size_t max = len < 107 ? len : 107;
    size_t nl = 0;
    int found = 0;
    for (size_t i = 5; i + 1 < max; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n') { nl = i; found = 1; break; }
    }
    if (!found)
        return (len >= 107) ? KL_PROXY_INVALID : KL_PROXY_NEED_MORE;

    /* A NUL inside the line would end it early, and whatever follows up to the CRLF would be
     * consumed unchecked. */
    if (memchr(buf, '\0', nl) != NULL) return KL_PROXY_INVALID;

    char line[108];
    memcpy(line, buf, nl);
    line[nl] = '\0';
    *consumed = nl + 2;   /* include CRLF */

    /* Fields: PROXY <proto> <src> <dst> <sport> <dport>, separated by exactly one space each. */
    char *cur = line;
    const char *tok = v1_field(&cur);                  /* "PROXY" */
    if (!tok) return KL_PROXY_INVALID;
    const char *proto = v1_field(&cur);
    if (!proto) return KL_PROXY_INVALID;

    if (strcmp(proto, "UNKNOWN") == 0) {             /* the rest of the line is ignored */
        memset(peer, 0, sizeof(*peer));   /* KL_AF_UNSPEC → keep the real socket address */
        return KL_PROXY_OK;
    }
    int family;
    if (strcmp(proto, "TCP4") == 0)      family = AF_INET;
    else if (strcmp(proto, "TCP6") == 0) family = AF_INET6;
    else return KL_PROXY_INVALID;

    const char *src = v1_field(&cur);
    const char *dst = v1_field(&cur);
    const char *sport = v1_field(&cur);
    const char *dport = v1_field(&cur);
    if (!src || !dst || !sport || !dport)
        return KL_PROXY_INVALID;
    if (cur != NULL)                                  /* exactly six fields, no trailing space */
        return KL_PROXY_INVALID;

    /* Validate every field, the destination included, before trusting any of them: a header
     * malformed anywhere is not a header to take the source address from. */
    uint16_t sp, dp;
    if (v1_port(sport, &sp) < 0 || v1_port(dport, &dp) < 0)
        return KL_PROXY_INVALID;

    if (family == AF_INET) {
        uint8_t b[4], d[4];
        if (inet_pton(AF_INET, src, b) != 1 || inet_pton(AF_INET, dst, d) != 1)
            return KL_PROXY_INVALID;
        kl_sockaddr_from_ipv4(peer, b, sp);
    } else {
        uint8_t b[16], d[16];
        if (inet_pton(AF_INET6, src, b) != 1 || inet_pton(AF_INET6, dst, d) != 1)
            return KL_PROXY_INVALID;
        kl_sockaddr_from_ipv6(peer, b, sp, 0);
    }
    return KL_PROXY_OK;
}

static KlProxyResult parse_v2(const uint8_t *buf, size_t len, size_t *consumed,
                              KlSockAddr *peer) {
    uint8_t ver_cmd = buf[12];
    if ((ver_cmd >> 4) != 0x2)
        return KL_PROXY_INVALID;         /* version must be 2 */
    uint8_t cmd = ver_cmd & 0x0F;
    uint8_t fam = (uint8_t)(buf[13] >> 4);
    uint16_t blocklen = (uint16_t)((buf[14] << 8) | buf[15]);
    size_t total = 16u + blocklen;
    if (total > KL_PROXY_HEADER_MAX)
        return KL_PROXY_INVALID;
    if (len < total)
        return KL_PROXY_NEED_MORE;

    *consumed = total;
    memset(peer, 0, sizeof(*peer));      /* default KL_AF_UNSPEC → keep socket address */
    if (cmd == 0x0)                      /* LOCAL: health check, no address */
        return KL_PROXY_OK;
    if (cmd != 0x1)                      /* only LOCAL or PROXY */
        return KL_PROXY_INVALID;

    const uint8_t *a = buf + 16;
    if (fam == 0x1) {                    /* AF_INET: src4 dst4 sport2 dport2 */
        if (blocklen < 12) return KL_PROXY_INVALID;
        uint16_t port;
        memcpy(&port, a + 8, 2);         /* network order */
        kl_sockaddr_from_ipv4(peer, a, ntohs(port));
        return KL_PROXY_OK;
    }
    if (fam == 0x2) {                    /* AF_INET6: src16 dst16 sport2 dport2 */
        if (blocklen < 36) return KL_PROXY_INVALID;
        uint16_t port;
        memcpy(&port, a + 32, 2);
        kl_sockaddr_from_ipv6(peer, a, ntohs(port), 0);
        return KL_PROXY_OK;
    }
    return KL_PROXY_OK;                  /* AF_UNSPEC / AF_UNIX: keep socket address */
}

KlProxyResult kl_proxy_parse(const uint8_t *buf, size_t len, size_t *consumed,
                             KlSockAddr *peer) {
    if (!buf || !consumed || !peer)
        return KL_PROXY_INVALID;
    if (len == 0)
        return KL_PROXY_NEED_MORE;

    size_t v2cmp = len < 12 ? len : 12;
    if (memcmp(buf, V2SIG, v2cmp) == 0) {
        if (len < 16) return KL_PROXY_NEED_MORE;
        return parse_v2(buf, len, consumed, peer);
    }
    size_t v1cmp = len < 6 ? len : 6;
    if (memcmp(buf, V1SIG, v1cmp) == 0) {
        if (len < 6) return KL_PROXY_NEED_MORE;
        return parse_v1(buf, len, consumed, peer);
    }
    return KL_PROXY_NONE;
}

/* ── CIDR trust list ─────────────────────────────────────────────────── */

/* ::ffff:0:0/96, the IPv4-mapped IPv6 prefix (RFC 4291 2.5.5.2). */
static int is_v4_mapped(const uint8_t a[16]) {
    static const uint8_t pfx[12] = { 0,0,0,0, 0,0,0,0, 0,0,0xff,0xff };
    return memcmp(a, pfx, sizeof(pfx)) == 0;
}

int kl_cidr_parse_list(const char *s, KlCidr *out, int cap) {
    if (!s)
        return 0;
    int n = 0;
    const char *p = s;
    while (*p) {
        while (*p == ' ' || *p == ',' || *p == '\t') p++;
        if (!*p) break;
        const char *e = p;
        while (*e && *e != ',' && *e != ' ' && *e != '\t') e++;
        size_t tl = (size_t)(e - p);

        char tok[128];
        if (tl == 0 || tl >= sizeof(tok)) return -1;
        memcpy(tok, p, tl);
        tok[tl] = '\0';
        p = e;

        char *slash = strchr(tok, '/');
        if (slash) *slash = '\0';

        uint8_t abuf[16] = {0};
        int family, maxbits;
        if (inet_pton(AF_INET, tok, abuf) == 1)       { family = AF_INET;  maxbits = 32; }
        else if (inet_pton(AF_INET6, tok, abuf) == 1) { family = AF_INET6; maxbits = 128; }
        else return -1;

        int bits = maxbits;
        if (slash) {
            char *end;
            long b = strtol(slash + 1, &end, 10);
            if (end == slash + 1 || *end != '\0' || b < 0 || b > maxbits)
                return -1;
            bits = (int)b;
        }

        if (n >= cap) return -1;
        /* A v4-mapped CIDR (::ffff:a.b.c.d/96..128) names IPv4 addresses: store it as the IPv4
         * CIDR it is, so it matches IPv4 peers whether they arrive plain or v4-mapped. */
        if (family == AF_INET6 && bits >= 96 && is_v4_mapped(abuf)) {
            memmove(abuf, abuf + 12, 4);
            memset(abuf + 4, 0, 12);
            family = AF_INET;
            bits -= 96;
        }
        out[n].family = family;
        out[n].bits = bits;
        memset(out[n].addr, 0, sizeof(out[n].addr));
        memcpy(out[n].addr, abuf, family == AF_INET ? 4 : 16);
        n++;
    }
    return n;
}

static int prefix_match(const uint8_t *a, const uint8_t *b, int bits, int alen) {
    int full = bits / 8, rem = bits % 8;
    if (full > alen) return 0;
    if (full > 0 && memcmp(a, b, (size_t)full) != 0) return 0;
    if (rem) {
        uint8_t mask = (uint8_t)(0xFF << (8 - rem));
        if ((a[full] & mask) != (b[full] & mask)) return 0;
    }
    return 1;
}

int kl_cidr_match(const KlCidr *list, int count, const KlSockAddr *sa) {
    if (!sa || !list)
        return 0;
    int fam, alen;
    if (kl_sockaddr_family(sa) == KL_AF_INET)      { fam = AF_INET;  alen = 4; }
    else if (kl_sockaddr_family(sa) == KL_AF_INET6) { fam = AF_INET6; alen = 16; }
    else return 0;

    const uint8_t *a = sa->u.ip;   /* network-order address bytes */
    /* A dual-stack listener (:: with IPV6_V6ONLY off) reports an IPv4 peer as ::ffff:a.b.c.d:
     * match it as the IPv4 address it is, against the IPv4 entries only. */
    if (fam == AF_INET6 && is_v4_mapped(a)) {
        fam = AF_INET;
        alen = 4;
        a += 12;
    }
    for (int i = 0; i < count; i++) {
        if (list[i].family != fam) continue;
        if (prefix_match(a, list[i].addr, list[i].bits, alen)) return 1;
    }
    return 0;
}

/* PROXY seam registration (http_proto_hooks.h): the server core parses PROXY headers +
 * CIDR-matches trusted sources only through this table. Installing it (from
 * kl_http_server_init) also pulls proxy_protocol.o out of the static archive. A
 * freestanding server links no proxy_protocol.c, so the hooks stay NULL and no
 * PROXY handling occurs. */
static const KlProxyHooks kl_proxy_hooks_table = {
    .parse      = kl_proxy_parse,
    .cidr_match = kl_cidr_match,
};

void kl_internal_proxy_hooks_install(void) {
    kl_internal_proxy_hooks_set(&kl_proxy_hooks_table);
}
