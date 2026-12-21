#include "utest.h"
#include <keel/keel.h>
#include <errno.h>
#include "platform_thread.h"   /* Keel PAL threads: portable to MSVC */
#include <stdio.h>
#include <string.h>
#include "net_compat.h"
#include "mock_tls.h"   /* identity TLS: a handshake that reads the bytes after a PROXY header */
#if !defined(_WIN32)
#include <sys/resource.h>
#endif

static char     g_ip[INET6_ADDRSTRLEN];
static uint16_t g_port;
static int      g_rc = -2;

static void handle(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    g_ip[0] = '\0';
    g_port = 0;
    g_rc = kl_http_request_peer_addr(req, g_ip, sizeof(g_ip), &g_port);
    kl_http_response_json(res, 200, "{\"ok\":true}", 11);
}

static void srv_thread(void *a) { kl_http_server_run((KlHttpServer *)a); return; }

static void drain_response(int fd) {
    char buf[512];
    while (kl_test_poll1(fd, 0, 2000) > 0) {
        long n = kl_test_sockread(fd, buf, sizeof(buf));
        if (n <= 0) break;
    }
}

UTEST(peer_addr, tcp_ipv4) {
    KlHttpServer srv;
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4 };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/x", handle, NULL, NULL);

    KlPlatThread t;
    ASSERT_EQ(0, kl_internal_plat_thread_create(&t, srv_thread, &srv));
    for (int i = 0; i < 200 && kl_http_server_bound_port(&srv) == 0; i++) kl_test_sleep_ms(10);
    ASSERT_TRUE(kl_http_server_bound_port(&srv) > 0);

    int fd = (int)socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_TRUE(fd >= 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)kl_http_server_bound_port(&srv));
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    ASSERT_EQ(0, connect(fd, (struct sockaddr *)&a, sizeof(a)));

    const char *req = "GET /x HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    ASSERT_EQ((long)strlen(req), kl_test_sockwrite(fd, req, strlen(req)));
    drain_response(fd);
    kl_test_closesock(fd);

    kl_http_server_stop(&srv);
    kl_internal_plat_thread_join(&t);
    kl_http_server_free(&srv);

    ASSERT_EQ(0, g_rc);
    ASSERT_STREQ(g_ip, "127.0.0.1");
    ASSERT_TRUE(g_port > 0);   /* ephemeral client port */
}

UTEST(peer_addr, tcp_ipv6) {
    KlHttpServer srv;
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "::1", .max_connections = 4 };
    if (kl_http_server_init(&srv, &cfg) != 0)
        UTEST_SKIP("IPv6 unavailable");

    kl_http_server_route(&srv, "GET", "/x", handle, NULL, NULL);
    KlPlatThread t;
    ASSERT_EQ(0, kl_internal_plat_thread_create(&t, srv_thread, &srv));
    for (int i = 0; i < 200 && kl_http_server_bound_port(&srv) == 0; i++) kl_test_sleep_ms(10);
    if (kl_http_server_bound_port(&srv) <= 0) {
        kl_http_server_stop(&srv); kl_internal_plat_thread_join(&t); kl_http_server_free(&srv);
        UTEST_SKIP("IPv6 bind failed");
    }

    int fd = (int)socket(AF_INET6, SOCK_STREAM, 0);
    struct sockaddr_in6 a6;
    memset(&a6, 0, sizeof(a6));
    a6.sin6_family = AF_INET6;
    a6.sin6_port = htons((uint16_t)kl_http_server_bound_port(&srv));
    inet_pton(AF_INET6, "::1", &a6.sin6_addr);
    int crc = (fd >= 0) ? connect(fd, (struct sockaddr *)&a6, sizeof(a6)) : -1;
    if (crc == 0) {
        const char *req = "GET /x HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        kl_test_sockwrite(fd, req, strlen(req));
        drain_response(fd);
    }
    if (fd >= 0) kl_test_closesock(fd);

    kl_http_server_stop(&srv);
    kl_internal_plat_thread_join(&t);
    kl_http_server_free(&srv);

    if (crc != 0)
        UTEST_SKIP("IPv6 connect failed");
    ASSERT_EQ(0, g_rc);
    ASSERT_STREQ(g_ip, "::1");
}

/* ── PROXY protocol integration ──────────────────────────────────────── */

static int connect_local(int port) {
    int fd = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) { kl_test_closesock(fd); return -1; }
    return fd;
}

