#include "utest.h"
#include <keel/keel.h>
#include <keel/tls.h>
#include <keel/async.h>
#include "net_compat.h"
#include "mock_tls.h"   /* shared identity TLS mock: completion-capable (feed_input/drain_output) */
#include <string.h>
#include "platform_thread.h"   /* Keel PAL threads: portable to MSVC */
#include "../../../src/event_caps.h"   /* kl_internal_event_caps: is the server a completion loop? */
#include "../../../src/protocols/http/http_conn_internal.h"   /* white-box: the pool's free list */
#include <errno.h>

/* The passthrough TLS mock (identity, no crypto) now lives in tests/mock_tls.h and implements
 * the completion-mode ops too (feed_input/drain_output), so this suite runs over the completion
 * backend as well as readiness. The factory is mock_tls_create. */

/* ── Helpers ────────────────────────────────────────────────────────── */

static void handle_hello(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_json(res, 200, "{\"ok\":true}", 11);
}

static void wait_for_bind(KlHttpServer *s) {
    for (int i = 0; i < 200 && kl_http_server_bound_port(s) == 0; i++) kl_test_sleep_ms(10);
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

/* As connect_to, with a 4 KiB receive buffer set BEFORE connecting, so the window the peer sees
 * is small from the start: a client that then never reads stops the server's sends quickly. */
static int connect_small_rcvbuf(int port) {
    int fd = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int rcv = 4096;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, (const char *)&rcv, sizeof rcv);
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

static kl_ssize_t read_response(int fd, char *buf, size_t buflen, int timeout_ms) {
    kl_ssize_t total = 0;
    while (total < (kl_ssize_t)buflen - 1) {
        int pr = kl_test_poll1(fd, 0, timeout_ms);
        if (pr <= 0) break;
        kl_ssize_t n = kl_test_sockread(fd, buf + total, buflen - (size_t)total - 1);
        if (n <= 0) break;
        total += n;
    }
    buf[total] = '\0';
    return total;
}

static kl_ssize_t read_one_response(int fd, char *buf, size_t buflen, int timeout_ms) {
    kl_ssize_t total = 0;
    while (total < (kl_ssize_t)buflen - 1) {
        int pr = kl_test_poll1(fd, 0, timeout_ms);
        if (pr <= 0) break;
        kl_ssize_t n = kl_test_sockread(fd, buf + total, buflen - (size_t)total - 1);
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

/* ═══════════════════════════════════════════════════════════════════
 * Tests
 * ═══════════════════════════════════════════════════════════════════ */

UTEST(tls_integration, hello_request) {
    KlTlsConfig tls_cfg = {
        .ctx     = NULL,
        .factory = mock_tls_create,
    };
    KlHttpServerConfig cfg = {
        .port = 0,
        .tls  = &tls_cfg,
    };
    KlHttpServer srv;
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/hello", handle_hello, NULL, NULL);

    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &srv);
    wait_for_bind(&srv);
    ASSERT_TRUE(kl_http_server_bound_port(&srv) > 0);
    int port = kl_http_server_bound_port(&srv);

    /* Connect and send plain HTTP: passthrough TLS is transparent */
    int fd = connect_to(port);
    ASSERT_TRUE(fd >= 0);

    const char *req = "GET /hello HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    kl_test_sockwrite(fd, req, strlen(req));

    char buf[2048];
    read_response(fd, buf, sizeof(buf), 2000);
    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);
    ASSERT_TRUE(strstr(buf, "{\"ok\":true}") != NULL);

    kl_test_closesock(fd);
    kl_http_server_stop(&srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&srv);
}

UTEST(tls_integration, keep_alive) {
    KlTlsConfig tls_cfg = {
        .ctx     = NULL,
        .factory = mock_tls_create,
    };
    KlHttpServerConfig cfg = {
        .port = 0,
        .tls  = &tls_cfg,
    };
    KlHttpServer srv;
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/hello", handle_hello, NULL, NULL);

    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &srv);
    wait_for_bind(&srv);
    int port = kl_http_server_bound_port(&srv);

    int fd = connect_to(port);
    ASSERT_TRUE(fd >= 0);

    /* First request (keep-alive) */
    const char *req1 = "GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n";
    kl_test_sockwrite(fd, req1, strlen(req1));

    char buf[2048];
    read_one_response(fd, buf, sizeof(buf), 2000);
    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);
    ASSERT_TRUE(strstr(buf, "{\"ok\":true}") != NULL);

    /* Second request on same connection (tests TLS reset()) */
    const char *req2 = "GET /hello HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    kl_test_sockwrite(fd, req2, strlen(req2));

    read_response(fd, buf, sizeof(buf), 2000);
    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);
    ASSERT_TRUE(strstr(buf, "{\"ok\":true}") != NULL);

    kl_test_closesock(fd);
    kl_http_server_stop(&srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&srv);
}

UTEST(tls_integration, concurrent) {
    KlTlsConfig tls_cfg = {
        .ctx     = NULL,
        .factory = mock_tls_create,
    };
    KlHttpServerConfig cfg = {
        .port = 0,
        .tls  = &tls_cfg,
    };
    KlHttpServer srv;
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/hello", handle_hello, NULL, NULL);

    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &srv);
    wait_for_bind(&srv);
    int port = kl_http_server_bound_port(&srv);

    /* 3 concurrent TLS connections */
    int fds[3];
    for (int i = 0; i < 3; i++) {
        fds[i] = connect_to(port);
        ASSERT_TRUE(fds[i] >= 0);
    }

    const char *req = "GET /hello HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    for (int i = 0; i < 3; i++) {
        kl_test_sockwrite(fds[i], req, strlen(req));
    }

    for (int i = 0; i < 3; i++) {
        char buf[2048];
        read_response(fds[i], buf, sizeof(buf), 2000);
        ASSERT_TRUE_MSG(strstr(buf, "200 OK") != NULL,
                         "TLS connection %d should get 200 OK");
        ASSERT_TRUE_MSG(strstr(buf, "{\"ok\":true}") != NULL,
                         "TLS connection %d should have correct body");
        kl_test_closesock(fds[i]);
    }

    kl_http_server_stop(&srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&srv);
}

/* ── A TLS record split across reads ────────────────────────────────────
 * On a real network a TLS record often spans several TCP segments, so a readable event can arrive
 * with only part of a record: the engine takes the bytes and read() returns 0, WANT_READ. That is
 * not end of stream (the KlTls contract: 0 = WANT_READ, -1 = error or closed). The server must
 * wait for the rest, in the header phase and in the body phase. mock_tls_split_record simulates
 * the split (socket mode only, so this exercises the readiness transport). */

static void handle_echo_body(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    KlHttpBufReader *br = (KlHttpBufReader *)req->body_reader;
    kl_http_response_status(res, 200);
    if (br && br->len > 0)
        (void)kl_http_response_body_copy(res, br->data, br->len);
}

static KlHttpServer split_srv;

/* Send `req` in two writes split at `cut`, with the server told the record ends at the end of
 * the request; returns the response. */
static void split_round_trip(int port, const char *req, size_t cut, char *buf, size_t cap) {
    buf[0] = '\0';
    int fd = connect_to(port);
    if (fd < 0) return;
    (void)kl_test_sockwrite(fd, req, cut);
    kl_test_sleep_ms(150);                    /* the server sees the first part on its own */
    (void)kl_test_sockwrite(fd, req + cut, strlen(req) - cut);
    read_response(fd, buf, cap, 3000);
    kl_test_closesock(fd);
}

UTEST(tls_integration, record_split_in_headers_waits_for_the_rest) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .tls = &tls_cfg };
    ASSERT_EQ(0, kl_http_server_init(&split_srv, &cfg));
    kl_http_server_route(&split_srv, "GET", "/hello", handle_hello, NULL, NULL);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &split_srv);
    wait_for_bind(&split_srv);

    static char buf[2048];
    const char *req = "GET /hello HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    kl_atomic_store_int(&mock_tls_split_after, (int)(0));
    kl_atomic_store_int(&mock_tls_split_record, (int)(strlen(req)));
    split_round_trip(kl_http_server_bound_port(&split_srv), req, 20, buf, sizeof buf);
    kl_atomic_store_int(&mock_tls_split_record, (int)(0));

    kl_http_server_stop(&split_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&split_srv);
    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);
}

UTEST(tls_integration, record_split_in_body_waits_for_the_rest) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .tls = &tls_cfg };
    ASSERT_EQ(0, kl_http_server_init(&split_srv, &cfg));
    kl_http_server_route(&split_srv, "POST", "/echo", handle_echo_body,
                         (void *)(size_t)(64 * 1024), kl_http_body_reader_buffer);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &split_srv);
    wait_for_bind(&split_srv);

    static char buf[2048];
    const char *hdrs = "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 10\r\n"
                       "Connection: close\r\n\r\n";
    static char req[256];
    snprintf(req, sizeof req, "%s0123456789", hdrs);
    kl_atomic_store_int(&mock_tls_split_after, (int)(strlen(hdrs)));       /* the headers arrive whole; the body record splits */
    kl_atomic_store_int(&mock_tls_split_record, (int)(10));
    /* headers alone first, then half the body, then the rest */
    int fd = connect_to(kl_http_server_bound_port(&split_srv));
    buf[0] = '\0';
    if (fd >= 0) {
        (void)kl_test_sockwrite(fd, req, strlen(hdrs));
        kl_test_sleep_ms(150);
        (void)kl_test_sockwrite(fd, req + strlen(hdrs), 4);
        kl_test_sleep_ms(150);
        (void)kl_test_sockwrite(fd, req + strlen(hdrs) + 4, 6);
        read_response(fd, buf, sizeof buf, 3000);
        kl_test_closesock(fd);
    }
    kl_atomic_store_int(&mock_tls_split_record, (int)(0));
    kl_atomic_store_int(&mock_tls_split_after, (int)(0));

    kl_http_server_stop(&split_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&split_srv);
    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);
    ASSERT_TRUE(strstr(buf, "0123456789") != NULL);
}

/* A paused body stays paused over TLS. The completion TLS drive posted the next receive whatever the
 * pause state, so kl_http_request_pause_body had no effect on HTTPS uploads on IOCP or io_uring:
 * every later chunk still reached on_data. */
