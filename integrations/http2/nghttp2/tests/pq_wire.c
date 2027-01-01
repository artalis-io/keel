/* POSIX loopback. Inspect the adapter's SSL_CTX only in this test translation unit.
 * SPDX-License-Identifier: MIT */
#include <keel/keel.h>
#include <keel/websocket_server.h>
#include <keel/websocket_client.h>
#include "keel_http2_nghttp2.h"
#include "../../../tls/openssl/tls_openssl.c"
#include <arpa/inet.h>
#include <pthread.h>
#include <stdatomic.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "pq-wire failed at line %d: %s\n", __LINE__, #expr); \
    ERR_print_errors_fp(stderr); exit(1); } } while (0)

static const char *auth;
static atomic_int sessions[2][2];  /* client/server, HTTP/1.1 or h2 */
static char payload[128 * 1024 + 17];
static int server_result;
static int handlers[2]; /* server thread only, read after join */

static void handshake(const SSL *ssl, int where, int ret) {
    (void)ret;
    if (!(where & SSL_CB_HANDSHAKE_DONE)) return;
    CHECK(SSL_version(ssl) == TLS1_3_VERSION);
    const char *group = SSL_get0_group_name((SSL *)ssl);
    CHECK(group && strcmp(group, "X25519MLKEM768") == 0);
    CHECK(SSL_get_verify_result(ssl) == X509_V_OK);
    X509 *leaf = SSL_get0_peer_certificate(ssl);
    CHECK(leaf && EVP_PKEY_is_a(X509_get0_pubkey(leaf), auth));
    const unsigned char *proto = NULL;
    unsigned len = 0;
    SSL_get0_alpn_selected(ssl, &proto, &len);
    int h2 = len == 2 && memcmp(proto, "h2", 2) == 0;
    CHECK(h2 || (len == 8 && memcmp(proto, "http/1.1", 8) == 0));
    atomic_fetch_add(&sessions[SSL_is_server(ssl) != 0][h2], 1);
}

static void configure(KlTlsCtx *ctx) {
    CHECK(ctx);
    SSL_CTX *sc = ((KlOpensslCtx *)ctx)->ssl_ctx;
    CHECK(SSL_CTX_set_min_proto_version(sc, TLS1_3_VERSION) == 1);
    CHECK(SSL_CTX_set_max_proto_version(sc, TLS1_3_VERSION) == 1);
    CHECK(SSL_CTX_set1_groups_list(sc, "X25519MLKEM768") == 1);
    SSL_CTX_set_info_callback(sc, handshake);
}

static void handle(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    if (req->version_major == 1) {
        KlPeerCert peer;
        CHECK(req->version_minor == 1);
        CHECK(kl_http_request_peer_cert(req, &peer) == 0 && peer.verified);
        CHECK(strcmp(peer.subject_cn, "wire-client") == 0);
        CHECK(strcmp(peer.issuer_cn, "wire-ca") == 0);
        KlHttpBufReader *body = (KlHttpBufReader *)req->body_reader;
        CHECK(body && body->len == sizeof(payload) && body->data);
        CHECK(memcmp(body->data, payload, sizeof(payload)) == 0);
        handlers[0]++;
    } else {
        CHECK(req->version_major == 2);
        handlers[1]++;
    }
    kl_http_response_status(res, 200);
    kl_http_response_body_borrow(res, payload, sizeof(payload));
}

static void *serve(void *server) {
    server_result = kl_http_server_run(server);
    return NULL;
}

static void http1(KlAllocator *alloc, KlTlsConfig *tls, const char *url) {
    const char *protocols[] = {"http/1.1", NULL};
    CHECK(kl_tls_openssl_ctx_set_alpn(tls->ctx, protocols) == 0);
    KlHttpClientPool pool;
    CHECK(kl_http_client_pool_init(&pool, NULL, alloc, NULL) == 0);
    KlHttpClientConfig cfg = {.tls = tls, .timeout_ms = 5000};
    for (int i = 0; i < 2; i++) {
        KlHttpClientResponse r = {0};
        CHECK(kl_http_client_request_pooled(&pool, alloc, &cfg, "POST", url, NULL, 0,
                                            payload, sizeof(payload), &r) == 0);
        CHECK(r.status == 200 && r.body_len == sizeof(payload) && r.body);
        CHECK(memcmp(r.body, payload, sizeof(payload)) == 0);
        kl_http_client_response_free(&r);
        CHECK(kl_http_client_pool_idle_count(&pool) == 1);
    }
    kl_http_client_pool_free(&pool);
}