UTEST(peer_addr, proxy_v1_trusted) {
    g_rc = -2; g_ip[0] = '\0'; g_port = 0;
    KlHttpServer srv;
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4,
                     .proxy_trusted_cidrs = "127.0.0.1/32" };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/x", handle, NULL, NULL);
    KlPlatThread t;
    ASSERT_EQ(0, kl_internal_plat_thread_create(&t, srv_thread, &srv));
    for (int i = 0; i < 200 && kl_http_server_bound_port(&srv) == 0; i++) kl_test_sleep_ms(10);
    ASSERT_TRUE(kl_http_server_bound_port(&srv) > 0);

    int fd = connect_local(kl_http_server_bound_port(&srv));
    ASSERT_TRUE(fd >= 0);
    const char *msg =
        "PROXY TCP4 203.0.113.7 10.0.0.1 5000 443\r\n"
        "GET /x HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    ASSERT_EQ((long)strlen(msg), kl_test_sockwrite(fd, msg, strlen(msg)));
    drain_response(fd);
    kl_test_closesock(fd);

    kl_http_server_stop(&srv); kl_internal_plat_thread_join(&t); kl_http_server_free(&srv);
    ASSERT_EQ(0, g_rc);
    ASSERT_STREQ("203.0.113.7", g_ip);   /* header address, not 127.0.0.1 */
    ASSERT_EQ(5000, g_port);
}

UTEST(peer_addr, proxy_v2_trusted) {
    g_rc = -2; g_ip[0] = '\0'; g_port = 0;
    KlHttpServer srv;
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4,
                     .proxy_trusted_cidrs = "127.0.0.0/8" };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/x", handle, NULL, NULL);
    KlPlatThread t;
    ASSERT_EQ(0, kl_internal_plat_thread_create(&t, srv_thread, &srv));
    for (int i = 0; i < 200 && kl_http_server_bound_port(&srv) == 0; i++) kl_test_sleep_ms(10);
    ASSERT_TRUE(kl_http_server_bound_port(&srv) > 0);

    int fd = connect_local(kl_http_server_bound_port(&srv));
    ASSERT_TRUE(fd >= 0);
    uint8_t hdr[28];
    static const uint8_t sig[12] = {0x0D,0x0A,0x0D,0x0A,0x00,0x0D,0x0A,0x51,0x55,0x49,0x54,0x0A};
    memcpy(hdr, sig, 12);
    hdr[12] = 0x21;              /* v2 | PROXY */
    hdr[13] = 0x11;             /* AF_INET | STREAM */
    hdr[14] = 0x00; hdr[15] = 0x0C;
    struct in_addr s, d; memset(&d, 0, sizeof(d));
    inet_pton(AF_INET, "198.51.100.9", &s);
    memcpy(hdr + 16, &s, 4); memcpy(hdr + 20, &d, 4);
    uint16_t sp = htons(40000), dp = htons(443);
    memcpy(hdr + 24, &sp, 2); memcpy(hdr + 26, &dp, 2);
    ASSERT_EQ((long)28, kl_test_sockwrite(fd, hdr, 28));
    const char *req = "GET /x HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    ASSERT_EQ((long)strlen(req), kl_test_sockwrite(fd, req, strlen(req)));
    drain_response(fd);
    kl_test_closesock(fd);

    kl_http_server_stop(&srv); kl_internal_plat_thread_join(&t); kl_http_server_free(&srv);
    ASSERT_EQ(0, g_rc);
    ASSERT_STREQ("198.51.100.9", g_ip);
    ASSERT_EQ(40000, g_port);
}

UTEST(peer_addr, proxy_trusted_no_header) {
    /* Trusted source, but a direct request (no PROXY header) → socket addr. */
    g_rc = -2; g_ip[0] = '\0'; g_port = 0;
    KlHttpServer srv;
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4,
                     .proxy_trusted_cidrs = "127.0.0.1/32" };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/x", handle, NULL, NULL);
    KlPlatThread t;
    ASSERT_EQ(0, kl_internal_plat_thread_create(&t, srv_thread, &srv));
    for (int i = 0; i < 200 && kl_http_server_bound_port(&srv) == 0; i++) kl_test_sleep_ms(10);
    ASSERT_TRUE(kl_http_server_bound_port(&srv) > 0);

    int fd = connect_local(kl_http_server_bound_port(&srv));
    ASSERT_TRUE(fd >= 0);
    const char *req = "GET /x HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    ASSERT_EQ((long)strlen(req), kl_test_sockwrite(fd, req, strlen(req)));
    drain_response(fd);
    kl_test_closesock(fd);

    kl_http_server_stop(&srv); kl_internal_plat_thread_join(&t); kl_http_server_free(&srv);
    ASSERT_EQ(0, g_rc);
    ASSERT_STREQ("127.0.0.1", g_ip);
}