typedef struct { KlHttpBodyReader base; KlAllocator *alloc; const KlHttpRequest *req; } TlsPauseReader;
static int g_tls_pause_calls;
static int tls_pause_on_data(KlHttpBodyReader *self, const char *data, size_t len) {
    (void)data; (void)len;
    g_tls_pause_calls++;
    kl_http_request_pause_body(((TlsPauseReader *)self)->req);
    return 0;
}
static void tls_pause_noop(KlHttpBodyReader *self) { (void)self; }
static void tls_pause_destroy(KlHttpBodyReader *self) {
    TlsPauseReader *r = (TlsPauseReader *)self;
    kl_free(r->alloc, r, sizeof(*r));
}
static KlHttpBodyReader *tls_pause_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    (void)ud;
    TlsPauseReader *r = kl_malloc(alloc, sizeof(*r));
    if (!r) return NULL;
    memset(r, 0, sizeof(*r));
    r->base.on_data = tls_pause_on_data;
    r->base.on_complete = tls_pause_noop;
    r->base.on_error = tls_pause_noop;
    r->base.destroy = tls_pause_destroy;
    r->alloc = alloc;
    r->req = req;
    return &r->base;
}
static void handle_never(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_status(res, 200);
}
static KlHttpServer pause_tls_srv;

UTEST(tls_integration, paused_body_stays_paused) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .tls = &tls_cfg, .body_timeout_ms = 10000 };
    ASSERT_EQ(0, kl_http_server_init(&pause_tls_srv, &cfg));
    kl_http_server_route(&pause_tls_srv, "POST", "/pause", handle_never, NULL, tls_pause_factory);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &pause_tls_srv);
    wait_for_bind(&pause_tls_srv);

    g_tls_pause_calls = 0;
    const char *h = "POST /pause HTTP/1.1\r\nHost: localhost\r\nContent-Length: 30\r\n\r\n";
    int fd = connect_to(kl_http_server_bound_port(&pause_tls_srv));
    if (fd >= 0) {
        (void)kl_test_sockwrite(fd, h, strlen(h));
        for (int i = 0; i < 3; i++) {                      /* three separate chunks */
            kl_test_sleep_ms(150);
            (void)kl_test_sockwrite(fd, "0123456789", 10);
        }
        kl_test_sleep_ms(300);                             /* time for any wrongly read chunk */
    }
    kl_http_server_stop(&pause_tls_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&pause_tls_srv);
    if (fd >= 0) kl_test_closesock(fd);
    ASSERT_EQ(g_tls_pause_calls, 1);                       /* was (completion): 3, the pause ignored */
}

/* ── TLS output on a completion loop never blocks the loop ─────────────────────────────────
 * On a completion loop TLS ciphertext was pushed with a synchronous send on the loop thread. A
 * client that stops reading a large TLS response then stalled EVERY connection on the loop: for
 * 30 s per stall on pollcomp (a bounded poll), indefinitely on IOCP and io_uring (accepted sockets
 * are blocking there). Another client's request must be answered meanwhile. Readiness loops already
 * use WRITE interest, so they pass either way. */
#define TQ_CHUNK  (64 * 1024)
#define TQ_CHUNKS 64                                       /* 4 MiB of payload */
static void handle_tq_bigstream(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    if (kl_http_response_begin_stream(res, 200, &w, &wc) < 0) return;
    static char chunk[TQ_CHUNK];
    memset(chunk, 'T', sizeof chunk);
    for (int i = 0; i < TQ_CHUNKS; i++) w(wc, chunk, sizeof chunk);
    kl_http_response_end_stream(res);
}
static KlHttpServer tq_srv;

UTEST(tls_integration, a_stalled_reader_does_not_block_other_connections) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .tls = &tls_cfg, .max_connections = 8 };
    ASSERT_EQ(0, kl_http_server_init(&tq_srv, &cfg));
    kl_http_server_route(&tq_srv, "GET", "/big", handle_tq_bigstream, NULL, NULL);
    kl_http_server_route(&tq_srv, "GET", "/hello", handle_hello, NULL, NULL);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &tq_srv);
    wait_for_bind(&tq_srv);
    int port = kl_http_server_bound_port(&tq_srv);

    int a = connect_to(port);                              /* asks for 4 MiB, then reads nothing */
    if (a >= 0) {
        int rcv = 4096;
        (void)setsockopt(a, SOL_SOCKET, SO_RCVBUF, (const char *)&rcv, sizeof rcv);
        const char *rq = "GET /big HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(a, rq, strlen(rq));
    }
    kl_test_sleep_ms(300);                                 /* the server is now stuck on A, or not */

    char buf[1024];
    buf[0] = '\0';
    int b = connect_to(port);
    if (b >= 0) {
        const char *rq = "GET /hello HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(b, rq, strlen(rq));
        read_response(b, buf, sizeof buf, 2000);
        kl_test_closesock(b);
    }
    if (a >= 0) kl_test_closesock(a);                      /* unblocks a loop stuck on A */
    kl_http_server_stop(&tq_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&tq_srv);
    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);            /* was (completion): no answer in 2 s */
}

/* A request rejected on a TLS completion connection gets its response. The rejection wrote the 413
 * through the TLS engine (on a completion loop, into its output ring) and then half-closed the
 * socket for the drain without sending that ring: the client saw FIN and no status. */
static KlHttpServer tq_rej_srv;

UTEST(tls_integration, a_rejected_upload_gets_its_413) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .tls = &tls_cfg };
    ASSERT_EQ(0, kl_http_server_init(&tq_rej_srv, &cfg));
    kl_http_server_route(&tq_rej_srv, "POST", "/up", handle_hello,
                         (void *)(size_t)1024, kl_http_body_reader_buffer);   /* a 1 KiB reader */
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &tq_rej_srv);
    wait_for_bind(&tq_rej_srv);

    char buf[2048];
    buf[0] = '\0';
    int fd = connect_to(kl_http_server_bound_port(&tq_rej_srv));
    if (fd >= 0) {
        const char *h = "POST /up HTTP/1.1\r\nHost: x\r\nContent-Length: 20000\r\n\r\n";
        (void)kl_test_sockwrite(fd, h, strlen(h));
        static char body[20000];
        memset(body, 'b', sizeof body);
        (void)kl_test_sockwrite(fd, body, sizeof body);    /* the declared body, no more */
        read_response(fd, buf, sizeof buf, 2000);
        kl_test_closesock(fd);
    }
    kl_http_server_stop(&tq_rej_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&tq_rej_srv);
    ASSERT_TRUE(strstr(buf, "413") != NULL);               /* was (completion + TLS): FIN, no status */
}

/* A connection that is waiting for its output to go before it closes is still timed out. A TLS
 * response with Connection: close leaves it closing once the output queue is empty, a state the
 * idle sweep skipped, so a client that never reads held the slot for good: with one slot, nobody
 * else was served again. (IOCP over loopback takes even a 16 MiB send whole, so this shows on the
 * POSIX completion backends, whose sends stop at a peer that does not read.) */
static KlHttpServer tq_hold_srv;
static void handle_tq_hugestream(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    if (kl_http_response_begin_stream(res, 200, &w, &wc) < 0) return;
    static char chunk[TQ_CHUNK];
    memset(chunk, 'H', sizeof chunk);
    for (int i = 0; i < 4 * TQ_CHUNKS; i++) w(wc, chunk, sizeof chunk);   /* 16 MiB */
    kl_http_response_end_stream(res);
}

UTEST(tls_integration, a_client_that_never_reads_does_not_hold_its_slot) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .tls = &tls_cfg, .max_connections = 1,
                               .read_timeout_ms = 300 };
    ASSERT_EQ(0, kl_http_server_init(&tq_hold_srv, &cfg));
    kl_http_server_route(&tq_hold_srv, "GET", "/big", handle_tq_hugestream, NULL, NULL);
    kl_http_server_route(&tq_hold_srv, "GET", "/hello", handle_hello, NULL, NULL);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &tq_hold_srv);
    wait_for_bind(&tq_hold_srv);
    int port = kl_http_server_bound_port(&tq_hold_srv);

    int a = connect_small_rcvbuf(port);                    /* asks for 16 MiB, never reads */
    if (a >= 0) {
        const char *rq = "GET /big HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(a, rq, strlen(rq));
    }
    kl_test_sleep_ms(1500);                                /* well past the 300 ms idle timeout */

    char buf[1024];
    buf[0] = '\0';
    int b = connect_to(port);
    if (b >= 0) {
        const char *rq = "GET /hello HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(b, rq, strlen(rq));
        read_response(b, buf, sizeof buf, 2000);
        kl_test_closesock(b);
    }
    if (a >= 0) kl_test_closesock(a);
    kl_http_server_stop(&tq_hold_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&tq_hold_srv);
    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);            /* was (completion + TLS): never served */
}

/* Input the engine already holds is read before the network is asked for more. A real engine hands
 * out one record per read, so headers and body that came in one receive come out over several reads;
 * once the headers were parsed, the body read posted a network receive and left the rest of the body
 * in the engine, waiting for bytes the client had already sent. mock_tls_read_max hands out 48 bytes
 * per read. */
static KlHttpServer tq_rec_srv;

UTEST(tls_integration, a_body_that_came_with_its_headers_is_not_left_in_the_engine) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .tls = &tls_cfg };
    ASSERT_EQ(0, kl_http_server_init(&tq_rec_srv, &cfg));
    kl_http_server_route(&tq_rec_srv, "POST", "/echo", handle_echo_body,
                         (void *)(size_t)4096, kl_http_body_reader_buffer);
    mock_tls_read_max = 48;
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &tq_rec_srv);
    wait_for_bind(&tq_rec_srv);

    char buf[4096];
    buf[0] = '\0';
    int fd = connect_to(kl_http_server_bound_port(&tq_rec_srv));
    if (fd >= 0) {
        static char rq[2048];
        int hl = snprintf(rq, sizeof rq,
                          "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 1000\r\n"
                          "Connection: close\r\n\r\n");
        memset(rq + hl, 'e', 1000);
        (void)kl_test_sockwrite(fd, rq, (size_t)hl + 1000);   /* headers and body in one write */
        read_response(fd, buf, sizeof buf, 1500);
        kl_test_closesock(fd);
    }
    kl_http_server_stop(&tq_rec_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&tq_rec_srv);
    mock_tls_read_max = 0;
    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);            /* was (completion + TLS): no answer */
}

/* A body the engine still holds after the header read is read on, without the socket. The header
 * read takes at most the free read buffer, so a real engine (OpenSSL, mbedTLS) hands out part of a
 * record that carried headers and body and keeps the rest decrypted (pending() > 0). The socket has
 * nothing more to report, so after the dispatch moved to the body phase nothing read that rest and
 * the request ended in 408. mock_tls_split_record gathers the whole request as one record, larger
 * than the read buffer (socket mode: the readiness transport). */
static KlHttpServer tq_hold_body_srv;

static void tls_big_request(char *rq, size_t cap, const char *path, size_t body, size_t *len) {
    int hl = snprintf(rq, cap, "POST %s HTTP/1.1\r\nHost: x\r\nContent-Length: %zu\r\n"
                               "Connection: close\r\n\r\n", path, body);
    memset(rq + hl, 'e', body);
    *len = (size_t)hl + body;
}

