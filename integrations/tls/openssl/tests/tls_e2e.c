/*
 * tls_e2e.c: end-to-end proof that the OpenSSL KlTls adapter satisfies BOTH
 * transport axes of the KlTls vtable.
 *
 *   Axis 1 (socket-BIO / readiness): a socketpair() carries ciphertext; client
 *     and server sessions are driven to handshake completion by alternating
 *     handshake/read/write on the two non-blocking fds, then a payload is
 *     round-tripped both directions. Asserts ALPN negotiation (h2/http1.1) and
 *     (with mTLS REQUIRED) that peer_cert() returns the client identity.
 *
 *   Axis 2 (memory-BIO / completion): NO sockets. Ciphertext is shuttled purely
 *     via feed_input()/drain_output() between the two sessions until both
 *     handshakes complete; app data is round-tripped through read/write +
 *     feed/drain; then a clean shutdown() is asserted to surface on the peer as
 *     read()==-1 with at_eof()==1.
 *
 * Certificates (a self-signed CA + a server leaf + a client leaf) are generated
 * at runtime with the OpenSSL library API: no filesystem, no `openssl` CLI.
 *
 * Built under ASan+UBSan. SPDX-License-Identifier: MIT
 */

#include <keel_tls_openssl.h>
#include <keel/allocator.h>
#include <keel/socket.h>
#include <keel/http_server.h>
#include "socket.h" /* portable no-SIGPIPE setup for terminal-read controls */

#include <openssl/evp.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <openssl/pem.h>
#include <openssl/bio.h>
#include <openssl/ssl.h>
#include <openssl/err.h>

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <arpa/inet.h>
#include <unistd.h>

/* ── tiny cert factory (library API) ─────────────────────────────── */

typedef struct {
    char *cert_pem;   /* leaf cert (self-signed by `ca`, or self-signed if ca==NULL) */
    char *key_pem;    /* leaf private key */
} PemPair;

static char *bio_to_str(BIO *b) {
    char *data = NULL;
    long n = BIO_get_mem_data(b, &data);
    char *out = malloc((size_t)n + 1);
    assert(out);
    memcpy(out, data, (size_t)n);
    out[n] = '\0';
    return out;
}

/* Give `crt` a subject holding the CN `cn` (`len` bytes, or -1 for a C string).
 * The name is built on its own and copied in, since OpenSSL 4 returns a
 * certificate's subject as const. Returns X509_NAME_add_entry_by_txt's result
 * (a CN over the library's length bound is refused, leaving the subject empty).
 * The caller frees `*out`, which also serves as the issuer of a self-signed cert. */
static int set_subject_cn(X509 *crt, int type, const unsigned char *cn, int len,
                          X509_NAME **out)
{
    X509_NAME *name = X509_NAME_new();
    assert(name);
    int rc = X509_NAME_add_entry_by_txt(name, "CN", type, cn, len, -1, 0);
    assert(X509_set_subject_name(crt, name) == 1);
    *out = name;
    return rc;
}

/* Copy `len` bytes into an ASN1_STRING. OpenSSL 4.1 deprecates ASN1_STRING_set
 * for ASN1_STRING_set1_data, the same copy with a size_t length. */
static int asn1_string_set_bytes(ASN1_STRING *s, const unsigned char *data, size_t len)
{
#if !defined(OPENSSL_IS_BORINGSSL) && !defined(LIBRESSL_VERSION_NUMBER) && \
    defined(OPENSSL_VERSION_NUMBER) && OPENSSL_VERSION_NUMBER >= 0x40100000L
    return ASN1_STRING_set1_data(s, data, len);
#else
    return ASN1_STRING_set(s, data, (int)len);
#endif
}

/* Generate an EC P-256 key + an X.509 cert for `cn`. If `issuer_key`/`issuer_crt`
 * are NULL the cert is self-signed (a CA); otherwise it is signed by them. */
static void gen_cert(const char *cn, int is_ca,
                     EVP_PKEY *issuer_key, X509 *issuer_crt,
                     PemPair *out, EVP_PKEY **out_key, X509 **out_crt)
{
    /* Portable EC P-256 keygen: EVP_EC_gen() is OpenSSL 3.0-only. The EVP_PKEY_CTX
     * form works across OpenSSL 1.1/3.x, BoringSSL, and LibreSSL, so the same e2e
     * runs against every backend the shared adapter supports. */
    EVP_PKEY *pkey = NULL;
    EVP_PKEY_CTX *kctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, NULL);
    assert(kctx);
    assert(EVP_PKEY_keygen_init(kctx) == 1);
    assert(EVP_PKEY_CTX_set_ec_paramgen_curve_nid(kctx, NID_X9_62_prime256v1) == 1);
    assert(EVP_PKEY_keygen(kctx, &pkey) == 1);
    EVP_PKEY_CTX_free(kctx);
    assert(pkey);

    X509 *crt = X509_new();
    assert(crt);
    X509_set_version(crt, 2); /* v3 */
    ASN1_INTEGER_set(X509_get_serialNumber(crt), (long)(rand() | 1));
    X509_gmtime_adj(X509_getm_notBefore(crt), -3600);
    X509_gmtime_adj(X509_getm_notAfter(crt), 3600 * 24 * 365);
    X509_set_pubkey(crt, pkey);

    X509_NAME *name = NULL;
    (void)set_subject_cn(crt, MBSTRING_ASC, (const unsigned char *)cn, -1, &name);
    X509_set_issuer_name(crt, issuer_crt ? X509_get_subject_name(issuer_crt) : name);
    X509_NAME_free(name);

    /* Extensions via the programmatic X509_add1_ext_i2d, portable across OpenSSL,
     * LibreSSL, and BoringSSL (the CONF-string X509V3_EXT_conf_nid path is absent in
     * BoringSSL). CA basic constraints, or a dNSName SAN for leaves. */
    if (is_ca) {
        BASIC_CONSTRAINTS *bc = BASIC_CONSTRAINTS_new();
        assert(bc);
        bc->ca = 1;
        assert(X509_add1_ext_i2d(crt, NID_basic_constraints, bc, 1 /*critical*/, 0) == 1);
        BASIC_CONSTRAINTS_free(bc);
    } else {
        GENERAL_NAME    *gn  = GENERAL_NAME_new();
        ASN1_IA5STRING  *ia5 = ASN1_IA5STRING_new();
        assert(gn && ia5);
        assert(asn1_string_set_bytes(ia5, (const unsigned char *)cn, strlen(cn)) == 1);
        GENERAL_NAME_set0_value(gn, GEN_DNS, ia5);      /* gn takes ownership of ia5 */
        GENERAL_NAMES *gens = sk_GENERAL_NAME_new_null();
        assert(gens && sk_GENERAL_NAME_push(gens, gn) > 0);
        assert(X509_add1_ext_i2d(crt, NID_subject_alt_name, gens, 0, 0) == 1);
        GENERAL_NAMES_free(gens);                        /* frees gn + ia5 */
    }

    EVP_PKEY *signer = issuer_key ? issuer_key : pkey;
    assert(X509_sign(crt, signer, EVP_sha256()) > 0);

    /* PEM out */
    BIO *cb = BIO_new(BIO_s_mem());
    assert(PEM_write_bio_X509(cb, crt) == 1);
    out->cert_pem = bio_to_str(cb);
    BIO_free(cb);

    BIO *kb = BIO_new(BIO_s_mem());
    assert(PEM_write_bio_PrivateKey(kb, pkey, NULL, NULL, 0, NULL, NULL) == 1);
    out->key_pem = bio_to_str(kb);
    BIO_free(kb);

    if (out_key) *out_key = pkey; else EVP_PKEY_free(pkey);
    if (out_crt) *out_crt = crt; else X509_free(crt);
}

static void pem_pair_free(PemPair *p) { free(p->cert_pem); free(p->key_pem); }

/* Generate a leaf cert signed by (issuer_key/issuer_crt) whose ONLY SAN is an
 * iPAddress (`ip_asc`, an IPv4/IPv6 literal). Used to prove IP-SAN verification.
 * Subject CN is set to `ip_asc` for readability. */
static void gen_cert_ip_san(const char *ip_asc,
                            EVP_PKEY *issuer_key, X509 *issuer_crt,
                            PemPair *out)
{
    EVP_PKEY *pkey = NULL;
    EVP_PKEY_CTX *kctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, NULL);
    assert(kctx);
    assert(EVP_PKEY_keygen_init(kctx) == 1);
    assert(EVP_PKEY_CTX_set_ec_paramgen_curve_nid(kctx, NID_X9_62_prime256v1) == 1);
    assert(EVP_PKEY_keygen(kctx, &pkey) == 1);
    EVP_PKEY_CTX_free(kctx);
    assert(pkey);

    X509 *crt = X509_new();
    assert(crt);
    X509_set_version(crt, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(crt), (long)(rand() | 1));
    X509_gmtime_adj(X509_getm_notBefore(crt), -3600);
    X509_gmtime_adj(X509_getm_notAfter(crt), 3600 * 24 * 365);
    X509_set_pubkey(crt, pkey);

    X509_NAME *name = NULL;
    (void)set_subject_cn(crt, MBSTRING_ASC, (const unsigned char *)ip_asc, -1, &name);
    X509_set_issuer_name(crt, issuer_crt ? X509_get_subject_name(issuer_crt) : name);
    X509_NAME_free(name);

    /* iPAddress SAN: pack the literal into 4 (v4) or 16 (v6) octets. */
    unsigned char raw[16];
    int rawlen = 0;
    if (inet_pton(AF_INET, ip_asc, raw) == 1) rawlen = 4;
    else if (inet_pton(AF_INET6, ip_asc, raw) == 1) rawlen = 16;
    assert(rawlen != 0);

    GENERAL_NAME   *gn  = GENERAL_NAME_new();
    ASN1_OCTET_STRING *os = ASN1_OCTET_STRING_new();
    assert(gn && os);
    assert(ASN1_OCTET_STRING_set(os, raw, rawlen) == 1);
    GENERAL_NAME_set0_value(gn, GEN_IPADD, os);   /* gn takes ownership of os */
    GENERAL_NAMES *gens = sk_GENERAL_NAME_new_null();
    assert(gens && sk_GENERAL_NAME_push(gens, gn) > 0);
    assert(X509_add1_ext_i2d(crt, NID_subject_alt_name, gens, 0, 0) == 1);
    GENERAL_NAMES_free(gens);                      /* frees gn + os */

    EVP_PKEY *signer = issuer_key ? issuer_key : pkey;
    assert(X509_sign(crt, signer, EVP_sha256()) > 0);

    BIO *cb = BIO_new(BIO_s_mem());
    assert(PEM_write_bio_X509(cb, crt) == 1);
    out->cert_pem = bio_to_str(cb);
    BIO_free(cb);
    BIO *kb = BIO_new(BIO_s_mem());
    assert(PEM_write_bio_PrivateKey(kb, pkey, NULL, NULL, 0, NULL, NULL) == 1);
    out->key_pem = bio_to_str(kb);
    BIO_free(kb);

    EVP_PKEY_free(pkey);
    X509_free(crt);
}

/* Push one dNSName SAN of exactly `len` bytes (may contain NUL/control) onto a
 * GENERAL_NAMES stack. Used to build hostile SAN entries the adapter must omit. */
static void push_dns_san(GENERAL_NAMES *gens, const unsigned char *bytes, int len)
{
    GENERAL_NAME   *gn  = GENERAL_NAME_new();
    ASN1_IA5STRING *ia5 = ASN1_IA5STRING_new();
    assert(gn && ia5);
    assert(asn1_string_set_bytes(ia5, bytes, (size_t)len) == 1);
    GENERAL_NAME_set0_value(gn, GEN_DNS, ia5);       /* gn takes ownership of ia5 */
    assert(sk_GENERAL_NAME_push(gens, gn) > 0);
}

/* Generate a CA-signed leaf whose textual identity fields are HOSTILE:
 *   - CN carries an embedded NUL ("trusted-user\0attacker")
 *   - SANs: one clean ("good.example") + one with a comma+control byte + one
 *     with an embedded NUL.
 * The cert is otherwise valid and chains to the CA, so it passes verification;
 * only the exposed KlPeerCert text must be canonicalized. */
static void gen_cert_evil(EVP_PKEY *ca_key, X509 *ca_crt, PemPair *out)
{
    EVP_PKEY *pkey = NULL;
    EVP_PKEY_CTX *kctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, NULL);
    assert(kctx);
    assert(EVP_PKEY_keygen_init(kctx) == 1);
    assert(EVP_PKEY_CTX_set_ec_paramgen_curve_nid(kctx, NID_X9_62_prime256v1) == 1);
    assert(EVP_PKEY_keygen(kctx, &pkey) == 1);
    EVP_PKEY_CTX_free(kctx);
    assert(pkey);

    X509 *crt = X509_new();
    assert(crt);
    X509_set_version(crt, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(crt), (long)(rand() | 1));
    X509_gmtime_adj(X509_getm_notBefore(crt), -3600);
    X509_gmtime_adj(X509_getm_notAfter(crt), 3600 * 24 * 365);
    X509_set_pubkey(crt, pkey);

    /* CN with an embedded NUL. UTF8String stores 0x00 verbatim; the length is
     * explicit so it is not treated as a C terminator. */
    static const unsigned char evil_cn[] = "trusted-user\0attacker";
    X509_NAME *name = NULL;
    assert(set_subject_cn(crt, MBSTRING_UTF8, evil_cn, (int)(sizeof(evil_cn) - 1), &name) == 1);
    X509_NAME_free(name);
    X509_set_issuer_name(crt, X509_get_subject_name(ca_crt));

    GENERAL_NAMES *gens = sk_GENERAL_NAME_new_null();
    assert(gens);
    push_dns_san(gens, (const unsigned char *)"good.example", 12);
    static const unsigned char comma_ctrl[] = "evil,inj\x01" "ected";
    push_dns_san(gens, comma_ctrl, (int)(sizeof(comma_ctrl) - 1));
    static const unsigned char nul_dns[] = "a\0b";
    push_dns_san(gens, nul_dns, (int)(sizeof(nul_dns) - 1));
    assert(X509_add1_ext_i2d(crt, NID_subject_alt_name, gens, 0, 0) == 1);
    GENERAL_NAMES_free(gens);

    assert(X509_sign(crt, ca_key, EVP_sha256()) > 0);

    BIO *cb = BIO_new(BIO_s_mem());
    assert(PEM_write_bio_X509(cb, crt) == 1);
    out->cert_pem = bio_to_str(cb);
    BIO_free(cb);
    BIO *kb = BIO_new(BIO_s_mem());
    assert(PEM_write_bio_PrivateKey(kb, pkey, NULL, NULL, 0, NULL, NULL) == 1);
    out->key_pem = bio_to_str(kb);
    BIO_free(kb);

    EVP_PKEY_free(pkey);
    X509_free(crt);
}

/* ── Axis 1: socket-BIO handshake + round-trip ───────────────────── */

static int nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    return fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

/* Drive both sessions' handshakes to completion over the two fds. Returns 0. */
static int drive_handshake(KlTls *cli, int cfd, KlTls *srv, int sfd) {
    int cdone = 0, sdone = 0;
    for (int iter = 0; iter < 200 && (!cdone || !sdone); iter++) {
        if (!cdone) {
            KlTlsResult r = cli->handshake(cli, cfd);
            if (r == KL_TLS_OK) cdone = 1;
            else if (r == KL_TLS_ERROR) { fprintf(stderr, "client hs error\n"); return -1; }
        }
        if (!sdone) {
            KlTlsResult r = srv->handshake(srv, sfd);
            if (r == KL_TLS_OK) sdone = 1;
            else if (r == KL_TLS_ERROR) { fprintf(stderr, "server hs error\n"); return -1; }
        }
    }
    return (cdone && sdone) ? 0 : -1;
}

/* Write `msg` from `w` (on wfd), read it back on `r` (on rfd), assert equal. */
static void roundtrip(KlTls *w, int wfd, KlTls *r, int rfd, const char *msg) {
    size_t mlen = strlen(msg);
    size_t sent = 0;
    for (int i = 0; i < 200 && sent < mlen; i++) {
        kl_ssize_t n = w->write(w, wfd, msg + sent, mlen - sent);
        if (n > 0) sent += (size_t)n;
        else if (n < 0) { fprintf(stderr, "write err\n"); exit(1); }
    }
    assert(sent == mlen);

    char buf[512];
    size_t got = 0;
    for (int i = 0; i < 400 && got < mlen; i++) {
        kl_ssize_t n = r->read(r, rfd, buf + got, sizeof(buf) - got);
        if (n > 0) got += (size_t)n;
        else if (n < 0 && !r->at_eof(r)) { fprintf(stderr, "read err\n"); exit(1); }
    }
    assert(got == mlen);
    assert(memcmp(buf, msg, mlen) == 0);
}

static void axis1_socket_bio(KlAllocator *alloc,
                             PemPair *ca, PemPair *server, PemPair *client)
{
    printf("== Axis 1: socket-BIO (readiness) ==\n");

    /* Server ctx: leaf + key, trusting CA for mTLS, REQUIRED client auth. */
    KlTlsCtx *sctx = kl_tls_openssl_ctx_create_from_buf(
        (const unsigned char *)server->cert_pem, strlen(server->cert_pem),
        (const unsigned char *)server->key_pem, strlen(server->key_pem),
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem),
        KL_MTLS_REQUIRED, alloc);
    assert(sctx);
    const char *sp[] = {"h2", "http/1.1", NULL};
    assert(kl_tls_openssl_ctx_set_alpn(sctx, sp) == 0);

    /* Client ctx: trusts CA (verifies server) AND presents its own client cert
     * (for the server's mTLS REQUIRED). */
    KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_from_buf(
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem), alloc);
    assert(cctx);
    assert(kl_tls_openssl_client_ctx_set_cert(cctx,
        (const unsigned char *)client->cert_pem, strlen(client->cert_pem),
        (const unsigned char *)client->key_pem, strlen(client->key_pem)) == 0);
    const char *cp[] = {"http/1.1", "h2", NULL};
    assert(kl_tls_openssl_ctx_set_alpn(cctx, cp) == 0);

    KlTls *srv = kl_tls_openssl_create(sctx, alloc);
    KlTls *cli = kl_tls_openssl_create(cctx, alloc);
    assert(srv && cli);

    assert(kl_tls_openssl_set_hostname(cli, "server.local") == 0);

    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    assert(nonblock(fds[0]) == 0 && nonblock(fds[1]) == 0);
    int cfd = fds[0], sfd = fds[1];

    assert(drive_handshake(cli, cfd, srv, sfd) == 0);
    printf("  handshake complete\n");

    /* ALPN: server offered h2 first; client offered http/1.1 first. Server
     * preference wins → "h2". */
    const char *cn_alpn = cli->alpn_protocol(cli);
    const char *sn_alpn = srv->alpn_protocol(srv);
    printf("  ALPN client=%s server=%s\n", cn_alpn ? cn_alpn : "(none)",
           sn_alpn ? sn_alpn : "(none)");
    assert(cn_alpn && strcmp(cn_alpn, "h2") == 0);
    assert(sn_alpn && strcmp(sn_alpn, "h2") == 0);
    printf("  PASS: ALPN negotiated h2 (server preference)\n");

    /* Round-trip both directions. */
    roundtrip(cli, cfd, srv, sfd, "hello from client");
    roundtrip(srv, sfd, cli, cfd, "hello from server");
    printf("  PASS: socket-BIO round-trip both directions\n");

    /* mTLS: server sees the client's verified cert. */
    KlPeerCert pc;
    memset(&pc, 0, sizeof(pc));
    int have = srv->peer_cert(srv, &pc);
    assert(have == 0);
    printf("  peer_cert: verified=%d subject_cn='%s' issuer_cn='%s' san='%s'\n",
           pc.verified, pc.subject_cn, pc.issuer_cn, pc.san);
    printf("  peer_cert: fp=%.16s... not_before=%lld not_after=%lld der_len=%zu\n",
           pc.fingerprint_sha256, (long long)pc.not_before,
           (long long)pc.not_after, pc.der_len);
    assert(pc.verified == 1);
    assert(strcmp(pc.subject_cn, "client.local") == 0);
    assert(strstr(pc.san, "DNS:client.local") != NULL);
    assert(pc.der_len > 0 && pc.der != NULL);
    assert(strlen(pc.fingerprint_sha256) == 64);
    printf("  PASS: mTLS peer_cert returns verified client identity\n");

    cli->destroy(cli);
    srv->destroy(srv);
    kl_tls_openssl_ctx_destroy(sctx);
    kl_tls_openssl_ctx_destroy(cctx);
}

/* ── Axis 2: memory-BIO handshake + round-trip + clean-shutdown EOF ─ */

/* Shuttle all pending ciphertext from `from` into `to`. Returns bytes moved. */
static size_t pump(KlTls *from, KlTls *to) {
    size_t total = 0;
    unsigned char buf[4096];
    for (;;) {
        kl_ssize_t n = from->drain_output(from, buf, sizeof(buf));
        if (n <= 0) break;
        assert(to->feed_input(to, buf, (size_t)n) == 0);
        total += (size_t)n;
        if ((size_t)n < sizeof(buf)) break;
    }
    return total;
}

