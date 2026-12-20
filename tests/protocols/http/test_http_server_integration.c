#include "utest.h"
#include "../../../src/protocols/http/http_conn_internal.h"
#include <keel/clock.h>
#include <keel/keel.h>
#include "socket.h"   /* internal: exercise the socket-provider seam */
#include "event_caps.h"   /* internal: kl_internal_event_caps (which event model the server got) */
#include "event_builtin.h"   /* the built-in backend, wrapped below so registering the listener fails */
#include "completion.h"   /* kl_comp_ops_builtin: the built-in completion table, wrapped below */
#include "net_compat.h"
#include "server_stats_probe.h"   /* kl_http_server_stats of a running server, from this thread */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "platform_thread.h"   /* Keel PAL threads: portable to MSVC */
#include "kl_atomic.h"        /* the rerun thread's done flag, read across threads */
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>

/* ── Helpers ────────────────────────────────────────────────────────── */

static void handle_hello(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_json(res, 200, "{\"ok\":true}", 11);
}

/* A large body forces partial sends through the serialized writev fallback. */
static char g_big_body[64 * 1024];
static void handle_big(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    for (size_t i = 0; i < sizeof(g_big_body); i++)
        g_big_body[i] = (char)('A' + (i % 26));
    kl_http_response_json(res, 200, g_big_body, sizeof(g_big_body));
}

/* ── A provider with native fds but NO vectored/sendfile support: forces the
 * serialized writev + pread-send sendfile fallbacks in http_response.c. send/recv
 * are plain POSIX; the other ops fall back to POSIX (NULL). ────────────────── */
static kl_ssize_t noviv_send(void *c, KlSocketHandle fd, const void *b, size_t n) {
    (void)c; return send((int)fd, b, (int)n, 0);
}
static kl_ssize_t noviv_recv(void *c, KlSocketHandle fd, void *b, size_t n) {
    (void)c; return recv((int)fd, b, (int)n, 0);
}
static const KlSocketOps NOVIV_OPS = { .send = noviv_send, .recv = noviv_recv,
                                       .name = "noviv" };
static const KlSocketProvider g_noviv = { &NOVIV_OPS, NULL, KL_SOCK_CAP_NATIVE_FD, NULL };

/* Serve a fixed file (sendfile path) from a global path. Used only by the
 * sendfile_fallback test, which is POSIX-only (hardcoded /tmp + CRT file I/O). */
#if !defined(_WIN32)
static char g_file_path[256];
static void handle_file(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    int fd = open(g_file_path, O_RDONLY);
    if (fd < 0) { kl_http_response_json(res, 500, "{}", 2); return; }
    struct stat st;
    if (fstat(fd, &st) != 0) { close(fd); kl_http_response_json(res, 500, "{}", 2); return; }
    kl_http_response_file(res, fd, st.st_size);   /* Keel closes fd on reset */
}
#endif

static void handle_slow(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    int delay_ms = ctx ? *(int *)ctx : 100;
    kl_test_sleep_ms((unsigned)delay_ms);
    kl_http_response_json(res, 200, "{\"slow\":true}", 13);
}

static void server_thread_fn(void *arg) {
    kl_http_server_run((KlHttpServer *)arg);
}

static int connect_to(int port) {
    int fd = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons((uint16_t)port),
    };
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        kl_test_closesock(fd);
        return -1;
    }
    return fd;
}

/* Non-blocking connect: returns fd on success (may still be connecting), -1 on error */
static int connect_nb(int port) {
    int fd = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    kl_test_set_nonblock(fd);

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons((uint16_t)port),
    };
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (rc < 0 && errno != EINPROGRESS) {
        kl_test_closesock(fd);
        return -1;
    }
    return fd;
}

/* Read full response (until EOF or read returns 0) with timeout */
static kl_ssize_t read_response(int fd, char *buf, size_t buflen, int timeout_ms) {
    kl_ssize_t total = 0;

    while (total < (kl_ssize_t)buflen - 1) {
        int pr = kl_test_poll1(fd, 0, timeout_ms);
        if (pr <= 0) break;
        long n = kl_test_sockread(fd, buf + total, buflen - (size_t)total - 1);
        if (n <= 0) break;
        total += n;
    }
    buf[total] = '\0';
    return total;
}

/* Read one complete HTTP response (headers + body by Content-Length) */
static kl_ssize_t read_one_response(int fd, char *buf, size_t buflen, int timeout_ms) {
    kl_ssize_t total = 0;

    while (total < (kl_ssize_t)buflen - 1) {
        int pr = kl_test_poll1(fd, 0, timeout_ms);
        if (pr <= 0) break;
        long n = kl_test_sockread(fd, buf + total, buflen - (size_t)total - 1);
        if (n <= 0) break;
        total += n;
        buf[total] = '\0';

        char *hdr_end = strstr(buf, "\r\n\r\n");
        if (hdr_end) {
            hdr_end += 4;
            char *cl = strstr(buf, "Content-Length:");
            if (cl) {
                size_t cl_val = (size_t)strtol(cl + 15, NULL, 10);
                size_t body_rcvd = (size_t)(total - (hdr_end - buf));
                if (body_rcvd >= cl_val) break;
            }
        }
    }
    buf[total] = '\0';
    return total;
}

/* Wait for server to bind (max 2s) */
static void wait_for_bind(KlHttpServer *s) {
    for (int i = 0; i < 200 && kl_http_server_bound_port(s) == 0; i++) kl_test_sleep_ms(10);
}

/* ── A failed body_copy keeps the previous body, on the wire ──────── */

/* The server's allocator, refusing allocations while `fail` is set. Only the handler sets it, on
 * the server thread, around the one copy that is meant to fail. */
typedef struct { KlAllocator base; int fail; } CopySwitchAlloc;
static CopySwitchAlloc g_copy_switch;
static void *csw_malloc(void *c, size_t n) {
    CopySwitchAlloc *s = c;
    return s->fail ? NULL : s->base.malloc(s->base.ctx, n);
}
static void *csw_realloc(void *c, void *p, size_t o, size_t n) {
    CopySwitchAlloc *s = c;
    return s->fail ? NULL : s->base.realloc(s->base.ctx, p, o, n);
}
static void csw_free(void *c, void *p, size_t n) {
    CopySwitchAlloc *s = c;
    s->base.free(s->base.ctx, p, n);
}

#define COPY_FIRST_LEN 300
static void handle_copy_twice(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    char first[COPY_FIRST_LEN];
    for (size_t i = 0; i < sizeof first; i++) first[i] = (char)('a' + (i % 26));
    int ok = kl_http_response_body_copy(res, first, sizeof first) == 0;
    g_copy_switch.fail = 1;
    int refused = kl_http_response_body_copy(res, "replacement", 11) == -1;
    g_copy_switch.fail = 0;
    kl_http_response_status(res, ok && refused ? 200 : 500);
}

UTEST(server_integration, a_failed_body_copy_sends_the_previous_body) {
    g_copy_switch.base = kl_allocator_default();
    g_copy_switch.fail = 0;
    KlAllocator sw = { .malloc = csw_malloc, .realloc = csw_realloc, .free = csw_free,
                       .ctx = &g_copy_switch };
    KlHttpServer srv;
    KlHttpServerConfig cfg = { .port = 0, .alloc = &sw };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/copy", handle_copy_twice, NULL, NULL);

    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &srv);
    wait_for_bind(&srv);
    int port = kl_http_server_bound_port(&srv);
    ASSERT_TRUE(port > 0);

    char want[COPY_FIRST_LEN];
    for (size_t i = 0; i < sizeof want; i++) want[i] = (char)('a' + (i % 26));

    int fd = connect_to(port);
    ASSERT_TRUE(fd >= 0);
    /* Two requests on one connection: the slot's response is reused after the failed copy. */
    for (int round = 0; round < 2; round++) {
        const char *rq = "GET /copy HTTP/1.1\r\nHost: localhost\r\n\r\n";
        ASSERT_TRUE(kl_test_sockwrite(fd, rq, strlen(rq)) > 0);
        char buf[2048];
        kl_ssize_t n = read_one_response(fd, buf, sizeof(buf), 2000);
        ASSERT_TRUE(n > 0);
        EXPECT_TRUE(strstr(buf, "HTTP/1.1 200 ") == buf);
        EXPECT_TRUE(strstr(buf, "Content-Length: 300\r\n") != NULL);
        const char *body = strstr(buf, "\r\n\r\n");
        ASSERT_TRUE(body != NULL);
        body += 4;
        ASSERT_EQ((size_t)(n - (body - buf)), sizeof want);
        EXPECT_EQ(memcmp(body, want, sizeof want), 0);
    }
    kl_test_closesock(fd);

    kl_http_server_stop(&srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&srv);
}