UTEST(tls_integration, a_body_held_in_the_engine_after_the_header_read_is_read_on) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .tls = &tls_cfg, .read_timeout_ms = 800 };
    ASSERT_EQ(0, kl_http_server_init(&tq_hold_body_srv, &cfg));
    kl_http_server_route(&tq_hold_body_srv, "POST", "/echo", handle_echo_body,
                         (void *)(size_t)(64 * 1024), kl_http_body_reader_buffer);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &tq_hold_body_srv);
    wait_for_bind(&tq_hold_body_srv);

    static char rq[16384];
    static char buf[16384];
    size_t len = 0;
    tls_big_request(rq, sizeof rq, "/echo", 12000, &len);
    buf[0] = '\0';
    kl_atomic_store_int(&mock_tls_split_after, (int)(0));
    kl_atomic_store_int(&mock_tls_split_record, (int)(len));                           /* one record, more than the 8 KiB buffer */
    int fd = connect_to(kl_http_server_bound_port(&tq_hold_body_srv));
    if (fd >= 0) {
        (void)kl_test_sockwrite(fd, rq, len);
        read_one_response(fd, buf, sizeof buf, 2500);
        kl_test_closesock(fd);
    }
    kl_atomic_store_int(&mock_tls_split_record, (int)(0));
    kl_http_server_stop(&tq_hold_body_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&tq_hold_body_srv);
    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);            /* was (readiness): 408 */
    ASSERT_TRUE(strstr(buf, "Content-Length: 12000") != NULL);
}

/* The same after a streaming-async handler suspended at dispatch and its resume awaits the body:
 * the bytes read with the headers are fed, and the rest of the record, still in the engine, must be
 * read on too rather than wait for a socket readiness that never comes. */
static KlHttpServer tq_hold_async_srv;
static KlAsyncOp tq_hold_op;
static KlAsyncToken tq_hold_op_tok;
static KlHttpRequest *tq_hold_req;
static size_t tq_hold_got;

typedef struct { KlHttpBodyReader base; KlAllocator *alloc; } TqHoldReader;

static int tq_hold_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    (void)self; (void)d;
    tq_hold_got += n;
    return 0;
}
static void tq_hold_on_complete(KlHttpBodyReader *self) {
    (void)self;
    char out[64];
    int n = snprintf(out, sizeof out, "got=%zu", tq_hold_got);
    KlHttpResponse *res = kl_http_conn_response(kl_http_request_conn(tq_hold_req));
    kl_http_response_status(res, 200);
    (void)kl_http_response_body_copy(res, out, (size_t)n);
    kl_http_request_send_response(tq_hold_req);
}
static void tq_hold_noop(KlHttpBodyReader *self) { (void)self; }
static void tq_hold_destroy(KlHttpBodyReader *self) {
    TqHoldReader *r = (TqHoldReader *)self;
    kl_free(r->alloc, r, sizeof *r);
}
static KlHttpBodyReader *tq_hold_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    (void)req; (void)ud;
    TqHoldReader *r = kl_malloc(alloc, sizeof *r);
    if (!r) return NULL;
    memset(r, 0, sizeof *r);
    r->base.on_data = tq_hold_on_data;
    r->base.on_complete = tq_hold_on_complete;
    r->base.on_error = tq_hold_noop;
    r->base.destroy = tq_hold_destroy;
    r->alloc = alloc;
    return &r->base;
}
static void tq_hold_resume(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    kl_http_request_await_body(tq_hold_req);
}
static void tq_hold_timer(void *ud) {
    (void)ud;
    kl_async_complete(&tq_hold_async_srv, tq_hold_op_tok);
}
static void handle_tq_hold(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    tq_hold_req = req;
    tq_hold_got = 0;
    memset(&tq_hold_op, 0, sizeof tq_hold_op);
    tq_hold_op.on_resume = tq_hold_resume;
    if (kl_async_suspend(&tq_hold_async_srv, kl_http_request_conn(req), &tq_hold_op, &tq_hold_op_tok) < 0) return;
    (void)kl_timer_add(kl_http_server_event_ctx(&tq_hold_async_srv), 50, tq_hold_timer, NULL);
}

UTEST(tls_integration, a_body_held_in_the_engine_is_read_on_after_an_async_resume) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .tls = &tls_cfg, .read_timeout_ms = 800 };
    ASSERT_EQ(0, kl_http_server_init(&tq_hold_async_srv, &cfg));
    kl_http_server_route_streaming_async(&tq_hold_async_srv, "POST", "/aw", handle_tq_hold, NULL,
                                         tq_hold_factory);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &tq_hold_async_srv);
    wait_for_bind(&tq_hold_async_srv);

    static char rq[16384];
    static char buf[2048];
    size_t len = 0;
    tls_big_request(rq, sizeof rq, "/aw", 12000, &len);
    buf[0] = '\0';
    kl_atomic_store_int(&mock_tls_split_after, (int)(0));
    kl_atomic_store_int(&mock_tls_split_record, (int)(len));
    int fd = connect_to(kl_http_server_bound_port(&tq_hold_async_srv));
    if (fd >= 0) {
        (void)kl_test_sockwrite(fd, rq, len);
        read_response(fd, buf, sizeof buf, 2500);
        kl_test_closesock(fd);
    }
    kl_atomic_store_int(&mock_tls_split_record, (int)(0));
    kl_http_server_stop(&tq_hold_async_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&tq_hold_async_srv);
    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);            /* was (readiness): 408 */
    ASSERT_TRUE(strstr(buf, "got=12000") != NULL);
}

/* A body read paused by on_data still takes the rest of the record the engine holds. The reader
 * pauses on its first chunk (fed from the bytes read with the headers) and a timer resumes it
 * later. The rest of the decrypted record is still taken off the engine (and kept for the resume,
 * since the pause stops the reader's callbacks), as the socket will not report it again. Left in the
 * engine, the resume re-armed READ on a socket with nothing to report and the request ended in 408. */
static KlHttpServer tq_pause_srv;
static const KlHttpRequest *tq_pause_req;
static size_t tq_pause_got;
static int tq_pause_paused;
static int tq_pause_done;

static void tq_pause_resume_timer(void *ud) {
    (void)ud;
    if (!tq_pause_done && tq_pause_req) kl_http_request_resume_body(tq_pause_req);
}
static int tq_pause_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    (void)self; (void)d;
    tq_pause_got += n;
    if (!tq_pause_paused) {
        tq_pause_paused = 1;
        kl_http_request_pause_body(tq_pause_req);
        (void)kl_timer_add(kl_http_server_event_ctx(&tq_pause_srv), 300, tq_pause_resume_timer,
                           NULL);
    }
    return 0;
}
static void tq_pause_on_complete(KlHttpBodyReader *self) { (void)self; tq_pause_done = 1; }
static KlHttpBodyReader *tq_pause_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    (void)ud;
    TqHoldReader *r = kl_malloc(alloc, sizeof *r);
    if (!r) return NULL;
    memset(r, 0, sizeof *r);
    r->base.on_data = tq_pause_on_data;
    r->base.on_complete = tq_pause_on_complete;
    r->base.on_error = tq_hold_noop;
    r->base.destroy = tq_hold_destroy;
    r->alloc = alloc;
    tq_pause_req = req;
    tq_pause_got = 0;
    tq_pause_paused = 0;
    tq_pause_done = 0;
    return &r->base;
}
static void handle_tq_pause(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    char out[64];
    int n = snprintf(out, sizeof out, "got=%zu", tq_pause_got);
    kl_http_response_status(res, 200);
    (void)kl_http_response_body_copy(res, out, (size_t)n);
}

UTEST(tls_integration, a_body_paused_by_on_data_still_takes_the_record_held_in_the_engine) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .tls = &tls_cfg, .read_timeout_ms = 1000 };
    ASSERT_EQ(0, kl_http_server_init(&tq_pause_srv, &cfg));
    kl_http_server_route(&tq_pause_srv, "POST", "/p", handle_tq_pause, NULL, tq_pause_factory);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &tq_pause_srv);
    wait_for_bind(&tq_pause_srv);

    static char rq[16384];
    static char buf[2048];
    size_t len = 0;
    tls_big_request(rq, sizeof rq, "/p", 12000, &len);
    buf[0] = '\0';
    kl_atomic_store_int(&mock_tls_split_after, (int)(0));
    kl_atomic_store_int(&mock_tls_split_record, (int)(len));                           /* one record, more than the 8 KiB buffer */
    int fd = connect_to(kl_http_server_bound_port(&tq_pause_srv));
    if (fd >= 0) {
        (void)kl_test_sockwrite(fd, rq, len);
        read_response(fd, buf, sizeof buf, 3000);
        kl_test_closesock(fd);
    }
    kl_atomic_store_int(&mock_tls_split_record, (int)(0));
    kl_http_server_stop(&tq_pause_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&tq_pause_srv);
    tq_pause_req = NULL;
    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);            /* was (readiness): 408 */
    ASSERT_TRUE(strstr(buf, "got=12000") != NULL);
}

/* A request that times out over TLS gets its 408. The sweep wrote it through the TLS engine (on a
 * completion loop, into its output ring) and nothing ever sent it. */
static KlHttpServer tq_408_srv;

UTEST(tls_integration, a_timed_out_request_gets_its_408) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .tls = &tls_cfg, .read_timeout_ms = 300 };
    ASSERT_EQ(0, kl_http_server_init(&tq_408_srv, &cfg));
    kl_http_server_route(&tq_408_srv, "GET", "/hello", handle_hello, NULL, NULL);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &tq_408_srv);
    wait_for_bind(&tq_408_srv);

    char buf[1024];
    buf[0] = '\0';
    int fd = connect_to(kl_http_server_bound_port(&tq_408_srv));
    if (fd >= 0) {
        const char *part = "GET /hello HTTP/1.1\r\nHost: x\r\n";   /* and then nothing */
        (void)kl_test_sockwrite(fd, part, strlen(part));
        read_response(fd, buf, sizeof buf, 2500);
        kl_test_closesock(fd);
    }
    kl_http_server_stop(&tq_408_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&tq_408_srv);
    ASSERT_TRUE(strstr(buf, "408") != NULL);               /* was (completion + TLS): no status */
}

/* A chunked upload rejected over TLS gets its 413 while the client keeps uploading. On io_uring the
 * client received nothing: the sweep's drain step read the (blocking) socket synchronously, parking
 * the loop, and on TLS took the client's ciphertext away from the engine. */
static KlHttpServer tq_chk_srv;