/* ── PROXY header delivered in pieces ────────────────────────────────── */

/* Process CPU time (user + system) in ms. */
static double process_cpu_ms(void) {
#if defined(_WIN32)
    FILETIME c, e, k, u;
    if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) return 0;
    ULARGE_INTEGER kk, uu;
    kk.LowPart = k.dwLowDateTime; kk.HighPart = k.dwHighDateTime;
    uu.LowPart = u.dwLowDateTime; uu.HighPart = u.dwHighDateTime;
    return (double)(kk.QuadPart + uu.QuadPart) / 10000.0;
#else
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) != 0) return 0;
    return (double)ru.ru_utime.tv_sec * 1000.0 + (double)ru.ru_utime.tv_usec / 1000.0 +
           (double)ru.ru_stime.tv_sec * 1000.0 + (double)ru.ru_stime.tv_usec / 1000.0;
#endif
}

static int proxy_server_start(KlHttpServer *srv, KlPlatThread *t, KlHttpServerConfig *cfg) {
    if (kl_http_server_init(srv, cfg) != 0) return -1;
    kl_http_server_route(srv, "GET", "/x", handle, NULL, NULL);
    kl_http_server_route(srv, "PROPFIND", "/x", handle, NULL, NULL);
    if (kl_internal_plat_thread_create(t, srv_thread, srv) != 0) return -1;
    for (int i = 0; i < 200 && kl_http_server_bound_port(srv) == 0; i++) kl_test_sleep_ms(10);
    return kl_http_server_bound_port(srv) > 0 ? 0 : -1;
}

static void proxy_server_stop(KlHttpServer *srv, KlPlatThread *t) {
    kl_http_server_stop(srv);
    kl_internal_plat_thread_join(t);
    kl_http_server_free(srv);
}

/* Write each piece with a pause between them (so the server sees each one on its own), then
 * read the response. Returns 1 when it was a 200. */
static int send_pieces_read_200(int fd, const char *const *pieces, const size_t *lens, int n) {
    for (int i = 0; i < n; i++) {
        if (i > 0) kl_test_sleep_ms(60);
        if (kl_test_sockwrite(fd, pieces[i], lens[i]) != (long)lens[i]) return 0;
    }
    char buf[1024];
    size_t got = 0;
    while (got < sizeof(buf) - 1 && kl_test_poll1(fd, 0, 3000) > 0) {
        long r = kl_test_sockread(fd, buf + got, sizeof(buf) - 1 - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    buf[got] = '\0';
    return strstr(buf, " 200 ") != NULL;
}

/* A trusted peer sends part of a PROXY header and stalls. The bytes it sent are taken off the
 * socket as they arrive, so the readiness loop is not woken again for them (it used to peek them,
 * leaving the socket readable, and spun at full CPU until the deadline); the header deadline then
 * closes the connection without a response. */
static void proxy_partial_stall_case(int *utest_result, const char *part, size_t part_len) {
    KlHttpServer srv;
    KlPlatThread t;
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4,
                               .proxy_trusted_cidrs = "127.0.0.1/32",
                               .header_timeout_ms = 1000, .read_timeout_ms = 10000 };
    ASSERT_EQ(0, proxy_server_start(&srv, &t, &cfg));
    int fd = connect_local(kl_http_server_bound_port(&srv));
    ASSERT_TRUE(fd >= 0);
    ASSERT_EQ((long)part_len, kl_test_sockwrite(fd, part, part_len));

    double cpu0 = process_cpu_ms();
    uint64_t t0 = kl_monotonic_ms();
    long r = 1;
    char buf[64];
    while (kl_monotonic_ms() - t0 < 5000) {
        if (kl_test_poll1(fd, 0, 100) <= 0) continue;
        r = kl_test_sockread(fd, buf, sizeof(buf));
        break;
    }
    uint64_t waited = kl_monotonic_ms() - t0;
    double cpu = process_cpu_ms() - cpu0;
    kl_test_closesock(fd);
    proxy_server_stop(&srv, &t);

    EXPECT_TRUE(r <= 0);                 /* closed, no response bytes */
    EXPECT_TRUE(waited >= 800);          /* held until the header deadline ... */
    EXPECT_TRUE(waited < 4000);          /* ... and closed by it */
    EXPECT_LT(cpu, 300.0);               /* a spinning loop burns about `waited` ms */
}

UTEST(peer_addr, proxy_partial_v1_stall_does_not_spin) {
    static const char part[] = "PROXY TCP4 1.2";
    proxy_partial_stall_case(utest_result, part, sizeof(part) - 1);
}

UTEST(peer_addr, proxy_one_byte_stall_does_not_spin) {
    proxy_partial_stall_case(utest_result, "P", 1);
}

UTEST(peer_addr, proxy_partial_v2_stall_does_not_spin) {
    static const char part[] = { 0x0D, 0x0A, 0x0D, 0x0A, 0x00, 0x0D, 0x0A, 0x51, 0x55, 0x49 };
    proxy_partial_stall_case(utest_result, part, sizeof(part));
}

static const char kReqClose[] = "GET /x HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";

UTEST(peer_addr, proxy_v1_split_across_writes) {
    g_rc = -2; g_ip[0] = '\0'; g_port = 0;
    KlHttpServer srv;
    KlPlatThread t;
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4,
                               .proxy_trusted_cidrs = "127.0.0.1/32" };
    ASSERT_EQ(0, proxy_server_start(&srv, &t, &cfg));
    int fd = connect_local(kl_http_server_bound_port(&srv));
    ASSERT_TRUE(fd >= 0);
    const char *pieces[] = { "PROXY TCP4 203.0.1", "13.7 10.0.0.1 5000 443\r", "\n", kReqClose };
    size_t lens[4];
    for (int i = 0; i < 4; i++) lens[i] = strlen(pieces[i]);
    int ok = send_pieces_read_200(fd, pieces, lens, 4);
    kl_test_closesock(fd);
    proxy_server_stop(&srv, &t);
    ASSERT_TRUE(ok);
    ASSERT_EQ(0, g_rc);
    ASSERT_STREQ("203.0.113.7", g_ip);
    ASSERT_EQ(5000, g_port);
}