/* ── Pool exhaustion ────────────────────────────────────────────────── */

UTEST(server_integration, pool_exhaustion_rejects) {
    KlHttpServer srv;
    KlHttpServerConfig cfg = {
        .port = 0,
        .max_connections = 2,
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/hello", handle_hello, NULL, NULL);

    KlTestStatsProbe probe;
    ASSERT_EQ(0, kl_test_stats_probe_init(&probe, &srv));
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &srv);
    wait_for_bind(&srv);
    ASSERT_TRUE(kl_http_server_bound_port(&srv) > 0);
    int port = kl_http_server_bound_port(&srv);

    /* Fill pool (2 connections) */
    int fd1 = connect_to(port);
    int fd2 = connect_to(port);
    ASSERT_TRUE(fd1 >= 0);
    ASSERT_TRUE(fd2 >= 0);

    /* Wait for pool to register both connections */
    kl_test_sleep_ms(50);

    /* Stats must reflect the readiness listener's PAUSED state when the pool is full. */
    KlHttpServerStats st_full;
    ASSERT_EQ(0, kl_test_stats_probe_get(&probe, &st_full));
    ASSERT_EQ(st_full.active_connections, 2);
    ASSERT_EQ(st_full.listen_paused, 1);

    /* Third connect: pool full, server paused listening.
     * The OS may queue the connection in the backlog, but it won't
     * get a response because no slot is available. */
    int fd3 = connect_nb(port);

    /* Try to get a response on fd3: should timeout */
    if (fd3 >= 0) {
        const char *req = "GET /hello HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
        kl_test_sockwrite(fd3, req, strlen(req));
        char buf[1024];
        kl_ssize_t n = read_response(fd3, buf, sizeof(buf), 500);
        /* Either connection refused, or no response (pool exhausted) */
        ASSERT_EQ(n, 0);
        kl_test_closesock(fd3);
    }

    /* Release one slot */
    kl_test_closesock(fd1);
    kl_test_sleep_ms(200);

    /* Now a new connection should succeed */
    int fd4 = connect_to(port);
    ASSERT_TRUE(fd4 >= 0);

    const char *req = "GET /hello HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    kl_test_sockwrite(fd4, req, strlen(req));
    char buf[1024];
    read_response(fd4, buf, sizeof(buf), 2000);
    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);

    kl_test_closesock(fd4);
    kl_test_closesock(fd2);

    kl_http_server_stop(&srv);
    kl_internal_plat_thread_join(&tid);
    kl_test_stats_probe_free(&probe);
    kl_http_server_free(&srv);
}

/* ── Listener teardown: kl_http_server_free must complete the accept listener's
 *    close/detachment while armed AND while paused. ASan/UBSan verify no leak/UAF. ─────── */

UTEST(server_integration, teardown_while_armed) {
    KlHttpServer srv;
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4 };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/hello", handle_hello, NULL, NULL);
    KlTestStatsProbe probe;
    ASSERT_EQ(0, kl_test_stats_probe_init(&probe, &srv));
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &srv);
    wait_for_bind(&srv);
    ASSERT_TRUE(kl_http_server_bound_port(&srv) > 0);

    /* No connections → listener LISTENING (armed). */
    KlHttpServerStats st;
    ASSERT_EQ(0, kl_test_stats_probe_get(&probe, &st));
    ASSERT_EQ(st.listen_paused, 0);

    kl_http_server_stop(&srv);
    kl_internal_plat_thread_join(&tid);
    kl_test_stats_probe_free(&probe);
    kl_http_server_free(&srv);   /* must close+detach the armed listener cleanly */
}

UTEST(server_integration, teardown_while_paused) {
    KlHttpServer srv;
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 1 };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/hello", handle_hello, NULL, NULL);
    KlTestStatsProbe probe;
    ASSERT_EQ(0, kl_test_stats_probe_init(&probe, &srv));
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &srv);
    wait_for_bind(&srv);
    int port = kl_http_server_bound_port(&srv);

    int fd1 = connect_to(port);     /* fills the single slot */
    int fd2 = connect_nb(port);     /* backlog; listener PAUSED */
    kl_test_sleep_ms(50);
    KlHttpServerStats st;
    ASSERT_EQ(0, kl_test_stats_probe_get(&probe, &st));
    ASSERT_EQ(st.listen_paused, 1);

    /* Free the server while the listener is PAUSED with a held reservation dropped and interest
     * disarmed: the close/detachment contract must complete. */
    kl_http_server_stop(&srv);
    kl_internal_plat_thread_join(&tid);
    kl_test_stats_probe_free(&probe);
    kl_http_server_free(&srv);
    if (fd1 >= 0) kl_test_closesock(fd1);
    if (fd2 >= 0) kl_test_closesock(fd2);
}

/* ── Backpressure recovery ──────────────────────────────────────────── */

UTEST(server_integration, backpressure_recovery) {
    KlHttpServer srv;
    KlHttpServerConfig cfg = {
        .port = 0,
        .max_connections = 2,
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/hello", handle_hello, NULL, NULL);

    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &srv);
    wait_for_bind(&srv);
    ASSERT_TRUE(kl_http_server_bound_port(&srv) > 0);
    int port = kl_http_server_bound_port(&srv);

    /* Fill pool */
    int fd1 = connect_to(port);
    int fd2 = connect_to(port);
    ASSERT_TRUE(fd1 >= 0);
    ASSERT_TRUE(fd2 >= 0);
    kl_test_sleep_ms(50);

    /* Release one connection: server should resume accepting */
    kl_test_closesock(fd1);
    kl_test_sleep_ms(200);

    /* New connection should succeed */
    int fd3 = connect_to(port);
    ASSERT_TRUE(fd3 >= 0);

    const char *req = "GET /hello HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    kl_test_sockwrite(fd3, req, strlen(req));
    char buf[1024];
    read_response(fd3, buf, sizeof(buf), 2000);
    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);

    /* Release again, fill again: second cycle */
    kl_test_closesock(fd2);
    kl_test_closesock(fd3);
    kl_test_sleep_ms(200);

    int fd4 = connect_to(port);
    int fd5 = connect_to(port);
    ASSERT_TRUE(fd4 >= 0);
    ASSERT_TRUE(fd5 >= 0);

    /* Both should work */
    kl_test_sockwrite(fd4, req, strlen(req));
    read_response(fd4, buf, sizeof(buf), 2000);
    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);

    kl_test_closesock(fd4);
    kl_test_closesock(fd5);

    kl_http_server_stop(&srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&srv);
}

/* ── Keep-alive pipeline ────────────────────────────────────────────── */

UTEST(server_integration, keep_alive_pipeline) {
    KlHttpServer srv;
    KlHttpServerConfig cfg = { .port = 0 };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/hello", handle_hello, NULL, NULL);

    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &srv);
    wait_for_bind(&srv);
    ASSERT_TRUE(kl_http_server_bound_port(&srv) > 0);
    int port = kl_http_server_bound_port(&srv);

    int fd = connect_to(port);
    ASSERT_TRUE(fd >= 0);

    /* Send 3 sequential requests on one connection */
    for (int i = 0; i < 3; i++) {
        const char *req = (i < 2)
            ? "GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n"
            : "GET /hello HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
        kl_test_sockwrite(fd, req, strlen(req));

        char buf[2048];
        if (i < 2) {
            read_one_response(fd, buf, sizeof(buf), 2000);
        } else {
            read_response(fd, buf, sizeof(buf), 2000);
        }
        ASSERT_TRUE_MSG(strstr(buf, "200 OK") != NULL,
                         "Request %d should get 200 OK");
        ASSERT_TRUE_MSG(strstr(buf, "{\"ok\":true}") != NULL,
                         "Request %d should have body");
    }

    kl_test_closesock(fd);

    kl_http_server_stop(&srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&srv);
}