UTEST(tls_integration, a_rejected_chunked_upload_gets_its_413) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .tls = &tls_cfg, .reject_drain_timeout_ms = 5000 };
    ASSERT_EQ(0, kl_http_server_init(&tq_chk_srv, &cfg));
    kl_http_server_route(&tq_chk_srv, "POST", "/up", handle_hello,
                         (void *)(size_t)1024, kl_http_body_reader_buffer);   /* a 1 KiB reader */
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &tq_chk_srv);
    wait_for_bind(&tq_chk_srv);

    char buf[2048];
    buf[0] = '\0';
    int closed = 0;
    int fd = connect_to(kl_http_server_bound_port(&tq_chk_srv));
    if (fd >= 0) {
        static char big[16384 + 64];
        const char *h = "POST /up HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n";
        (void)kl_test_sockwrite(fd, h, strlen(h));
        int n = snprintf(big, sizeof big, "%x\r\n", 2000);     /* over the reader's 1 KiB: 413 */
        memset(big + n, 'c', 2000);
        memcpy(big + n + 2000, "\r\n", 2);
        (void)kl_test_sockwrite(fd, big, (size_t)n + 2002);
        read_one_response(fd, buf, sizeof buf, 2000);          /* the 413 */
        for (int i = 0; i < 3; i++) {                          /* more body, 16 KiB chunks */
            n = snprintf(big, sizeof big, "%x\r\n", 16384);
            memset(big + n, 'c', 16384);
            memcpy(big + n + 16384, "\r\n", 2);
            (void)kl_test_sockwrite(fd, big, (size_t)n + 16386);
        }
        (void)kl_test_sockwrite(fd, "0\r\n\r\n", 5);           /* the terminal chunk */
        char sink[512];
        for (int i = 0; i < 20; i++) {                         /* EOF well before the deadline */
            if (kl_test_poll1(fd, 0, 1500) <= 0) break;
            long r = kl_test_sockread(fd, sink, sizeof sink);
            if (r <= 0) { closed = 1; break; }
        }
        kl_test_closesock(fd);
    }
    kl_http_server_stop(&tq_chk_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&tq_chk_srv);
    (void)closed;                     /* the FIN of the drain's half-close: not evidence either way */
    ASSERT_TRUE(strstr(buf, "413") != NULL);               /* was (io_uring): no response at all */
}

/* A graceful stop waits for output still queued. A TLS response finished with Connection: close is
 * closing once its queued output is out, which the shutdown drain counted as idle (it counts states), so
 * the loop stopped and the server's teardown closed the socket under the send: the client got a cut
 * response. Completion loops only: a readiness server writes the response through a capped buffer,
 * so a handler that writes 16 MiB at once to a client not reading yet is cut by design there. (IOCP
 * over loopback takes the send whole, so this shows on the POSIX completion backends.) */
static KlHttpServer tq_stop_srv;
static void stop_srv_thread(void *arg) { (void)arg; kl_http_server_run(&tq_stop_srv); }

UTEST(tls_integration, a_graceful_stop_lets_queued_output_finish) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .tls = &tls_cfg, .drain_timeout_ms = 5000 };
    ASSERT_EQ(0, kl_http_server_init(&tq_stop_srv, &cfg));
    kl_http_server_route(&tq_stop_srv, "GET", "/big", handle_tq_hugestream, NULL, NULL);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, stop_srv_thread, NULL);
    wait_for_bind(&tq_stop_srv);
    if (!(kl_internal_event_caps(&kl_http_server_event_ctx(&tq_stop_srv)->loop) & KL_EVENT_CAP_COMPLETION)) {
        kl_http_server_stop(&tq_stop_srv);
        kl_internal_plat_thread_join(&tid);
        kl_http_server_free(&tq_stop_srv);
        UTEST_SKIP("readiness loop: the response buffer is capped there");
    }

    long total = 0;
    int a = connect_small_rcvbuf(kl_http_server_bound_port(&tq_stop_srv));
    if (a >= 0) {
        const char *rq = "GET /big HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(a, rq, strlen(rq));
        kl_test_sleep_ms(300);                             /* the response is queued, not yet sent */
        kl_http_server_stop(&tq_stop_srv);                 /* graceful: drain_timeout_ms = 5 s */
        static char sink[64 * 1024];
        for (;;) {                                         /* now read it all, up to EOF */
            if (kl_test_poll1(a, 0, 3000) <= 0) break;
            long r = (long)kl_test_sockread(a, sink, sizeof sink);
            if (r <= 0) break;
            total += r;
        }
        kl_test_closesock(a);
    }
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&tq_stop_srv);
    ASSERT_GT(total, (long)(16 * 1024 * 1024));            /* was (POSIX completion): cut short */
}

/* ── 100 Continue survives a write the socket refuses ───────────────────────────────────────────
 * The interim response was written best-effort, its result ignored: a write the TLS engine (or a
 * full socket) refused dropped it silently, and with a real engine the record it held then went
 * out ahead of the next write, mis-acknowledged. It is now written in full or the connection is
 * closed. The mock refuses the first write once (WANT_WRITE), as a full socket would. */
static void handle_up_ok(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_json(res, 200, "{\"ok\":true}", 11);
}
static KlHttpServer cw_srv;

UTEST(tls_integration, tls_100_continue_survives_a_refused_write) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .tls = &tls_cfg, .max_connections = 4 };
    ASSERT_EQ(0, kl_http_server_init(&cw_srv, &cfg));
    kl_http_server_route(&cw_srv, "POST", "/up", handle_up_ok, NULL, kl_http_body_reader_buffer);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &cw_srv);
    wait_for_bind(&cw_srv);

    char interim[256];
    interim[0] = '\0';
    int fd = connect_to(kl_http_server_bound_port(&cw_srv));
    if (fd >= 0) {
        kl_atomic_store_int(&mock_tls_write_want, (int)(1));                           /* the server's next write is refused once */
        const char *rq = "POST /up HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n"
                         "Expect: 100-continue\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        kl_ssize_t n = 0;
        if (kl_test_poll1(fd, 0, 1000) > 0)
            n = kl_test_sockread(fd, interim, sizeof interim - 1);
        interim[n > 0 ? n : 0] = '\0';
        (void)kl_test_sockwrite(fd, "hello", 5);
        char rest[512];
        (void)read_response(fd, rest, sizeof rest, 1000);
        kl_test_closesock(fd);
    }
    kl_atomic_store_int(&mock_tls_write_want, (int)(0));
    kl_http_server_stop(&cw_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&cw_srv);
    ASSERT_TRUE(strstr(interim, "100 Continue") != NULL);  /* was (readiness): dropped */
}

/* ── A failed 100 Continue tells the body reader ────────────────────────────────────────────────
 * When the interim response cannot be written the connection closes with the body unread. Every
 * other failure after the reader's factory ran calls the reader's on_error first; this one did not.
 * The mock refuses every write (WANT_WRITE) until the server gives up. On a completion loop the
 * write is queued and succeeds, so there the reader is simply not told of any error. */
typedef struct {
    KlHttpBodyReader base;
    KlAllocator *alloc;
} ErrReader;
static int g_er_errors;
static int er_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    (void)self; (void)d; (void)n;
    return 0;
}
static void er_on_complete(KlHttpBodyReader *self) { (void)self; }
static void er_on_error(KlHttpBodyReader *self) { (void)self; g_er_errors++; }
static void er_destroy(KlHttpBodyReader *self) {
    ErrReader *r = (ErrReader *)self;
    kl_free(r->alloc, r, sizeof *r);
}
static KlHttpBodyReader *er_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    (void)req; (void)ud;
    ErrReader *r = kl_malloc(alloc, sizeof *r);
    if (!r) return NULL;
    memset(r, 0, sizeof *r);
    r->base.on_data = er_on_data;
    r->base.on_complete = er_on_complete;
    r->base.on_error = er_on_error;
    r->base.destroy = er_destroy;
    r->alloc = alloc;
    return &r->base;
}
static KlHttpServer ce_srv;

UTEST(tls_integration, a_failed_100_continue_tells_the_body_reader) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .tls = &tls_cfg, .max_connections = 4 };
    ASSERT_EQ(0, kl_http_server_init(&ce_srv, &cfg));
    kl_http_server_route(&ce_srv, "POST", "/up", handle_up_ok, NULL, er_factory);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &ce_srv);
    wait_for_bind(&ce_srv);

    g_er_errors = 0;
    char interim[256];
    interim[0] = '\0';
    int fd = connect_to(kl_http_server_bound_port(&ce_srv));
    if (fd >= 0) {
        kl_atomic_store_int(&mock_tls_write_want, (int)(100000));                      /* every write refused: the server gives up */
        const char *rq = "POST /up HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n"
                         "Expect: 100-continue\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        kl_ssize_t n = 0;
        if (kl_test_poll1(fd, 0, 1000) > 0)
            n = kl_test_sockread(fd, interim, sizeof interim - 1);
        interim[n > 0 ? n : 0] = '\0';
        kl_atomic_store_int(&mock_tls_write_want, (int)(0));
        (void)kl_test_sockwrite(fd, "hello", 5);
        char rest[512];
        (void)read_response(fd, rest, sizeof rest, 1000);
        kl_test_closesock(fd);
    }
    kl_atomic_store_int(&mock_tls_write_want, (int)(0));
    kl_http_server_stop(&ce_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&ce_srv);
    int sent = strstr(interim, "100 Continue") != NULL;
    ASSERT_EQ(g_er_errors, sent ? 0 : 1);                  /* was (readiness): closed, reader not told */
}

/* ── Header deadline over TLS ───────────────────────────────────────────
 * The deadline must hold while no plaintext exists yet: a handshake dripped a byte at a time,
 * and on a keep-alive connection a request whose first TLS record is dripped (the engine takes
 * the bytes and decrypts nothing). Both mock record emulations are set, so this runs on the
 * readiness (socket-mode) and completion (fed-ring) transports alike. */

static KlHttpServer hdl_srv;

static void hdl_reset_mock(void) {
    kl_atomic_store_int(&mock_tls_split_record, (int)(0));
    kl_atomic_store_int(&mock_tls_split_after, (int)(0));
    mock_tls_comp_record = 0;
    mock_tls_comp_record_after = 0;
    mock_tls_handshake_bytes = 0;
    mock_tls_noapp_bytes = 0;
    mock_tls_noapp_after = 0;
}

static int hdl_start(int read_timeout_ms, KlPlatThread *tid) {
    static KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .tls = &tls_cfg, .read_timeout_ms = read_timeout_ms };
    if (kl_http_server_init(&hdl_srv, &cfg) != 0) return -1;
    kl_http_server_route(&hdl_srv, "GET", "/hello", handle_hello, NULL, NULL);
    kl_internal_plat_thread_create(tid, server_thread_fn, &hdl_srv);
    wait_for_bind(&hdl_srv);
    return kl_http_server_bound_port(&hdl_srv);
}

static void hdl_stop(KlPlatThread *tid) {
    kl_http_server_stop(&hdl_srv);
    kl_internal_plat_thread_join(tid);
    kl_http_server_free(&hdl_srv);
    hdl_reset_mock();
}

/* Drip `n` bytes of `s` one every `gap_ms`, stopping once the server answers or closes.
 * Returns the ms from the first byte until then (or the end of the drip); *answered says
 * which, and buf holds what was read. */