static void axis2_memory_bio(KlAllocator *alloc, PemPair *ca, PemPair *server)
{
    printf("== Axis 2: memory-BIO (completion) ==\n");

    KlTlsCtx *sctx = kl_tls_openssl_ctx_create_from_buf(
        (const unsigned char *)server->cert_pem, strlen(server->cert_pem),
        (const unsigned char *)server->key_pem, strlen(server->key_pem),
        NULL, 0, KL_MTLS_NONE, alloc);
    assert(sctx);
    KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_from_buf(
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem), alloc);
    assert(cctx);

    KlTls *srv = kl_tls_openssl_create(sctx, alloc);
    KlTls *cli = kl_tls_openssl_create(cctx, alloc);
    assert(srv && cli);
    assert(kl_tls_openssl_set_hostname(cli, "server.local") == 0);

    /* Enable memory-BIO mode by feeding an empty buffer to each first. */
    assert(cli->feed_input(cli, NULL, 0) == 0);
    assert(srv->feed_input(srv, NULL, 0) == 0);

    /* Drive both handshakes with NO sockets: step each, then pump ciphertext. */
    int cdone = 0, sdone = 0;
    for (int iter = 0; iter < 200 && (!cdone || !sdone); iter++) {
        if (!cdone) {
            KlTlsResult r = cli->handshake(cli, KL_INVALID_SOCKET);
            if (r == KL_TLS_OK) cdone = 1;
            else if (r == KL_TLS_ERROR) { fprintf(stderr, "cli hs err\n"); exit(1); }
        }
        if (!sdone) {
            KlTlsResult r = srv->handshake(srv, KL_INVALID_SOCKET);
            if (r == KL_TLS_OK) sdone = 1;
            else if (r == KL_TLS_ERROR) { fprintf(stderr, "srv hs err\n"); exit(1); }
        }
        pump(cli, srv);
        pump(srv, cli);
    }
    assert(cdone && sdone);
    printf("  handshake complete (no sockets)\n");

    /* App data client → server through read/write + feed/drain. */
    const char *msg = "memory-bio payload";
    size_t mlen = strlen(msg), sent = 0;
    while (sent < mlen) {
        kl_ssize_t n = cli->write(cli, KL_INVALID_SOCKET, msg + sent, mlen - sent);
        assert(n >= 0);
        sent += (size_t)n;
    }
    pump(cli, srv);
    char buf[256]; size_t got = 0;
    for (int i = 0; i < 100 && got < mlen; i++) {
        kl_ssize_t n = srv->read(srv, KL_INVALID_SOCKET, buf + got, sizeof(buf) - got);
        if (n > 0) got += (size_t)n;
    }
    assert(got == mlen && memcmp(buf, msg, mlen) == 0);
    assert(srv->at_eof(srv) == 0);   /* a successful read is NOT at_eof */
    printf("  PASS: memory-BIO round-trip (client->server)\n");

    /* And server → client. */
    const char *msg2 = "reply over memory-bio";
    size_t m2 = strlen(msg2); sent = 0;
    while (sent < m2) {
        kl_ssize_t n = srv->write(srv, KL_INVALID_SOCKET, msg2 + sent, m2 - sent);
        assert(n >= 0);
        sent += (size_t)n;
    }
    pump(srv, cli);
    got = 0;
    for (int i = 0; i < 100 && got < m2; i++) {
        kl_ssize_t n = cli->read(cli, KL_INVALID_SOCKET, buf + got, sizeof(buf) - got);
        if (n > 0) got += (size_t)n;
    }
    assert(got == m2 && memcmp(buf, msg2, m2) == 0);
    assert(cli->at_eof(cli) == 0);   /* a successful read is NOT at_eof */
    printf("  PASS: memory-BIO round-trip (server->client)\n");

    /* Clean shutdown from server → client's read() must report at_eof(). Because
     * at_eof() reflects the LATEST read, the successful read just above cleared it
     * and this EOF read sets it; it is not sticky from an earlier state. */
    srv->shutdown(srv, KL_INVALID_SOCKET);
    pump(srv, cli);
    kl_ssize_t rn = cli->read(cli, KL_INVALID_SOCKET, buf, sizeof(buf));
    assert(rn == -1);
    assert(cli->at_eof(cli) == 1);
    printf("  PASS: clean shutdown -> peer read()==-1 && at_eof()==1\n");

    cli->destroy(cli);
    srv->destroy(srv);
    kl_tls_openssl_ctx_destroy(sctx);
    kl_tls_openssl_ctx_destroy(cctx);
}

/* ── Hardening regression tests ──────────────────────────────────── */

/* Handshake a client/server pair over the memory-BIO axis (no sockets). Both
 * sessions are returned to the caller (not destroyed). Verifies against `ca`. */
static void mem_handshake(KlAllocator *alloc, KlTlsCtx *sctx, KlTlsCtx *cctx,
                          const char *sni, KlTls **out_srv, KlTls **out_cli)
{
    KlTls *srv = kl_tls_openssl_create(sctx, alloc);
    KlTls *cli = kl_tls_openssl_create(cctx, alloc);
    assert(srv && cli);
    if (sni)
        assert(kl_tls_openssl_set_hostname(cli, sni) == 0);
    assert(cli->feed_input(cli, NULL, 0) == 0);
    assert(srv->feed_input(srv, NULL, 0) == 0);
    int cdone = 0, sdone = 0, err = 0;
    for (int iter = 0; iter < 200 && (!cdone || !sdone); iter++) {
        if (!cdone) {
            KlTlsResult r = cli->handshake(cli, KL_INVALID_SOCKET);
            if (r == KL_TLS_OK) cdone = 1; else if (r == KL_TLS_ERROR) { err = 1; break; }
        }
        if (!sdone) {
            KlTlsResult r = srv->handshake(srv, KL_INVALID_SOCKET);
            if (r == KL_TLS_OK) sdone = 1; else if (r == KL_TLS_ERROR) { err = 1; break; }
        }
        pump(cli, srv);
        pump(srv, cli);
    }
    (void)err;
    *out_srv = srv;
    *out_cli = cli;
}

/* Return 1 iff a client/server handshake COMPLETES (both OK), else 0. Destroys
 * the sessions before returning. Used for negative (must-fail) cases. */
static int mem_handshake_ok(KlAllocator *alloc, KlTlsCtx *sctx, KlTlsCtx *cctx,
                            const char *sni)
{
    KlTls *srv = kl_tls_openssl_create(sctx, alloc);
    KlTls *cli = kl_tls_openssl_create(cctx, alloc);
    assert(srv && cli);
    if (sni)
        assert(kl_tls_openssl_set_hostname(cli, sni) == 0);
    assert(cli->feed_input(cli, NULL, 0) == 0);
    assert(srv->feed_input(srv, NULL, 0) == 0);
    int cdone = 0, sdone = 0, failed = 0;
    for (int iter = 0; iter < 200 && (!cdone || !sdone) && !failed; iter++) {
        if (!cdone) {
            KlTlsResult r = cli->handshake(cli, KL_INVALID_SOCKET);
            if (r == KL_TLS_OK) cdone = 1; else if (r == KL_TLS_ERROR) failed = 1;
        }
        if (!sdone) {
            KlTlsResult r = srv->handshake(srv, KL_INVALID_SOCKET);
            if (r == KL_TLS_OK) sdone = 1; else if (r == KL_TLS_ERROR) failed = 1;
        }
        pump(cli, srv);
        pump(srv, cli);
    }
    int ok = (cdone && sdone && !failed);
    cli->destroy(cli);
    srv->destroy(srv);
    return ok;
}

/* A second session's peer_cert() must NOT clobber a first session's returned DER
 * (per-session storage, not shared thread-local scratch). */
static void test_der_alpn_lifetime(KlAllocator *alloc, PemPair *ca, PemPair *server,
                                   PemPair *client)
{
    printf("== Finding 1: DER + ALPN lifetime (per-session storage) ==\n");

    KlTlsCtx *sctx = kl_tls_openssl_ctx_create_from_buf(
        (const unsigned char *)server->cert_pem, strlen(server->cert_pem),
        (const unsigned char *)server->key_pem, strlen(server->key_pem),
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem),
        KL_MTLS_REQUIRED, alloc);
    assert(sctx);
    KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_from_buf(
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem), alloc);
    assert(cctx);
    assert(kl_tls_openssl_client_ctx_set_cert(cctx,
        (const unsigned char *)client->cert_pem, strlen(client->cert_pem),
        (const unsigned char *)client->key_pem, strlen(client->key_pem)) == 0);

    /* Session A: extract the client cert, snapshot its DER. */
    KlTls *srvA, *cliA;
    mem_handshake(alloc, sctx, cctx, "server.local", &srvA, &cliA);
    KlPeerCert pcA;
    assert(srvA->peer_cert(srvA, &pcA) == 0);
    assert(pcA.der_len > 0 && pcA.der != NULL);
    unsigned char *snapshot = malloc(pcA.der_len);
    assert(snapshot);
    memcpy(snapshot, pcA.der, pcA.der_len);
    size_t snap_len = pcA.der_len;
    const uint8_t *A_der_ptr = pcA.der;

    /* Session B on the SAME thread: extract its own client cert. */
    KlTls *srvB, *cliB;
    mem_handshake(alloc, sctx, cctx, "server.local", &srvB, &cliB);
    KlPeerCert pcB;
    assert(srvB->peer_cert(srvB, &pcB) == 0);
    assert(pcB.der_len > 0 && pcB.der != NULL);
    /* Distinct backing storage: the pre-fix shared scratch would alias. */
    assert(pcB.der != A_der_ptr);

    /* A's DER (re-read from A's still-live buffer) is UNCHANGED. */
    assert(A_der_ptr[0] == snapshot[0]);
    assert(memcmp(A_der_ptr, snapshot, snap_len) == 0);
    printf("  PASS: session B peer_cert did not clobber session A's DER\n");

    /* reset() invalidates A's der_len (contract: valid only until reset). */
    srvA->reset(srvA);
    KlPeerCert pcA2;
    memset(&pcA2, 0, sizeof(pcA2));
    /* After reset the handshake is gone, so peer_cert() returns -1. */
    assert(srvA->peer_cert(srvA, &pcA2) == -1);
    printf("  PASS: reset() invalidates prior peer-cert extraction\n");

    free(snapshot);
    cliA->destroy(cliA); srvA->destroy(srvA);
    cliB->destroy(cliB); srvB->destroy(srvB);
    kl_tls_openssl_ctx_destroy(sctx);
    kl_tls_openssl_ctx_destroy(cctx);
}

/* Two simultaneous sessions handshaking/exchanging interleaved on one thread. */
static void test_two_simultaneous(KlAllocator *alloc, PemPair *ca, PemPair *server)
{
    printf("== Finding 1: two simultaneous sessions (interleaved) ==\n");
    KlTlsCtx *sctx = kl_tls_openssl_ctx_create_from_buf(
        (const unsigned char *)server->cert_pem, strlen(server->cert_pem),
        (const unsigned char *)server->key_pem, strlen(server->key_pem),
        NULL, 0, KL_MTLS_NONE, alloc);
    assert(sctx);
    KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_from_buf(
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem), alloc);
    assert(cctx);

    KlTls *srv1, *cli1, *srv2, *cli2;
    mem_handshake(alloc, sctx, cctx, "server.local", &srv1, &cli1);
    mem_handshake(alloc, sctx, cctx, "server.local", &srv2, &cli2);

    /* Interleave two round-trips through the two independent session pairs. */
    const char *m1 = "session one payload", *m2 = "session two payload";
    size_t l1 = strlen(m1), l2 = strlen(m2), s1 = 0, s2 = 0;
    while (s1 < l1) { kl_ssize_t n = cli1->write(cli1, KL_INVALID_SOCKET, m1 + s1, l1 - s1); assert(n >= 0); s1 += (size_t)n; }
    while (s2 < l2) { kl_ssize_t n = cli2->write(cli2, KL_INVALID_SOCKET, m2 + s2, l2 - s2); assert(n >= 0); s2 += (size_t)n; }
    pump(cli1, srv1);
    pump(cli2, srv2);
    char b1[128] = {0}, b2[128] = {0}; size_t g1 = 0, g2 = 0;
    for (int i = 0; i < 100 && g1 < l1; i++) { kl_ssize_t n = srv1->read(srv1, KL_INVALID_SOCKET, b1 + g1, sizeof(b1) - g1); if (n > 0) g1 += (size_t)n; }
    for (int i = 0; i < 100 && g2 < l2; i++) { kl_ssize_t n = srv2->read(srv2, KL_INVALID_SOCKET, b2 + g2, sizeof(b2) - g2); if (n > 0) g2 += (size_t)n; }
    assert(g1 == l1 && memcmp(b1, m1, l1) == 0);
    assert(g2 == l2 && memcmp(b2, m2, l2) == 0);
    printf("  PASS: two independent sessions round-tripped interleaved\n");

    cli1->destroy(cli1); srv1->destroy(srv1);
    cli2->destroy(cli2); srv2->destroy(srv2);
    kl_tls_openssl_ctx_destroy(sctx);
    kl_tls_openssl_ctx_destroy(cctx);
}

/* Hostname mismatch → handshake fails (SNI/verify name not in the cert SAN). */
static void test_hostname_mismatch(KlAllocator *alloc, PemPair *ca, PemPair *server)
{
    printf("== Findings 5/7: hostname mismatch -> handshake fails ==\n");
    KlTlsCtx *sctx = kl_tls_openssl_ctx_create_from_buf(
        (const unsigned char *)server->cert_pem, strlen(server->cert_pem),
        (const unsigned char *)server->key_pem, strlen(server->key_pem),
        NULL, 0, KL_MTLS_NONE, alloc);
    assert(sctx);
    KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_from_buf(
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem), alloc);
    assert(cctx);
    /* Cert SAN is server.local; ask for a different name. */
    int ok = mem_handshake_ok(alloc, sctx, cctx, "wrong.example");
    assert(ok == 0);
    printf("  PASS: mismatched SNI/verify name fails the handshake\n");
    kl_tls_openssl_ctx_destroy(sctx);
    kl_tls_openssl_ctx_destroy(cctx);
}

/* Untrusted CA → verify fails (client trusts a DIFFERENT CA than signed server). */
static void test_untrusted_ca(KlAllocator *alloc, PemPair *server)
{
    printf("== Finding 7: untrusted CA -> verify fails ==\n");
    /* A fresh, unrelated CA the client will trust; but the server leaf was
     * signed by the real CA, so verification must fail. */
    PemPair other_ca = {0};
    gen_cert("Other CA", 1, NULL, NULL, &other_ca, NULL, NULL);

    KlTlsCtx *sctx = kl_tls_openssl_ctx_create_from_buf(
        (const unsigned char *)server->cert_pem, strlen(server->cert_pem),
        (const unsigned char *)server->key_pem, strlen(server->key_pem),
        NULL, 0, KL_MTLS_NONE, alloc);
    assert(sctx);
    KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_from_buf(
        (const unsigned char *)other_ca.cert_pem, strlen(other_ca.cert_pem), alloc);
    assert(cctx);
    int ok = mem_handshake_ok(alloc, sctx, cctx, "server.local");
    assert(ok == 0);
    printf("  PASS: server cert under an untrusted CA fails verification\n");
    kl_tls_openssl_ctx_destroy(sctx);
    kl_tls_openssl_ctx_destroy(cctx);
    pem_pair_free(&other_ca);
}

/* mTLS REQUIRED but client presents no cert → handshake fails. */
static void test_missing_client_cert(KlAllocator *alloc, PemPair *ca, PemPair *server)
{
    printf("== Finding 6: mTLS REQUIRED + no client cert -> handshake fails ==\n");
    KlTlsCtx *sctx = kl_tls_openssl_ctx_create_from_buf(
        (const unsigned char *)server->cert_pem, strlen(server->cert_pem),
        (const unsigned char *)server->key_pem, strlen(server->key_pem),
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem),
        KL_MTLS_REQUIRED, alloc);
    assert(sctx);
    /* Client trusts the CA but does NOT set_cert: presents no client cert. */
    KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_from_buf(
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem), alloc);
    assert(cctx);
    int ok = mem_handshake_ok(alloc, sctx, cctx, "server.local");
    assert(ok == 0);
    printf("  PASS: REQUIRED client auth with no client cert fails\n");
    kl_tls_openssl_ctx_destroy(sctx);
    kl_tls_openssl_ctx_destroy(cctx);
}

/* mTLS config validation: OPTIONAL/REQUIRED without a CA, bad mode,
 * and mismatched ca_buf/ca_len are all rejected (ctor returns NULL). */
static void test_mtls_config_validation(KlAllocator *alloc, PemPair *server, PemPair *ca)
{
    printf("== Finding 6: mTLS config validation ==\n");
    const unsigned char *cert = (const unsigned char *)server->cert_pem;
    size_t clen = strlen(server->cert_pem);
    const unsigned char *key = (const unsigned char *)server->key_pem;
    size_t klen = strlen(server->key_pem);
    const unsigned char *cab = (const unsigned char *)ca->cert_pem;
    size_t calen = strlen(ca->cert_pem);

    /* REQUIRED but no CA → NULL. */
    assert(kl_tls_openssl_ctx_create_from_buf(cert, clen, key, klen, NULL, 0,
                                              KL_MTLS_REQUIRED, alloc) == NULL);
    /* OPTIONAL but no CA → NULL. */
    assert(kl_tls_openssl_ctx_create_from_buf(cert, clen, key, klen, NULL, 0,
                                              KL_MTLS_OPTIONAL, alloc) == NULL);
    /* Out-of-range mode → NULL. */
    assert(kl_tls_openssl_ctx_create_from_buf(cert, clen, key, klen, NULL, 0,
                                              (KlMtlsMode)99, alloc) == NULL);
    /* ca_buf set but ca_len 0 → NULL. */
    assert(kl_tls_openssl_ctx_create_from_buf(cert, clen, key, klen, cab, 0,
                                              KL_MTLS_NONE, alloc) == NULL);
    /* ca_buf NULL but ca_len non-zero → NULL. */
    assert(kl_tls_openssl_ctx_create_from_buf(cert, clen, key, klen, NULL, 5,
                                              KL_MTLS_NONE, alloc) == NULL);
    /* Valid REQUIRED + CA → non-NULL. */
    KlTlsCtx *ok = kl_tls_openssl_ctx_create_from_buf(cert, clen, key, klen,
                                                      cab, calen, KL_MTLS_REQUIRED, alloc);
    assert(ok != NULL);
    kl_tls_openssl_ctx_destroy(ok);
    printf("  PASS: invalid mTLS configs rejected, valid one accepted\n");
}

/* Completion-buffer boundary: feed_input rejects oversized + NULL. */
static void test_feed_input_boundary(KlAllocator *alloc, PemPair *ca)
{
    printf("== Finding 3: feed_input boundary (oversize + NULL) ==\n");
    KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_from_buf(
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem), alloc);
    assert(cctx);
    KlTls *cli = kl_tls_openssl_create(cctx, alloc);
    assert(cli);

    /* Enable completion mode. */
    assert(cli->feed_input(cli, NULL, 0) == 0);
    /* len==0 with NULL is a no-op success. */
    assert(cli->feed_input(cli, NULL, 0) == 0);
    /* NULL buffer with non-zero len is rejected. */
    assert(cli->feed_input(cli, NULL, 16) == -1);
    /* Oversized chunk (> 256 KiB cap) is rejected. */
    size_t huge = (size_t)(256 * 1024) + 1;
    unsigned char *blob = calloc(1, huge);
    assert(blob);
    assert(cli->feed_input(cli, blob, huge) == -1);
    free(blob);
    /* drain_output: NULL buf with non-zero cap is rejected; cap 0 is a no-op. */
    unsigned char tmp[16];
    assert(cli->drain_output(cli, NULL, 8) == -1);
    assert(cli->drain_output(cli, tmp, 0) == 0);

    cli->destroy(cli);
    kl_tls_openssl_ctx_destroy(cctx);
    printf("  PASS: feed_input/drain_output reject oversize + NULL args\n");
}

/* from_buf boundary: a ctor rejects len==0 / NULL buffers. */
static void test_from_buf_boundary(KlAllocator *alloc, PemPair *server, PemPair *ca)
{
    printf("== Finding 2: from_buf boundary (len==0 / NULL rejected) ==\n");
    const unsigned char *cert = (const unsigned char *)server->cert_pem;
    size_t clen = strlen(server->cert_pem);
    const unsigned char *key = (const unsigned char *)server->key_pem;
    size_t klen = strlen(server->key_pem);

    /* Zero-length cert buffer → bio_new_mem_checked rejects → ctor NULL. */
    assert(kl_tls_openssl_ctx_create_from_buf(cert, 0, key, klen, NULL, 0,
                                              KL_MTLS_NONE, alloc) == NULL);
    /* Zero-length key buffer → ctor NULL. */
    assert(kl_tls_openssl_ctx_create_from_buf(cert, clen, key, 0, NULL, 0,
                                              KL_MTLS_NONE, alloc) == NULL);
    /* NULL cert buffer → ctor NULL. */
    assert(kl_tls_openssl_ctx_create_from_buf(NULL, 0, key, klen, NULL, 0,
                                              KL_MTLS_NONE, alloc) == NULL);
    /* Client from_buf: non-NULL CA with len 0 → NULL. */
    assert(kl_tls_openssl_client_ctx_create_from_buf(
        (const unsigned char *)ca->cert_pem, 0, alloc) == NULL);
    printf("  PASS: from_buf ctors reject empty/NULL PEM buffers\n");
}