/* ── The application field limit on the wire (KL_HTTP_RESPONSE_MAX_HEADERS) ─────────────────── */

/* 70 attempts, the refusals reported in the body; on a kept-alive connection each request starts
 * from an empty count. */
static void handle_many_headers(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    static char body[32];
    int refused = 0;
    for (int i = 0; i < 70; i++) {
        char name[32];
        snprintf(name, sizeof name, "X-App-%02d", i);
        refused += kl_http_response_header(res, name, "v") < 0;
    }
    int n = snprintf(body, sizeof body, "{\"refused\":%d}", refused);
    kl_http_response_json(res, 201, body, (size_t)n);
}

/* Pre-body middleware that fills the response to the limit, ahead of CORS. */
static int fill_64_mw(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    for (int i = 0; i < 64; i++) {
        char name[32];
        snprintf(name, sizeof name, "X-Mw-%02d", i);
        (void)kl_http_response_header(res, name, "v");
    }
    return 0;
}

/* Lines of the head in buf that start with `prefix`. */
static int head_lines_with(const char *buf, const char *prefix) {
    const char *end = strstr(buf, "\r\n\r\n");
    int n = 0;
    size_t pl = strlen(prefix);
    for (const char *s = strstr(buf, "\r\n"); s && end && s < end; s = strstr(s + 2, "\r\n"))
        if (strncmp(s + 2, prefix, pl) == 0) n++;
    return n;
}

UTEST(server_integration, response_header_limit_on_the_wire) {
    KlHttpServer srv;
    KlHttpServerConfig cfg = { .port = 0 };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/many", handle_many_headers, NULL, NULL);
    kl_http_server_route(&srv, "GET", "/cors", handle_hello, NULL, NULL);
    static KlHttpCorsConfig cors;
    kl_http_cors_init(&cors);
    kl_http_server_use(&srv, "*", "/cors", fill_64_mw, NULL);
    kl_http_server_use(&srv, "*", "/cors", kl_http_cors_middleware, &cors);

    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &srv);
    wait_for_bind(&srv);
    int port = kl_http_server_bound_port(&srv);
    ASSERT_TRUE(port > 0);
    int fd = connect_to(port);
    ASSERT_TRUE(fd >= 0);

    for (int i = 0; i < 2; i++) {               /* the second on the kept-alive connection */
        const char *rq = "GET /many HTTP/1.1\r\nHost: localhost\r\n\r\n";
        kl_test_sockwrite(fd, rq, strlen(rq));
        char buf[8192];
        read_one_response(fd, buf, sizeof buf, 2000);
        EXPECT_TRUE(strncmp(buf, "HTTP/1.1 201", 12) == 0);
        EXPECT_EQ(head_lines_with(buf, "X-App-"), 64);
        EXPECT_EQ(head_lines_with(buf, "X-App-63:"), 1);
        EXPECT_EQ(head_lines_with(buf, "X-App-64:"), 0);
        EXPECT_EQ(head_lines_with(buf, "Content-Type: application/json"), 1);
        EXPECT_TRUE(strstr(buf, "{\"refused\":6}") != NULL);
    }

    /* CORS after a middleware filled the response: 500, no Allow-Origin, the handler not run */
    const char *rq = "GET /cors HTTP/1.1\r\nHost: localhost\r\nOrigin: https://a.example\r\n"
                     "Connection: close\r\n\r\n";
    kl_test_sockwrite(fd, rq, strlen(rq));
    char buf[8192];
    read_response(fd, buf, sizeof buf, 2000);
    printf("---- H1 cors_at_limit ----\n%.*s\n", (int)(strstr(buf, "\r\n\r\n") ? strstr(buf, "\r\n\r\n") - buf : 0), buf);
    EXPECT_TRUE(strncmp(buf, "HTTP/1.1 500", 12) == 0);
    EXPECT_EQ(head_lines_with(buf, "X-Mw-"), 64);
    EXPECT_EQ(head_lines_with(buf, "Access-Control-"), 0);
    EXPECT_TRUE(strstr(buf, "{\"ok\":true}") == NULL);

    kl_test_closesock(fd);
    kl_http_server_stop(&srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&srv);
}

/* ── CORS on a response an earlier middleware committed ──────────────────────────────────────── */

/* A pre-body middleware begins a stream and continues: the handler is its producer. CORS, after
 * it, cannot add its fields to the committed response nor answer 500: it fails the stream and
 * short-circuits. The client sees the connection close (no terminating chunk, no handler output)
 * promptly, never a stream left open. */
static KlHttpResponseWriteFn g_cc_w;
static void *g_cc_ctx;
static int g_cc_handler_ran;                      /* written on the server thread: kl_atomic.h */
static int cc_begin_mw(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    if (kl_http_response_begin_stream(res, 200, &g_cc_w, &g_cc_ctx) < 0) return 1;
    (void)g_cc_w(g_cc_ctx, "early;", 6);
    return 0;
}
static void cc_producer(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_atomic_store_int(&g_cc_handler_ran, 1);
    (void)g_cc_w(g_cc_ctx, "late", 4);
    (void)kl_http_response_end_stream(res);
}

UTEST(server_integration, cors_on_a_committed_stream_fails_it) {
    KlHttpServer srv;
    KlHttpServerConfig cfg = { .port = 0 };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_atomic_store_int(&g_cc_handler_ran, 0);
    kl_http_server_route(&srv, "GET", "/p", cc_producer, NULL, NULL);
    static KlHttpCorsConfig cors;
    kl_http_cors_init(&cors);
    kl_http_server_use(&srv, "*", "/p", cc_begin_mw, NULL);
    kl_http_server_use(&srv, "*", "/p", kl_http_cors_middleware, &cors);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &srv);
    wait_for_bind(&srv);
    int port = kl_http_server_bound_port(&srv);
    ASSERT_TRUE(port > 0);
    int fd = connect_to(port);
    ASSERT_TRUE(fd >= 0);
    const char *rq = "GET /p HTTP/1.1\r\nHost: localhost\r\nOrigin: https://a.example\r\n\r\n";
    kl_test_sockwrite(fd, rq, strlen(rq));
    char buf[4096];
    size_t total = 0;
    int closed = 0;
    for (;;) {                                   /* until the server closes, 5 s at most */
        if (kl_test_poll1(fd, 0, 5000) <= 0) break;
        long n = kl_test_sockread(fd, buf + total, sizeof buf - 1 - total);
        if (n <= 0) { closed = 1; break; }
        total += (size_t)n;
        if (total >= sizeof buf - 1) break;
    }
    buf[total] = '\0';
    printf("---- H1 cors_on_committed_stream ----\nclosed=%d bytes=%zu\n%s\n", closed, total, buf);
    kl_test_closesock(fd);
    kl_http_server_stop(&srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&srv);
    EXPECT_TRUE(closed);                          /* a deterministic close, not a hang */
    EXPECT_EQ(kl_atomic_load_int(&g_cc_handler_ran), 0);
    EXPECT_TRUE(strstr(buf, "0\r\n\r\n") == NULL); /* never presented as a complete body */
    EXPECT_TRUE(strstr(buf, "late") == NULL);
    EXPECT_TRUE(strstr(buf, "Access-Control-") == NULL);
}

/* ── Drain completes in-flight ──────────────────────────────────────── */

UTEST(server_integration, drain_completes_inflight) {
    static int delay_ms = 200;
    KlHttpServer srv;
    KlHttpServerConfig cfg = {
        .port = 0,
        .drain_timeout_ms = 2000,
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/slow", handle_slow, &delay_ms, NULL);

    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &srv);
    wait_for_bind(&srv);
    ASSERT_TRUE(kl_http_server_bound_port(&srv) > 0);
    int port = kl_http_server_bound_port(&srv);

    /* Start a request to the slow handler */
    int fd = connect_to(port);
    ASSERT_TRUE(fd >= 0);

    const char *req = "GET /slow HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    kl_test_sockwrite(fd, req, strlen(req));

    /* Immediately trigger drain: handler is still sleeping */
    kl_test_sleep_ms(50);
    kl_http_server_stop(&srv);

    /* Response should still complete (drain allows in-flight to finish) */
    char buf[1024];
    read_response(fd, buf, sizeof(buf), 3000);
    kl_test_closesock(fd);

    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);
    ASSERT_TRUE(strstr(buf, "{\"slow\":true}") != NULL);

    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&srv);
}