static void echo(KlWsServerConn *ws, const char *data, size_t len, int binary, void *ud) {
    (void)ud;
    CHECK(binary && len == sizeof(payload) && memcmp(data, payload, len) == 0);
    CHECK(kl_ws_server_enable_drain(ws, sizeof(payload) + 14) == 0);
    CHECK(kl_ws_server_send_binary(ws, data, len) == 0);
}

static void opened(KlWsClientConn *ws, void *ud) {
    (void)ud;
    CHECK(kl_ws_client_send_binary(ws, payload, sizeof(payload)) == 0);
}

static void echoed(KlWsClientConn *ws, const char *data, size_t len, int binary, void *ud) {
    int *received = ud;
    CHECK(!*received && binary && len == sizeof(payload) && memcmp(data, payload, len) == 0);
    *received = 1;
    kl_ws_client_close(ws, KL_WS_NORMAL_CLOSE, NULL, 0);
}

static void ws_error(KlWsClientConn *ws, const char *msg, void *ud) {
    (void)ws; (void)ud;
    fprintf(stderr, "pq-wire wss failure: %s\n", msg);
    exit(1);
}

static void wss(KlAllocator *alloc, KlTlsConfig *tls, unsigned port) {
    const char *protocols[] = {"http/1.1", NULL};
    CHECK(kl_tls_openssl_ctx_set_alpn(tls->ctx, protocols) == 0);
    KlEventCtx ev;
    CHECK(kl_event_ctx_init(&ev, alloc) == 0);
    char url[64];
    int n = snprintf(url, sizeof(url), "wss://127.0.0.1:%u/ws", port);
    CHECK(n > 0 && (size_t)n < sizeof(url));
    KlWsClientCallbacks callbacks = {.on_open = opened, .on_message = echoed, .on_error = ws_error};
    KlWsClientConfig cfg = {.tls = tls, .timeout_ms = 5000};
    int received = 0;
    KlWsClientConn *ws = kl_ws_client_connect(&ev, alloc, &cfg, url, &callbacks, &received);
    CHECK(ws);
    for (int i = 0; i < 1000 && !received; i++) CHECK(kl_event_ctx_run(&ev, 16, 10) >= 0);
    CHECK(received);
    kl_ws_client_free(ws);
    kl_event_ctx_free(&ev);
}

typedef struct { int32_t id; int done; } Stream;
static void response(KlHttp2ClientConn *c, int32_t sid, const KlHttp2ClientResponse *r, void *ud) {
    (void)c;
    Stream *s = ud;
    CHECK(!s->done && sid == s->id);
    CHECK(r->status == 200 && r->body_len == sizeof(payload) && r->body);
    CHECK(memcmp(r->body, payload, sizeof(payload)) == 0);
    s->done = 1;
}
static void h2_error(KlHttp2ClientConn *c, const char *msg, void *ud) {
    (void)c; (void)ud;
    fprintf(stderr, "pq-wire h2 failure: %s\n", msg);
    exit(1);
}