/* Insecure client ctx opt-out accepts an untrusted server. */
static void test_insecure_client(KlAllocator *alloc, PemPair *server)
{
    printf("== Finding 7: explicit insecure client ctx (verify-none) ==\n");
    KlTlsCtx *sctx = kl_tls_openssl_ctx_create_from_buf(
        (const unsigned char *)server->cert_pem, strlen(server->cert_pem),
        (const unsigned char *)server->key_pem, strlen(server->key_pem),
        NULL, 0, KL_MTLS_NONE, alloc);
    assert(sctx);
    /* verify-none: no CA needed, no hostname check: handshake completes even
     * though the client trusts nothing. */
    KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_insecure(alloc);
    assert(cctx);
    int ok = mem_handshake_ok(alloc, sctx, cctx, NULL);
    assert(ok == 1);
    printf("  PASS: insecure ctx handshakes without CA/hostname verification\n");
    kl_tls_openssl_ctx_destroy(sctx);
    kl_tls_openssl_ctx_destroy(cctx);
}

/* peer_cert(NULL) must return -1 (no crash, no write through NULL). */
static void test_peer_cert_null(KlAllocator *alloc, PemPair *ca, PemPair *server,
                                PemPair *client)
{
    printf("== Finding 3: peer_cert(NULL) returns -1 ==\n");
    KlTlsCtx *sctx = kl_tls_openssl_ctx_create_from_buf(
        (const unsigned char *)server->cert_pem, strlen(server->cert_pem),
        (const unsigned char *)server->key_pem, strlen(server->key_pem),
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem),
        KL_MTLS_REQUIRED, alloc);
    assert(sctx);
    KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_from_buf(
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem), alloc);
    assert(cctx);
    assert(kl_tls_openssl_client_ctx_set_cert(cctx,
        (const unsigned char *)client->cert_pem, strlen(client->cert_pem),
        (const unsigned char *)client->key_pem, strlen(client->key_pem)) == 0);

    KlTls *srv, *cli;
    mem_handshake(alloc, sctx, cctx, "server.local", &srv, &cli);
    /* Handshake complete, a client cert is present, yet NULL out → -1. */
    assert(srv->peer_cert(srv, NULL) == -1);
    /* Sanity: with a real out it still succeeds. */
    KlPeerCert pc;
    assert(srv->peer_cert(srv, &pc) == 0);
    printf("  PASS: peer_cert(NULL) -> -1 (and non-NULL still works)\n");

    cli->destroy(cli); srv->destroy(srv);
    kl_tls_openssl_ctx_destroy(sctx);
    kl_tls_openssl_ctx_destroy(cctx);
}

/* A second full handshake after reset() on the SAME sessions round-trips. */
static void test_second_handshake_after_reset(KlAllocator *alloc, PemPair *ca,
                                               PemPair *server)
{
    printf("== Finding 5: second handshake after reset() round-trips ==\n");
    KlTlsCtx *sctx = kl_tls_openssl_ctx_create_from_buf(
        (const unsigned char *)server->cert_pem, strlen(server->cert_pem),
        (const unsigned char *)server->key_pem, strlen(server->key_pem),
        NULL, 0, KL_MTLS_NONE, alloc);
    assert(sctx);
    KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_from_buf(
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem), alloc);
    assert(cctx);

    KlTls *srv = kl_tls_openssl_create(sctx, alloc);
    KlTls *cli = kl_tls_openssl_create(cctx, alloc);
    assert(srv && cli);

    /* First handshake + round-trip over sockets (socket-BIO axis). */
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    assert(nonblock(fds[0]) == 0 && nonblock(fds[1]) == 0);
    assert(kl_tls_openssl_set_hostname(cli, "server.local") == 0);
    assert(drive_handshake(cli, fds[0], srv, fds[1]) == 0);
    roundtrip(cli, fds[0], srv, fds[1], "first handshake payload");
    printf("  first handshake OK\n");

    /* reset() both, close the old fds, and handshake again on fresh sockets. */
    cli->reset(cli);
    srv->reset(srv);
    close(fds[0]); close(fds[1]);

    int fds2[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds2) == 0);
    assert(nonblock(fds2[0]) == 0 && nonblock(fds2[1]) == 0);
    assert(kl_tls_openssl_set_hostname(cli, "server.local") == 0);
    assert(drive_handshake(cli, fds2[0], srv, fds2[1]) == 0);
    roundtrip(cli, fds2[0], srv, fds2[1], "second handshake payload");
    printf("  PASS: second handshake after reset() round-trips\n");

    close(fds2[0]); close(fds2[1]);
    cli->destroy(cli); srv->destroy(srv);
    kl_tls_openssl_ctx_destroy(sctx);
    kl_tls_openssl_ctx_destroy(cctx);
}

/* ── reset() after a clean close: each connection on a fresh SSL object ─────────────────────── */

/* A server connection slot ends its connection with shutdown() (close_notify sent) and reset(), as
 * kl_internal_http_conn_release does, and the next peer handshakes on the same KlTls. The SSL_clear() reset
 * kept the closed connection's SSL_SESSION, and an OpenSSL 3.0 server before 3.0.17 took it as
 * resumed by the next TLS 1.3 ClientHello: the ServerHello carried a pre_shared_key extension the
 * client never offered, and the client aborted. Each round below is a new peer. */
static int g_reuse_fail;
#define REUSE_CHECK(cond, ...) do { if (!(cond)) { printf("  FAIL: "); printf(__VA_ARGS__); \
        printf("\n"); ERR_print_errors_fp(stdout); g_reuse_fail++; } } while (0)

static void raw_ctx_use_pem(SSL_CTX *ctx, const PemPair *p)
{
    BIO *b = BIO_new_mem_buf(p->cert_pem, -1);
    X509 *x = PEM_read_bio_X509(b, NULL, NULL, NULL);
    BIO_free(b);
    b = BIO_new_mem_buf(p->key_pem, -1);
    EVP_PKEY *k = PEM_read_bio_PrivateKey(b, NULL, NULL, NULL);
    BIO_free(b);
    assert(x && k);
    assert(SSL_CTX_use_certificate(ctx, x) == 1);
    assert(SSL_CTX_use_PrivateKey(ctx, k) == 1);
    X509_free(x);
    EVP_PKEY_free(k);
}

static void raw_ctx_trust(SSL_CTX *ctx, const PemPair *ca)
{
    BIO *b = BIO_new_mem_buf(ca->cert_pem, -1);
    X509 *x = PEM_read_bio_X509(b, NULL, NULL, NULL);
    BIO_free(b);
    assert(x);
    assert(X509_STORE_add_cert(SSL_CTX_get_cert_store(ctx), x) == 1);
    X509_free(x);
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
}

/* Handshake a raw OpenSSL peer `raw` (on its own fd) against the adapter session `kt` on `kfd`.
 * 0 when both complete, -1 when either fails. */
static int drive_raw(SSL *raw, KlTls *kt, int kfd)
{
    int rdone = 0, kdone = 0;
    for (int iter = 0; iter < 400 && (!rdone || !kdone); iter++) {
        if (!rdone) {
            int r = SSL_do_handshake(raw);
            if (r == 1) {
                rdone = 1;
            } else {
                int e = SSL_get_error(raw, r);
                if (e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE)
                    return -1;
            }
        }
        if (!kdone) {
            KlTlsResult r = kt->handshake(kt, kfd);
            if (r == KL_TLS_OK) kdone = 1;
            else if (r == KL_TLS_ERROR) return -1;
        }
    }
    return (rdone && kdone) ? 0 : -1;
}

/* Read `want` bytes of application data on a raw SSL (non-blocking fd). */
static int raw_read_all(SSL *raw, char *buf, int want)
{
    int got = 0;
    for (int i = 0; i < 400 && got < want; i++) {
        int n = SSL_read(raw, buf + got, want - got);
        if (n > 0) { got += n; continue; }
        int e = SSL_get_error(raw, n);
        if (e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE)
            return -1;
    }
    return got;
}

/* The checks every round makes on the server session once it has handshaken: the negotiated ALPN,
 * the verified client certificate, and a DER that stays put across a repeat call. */
static void reuse_check_server_session(KlTls *srv, int round)
{
    const char *alpn = srv->alpn_protocol(srv);
    REUSE_CHECK(alpn && strcmp(alpn, "h2") == 0, "round %d: server ALPN %s, expected h2", round,
                alpn ? alpn : "(none)");
    KlPeerCert pc, pc2;
    REUSE_CHECK(srv->peer_cert(srv, &pc) == 0, "round %d: no peer certificate", round);
    REUSE_CHECK(pc.verified == 1 && strcmp(pc.subject_cn, "client.local") == 0,
                "round %d: peer certificate verified %d cn %s", round, pc.verified, pc.subject_cn);
    REUSE_CHECK(pc.der && pc.der_len > 0, "round %d: no peer certificate DER", round);
    REUSE_CHECK(srv->peer_cert(srv, &pc2) == 0 && pc2.der == pc.der && pc2.der_len == pc.der_len,
                "round %d: peer certificate DER moved within the session", round);
}

static void reuse_check_after_reset(KlTls *srv, int round)
{
    KlPeerCert pc;
    REUSE_CHECK(srv->alpn_protocol(srv) == NULL, "round %d: ALPN survived reset()", round);
    REUSE_CHECK(srv->peer_cert(srv, &pc) == -1, "round %d: peer certificate survived reset()", round);
}

static void test_server_reuse_after_clean_close(KlAllocator *alloc, PemPair *ca, PemPair *server,
                                                PemPair *client)
{
    printf("== reset() after a clean close: the next handshake on the same server session ==\n");
    int f0 = g_reuse_fail;
    KlTlsCtx *sctx = kl_tls_openssl_ctx_create_from_buf(
        (const unsigned char *)server->cert_pem, strlen(server->cert_pem),
        (const unsigned char *)server->key_pem, strlen(server->key_pem),
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem),
        KL_MTLS_REQUIRED, alloc);
    assert(sctx);
    const char *sp[] = {"h2", "http/1.1", NULL};
    assert(kl_tls_openssl_ctx_set_alpn(sctx, sp) == 0);

    /* Socket BIO: raw OpenSSL clients pin the protocol version. The order covers every pair of
     * consecutive versions after a clean close: TLS 1.3 after 1.3 (the OpenSSL 3.0 failure: a kept
     * 1.2 session does not trigger it), 1.2 after 1.3, 1.3 after 1.2 (LibreSSL negotiated 1.2
     * there) and 1.2 after 1.2; and two TLS 1.2 connections released WITHOUT shutdown(), as an
     * abortive release (no close_notify), followed by 1.3 and 1.2 (LibreSSL failed the next
     * handshake after one). */
    static const int vers[] = { TLS1_3_VERSION, TLS1_3_VERSION, TLS1_3_VERSION, TLS1_2_VERSION,
                                TLS1_3_VERSION, TLS1_2_VERSION, TLS1_2_VERSION, TLS1_3_VERSION,
                                TLS1_2_VERSION, TLS1_2_VERSION, TLS1_3_VERSION };
    static const int noshut[] = { 0, 0, 0, 0, 0, 0, 1, 0, 1, 0, 0 };
    enum { ROUNDS = (int)(sizeof(vers) / sizeof(vers[0])) };
    SSL_CTX *rc = SSL_CTX_new(TLS_client_method());
    assert(rc);
    raw_ctx_trust(rc, ca);
    raw_ctx_use_pem(rc, client);
    static const unsigned char alpn_wire[] = "\x02h2\x08http/1.1";
    assert(SSL_CTX_set_alpn_protos(rc, alpn_wire, sizeof(alpn_wire) - 1) == 0);

    KlTls *srv = kl_tls_openssl_create(sctx, alloc);
    assert(srv);
    for (int round = 1; round <= ROUNDS; round++) {
        int ver = vers[round - 1];
        int fds[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
        assert(nonblock(fds[0]) == 0 && nonblock(fds[1]) == 0);
        int cfd = fds[0], sfd = fds[1];
        SSL *c = SSL_new(rc);
        assert(c);
        SSL_set_fd(c, cfd);
        SSL_set_connect_state(c);
        assert(SSL_set_min_proto_version(c, ver) == 1 && SSL_set_max_proto_version(c, ver) == 1);
        assert(SSL_set_tlsext_host_name(c, "server.local") == 1);

        int hs = drive_raw(c, srv, sfd);
        REUSE_CHECK(hs == 0, "round %d (%s): handshake on a server session reset after %s", round,
                    ver == TLS1_3_VERSION ? "TLS 1.3" : "TLS 1.2",
                    round == 1 ? "creation"
                               : noshut[round - 2] ? "a close without close_notify" : "a clean close");
        if (hs != 0) {
            SSL_free(c);
            close(cfd);
            close(sfd);
            break;
        }
        REUSE_CHECK(SSL_version(c) == ver, "round %d: negotiated version %x", round, SSL_version(c));
        REUSE_CHECK(!SSL_session_reused(c), "round %d: a new client resumed", round);
        reuse_check_server_session(srv, round);

        /* Application data, then the server's clean close (close_notify), as a slot release. */
        static const char reply[] = "reply";
        size_t sent = 0;
        for (int i = 0; i < 200 && sent < 5; i++) {
            kl_ssize_t n = srv->write(srv, sfd, reply + sent, 5 - sent);
            REUSE_CHECK(n >= 0, "round %d: server write failed", round);
            sent += (size_t)n;
        }
        char buf[8];
        REUSE_CHECK(raw_read_all(c, buf, 5) == 5 && memcmp(buf, "reply", 5) == 0,
                    "round %d: client did not read the reply", round);
        if (!noshut[round - 1]) {
            REUSE_CHECK(srv->shutdown(srv, sfd) == KL_TLS_OK, "round %d: close_notify not sent",
                        round);
            int z = SSL_read(c, buf, sizeof(buf));
            REUSE_CHECK(z <= 0 && SSL_get_error(c, z) == SSL_ERROR_ZERO_RETURN,
                        "round %d: client did not see close_notify", round);
        }
        srv->reset(srv);
        reuse_check_after_reset(srv, round);
        SSL_free(c);
        close(cfd);
        close(sfd);
    }
    if (g_reuse_fail == f0)
        printf("  PASS: socket BIO, %d connections (TLS 1.3 and 1.2 in every order), each after "
               "reset(), with and without shutdown()\n", ROUNDS);
    srv->destroy(srv);
    SSL_CTX_free(rc);

    /* Memory BIO (completion mode): adapter clients, a new one per round. */
    KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_from_buf(
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem), alloc);
    assert(cctx);
    assert(kl_tls_openssl_client_ctx_set_cert(cctx,
        (const unsigned char *)client->cert_pem, strlen(client->cert_pem),
        (const unsigned char *)client->key_pem, strlen(client->key_pem)) == 0);
    const char *cp[] = {"h2", NULL};
    assert(kl_tls_openssl_ctx_set_alpn(cctx, cp) == 0);
    srv = kl_tls_openssl_create(sctx, alloc);
    assert(srv);
    f0 = g_reuse_fail;
    for (int round = 1; round <= 4; round++) {
        KlTls *cli = kl_tls_openssl_create(cctx, alloc);
        assert(cli);
        assert(kl_tls_openssl_set_hostname(cli, "server.local") == 0);
        assert(cli->feed_input(cli, NULL, 0) == 0);
        assert(srv->feed_input(srv, NULL, 0) == 0);
        int cdone = 0, sdone = 0, failed = 0;
        for (int iter = 0; iter < 200 && (!cdone || !sdone) && !failed; iter++) {
            if (!cdone) {
                KlTlsResult r = cli->handshake(cli, KL_INVALID_SOCKET);
                if (r == KL_TLS_OK) cdone = 1; else if (r == KL_TLS_ERROR) failed = 1;
            }
            if (!sdone) {
                KlTlsResult r = srv->handshake(srv, KL_INVALID_SOCKET);
                if (r == KL_TLS_OK) sdone = 1; else if (r == KL_TLS_ERROR) failed = 1;
            }
            pump(cli, srv);
            pump(srv, cli);
        }
        REUSE_CHECK(cdone && sdone && !failed,
                    "memory BIO round %d: handshake on a server session reset after a clean close",
                    round);
        if (!cdone || !sdone || failed) {
            cli->destroy(cli);
            break;
        }
        reuse_check_server_session(srv, round);
        REUSE_CHECK(srv->shutdown(srv, KL_INVALID_SOCKET) == KL_TLS_OK,
                    "memory BIO round %d: close_notify not sent", round);
        pump(srv, cli);
        char buf[8];
        REUSE_CHECK(cli->read(cli, KL_INVALID_SOCKET, buf, sizeof(buf)) == -1 && cli->at_eof(cli),
                    "memory BIO round %d: client did not see close_notify", round);
        srv->reset(srv);
        reuse_check_after_reset(srv, round);
        cli->destroy(cli);
    }
    if (g_reuse_fail == f0)
        printf("  PASS: memory BIO, 4 connections, each after shutdown() + reset()\n");
    srv->destroy(srv);
    kl_tls_openssl_ctx_destroy(cctx);
    kl_tls_openssl_ctx_destroy(sctx);
}

/* A client session reset after a clean close: the next connection is a full handshake (no session
 * of the previous connection is offered), and the expected server name set before the reset still
 * applies: SNI and verification, without a second set_hostname(). */
static void test_client_reset_after_clean_close(KlAllocator *alloc, PemPair *ca, PemPair *server,
                                                PemPair *other)
{
    printf("== reset() after a clean close: a client session's next connection ==\n");
    int f0 = g_reuse_fail;
    SSL_CTX *rs = SSL_CTX_new(TLS_server_method());   /* issues session tickets (the default) */
    SSL_CTX *ro = SSL_CTX_new(TLS_server_method());   /* a server whose certificate names other.local */
    assert(rs && ro);
    raw_ctx_use_pem(rs, server);
    raw_ctx_use_pem(ro, other);
    assert(SSL_CTX_set_session_id_context(rs, (const unsigned char *)"keel", 4) == 1);

    KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_from_buf(
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem), alloc);
    assert(cctx);
    KlTls *cli = kl_tls_openssl_create(cctx, alloc);
    assert(cli);
    assert(kl_tls_openssl_set_hostname(cli, "server.local") == 0);

    for (int round = 1; round <= 3; round++) {
        int fds[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
        assert(nonblock(fds[0]) == 0 && nonblock(fds[1]) == 0);
        int cfd = fds[0], sfd = fds[1];
        SSL *s = SSL_new(round < 3 ? rs : ro);
        assert(s);
        SSL_set_fd(s, sfd);
        SSL_set_accept_state(s);
        int hs = drive_raw(s, cli, cfd);
        if (round == 3) {
            /* The name set before the resets is still checked: other.local is refused. */
            REUSE_CHECK(hs != 0, "client accepted other.local after reset(): the expected name was lost");
            ERR_clear_error();
        } else {
            REUSE_CHECK(hs == 0, "client round %d: handshake after reset()", round);
            if (hs != 0) {
                SSL_free(s);
                close(cfd);
                close(sfd);
                break;
            }
            const char *sni = SSL_get_servername(s, TLSEXT_NAMETYPE_host_name);
            REUSE_CHECK(sni && strcmp(sni, "server.local") == 0, "client round %d: SNI %s", round,
                        sni ? sni : "(none)");
            REUSE_CHECK(!SSL_session_reused(s),
                        "client round %d: the previous connection's session was offered and resumed",
                        round);
            /* Server data (and, in TLS 1.3, its session tickets) reach the client, then the client
             * closes cleanly: the case where SSL_clear keeps the session. */
            assert(SSL_write(s, "hi", 2) == 2);
            char buf[4];
            int got = 0;
            for (int i = 0; i < 200 && got < 2; i++) {
                kl_ssize_t n = cli->read(cli, cfd, buf + got, sizeof(buf) - (size_t)got);
                REUSE_CHECK(n >= 0, "client round %d: read failed", round);
                got += (int)n;
            }
            REUSE_CHECK(got == 2 && memcmp(buf, "hi", 2) == 0, "client round %d: no data", round);
            REUSE_CHECK(cli->shutdown(cli, cfd) == KL_TLS_OK, "client round %d: close_notify", round);
        }
        cli->reset(cli);
        SSL_free(s);
        close(cfd);
        close(sfd);
    }
    if (g_reuse_fail == f0)
        printf("  PASS: full handshake after reset(), server name kept for SNI and verification\n");
    cli->destroy(cli);
    kl_tls_openssl_ctx_destroy(cctx);
    SSL_CTX_free(rs);
    SSL_CTX_free(ro);
}

/* reset() under a failed allocation inside the library (OpenSSL 3 only: the allocation hook
 * CRYPTO_set_mem_functions is installed first thing in main, a pass-through until armed). Each
 * allocation of one reset() fails in turn. The session must then refuse its next handshake, or, if
 * the library tolerated that failure, work in full (on a client: still checking the server name);
 * a refused session must not write over the previous connection; and the next reset() recovers. */
#if !defined(OPENSSL_IS_BORINGSSL) && !defined(LIBRESSL_VERSION_NUMBER) && \
    defined(OPENSSL_VERSION_NUMBER) && OPENSSL_VERSION_NUMBER >= 0x30000000L