/* ── Drain deadline forces exit with idle connections ────────────────── */

UTEST(server_integration, drain_deadline_forces_exit) {
    KlHttpServer srv;
    KlHttpServerConfig cfg = {
        .port = 0,
        .drain_timeout_ms = 200,
        .read_timeout_ms = 30000,
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/hello", handle_hello, NULL, NULL);

    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &srv);
    wait_for_bind(&srv);
    ASSERT_TRUE(kl_http_server_bound_port(&srv) > 0);
    int port = kl_http_server_bound_port(&srv);

    /* Open connections but don't send complete requests: they stay in READING */
    int fd1 = connect_to(port);
    int fd2 = connect_to(port);
    ASSERT_TRUE(fd1 >= 0);
    ASSERT_TRUE(fd2 >= 0);

    /* Send partial headers to keep connections alive */
    kl_test_sockwrite(fd1, "GET /hello HTTP/1.1\r\n", 21);
    kl_test_sockwrite(fd2, "GET /hello HTTP/1.1\r\n", 21);
    kl_test_sleep_ms(50);

    /* Trigger drain with 200ms deadline: idle connections should be force-closed */
    uint64_t start = kl_monotonic_ms();
    kl_http_server_stop(&srv);
    kl_internal_plat_thread_join(&tid);
    uint64_t elapsed = kl_monotonic_ms() - start;

    /* Server should exit within ~1.5s (200ms drain + 1000ms poll timeout) */
    ASSERT_TRUE_MSG(elapsed < 2000,
                     "Server should exit within ~2s with drain deadline");

    kl_test_closesock(fd1);
    kl_test_closesock(fd2);
    kl_http_server_free(&srv);
}

/* ── Concurrent requests ────────────────────────────────────────────── */

UTEST(server_integration, concurrent_requests) {
    KlHttpServer srv;
    KlHttpServerConfig cfg = { .port = 0 };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/hello", handle_hello, NULL, NULL);

    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &srv);
    wait_for_bind(&srv);
    ASSERT_TRUE(kl_http_server_bound_port(&srv) > 0);
    int port = kl_http_server_bound_port(&srv);

    int fds[4];
    for (int i = 0; i < 4; i++) {
        fds[i] = connect_to(port);
        ASSERT_TRUE(fds[i] >= 0);
    }

    /* Send requests on all 4 connections simultaneously */
    const char *req = "GET /hello HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    for (int i = 0; i < 4; i++) {
        kl_test_sockwrite(fds[i], req, strlen(req));
    }

    /* All should get correct responses */
    for (int i = 0; i < 4; i++) {
        char buf[1024];
        read_response(fds[i], buf, sizeof(buf), 2000);
        ASSERT_TRUE_MSG(strstr(buf, "200 OK") != NULL,
                         "Connection %d should get 200 OK");
        ASSERT_TRUE_MSG(strstr(buf, "{\"ok\":true}") != NULL,
                         "Connection %d should have correct body");
        kl_test_closesock(fds[i]);
    }

    kl_http_server_stop(&srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&srv);
}

/* Conformance: driving accepted-connection I/O through the explicit POSIX
 * provider (the vtable dispatch path, not just the NULL fast path) is
 * byte-identical to the default. Proves the server's KlHttpConn.ctx->sockets
 * plumbing + conn_read/conn_write seam adoption.
 *
 * POSIX-only: references kl_socket_provider_posix(), which lives in the
 * POSIX-only socket_posix.c TU and is not part of the Winsock build (the
 * Windows seam uses socket_winsock.c). No net_compat mapping applies:
 * excluded from the Windows build, unchanged on POSIX. */
#if !defined(_WIN32)
UTEST(server_integration, explicit_posix_provider_roundtrip) {
    KlHttpServer srv;
    KlHttpServerConfig cfg = { .port = 0 };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/hello", handle_hello, NULL, NULL);
    /* Post-init, pre-run: stamp the event ctx with the explicit POSIX provider;
     * accept() + accepted-connection reads/writes now dispatch through it. */
    srv.ev.sockets = kl_socket_provider_posix();

    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &srv);
    wait_for_bind(&srv);
    ASSERT_TRUE(kl_http_server_bound_port(&srv) > 0);
    int port = kl_http_server_bound_port(&srv);

    int fd = connect_to(port);
    ASSERT_TRUE(fd >= 0);
    const char *req = "GET /hello HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    ASSERT_TRUE(kl_test_sockwrite(fd, req, strlen(req)) > 0);
    char buf[1024];
    kl_ssize_t n = read_response(fd, buf, sizeof(buf), 1000);
    ASSERT_TRUE(n > 0);
    ASSERT_TRUE(strstr(buf, "200") != NULL);
    ASSERT_TRUE(strstr(buf, "{\"ok\":true}") != NULL);
    kl_test_closesock(fd);

    kl_http_server_stop(&srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&srv);
}
#endif /* !_WIN32 */

/* The built-in provider named explicitly in the config (KlHttpServerConfig.sockets) is a
 * synchronous send/recv provider. On a readiness loop the server keeps it; on a completion loop it
 * is not compatible (the loop drives I/O through an overlapped submit path), so the server adopts the
 * backend's own overlapped provider in its place. The built-in provider also advertises datagram
 * support, which must not pass for the overlapped capability in that negotiation. */
UTEST(server_integration, explicit_builtin_provider_negotiated_by_event_model) {
#ifdef _WIN32
    const KlSocketProvider *builtin = kl_socket_provider_winsock();
#else
    const KlSocketProvider *builtin = kl_socket_provider_posix();
#endif
    KlHttpServer srv;
    KlHttpServerConfig cfg = { .port = 0, .sockets = builtin };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    int completion = (kl_internal_event_caps(&srv.ev.loop) & KL_EVENT_CAP_COMPLETION) != 0;
    const KlSocketProvider *chosen = srv.ev.sockets;
    kl_http_server_free(&srv);

    if (completion) {
        ASSERT_TRUE(chosen != builtin);   /* substituted, not kept by accident */
        ASSERT_TRUE(kl_socket_provider_has_cap(chosen, KL_SOCK_CAP_OVERLAPPED));
    } else {
        ASSERT_TRUE(chosen == builtin);
    }
}

/* KlSocketProvider.dgram is present iff capabilities & KL_SOCK_CAP_DATAGRAM. Holds for the built-in
 * provider and for the backend's own native provider (the overlapped one on IOCP, io_uring and
 * pollcomp; none on a readiness backend), which the server and client adopt on a completion loop. */
static int dgram_cap_matches_vtable(const KlSocketProvider *p) {
    return kl_socket_provider_has_cap(p, KL_SOCK_CAP_DATAGRAM) == (p->dgram != NULL);
}

UTEST(server_integration, builtin_providers_advertise_datagram_iff_vtable) {
#ifdef _WIN32
    const KlSocketProvider *builtin = kl_socket_provider_winsock();
#else
    const KlSocketProvider *builtin = kl_socket_provider_posix();
#endif
    ASSERT_TRUE(dgram_cap_matches_vtable(builtin));

    KlAllocator alloc = kl_allocator_default();
    KlEventCtx ctx;
    ASSERT_EQ(kl_event_ctx_init(&ctx, &alloc), 0);
    const KlSocketProvider *native = kl_internal_event_native_provider(&ctx.loop);
    int completion = (kl_internal_event_caps(&ctx.loop) & KL_EVENT_CAP_COMPLETION) != 0;
    int native_ok = native ? dgram_cap_matches_vtable(native) : 1;
    kl_event_ctx_free(&ctx);

    if (completion) ASSERT_TRUE(native != NULL);   /* a completion backend brings its own */
    ASSERT_TRUE(native_ok);
}

/* A provider without KL_SOCK_CAP_WRITEV makes http_response.c serialize its
 * vectored writes through kl_sock_send. The full 64 KB body must still arrive
 * byte-correct, proving the serialized writev fallback. */