/* The second piece ends the header and carries the request with it, in one write. */
UTEST(peer_addr, proxy_v1_split_header_end_with_request) {
    g_rc = -2; g_ip[0] = '\0'; g_port = 0;
    KlHttpServer srv;
    KlPlatThread t;
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4,
                               .proxy_trusted_cidrs = "127.0.0.1/32" };
    ASSERT_EQ(0, proxy_server_start(&srv, &t, &cfg));
    int fd = connect_local(kl_http_server_bound_port(&srv));
    ASSERT_TRUE(fd >= 0);
    char tail[256];
    snprintf(tail, sizeof(tail), "13.7 10.0.0.1 5001 443\r\n%s", kReqClose);
    const char *pieces[] = { "PROXY TCP4 203.0.1", tail };
    size_t lens[2] = { strlen(pieces[0]), strlen(pieces[1]) };
    int ok = send_pieces_read_200(fd, pieces, lens, 2);
    kl_test_closesock(fd);
    proxy_server_stop(&srv, &t);
    ASSERT_TRUE(ok);
    ASSERT_EQ(0, g_rc);
    ASSERT_STREQ("203.0.113.7", g_ip);
    ASSERT_EQ(5001, g_port);
}

static size_t build_v2_header(uint8_t hdr[28], const char *src_ip, uint16_t src_port) {
    static const uint8_t sig[12] = {0x0D,0x0A,0x0D,0x0A,0x00,0x0D,0x0A,0x51,0x55,0x49,0x54,0x0A};
    memcpy(hdr, sig, 12);
    hdr[12] = 0x21;              /* v2 | PROXY */
    hdr[13] = 0x11;              /* AF_INET | STREAM */
    hdr[14] = 0x00; hdr[15] = 0x0C;
    struct in_addr s, d;
    memset(&d, 0, sizeof(d));
    inet_pton(AF_INET, src_ip, &s);
    memcpy(hdr + 16, &s, 4); memcpy(hdr + 20, &d, 4);
    uint16_t sp = htons(src_port), dp = htons(443);
    memcpy(hdr + 24, &sp, 2); memcpy(hdr + 26, &dp, 2);
    return 28;
}

