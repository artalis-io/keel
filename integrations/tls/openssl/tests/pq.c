/* SPDX-License-Identifier: MIT
 * OpenSSL-only integration probe. Include the adapter privately to constrain
 * and observe its SSL sessions without exporting test hooks in libkeel. */
#define _POSIX_C_SOURCE 200809L
#define KL_TEST_PQ 1
#include "../tls_openssl.c"
#include <assert.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>
#include "tls_fixture.h"

#ifdef NDEBUG
#error "Qualification requires assertions"
#endif

typedef struct {
    size_t live, peak;
    int fail_next;
} Usage;

static void account(Usage *u, size_t old, size_t n) {
    assert(u->live >= old && n <= SIZE_MAX - (u->live - old));
    u->live = u->live - old + n;
    if (u->live > u->peak) u->peak = u->live;
}

static void *resize(void *ctx, void *p, size_t old, size_t n) {
    Usage *u = ctx;
    if (u->fail_next) { u->fail_next = 0; return NULL; }
    void *q = realloc(p, n);
    if (q) account(ctx, old, n);
    return q;
}
static void *take(void *ctx, size_t n) { return resize(ctx, NULL, 0, n); }
static void drop(void *ctx, void *p, size_t n) {
    account(ctx, n, 0);
    free(p);
}

/* OpenSSL's hooks lack a size on free. Preserve native alignment. */
typedef union { max_align_t align; size_t n; } Header;
static Usage provider;
static void *oss_resize(void *p, size_t n, const char *file, int line) {
    (void)file;
    (void)line;
    Header *h = p ? (Header *)p - 1 : NULL;
    if (n > SIZE_MAX - sizeof(*h)) return NULL;
    size_t old = h ? h->n : 0;
    if (!n) {
        account(&provider, old, 0);
        free(h);
        return NULL;
    }
    h = realloc(h, sizeof(*h) + n);
    if (!h) return NULL;
    account(&provider, old, n);
    h->n = n;
    return h + 1;
}
static void *oss_take(size_t n, const char *file, int line) {
    return oss_resize(NULL, n, file, line);
}
static void oss_drop(void *p, const char *file, int line) {
    (void)oss_resize(p, 0, file, line);
}

static SSL *session(KlTls *t) { return ((KlOpensslTls *)t)->ssl; }

static int intermediate;
static unsigned writes, partial;

static long count_writes(BIO *bio, int op, const char *data, size_t n,
                         int arg, long larg, int ret, size_t *processed) {
    (void)bio;
    (void)data;
    (void)arg;
    (void)larg;
    if (op == (BIO_CB_WRITE | BIO_CB_RETURN)) {
        writes++;
        if (ret > 0 && processed && *processed < n) partial++;
    }
    return ret;
}

static size_t check_peer(KlTls *t, const char *group, int ml, const char *cn) {
    SSL *s = session(t);
    assert(SSL_version(s) == TLS1_3_VERSION);
    const char *actual = SSL_get0_group_name(s);
    assert(actual && !OPENSSL_strcasecmp(group, actual));
    const char *sig = NULL;
    assert(SSL_get0_peer_signature_name(s, &sig) == 1 && sig);
    assert(!strcmp(sig, ml ? "mldsa65" : "ecdsa_secp256r1_sha256"));
    assert(!SSL_session_reused(s) && SSL_get_verify_result(s) == X509_V_OK);
    const char *alpn = t->alpn_protocol(t);
    assert(alpn && !strcmp(alpn, "h2"));
    STACK_OF(X509) *chain = SSL_get0_verified_chain(s);
    assert(chain && sk_X509_num(chain) == 2 + intermediate);
    for (int i = 0; i < sk_X509_num(chain); i++) {
        X509 *crt = sk_X509_value(chain, i);
        EVP_PKEY *pk = X509_get0_pubkey(crt);
        assert(pk && EVP_PKEY_is_a(pk, ml ? "ML-DSA-65" : "EC"));
        assert(X509_get_signature_nid(crt) ==
               (ml ? OBJ_txt2nid("2.16.840.1.101.3.4.3.18") : NID_ecdsa_with_SHA256));
    }
    KlPeerCert pc = {0};
    assert(t->peer_cert(t, &pc) == 0 && pc.verified);
    assert(!strcmp(pc.subject_cn, cn) && !strcmp(pc.issuer_cn, intermediate ? "Issuing CA" : "Keel Test CA"));
    assert(!strncmp(pc.san, "DNS:", 4) && !strcmp(pc.san + 4, cn));
    assert(pc.der && pc.der_len && pc.not_before < pc.not_after);
    unsigned char digest[32];
    unsigned int len = 0;
    assert(X509_digest(sk_X509_value(chain, 0), EVP_sha256(), digest, &len) && len == 32);
    char hex[65];
    for (size_t i = 0; i < len; i++) assert(snprintf(hex + i*2, 3, "%02x", digest[i]) == 2);
    assert(!strcmp(hex, pc.fingerprint_sha256));
    return pc.der_len;
}