UTEST(server_integration, serialized_writev_fallback) {
    KlHttpServer srv;
    KlHttpServerConfig cfg = { .port = 0 };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/big", handle_big, NULL, NULL);
    srv.ev.sockets = &g_noviv;   /* native fds, no writev/sendfile */

    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &srv);
    wait_for_bind(&srv);
    ASSERT_TRUE(kl_http_server_bound_port(&srv) > 0);
    int port = kl_http_server_bound_port(&srv);

    int fd = connect_to(port);
    ASSERT_TRUE(fd >= 0);
    const char *req = "GET /big HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    ASSERT_TRUE(kl_test_sockwrite(fd, req, strlen(req)) > 0);

    /* Read the whole response (headers + 64 KB body). */
    char *buf = malloc(128 * 1024);
    ASSERT_TRUE(buf != NULL);
    kl_ssize_t n = read_response(fd, buf, 128 * 1024, 2000);
    ASSERT_TRUE(n > 0);
    char *body = strstr(buf, "\r\n\r\n");
    ASSERT_TRUE(body != NULL);
    body += 4;
    kl_ssize_t body_len = n - (body - buf);
    ASSERT_EQ(body_len, (kl_ssize_t)sizeof(g_big_body));
    /* Verify the pattern round-tripped through the serialized path. */
    int ok = 1;
    for (size_t i = 0; i < sizeof(g_big_body) && ok; i++)
        if (body[i] != (char)('A' + (i % 26))) ok = 0;
    ASSERT_TRUE(ok);
    free(buf);
    kl_test_closesock(fd);

    kl_http_server_stop(&srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&srv);
}

/* A provider without KL_SOCK_CAP_SENDFILE makes http_response.c serve KL_HTTP_BODY_FILE
 * via pread + kl_sock_send instead of sendfile(); the file body must arrive
 * byte-correct. */
#if !defined(_WIN32)   /* hardcoded /tmp path + CRT file I/O: POSIX-specific */
UTEST(server_integration, sendfile_fallback) {
    /* Write a known temp file (~40 KB, spanning multiple read chunks). */
    snprintf(g_file_path, sizeof(g_file_path), "/tmp/keel_sf_%d.dat", (int)getpid());
    int wf = open(g_file_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    ASSERT_TRUE(wf >= 0);
    const size_t FLEN = 40000;
    for (size_t i = 0; i < FLEN; i++) {
        char c = (char)('a' + (i % 26));
        ASSERT_EQ(write(wf, &c, 1), (kl_ssize_t)1);
    }
    close(wf);

    KlHttpServer srv;
    KlHttpServerConfig cfg = { .port = 0 };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/file", handle_file, NULL, NULL);
    srv.ev.sockets = &g_noviv;   /* no sendfile → pread+send fallback */

    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &srv);
    wait_for_bind(&srv);
    ASSERT_TRUE(kl_http_server_bound_port(&srv) > 0);
    int port = kl_http_server_bound_port(&srv);

    int fd = connect_to(port);
    ASSERT_TRUE(fd >= 0);
    const char *req = "GET /file HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    ASSERT_TRUE(kl_test_sockwrite(fd, req, strlen(req)) > 0);

    char *buf = malloc(64 * 1024);
    ASSERT_TRUE(buf != NULL);
    kl_ssize_t n = read_response(fd, buf, 64 * 1024, 2000);
    ASSERT_TRUE(n > 0);
    char *body = strstr(buf, "\r\n\r\n");
    ASSERT_TRUE(body != NULL);
    body += 4;
    kl_ssize_t body_len = n - (body - buf);
    ASSERT_EQ(body_len, (kl_ssize_t)FLEN);
    int ok = 1;
    for (size_t i = 0; i < FLEN && ok; i++)
        if (body[i] != (char)('a' + (i % 26))) ok = 0;
    ASSERT_TRUE(ok);
    free(buf);
    kl_test_closesock(fd);

    kl_http_server_stop(&srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&srv);
    unlink(g_file_path);
}

/* A file larger than the socket buffers, through the NATIVE sendfile, to a client that reads late.
 * The server's send buffer fills, so sendfile reports would-block with nothing sent. On macOS the
 * wrapper turned that into 0, which the callers read as end of file: the response was cut short
 * and reported complete. The whole file must arrive. */
UTEST(server_integration, sendfile_large_file_to_a_slow_reader) {
    snprintf(g_file_path, sizeof(g_file_path), "/tmp/keel_sfl_%d.dat", (int)getpid());
    int wf = open(g_file_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    ASSERT_TRUE(wf >= 0);
    const size_t FLEN = 8u * 1024 * 1024;
    static char blk[64 * 1024];
    for (size_t i = 0; i < sizeof blk; i++) blk[i] = (char)('a' + (i % 26));
    for (size_t w = 0; w < FLEN; w += sizeof blk)
        ASSERT_EQ(write(wf, blk, sizeof blk), (kl_ssize_t)sizeof blk);
    close(wf);

    KlHttpServer srv;
    KlHttpServerConfig cfg = { .port = 0 };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/file", handle_file, NULL, NULL);   /* default provider */

    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &srv);
    wait_for_bind(&srv);
    ASSERT_TRUE(kl_http_server_bound_port(&srv) > 0);

    int fd = connect_to(kl_http_server_bound_port(&srv));
    ASSERT_TRUE(fd >= 0);
    const char *req = "GET /file HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    ASSERT_TRUE(kl_test_sockwrite(fd, req, strlen(req)) > 0);
    kl_test_sleep_ms(300);                          /* let the server fill its send buffer */

    static char buf[64 * 1024];
    size_t total = 0, hdr = 0;
    for (;;) {
        if (kl_test_poll1(fd, 0, 5000) <= 0) break;
        long n = kl_test_sockread(fd, buf, sizeof buf);
        if (n <= 0) break;
        if (!hdr) {                                 /* the head arrives first, in this read */
            for (long k = 0; k + 3 < n && !hdr; k++)
                if (memcmp(buf + k, "\r\n\r\n", 4) == 0) hdr = (size_t)k + 4;
            if (hdr) { total += (size_t)n - hdr; continue; }
        }
        total += (size_t)n;
    }
    kl_test_closesock(fd);
    kl_http_server_stop(&srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&srv);
    unlink(g_file_path);
    ASSERT_TRUE(hdr > 0);
    ASSERT_EQ(total, FLEN);                         /* was (macOS): a fraction, then close */
}
#endif

#if !defined(_WIN32)
/* A file response that claims more bytes than the file holds (it shrank after the handler sized it).
 * The send stopped at end of file but was reported complete, so the connection stayed open (keep-
 * alive) with the body short of its Content-Length, and the client waited for bytes that never come.
 * The server must close the connection instead (IOCP has done so since its own fix). */
static void handle_shrunk_file(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    int fd = open(g_file_path, O_RDONLY);
    if (fd < 0) { kl_http_response_json(res, 500, "{}", 2); return; }
    struct stat st;
    if (fstat(fd, &st) != 0) { close(fd); kl_http_response_json(res, 500, "{}", 2); return; }
    kl_http_response_file(res, fd, st.st_size + 100);   /* 100 bytes the file no longer has */
}