#define KL_E2E_OSSL_ALLOC_HOOK 1
static int g_oom_hooked, g_oom_armed, g_oom_count, g_oom_target;
static void *oom_malloc(size_t n, const char *file, int line)
{
    (void)file; (void)line;
    if (g_oom_armed && ++g_oom_count == g_oom_target)
        return NULL;
    return malloc(n);
}
static void *oom_realloc(void *p, size_t n, const char *file, int line)
{
    (void)file; (void)line;
    if (g_oom_armed && ++g_oom_count == g_oom_target)
        return NULL;
    return realloc(p, n);
}
static void oom_free(void *p, const char *file, int line)
{
    (void)file; (void)line;
    free(p);
}
#endif

static void test_reset_alloc_failure(KlAllocator *alloc, PemPair *ca, PemPair *server,
                                     PemPair *other)
{
#if !defined(KL_E2E_OSSL_ALLOC_HOOK)
    (void)alloc; (void)ca; (void)server; (void)other;
    printf("== reset() under a failed library allocation: OpenSSL 3 only, skipped ==\n");
#else
    if (!g_oom_hooked) {
        printf("== reset() under a failed library allocation: allocation hook refused, skipped ==\n");
        return;
    }
    printf("== reset() under a failed library allocation: refused or whole, then recovered ==\n");
    KlTlsCtx *sctx = kl_tls_openssl_ctx_create_from_buf(
        (const unsigned char *)server->cert_pem, strlen(server->cert_pem),
        (const unsigned char *)server->key_pem, strlen(server->key_pem),
        NULL, 0, KL_MTLS_NONE, alloc);
    KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_from_buf(
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem), alloc);
    SSL_CTX *rc = SSL_CTX_new(TLS_client_method());   /* raw peer of the server session */
    SSL_CTX *rs = SSL_CTX_new(TLS_server_method());   /* raw peers of the client session */
    SSL_CTX *ro = SSL_CTX_new(TLS_server_method());
    assert(sctx && cctx && rc && rs && ro);
    raw_ctx_trust(rc, ca);
    raw_ctx_use_pem(rs, server);
    raw_ctx_use_pem(ro, other);

    for (int side = 0; side < 2; side++) {   /* 0: server session; 1: client session with a name */
        int f0 = g_reuse_fail, points = 0, refused = 0;
        KlTls *t = kl_tls_openssl_create(side ? cctx : sctx, alloc);
        assert(t);
        if (side)
            assert(kl_tls_openssl_set_hostname(t, "server.local") == 0);
        for (int n = 0; n < 2000; n++) {
            /* n == 0: no failure, the connection every armed reset follows (established). */
            if (n > 0) {
                g_oom_count = 0;
                g_oom_target = n;
                g_oom_armed = 1;
                t->reset(t);
                g_oom_armed = 0;
                ERR_clear_error();
                if (g_oom_count < n)
                    break;   /* past the last allocation of a reset */
                points++;
            }
            for (int pass = (n > 0 ? 0 : 1); pass < 2; pass++) {
                /* pass 0: the session the failed reset left; pass 1: after a plain reset(). */
                if (pass == 1 && n > 0)
                    t->reset(t);
                int fds[2];
                assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
                assert(nonblock(fds[0]) == 0 && nonblock(fds[1]) == 0);
                int kfd = side ? fds[0] : fds[1], pfd = side ? fds[1] : fds[0];
                SSL *peer = SSL_new(side ? (pass ? rs : ro) : rc);
                assert(peer);
                SSL_set_fd(peer, pfd);
                if (side)
                    SSL_set_accept_state(peer);
                else
                    SSL_set_connect_state(peer);
                int hs;
                if (pass == 0 && t->handshake(t, kfd) == KL_TLS_ERROR) {
                    refused++;
                    REUSE_CHECK(t->write(t, kfd, "x", 1) <= 0,
                                "%s, allocation %d: a refused session wrote application data",
                                side ? "client" : "server", n);
                } else if (pass == 0 && side) {
                    hs = drive_raw(peer, t, kfd);
                    REUSE_CHECK(hs != 0, "client, allocation %d: reset() went on without the "
                                "server name (other.local accepted)", n);
                } else {
                    hs = drive_raw(peer, t, kfd);
                    REUSE_CHECK(hs == 0, "%s, allocation %d: handshake after %s",
                                side ? "client" : "server", n,
                                pass ? "the recovering reset()" : "a reset() that reported success");
                }
                ERR_clear_error();
                SSL_free(peer);
                close(fds[0]);
                close(fds[1]);
            }
        }
        REUSE_CHECK(points > 0 && refused > 0, "%s: %d allocation points, %d refused",
                    side ? "client" : "server", points, refused);
        if (g_reuse_fail == f0)
            printf("  PASS: %s session, %d allocation points in reset(): %d refused, the rest whole; "
                   "each recovered\n", side ? "client" : "server", points, refused);
        t->destroy(t);
    }
    SSL_CTX_free(rc);
    SSL_CTX_free(rs);
    SSL_CTX_free(ro);
    kl_tls_openssl_ctx_destroy(cctx);
    kl_tls_openssl_ctx_destroy(sctx);
#endif
}

/* Numeric-IP SAN: matching IP verifies, wrong IP fails. */
static void test_ip_san(KlAllocator *alloc, EVP_PKEY *ca_key, X509 *ca_crt,
                        PemPair *ca)
{
    printf("== Finding 4: numeric-IP SAN verification ==\n");
    /* A server leaf whose ONLY SAN is the IP 127.0.0.1, signed by the CA. */
    PemPair ipsrv = {0};
    gen_cert_ip_san("127.0.0.1", ca_key, ca_crt, &ipsrv);

    KlTlsCtx *sctx = kl_tls_openssl_ctx_create_from_buf(
        (const unsigned char *)ipsrv.cert_pem, strlen(ipsrv.cert_pem),
        (const unsigned char *)ipsrv.key_pem, strlen(ipsrv.key_pem),
        NULL, 0, KL_MTLS_NONE, alloc);
    assert(sctx);
    KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_from_buf(
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem), alloc);
    assert(cctx);

    /* Positive: verify against the matching IP literal. */
    int ok = mem_handshake_ok(alloc, sctx, cctx, "127.0.0.1");
    assert(ok == 1);
    printf("  PASS: matching IP-SAN verifies\n");

    /* Negative: a different IP literal must fail (IP-SAN mismatch). */
    ok = mem_handshake_ok(alloc, sctx, cctx, "127.0.0.2");
    assert(ok == 0);
    printf("  PASS: wrong IP-SAN fails verification\n");

    kl_tls_openssl_ctx_destroy(sctx);
    kl_tls_openssl_ctx_destroy(cctx);
    pem_pair_free(&ipsrv);
}

/* Strict vs lenient truncation over the REAL socket-BIO readiness
 * path. The peer fd is closed WITHOUT a TLS close_notify (abrupt transport EOF).
 *   strict (default):     read() == -1 && at_eof() == 0  (truncation is an error)
 *   lenient (allow=1):    read() == -1 && at_eof() == 1  (treated as clean EOF)
 */
static void run_truncation_case(KlAllocator *alloc, PemPair *ca, PemPair *server,
                                int allow_truncation)
{
    KlTlsCtx *sctx = kl_tls_openssl_ctx_create_from_buf(
        (const unsigned char *)server->cert_pem, strlen(server->cert_pem),
        (const unsigned char *)server->key_pem, strlen(server->key_pem),
        NULL, 0, KL_MTLS_NONE, alloc);
    assert(sctx);
    KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_from_buf(
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem), alloc);
    assert(cctx);
    /* The truncation policy is a CLIENT-side reader concern; set it on the
     * client ctx so the client session inherits it. */
    assert(kl_tls_openssl_ctx_set_allow_truncation(cctx, allow_truncation) == 0);

    KlTls *srv = kl_tls_openssl_create(sctx, alloc);
    KlTls *cli = kl_tls_openssl_create(cctx, alloc);
    assert(srv && cli);
    assert(kl_tls_openssl_set_hostname(cli, "server.local") == 0);

    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    assert(nonblock(fds[0]) == 0 && nonblock(fds[1]) == 0);
    int cfd = fds[0], sfd = fds[1];
    assert(drive_handshake(cli, cfd, srv, sfd) == 0);

    /* Server writes one payload, then ABRUPTLY closes its fd: no shutdown(). */
    const char *msg = "pre-truncation body";
    size_t mlen = strlen(msg), sent = 0;
    for (int i = 0; i < 200 && sent < mlen; i++) {
        kl_ssize_t n = srv->write(srv, sfd, msg + sent, mlen - sent);
        if (n > 0) sent += (size_t)n;
    }
    assert(sent == mlen);
    close(sfd);                    /* abrupt transport EOF, no close_notify */
    srv->destroy(srv);             /* server session gone */

    /* Client drains the payload, then the next read hits the abrupt EOF. */
    char buf[256]; size_t got = 0; int saw_eof_result = 0;
    for (int i = 0; i < 400; i++) {
        kl_ssize_t n = cli->read(cli, cfd, buf + got, sizeof(buf) - got);
        if (n > 0) { got += (size_t)n; continue; }
        if (n == 0) continue;      /* WANT_READ (readiness): retry */
        /* n < 0: terminal. Consult at_eof(). */
        saw_eof_result = 1;
        if (allow_truncation) {
            assert(cli->at_eof(cli) == 1);
        } else {
            assert(cli->at_eof(cli) == 0);
        }
        break;
    }
    assert(got == mlen && memcmp(buf, msg, mlen) == 0);
    assert(saw_eof_result == 1);

    close(cfd);
    cli->destroy(cli);
    kl_tls_openssl_ctx_destroy(sctx);
    kl_tls_openssl_ctx_destroy(cctx);
}

static void test_truncation_modes(KlAllocator *alloc, PemPair *ca, PemPair *server)
{
    printf("== Finding 5: truncation (strict vs lenient) over socket-BIO ==\n");
    run_truncation_case(alloc, ca, server, 0);
    printf("  PASS: strict, abrupt EOF is read()==-1 && at_eof()==0\n");
    run_truncation_case(alloc, ca, server, 1);
    printf("  PASS: lenient, abrupt EOF is read()==-1 && at_eof()==1\n");
}

/* ── Allocation-failure injection ────────────────────────────────── */

typedef struct {
    KlAllocator base;   /* forwards to real allocator */
    int fail_after;     /* number of successful allocs before failures begin */
    int count;
} FailAlloc;

static void *fa_malloc(void *ctx, size_t size) {
    FailAlloc *f = ctx;
    if (f->count++ >= f->fail_after) return NULL;
    return malloc(size);
}
static void *fa_realloc(void *ctx, void *ptr, size_t old, size_t nsz) {
    FailAlloc *f = ctx; (void)old;
    if (f->count++ >= f->fail_after) return NULL;
    return realloc(ptr, nsz);
}
static void fa_free(void *ctx, void *ptr, size_t size) { (void)ctx; (void)size; free(ptr); }

static KlAllocator fail_alloc_make(FailAlloc *f, int fail_after) {
    f->fail_after = fail_after;
    f->count = 0;
    KlAllocator a = { .malloc = fa_malloc, .realloc = fa_realloc, .free = fa_free, .ctx = f };
    return a;
}

/* Drive a handshake + peer-cert extraction under an allocator that starts failing
 * after N allocations, for a sweep of N. Each iteration must fail gracefully
 * (no crash / no UAF under ASan); some N will complete, some won't; either is
 * acceptable, the point is memory-safety on the failure paths (DER-buffer growth
 * in peer_cert, completion in/out ring growth in feed_input/drain). */
static void test_alloc_failure_injection(PemPair *ca, PemPair *server, PemPair *client)
{
    printf("== Finding 5: allocation-failure injection (graceful, ASan-clean) ==\n");
    for (int n = 0; n < 40; n++) {
        FailAlloc f;
        KlAllocator a = fail_alloc_make(&f, n);

        KlTlsCtx *sctx = kl_tls_openssl_ctx_create_from_buf(
            (const unsigned char *)server->cert_pem, strlen(server->cert_pem),
            (const unsigned char *)server->key_pem, strlen(server->key_pem),
            (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem),
            KL_MTLS_REQUIRED, &a);
        KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_from_buf(
            (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem), &a);
        if (cctx)
            (void)kl_tls_openssl_client_ctx_set_cert(cctx,
                (const unsigned char *)client->cert_pem, strlen(client->cert_pem),
                (const unsigned char *)client->key_pem, strlen(client->key_pem));

        if (sctx && cctx) {
            KlTls *srv = kl_tls_openssl_create(sctx, &a);
            KlTls *cli = kl_tls_openssl_create(cctx, &a);
            if (srv && cli) {
                if (kl_tls_openssl_set_hostname(cli, "server.local") == 0 &&
                    cli->feed_input(cli, NULL, 0) == 0 &&
                    srv->feed_input(srv, NULL, 0) == 0) {
                    int cdone = 0, sdone = 0, failed = 0;
                    for (int it = 0; it < 200 && (!cdone || !sdone) && !failed; it++) {
                        if (!cdone) {
                            KlTlsResult r = cli->handshake(cli, KL_INVALID_SOCKET);
                            if (r == KL_TLS_OK) cdone = 1; else if (r == KL_TLS_ERROR) failed = 1;
                        }
                        if (!sdone) {
                            KlTlsResult r = srv->handshake(srv, KL_INVALID_SOCKET);
                            if (r == KL_TLS_OK) sdone = 1; else if (r == KL_TLS_ERROR) failed = 1;
                        }
                        /* pump: feed/drain ring growth exercises comp_ensure under failure */
                        unsigned char pb[4096];
                        for (;;) {
                            kl_ssize_t k = cli->drain_output(cli, pb, sizeof(pb));
                            if (k <= 0) break;
                            if (srv->feed_input(srv, pb, (size_t)k) != 0) { failed = 1; break; }
                            if ((size_t)k < sizeof(pb)) break;
                        }
                        for (;;) {
                            kl_ssize_t k = srv->drain_output(srv, pb, sizeof(pb));
                            if (k <= 0) break;
                            if (cli->feed_input(cli, pb, (size_t)k) != 0) { failed = 1; break; }
                            if ((size_t)k < sizeof(pb)) break;
                        }
                    }
                    if (cdone && sdone && !failed) {
                        /* peer_cert exercises DER-buffer growth under failure. */
                        KlPeerCert pc;
                        (void)srv->peer_cert(srv, &pc);
                    }
                }
            }
            if (cli) cli->destroy(cli);
            if (srv) srv->destroy(srv);
        }
        if (sctx) kl_tls_openssl_ctx_destroy(sctx);
        if (cctx) kl_tls_openssl_ctx_destroy(cctx);
    }
    printf("  PASS: alloc-failure sweep completed without crash/UAF (ASan)\n");
}

/* Leave an unrelated error in OpenSSL's thread-local queue. Parsing garbage as
 * DER X.509 fails and queues an ASN.1 error on every OpenSSL-family library:
 * simulating a stale error left by app code or another session on this thread. */
static void poison_error_queue(void)
{
    static const unsigned char garbage[] = { 0x30, 0x01, 0xff };
    const unsigned char *p = garbage;
    X509 *x = d2i_X509(NULL, &p, (long)sizeof(garbage));
    assert(x == NULL);
    assert(ERR_peek_error() != 0);   /* the queue is now non-empty */
}

/* OpenSSL's error queue is thread-local and SSL_get_error() only
 * classifies correctly against an EMPTY queue. The adapter must ERR_clear_error()
 * before every SSL op so a stale error (from another session sharing the event
 * loop) cannot change the result. Proven two ways:
 *   (a) a bare transport EOF under lenient truncation must still classify as a
 *       clean EOF even with the queue poisoned (WITHOUT the fix the stale error
 *       makes SSL_get_error report SSL_ERROR_SSL and at_eof() would be 0), and
 *   (b) an independent session completes a full handshake + round-trip with the
 *       queue poisoned before each op: no cross-session contamination. */

/* Audit 18 tests record a failure and go on (the suite asserts elsewhere), so every one of
 * them reports its result in one run; main fails at the end if any did. */
static int g_a18_fail;
#define A18_CHECK(cond, what) do { if (!(cond)) { printf("  FAIL: %s\n", what); \
        g_a18_fail++; } } while (0)

/* ── Audit 18 I2: a completion-mode write larger than the output ring ────────────────────────
 * In completion mode the engine writes ciphertext into a ring capped at 256 KiB. A full ring returned
 * -1 with no retry flag, so SSL_write failed and the connection was closed; the core expects
 * WANT_WRITE (0), moves the ring out, and retries. A 600 KiB write must go through. */
static void test_comp_large_write(KlAllocator *alloc, PemPair *ca, PemPair *server)
{
    printf("== Audit 18 I2: completion-mode write larger than the output ring ==\n");
    KlTlsCtx *sctx = kl_tls_openssl_ctx_create_from_buf(
        (const unsigned char *)server->cert_pem, strlen(server->cert_pem),
        (const unsigned char *)server->key_pem, strlen(server->key_pem),
        NULL, 0, KL_MTLS_NONE, alloc);
    KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_from_buf(
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem), alloc);
    assert(sctx && cctx);
    KlTls *srv, *cli;
    mem_handshake(alloc, sctx, cctx, "server.local", &srv, &cli);
    const size_t total = 600 * 1024;
    unsigned char *src = malloc(total), *got = malloc(total);
    assert(src && got);
    for (size_t i = 0; i < total; i++) src[i] = (unsigned char)(i * 7 + (i >> 11));
    size_t off = 0, glen = 0;
    int failed = 0, retry_observed = 0;
    for (int iter = 0; iter < 100000 && glen < total && !failed; iter++) {
        if (off < total) {
            kl_ssize_t n = srv->write(srv, KL_INVALID_SOCKET, src + off, total - off);
            if (n < 0) { failed = 1; break; }
            if (n == 0) {
                retry_observed++;
                A18_CHECK(srv->write(srv, KL_INVALID_SOCKET, "", 0) == 0,
                          "empty write changed an incomplete application write");
                /* A retryable application write owns the next provider operation.
                 * shutdown must decline without starting SSL I/O; drain and the
                 * exact write retry below must remain usable. This is a real
                 * finite-ring WANT_WRITE, not an injected provider outcome. */
                A18_CHECK(srv->shutdown(srv, KL_INVALID_SOCKET) == KL_TLS_ERROR,
                          "shutdown did not reject an incomplete application write");
            }
            off += (size_t)n;                             /* 0 = WANT_WRITE: move the ring, retry */
        }
        pump(srv, cli);
        for (int k = 0; k < 64; k++) {
            kl_ssize_t r = cli->read(cli, KL_INVALID_SOCKET, got + glen, total - glen);
            if (r > 0) glen += (size_t)r; else break;
        }
    }
    printf("  wrote %zu, read %zu, failed=%d\n", off, glen, failed);
    A18_CHECK(!failed, "a completion write past the ring failed (I2)");   /* was: -1 */
    A18_CHECK(glen == total && memcmp(got, src, total) == 0, "the data did not all arrive (I2)");
    A18_CHECK(retry_observed > 0, "finite-ring control did not exercise a zero write");
    if (!failed && off == total && glen == total) {
        A18_CHECK(srv->shutdown(srv, KL_INVALID_SOCKET) == KL_TLS_OK,
                  "shutdown stayed disabled after the exact retry completed");
        pump(srv, cli);
        unsigned char eof_byte;
        A18_CHECK(cli->read(cli, KL_INVALID_SOCKET, &eof_byte, 1) == -1 &&
                  cli->at_eof(cli), "peer did not receive clean shutdown after retry completion");
    }
    printf("  PASS: 600 KiB through a 256 KiB ring\n");
    free(src); free(got);
    cli->destroy(cli); srv->destroy(srv);
    kl_tls_openssl_ctx_destroy(sctx);
    kl_tls_openssl_ctx_destroy(cctx);
}

/* Reset/destroy explicitly abandon a pending application write without
 * substituting SSL_shutdown I/O. Reset sessions remain reusable. */
static void test_comp_pending_write_abandon(KlAllocator *alloc, PemPair *ca, PemPair *server)
{
    printf("== Pending write: terminal reset and destroy ==\n");
    KlTlsCtx *sctx = kl_tls_openssl_ctx_create_from_buf(
        (const unsigned char *)server->cert_pem, strlen(server->cert_pem),
        (const unsigned char *)server->key_pem, strlen(server->key_pem),
        NULL, 0, KL_MTLS_NONE, alloc);
    KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_from_buf(
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem), alloc);
    assert(sctx && cctx);
    const size_t total = 600 * 1024;
    unsigned char *src = malloc(total);
    assert(src);
    memset(src, 'A', total);
    for (int reset = 0; reset < 2; ++reset) {
        KlTls *srv, *cli;
        mem_handshake(alloc, sctx, cctx, "server.local", &srv, &cli);
        kl_ssize_t n = srv->write(srv, KL_INVALID_SOCKET, src, total);
        A18_CHECK(n == 0, "abandon control did not encounter finite-ring WANT_WRITE");
        if (reset) {
            srv->reset(srv); cli->reset(cli);
            assert(kl_tls_openssl_set_hostname(cli, "server.local") == 0);
            int cdone = 0, sdone = 0, failed = 0;
            for (int iter = 0; iter < 200 && (!cdone || !sdone); ++iter) {
                if (!cdone) {
                    KlTlsResult r = cli->handshake(cli, KL_INVALID_SOCKET);
                    if (r == KL_TLS_OK) cdone = 1;
                    else if (r == KL_TLS_ERROR) { failed = 1; break; }
                }
                if (!sdone) {
                    KlTlsResult r = srv->handshake(srv, KL_INVALID_SOCKET);
                    if (r == KL_TLS_OK) sdone = 1;
                    else if (r == KL_TLS_ERROR) { failed = 1; break; }
                }
                pump(cli, srv); pump(srv, cli);
            }
            A18_CHECK(!failed && cdone && sdone, "reset pending session did not rehandshake");
            if (!failed && cdone && sdone) {
                A18_CHECK(srv->shutdown(srv, KL_INVALID_SOCKET) == KL_TLS_OK,
                          "reset did not clear pending-write shutdown guard");
                pump(srv, cli);
                unsigned char byte;
                A18_CHECK(cli->read(cli, KL_INVALID_SOCKET, &byte, 1) == -1 && cli->at_eof(cli),
                          "reused reset session did not deliver clean shutdown");
            }
        }
        cli->destroy(cli); srv->destroy(srv);
    }
    free(src);
    kl_tls_openssl_ctx_destroy(sctx); kl_tls_openssl_ctx_destroy(cctx);
}