/* A single bounded fragment per turn, with the TLS engine stepped between
 * fragments. This also covers partially delivered post-handshake tickets. */
static size_t move_one(KlTls *from, KlTls *to, size_t cap) {
    unsigned char buf[16384];
    assert(cap && cap <= sizeof(buf));
    kl_ssize_t n = from->drain_output(from, buf, cap);
    assert(n >= 0 && (size_t)n <= cap);
    if (n) assert(to->feed_input(to, buf, (size_t)n) == 0);
    return (size_t)n;
}

static int memory_step(KlTls **t, int *done, size_t cap) {
    size_t moved = 0;
    for (int i = 0; i < 2; i++) {
        if (!done[i]) {
            KlTlsResult rc = t[i]->handshake(t[i], KL_INVALID_SOCKET);
            assert(rc != KL_TLS_ERROR);
            done[i] = rc == KL_TLS_OK;
        }
        moved += move_one(t[i], t[1 - i], cap);
    }
    assert(moved || (done[0] && done[1]));
    return !moved;
}

static int memory_handshake(KlTls **t, size_t cap) {
    int done[2] = {0};
    for (int i = 0; i < 2; i++) assert(t[i]->feed_input(t[i], NULL, 0) == 0);
    for (int turn = 1; turn <= 200000; turn++) {
        if (memory_step(t, done, cap)) return turn;
    }
    abort();
}