UTEST(server_integration, file_shorter_than_its_length_closes_the_connection) {
    snprintf(g_file_path, sizeof(g_file_path), "/tmp/keel_shrunk_%d.dat", (int)getpid());
    int wf = open(g_file_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    ASSERT_TRUE(wf >= 0);
    ASSERT_EQ(write(wf, "0123456789", 10), (kl_ssize_t)10);
    close(wf);

    KlHttpServer srv;
    KlHttpServerConfig cfg = { .port = 0 };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/shrunk", handle_shrunk_file, NULL, NULL);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &srv);
    wait_for_bind(&srv);
    ASSERT_TRUE(kl_http_server_bound_port(&srv) > 0);

    int fd = connect_to(kl_http_server_bound_port(&srv));
    ASSERT_TRUE(fd >= 0);
    const char *req = "GET /shrunk HTTP/1.1\r\nHost: localhost\r\n\r\n";   /* keep-alive */
    ASSERT_TRUE(kl_test_sockwrite(fd, req, strlen(req)) > 0);
    char buf[1024];
    int closed = 0;
    for (;;) {
        if (kl_test_poll1(fd, 0, 2000) <= 0) break;   /* nothing more within 2 s: still open */
        long n = kl_test_sockread(fd, buf, sizeof buf);
        if (n <= 0) { closed = 1; break; }
    }
    kl_test_closesock(fd);
    kl_http_server_stop(&srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&srv);
    unlink(g_file_path);
    ASSERT_EQ(closed, 1);                          /* was 0: left open, short of Content-Length */
}
#endif

/* A stop that arrives while the server is starting up is not lost. kl_http_server_run published
 * bound_port and logged "listening" before it set running = 1, so a kl_http_server_stop from another
 * thread (or the SIGTERM handler) in that window was overwritten and the loop ran on: the caller's
 * join hung forever (seen once on CI, in teardown_while_armed). The log callback runs on the server
 * thread inside that window, so it can stop the server at exactly that point. */
static KlHttpServer stop_early_srv;
static int stop_early_returned;   /* set by the server thread, polled here: kl_atomic.h */
static void stop_in_listening_log(int level, const char *fmt, va_list ap, void *ud) {
    (void)level; (void)ap;
    if (strncmp(fmt, "listening", 9) == 0)
        kl_http_server_stop((KlHttpServer *)ud);
}
static void stop_early_thread(void *arg) {
    (void)arg;
    kl_http_server_run(&stop_early_srv);
    kl_atomic_store_int(&stop_early_returned, 1);
}

UTEST(server_integration, stop_during_startup_is_not_lost) {
    KlHttpServerConfig cfg = { .port = 0, .log_fn = stop_in_listening_log,
                               .log_user_data = &stop_early_srv };
    ASSERT_EQ(0, kl_http_server_init(&stop_early_srv, &cfg));
    stop_early_returned = 0;
    KlPlatThread tid;
    ASSERT_EQ(0, kl_internal_plat_thread_create(&tid, stop_early_thread, NULL));
    for (int i = 0; i < 200 && !kl_atomic_load_int(&stop_early_returned); i++) kl_test_sleep_ms(10);
    int returned = kl_atomic_load_int(&stop_early_returned);
    if (!returned) kl_http_server_stop(&stop_early_srv);   /* rescue, so a failure does not hang */
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&stop_early_srv);
    ASSERT_EQ(returned, 1);                        /* was 0: run overwrote the stop and kept going */
}

/* The other side of that fix: running is set before the bind, so a start-up that fails (here, a bind
 * address that does not parse) must clear it again. Every setup failure returned -1 with running
 * still 1, so a supervisor reading the public field saw a server that had never started as running. */
UTEST(server_integration, a_failed_start_leaves_running_clear) {
    static KlHttpServer srv;
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "256.0.0.1" };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    int rc = kl_http_server_run(&srv);
    int running = srv.running;
    kl_http_server_free(&srv);
    ASSERT_EQ(rc, -1);
    ASSERT_EQ(running, 0);                         /* was 1 */
}

/* The port is published only once startup has succeeded: a run whose start fails after the bind
 * (here the loop refuses to register the listen socket, the one registration made with no udata)
 * returns -1 and leaves kl_http_server_bound_port at 0, so a thread polling it never sees a port
 * for a server that never started. */
static int refuse_listener_add(KlEventLoop *l, KlSocketHandle fd, KlEventMask mask, void *udata) {
    if (udata == NULL) return -1;                  /* the listen socket */
    return kl_event_add_builtin(l, fd, mask, udata);
}
static const KlEventOps refuse_listener_ops = {
    kl_event_init_builtin, refuse_listener_add, kl_event_mod_builtin, kl_event_del_builtin,
    kl_event_wait_builtin, kl_event_close_builtin, kl_event_caps_builtin,
    kl_event_native_provider_builtin, NULL,
};
static const KlEventProvider refuse_listener_provider = { &refuse_listener_ops, "refuse-listener" };

UTEST(server_integration, a_start_that_fails_after_the_bind_publishes_no_port) {
    /* The wrapper offers no completion ops, so it needs a readiness built-in backend. The ordering
     * it checks (publish after every startup step) is shared by the completion path. */
    KlEventLoop probe;
    memset(&probe, 0, sizeof probe);
    KlAllocator a = kl_allocator_default();
    probe.alloc = &a;
    if (kl_event_init(&probe) != 0) UTEST_SKIP("no event loop");
    unsigned caps = kl_internal_event_caps(&probe);
    kl_event_close(&probe);
    if (caps & KL_EVENT_CAP_COMPLETION) UTEST_SKIP("readiness only: the wrapper has no completion ops");
    static KlHttpServer srv;
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1",
                               .event_provider = &refuse_listener_provider };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    int rc = kl_http_server_run(&srv);
    int port = kl_http_server_bound_port(&srv);
    KlError err = srv.last_error;
    kl_http_server_free(&srv);
    ASSERT_EQ(rc, -1);
    ASSERT_EQ(err, KL_ERR_EVENT_ADD);              /* it got past bind and listen */
    ASSERT_EQ(port, 0);                            /* was the bound port: published at the bind */
}

#ifndef KEEL_NO_COMPLETION   /* kl_comp_ops_builtin exists only with the completion axis */
/* The same on a completion loop, whose accept path is set up after the listener is registered:
 * the backend's accept priming fails (as IOCP's does when the AcceptEx lookup fails), so the run
 * returns -1 and the port stays 0. The built-in completion backend's table, with prime_accepts
 * refusing. Completion builds only (pollcomp, io_uring, IOCP). */
static KlCompletionOps g_refuse_prime_comp;
static int refuse_prime(struct KlEventCtx *ctx, KlSocketHandle listen_fd) {
    (void)ctx; (void)listen_fd;
    return -1;
}
static KlEventOps g_refuse_prime_ops;
static KlEventProvider g_refuse_prime_provider;

UTEST(server_integration, a_completion_start_whose_accept_setup_fails_publishes_no_port) {
    KlEventLoop probe;
    memset(&probe, 0, sizeof probe);
    KlAllocator a = kl_allocator_default();
    probe.alloc = &a;
    if (kl_event_init(&probe) != 0) UTEST_SKIP("no event loop");
    unsigned caps = kl_internal_event_caps(&probe);
    kl_event_close(&probe);
    if (!(caps & KL_EVENT_CAP_COMPLETION) || !kl_comp_ops_builtin())
        UTEST_SKIP("completion builds only");
    g_refuse_prime_comp = *kl_comp_ops_builtin();
    g_refuse_prime_comp.prime_accepts = refuse_prime;
    const KlEventOps ops = {
        kl_event_init_builtin, kl_event_add_builtin, kl_event_mod_builtin, kl_event_del_builtin,
        kl_event_wait_builtin, kl_event_close_builtin, kl_event_caps_builtin,
        kl_event_native_provider_builtin, &g_refuse_prime_comp,
    };
    g_refuse_prime_ops = ops;
    g_refuse_prime_provider.ops = &g_refuse_prime_ops;
    g_refuse_prime_provider.name = "refuse-prime";

    static KlHttpServer srv;
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1",
                               .event_provider = &g_refuse_prime_provider };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    int rc = kl_http_server_run(&srv);
    int port = kl_http_server_bound_port(&srv);
    kl_http_server_free(&srv);
    ASSERT_EQ(rc, -1);
    ASSERT_EQ(port, 0);                            /* was the bound port: published before the setup */
}
#endif /* !KEEL_NO_COMPLETION */

/* A long download that keeps moving is not an idle connection. On a completion loop a buffered
 * response is one send op until all of it is out (the engine re-posts partial sends itself), and the
 * idle clock only moved when the whole response completed: a download longer than read_timeout_ms
 * was cut off at read_timeout_ms however steadily the client read. Here the client reads 16 MiB in
 * 64 KiB steps, paced to take several times the 400 ms timeout, and must receive all of it. */
#define LD_BODY (16u * 1024u * 1024u)
static char *g_ld_body;
static void handle_long_download(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_status(res, 200);
    kl_http_response_body_borrow(res, g_ld_body, LD_BODY);
}

static KlHttpServer ld_srv;