/* ── Audit 18 I3: a TLS write retried the way KlDrain retries it ─────────────────────────────
 * After a write would block, KlDrain copies what was not taken into its own buffer, may append more,
 * and retries from that buffer: a different pointer and a larger length. The adapter must keep the
 * write-retry contract under that (OpenSSL: a moved buffer is a fatal BAD_WRITE_RETRY unless allowed;
 * mbedTLS: a larger retry length was acknowledged although only the pending record was sent). The
 * reader must get every byte, in order. */
/* KlTls accepts a moved same-prefix retry with an appended tail. Keep that
 * virtual contract separate from OpenSSL's exact retry arguments, and permit a
 * read call without invoking forbidden underlying SSL_read after WANT_WRITE. */
static void test_comp_pending_retry_contract(KlAllocator *alloc, PemPair *ca, PemPair *server)
{
    printf("== completion pending-write virtual contract ==\n");
    KlTlsCtx *sctx = kl_tls_openssl_ctx_create_from_buf(
        (const unsigned char *)server->cert_pem, strlen(server->cert_pem),
        (const unsigned char *)server->key_pem, strlen(server->key_pem), NULL, 0,
        KL_MTLS_NONE, alloc);
    KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_from_buf(
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem), alloc);
    assert(sctx && cctx);
    KlTls *srv, *cli;
    mem_handshake(alloc, sctx, cctx, "server.local", &srv, &cli);
    const size_t blocked = 512u * 1024u, extra = 17;
    unsigned char *original = malloc(blocked), *moved = malloc(blocked + extra),
                  *got = malloc(blocked + extra);
    assert(original && moved && got);
    for (size_t i = 0; i < blocked + extra; i++) {
        moved[i] = (unsigned char)((i * 29u + 17u) % 251u);
        if (i < blocked) original[i] = moved[i];
    }
    unsigned char byte = 0;
    assert(cli->read(cli, KL_INVALID_SOCKET, &byte, 1) == 0); /* remaining tickets */
    kl_ssize_t n = srv->write(srv, KL_INVALID_SOCKET, original, blocked);
    assert(n == 0); /* real finite output-ring backpressure */
    assert(srv->write(srv, KL_INVALID_SOCKET, original, 0) == 0);
    assert(srv->read(srv, KL_INVALID_SOCKET, &byte, 0) == 0);
    const unsigned char incoming = 'C';
    assert(cli->write(cli, KL_INVALID_SOCKET, &incoming, 1) == 1);
    pump(cli, srv);
    poison_error_queue();
    unsigned long queued = ERR_peek_last_error();
    n = srv->read(srv, KL_INVALID_SOCKET, &byte, 1);
    A18_CHECK(n == 0, "virtual read did not defer the incomplete WANT_WRITE");
    A18_CHECK(ERR_peek_last_error() == queued,
              "deferred virtual read entered the OpenSSL operation path");
    ERR_clear_error();
    size_t glen = 0;
    int failed = 0;
    for (unsigned turn = 0; turn < 32; turn++) {
        pump(srv, cli);
        for (unsigned k = 0; k < 64 && glen < blocked + extra; k++) {
            kl_ssize_t r = cli->read(cli, KL_INVALID_SOCKET, got + glen, blocked + extra - glen);
            if (r <= 0) break;
            glen += (size_t)r;
        }
        n = srv->write(srv, KL_INVALID_SOCKET, moved, blocked + extra);
        if (n < 0) { failed = 1; break; }
        if (n > 0) break;
    }
    pump(srv, cli);
    for (unsigned k = 0; k < 64 && glen < blocked + extra; k++) {
        kl_ssize_t r = cli->read(cli, KL_INVALID_SOCKET, got + glen, blocked + extra - glen);
        if (r <= 0) break;
        glen += (size_t)r;
    }
    printf("  pending %zu, offered %zu, acknowledged %zd, received %zu\n",
           blocked, blocked + extra, (ssize_t)n, glen);
    A18_CHECK(!failed && n == (kl_ssize_t)blocked,
              "retry acknowledged bytes beyond the original blocked length");
    A18_CHECK(glen == blocked && !memcmp(got, original, blocked),
              "retry did not preserve the original-prefix boundary");
    if (!failed && n == (kl_ssize_t)blocked && glen == blocked) {
        assert(srv->write(srv, KL_INVALID_SOCKET, moved + blocked, extra) == (kl_ssize_t)extra);
        pump(srv, cli);
        kl_ssize_t r = cli->read(cli, KL_INVALID_SOCKET, got + glen, extra);
        A18_CHECK(r == (kl_ssize_t)extra && !memcmp(got, moved, blocked + extra),
                  "fresh appended tail was lost or reordered");
        r = srv->read(srv, KL_INVALID_SOCKET, &byte, 1);
        A18_CHECK(r == 1 && byte == incoming, "deferred incoming plaintext was lost");
        A18_CHECK(srv->read(srv, KL_INVALID_SOCKET, &byte, 1) == 0,
                  "deferred incoming plaintext was delivered twice");
    }
    srv->destroy(srv); cli->destroy(cli);

    /* A short retry is terminal without new SSL I/O; zero-length calls above
     * were no-ops. Reset abandons both ownership and failure for a new session. */
    mem_handshake(alloc, sctx, cctx, "server.local", &srv, &cli);
    assert(srv->write(srv, KL_INVALID_SOCKET, original, blocked) == 0);
    poison_error_queue(); queued = ERR_peek_last_error();
    A18_CHECK(srv->write(srv, KL_INVALID_SOCKET, moved, blocked - 1) == -1,
              "short retry was not rejected");
    A18_CHECK(ERR_peek_last_error() == queued, "short retry entered OpenSSL I/O");
    A18_CHECK(srv->write(srv, KL_INVALID_SOCKET, original, blocked) == -1,
              "short retry failure was not terminal");
    A18_CHECK(srv->read(srv, KL_INVALID_SOCKET, &byte, 1) == -1,
              "read after failed write did not remain terminal");
    A18_CHECK(ERR_peek_last_error() == queued, "failed read entered OpenSSL I/O");
    ERR_clear_error();
    srv->reset(srv); cli->reset(cli);
    int sd = 0, cd = 0;
    for (unsigned turn = 0; turn < 200 && (!sd || !cd); turn++) {
        if (!sd) { KlTlsResult r = srv->handshake(srv, KL_INVALID_SOCKET);
            assert(r != KL_TLS_ERROR); sd = r == KL_TLS_OK; }
        pump(srv, cli);
        if (!cd) { KlTlsResult r = cli->handshake(cli, KL_INVALID_SOCKET);
            assert(r != KL_TLS_ERROR); cd = r == KL_TLS_OK; }
        pump(cli, srv);
    }
    assert(sd && cd);
    A18_CHECK(srv->write(srv, KL_INVALID_SOCKET, &incoming, 1) == 1,
              "reset retained the old pending-write owner");
    pump(srv, cli);
    A18_CHECK(cli->read(cli, KL_INVALID_SOCKET, &byte, 1) == 1 && byte == incoming,
              "reset session did not deliver fresh plaintext");
    A18_CHECK(srv->shutdown(srv, KL_INVALID_SOCKET) == KL_TLS_OK,
              "reset retained a shutdown guard after the fresh write");
    pump(srv, cli);
    A18_CHECK(cli->read(cli, KL_INVALID_SOCKET, &byte, 1) == -1 && cli->at_eof(cli),
              "reset session did not deliver clean shutdown");
    srv->destroy(srv); cli->destroy(cli);
    /* Destroy also abandons an unfinished write without another SSL operation. */
    mem_handshake(alloc, sctx, cctx, "server.local", &srv, &cli);
    assert(srv->write(srv, KL_INVALID_SOCKET, original, blocked) == 0);
    srv->destroy(srv); cli->destroy(cli);
    free(original); free(moved); free(got);
    kl_tls_openssl_ctx_destroy(sctx); kl_tls_openssl_ctx_destroy(cctx);
}

/* pending() counts bytes the virtual read can currently return, including
 * when real buffered plaintext is hidden behind a write-WANT_WRITE owner. */
static void test_comp_pending_hint_contract(KlAllocator *alloc, PemPair *ca, PemPair *server)
{
    printf("== completion pending hint follows virtual read availability ==\n");
    KlTlsCtx *sctx = kl_tls_openssl_ctx_create_from_buf(
        (const unsigned char *)server->cert_pem, strlen(server->cert_pem),
        (const unsigned char *)server->key_pem, strlen(server->key_pem), NULL, 0,
        KL_MTLS_NONE, alloc);
    KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_from_buf(
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem), alloc);
    assert(sctx && cctx);
    const size_t blocked = 512u * 1024u;
    unsigned char *plain = malloc(blocked);
    assert(plain); memset(plain, 'K', blocked);
    for (int terminal = 0; terminal < 2; terminal++) {
        KlTls *srv, *cli;
        mem_handshake(alloc, sctx, cctx, "server.local", &srv, &cli);
        unsigned char byte = 0, buf[16384];
        assert(cli->read(cli, KL_INVALID_SOCKET, &byte, 1) == 0); /* remaining tickets */
        assert(cli->write(cli, KL_INVALID_SOCKET, "AB", 2) == 2);
        pump(cli, srv);
        assert(srv->read(srv, KL_INVALID_SOCKET, &byte, 1) == 1 && byte == 'A');
        A18_CHECK(srv->pending(srv) == 1, "buffered B was not reported before write pressure");
        assert(srv->write(srv, KL_INVALID_SOCKET, plain, blocked) == 0);
        A18_CHECK(srv->pending(srv) == 0, "pending exposed plaintext while virtual read deferred");
        A18_CHECK(srv->read(srv, KL_INVALID_SOCKET, &byte, 1) == 0,
                  "buffered read did not defer the write-WANT_WRITE owner");
        if (terminal) {
            A18_CHECK(srv->write(srv, KL_INVALID_SOCKET, plain, blocked - 1) == -1,
                      "short retry did not establish the terminal control");
            A18_CHECK(srv->pending(srv) == 0, "terminal write failure still reported readable bytes");
            A18_CHECK(srv->read(srv, KL_INVALID_SOCKET, &byte, 1) == -1,
                      "terminal read did not decline");
            srv->reset(srv);
            A18_CHECK(srv->pending(srv) == 0, "reset retained old buffered plaintext hint");
        } else {
            kl_ssize_t n = 0;
            size_t received = 0;
            for (unsigned turn = 0; turn < 32; turn++) {
                pump(srv, cli);
                for (unsigned k = 0; k < 64; k++) {
                    kl_ssize_t got = cli->read(cli, KL_INVALID_SOCKET, buf, sizeof(buf));
                    if (got <= 0) break;
                    for (kl_ssize_t j = 0; j < got; j++) assert(buf[j] == 'K');
                    received += (size_t)got;
                }
                n = srv->write(srv, KL_INVALID_SOCKET, plain, blocked);
                if (n != 0) break;
            }
            pump(srv, cli);
            for (unsigned k = 0; k < 64; k++) {
                kl_ssize_t got = cli->read(cli, KL_INVALID_SOCKET, buf, sizeof(buf));
                if (got <= 0) break;
                for (kl_ssize_t j = 0; j < got; j++) assert(buf[j] == 'K');
                received += (size_t)got;
            }
            A18_CHECK(n == (kl_ssize_t)blocked && received == blocked,
                      "exact retry did not deliver the original application prefix");
            A18_CHECK(srv->pending(srv) == 1, "completed retry did not expose buffered B");
            A18_CHECK(srv->read(srv, KL_INVALID_SOCKET, &byte, 1) == 1 && byte == 'B',
                      "buffered B was not delivered after retry");
            A18_CHECK(srv->pending(srv) == 0 && srv->read(srv, KL_INVALID_SOCKET, &byte, 1) == 0,
                      "buffered B was delivered twice");
        }
        srv->destroy(srv); cli->destroy(cli);
    }
    free(plain);
    kl_tls_openssl_ctx_destroy(sctx); kl_tls_openssl_ctx_destroy(cctx);
}

/* An abrupt EOF may be mapped to virtual EOF by opt-in policy, but OpenSSL's
 * fatal state still permits no further SSL I/O. A real close_notify is healthy. */
static void test_fatal_read_latch(KlAllocator *alloc, PemPair *ca, PemPair *server)
{
    printf("== fatal read latch and logical EOF metadata ==\n");
    for (int kind = 0; kind < 3; kind++) {
        int lenient = kind == 1, clean = kind == 2;
        KlTlsCtx *sctx = kl_tls_openssl_ctx_create_from_buf(
            (const unsigned char *)server->cert_pem, strlen(server->cert_pem),
            (const unsigned char *)server->key_pem, strlen(server->key_pem),
            NULL, 0, KL_MTLS_NONE, alloc);
        KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_from_buf(
            (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem), alloc);
        assert(sctx && cctx);
        assert(!kl_tls_openssl_ctx_set_allow_truncation(cctx, lenient));
        KlTls *srv = kl_tls_openssl_create(sctx, alloc), *cli = kl_tls_openssl_create(cctx, alloc);
        assert(srv && cli && !cli->set_hostname(cli, "server.local"));
        int fd[2];
        assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, fd));
        assert(!nonblock(fd[0]) && !nonblock(fd[1]));
        kl_sockdef_set_nosigpipe(fd[0]); kl_sockdef_set_nosigpipe(fd[1]);
        assert(!drive_handshake(cli, fd[0], srv, fd[1]));
        if (clean) assert(srv->shutdown(srv, fd[1]) == KL_TLS_OK);
        else { close(fd[1]); fd[1] = -1; srv->destroy(srv); srv = NULL; }
        unsigned char byte = 0;
        kl_ssize_t n = 0;
        for (unsigned turn = 0; turn < 200 && n == 0; turn++)
            n = cli->read(cli, fd[0], &byte, 1);
        A18_CHECK(n == -1, "terminal read was not observed");
        int eof = clean || lenient;
        A18_CHECK(cli->at_eof(cli) == eof, "first read changed the truncation policy");
        if (clean) {
            A18_CHECK(cli->shutdown(cli, fd[0]) == KL_TLS_OK,
                      "clean close_notify incorrectly latched a fatal read");
            n = 0;
            for (unsigned turn = 0; turn < 200 && n == 0; turn++)
                n = srv->read(srv, fd[1], &byte, 1);
            A18_CHECK(n == -1 && srv->at_eof(srv), "healthy peer did not receive close_notify");
        } else {
            poison_error_queue();
            unsigned long queued = ERR_peek_last_error();
            A18_CHECK(cli->read(cli, fd[0], &byte, 0) == 0 && cli->at_eof(cli) == eof,
                      "zero-length read changed terminal EOF metadata");
            for (unsigned repeat = 0; repeat < 2; repeat++) {
                A18_CHECK(cli->read(cli, fd[0], &byte, 1) == -1 && cli->at_eof(cli) == eof,
                          "repeated fatal read lost logical EOF metadata");
                A18_CHECK(ERR_peek_last_error() == queued, "repeated fatal read entered SSL I/O");
            }
            A18_CHECK(cli->shutdown(cli, fd[0]) == KL_TLS_ERROR,
                      "shutdown after fatal read did not decline");
            A18_CHECK(ERR_peek_last_error() == queued, "fatal-session shutdown entered SSL I/O");
            A18_CHECK(cli->write(cli, fd[0], "x", 1) == -1,
                      "write after fatal read did not remain terminal");
            A18_CHECK(ERR_peek_last_error() == queued, "fatal-session write entered SSL I/O");
            A18_CHECK(cli->read(cli, fd[0], &byte, 1) == -1 && cli->at_eof(cli) == eof,
                      "later terminal methods changed logical EOF");
            ERR_clear_error();
            close(fd[0]); cli->reset(cli);
            srv = kl_tls_openssl_create(sctx, alloc); assert(srv);
            assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, fd));
            assert(!nonblock(fd[0]) && !nonblock(fd[1]));
            assert(!drive_handshake(cli, fd[0], srv, fd[1]));
            assert(srv->write(srv, fd[1], "R", 1) == 1);
            n = 0;
            for (unsigned turn = 0; turn < 200 && n == 0; turn++)
                n = cli->read(cli, fd[0], &byte, 1);
            A18_CHECK(n == 1 && byte == 'R' && !cli->at_eof(cli),
                      "reset retained the fatal-read latch or old EOF metadata");
            assert(cli->write(cli, fd[0], "C", 1) == 1);
            n = 0;
            for (unsigned turn = 0; turn < 200 && n == 0; turn++)
                n = srv->read(srv, fd[1], &byte, 1);
            A18_CHECK(n == 1 && byte == 'C', "reset did not restore fresh writes");
        }
        printf("  fatal-read kind=%d logical_eof=%d reset_control=%d\n", kind, eof, !clean);
        cli->destroy(cli); srv->destroy(srv); close(fd[0]); close(fd[1]);
        kl_tls_openssl_ctx_destroy(sctx); kl_tls_openssl_ctx_destroy(cctx);
    }
}

static void test_drain_style_retry(KlAllocator *alloc, PemPair *ca, PemPair *server)
{
    printf("== Audit 18 I3: drain-style write retry (moved buffer, larger length) ==\n");
    KlTlsCtx *sctx = kl_tls_openssl_ctx_create_from_buf(
        (const unsigned char *)server->cert_pem, strlen(server->cert_pem),
        (const unsigned char *)server->key_pem, strlen(server->key_pem),
        NULL, 0, KL_MTLS_NONE, alloc);
    assert(sctx);
    KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_from_buf(
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem), alloc);
    assert(cctx);
    KlTls *srv = kl_tls_openssl_create(sctx, alloc);
    KlTls *cli = kl_tls_openssl_create(cctx, alloc);
    assert(srv && cli);
    assert(kl_tls_openssl_set_hostname(cli, "server.local") == 0);
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    int small = 8192;
    (void)setsockopt(fds[0], SOL_SOCKET, SO_RCVBUF, &small, sizeof small);
    (void)setsockopt(fds[1], SOL_SOCKET, SO_SNDBUF, &small, sizeof small);
    assert(nonblock(fds[0]) == 0 && nonblock(fds[1]) == 0);
    int cfd = fds[0], sfd = fds[1];
    assert(drive_handshake(cli, cfd, srv, sfd) == 0);

    const size_t total = 512 * 1024, piece = 16 * 1024;
    unsigned char *src = malloc(total), *got = malloc(total), *dbuf = malloc(total);
    assert(src && got && dbuf);
    for (size_t i = 0; i < total; i++) src[i] = (unsigned char)(i * 131 + (i >> 9));
    size_t produced = 0, dlen = 0, glen = 0;
    int failed = 0;
    for (int iter = 0; iter < 200000 && glen < total && !failed; iter++) {
        if (dlen > 0) {                                   /* flush the drain, as kl_drain_flush */
            kl_ssize_t n = srv->write(srv, sfd, dbuf, dlen);
            if (n < 0) { failed = 1; break; }
            if (n > 0) { memmove(dbuf, dbuf + n, dlen - (size_t)n); dlen -= (size_t)n; }
        } else if (produced < total) {                    /* a new write, as kl_drain_write */
            size_t len = total - produced < piece ? total - produced : piece;
            kl_ssize_t n = srv->write(srv, sfd, src + produced, len);
            if (n < 0) { failed = 1; break; }
            memcpy(dbuf, src + produced + n, len - (size_t)n);   /* the rest goes to the drain */
            dlen = len - (size_t)n;
            produced += len;
        }
        if (dlen > 0 && produced < total) {               /* more appended behind the stall */
            size_t len = total - produced < piece ? total - produced : piece;
            memcpy(dbuf + dlen, src + produced, len);
            dlen += len;
            produced += len;
        }
        for (int k = 0; k < 8; k++) {                     /* the reader drains a little */
            kl_ssize_t r = cli->read(cli, cfd, got + glen, total - glen);
            if (r > 0) glen += (size_t)r; else break;
        }
    }
    int intact = !failed && glen == total && memcmp(got, src, total) == 0;
    printf("  wrote %zu, read %zu, failed=%d, intact=%d\n", produced, glen, failed, intact);
    A18_CHECK(!failed, "a drain-style retry failed (I3; OpenSSL: BAD_WRITE_RETRY)");
    A18_CHECK(intact, "bytes were lost or reordered (I3; mbedTLS)");
    printf("  PASS: every byte arrived, in order\n");
    free(src); free(got); free(dbuf);
    cli->destroy(cli); srv->destroy(srv);
    close(fds[0]); close(fds[1]);
    kl_tls_openssl_ctx_destroy(sctx);
    kl_tls_openssl_ctx_destroy(cctx);
}