static double now(void) {
    struct timespec ts;
    assert(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

static KlTls *new_session(KlTlsCtx *ctx, KlAllocator *a, const char *group, int ml) {
    KlTls *t = kl_tls_openssl_create(ctx, a);
    assert(t);
    SSL *s = session(t);
    assert(SSL_set_min_proto_version(s, TLS1_3_VERSION) == 1);
    assert(SSL_set_max_proto_version(s, TLS1_3_VERSION) == 1);
    assert(SSL_set1_groups_list(s, group) == 1);
    assert(SSL_set1_sigalgs_list(s, ml ? "mldsa65" : "ecdsa_secp256r1_sha256") == 1);
    return t;
}

/* Compare one pair with four interleaved pairs. A turn visits each active
 * pair once. This measures the test scheduler only, not backend fairness. */
static void batch(KlTlsCtx **ctx, KlAllocator *a, const char *group, int ml, int n) {
    KlTls *t[4][2];
    int done[4][2] = {{0}}, finish[4] = {0};
    Usage *k = a->ctx;
    size_t k0 = k->peak = k->live;
    size_t p0 = provider.peak = provider.live;
    for (int j = 0; j < n; j++) {
        for (int i = 0; i < 2; i++) {
            t[j][i] = new_session(ctx[i], a, group, ml);
            assert(!t[j][i]->feed_input(t[j][i], NULL, 0));
        }
        assert(!kl_tls_openssl_set_hostname(t[j][0], "server.local"));
    }
    int remaining = n;
    for (int turn = 1; turn <= 2000 && remaining; turn++) {
        for (int j = 0; j < n; j++) {
            if (finish[j]) continue;
            if (memory_step(t[j], done[j], 257)) {
                finish[j] = turn;
                remaining--;
            }
        }
    }
    assert(!remaining);
    for (int j = 0; j < n; j++) {
        check_peer(t[j][0], group, ml, "server.local");
        check_peer(t[j][1], group, ml, "client.local");
    }
    for (int j = 0; j < n; j++)
        for (int i = 0; i < 2; i++) t[j][i]->destroy(t[j][i]);
    assert(k->live == k0);
    printf("{\"batch\":%d,\"status\":\"pass\",\"keel_peak\":%zu,\"openssl_peak\":%zu,"
           "\"finish_turn\":[%d,%d,%d,%d]}\n", n, k->peak - k0, provider.peak - p0,
           finish[0], finish[1], finish[2], finish[3]);
}

/* Fail the server's first input-ring allocation, then dispose both sessions
 * with the rest of the fragmented ClientHello outstanding. */
static void interrupt_handshake(KlTlsCtx **ctx, KlAllocator *a, const char *group, int ml) {
    Usage *k = a->ctx;
    size_t base = k->live;
    KlTls *cli = new_session(ctx[0], a, group, ml);
    KlTls *srv = new_session(ctx[1], a, group, ml);
    assert(!kl_tls_openssl_set_hostname(cli, "server.local"));
    assert(!cli->feed_input(cli, NULL, 0) && !srv->feed_input(srv, NULL, 0));
    assert(cli->handshake(cli, KL_INVALID_SOCKET) == KL_TLS_WANT_READ);
    unsigned char byte;
    assert(cli->drain_output(cli, &byte, 1) == 1);
    k->fail_next = 1;
    assert(srv->feed_input(srv, &byte, 1) < 0 && !k->fail_next);
    KlPeerCert pc;
    assert(srv->peer_cert(srv, &pc) != 0);
    cli->destroy(cli);
    srv->destroy(srv);
    assert(k->live == base);
}

static void trial(KlTlsCtx **ctx, KlAllocator *a, const char *group, int ml,
                  size_t cap, SSL_SESSION **ticket, int resume) {
    Usage *keel = a->ctx;
    size_t k0 = keel->peak = keel->live;
    size_t p0 = provider.peak = provider.live;
    KlTls *t[2];
    int fd[2] = {-1,-1}, snd[2] = {0};
    if (!cap) assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0);
    for (int i = 0; i < 2; i++) {
        t[i] = new_session(ctx[i], a, group, ml);
        if (!cap) {
            assert(nonblock(fd[i]) == 0);
            snd[i] = i ? 2048 : 4096;
            socklen_t len = sizeof(snd[i]);
            assert(!setsockopt(fd[i], SOL_SOCKET, SO_SNDBUF, &snd[i], len));
            assert(!getsockopt(fd[i], SOL_SOCKET, SO_SNDBUF, &snd[i], &len));
        }
    }
    assert(!kl_tls_openssl_set_hostname(t[0], "server.local"));
    if (resume) assert(SSL_set_session(session(t[0]), *ticket));
    writes = partial = 0;
    for (int i = 0; i < 2; i++)
        BIO_set_callback_ex(SSL_get_wbio(session(t[i])), count_writes);
    clock_t cpu = clock();
    double start = now();
    int turns = 0;
    if (cap) turns = memory_handshake(t, cap);
    else assert(!drive_handshake(t[0], fd[0], t[1], fd[1]));
    double us = now() - start;
    double cpu_us = (clock() - cpu) * 1e6 / CLOCKS_PER_SEC;
    uint64_t bytes = 0;
    for (int i = 0; i < 2; i++) bytes += BIO_number_written(SSL_get_wbio(session(t[i])));
    unsigned attempts = writes, short_writes = partial;
    assert(bytes && attempts);
    size_t der = 0;
    if (!resume) {
        der = check_peer(t[1], group, ml, "client.local");
        check_peer(t[0], group, ml, "server.local");
    } else {
        /* Ticket-based authentication has no new CertificateVerify. */
        for (int i = 0; i < 2; i++) {
            SSL *s = session(t[i]);
            const char *name = SSL_get0_group_name(s);
            assert(SSL_session_reused(s) && SSL_version(s) == TLS1_3_VERSION);
            assert(name && !OPENSSL_strcasecmp(name, group));
            assert(SSL_get_verify_result(s) == X509_V_OK);
            KlPeerCert pc = {0};
            assert(!t[i]->peer_cert(t[i], &pc) && pc.verified);
            assert(!strcmp(pc.subject_cn, i ? "client.local" : "server.local"));
        }
    }
    for (int i = 0; i < 2; i++) {
        unsigned char msg = (unsigned char)(42 + i), got = 0;
        assert(t[i]->write(t[i], fd[i], &msg, 1) == 1);
        if (cap) {
            int steps = 0;
            while (move_one(t[i], t[1 - i], cap)) assert(++steps < 1024);
        }
        assert(t[1 - i]->read(t[1 - i], fd[1 - i], &got, 1) == 1 && got == msg);
    }
    if (ticket && !resume) {
        *ticket = SSL_get1_session(session(t[0]));
        assert(*ticket && SSL_SESSION_is_resumable(*ticket));
    }
    for (int i = 1; i >= 0; i--) {
        unsigned char b;
        assert(t[i]->shutdown(t[i], fd[i]) == KL_TLS_OK);
        if (cap) {
            int steps = 0;
            while (move_one(t[i], t[1 - i], cap)) assert(++steps < 1024);
        }
        assert(t[1 - i]->read(t[1 - i], fd[1 - i], &b, 1) == -1 && t[1 - i]->at_eof(t[1 - i]));
    }
    for (int i = 0; i < 2; i++) {
        t[i]->destroy(t[i]);
        if (!cap) assert(!close(fd[i]));
    }
    assert(keel->live == k0);
    printf("{\"resumed\":%d,\"status\":\"pass\",\"bio\":\"%s\",\"fragment\":%zu,\"sndbuf\":[%d,%d],"
           "\"tls\":\"1.3\",\"group\":\"%s\",\"mtls\":\"%s\",\"client_der\":%zu,"
           "\"wire_bytes\":%llu,\"memory_turns\":%d,\"us\":%.1f,\"cpu_us\":%.1f,"
           "\"bio_writes\":%u,\"short_writes\":%u,\"chain_depth\":%d,"
           "\"keel_pair_peak\":%zu,\"openssl_pair_peak\":%zu}\n",
           resume, cap ? "memory" : "socket", cap, snd[0], snd[1], group,
           ml ? "ML-DSA-65" : "P-256", der, (unsigned long long)bytes, turns,
           us, cpu_us, attempts, short_writes, 2 + intermediate, keel->peak - k0, provider.peak - p0);
}

static void append_issuer(PemPair *leaf, const PemPair *issuer) {
    size_t a = strlen(leaf->cert_pem), b = strlen(issuer->cert_pem);
    assert(b < SIZE_MAX - a);
    char *pem = realloc(leaf->cert_pem, a + b + 1);
    assert(pem);
    memcpy(pem + a, issuer->cert_pem, b + 1);
    leaf->cert_pem = pem;
}

/* Local success on the client is insufficient for mutual authentication. */
static void reject_missing_client(KlTlsCtx **ctx, KlAllocator *a, const char *group) {
    KlTls *t[2];
    for (int i = 0; i < 2; i++) {
        t[i] = kl_tls_openssl_create(ctx[i], a);
        assert(t[i] && !t[i]->feed_input(t[i], NULL, 0));
        assert(SSL_set1_groups_list(session(t[i]), group));
        assert(SSL_set_min_proto_version(session(t[i]), TLS1_3_VERSION));
    }
    assert(!kl_tls_openssl_set_hostname(t[0], "server.local"));
    KlTlsResult client = KL_TLS_WANT_WRITE, server = KL_TLS_WANT_READ;
    for (int i = 0; i < 512 && server != KL_TLS_ERROR; i++) {
        if (client != KL_TLS_OK) client = t[0]->handshake(t[0], KL_INVALID_SOCKET);
        assert(client != KL_TLS_ERROR);
        move_one(t[0], t[1], 1024);
        server = t[1]->handshake(t[1], KL_INVALID_SOCKET);
        assert(server != KL_TLS_OK);
        if (server != KL_TLS_ERROR) move_one(t[1], t[0], 1024);
    }
    assert(client == KL_TLS_OK && server == KL_TLS_ERROR);
    assert(ERR_GET_REASON(ERR_peek_last_error()) == SSL_R_PEER_DID_NOT_RETURN_A_CERTIFICATE);
    ERR_clear_error();
    for (int i = 0; i < 2; i++) t[i]->destroy(t[i]);
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--version")) {
        puts(OpenSSL_version(OPENSSL_VERSION));
        puts(OpenSSL_version(OPENSSL_CFLAGS));
        puts(__VERSION__);
        return 0;
    }
    assert(argc == 3 || argc == 4);
    intermediate = argc == 4;
    const char *group = argv[1];
    int ml = !strcmp(argv[2], "ML-DSA-65");
    assert(ml || !strcmp(argv[2], "P-256"));
    assert(CRYPTO_set_mem_functions(oss_take, oss_resize, oss_drop));
    alarm(60);
    test_final_flight();
    SSL_CTX *probe = SSL_CTX_new(TLS_method());
    assert(probe);
    const char *reason = NULL;
    if (!SSL_CTX_set1_groups_list(probe, group)) reason = "group unavailable";
    else if (ml && !SSL_CTX_set1_sigalgs_list(probe, "mldsa65"))
        reason = "TLS mldsa65 signature scheme unavailable";
    SSL_CTX_free(probe);
    if (reason) {
        printf("{\"status\":\"skip\",\"reason\":\"%s\"}\n", reason);
        return 77;
    }
    Usage usage = {0};
    KlAllocator a = {take, resize, drop, &usage};
    PemPair ca, server, client;
    EVP_PKEY *key;
    X509 *crt;
    make_pair(ml, "Keel Test CA", 1, NULL, NULL, &ca, &key, &crt);
    PemPair issuer = {0};
    if (intermediate) {
        EVP_PKEY *root = key;
        X509 *root_crt = crt;
        make_pair(ml, "Issuing CA", 1, root, root_crt, &issuer, &key, &crt);
        EVP_PKEY_free(root);
        X509_free(root_crt);
    }
    make_pair(ml, "server.local", 0, key, crt, &server, NULL, NULL);
    make_pair(ml, "client.local", 0, key, crt, &client, NULL, NULL);
    EVP_PKEY_free(key);
    X509_free(crt);
    if (intermediate) {
        append_issuer(&server, &issuer);
        append_issuer(&client, &issuer);
        pem_pair_free(&issuer);
    }
#define PEM_ARG(x) (const unsigned char *)(x), strlen(x)
    KlTlsCtx *ctx[2];
    ctx[0] = kl_tls_openssl_client_ctx_create_from_buf(PEM_ARG(ca.cert_pem), &a);
    ctx[1] = kl_tls_openssl_ctx_create_from_buf(PEM_ARG(server.cert_pem), PEM_ARG(server.key_pem),
                                               PEM_ARG(ca.cert_pem), KL_MTLS_REQUIRED, &a);
    assert(ctx[0] && ctx[1]);
    reject_missing_client(ctx, &a, group);
    assert(!kl_tls_openssl_client_ctx_set_cert(ctx[0], PEM_ARG(client.cert_pem), PEM_ARG(client.key_pem)));
#undef PEM_ARG
    const char *alpn[] = {"h2", "http/1.1", NULL};
    for (int i = 0; i < 2; i++) assert(!kl_tls_openssl_ctx_set_alpn(ctx[i], alpn));
    const size_t caps[] = {0, 257, 1, 7, 31, 127, 512, 1024, 4096, 16384, 0};
    SSL_SESSION *ticket = NULL;
    for (size_t i = 0; i < sizeof(caps)/sizeof(caps[0]); i++)
        trial(ctx, &a, group, ml, caps[i], i == 1 ? &ticket : NULL, 0);
    trial(ctx, &a, group, ml, 257, &ticket, 1);
    SSL_SESSION_free(ticket);
    interrupt_handshake(ctx, &a, group, ml);
    batch(ctx, &a, group, ml, 1);
    batch(ctx, &a, group, ml, 4);
    for (int i = 0; i < 2; i++) kl_tls_openssl_ctx_destroy(ctx[i]);
    pem_pair_free(&ca);
    pem_pair_free(&server);
    pem_pair_free(&client);
    assert(!usage.live);
    return 0;
}