UTEST(server_integration, a_long_steady_download_is_not_timed_out) {
    g_ld_body = malloc(LD_BODY);
    ASSERT_TRUE(g_ld_body != NULL);
    memset(g_ld_body, 'D', LD_BODY);
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 8, .read_timeout_ms = 400 };
    ASSERT_EQ(0, kl_http_server_init(&ld_srv, &cfg));
    kl_http_server_route(&ld_srv, "GET", "/dl", handle_long_download, NULL, NULL);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &ld_srv);
    wait_for_bind(&ld_srv);

    size_t body = 0;
    uint64_t start = kl_monotonic_ms();
    int fd = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (fd >= 0) {
        int rcv = 16 * 1024;
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, (const char *)&rcv, sizeof rcv);
        struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons((uint16_t)kl_http_server_bound_port(&ld_srv)) };
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            const char *rq = "GET /dl HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
            (void)kl_test_sockwrite(fd, rq, strlen(rq));
            static char chunk[64 * 1024];
            size_t total = 0, hdr = 0;
            for (;;) {
                if (kl_test_poll1(fd, 0, 3000) <= 0) break;
                kl_ssize_t n = kl_test_sockread(fd, chunk, sizeof chunk);
                if (n <= 0) break;
                if (hdr == 0) {                       /* the head arrives in the first read */
                    char *e = NULL;
                    for (kl_ssize_t i = 0; i + 3 < n; i++)
                        if (memcmp(chunk + i, "\r\n\r\n", 4) == 0) { e = chunk + i + 4; break; }
                    if (e) hdr = (size_t)(e - chunk);
                }
                total += (size_t)n;
                kl_test_sleep_ms(10);                 /* a slow but steady reader */
            }
            body = total > hdr ? total - hdr : 0;
        }
        kl_test_closesock(fd);
    }
    uint64_t took = kl_monotonic_ms() - start;
    kl_http_server_stop(&ld_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&ld_srv);
    free(g_ld_body);
    ASSERT_EQ(body, (size_t)LD_BODY);                 /* was (completion): cut off after ~400 ms */
    ASSERT_TRUE(took > 400);                          /* the download did outlast the timeout */
}

/* ── No new connection is served while draining ─────────────────────────────────────────────────
 * A graceful drain stops accepting. A completion loop once kept posting accepts (a released slot
 * re-armed the listener), so a client that connected during the drain was served and kept the drain
 * going. A drain now closes the listener (the connect is refused) and the idle keep-alive connection
 * (so the drain may already be over); either way a request on a connection made after the stop must
 * get no answer. */
static void handle_hi(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_json(res, 200, "{\"hi\":1}", 8);
}

UTEST(server_integration, no_new_connection_is_served_while_draining) {
    static KlHttpServer srv;
    KlHttpServerConfig cfg = { .port = 0, .drain_timeout_ms = 1500 };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/hi", handle_hi, NULL, NULL);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &srv);
    wait_for_bind(&srv);
    int port = kl_http_server_bound_port(&srv);

    int keep = connect_to(port);                           /* idle: keeps the drain open */
    char buf[1024];
    buf[0] = '\0';
    if (keep >= 0) {
        const char *rq = "GET /hi HTTP/1.1\r\nHost: x\r\n\r\n";
        (void)kl_test_sockwrite(keep, rq, strlen(rq));
        (void)read_one_response(keep, buf, sizeof buf, 2000);   /* answered; stays open */
    }
    int first_ok = strstr(buf, "200 OK") != NULL;

    kl_http_server_stop(&srv);                             /* the drain starts */
    kl_test_sleep_ms(200);
    char late[1024];
    late[0] = '\0';
    int fd = connect_to(port);                             /* refused: the drain closed the listener */
    if (fd >= 0) {
        const char *rq = "GET /hi HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        (void)read_response(fd, late, sizeof late, 800);
        kl_test_closesock(fd);
    }
    if (keep >= 0) kl_test_closesock(keep);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&srv);
    ASSERT_TRUE(first_ok);
    ASSERT_TRUE(strstr(late, "200 OK") == NULL);           /* was (completion): served */
}

/* ── A graceful drain is gateway-grade ──────────────────────────────────────────────────────────
 * A connection that has sent part of a request holds the drain (it is not idle). While it does: the
 * listener is closed, so a new connect is refused rather than left in a backlog; the loop does not
 * spin on a listen socket it no longer accepts from; kl_http_server_draining reports it. */
static void handle_own_conn(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_header(res, "connection", "close");
    kl_http_response_json(res, 200, "{}", 2);
}


static uint64_t drain_srv_start(KlHttpServer *srv, KlPlatThread *tid, int drain_ms) {
    KlHttpServerConfig cfg = { .port = 0, .drain_timeout_ms = drain_ms, .read_timeout_ms = 30000 };
    if (kl_http_server_init(srv, &cfg) != 0) return 0;
    kl_http_server_route(srv, "GET", "/hi", handle_hi, NULL, NULL);
    kl_http_server_route(srv, "GET", "/own", handle_own_conn, NULL, NULL);
    kl_internal_plat_thread_create(tid, server_thread_fn, srv);
    wait_for_bind(srv);
    return (uint64_t)kl_http_server_bound_port(srv);
}

UTEST(server_integration, a_drain_refuses_new_connections_and_does_not_spin) {
    static KlHttpServer srv;
    KlPlatThread tid;
    int port = (int)drain_srv_start(&srv, &tid, 3000);
    ASSERT_TRUE(port > 0);
    int holder = connect_to(port);
    ASSERT_TRUE(holder >= 0);
    (void)kl_test_sockwrite(holder, "GET /hi HTTP/1.1\r\n", 18);   /* a request in progress */
    kl_test_sleep_ms(100);
    EXPECT_EQ(0, kl_http_server_draining(&srv));

    kl_http_server_stop(&srv);
    kl_test_sleep_ms(150);                                       /* a loop tick has run */
    EXPECT_EQ(1, kl_http_server_draining(&srv));
    int late = connect_to(port);
    EXPECT_TRUE(late < 0);                                       /* refused, not queued */
    if (late >= 0) kl_test_closesock(late);
#if !defined(_WIN32)
    clock_t c0 = clock();
    kl_test_sleep_ms(500);
    double cpu_ms = (double)(clock() - c0) * 1000.0 / CLOCKS_PER_SEC;
    EXPECT_TRUE_MSG(cpu_ms < 250.0, "the drain spins on the event loop");
#endif
    uint64_t t0 = kl_monotonic_ms();
    kl_test_closesock(holder);                                   /* the last active connection goes */
    kl_internal_plat_thread_join(&tid);
    EXPECT_TRUE(kl_monotonic_ms() - t0 < 1500);                  /* well before the 3 s deadline */
    EXPECT_EQ(0, kl_http_server_draining(&srv));                 /* the drain is over: run returned */
    kl_http_server_free(&srv);
}

/* A request completed on an existing connection during the drain is answered, says
 * Connection: close, and its connection is closed after the response. */
UTEST(server_integration, a_request_finished_during_a_drain_gets_connection_close) {
    static KlHttpServer srv;
    KlPlatThread tid;
    int port = (int)drain_srv_start(&srv, &tid, 3000);
    ASSERT_TRUE(port > 0);
    int fd = connect_to(port);
    ASSERT_TRUE(fd >= 0);
    (void)kl_test_sockwrite(fd, "GET /hi HTTP/1.1\r\n", 18);
    kl_test_sleep_ms(100);
    kl_http_server_stop(&srv);
    kl_test_sleep_ms(150);
    uint64_t t0 = kl_monotonic_ms();
    (void)kl_test_sockwrite(fd, "Host: x\r\n\r\n", 11);
    char buf[2048];
    buf[0] = '\0';
    (void)read_one_response(fd, buf, sizeof buf, 2000);
    char b;
    int closed = kl_test_poll1(fd, 0, 2000) > 0 && kl_test_sockread(fd, &b, 1) == 0;   /* then EOF */
    kl_test_closesock(fd);
    kl_internal_plat_thread_join(&tid);
    EXPECT_TRUE(strstr(buf, "200 OK") != NULL);
    EXPECT_TRUE(strstr(buf, "Connection: close\r\n") != NULL);
    EXPECT_TRUE(strstr(buf, "keep-alive") == NULL);
    EXPECT_TRUE(closed);
    EXPECT_TRUE_MSG(kl_monotonic_ms() - t0 < 1500, "the drain did not end once the response was out");
    kl_http_server_free(&srv);
}

/* An idle keep-alive connection (answered, waiting for its next request) does not hold the drain:
 * it is closed at once, and run returns long before the deadline. */