static void test_error_queue_discipline(KlAllocator *alloc, PemPair *ca, PemPair *server)
{
    printf("== Finding (r6): OpenSSL error-queue discipline ==\n");

    KlTlsCtx *sctx = kl_tls_openssl_ctx_create_from_buf(
        (const unsigned char *)server->cert_pem, strlen(server->cert_pem),
        (const unsigned char *)server->key_pem, strlen(server->key_pem),
        NULL, 0, KL_MTLS_NONE, alloc);
    assert(sctx);
    assert(kl_tls_openssl_ctx_set_allow_truncation(sctx, 1) == 0);
    KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_from_buf(
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem), alloc);
    assert(cctx);
    assert(kl_tls_openssl_ctx_set_allow_truncation(cctx, 1) == 0);

    /* (a) bare transport EOF under a poisoned queue → still a clean EOF. */
    {
        KlTls *srv = kl_tls_openssl_create(sctx, alloc);
        KlTls *cli = kl_tls_openssl_create(cctx, alloc);
        assert(srv && cli);
        assert(kl_tls_openssl_set_hostname(cli, "server.local") == 0);
        int fds[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
        assert(nonblock(fds[0]) == 0 && nonblock(fds[1]) == 0);
        assert(drive_handshake(cli, fds[0], srv, fds[1]) == 0);

        close(fds[1]);          /* abrupt close: transport EOF, no close_notify */
        char b[16];
        kl_ssize_t n = 0;
        for (int i = 0; i < 20 && n == 0; i++) {
            poison_error_queue();               /* stale error before each read */
            n = cli->read(cli, fds[0], b, sizeof b);
        }
        assert(n < 0 && cli->at_eof(cli) == 1); /* clean EOF despite the poison */
        printf("  PASS: bare EOF classified clean despite a poisoned queue\n");
        close(fds[0]);
        cli->destroy(cli);
        srv->destroy(srv);
    }

    /* (b) an independent session, poisoned before every op, still handshakes and
     * round-trips: the stale error does not leak across sessions. */
    {
        KlTls *srv = kl_tls_openssl_create(sctx, alloc);
        KlTls *cli = kl_tls_openssl_create(cctx, alloc);
        assert(srv && cli);
        assert(kl_tls_openssl_set_hostname(cli, "server.local") == 0);
        int fds[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
        assert(nonblock(fds[0]) == 0 && nonblock(fds[1]) == 0);

        int cdone = 0, sdone = 0;
        for (int it = 0; it < 200 && (!cdone || !sdone); it++) {
            poison_error_queue();
            if (!cdone) {
                KlTlsResult r = cli->handshake(cli, fds[0]);
                assert(r != KL_TLS_ERROR);
                if (r == KL_TLS_OK) cdone = 1;
            }
            poison_error_queue();
            if (!sdone) {
                KlTlsResult r = srv->handshake(srv, fds[1]);
                assert(r != KL_TLS_ERROR);
                if (r == KL_TLS_OK) sdone = 1;
            }
        }
        assert(cdone && sdone);
        poison_error_queue();
        roundtrip(cli, fds[0], srv, fds[1], "poisoned but fine");
        printf("  PASS: independent session unaffected by a poisoned queue\n");
        close(fds[0]);
        close(fds[1]);
        cli->destroy(cli);
        srv->destroy(srv);
    }

    kl_tls_openssl_ctx_destroy(sctx);
    kl_tls_openssl_ctx_destroy(cctx);
}

/* KlPeerCert.verified must mean the chain was ACTUALLY verified,
 * not merely that a stored result reads X509_V_OK. A verifying client sees
 * verified==1 for a trusted server; an insecure (verify-none) client completes the
 * handshake but must report verified==0. (Untrusted-server / mTLS-verified paths
 * are covered by test_untrusted_ca and axis1_socket_bio.) */
static void test_client_verified_flag(KlAllocator *alloc, PemPair *ca, PemPair *server)
{
    printf("== Finding (r5): client peer_cert.verified honesty ==\n");

    /* Plain-TLS server (no mTLS). Reused for both client sessions. */
    KlTlsCtx *sctx = kl_tls_openssl_ctx_create_from_buf(
        (const unsigned char *)server->cert_pem, strlen(server->cert_pem),
        (const unsigned char *)server->key_pem, strlen(server->key_pem),
        NULL, 0, KL_MTLS_NONE, alloc);
    assert(sctx);

    /* (a) verifying client trusting the CA → verified == 1. */
    {
        KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_from_buf(
            (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem), alloc);
        assert(cctx);
        KlTls *srv = kl_tls_openssl_create(sctx, alloc);
        KlTls *cli = kl_tls_openssl_create(cctx, alloc);
        assert(srv && cli);
        assert(kl_tls_openssl_set_hostname(cli, "server.local") == 0);
        int fds[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
        assert(nonblock(fds[0]) == 0 && nonblock(fds[1]) == 0);
        assert(drive_handshake(cli, fds[0], srv, fds[1]) == 0);

        KlPeerCert pc;
        memset(&pc, 0, sizeof(pc));
        assert(cli->peer_cert(cli, &pc) == 0);
        assert(pc.verified == 1);
        assert(strcmp(pc.subject_cn, "server.local") == 0);
        printf("  PASS: verifying client + trusted server -> verified==1\n");
        close(fds[0]); close(fds[1]);
        cli->destroy(cli); srv->destroy(srv);
        kl_tls_openssl_ctx_destroy(cctx);
    }

    /* (b) insecure client (SSL_VERIFY_NONE) → handshake OK but verified == 0. */
    {
        KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_insecure(alloc);
        assert(cctx);
        KlTls *srv = kl_tls_openssl_create(sctx, alloc);
        KlTls *cli = kl_tls_openssl_create(cctx, alloc);
        assert(srv && cli);
        int fds[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
        assert(nonblock(fds[0]) == 0 && nonblock(fds[1]) == 0);
        assert(drive_handshake(cli, fds[0], srv, fds[1]) == 0);

        KlPeerCert pc;
        memset(&pc, 0, sizeof(pc));
        assert(cli->peer_cert(cli, &pc) == 0);   /* cert is present … */
        assert(pc.verified == 0);                /* … but was NOT verified */
        assert(pc.der_len > 0 && pc.der != NULL);
        printf("  PASS: insecure client -> handshake OK, verified==0\n");
        close(fds[0]); close(fds[1]);
        cli->destroy(cli); srv->destroy(srv);
        kl_tls_openssl_ctx_destroy(cctx);
    }

    kl_tls_openssl_ctx_destroy(sctx);
}

#if !defined(OPENSSL_IS_BORINGSSL)
/* Drive a raw server's renegotiation (SSL_renegotiate already called) against an adapter client
 * reading on cfd, then one application byte from the server, read by the client. 0 = done. */
static int drive_renegotiation(SSL *ssl, KlTls *cli, int cfd) {
    int sent = 0;
    for (int iter = 0; iter < 400; iter++) {
        if (!sent) {
            /* The server sends its HelloRequest from SSL_do_handshake, then reads the client's
             * new handshake through SSL_read until the renegotiation is no longer pending. */
            int rc = SSL_renegotiate_pending(ssl) ? SSL_do_handshake(ssl) : 1;
            if (rc == 1 && SSL_renegotiate_pending(ssl)) {
                char t;
                rc = SSL_read(ssl, &t, 1);
                if (rc > 0) { fprintf(stderr, "reneg: unexpected app data\n"); return -1; }
            }
            if (rc != 1) {
                int e = SSL_get_error(ssl, rc);
                if (e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE) {
                    fprintf(stderr, "reneg: server error %d\n", e);
                    ERR_print_errors_fp(stderr);
                    return -1;
                }
            }
            if (!SSL_renegotiate_pending(ssl)) {
                if (SSL_write(ssl, "x", 1) != 1) { fprintf(stderr, "reneg: write\n"); return -1; }
                sent = 1;
            }
        }
        char b[16];
        kl_ssize_t n = cli->read(cli, cfd, b, sizeof(b));
        if (n < 0) { fprintf(stderr, "reneg: client read error\n"); return -1; }
        if (n > 0) return (sent && n == 1 && b[0] == 'x') ? 0 : -1;
    }
    fprintf(stderr, "reneg: no progress\n");
    return -1;
}
#endif

/* KlPeerCert.der stays valid, at the same address and with the same bytes, until the session's
 * next reset()/destroy(): a repeated peer_cert() never moves or rewrites it. The peer's certificate
 * can only change within one session through a TLS 1.2 renegotiation; here a raw OpenSSL server
 * renegotiates with a different certificate (larger: the old DER buffer would have to grow; then
 * smaller: it would be rewritten in place). The earlier DER must survive, and the call that would
 * describe a different certificate is refused (-1). */
static void test_peer_cert_der_stable_in_session(KlAllocator *alloc, EVP_PKEY *ca_key,
                                                 X509 *ca_crt)
{
#if defined(OPENSSL_IS_BORINGSSL)
    (void)alloc; (void)ca_key; (void)ca_crt;
    printf("== peer_cert DER stable within a session: BoringSSL has no renegotiation, skipped ==\n");
#else
    printf("== peer_cert DER stable within a session (repeat call, renegotiation) ==\n");

    for (int larger = 1; larger >= 0; larger--) {
        /* The first certificate and the one the server renegotiates with. */
        const char *cn1 = larger ? "s.local"
                                 : "first-certificate-with-a-long-common-name.local";
        const char *cn2 = larger ? "second-certificate-with-a-long-common-name.local"
                                 : "t.local";
        PemPair p1 = {0}, p2 = {0};
        EVP_PKEY *k1 = NULL, *k2 = NULL;
        X509 *c1 = NULL, *c2 = NULL;
        gen_cert(cn1, 0, ca_key, ca_crt, &p1, &k1, &c1);
        gen_cert(cn2, 0, ca_key, ca_crt, &p2, &k2, &c2);
        int l1 = i2d_X509(c1, NULL), l2 = i2d_X509(c2, NULL);
        assert(larger ? l2 > l1 : l2 < l1);

        SSL_CTX *rctx = SSL_CTX_new(TLS_server_method());
        assert(rctx);
        assert(SSL_CTX_set_max_proto_version(rctx, TLS1_2_VERSION) == 1);
        /* A full renegotiation (a resumed one would not send a certificate). */
        SSL_CTX_set_session_cache_mode(rctx, SSL_SESS_CACHE_OFF);
        SSL_CTX_set_options(rctx, SSL_OP_NO_SESSION_RESUMPTION_ON_RENEGOTIATION | SSL_OP_NO_TICKET);
        assert(SSL_CTX_use_certificate(rctx, c1) == 1);
        assert(SSL_CTX_use_PrivateKey(rctx, k1) == 1);
        SSL *ssl = SSL_new(rctx);
        assert(ssl);

        KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_insecure(alloc);
        assert(cctx);
        KlTls *cli = kl_tls_openssl_create(cctx, alloc);
        assert(cli);

        int fds[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
        assert(nonblock(fds[0]) == 0 && nonblock(fds[1]) == 0);
        int cfd = fds[0], sfd = fds[1];
        SSL_set_fd(ssl, sfd);
        SSL_set_accept_state(ssl);

        int cdone = 0, sdone = 0;
        for (int iter = 0; iter < 400 && (!cdone || !sdone); iter++) {
            if (!cdone) {
                KlTlsResult r = cli->handshake(cli, cfd);
                assert(r != KL_TLS_ERROR);
                if (r == KL_TLS_OK) cdone = 1;
            }
            if (!sdone) {
                int rc = SSL_do_handshake(ssl);
                if (rc == 1) sdone = 1;
                else {
                    int e = SSL_get_error(ssl, rc);
                    assert(e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE);
                }
            }
        }
        assert(cdone && sdone);

        /* First call, then a repeat on the unchanged session: same storage, same bytes. */
        KlPeerCert pc1, pc_again;
        memset(&pc1, 0, sizeof(pc1));
        assert(cli->peer_cert(cli, &pc1) == 0);
        assert(pc1.der && pc1.der_len == (size_t)l1);
        assert(strcmp(pc1.subject_cn, cn1) == 0);
        const uint8_t *der1 = pc1.der;
        unsigned char *snap = malloc(pc1.der_len);
        assert(snap);
        memcpy(snap, pc1.der, pc1.der_len);
        size_t snap_len = pc1.der_len;
        memset(&pc_again, 0, sizeof(pc_again));
        assert(cli->peer_cert(cli, &pc_again) == 0);
        assert(pc_again.der == der1 && pc_again.der_len == snap_len);
        assert(strcmp(pc_again.fingerprint_sha256, pc1.fingerprint_sha256) == 0);
        assert(memcmp(der1, snap, snap_len) == 0);

        /* The server renegotiates (TLS 1.2) presenting the other certificate. */
        assert(SSL_use_certificate(ssl, c2) == 1);
        assert(SSL_use_PrivateKey(ssl, k2) == 1);
        assert(SSL_renegotiate(ssl) == 1);
        assert(drive_renegotiation(ssl, cli, cfd) == 0);

        /* A call after the change: refused, and the DER the first call returned is still in
         * place and unchanged (ASan reports a read of a moved buffer; a rewrite fails memcmp). */
        KlPeerCert pc2;
        memset(&pc2, 0, sizeof(pc2));
        int rc2 = cli->peer_cert(cli, &pc2);
        if (rc2 == 0)
            fprintf(stderr, "  peer_cert after renegotiation: subject_cn='%s' der_len=%zu (first: %zu)\n",
                   pc2.subject_cn, pc2.der_len, snap_len);
        assert(memcmp(der1, snap, snap_len) == 0);
        assert(rc2 == -1);
        printf("  PASS: %s certificate after renegotiation: earlier DER intact, call refused\n",
               larger ? "larger" : "smaller");

        /* reset() ends the session; the next one starts fresh (no handshake yet: -1). */
        cli->reset(cli);
        assert(cli->peer_cert(cli, &pc2) == -1);

        free(snap);
        SSL_free(ssl);
        SSL_CTX_free(rctx);
        close(cfd);
        close(sfd);
        cli->destroy(cli);
        kl_tls_openssl_ctx_destroy(cctx);
        EVP_PKEY_free(k1); EVP_PKEY_free(k2);
        X509_free(c1); X509_free(c2);
        pem_pair_free(&p1); pem_pair_free(&p2);
    }
#endif
}

/* A CN that would not fit KlPeerCert.subject_cn[256] must be
 * OMITTED, not truncated: two long CNs sharing a 255-byte prefix must never
 * collapse to the same exposed string. The issuer CN (short) is unaffected. */
static void test_overlong_cn_omitted(KlAllocator *alloc, EVP_PKEY *ca_key,
                                     X509 *ca_crt, PemPair *ca, PemPair *server)
{
    printf("== Finding (r5): overlong CN omitted (not truncated) ==\n");

    char long_cn[300];
    memset(long_cn, 'a', sizeof(long_cn) - 1);
    long_cn[sizeof(long_cn) - 1] = '\0';        /* 299 'a's > subject_cn[256] */
    PemPair leaf = {0};
    gen_cert(long_cn, 0, ca_key, ca_crt, &leaf, NULL, NULL);

    /* mTLS: present the long-CN cert as the client cert to a REQUIRED server. */
    KlTlsCtx *sctx = kl_tls_openssl_ctx_create_from_buf(
        (const unsigned char *)server->cert_pem, strlen(server->cert_pem),
        (const unsigned char *)server->key_pem, strlen(server->key_pem),
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem),
        KL_MTLS_REQUIRED, alloc);
    assert(sctx);
    KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_from_buf(
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem), alloc);
    assert(cctx);
    assert(kl_tls_openssl_client_ctx_set_cert(cctx,
        (const unsigned char *)leaf.cert_pem, strlen(leaf.cert_pem),
        (const unsigned char *)leaf.key_pem, strlen(leaf.key_pem)) == 0);

    KlTls *srv = kl_tls_openssl_create(sctx, alloc);
    KlTls *cli = kl_tls_openssl_create(cctx, alloc);
    assert(srv && cli);
    assert(kl_tls_openssl_set_hostname(cli, "server.local") == 0);
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    assert(nonblock(fds[0]) == 0 && nonblock(fds[1]) == 0);

    /* Accept both fail-closed outcomes (some backends cap CN length at the TLS
     * layer). Where the handshake completes, the overlong CN must be empty. */
    if (drive_handshake(cli, fds[0], srv, fds[1]) != 0) {
        printf("  PASS: overlong-CN cert rejected at handshake (fail closed)\n");
    } else {
        KlPeerCert pc;
        memset(&pc, 0, sizeof(pc));
        assert(srv->peer_cert(srv, &pc) == 0);
        assert(pc.subject_cn[0] == '\0');               /* omitted, not truncated */
        assert(strcmp(pc.issuer_cn, "Keel Test CA") == 0); /* short CN still shown */
        printf("  PASS: overlong CN omitted; short issuer CN preserved\n");
    }

    close(fds[0]); close(fds[1]);
    cli->destroy(cli); srv->destroy(srv);
    kl_tls_openssl_ctx_destroy(sctx);
    kl_tls_openssl_ctx_destroy(cctx);
    pem_pair_free(&leaf);
}

/* Textual peer-cert identities must be canonicalized. A client
 * cert whose CN embeds a NUL ("trusted-user\0attacker") and whose SANs include
 * comma/control/NUL bytes must NOT surface those bytes to the application: the CN
 * is omitted (empty) and the hostile SANs are dropped, leaving only the clean one.
 * Proves the fail-closed identity handling over a real mTLS handshake. */
static void test_identity_canonicalization(KlAllocator *alloc, EVP_PKEY *ca_key,
                                           X509 *ca_crt, PemPair *ca, PemPair *server)
{
    printf("== Finding (r4): CN/SAN identity canonicalization ==\n");
    PemPair evil = {0};
    gen_cert_evil(ca_key, ca_crt, &evil);

    /* Server REQUIRES a client cert; the client presents the crafted 'evil' one. */
    KlTlsCtx *sctx = kl_tls_openssl_ctx_create_from_buf(
        (const unsigned char *)server->cert_pem, strlen(server->cert_pem),
        (const unsigned char *)server->key_pem, strlen(server->key_pem),
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem),
        KL_MTLS_REQUIRED, alloc);
    assert(sctx);
    KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_from_buf(
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem), alloc);
    assert(cctx);
    assert(kl_tls_openssl_client_ctx_set_cert(cctx,
        (const unsigned char *)evil.cert_pem, strlen(evil.cert_pem),
        (const unsigned char *)evil.key_pem, strlen(evil.key_pem)) == 0);

    KlTls *srv = kl_tls_openssl_create(sctx, alloc);
    KlTls *cli = kl_tls_openssl_create(cctx, alloc);
    assert(srv && cli);
    assert(kl_tls_openssl_set_hostname(cli, "server.local") == 0);

    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    assert(nonblock(fds[0]) == 0 && nonblock(fds[1]) == 0);
    int cfd = fds[0], sfd = fds[1];

    /* Two safe outcomes are acceptable, both fail-closed:
     *   (a) the backend rejects the malformed CN/SAN at the TLS layer outright
     *       (e.g. LibreSSL parses the hostile SAN strictly and aborts), or
     *   (b) the handshake completes and the adapter canonicalizes the identity:
     *       CN omitted, hostile SANs dropped (OpenSSL/BoringSSL).
     * What must NEVER happen is (b) surfacing the spoofable bytes. The normal-cert
     * mTLS path in axis1_socket_bio proves a well-formed client cert DOES complete
     * and yields its real identity, so a rejection here is specific to the hostile
     * content: not a handshake defect. */
    int hs = drive_handshake(cli, cfd, srv, sfd);
    if (hs != 0) {
        printf("  PASS: hostile-identity cert rejected at handshake (fail closed)\n");
    } else {
        KlPeerCert pc;
        memset(&pc, 0, sizeof(pc));
        assert(srv->peer_cert(srv, &pc) == 0);
        assert(pc.verified == 1);               /* still chains to the CA */

        printf("  subject_cn='%s' san='%s'\n", pc.subject_cn, pc.san);
        /* CN carried an embedded NUL -> rejected, surfaced empty (fail closed). */
        assert(pc.subject_cn[0] == '\0');
        /* Only the clean DNS SAN survives; comma/control/NUL entries are dropped. */
        assert(strstr(pc.san, "DNS:good.example") != NULL);
        assert(strstr(pc.san, "evil") == NULL);
        assert(strstr(pc.san, "inj") == NULL);
        assert(strchr(pc.san, ',') == NULL);    /* no ambiguous unescaped comma */
        /* The DER identity remains complete regardless of text canonicalization. */
        assert(pc.der_len > 0 && pc.der != NULL);
        assert(strlen(pc.fingerprint_sha256) == 64);
        printf("  PASS: embedded-NUL CN rejected; malformed SANs omitted\n");
    }

    close(cfd);
    close(sfd);
    cli->destroy(cli);
    srv->destroy(srv);
    kl_tls_openssl_ctx_destroy(sctx);
    kl_tls_openssl_ctx_destroy(cctx);
    pem_pair_free(&evil);
}

/* Prove the TLS 1.2 minimum floor is actually enforced: a raw
 * client capped at an obsolete protocol (TLS 1.1) must NOT negotiate with the
 * adapter server. Failure of SSL_CTX_set_min_proto_version(TLS1_2) is fatal during
 * context creation; this asserts the resulting floor holds on the wire. */