static uint64_t hdl_drip(int fd, const char *s, size_t n, int gap_ms, int *answered,
                         char *buf, size_t cap) {
    uint64_t t0 = kl_monotonic_ms();
    *answered = 0;
    for (size_t i = 0; i < n; i++) {
        if (kl_test_sockwrite(fd, s + i, 1) != 1) { *answered = 1; break; }
        if (kl_test_poll1(fd, 0, gap_ms) != 0) { *answered = 1; break; }
    }
    buf[0] = '\0';
    if (*answered) (void)read_response(fd, buf, cap, 2000);
    return kl_monotonic_ms() - t0;
}

UTEST(tls_integration, header_deadline_covers_a_dripped_record) {
    KlPlatThread tid;
    int port = hdl_start(1000, &tid);           /* header deadline: read_timeout_ms */
    ASSERT_TRUE(port > 0);
    const char *req = "GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n";
    /* The first request decrypts normally; after it, a record never completes. */
    kl_atomic_store_int(&mock_tls_split_after, (int)(strlen(req)));
    kl_atomic_store_int(&mock_tls_split_record, (int)(100000));
    mock_tls_comp_record_after = strlen(req);
    mock_tls_comp_record = 100000;
    int fd = connect_to(port);
    ASSERT_TRUE(fd >= 0);
    static char buf[4096];
    ASSERT_EQ(kl_test_sockwrite(fd, req, strlen(req)), (long)strlen(req));
    ASSERT_TRUE(read_one_response(fd, buf, sizeof buf, 3000) > 0);
    EXPECT_TRUE(strstr(buf, "200 OK") != NULL);

    static const char drip[] = "GET /hello HTTP/1.1\r\nHost: localhost\r\nX-Slow: dripdripdrip\r\n";
    int answered = 0;
    uint64_t elapsed = hdl_drip(fd, drip, sizeof drip - 1, 150, &answered, buf, sizeof buf);
    kl_test_closesock(fd);
    hdl_stop(&tid);
    EXPECT_TRUE(answered);                      /* cut off mid-drip (the drip takes ~9 s) */
    EXPECT_TRUE(elapsed < 1000 + 1000 + 2500);
    EXPECT_TRUE(buf[0] == '\0' || strstr(buf, "408") != NULL);
}

/* Read until the server ends the connection. Returns the bytes read before the FIN, -1 if it did
 * not end within `ms`, -2 on a reset. */
static kl_ssize_t read_until_eof(int fd, char *buf, size_t cap, int ms) {
    kl_ssize_t total = 0;
    buf[0] = '\0';
    for (;;) {
        if (kl_test_poll1(fd, 0, ms) <= 0) return -1;
        kl_ssize_t n = kl_test_sockread(fd, buf + total, cap - 1 - (size_t)total);
        if (n == 0) return total;
        if (n < 0) return -2;
        total += n;
        buf[total] = '\0';
        if ((size_t)total >= cap - 1) return total;
    }
}

/* Idle over TLS: after a served request nothing more arrives, and the read timeout closes the
 * connection without a response (the mock's close_notify writes nothing, so zero bytes). */
UTEST(tls_integration, idle_keepalive_closes_without_a_response) {
    KlPlatThread tid;
    int port = hdl_start(300, &tid);
    ASSERT_TRUE(port > 0);
    int fd = connect_to(port);
    ASSERT_TRUE(fd >= 0);
    static char buf[4096];
    const char *req = "GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n";
    ASSERT_EQ(kl_test_sockwrite(fd, req, strlen(req)), (long)strlen(req));
    ASSERT_TRUE(read_one_response(fd, buf, sizeof buf, 3000) > 0);
    EXPECT_TRUE(strstr(buf, "200 OK") != NULL);
    kl_ssize_t n = read_until_eof(fd, buf, sizeof buf, 3000);
    kl_test_closesock(fd);
    hdl_stop(&tid);
    EXPECT_EQ(n, (kl_ssize_t)0);
}

/* Transport bytes alone do not make a connection busy. The next record has partly arrived (the
 * engine holds its bytes and decrypts nothing): no plaintext of a request exists, so the connection
 * is still idle. Its bytes start the header deadline (a dripped record is bounded), and at that
 * deadline it is closed quietly, without a 408. */
UTEST(tls_integration, a_partly_received_record_closes_quietly) {
    KlPlatThread tid;
    int port = hdl_start(300, &tid);
    ASSERT_TRUE(port > 0);
    const char *req = "GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n";
    kl_atomic_store_int(&mock_tls_split_after, (int)(strlen(req)));
    kl_atomic_store_int(&mock_tls_split_record, (int)(100000));
    mock_tls_comp_record_after = strlen(req);
    mock_tls_comp_record = 100000;
    int fd = connect_to(port);
    ASSERT_TRUE(fd >= 0);
    static char buf[4096];
    ASSERT_EQ(kl_test_sockwrite(fd, req, strlen(req)), (long)strlen(req));
    ASSERT_TRUE(read_one_response(fd, buf, sizeof buf, 3000) > 0);
    EXPECT_TRUE(strstr(buf, "200 OK") != NULL);
    ASSERT_EQ(kl_test_sockwrite(fd, "GET /hel", 8), 8L);   /* part of a record, then nothing */
    kl_ssize_t n = read_until_eof(fd, buf, sizeof buf, 3000);
    kl_test_closesock(fd);
    hdl_stop(&tid);
    EXPECT_EQ(n, (kl_ssize_t)0);
}

/* A complete record that yields no plaintext (a post-handshake, non-application record) on a
 * kept-alive connection, then nothing: no request is outstanding, so the read timeout closes it
 * quietly. */
UTEST(tls_integration, a_non_application_record_then_idle_closes_quietly) {
    KlPlatThread tid;
    int port = hdl_start(300, &tid);
    ASSERT_TRUE(port > 0);
    const char *req = "GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n";
    mock_tls_noapp_after = strlen(req);
    mock_tls_noapp_bytes = 8;
    int fd = connect_to(port);
    ASSERT_TRUE(fd >= 0);
    static char buf[4096];
    ASSERT_EQ(kl_test_sockwrite(fd, req, strlen(req)), (long)strlen(req));
    ASSERT_TRUE(read_one_response(fd, buf, sizeof buf, 3000) > 0);
    EXPECT_TRUE(strstr(buf, "200 OK") != NULL);
    ASSERT_EQ(kl_test_sockwrite(fd, "nnnnnnnn", 8), 8L);   /* the whole record */
    kl_ssize_t n = read_until_eof(fd, buf, sizeof buf, 3000);
    kl_test_closesock(fd);
    hdl_stop(&tid);
    EXPECT_EQ(n, (kl_ssize_t)0);
}

/* A handshake and nothing else, then idle: quiet. The handshake's last bytes arriving together with
 * the start of the first request (one segment): the decrypted bytes are a request, so its timeout is
 * a 408. */
UTEST(tls_integration, handshake_alone_is_idle_with_request_bytes_it_is_not) {
    for (int with_req = 0; with_req < 2; with_req++) {
        KlPlatThread tid;
        int port = hdl_start(300, &tid);
        ASSERT_TRUE(port > 0);
        mock_tls_handshake_bytes = 8;
        int fd = connect_to(port);
        ASSERT_TRUE(fd >= 0);
        static char buf[4096];
        const char *out = with_req ? "hhhhhhhhGET /hel" : "hhhhhhhh";
        ASSERT_EQ(kl_test_sockwrite(fd, out, strlen(out)), (long)strlen(out));
        kl_ssize_t n = read_until_eof(fd, buf, sizeof buf, 3000);
        kl_test_closesock(fd);
        hdl_stop(&tid);
        if (with_req) {
            EXPECT_TRUE(n > 0);
            EXPECT_TRUE(strncmp(buf, "HTTP/1.1 408 ", 13) == 0);
        } else {
            EXPECT_EQ(n, (kl_ssize_t)0);
        }
    }
}

UTEST(tls_integration, header_deadline_covers_a_dripped_handshake) {
    KlPlatThread tid;
    int port = hdl_start(1000, &tid);
    ASSERT_TRUE(port > 0);
    mock_tls_handshake_bytes = 100;             /* the handshake wants 100 bytes; they drip */
    int fd = connect_to(port);
    ASSERT_TRUE(fd >= 0);
    static char drip[101];
    memset(drip, 'h', 100);
    static char buf[256];
    int answered = 0;
    uint64_t elapsed = hdl_drip(fd, drip, 100, 150, &answered, buf, sizeof buf);
    kl_test_closesock(fd);
    hdl_stop(&tid);
    EXPECT_TRUE(answered);                      /* closed mid-handshake (the drip takes ~15 s) */
    EXPECT_TRUE(elapsed < 1000 + 1000 + 2500);
}

UTEST(tls_integration, a_slow_handshake_within_the_deadline_is_served) {
    KlPlatThread tid;
    int port = hdl_start(2000, &tid);
    ASSERT_TRUE(port > 0);
    mock_tls_handshake_bytes = 8;               /* 8 handshake bytes over ~0.9 s, then the request */
    int fd = connect_to(port);
    ASSERT_TRUE(fd >= 0);
    int ok = 1;
    for (int i = 0; i < 4 && ok; i++) {
        ok = kl_test_sockwrite(fd, "hh", 2) == 2;
        if (kl_test_poll1(fd, 0, 300) != 0) ok = 0;
    }
    const char *req = "GET /hello HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    if (ok) ok = kl_test_sockwrite(fd, req, strlen(req)) == (long)strlen(req);
    static char buf[4096];
    if (ok) (void)read_one_response(fd, buf, sizeof buf, 3000);
    kl_test_closesock(fd);
    hdl_stop(&tid);
    EXPECT_TRUE(ok);
    EXPECT_TRUE(strstr(buf, "200 OK") != NULL);
}

/* ── A body cut short ends its reader once, even when on_error resumes the body ─────────────
 * The client half-closes mid-body. The reader's on_error resumes the body (pause, then resume),
 * and by then the engine fails its next read (a record it cannot decrypt). On a completion loop the
 * resume would drive the engine at once (kl_internal_http_comp_post_read -> comp_tls_drive), inside on_error,
 * outside any running drive: the failed read would cut the body a second time (a second on_error)
 * and release the slot, and the end of input that called on_error would then release it again.
 * The body is marked cut before on_error (kl_internal_http_conn_body_cut) and a cut body takes no more
 * reads (kl_internal_http_comp_post_read): one on_error, one destroy, the slot released once. */
static int g_tc_fail_reads;   /* loop thread only: the engine fails every read from now on */
static int g_tc_errors, g_tc_destroys, g_tc_completes, g_tc_after_destroy;
static const KlHttpRequest *g_tc_req;