UTEST(peer_addr, proxy_v2_split_across_writes) {
    g_rc = -2; g_ip[0] = '\0'; g_port = 0;
    KlHttpServer srv;
    KlPlatThread t;
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4,
                               .proxy_trusted_cidrs = "127.0.0.0/8" };
    ASSERT_EQ(0, proxy_server_start(&srv, &t, &cfg));
    int fd = connect_local(kl_http_server_bound_port(&srv));
    ASSERT_TRUE(fd >= 0);
    uint8_t hdr[28];
    build_v2_header(hdr, "198.51.100.9", 40000);
    /* Inside the signature, inside the fixed part, then the address block and the request. */
    char last[256];
    memcpy(last, hdr + 20, 8);
    memcpy(last + 8, kReqClose, sizeof(kReqClose) - 1);
    const char *pieces[] = { (const char *)hdr, (const char *)hdr + 5, last };
    size_t lens[3] = { 5, 15, 8 + sizeof(kReqClose) - 1 };
    int ok = send_pieces_read_200(fd, pieces, lens, 3);
    kl_test_closesock(fd);
    proxy_server_stop(&srv, &t);
    ASSERT_TRUE(ok);
    ASSERT_EQ(0, g_rc);
    ASSERT_STREQ("198.51.100.9", g_ip);
    ASSERT_EQ(40000, g_port);
}

/* A trusted peer that sends no PROXY header but whose request starts like one ("PRO" of
 * "PROPFIND"): the bytes received while it could still have been a header are the start of the
 * request, and it is served with the socket address. */
UTEST(peer_addr, proxy_signature_prefix_then_request) {
    g_rc = -2; g_ip[0] = '\0'; g_port = 0;
    KlHttpServer srv;
    KlPlatThread t;
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4,
                               .proxy_trusted_cidrs = "127.0.0.1/32" };
    ASSERT_EQ(0, proxy_server_start(&srv, &t, &cfg));
    int fd = connect_local(kl_http_server_bound_port(&srv));
    ASSERT_TRUE(fd >= 0);
    const char *pieces[] = { "PRO", "PFIND /x HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n" };
    size_t lens[2] = { strlen(pieces[0]), strlen(pieces[1]) };
    int ok = send_pieces_read_200(fd, pieces, lens, 2);
    kl_test_closesock(fd);
    proxy_server_stop(&srv, &t);
    ASSERT_TRUE(ok);
    ASSERT_EQ(0, g_rc);
    ASSERT_STREQ("127.0.0.1", g_ip);
}

/* PROXY before TLS: the bytes after the header are the handshake's. The identity mock's handshake
 * reads 4 bytes from the peer (mock_tls_handshake_bytes), so the request is served only if every
 * byte after the header reached the TLS layer, in order, whether it came with the header's last
 * piece or after it. */
static void proxy_then_tls_case(int *utest_result, int handshake_with_header_end) {
    g_rc = -2; g_ip[0] = '\0'; g_port = 0;
    mock_tls_handshake_bytes = 4;
    KlTlsConfig tls = { .ctx = NULL, .factory = mock_tls_create, .ctx_destroy = NULL };
    KlHttpServer srv;
    KlPlatThread t;
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4,
                               .proxy_trusted_cidrs = "127.0.0.1/32", .tls = &tls };
    ASSERT_EQ(0, proxy_server_start(&srv, &t, &cfg));
    int fd = connect_local(kl_http_server_bound_port(&srv));
    ASSERT_TRUE(fd >= 0);
    char tail[256];
    snprintf(tail, sizeof(tail), "13.7 10.0.0.1 5002 443\r\n%s", handshake_with_header_end ? "HSHS" : "");
    char req[256];
    snprintf(req, sizeof(req), "%s%s", handshake_with_header_end ? "" : "HSHS", kReqClose);
    const char *pieces[] = { "PROXY TCP4 203.0.1", tail, req };
    size_t lens[3] = { strlen(pieces[0]), strlen(pieces[1]), strlen(pieces[2]) };
    int ok = send_pieces_read_200(fd, pieces, lens, 3);
    kl_test_closesock(fd);
    proxy_server_stop(&srv, &t);
    mock_tls_handshake_bytes = 0;
    ASSERT_TRUE(ok);
    ASSERT_EQ(0, g_rc);
    ASSERT_STREQ("203.0.113.7", g_ip);
    ASSERT_EQ(5002, g_port);
}

UTEST(peer_addr, proxy_split_then_tls_handshake_after) {
    proxy_then_tls_case(utest_result, 0);
}

UTEST(peer_addr, proxy_split_then_tls_handshake_with_header_end) {
    proxy_then_tls_case(utest_result, 1);
}

UTEST(peer_addr, proxy_bad_cidr_rejected) {
    KlHttpServer srv;
    KlHttpServerConfig cfg = { .port = 0, .proxy_trusted_cidrs = "not-a-cidr" };
    ASSERT_EQ(-1, kl_http_server_init(&srv, &cfg));
    ASSERT_EQ(srv.last_error, KL_ERR_INVALID_ARG);
}

UTEST_MAIN();