static void test_obsolete_protocol_rejected(KlAllocator *alloc, PemPair *server)
{
#ifdef TLS1_1_VERSION
    printf("== Finding (r3): TLS 1.1 client -> rejected by 1.2 floor ==\n");

    /* Adapter server (code under test) with its default TLS 1.2 minimum. */
    KlTlsCtx *sctx = kl_tls_openssl_ctx_create_from_buf(
        (const unsigned char *)server->cert_pem, strlen(server->cert_pem),
        (const unsigned char *)server->key_pem, strlen(server->key_pem),
        NULL, 0, KL_MTLS_NONE, alloc);
    assert(sctx);
    KlTls *srv = kl_tls_openssl_create(sctx, alloc);
    assert(srv);

    /* Raw OpenSSL client forced to offer at most TLS 1.1. Best-effort widen the
     * lower bound so it emits a genuine <=1.1 ClientHello; capping the max at 1.1
     * is the assertion that matters (a known constant, so this must succeed). If
     * the library lacks TLS 1.1 entirely the empty version range still fails the
     * handshake: the same outcome we assert. */
    SSL_CTX *rctx = SSL_CTX_new(TLS_client_method());
    assert(rctx);
    SSL_CTX_set_verify(rctx, SSL_VERIFY_NONE, NULL);
    SSL_CTX_set_min_proto_version(rctx, TLS1_VERSION);
    assert(SSL_CTX_set_max_proto_version(rctx, TLS1_1_VERSION) == 1);
    SSL *ssl = SSL_new(rctx);
    assert(ssl);

    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    assert(nonblock(fds[0]) == 0 && nonblock(fds[1]) == 0);
    int cfd = fds[0], sfd = fds[1];
    SSL_set_fd(ssl, cfd);            /* BIO_NOCLOSE: we close cfd ourselves */
    SSL_set_connect_state(ssl);

    int cfail = 0, sfail = 0, sdone = 0;
    for (int iter = 0; iter < 400 && !cfail && !sfail && !sdone; iter++) {
        KlTlsResult r = srv->handshake(srv, sfd);
        if (r == KL_TLS_OK) sdone = 1;              /* must never happen */
        else if (r == KL_TLS_ERROR) sfail = 1;

        int rc = SSL_do_handshake(ssl);
        if (rc != 1) {
            int e = SSL_get_error(ssl, rc);
            if (e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE) cfail = 1;
        }
    }
    /* The obsolete protocol must be rejected: the adapter server never completes,
     * and the negotiation fails on at least one side. */
    assert(sdone == 0);
    assert(sfail == 1 || cfail == 1);
    printf("  PASS: obsolete-protocol (TLS 1.1) client rejected by 1.2 floor\n");

    SSL_free(ssl);
    SSL_CTX_free(rctx);
    close(cfd);
    close(sfd);
    srv->destroy(srv);
    kl_tls_openssl_ctx_destroy(sctx);
#else
    (void)alloc; (void)server;
    printf("== Finding (r3): TLS1_1_VERSION unavailable, skipping floor test ==\n");
#endif
}

/* ── A provider that reports failures only through io_status ─────── */

/* A readiness socket provider with no hosted errno, as a freestanding stack has: each failure is
 * reported only through its io_status op, and errno is left holding an unrelated value (EIO). It
 * also injects failures ahead of the real I/O: a would-block on every fourth call from the second,
 * and an interrupted call on every fourth from the fourth. The BIO must take its classification
 * from the provider: a would-block retried later, an interrupted call retried at once. Reading
 * errno instead would see EIO and fail the session. */
static unsigned   g_np_calls, g_np_wouldblock, g_np_interrupted;
static KlIoStatus g_np_last;

/* What the provider does instead of the injection pattern above. */
enum { NP_MIXED, NP_PASS, NP_INTERRUPTED_N, NP_INTERRUPTED_FOREVER, NP_FATAL, NP_EOF };
static int g_np_mode = NP_MIXED;
static int g_np_intr_left;   /* NP_INTERRUPTED_N: calls still to interrupt, then pass through */

/* 1: fail this call (-1, status in g_np_last); 2: report EOF (0); 0: do the real I/O. */
static int np_inject(void) {
    unsigned c = g_np_calls++;
    switch (g_np_mode) {
    case NP_PASS:
        return 0;
    case NP_INTERRUPTED_N:
        if (g_np_intr_left <= 0) return 0;
        g_np_intr_left--;
        g_np_last = KL_IO_INTERRUPTED; g_np_interrupted++; errno = EIO; return 1;
    case NP_INTERRUPTED_FOREVER:
        g_np_last = KL_IO_INTERRUPTED; g_np_interrupted++; errno = EIO; return 1;
    case NP_FATAL:                     /* errno says "retry": only io_status may decide */
        g_np_last = KL_IO_FATAL; errno = EAGAIN; return 1;
    case NP_EOF:
        return 2;
    default:
        break;
    }
    if (c % 4 == 1) { g_np_last = KL_IO_WOULD_BLOCK; g_np_wouldblock++; errno = EIO; return 1; }
    if (c % 4 == 3) { g_np_last = KL_IO_INTERRUPTED; g_np_interrupted++; errno = EIO; return 1; }
    return 0;
}
static void np_classify(void) {
    g_np_last = (errno == EAGAIN || errno == EWOULDBLOCK) ? KL_IO_WOULD_BLOCK
              : errno == EINTR ? KL_IO_INTERRUPTED : KL_IO_FATAL;
    errno = EIO;
}
static kl_ssize_t np_send(void *ctx, KlSocketHandle fd, const void *buf, size_t len) {
    (void)ctx;
    int inj = np_inject();
    if (inj == 1) return -1;
    if (inj == 2) { g_np_last = KL_IO_CLOSED; errno = EPIPE; return -1; }   /* peer gone */
    kl_ssize_t r = send((int)(intptr_t)fd, buf, len, 0);
    if (r < 0) np_classify();
    return r;
}
static kl_ssize_t np_recv(void *ctx, KlSocketHandle fd, void *buf, size_t len) {
    (void)ctx;
    int inj = np_inject();
    if (inj == 1) return -1;
    if (inj == 2) return 0;                                                 /* bare EOF */
    kl_ssize_t r = recv((int)(intptr_t)fd, buf, len, 0);
    if (r < 0) np_classify();
    return r;
}
static KlIoStatus np_io_status(void *ctx) { (void)ctx; return g_np_last; }
static const KlSocketOps g_np_ops = {
    .send = np_send, .recv = np_recv, .io_status = np_io_status, .name = "io-status-only",
};

static void test_provider_io_status_classifies(KlAllocator *alloc, PemPair *ca, PemPair *server)
{
    printf("== readiness BIO: would-block / interrupted come from the provider's io_status ==\n");
    KlTlsCtx *sctx = kl_tls_openssl_ctx_create_from_buf(
        (const unsigned char *)server->cert_pem, strlen(server->cert_pem),
        (const unsigned char *)server->key_pem, strlen(server->key_pem),
        NULL, 0, KL_MTLS_NONE, alloc);
    assert(sctx);
    KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_from_buf(
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem), alloc);
    assert(cctx);
    KlTls *srv = kl_tls_openssl_create(sctx, alloc);
    KlTls *cli = kl_tls_openssl_create(cctx, alloc);
    assert(srv && cli);
    assert(kl_tls_openssl_set_hostname(cli, "server.local") == 0);

    KlSocketProvider prov;
    memset(&prov, 0, sizeof prov);
    prov.ops = &g_np_ops;
    assert(srv->set_socket_provider && cli->set_socket_provider);
    srv->set_socket_provider(srv, &prov);
    cli->set_socket_provider(cli, &prov);

    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    assert(nonblock(fds[0]) == 0 && nonblock(fds[1]) == 0);
    g_np_calls = g_np_wouldblock = g_np_interrupted = 0;
    assert(drive_handshake(cli, fds[0], srv, fds[1]) == 0);
    roundtrip(cli, fds[0], srv, fds[1], "through an io_status-only provider");
    roundtrip(srv, fds[1], cli, fds[0], "and back");
    printf("  injected: %u would-block, %u interrupted (of %u calls)\n",
           g_np_wouldblock, g_np_interrupted, g_np_calls);
    assert(g_np_wouldblock > 0 && g_np_interrupted > 0);
    printf("  PASS: handshake + round-trip classified by io_status, errno never consulted\n");

    char b[64];
    /* Interrupted ten times, then fine: each call is retried at once inside the BIO, so the read
     * returns the data already waiting and the write goes out, in one call each, with no further
     * readiness event (Keel's readiness loops are edge-triggered: a WANT_* here would wait for an
     * edge that never comes). */
    g_np_mode = NP_PASS;
    assert(srv->write(srv, fds[1], "ping", 4) == 4);
    g_np_mode = NP_INTERRUPTED_N;
    g_np_intr_left = 10;
    g_np_interrupted = 0;
    kl_ssize_t rr = cli->read(cli, fds[0], b, sizeof b);
    unsigned read_intr = g_np_interrupted;
    g_np_intr_left = 10;
    g_np_interrupted = 0;
    kl_ssize_t wr = cli->write(cli, fds[0], "pong", 4);
    unsigned write_intr = g_np_interrupted;
    g_np_mode = NP_PASS;
    printf("  interrupted 10 times: read=%zd (%u interruptions), write=%zd (%u interruptions)\n",
           (ssize_t)rr, read_intr, (ssize_t)wr, write_intr);
    assert(rr == 4 && memcmp(b, "ping", 4) == 0 && read_intr == 10);
    assert(wr == 4 && write_intr == 10);
    size_t pg = 0;
    for (int i = 0; i < 50 && pg < 4; i++) {
        kl_ssize_t n = srv->read(srv, fds[1], b + pg, sizeof b - pg);
        if (n > 0) pg += (size_t)n;
    }
    assert(pg == 4 && memcmp(b, "pong", 4) == 0);
    g_np_mode = NP_MIXED;
    printf("  PASS: interrupted calls are retried at once; the operation completes in the same call\n");

    cli->destroy(cli);
    srv->destroy(srv);
    close(fds[0]);
    close(fds[1]);

    /* The rest on a fresh pair each, through the same provider:
     *   close_notify then the transport's EOF: a clean close (read -1, at_eof 1);
     *   a bare EOF (recv 0, no close_notify): a truncation (read -1, at_eof 0);
     *   KL_IO_FATAL with errno reading EAGAIN: read and write fail (-1), errno ignored;
     *   a provider interrupted forever: the read, and the write, fail (-1) after exactly
     *   KL_TLS_BIO_EINTR_RETRIES (16) immediate attempts: no spin, no wait for an edge. */
    enum { C_NOTIFY, C_BARE, C_FATAL, C_INTR_READ, C_INTR_WRITE, C_COUNT };
    static const char *const cname[C_COUNT] = { "close_notify", "bare EOF", "fatal",
                                                "interrupted forever (read)",
                                                "interrupted forever (write)" };
    for (int c = 0; c < C_COUNT; c++) {
        g_np_mode = NP_MIXED;
        srv = kl_tls_openssl_create(sctx, alloc);
        cli = kl_tls_openssl_create(cctx, alloc);
        assert(srv && cli);
        assert(kl_tls_openssl_set_hostname(cli, "server.local") == 0);
        srv->set_socket_provider(srv, &prov);
        cli->set_socket_provider(cli, &prov);
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
        assert(nonblock(fds[0]) == 0 && nonblock(fds[1]) == 0);
        assert(drive_handshake(cli, fds[0], srv, fds[1]) == 0);
        roundtrip(srv, fds[1], cli, fds[0], "before the case");
        kl_ssize_t n = 0;
        int eof = 0;
        unsigned calls = 0;
        if (c == C_NOTIFY) {
            for (int i = 0; i < 20 && srv->shutdown(srv, fds[1]) != KL_TLS_OK; i++) { }
            shutdown(fds[1], SHUT_WR);
            for (int i = 0; i < 50 && (n = cli->read(cli, fds[0], b, sizeof b)) == 0; i++) { }
            eof = cli->at_eof(cli);
            assert(n == -1 && eof == 1);
        } else if (c == C_BARE) {
            g_np_mode = NP_EOF;
            for (int i = 0; i < 50 && (n = cli->read(cli, fds[0], b, sizeof b)) == 0; i++) { }
            eof = cli->at_eof(cli);
            assert(n == -1 && eof == 0);
        } else if (c == C_FATAL) {
            g_np_mode = NP_FATAL;
            n = cli->read(cli, fds[0], b, sizeof b);
            assert(n == -1 && !cli->at_eof(cli));
            kl_ssize_t w2 = cli->write(cli, fds[0], "x", 1);
            assert(w2 == -1);
        } else {
            g_np_mode = NP_INTERRUPTED_FOREVER;
            g_np_calls = 0;
            n = c == C_INTR_READ ? cli->read(cli, fds[0], b, sizeof b)
                                 : cli->write(cli, fds[0], "x", 1);
            calls = g_np_calls;
            assert(n == -1 && calls == 16);
        }
        g_np_mode = NP_MIXED;
        if (c >= C_INTR_READ)
            printf("  %s: result %zd, provider calls %u\n", cname[c], (ssize_t)n, calls);
        else
            printf("  %s: result %zd, at_eof %d\n", cname[c], (ssize_t)n, eof);
        cli->destroy(cli);
        srv->destroy(srv);
        close(fds[0]);
        close(fds[1]);
    }
    printf("  PASS: clean and bare EOF, fatal, and a provider interrupted forever classify as before\n");
    kl_tls_openssl_ctx_destroy(sctx);
    kl_tls_openssl_ctx_destroy(cctx);
}

/* ── A write error is terminal for the session (the KlTls write contract) ───────────────────────
 * The socket under the server's session is a provider wrapping the host one: it can make the next
 * send would-block once, or take 10 bytes of a record and then fail the send after it for good
 * (KL_IO_FATAL, errno EPIPE: the peer reset) once, then pass through again, as a transport that does
 * not latch its own failure would. Retryable outcomes stay retryable: a would-block write answers 0
 * and its retry with the same bytes goes out whole; a write larger than one record makes progress
 * and every byte arrives in order. A write that fails part way answers -1, and from then on the
 * session is failed: a later write (other bytes, or the same again) answers -1 and sends nothing,
 * shutdown sends nothing and answers KL_TLS_ERROR, and the peer sees neither application data after
 * the failure nor a close_notify (its read fails, at_eof 0). Before: the library kept the rest of
 * the cut record, and the next write, with any buffer, flushed it and was acknowledged for its own
 * bytes; shutdown then sent close_notify on the failed session. A reset session is usable again
 * (the session object a server slot keeps for its next connection). */
static int g_wf_fail;
#define WF_CHECK(cond, what) do { if (!(cond)) { printf("  FAIL: %s\n", what); g_wf_fail++; } } while (0)

enum { WF_PASS, WF_BLOCK_ONCE, WF_SHORT_THEN_FATAL, WF_FATAL_NEXT };
static KlSocketOps        g_wf_ops;
static KlSocketProvider   g_wf_prov;
static const KlSocketProvider *g_wf_real;
static int        g_wf_mode;
static int        g_wf_injected;     /* the status of the send just failed is this wrapper's */
static KlIoStatus g_wf_last;
static size_t     g_wf_sent;         /* bytes the wrapper handed to the socket */
static unsigned   g_wf_injections;
static int        g_wf_skip_big;     /* WF_SHORT_THEN_FATAL: sends of 1000 bytes or more let through
                                      * first (a record of a chunk before the one cut off) */

static kl_ssize_t wf_send(void *ctx, KlSocketHandle fd, const void *buf, size_t len) {
    g_wf_injected = 0;
    if (g_wf_mode == WF_BLOCK_ONCE) {
        g_wf_mode = WF_PASS;
        g_wf_injected = 1; g_wf_last = KL_IO_WOULD_BLOCK; g_wf_injections++;
        errno = EAGAIN;
        return -1;
    }
    if (g_wf_mode == WF_FATAL_NEXT) {
        g_wf_mode = WF_PASS;
        g_wf_injected = 1; g_wf_last = KL_IO_FATAL; g_wf_injections++;
        errno = EPIPE;
        return -1;
    }
    if (g_wf_mode == WF_SHORT_THEN_FATAL && len >= 1000 && g_wf_skip_big > 0) {
        g_wf_skip_big--;
    } else if (g_wf_mode == WF_SHORT_THEN_FATAL) {    /* 10 bytes of this record, then the failure */
        if (len > 10) len = 10;
        g_wf_mode = WF_FATAL_NEXT;
    }
    kl_ssize_t r = g_wf_real->ops->send(ctx, fd, buf, len);
    if (r > 0) g_wf_sent += (size_t)r;
    return r;
}
static KlIoStatus wf_io_status(void *ctx) {
    if (g_wf_injected) {                       /* the injected send's status, asked for once */
        g_wf_injected = 0;
        return g_wf_last;
    }
    if (g_wf_real->ops->io_status) return g_wf_real->ops->io_status(ctx);
    return (errno == EAGAIN || errno == EWOULDBLOCK) ? KL_IO_WOULD_BLOCK
         : errno == EINTR ? KL_IO_INTERRUPTED : KL_IO_FATAL;
}
static const KlSocketProvider *wf_provider(void) {
    g_wf_real = kl_socket_provider_posix();
    g_wf_ops = *g_wf_real->ops;
    g_wf_ops.send = wf_send;
    g_wf_ops.io_status = wf_io_status;
    g_wf_prov = *g_wf_real;
    g_wf_prov.ops = &g_wf_ops;
    g_wf_mode = WF_PASS;
    return &g_wf_prov;
}

/* Read what `t` yields on `fd` into buf (up to cap), until want bytes, an error, or `idle` reads
 * that yield nothing in a row. Returns the bytes read; *err is 1 when the read failed. */
static size_t wf_read(KlTls *t, int fd, unsigned char *buf, size_t cap, size_t want, int idle,
                      int *err) {
    size_t got = 0;
    int quiet = 0;
    *err = 0;
    while (got < want && got < cap && quiet < idle) {
        kl_ssize_t n = t->read(t, fd, buf + got, cap - got);
        if (n > 0) { got += (size_t)n; quiet = 0; continue; }
        if (n < 0) { *err = 1; break; }
        quiet++;
        (void)poll(NULL, 0, 2);
    }
    return got;
}