static kl_ssize_t tc_failing_read(KlTls *self, KlSocketHandle fd, void *buf, size_t len) {
    if (g_tc_fail_reads) return -1;              /* a bad record: an error, not the peer's end */
    return mock_tls_read(self, fd, buf, len);
}
static KlTls *tc_tls_create(KlTlsCtx *ctx, KlAllocator *alloc) {
    KlTls *t = mock_tls_create(ctx, alloc);
    if (t) t->read = tc_failing_read;
    return t;
}
static int tc_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    (void)self; (void)d; (void)n;
    if (g_tc_destroys) g_tc_after_destroy++;
    return 0;
}
static void tc_on_complete(KlHttpBodyReader *self) {
    (void)self;
    if (g_tc_destroys) g_tc_after_destroy++;
    g_tc_completes++;
}
static void tc_on_error(KlHttpBodyReader *self) {
    (void)self;
    if (g_tc_destroys) g_tc_after_destroy++;
    g_tc_errors++;
    g_tc_fail_reads = 1;
    kl_http_request_pause_body(g_tc_req);
    kl_http_request_resume_body(g_tc_req);       /* would drive the engine again */
}
static void tc_destroy(KlHttpBodyReader *self) {
    (void)self;
    if (g_tc_destroys) g_tc_after_destroy++;
    g_tc_destroys++;
}
static KlHttpBodyReader g_tc_reader;
static KlHttpBodyReader *tc_factory(KlAllocator *a, const KlHttpRequest *req, void *ud) {
    (void)a; (void)ud;
    g_tc_req = req;
    g_tc_reader = (KlHttpBodyReader){ .on_data = tc_on_data, .on_complete = tc_on_complete,
                                      .on_error = tc_on_error, .destroy = tc_destroy };
    return &g_tc_reader;
}

static KlHttpServer tc_srv;

UTEST(tls_integration, a_cut_body_resumed_from_on_error_ends_once) {
    g_tc_fail_reads = g_tc_errors = g_tc_destroys = g_tc_completes = g_tc_after_destroy = 0;
    g_tc_req = NULL;
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = tc_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .tls = &tls_cfg, .max_connections = 4 };
    ASSERT_EQ(0, kl_http_server_init(&tc_srv, &cfg));
    kl_http_server_route(&tc_srv, "POST", "/up", handle_hello, NULL, tc_factory);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &tc_srv);
    wait_for_bind(&tc_srv);

    int fd = connect_to(kl_http_server_bound_port(&tc_srv));
    ASSERT_GE(fd, 0);
    const char *rq = "POST /up HTTP/1.1\r\nHost: x\r\nContent-Length: 1000\r\n\r\n0123456789";
    (void)kl_test_sockwrite(fd, rq, strlen(rq));
    kl_test_sleep_ms(100);                       /* the head and the first body bytes are read */
#if defined(_WIN32)
    (void)shutdown((SOCKET)fd, SD_SEND);
#else
    (void)shutdown(fd, SHUT_WR);
#endif
    char buf[256];
    (void)read_response(fd, buf, sizeof buf, 1000);   /* until the server closes */
    kl_test_closesock(fd);
    kl_test_sleep_ms(100);

    kl_http_server_stop(&tc_srv);
    kl_internal_plat_thread_join(&tid);
    /* The pool, read after the loop thread is gone: no slot active, and the free list holds every
     * slot exactly once (a slot released twice is pushed twice: a cycle, or more than capacity). */
    int active = tc_srv.pool.active_count, cap = tc_srv.pool.capacity, listed = 0;
    for (KlHttpConn *f = tc_srv.pool.free_list; f && listed <= 2 * cap; f = f->next_free) listed++;
    kl_http_server_free(&tc_srv);
    printf("  errors %d destroys %d completes %d after_destroy %d; pool active %d listed %d of %d\n",
           g_tc_errors, g_tc_destroys, g_tc_completes, g_tc_after_destroy, active, listed, cap);
    EXPECT_EQ(1, g_tc_errors);
    EXPECT_EQ(1, g_tc_destroys);
    EXPECT_EQ(0, g_tc_completes);
    EXPECT_EQ(0, g_tc_after_destroy);
    EXPECT_EQ(0, active);
    EXPECT_EQ(cap, listed);
}

/* ── A cut TLS body: on_error cannot suspend ───────────────────────────────────────────────────
 * The engine fails mid-body: its read (a record it cannot decrypt; a completion loop sees it in the
 * TLS drive, a readiness loop in the body read), or, in the feed variant, its feed_input only (a
 * completion loop sees that when the next ciphertext arrives, in comp_on_read; a readiness loop
 * never feeds, and the body is then cut by the client's close). In the third variant the read
 * fails too once feed_input has refused, and on_error awaits, pauses and resumes the body: the
 * cut mark (body_cut) keeps that resume from reading again. Either way the connection is committed to
 * closing before the reader's on_error, so a streaming handler's kl_async_suspend from it is refused
 * (-1) and no on_cancel follows; the reader gets one on_error and one destroy. */
static int g_ts_fail;          /* loop thread only: the engine fails from now on */
static int g_ts_fail_feed;     /* 1: only feed_input fails; 2: feed_input fails, then the read
                                * fails too, and on_error asks for more body */
static int g_ts_feed_failed;   /* feed_input has refused input */
static int g_ts_errors, g_ts_destroys, g_ts_completes, g_ts_suspend_rc, g_ts_cancel, g_ts_resume;
static int g_ts_await_rc;   /* kl_http_request_await_body from on_error (mode 2) */
static const KlHttpRequest *g_ts_req;
static KlHttpServer ts_srv;
static KlAsyncOp g_ts_op;
static KlAsyncToken g_ts_tok;

static kl_ssize_t ts_read(KlTls *self, KlSocketHandle fd, void *buf, size_t len) {
    if (g_ts_fail && (!g_ts_fail_feed || (g_ts_fail_feed == 2 && g_ts_feed_failed))) return -1;
    return mock_tls_read(self, fd, buf, len);
}
static int ts_feed(KlTls *self, const void *cipher, size_t len) {
    if (g_ts_fail && g_ts_fail_feed && len > 0) {
        g_ts_feed_failed = 1;
        return -1;
    }
    return mock_tls_feed_input(self, cipher, len);
}
static KlTls *ts_tls_create(KlTlsCtx *ctx, KlAllocator *alloc) {
    KlTls *t = mock_tls_create(ctx, alloc);
    if (t) {
        t->read = ts_read;
        t->feed_input = ts_feed;
    }
    return t;
}
static void ts_op_cancel(KlAsyncOp *op, void *ud) { (void)op; (void)ud; g_ts_cancel++; }
static void ts_op_resume(KlAsyncOp *op, void *ud) { (void)op; (void)ud; g_ts_resume++; }
static int ts_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    (void)self; (void)d; (void)n;
    g_ts_fail = 1;                                /* the next record cannot be read */
    return 0;
}
static void ts_on_complete(KlHttpBodyReader *self) { (void)self; g_ts_completes++; }
static void ts_on_error(KlHttpBodyReader *self) {
    (void)self;
    g_ts_errors++;
    memset(&g_ts_op, 0, sizeof g_ts_op);
    g_ts_op.on_cancel = ts_op_cancel;
    g_ts_op.on_resume = ts_op_resume;
    g_ts_suspend_rc = kl_async_suspend(&ts_srv, kl_http_request_conn(g_ts_req), &g_ts_op, &g_ts_tok);
    if (g_ts_fail_feed == 2) {
        /* A handler resumed from here that asks for more body. resume_body acts only on a paused
         * body, hence the pause. Without the cut mark, the resume drives the engine on a
         * completion loop (kl_internal_http_comp_post_read -> comp_tls_drive), its read fails, and a nested
         * cut delivers a second on_error and releases the slot under this one. */
        g_ts_await_rc = kl_http_request_await_body(g_ts_req);
        kl_http_request_pause_body(g_ts_req);
        kl_http_request_resume_body(g_ts_req);
    }
}
static void ts_destroy(KlHttpBodyReader *self) { (void)self; g_ts_destroys++; }
static KlHttpBodyReader g_ts_reader;
static KlHttpBodyReader *ts_factory(KlAllocator *a, const KlHttpRequest *req, void *ud) {
    (void)a; (void)ud;
    g_ts_req = req;
    g_ts_reader = (KlHttpBodyReader){ .on_data = ts_on_data, .on_complete = ts_on_complete,
                                      .on_error = ts_on_error, .destroy = ts_destroy };
    return &g_ts_reader;
}
static void ts_handle_await(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)res; (void)ctx;
    kl_http_request_await_body(req);
}

static void ts_case(int *utest_result, int fail_feed) {
    g_ts_fail = 0;
    g_ts_fail_feed = fail_feed;
    g_ts_feed_failed = 0;
    g_ts_errors = g_ts_destroys = g_ts_completes = g_ts_cancel = g_ts_resume = 0;
    g_ts_suspend_rc = 99;
    g_ts_await_rc = 99;
    g_ts_req = NULL;
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = ts_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .tls = &tls_cfg, .max_connections = 4 };
    ASSERT_EQ(0, kl_http_server_init(&ts_srv, &cfg));
    kl_http_server_route_streaming_async(&ts_srv, "POST", "/up", ts_handle_await, NULL, ts_factory);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &ts_srv);
    wait_for_bind(&ts_srv);
    int fd = connect_to(kl_http_server_bound_port(&ts_srv));
    ASSERT_GE(fd, 0);
    const char *rq = "POST /up HTTP/1.1\r\nHost: x\r\nContent-Length: 1000\r\n\r\n0123456789";
    (void)kl_test_sockwrite(fd, rq, strlen(rq));
    kl_test_sleep_ms(100);                       /* the head and the first body bytes are read */
    (void)kl_test_sockwrite(fd, "abcdefghij", 10);   /* a record the engine cannot read */
    char buf[256];
    (void)read_response(fd, buf, sizeof buf, 1000);   /* until the server closes */
    kl_test_closesock(fd);
    kl_test_sleep_ms(100);
    int completion = (kl_internal_event_caps(&kl_http_server_event_ctx(&ts_srv)->loop) & KL_EVENT_CAP_COMPLETION) != 0;
    kl_http_server_stop(&ts_srv);
    kl_internal_plat_thread_join(&tid);
    int active = ts_srv.pool.active_count;
    kl_http_server_free(&ts_srv);
    printf("  [%s, %s fails] errors %d destroys %d completes %d suspend %d on_cancel %d on_resume %d active %d\n",
           completion ? "completion" : "readiness", fail_feed ? "feed_input" : "read", g_ts_errors,
           g_ts_destroys, g_ts_completes, g_ts_suspend_rc, g_ts_cancel, g_ts_resume, active);
    EXPECT_EQ(1, g_ts_errors);
    EXPECT_EQ(1, g_ts_destroys);
    EXPECT_EQ(0, g_ts_completes);
    EXPECT_EQ(-1, g_ts_suspend_rc);   /* committed to closing: refused */
    EXPECT_EQ(0, g_ts_cancel);        /* nothing was suspended */
    EXPECT_EQ(0, g_ts_resume);
    EXPECT_EQ(0, active);
    if (fail_feed == 2) EXPECT_EQ(-1, g_ts_await_rc);   /* refused: the body was cut */
}