UTEST(server_integration, a_drain_closes_idle_keep_alive_connections) {
    static KlHttpServer srv;
    KlPlatThread tid;
    int port = (int)drain_srv_start(&srv, &tid, 3000);
    ASSERT_TRUE(port > 0);
    int keep = connect_to(port);
    ASSERT_TRUE(keep >= 0);
    const char *rq = "GET /hi HTTP/1.1\r\nHost: x\r\n\r\n";
    (void)kl_test_sockwrite(keep, rq, strlen(rq));
    char buf[1024];
    buf[0] = '\0';
    (void)read_one_response(keep, buf, sizeof buf, 2000);
    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);
    ASSERT_TRUE(strstr(buf, "keep-alive") != NULL);              /* kept open before the drain */

    uint64_t t0 = kl_monotonic_ms();
    kl_http_server_stop(&srv);
    kl_internal_plat_thread_join(&tid);
    EXPECT_TRUE_MSG(kl_monotonic_ms() - t0 < 750, "an idle keep-alive connection held the drain");
    char b;
    int readable = kl_test_poll1(keep, 0, 2000) > 0;             /* never block: a failure must not hang */
    EXPECT_TRUE(readable);
    if (readable) EXPECT_EQ(0, (int)kl_test_sockread(keep, &b, 1));   /* the server closed it */
    kl_test_closesock(keep);
    kl_http_server_free(&srv);
}

/* A connection accepted before the drain whose first request had not arrived yet is not an idle
 * keep-alive connection: its request is still served (with Connection: close). */
UTEST(server_integration, a_drain_serves_the_first_request_of_a_new_connection) {
    static KlHttpServer srv;
    KlPlatThread tid;
    int port = (int)drain_srv_start(&srv, &tid, 3000);
    ASSERT_TRUE(port > 0);
    int fd = connect_to(port);
    ASSERT_TRUE(fd >= 0);
    kl_test_sleep_ms(100);                                       /* accepted, nothing sent yet */
    kl_http_server_stop(&srv);
    kl_test_sleep_ms(150);                                       /* the drain has started */
    const char *rq = "GET /hi HTTP/1.1\r\nHost: x\r\n\r\n";
    (void)kl_test_sockwrite(fd, rq, strlen(rq));
    char buf[2048];
    buf[0] = '\0';
    (void)read_one_response(fd, buf, sizeof buf, 2000);
    kl_test_closesock(fd);
    kl_internal_plat_thread_join(&tid);
    EXPECT_TRUE(strstr(buf, "200 OK") != NULL);
    EXPECT_TRUE(strstr(buf, "Connection: close\r\n") != NULL);
    kl_http_server_free(&srv);
}

/* A handler that sets its own Connection header during a drain gets exactly that header, not a
 * second one from the server. */
UTEST(server_integration, a_drain_does_not_duplicate_a_handler_connection_header) {
    static KlHttpServer srv;
    KlPlatThread tid;
    int port = (int)drain_srv_start(&srv, &tid, 3000);
    ASSERT_TRUE(port > 0);
    int fd = connect_to(port);
    ASSERT_TRUE(fd >= 0);
    (void)kl_test_sockwrite(fd, "GET /own HTTP/1.1\r\n", 19);   /* not idle: holds the drain */
    kl_test_sleep_ms(100);
    kl_http_server_stop(&srv);
    kl_test_sleep_ms(150);
    (void)kl_test_sockwrite(fd, "Host: x\r\n\r\n", 11);
    char buf[2048];
    buf[0] = '\0';
    (void)read_one_response(fd, buf, sizeof buf, 2000);
    kl_test_closesock(fd);
    kl_internal_plat_thread_join(&tid);
    EXPECT_TRUE(strstr(buf, "200 OK") != NULL);
    int n = 0;
    for (const char *p = buf; (p = strstr(p, "onnection:")) != NULL; p++) n++;
    EXPECT_EQ(1, n);
    kl_http_server_free(&srv);
}

/* The drain deadline bounds the loop's wait: run returns close to it, not up to a second late. */
UTEST(server_integration, a_drain_ends_at_its_deadline) {
    static KlHttpServer srv;
    KlPlatThread tid;
    int port = (int)drain_srv_start(&srv, &tid, 400);
    ASSERT_TRUE(port > 0);
    int holder = connect_to(port);
    ASSERT_TRUE(holder >= 0);
    (void)kl_test_sockwrite(holder, "GET /hi HTTP/1.1\r\n", 18);   /* never finished */
    kl_test_sleep_ms(100);
    uint64_t t0 = kl_monotonic_ms();
    kl_http_server_stop(&srv);
    kl_internal_plat_thread_join(&tid);
    uint64_t took = kl_monotonic_ms() - t0;
    EXPECT_TRUE(took >= 350);
    EXPECT_TRUE_MSG(took < 1000, "the drain overran its deadline");
    kl_test_closesock(holder);
    kl_http_server_free(&srv);
}

/* ── A server runs once per init ────────────────────────────────────────────────────────────────
 * A second kl_http_server_run after a plain stop returns -1 (KL_ERR_INVALID_ARG) at once, opening
 * no second listener: the first one (kept until free) is still the server's. Run on a thread so an
 * unenforced contract shows up as a failed expectation (it would serve on a new listener) rather
 * than a hung suite. */
typedef struct { KlHttpServer *srv; int rc; int done; } RerunArg;
static void rerun_thread_fn(void *arg) {
    RerunArg *r = arg;
    r->rc = kl_http_server_run(r->srv);
    kl_atomic_store_int(&r->done, 1);
}

UTEST(server_integration, a_second_run_is_refused_and_opens_no_listener) {
    static KlHttpServer srv;
    KlHttpServerConfig cfg = { .bind_addr = "127.0.0.1", .port = 0 };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &srv);
    wait_for_bind(&srv);
    ASSERT_TRUE(kl_http_server_bound_port(&srv) > 0);
    kl_http_server_stop(&srv);                                   /* no drain: listener kept until free */
    kl_internal_plat_thread_join(&tid);
    KlSocketHandle first_listener = srv.listen_fd;
    int first_port = kl_http_server_bound_port(&srv);

    RerunArg r = { &srv, -2, 0 };
    kl_internal_plat_thread_create(&tid, rerun_thread_fn, &r);
    for (int i = 0; i < 100 && !kl_atomic_load_int(&r.done); i++) kl_test_sleep_ms(10);
    int returned = kl_atomic_load_int(&r.done);
    KlSocketHandle second_listener = srv.listen_fd;
    if (!returned) kl_http_server_stop(&srv);                    /* unenforced: it is serving again */
    kl_internal_plat_thread_join(&tid);

    EXPECT_TRUE(returned);
    EXPECT_EQ(-1, r.rc);
    EXPECT_EQ(KL_ERR_INVALID_ARG, srv.last_error);
    EXPECT_TRUE(second_listener == first_listener);              /* no new listener was opened */
    EXPECT_EQ(first_port, kl_http_server_bound_port(&srv));
    EXPECT_EQ(0, kl_http_server_draining(&srv));
    kl_http_server_free(&srv);
}

/* A stop requested before the run starts (a SIGTERM during startup) is honoured: the run returns 0
 * at once and never listens, with and without a graceful drain configured. It used to be overwritten
 * by the run's own `running = 1` and the server ran on. */
static void early_stop_case(int *utest_result, int drain_ms) {
    static KlHttpServer srv;
    KlHttpServerConfig cfg = { .bind_addr = "127.0.0.1", .port = 0, .drain_timeout_ms = drain_ms };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_stop(&srv);                                   /* before kl_http_server_run */
    RerunArg r = { &srv, -2, 0 };
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, rerun_thread_fn, &r);
    for (int i = 0; i < 100 && !kl_atomic_load_int(&r.done); i++) kl_test_sleep_ms(10);
    int returned = kl_atomic_load_int(&r.done);
    if (!returned) kl_http_server_stop(&srv);                    /* lost stop: it is serving */
    kl_internal_plat_thread_join(&tid);
    EXPECT_TRUE(returned);
    EXPECT_EQ(0, r.rc);
    EXPECT_EQ(0, kl_http_server_bound_port(&srv));                                /* never bound */
    EXPECT_EQ(0, kl_http_server_draining(&srv));
    kl_http_server_free(&srv);
}
UTEST(server_integration, a_stop_before_run_is_honoured) { early_stop_case(utest_result, 0); }
UTEST(server_integration, a_stop_before_run_is_honoured_with_a_drain) { early_stop_case(utest_result, 500); }

UTEST_MAIN();