static void test_write_failure_is_terminal(KlAllocator *alloc, PemPair *ca, PemPair *server)
{
    printf("== a write error is terminal for the session; would-block and short writes are not ==\n");
    KlTlsCtx *sctx = kl_tls_openssl_ctx_create_from_buf(
        (const unsigned char *)server->cert_pem, strlen(server->cert_pem),
        (const unsigned char *)server->key_pem, strlen(server->key_pem),
        NULL, 0, KL_MTLS_NONE, alloc);
    KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_from_buf(
        (const unsigned char *)ca->cert_pem, strlen(ca->cert_pem), alloc);
    assert(sctx && cctx);
    KlTls *srv = kl_tls_openssl_create(sctx, alloc);
    KlTls *cli = kl_tls_openssl_create(cctx, alloc);
    assert(srv && cli);
    assert(kl_tls_openssl_set_hostname(cli, "server.local") == 0);
    assert(srv->set_socket_provider);
    srv->set_socket_provider(srv, wf_provider());
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    assert(nonblock(fds[0]) == 0 && nonblock(fds[1]) == 0);
    int cfd = fds[0], sfd = fds[1];
    assert(drive_handshake(cli, cfd, srv, sfd) == 0);
    roundtrip(srv, sfd, cli, cfd, "before any failure");

    static unsigned char rbuf[64 * 1024];
    int err = 0;
    /* A zero-length write is a no-op (0) and leaves the session usable: the next write goes out. */
    kl_ssize_t zw = srv->write(srv, sfd, "", 0);
    kl_ssize_t zw2 = srv->write(srv, sfd, "after", 5);
    size_t zgot = wf_read(cli, cfd, rbuf, sizeof rbuf, 5, 200, &err);
    printf("  zero-length write %zd, then %zd, peer read %zu\n", (ssize_t)zw, (ssize_t)zw2, zgot);
    WF_CHECK(zw == 0, "a zero-length write did not answer 0");
    WF_CHECK(zw2 == 5 && zgot == 5 && memcmp(rbuf, "after", 5) == 0,
             "a zero-length write failed the session");
    /* Would-block once: 0, then the retry with the same bytes goes out whole. */
    g_wf_mode = WF_BLOCK_ONCE;
    kl_ssize_t wb = srv->write(srv, sfd, "would block once", 16);
    kl_ssize_t wb2 = srv->write(srv, sfd, "would block once", 16);
    size_t got = wf_read(cli, cfd, rbuf, sizeof rbuf, 16, 200, &err);
    printf("  would-block: write %zd, retry %zd, peer read %zu\n", (ssize_t)wb, (ssize_t)wb2, got);
    WF_CHECK(wb == 0, "a would-block write did not answer 0 (WANT_WRITE)");
    WF_CHECK(wb2 == 16, "the retry of a would-block write did not go out whole");
    WF_CHECK(got == 16 && memcmp(rbuf, "would block once", 16) == 0, "the retried bytes did not arrive");

    /* Larger than one record: progress (possibly short), every byte in order. */
    enum { BIG = 40000 };
    static unsigned char big[BIG];
    for (size_t i = 0; i < BIG; i++) big[i] = (unsigned char)('a' + (i * 7) % 26);
    size_t off = 0, rd = 0;
    int shorts = 0, failed = 0;
    for (int i = 0; i < 100000 && (off < BIG || rd < BIG) && !failed; i++) {
        if (off < BIG) {
            kl_ssize_t n = srv->write(srv, sfd, big + off, BIG - off);
            if (n < 0) failed = 1;
            else if (n > 0) { if ((size_t)n < BIG - off) shorts++; off += (size_t)n; }
        }
        kl_ssize_t r = cli->read(cli, cfd, rbuf + rd, sizeof rbuf - rd);
        if (r > 0) rd += (size_t)r;
        else if (r < 0) failed = 1;
    }
    printf("  large write: %zu written (%d short returns), %zu read, failed %d\n", off, shorts, rd,
           failed);
    WF_CHECK(!failed && off == BIG && rd == BIG && memcmp(rbuf, big, BIG) == 0,
             "a write larger than a record lost, reordered or failed");

    /* The failure: 10 bytes of the record, then the transport fails once, then takes bytes again. */
    static unsigned char d1[1000], d2[1000];
    memset(d1, 'A', sizeof d1);
    memset(d2, 'B', sizeof d2);
    g_wf_mode = WF_SHORT_THEN_FATAL;
    kl_ssize_t f = srv->write(srv, sfd, d1, sizeof d1);
    size_t sent_at_failure = g_wf_sent;
    kl_ssize_t later = srv->write(srv, sfd, d2, sizeof d2);     /* other bytes */
    kl_ssize_t again = srv->write(srv, sfd, d1, sizeof d1);     /* the same bytes again */
    KlTlsResult sr = srv->shutdown(srv, sfd);
    size_t sent_after = g_wf_sent - sent_at_failure;
    shutdown(sfd, SHUT_WR);                                     /* the FIN, after whatever was sent */
    got = wf_read(cli, cfd, rbuf, sizeof rbuf, sizeof rbuf, 200, &err);
    int clean = cli->at_eof ? cli->at_eof(cli) : -1;
    printf("  failed write %zd; later write %zd, same again %zd, shutdown %d, %zu bytes sent after; "
           "peer read %zu bytes, read failed %d, at_eof %d\n", (ssize_t)f, (ssize_t)later,
           (ssize_t)again, (int)sr, sent_after, got, err, clean);
    WF_CHECK(f == -1, "the write cut off by a transport failure did not answer -1");
    WF_CHECK(later == -1, "a later write on the failed session was accepted (a stale record acked)");
    WF_CHECK(again == -1, "the failed write, repeated, was accepted");
    WF_CHECK(sr == KL_TLS_ERROR, "shutdown on the failed session did not answer KL_TLS_ERROR");
    WF_CHECK(sent_after == 0, "bytes went to the socket after the session failed");
    WF_CHECK(got == 0, "the peer read application data after the failure");
    WF_CHECK(err == 1 && clean == 0, "the peer saw a clean close (close_notify) of a failed session");
    close(fds[0]);
    close(fds[1]);

    /* Retired and reused: reset clears the failure; a new connection works both ways. */
    srv->reset(srv);
    cli->destroy(cli);
    cli = kl_tls_openssl_create(cctx, alloc);
    assert(cli);
    assert(kl_tls_openssl_set_hostname(cli, "server.local") == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    assert(nonblock(fds[0]) == 0 && nonblock(fds[1]) == 0);
    g_wf_mode = WF_PASS;
    int hs = drive_handshake(cli, fds[0], srv, fds[1]);
    WF_CHECK(hs == 0, "a reset session did not handshake again");
    if (hs == 0) {
        roundtrip(srv, fds[1], cli, fds[0], "after reset, server to client");
        roundtrip(cli, fds[0], srv, fds[1], "after reset, client to server");
    }
    printf("  after reset: handshake %d, round trips done\n", hs);
    cli->destroy(cli);
    srv->destroy(srv);
    close(fds[0]);
    close(fds[1]);
    kl_tls_openssl_ctx_destroy(sctx);
    kl_tls_openssl_ctx_destroy(cctx);
    if (!g_wf_fail) printf("  PASS: the failure is sticky and silent; retryable outcomes are not\n");
}

/* ── Server over the real adapter: a response whose TLS send failed is not delivered ──────────────
 * A Keel server (readiness loop) whose socket provider is the wrapper above; the client is a real
 * session of the same library on a blocking socket. One server and one connection per scenario:
 *   0. control: a Connection: close request; the response arrives whole, is logged, and the server's
 *      close_notify follows (the client's read ends cleanly, at_eof 1);
 *   1. the server's own send of a buffered response is cut off: 10 bytes of its first record, then
 *      the transport fails once (EPIPE) and would take bytes again;
 *   2. a handler sends its buffered response itself and that send is cut off the same way; the
 *      server's driver then comes to send the response;
 *   3. as 2 for a file response: the handler's first send puts out the head and the first 8 KiB
 *      chunk, its second is cut off in the next chunk's record;
 *   4. the client resets the TCP connection (SO_LINGER 0) once the head is in while the handler
 *      sends a 4 MiB buffered response itself: a failure the kernel keeps (EPIPE / ECONNRESET).
 * In 1 to 3 the response is failed: the peer decrypts only a correct prefix of it (nothing for a
 * buffered response cut off in its first record), gets no close_notify (its read fails, at_eof 0),
 * it is logged once, as FAILED, and the connection is not reused (a second request is not
 * answered). In 4 the handler's send ends -1 and the response is logged once, as FAILED (3.x logged
 * none of the failed responses). Before (the core and this adapter unchanged): in 2
 * and 3 the driver resumed on the failed session, the library flushed the cut record, the whole
 * response arrived, was logged, and the connection answered the next request; in 1 the release sent
 * close_notify after the flushed remnant. */
static KlHttpServer g_sf_srv;
static int g_sf_scenario, g_sf_logged, g_sf_failed, g_sf_hrc = -9;
static char g_sf_body[3000];
static char *g_sf_big;                   /* scenario 4's body */
enum { SF_BIG = 4 << 20, SF_FILE_LEN = 40000 };
static char g_sf_path[512];
static unsigned char g_sf_file[SF_FILE_LEN];

static void sf_access_log(const KlHttpRequest *req, int status, KlHttpAccessOutcome outcome,
                          size_t bytes, double ms, void *ud)
{
    (void)req; (void)status; (void)bytes; (void)ms; (void)ud;
    g_sf_logged++;
    if (outcome != KL_HTTP_ACCESS_COMPLETED) g_sf_failed++;   /* an unknown value counts as failed */
}
static void sf_handler(KlHttpRequest *req, KlHttpResponse *res, void *ud)
{
    (void)req; (void)ud;
    if (g_sf_scenario == 3 || g_sf_scenario == 5) {
        int fd = open(g_sf_path, O_RDONLY);
        if (fd < 0) return;
        kl_http_response_file(res, fd, SF_FILE_LEN);
    } else if (g_sf_scenario == 4) {
        (void)kl_http_response_body_borrow(res, g_sf_big, SF_BIG);
    } else {
        (void)kl_http_response_body_copy(res, g_sf_body, sizeof g_sf_body);
    }
    switch (g_sf_scenario) {
    case 1:
        g_wf_mode = WF_SHORT_THEN_FATAL;                /* the server's send meets it */
        break;
    case 2:
        g_wf_mode = WF_SHORT_THEN_FATAL;
        g_sf_hrc = kl_http_response_send(res);          /* cut off: -1 */
        break;
    case 3:
    case 5:                                             /* 5: the head, chunk 0; then chunk 1 cut */
        g_sf_hrc = kl_http_response_send(res);          /* the head and the first chunk: 1 */
        if (g_sf_hrc != 1) break;
        g_wf_mode = WF_SHORT_THEN_FATAL;
        g_wf_skip_big = g_sf_scenario == 5 ? 1 : 0;     /* 5: the chunk's second record is cut */
        g_sf_hrc = kl_http_response_send(res);          /* cut off: -1 */
        g_wf_skip_big = 0;
        break;
    case 4:
        for (int i = 0; i < 300; i++) {                 /* until the reset ends it */
            g_sf_hrc = kl_http_response_send(res);
            if (g_sf_hrc != 1) break;
            (void)poll(NULL, 0, 20);
        }
        break;
    default:
        break;
    }
}
static void *sf_srv_main(void *arg) {
    (void)arg;
    kl_http_server_run(&g_sf_srv);
    kl_http_server_free(&g_sf_srv);
    return NULL;
}

static int sf_connect(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((uint16_t)kl_http_server_bound_port(&g_sf_srv));
    if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof a) != 0) {
        if (fd >= 0) close(fd);
        return -1;
    }
    struct timeval tv = { 0, 200 * 1000 };              /* a read that waits longer yields nothing */
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    return fd;
}

/* The prefix of a response in buf[0..n): 1 when its head is a 200 and every body byte present
 * matches `body`; *whole is 1 when all body_len bytes are there. */
static int sf_prefix_ok(const unsigned char *buf, size_t n, const void *body, size_t body_len,
                        int *whole)
{
    *whole = 0;
    if (n == 0) return 1;                                /* nothing decrypted: a correct prefix */
    if (n < 12 || memcmp(buf, "HTTP/1.1 200", 12) != 0) return 0;
    const unsigned char *e = NULL;
    for (size_t i = 0; i + 4 <= n; i++)
        if (memcmp(buf + i, "\r\n\r\n", 4) == 0) { e = buf + i + 4; break; }
    if (!e) return 1;                                    /* the head in part */
    size_t got = n - (size_t)(e - buf);
    if (got > body_len) return 0;                        /* bytes past the body: desynchronised */
    *whole = got == body_len;
    return memcmp(e, body, got) == 0;
}

/* One request on a fresh connection; returns the plaintext read (up to cap) and how it ended. */
static size_t sf_request(KlTlsCtx *cctx, KlAllocator *alloc, const char *rq, unsigned char *buf,
                         size_t cap, int rst, int *err, int *clean, int *second)
{
    *err = *clean = *second = -1;
    int fd = sf_connect();
    if (fd < 0) return 0;
    KlTls *t = kl_tls_openssl_create(cctx, alloc);
    KlTlsResult hr = KL_TLS_ERROR;
    int spins = 0;
    while (t && (hr = t->handshake(t, (KlSocketHandle)fd)) != KL_TLS_OK && hr != KL_TLS_ERROR &&
           ++spins < 1000) {}
    size_t got = 0;
    if (hr == KL_TLS_OK && t->write(t, (KlSocketHandle)fd, rq, strlen(rq)) == (kl_ssize_t)strlen(rq)) {
        if (rst) {                                       /* the head, then a TCP reset */
            got = wf_read(t, fd, buf, cap, 12, 50, err);
            struct linger lg = { 1, 0 };
            (void)setsockopt(fd, SOL_SOCKET, SO_LINGER, &lg, sizeof lg);
        } else {
            got = wf_read(t, fd, buf, cap, cap, 10, err);
            /* The response arrived and the connection stayed up: is it reused? */
            const char *ka = "GET /sf HTTP/1.1\r\nHost: server.local\r\n\r\n";
            if (!*err && got > 0 && strstr(rq, "close") == NULL) {
                unsigned char b2[256];
                int e2 = 0;
                *second = 0;
                if (t->write(t, (KlSocketHandle)fd, ka, strlen(ka)) == (kl_ssize_t)strlen(ka) &&
                    wf_read(t, fd, b2, sizeof b2, 12, 10, &e2) >= 12 &&
                    memcmp(b2, "HTTP/1.1 200", 12) == 0)
                    *second = 1;
            }
            *clean = t->at_eof ? t->at_eof(t) : -1;
        }
    }
    if (t) t->destroy(t);
    close(fd);
    return got;
}

static int sf_file_create(void)
{
    static unsigned seq;                       /* mkstemp is hidden by -std=c11 on glibc */
    const char *dir = getenv("TMPDIR");
    int fd = -1;
    for (int i = 0; i < 100 && fd < 0; i++) {
        snprintf(g_sf_path, sizeof g_sf_path, "%s/keel_sf_%ld_%u", dir && *dir ? dir : ".",
                 (long)getpid(), seq++);
        fd = open(g_sf_path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    }
    if (fd < 0) return -1;
    for (size_t i = 0; i + 9 <= SF_FILE_LEN; i += 9) {
        char tmp[16];
        snprintf(tmp, sizeof tmp, "%08zu\n", i / 9);
        memcpy(g_sf_file + i, tmp, 9);
    }
    for (size_t i = SF_FILE_LEN - SF_FILE_LEN % 9; i < SF_FILE_LEN; i++) g_sf_file[i] = '#';
    int ok = write(fd, g_sf_file, SF_FILE_LEN) == SF_FILE_LEN;
    close(fd);
    return ok ? 0 : -1;
}

static void sf_server_start(KlTlsConfig *tc)
{
    KlHttpServerConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.bind_addr = "127.0.0.1";
    cfg.tls = tc;
    cfg.sockets = wf_provider();
    cfg.access_log = sf_access_log;
    assert(kl_http_server_init(&g_sf_srv, &cfg) == 0);
    kl_http_server_route(&g_sf_srv, "GET", "/sf", sf_handler, NULL, NULL);
}

static void test_server_tls_send_failure(KlAllocator *alloc, PemPair *server)
{
    printf("== Server: a response whose TLS send failed is not delivered (real sessions) ==\n");
    KlTlsCtx *sctx = kl_tls_openssl_ctx_create_from_buf(
        (const unsigned char *)server->cert_pem, strlen(server->cert_pem),
        (const unsigned char *)server->key_pem, strlen(server->key_pem),
        NULL, 0, KL_MTLS_NONE, alloc);
    KlTlsCtx *cctx = kl_tls_openssl_client_ctx_create_insecure(alloc);
    assert(sctx && cctx);
    memset(g_sf_body, 'x', sizeof g_sf_body);
    g_sf_big = malloc(SF_BIG);
    assert(g_sf_big);
    memset(g_sf_big, 'y', SF_BIG);
    assert(sf_file_create() == 0);
    KlTlsConfig tc = { .ctx = sctx, .factory = kl_tls_openssl_create, .ctx_destroy = NULL };

    static const char *const rq_close = "GET /sf HTTP/1.1\r\nHost: server.local\r\nConnection: close\r\n\r\n";
    static const char *const rq_ka = "GET /sf HTTP/1.1\r\nHost: server.local\r\n\r\n";
    static unsigned char buf[64 * 1024];
    for (int s = 0; s <= 4; s++) {
        /* A server of its own per scenario: no case depends on the slot state an earlier one
         * left (a reused slot's session reset is the adapter's reset test's subject). */
        sf_server_start(&tc);
        pthread_t tid;
        assert(pthread_create(&tid, NULL, sf_srv_main, NULL) == 0);
        for (int i = 0; i < 300 && kl_http_server_bound_port(&g_sf_srv) == 0; i++) (void)poll(NULL, 0, 10);
        int before = g_sf_logged, before_failed = g_sf_failed, err, clean, second, whole = 0;
        g_sf_scenario = s;
        g_sf_hrc = -9;
        size_t got = sf_request(cctx, alloc, s == 0 ? rq_close : rq_ka, buf, sizeof buf, s == 4,
                                &err, &clean, &second);
        (void)poll(NULL, 0, s == 4 ? 300 : 50);          /* the handler's loop, the release */
        g_sf_scenario = 0;
        kl_http_server_stop(&g_sf_srv);
        pthread_join(tid, NULL);
        int logged = g_sf_logged - before, failed = g_sf_failed - before_failed;
        int prefix = s == 3 ? sf_prefix_ok(buf, got, g_sf_file, SF_FILE_LEN, &whole)
                   : s == 4 ? 1 : sf_prefix_ok(buf, got, g_sf_body, sizeof g_sf_body, &whole);
        printf("  scenario %d: plaintext %zu bytes (prefix correct %d, whole %d), read failed %d, "
               "at_eof %d, logged %d, reused %d, handler send %d\n", s, got, prefix, whole, err,
               clean, logged, second, g_sf_hrc);
        WF_CHECK(prefix, "the peer decrypted bytes that are not the response");
        if (s == 0) {
            WF_CHECK(whole && logged == 1, "the control response did not arrive whole and logged");
            WF_CHECK(failed == 0, "the control response was logged as failed");
            WF_CHECK(err == 1 && clean == 1, "the control connection did not end with close_notify");
        } else if (s <= 3) {
            WF_CHECK(!whole, "a failed response arrived whole");
            WF_CHECK(s != 1 && s != 2 ? 1 : got == 0, "the peer decrypted part of a failed response");
            WF_CHECK(err == 1 && clean == 0, "a failed response's connection ended with close_notify");
            WF_CHECK(logged == 1 && failed == 1, "a failed response was not logged once, as FAILED");
            WF_CHECK(second != 1, "the connection of a failed response was reused");
            WF_CHECK(s == 1 || g_sf_hrc == -1, "the handler's cut-off send did not answer -1");
        } else {
            WF_CHECK(g_sf_hrc == -1, "the handler's send after the reset did not end -1");
            WF_CHECK(logged == 1 && failed == 1,
                     "a response cut off by a reset was not logged once, as FAILED");
        }
    }
    kl_tls_openssl_ctx_destroy(sctx);
    kl_tls_openssl_ctx_destroy(cctx);
    free(g_sf_big);
    (void)remove(g_sf_path);
    if (!g_wf_fail) printf("  PASS: a failed response is not delivered, reused or closed cleanly, and is logged once as FAILED\n");
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);   /* progress is visible in a log, also if a case hangs */
#if defined(KL_E2E_OSSL_ALLOC_HOOK)
    /* Before any OpenSSL allocation: the hook test_reset_alloc_failure arms (a pass-through). */
    g_oom_hooked = CRYPTO_set_mem_functions(oom_malloc, oom_realloc, oom_free);
#endif
    srand(1234);
    KlAllocator alloc = kl_allocator_default();

    /* CA (self-signed), a server leaf, and a client leaf all signed by the CA. */
    PemPair ca = {0}, server = {0}, client = {0};
    EVP_PKEY *ca_key = NULL; X509 *ca_crt = NULL;
    gen_cert("Keel Test CA", 1, NULL, NULL, &ca, &ca_key, &ca_crt);
    gen_cert("server.local", 0, ca_key, ca_crt, &server, NULL, NULL);
    gen_cert("client.local", 0, ca_key, ca_crt, &client, NULL, NULL);
    PemPair other = {0};
    gen_cert("other.local", 0, ca_key, ca_crt, &other, NULL, NULL);

    axis1_socket_bio(&alloc, &ca, &server, &client);
    axis2_memory_bio(&alloc, &ca, &server);

    /* Hardening regression suite. */
    test_der_alpn_lifetime(&alloc, &ca, &server, &client);
    test_two_simultaneous(&alloc, &ca, &server);
    test_hostname_mismatch(&alloc, &ca, &server);
    test_untrusted_ca(&alloc, &server);
    test_missing_client_cert(&alloc, &ca, &server);
    test_mtls_config_validation(&alloc, &server, &ca);
    test_feed_input_boundary(&alloc, &ca);
    test_from_buf_boundary(&alloc, &server, &ca);
    test_insecure_client(&alloc, &server);

    /* Truncation / allocation-failure / protocol-floor coverage additions. */
    test_peer_cert_null(&alloc, &ca, &server, &client);
    test_second_handshake_after_reset(&alloc, &ca, &server);
    test_server_reuse_after_clean_close(&alloc, &ca, &server, &client);
    test_client_reset_after_clean_close(&alloc, &ca, &server, &other);
    test_reset_alloc_failure(&alloc, &ca, &server, &other);
    test_ip_san(&alloc, ca_key, ca_crt, &ca);
    test_truncation_modes(&alloc, &ca, &server);
    test_alloc_failure_injection(&ca, &server, &client);
    test_obsolete_protocol_rejected(&alloc, &server);
    test_identity_canonicalization(&alloc, ca_key, ca_crt, &ca, &server);
    test_client_verified_flag(&alloc, &ca, &server);
    test_peer_cert_der_stable_in_session(&alloc, ca_key, ca_crt);
    test_overlong_cn_omitted(&alloc, ca_key, ca_crt, &ca, &server);
    test_error_queue_discipline(&alloc, &ca, &server);
    test_comp_large_write(&alloc, &ca, &server);
    test_comp_pending_write_abandon(&alloc, &ca, &server);
    test_comp_pending_retry_contract(&alloc, &ca, &server);
    test_comp_pending_hint_contract(&alloc, &ca, &server);
    test_fatal_read_latch(&alloc, &ca, &server);
    test_drain_style_retry(&alloc, &ca, &server);
    test_provider_io_status_classifies(&alloc, &ca, &server);
    test_write_failure_is_terminal(&alloc, &ca, &server);
    test_server_tls_send_failure(&alloc, &server);

    EVP_PKEY_free(ca_key);
    X509_free(ca_crt);
    pem_pair_free(&ca);
    pem_pair_free(&server);
    pem_pair_free(&client);
    pem_pair_free(&other);

    if (g_reuse_fail) { printf("\nFAIL: %d reset-after-close check(s)\n", g_reuse_fail); return 1; }
    if (g_a18_fail) { printf("\nFAIL: %d audit-18 check(s)\n", g_a18_fail); return 1; }
    if (g_wf_fail) { printf("\nFAIL: %d write-failure check(s)\n", g_wf_fail); return 1; }
    printf("\nALL PASS: both KlTls transport axes + hardening suite verified\n");
    return 0;
}