static void http2(KlAllocator *alloc, KlTlsConfig *tls, const char *url) {
    const char *protocols[] = {"h2", NULL};
    CHECK(kl_tls_openssl_ctx_set_alpn(tls->ctx, protocols) == 0);
    KlEventCtx ev;
    CHECK(kl_event_ctx_init(&ev, alloc) == 0);
    KlHttp2ClientConfig cfg = {.tls = tls, .session = kl_http2_nghttp2_client_session};
    KlHttp2ClientConn *c = kl_http2_client_connect(&ev, alloc, &cfg, url, h2_error, NULL);
    CHECK(c);
    Stream a = {0}, b = {0};
    /* Submit both streams together as soon as the session accepts a request.
     * Each unsuccessful submission yields to the real event driver. */
    for (int i = 0; i < 1000 && !(a.done && b.done); i++) {
        CHECK(kl_event_ctx_run(&ev, 16, 10) >= 0);
        if (a.id <= 0) {
            a.id = kl_http2_client_request(c, "GET", "/", NULL, 0, NULL, 0, response, &a);
            if (a.id > 0) {
                b.id = kl_http2_client_request(c, "GET", "/", NULL, 0, NULL, 0, response, &b);
                CHECK(b.id > 0 && b.id != a.id);
            }
        }
    }
    CHECK(a.done && b.done);
    kl_http2_client_free(c);
    kl_event_ctx_free(&ev);
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    alarm(30); /* hard bound also covers startup, shutdown and thread join */
    auth = argv[1];
    for (size_t i = 0; i < sizeof(payload); i++) payload[i] = (char)(i % 127);
    KlAllocator alloc = kl_allocator_default();
    KlTlsCtx *srv = kl_tls_openssl_ctx_create("server.pem", "server.key", "ca.pem",
                                             KL_MTLS_REQUIRED, &alloc);
    KlTlsCtx *cli = kl_tls_openssl_client_ctx_create("ca.pem", &alloc);
    configure(srv);
    configure(cli);
    size_t clen, klen;
    unsigned char *cert = read_file("client.pem", &clen, &alloc);
    unsigned char *key = read_file("client.key", &klen, &alloc);
    CHECK(cert && key);
    int rc = kl_tls_openssl_client_ctx_set_cert(cli, cert, clen, key, klen);
    kl_secure_zero(key, klen);
    kl_free(&alloc, key, klen + 1);
    kl_free(&alloc, cert, clen + 1);
    CHECK(rc == 0);

    const char *protocols[] = {"h2", "http/1.1", NULL};
    CHECK(kl_tls_openssl_ctx_set_alpn(srv, protocols) == 0);
    KlTlsConfig stls = {.ctx = srv, .factory = kl_tls_openssl_create,
                         .ctx_destroy = kl_tls_openssl_ctx_destroy};
    KlTlsConfig ctls = {.ctx = cli, .factory = kl_tls_openssl_create};
    KlHttp2ServerConfig h2 = {.factory = kl_http2_nghttp2_server_session};

    /* Adopt a bound socket to avoid a race for a free port or a startup sleep. */
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd > 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(addr);
    if (bind(fd, (struct sockaddr *)&addr, len) < 0) {
        perror("pq-wire bind 127.0.0.1");
        close(fd);
        kl_tls_openssl_ctx_destroy(cli);
        kl_tls_openssl_ctx_destroy(srv);
        return 1;
    }
    CHECK(listen(fd, 8) == 0 && getsockname(fd, (struct sockaddr *)&addr, &len) == 0);
    char url[64];
    int n = snprintf(url, sizeof(url), "https://127.0.0.1:%u/", (unsigned)ntohs(addr.sin_port));
    CHECK(n > 0 && (size_t)n < sizeof(url));
    KlHttpServerConfig cfg = {.listen_fd = fd, .tls = &stls, .h2 = &h2, .max_connections = 8};
    KlHttpServer server;
    CHECK(kl_http_server_init(&server, &cfg) == 0);
    CHECK(kl_http_server_route(&server, "POST", "/", handle, NULL, kl_http_body_reader_buffer) == 0);
    CHECK(kl_http_server_route(&server, "GET", "/", handle, NULL, NULL) == 0);
    KlWsServerConfig ws;
    kl_ws_server_config_init(&ws);
    ws.max_frame_size = sizeof(payload);
    ws.callbacks.on_message = echo;
    CHECK(kl_http_server_ws_upgrade(&server, "/ws", &ws) == 0);
    pthread_t tid;
    CHECK(pthread_create(&tid, NULL, serve, &server) == 0);
    http1(&alloc, &ctls, url);
    CHECK(atomic_load(&sessions[0][0]) == 1 && atomic_load(&sessions[1][0]) == 1);
    wss(&alloc, &ctls, ntohs(addr.sin_port));
    http2(&alloc, &ctls, url);
    kl_http_server_stop(&server);
    CHECK(pthread_join(tid, NULL) == 0 && server_result == 0);
    kl_http_server_free(&server);
    kl_tls_openssl_ctx_destroy(cli);
    for (int i = 0; i < 2; i++) {
        CHECK(handlers[i] == 2);
        int expected = i ? 1 : 2;  /* h2 or HTTP/1.1 plus its separate WSS connection */
        CHECK(atomic_load(&sessions[0][i]) == expected && atomic_load(&sessions[1][i]) == expected);
    }
    printf("{\"suite\":\"pq-wire\",\"status\":\"pass\",\"tls\":\"1.3\","
           "\"group\":\"X25519MLKEM768\",\"mtls\":\"%s\",\"http1_requests\":2,"
           "\"h2_streams\":2,\"wss_echoes\":1,\"body_bytes\":%zu}\n", auth, sizeof(payload));
    return 0;
}