UTEST(tls_integration, a_cut_body_read_failure_refuses_suspend_from_on_error) { ts_case(utest_result, 0); }
UTEST(tls_integration, a_cut_body_feed_failure_refuses_suspend_from_on_error) { ts_case(utest_result, 1); }
UTEST(tls_integration, a_cut_body_cannot_read_on_from_on_error) { ts_case(utest_result, 2); }


/* ── A buffered response whose TLS send failed part way is not delivered ────────────────────────
 * A readiness loop's handler sends its buffered response itself: the status line goes out, then the
 * session fails (-1) on the rest. A partly sent response is not a delivered one, and nothing more may
 * be written to a session that failed: the server's driver must not resume the response on it, the
 * access log reports it once, as FAILED (never COMPLETED), and the connection must not be reused. The mock takes bytes
 * again after the failure, as a session that does not latch its error would (mbedTLS does not
 * latch a transport send failure): only the server can keep the rest off the wire. Before: the
 * driver resumed at send_offset on the failed session, the body went out, the access log said 200
 * and the connection served the next request; 3.x then logged nothing for the failed response. A completion loop refuses the handler's direct send
 * (it owns the output), so the case is a readiness one. */
static KlHttpServer sf_srv;
static int g_sf_logged_200, g_sf_failed_200, g_sf_rc1 = -9, g_sf_rc2 = -9;
static void sf_access_log(const KlHttpRequest *req, int status, KlHttpAccessOutcome outcome,
                          size_t bytes, double ms, void *ud) {
    (void)req; (void)bytes; (void)ms; (void)ud;
    if (status == 200) kl_atomic_store_int(&g_sf_logged_200, kl_atomic_load_int(&g_sf_logged_200) + 1);
    if (status == 200 && outcome == KL_HTTP_ACCESS_FAILED)
        kl_atomic_store_int(&g_sf_failed_200, kl_atomic_load_int(&g_sf_failed_200) + 1);
}
static void handle_sf(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_json(res, 200, "{\"ok\":true}", 11);
    if (g_sf_rc1 != -9) return;                            /* a later request: sent as usual */
    g_sf_rc1 = kl_http_response_send(res);                 /* the status line: 1, more to send */
    kl_atomic_store_int(&mock_tls_write_fail, 1);
    g_sf_rc2 = kl_http_response_send(res);                 /* the session fails part way: -1 */
    kl_atomic_store_int(&mock_tls_write_fail, 0);          /* ...and would take bytes again */
}

UTEST(tls_integration, a_response_cut_off_by_a_session_failure_is_not_delivered) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .tls = &tls_cfg, .max_connections = 4,
                               .access_log = sf_access_log };
    ASSERT_EQ(0, kl_http_server_init(&sf_srv, &cfg));
    kl_http_server_route(&sf_srv, "GET", "/sf", handle_sf, NULL, NULL);
    kl_atomic_store_int(&g_sf_logged_200, 0);
    kl_atomic_store_int(&g_sf_failed_200, 0);
    g_sf_rc1 = g_sf_rc2 = -9;
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &sf_srv);
    wait_for_bind(&sf_srv);
    if (kl_internal_event_caps(&kl_http_server_event_ctx(&sf_srv)->loop) & KL_EVENT_CAP_COMPLETION) {
        kl_http_server_stop(&sf_srv);
        kl_internal_plat_thread_join(&tid);
        kl_http_server_free(&sf_srv);
        UTEST_SKIP("completion loop: the handler's direct send is refused (the driver owns output)");
    }
    char first[1024], second[1024];
    first[0] = second[0] = '\0';
    int fd = connect_to(kl_http_server_bound_port(&sf_srv));
    if (fd >= 0) {
        const char *rq = "GET /sf HTTP/1.1\r\nHost: x\r\n\r\n";      /* keep-alive */
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        (void)read_one_response(fd, first, sizeof first, 1000);
        (void)kl_test_sockwrite(fd, rq, strlen(rq));                 /* the same connection again */
        (void)read_response(fd, second, sizeof second, 500);
        kl_test_closesock(fd);
    }
    kl_http_server_stop(&sf_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&sf_srv);
    kl_atomic_store_int(&mock_tls_write_fail, 0);
    int logged = kl_atomic_load_int(&g_sf_logged_200);
    printf("  handler sends %d then %d; first read %zu bytes (body %s), 200 logged %d, "
           "second request answered %s\n", g_sf_rc1, g_sf_rc2, strlen(first),
           strstr(first, "{\"ok\":true}") ? "out" : "not out", logged,
           strstr(second, "HTTP/1.1") ? "yes" : "no");
    ASSERT_TRUE(fd >= 0);
    ASSERT_EQ(1, g_sf_rc1);                                   /* the status line went out */
    ASSERT_EQ(-1, g_sf_rc2);                                  /* the session failed */
    ASSERT_TRUE(strncmp(first, "HTTP/1.1 200 OK\r\n", 17) == 0);
    EXPECT_TRUE(strstr(first, "{\"ok\":true}") == NULL);     /* was: the rest on the failed session */
    EXPECT_EQ(1, logged);                      /* was 2: reported sent, and the reuse's answer */
    EXPECT_EQ(1, kl_atomic_load_int(&g_sf_failed_200));   /* that one entry: FAILED (3.x: none) */
    EXPECT_TRUE(strstr(second, "HTTP/1.1") == NULL);          /* was: the connection reused */
}

/* ── A connection whose response failed on its TLS session ends without close_notify ───────────
 * A session that failed a write is terminal (the KlTls contract): nothing more may be written to it,
 * the close_notify alert included, so the connection's release must not call tls->shutdown on it. It
 * still frees the session and closes the socket. Two ways to fail: the server's own send of a
 * buffered response (the session fails on its head), and a handler's direct send cut off part way
 * (as above). A connection whose responses all went out still gets its close_notify when it ends
 * (the client closes after a kept-alive response): the mechanism suppresses only a failed session's.
 * Before: the release sent close_notify on the failed session in both failure cases. The access log
 * has exactly one entry per response: COMPLETED for the one that went out, FAILED for each failed
 * one (3.x logged none for them). */
static KlHttpServer cn_srv;
static int g_cn_mode, g_cn_logged, g_cn_failed;
static void cn_access_log(const KlHttpRequest *req, int status, KlHttpAccessOutcome outcome,
                          size_t bytes, double ms, void *ud) {
    (void)req; (void)status; (void)bytes; (void)ms; (void)ud;
    kl_atomic_store_int(&g_cn_logged, kl_atomic_load_int(&g_cn_logged) + 1);
    if (outcome == KL_HTTP_ACCESS_FAILED)
        kl_atomic_store_int(&g_cn_failed, kl_atomic_load_int(&g_cn_failed) + 1);
}
static void handle_cn(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_json(res, 200, "{\"ok\":true}", 11);
    int mode = kl_atomic_load_int(&g_cn_mode);
    if (mode == 1) {                                       /* the server's send fails */
        kl_atomic_store_int(&mock_tls_write_fail, 1);
    } else if (mode == 2) {                                /* the handler's send is cut off */
        (void)kl_http_response_send(res);
        kl_atomic_store_int(&mock_tls_write_fail, 1);
        (void)kl_http_response_send(res);
        kl_atomic_store_int(&mock_tls_write_fail, 0);
    }
}

UTEST(tls_integration, a_connection_whose_session_failed_ends_without_close_notify) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .tls = &tls_cfg, .max_connections = 4,
                               .access_log = cn_access_log };
    ASSERT_EQ(0, kl_http_server_init(&cn_srv, &cfg));
    kl_http_server_route(&cn_srv, "GET", "/cn", handle_cn, NULL, NULL);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &cn_srv);
    wait_for_bind(&cn_srv);
    if (kl_internal_event_caps(&kl_http_server_event_ctx(&cn_srv)->loop) & KL_EVENT_CAP_COMPLETION) {
        kl_http_server_stop(&cn_srv);
        kl_internal_plat_thread_join(&tid);
        kl_http_server_free(&cn_srv);
        UTEST_SKIP("completion loop: the mock's ring write cannot be failed (comp paths close on -1)");
    }
    static const char *const name[3] = { "responses sent, client closes", "server's send fails",
                                         "handler's send cut off" };
    int shutdowns[3] = { -1, -1, -1 }, logged[3] = { -1, -1, -1 }, after[3] = { -1, -1, -1 };
    int failed[3] = { -1, -1, -1 };
    size_t got[3] = { 0, 0, 0 };
    for (int mode = 0; mode < 3; mode++) {
        kl_atomic_store_int(&g_cn_mode, mode);
        kl_atomic_store_int(&g_cn_logged, 0);
        kl_atomic_store_int(&g_cn_failed, 0);
        kl_atomic_store_int(&mock_tls_shutdowns, 0);
        kl_atomic_store_int(&mock_tls_io_after_fail, 0);
        char buf[1024];
        buf[0] = '\0';
        int fd = connect_to(kl_http_server_bound_port(&cn_srv));
        ASSERT_TRUE(fd >= 0);
        const char *rq = "GET /cn HTTP/1.1\r\nHost: x\r\n\r\n";   /* keep-alive */
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        if (mode == 0) {
            got[mode] = (size_t)read_one_response(fd, buf, sizeof buf, 1000);
            kl_test_closesock(fd);                         /* the client ends it */
            for (int i = 0; i < 200 && kl_atomic_load_int(&mock_tls_shutdowns) == 0; i++)
                kl_test_sleep_ms(10);
        } else {
            got[mode] = (size_t)read_response(fd, buf, sizeof buf, 1000);   /* to the server's close */
            kl_test_closesock(fd);
            kl_test_sleep_ms(50);
        }
        kl_atomic_store_int(&mock_tls_write_fail, 0);
        shutdowns[mode] = kl_atomic_load_int(&mock_tls_shutdowns);
        logged[mode] = kl_atomic_load_int(&g_cn_logged);
        failed[mode] = kl_atomic_load_int(&g_cn_failed);
        after[mode] = kl_atomic_load_int(&mock_tls_io_after_fail);
        printf("  %s: %zu bytes read, %d close_notify, %d logged, %d session calls after the "
               "failure\n", name[mode], got[mode], shutdowns[mode], logged[mode], after[mode]);
    }
    kl_http_server_stop(&cn_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&cn_srv);
    int after_free = kl_atomic_load_int(&mock_tls_shutdowns);
    ASSERT_GT(got[0], (size_t)0);
    EXPECT_EQ(1, shutdowns[0]);                /* an ordinary end: close_notify, once */
    EXPECT_EQ(1, logged[0]);
    EXPECT_EQ(0, failed[0]);                   /* COMPLETED */
    EXPECT_EQ(0, shutdowns[1]);                /* was 1: close_notify on the failed session */
    EXPECT_EQ(1, logged[1]);                   /* 3.x: 0 (a failed response was not logged) */
    EXPECT_EQ(1, failed[1]);                   /* exactly one entry, FAILED */
    EXPECT_EQ(0, shutdowns[2]);                /* was 1 */
    EXPECT_EQ(1, logged[2]);                   /* 3.x: 0 */
    EXPECT_EQ(1, failed[2]);
    EXPECT_EQ(0, after[1]);                    /* no read, write or shutdown on the failed session */
    EXPECT_EQ(0, after[2]);                    /* was > 0: the driver wrote the rest to it */
    EXPECT_EQ(shutdowns[2], after_free);       /* the teardown did not send it either */
}

/* ── Every core write path that fails a TLS session marks its connection ───────────────────────
 * Each path that writes to the session and sees it fail must mark the connection, so that it ends
 * with no close_notify: a 100 Continue (conn_write_all), a 413 before the drain, a stream's chunk,
 * its end and its begin (on a server connection all three go through the outbound buffer the begin
 * enables, so the drain writer is the path that marks; the direct paths of a response with no
 * buffer are covered by the send_fail unit tests), a stream with an outbound buffer the handler
 * enabled itself, and on a completion loop the encryption of a buffered response
 * (comp_tls_queue_plaintext). On a completion loop the 413 case also shows the drain is not entered:
 * its drain decrypts what arrives through the session (the readiness drain reads the socket raw). The readiness paths use the
 * mock's socket-mode failure, the completion one its engine-mode failure; each case runs where its
 * path is the one taken. A connection closed after any of them gets no tls->shutdown, and the session
 * no further read or write at all (the mock counts I/O on a session after its failed write): a
 * rejection answer (413) that fails does not enter the drain, which would read the session. Before
 * (or with the mark dropped at that path): its release sent close_notify on the failed session, and
 * the drain after a failed 413 read it. */
enum { MP_CONTINUE, MP_REJECT, MP_CHUNK, MP_END, MP_BEGIN, MP_DRAIN, MP_COMP, MP_COUNT };
static KlHttpServer mp_srv;
static int g_mp_mode;
static void handle_mp(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    switch (kl_atomic_load_int(&g_mp_mode)) {
    case MP_CHUNK:
        if (kl_http_response_begin_stream(res, 200, &w, &wc) == 0) {
            kl_atomic_store_int(&mock_tls_write_fail, 1);
            (void)w(wc, "chunk", 5);
        }
        break;
    case MP_END:
        if (kl_http_response_begin_stream(res, 200, &w, &wc) == 0 && w(wc, "chunk", 5) == 0) {
            kl_atomic_store_int(&mock_tls_write_fail, 1);
            (void)kl_http_response_end_stream(res);
        }
        break;
    case MP_BEGIN:
        kl_atomic_store_int(&mock_tls_write_fail, 1);
        (void)kl_http_response_begin_stream(res, 200, &w, &wc);
        break;
    case MP_DRAIN:
        if (kl_http_response_enable_drain(res, res->alloc, 0) == 0 &&
            kl_http_response_begin_stream(res, 200, &w, &wc) == 0) {
            kl_atomic_store_int(&mock_tls_write_fail, 1);
            (void)w(wc, "chunk", 5);
        }
        break;
    case MP_COMP:
        kl_http_response_json(res, 200, "{\"ok\":true}", 11);
        kl_atomic_store_int(&mock_tls_comp_write_fail, 1);   /* the driver's encryption fails */
        break;
    default:                                               /* MP_CONTINUE: never reached */
        kl_http_response_json(res, 200, "{\"ok\":true}", 11);
        break;
    }
}

UTEST(tls_integration, every_path_that_fails_a_session_marks_its_connection) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .tls = &tls_cfg, .max_connections = 4,
                               .max_body_size = 64 };
    ASSERT_EQ(0, kl_http_server_init(&mp_srv, &cfg));
    kl_http_server_route(&mp_srv, "GET", "/mp", handle_mp, NULL, NULL);
    kl_http_server_route(&mp_srv, "POST", "/mp", handle_mp, NULL, kl_http_body_reader_buffer);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &mp_srv);
    wait_for_bind(&mp_srv);
    int comp = (kl_internal_event_caps(&kl_http_server_event_ctx(&mp_srv)->loop) & KL_EVENT_CAP_COMPLETION) != 0;
    static const char *const name[MP_COUNT] = { "100 Continue", "413 then the drain", "stream chunk", "stream end",
                                                "stream begin", "drain writer", "completion encryption" };
    int ran = 0;
    for (int mode = 0; mode < MP_COUNT; mode++) {
        /* The paths this loop takes: readiness all but the completion encryption; a completion loop
         * that, and the 413 (its engine-mode failure), whose drain would decrypt the session. */
        if (comp ? (mode != MP_COMP && mode != MP_REJECT) : mode == MP_COMP) continue;
        kl_atomic_store_int(&g_mp_mode, mode);
        kl_atomic_store_int(&mock_tls_shutdowns, 0);
        kl_atomic_store_int(&mock_tls_io_after_fail, 0);
        int fd = connect_to(kl_http_server_bound_port(&mp_srv));
        ASSERT_TRUE(fd >= 0);
        if (mode == MP_CONTINUE || (mode == MP_REJECT && !comp)) kl_atomic_store_int(&mock_tls_write_fail, 1);
        if (mode == MP_REJECT && comp) kl_atomic_store_int(&mock_tls_comp_write_fail, 1);
        const char *rq = mode == MP_CONTINUE
            ? "POST /mp HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nExpect: 100-continue\r\n\r\n"
            : mode == MP_REJECT
            ? "POST /mp HTTP/1.1\r\nHost: x\r\nContent-Length: 100000\r\n\r\n0123456789"
            : "GET /mp HTTP/1.1\r\nHost: x\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        if (mode == MP_REJECT) {                           /* more of the body: a drain reads it */
            kl_test_sleep_ms(100);
            (void)kl_test_sockwrite(fd, "0123456789", 10);
        }
        char buf[1024];
        kl_ssize_t got = read_response(fd, buf, sizeof buf, 1000);   /* to the server's close */
        kl_test_closesock(fd);
        kl_test_sleep_ms(50);
        kl_atomic_store_int(&mock_tls_write_fail, 0);
        kl_atomic_store_int(&mock_tls_comp_write_fail, 0);
        int sd = kl_atomic_load_int(&mock_tls_shutdowns);
        int after = kl_atomic_load_int(&mock_tls_io_after_fail);
        printf("  %s: %zd bytes read, %d close_notify, %d session calls after the failure\n",
               name[mode], (ssize_t)got, sd, after);
        EXPECT_EQ(0, sd);                                   /* was 1 with the path's mark dropped */
        EXPECT_EQ(0, after);
        ran++;
    }
    kl_http_server_stop(&mp_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&mp_srv);
    ASSERT_GT(ran, 0);
}

/* ── A stream whose write is only deferred is not failed ────────────────────────────────────────
 * The other side of the contract at server level: a stream's write through its outbound buffer that
 * the session defers once (WANT_WRITE, 0) and that then completes is ordinary progress. The
 * connection is not marked: the response completes, the connection is kept alive and answers the
 * next request, and when the client closes it the server's close_notify goes out, exactly once. A
 * session marked failed on a WANT_WRITE would close it with no close_notify. */
static KlHttpServer ww_srv;
static int g_ww_first;
static void handle_ww(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    if (!kl_atomic_load_int(&g_ww_first)) {                /* a later request: plain */
        kl_http_response_json(res, 200, "{\"ok\":true}", 11);
        return;
    }
    kl_atomic_store_int(&g_ww_first, 0);
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    kl_atomic_store_int(&mock_tls_write_want, 1);          /* the next write is deferred once */
    if (kl_http_response_begin_stream(res, 200, &w, &wc) == 0) {
        (void)w(wc, "deferred", 8);
        (void)kl_http_response_end_stream(res);
    }
}

UTEST(tls_integration, a_stream_whose_write_was_deferred_is_not_failed) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .tls = &tls_cfg, .max_connections = 4 };
    ASSERT_EQ(0, kl_http_server_init(&ww_srv, &cfg));
    kl_http_server_route(&ww_srv, "GET", "/ww", handle_ww, NULL, NULL);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &ww_srv);
    wait_for_bind(&ww_srv);
    if (kl_internal_event_caps(&kl_http_server_event_ctx(&ww_srv)->loop) & KL_EVENT_CAP_COMPLETION) {
        kl_http_server_stop(&ww_srv);
        kl_internal_plat_thread_join(&tid);
        kl_http_server_free(&ww_srv);
        UTEST_SKIP("completion loop: the mock's socket-mode WANT_WRITE is not used there");
    }
    kl_atomic_store_int(&g_ww_first, 1);
    kl_atomic_store_int(&mock_tls_shutdowns, 0);
    kl_atomic_store_int(&mock_tls_io_after_fail, 0);
    char first[1024], second[1024];
    first[0] = second[0] = '\0';
    int fd = connect_to(kl_http_server_bound_port(&ww_srv));
    ASSERT_TRUE(fd >= 0);
    const char *rq = "GET /ww HTTP/1.1\r\nHost: x\r\n\r\n";   /* keep-alive */
    (void)kl_test_sockwrite(fd, rq, strlen(rq));
    kl_ssize_t n1 = read_response(fd, first, sizeof first, 500);   /* to the terminating chunk */
    (void)kl_test_sockwrite(fd, rq, strlen(rq));                   /* the same connection again */
    kl_ssize_t n2 = read_one_response(fd, second, sizeof second, 1000);
    kl_test_closesock(fd);                                        /* the client ends it */
    for (int i = 0; i < 200 && kl_atomic_load_int(&mock_tls_shutdowns) == 0; i++)
        kl_test_sleep_ms(10);
    kl_test_sleep_ms(50);
    int sd = kl_atomic_load_int(&mock_tls_shutdowns);
    kl_http_server_stop(&ww_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&ww_srv);
    kl_atomic_store_int(&mock_tls_write_want, 0);
    int whole = strstr(first, "deferred") != NULL && strstr(first, "0\r\n\r\n") != NULL;
    int reused = strstr(second, "HTTP/1.1 200") != NULL;
    printf("  deferred stream: %zd bytes (whole %d), second request %zd bytes (answered %d), "
           "%d close_notify\n", (ssize_t)n1, whole, (ssize_t)n2, reused, sd);
    EXPECT_TRUE(whole);
    EXPECT_TRUE(reused);                       /* a marked connection would not be kept */
    EXPECT_EQ(1, sd);                          /* was 0 with a WANT_WRITE marking the session */
}

UTEST_MAIN();
