/*
 * test_completion_output.c: server output on a completion loop never blocks the loop, and goes out in
 * order and in full.
 *
 * On a completion loop the TLS output already leaves through one ordered, overlapped per-connection
 * queue. Plaintext output did not: a streamed response, WebSocket frames and HTTP/2 frames were sent
 * with a synchronous send on the loop thread, and io_uring and IOCP accepted sockets are blocking, so
 * a client that stops reading stalled every connection on the loop. Readiness loops use WRITE
 * interest and pass most of these tests either way; those exist for the completion lanes. The last
 * two are readiness cases: output buffered while the connection had no WRITE interest.
 */
#include "utest.h"
#if !defined(_WIN32)
#include <sys/resource.h>
#endif
#include <keel/keel.h>
#include <keel/tls.h>
#include "net_compat.h"
#include "server_stats_probe.h"   /* kl_http_server_stats of a running server, from this thread */
#include "atomic_flags.h"        /* flags shared by loop callbacks and the test thread */
#include "mock_tls.h"
#include "event_caps.h"
#include "http_internal.h"              /* kl_internal_comp_http2_queue_full / kl_internal_comp_ws_queue_full */
#include "http_conn_internal.h"          /* white-box: the server-side socket, to shrink its send buffer */
#include "websocket_server_internal.h"   /* white-box: the WebSocket's connection */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "platform_thread.h"
#include "kl_atomic.h"        /* the late-install tests' cross-thread flags */
#include "event_builtin.h"   /* the compiled-in backend, wrapped as a runtime provider */
#include "completion.h"      /* kl_comp_ops_builtin, KlCompletionOps.send_max */
#include "socket.h"          /* KL_SOCK_CAP_OVERLAPPED: a provider stamped without it */
#include <stdio.h>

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

/* A 4 KiB receive buffer set BEFORE connecting, so a client that then never reads stops the
 * server's sends quickly. rcvbuf 0 leaves the default. */
static int connect_rcvbuf(int port, int rcvbuf) {
    int fd = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    if (rcvbuf > 0)
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, (const char *)&rcvbuf, sizeof rcvbuf);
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

/* Read until the peer closes, `timeout_ms` passes with nothing to read, or the buffer is full.
 * *closed is set when the read ended on the peer's close. */
static kl_ssize_t read_until_close(int fd, char *buf, size_t buflen, int timeout_ms, int *closed) {
    kl_ssize_t total = 0;
    *closed = 0;
    while (total < (kl_ssize_t)buflen - 1) {
        int pr = kl_test_poll1(fd, 0, timeout_ms);
        if (pr <= 0) break;
        kl_ssize_t n = kl_test_sockread(fd, buf + total, buflen - (size_t)total - 1);
        if (n == 0) { *closed = 1; break; }
        if (n < 0) break;
        total += n;
    }
    buf[total] = '\0';
    return total;
}

/* One /hello request on a fresh connection; 1 if it was answered within 2 s. */
static int hello_answered(int port) {
    char buf[1024];
    int closed = 0;
    buf[0] = '\0';
    int b = connect_rcvbuf(port, 0);
    if (b < 0) return 0;
    const char *rq = "GET /hello HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    (void)kl_test_sockwrite(b, rq, strlen(rq));
    (void)read_until_close(b, buf, sizeof buf, 2000, &closed);
    kl_test_closesock(b);
    return strstr(buf, "200 OK") != NULL;
}

/* ── A plaintext stream to a client that stops reading ────────────────────────────────────────── */

#define BIG_CHUNK  (64 * 1024)
#define BIG_CHUNKS 1024                                    /* 64 MiB: more than any socket buffers */
static char g_big_chunk[BIG_CHUNK];

static void handle_bigstream(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    if (kl_http_response_begin_stream(res, 200, &w, &wc) < 0) return;
    memset(g_big_chunk, 'P', sizeof g_big_chunk);
    for (int i = 0; i < BIG_CHUNKS; i++) w(wc, g_big_chunk, sizeof g_big_chunk);
    kl_http_response_end_stream(res);
}

static KlHttpServer st_srv;

UTEST(completion_output, a_stalled_stream_reader_does_not_block_other_connections) {
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 8 };
    ASSERT_EQ(0, kl_http_server_init(&st_srv, &cfg));
    kl_http_server_route(&st_srv, "GET", "/big", handle_bigstream, NULL, NULL);
    kl_http_server_route(&st_srv, "GET", "/hello", handle_hello, NULL, NULL);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &st_srv);
    wait_for_bind(&st_srv);
    int port = kl_http_server_bound_port(&st_srv);

    int a = connect_rcvbuf(port, 4096);                    /* asks for 64 MiB, then reads nothing */
    if (a >= 0) {
        const char *rq = "GET /big HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(a, rq, strlen(rq));
    }
    kl_test_sleep_ms(300);                                 /* the server is now stuck on A, or not */
    int answered = hello_answered(port);
    if (a >= 0) kl_test_closesock(a);                      /* unblocks a loop stuck on A */
    kl_http_server_stop(&st_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&st_srv);
    ASSERT_TRUE(answered);                                 /* was (completion): no answer in 2 s */
}

/* ── WebSocket frames to a client that stops reading ──────────────────────────────────────────── */

static void ws_open_big(KlWsServerConn *ws, void *ud) {
    (void)ud;
    memset(g_big_chunk, 'W', sizeof g_big_chunk);
    for (int i = 0; i < BIG_CHUNKS; i++)
        if (kl_ws_server_send_binary(ws, g_big_chunk, sizeof g_big_chunk) < 0) break;
}

static KlHttpServer ws_srv;

UTEST(completion_output, a_stalled_websocket_reader_does_not_block_other_connections) {
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 8 };
    ASSERT_EQ(0, kl_http_server_init(&ws_srv, &cfg));
    KlWsServerConfig wcfg;
    kl_ws_server_config_init(&wcfg);
    wcfg.callbacks.on_open = ws_open_big;
    ASSERT_EQ(0, kl_http_server_ws_upgrade(&ws_srv, "/ws", &wcfg));
    kl_http_server_route(&ws_srv, "GET", "/hello", handle_hello, NULL, NULL);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &ws_srv);
    wait_for_bind(&ws_srv);
    int port = kl_http_server_bound_port(&ws_srv);

    int a = connect_rcvbuf(port, 4096);                    /* upgrades, is sent 64 MiB, reads nothing */
    if (a >= 0) {
        const char *rq = "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                         "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                         "Sec-WebSocket-Version: 13\r\n\r\n";
        (void)kl_test_sockwrite(a, rq, strlen(rq));
    }
    kl_test_sleep_ms(300);
    int answered = hello_answered(port);
    if (a >= 0) kl_test_closesock(a);
    kl_http_server_stop(&ws_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&ws_srv);
    ASSERT_TRUE(answered);                                 /* was (completion): no answer in 2 s */
}

/* ── Auto-ping while a slow reader takes a WebSocket backlog ──────────────────────────────────── */

#define SLOW_CHUNKS 256                                    /* 16 MiB: seconds at the reader's pace */

static void ws_open_backlog(KlWsServerConn *ws, void *ud) {
    (void)ud;
    (void)kl_ws_server_enable_drain(ws, 0);                /* readiness: buffer it all (unlimited) */
    memset(g_big_chunk, 'S', sizeof g_big_chunk);
    for (int i = 0; i < SLOW_CHUNKS; i++)
        if (kl_ws_server_send_binary(ws, g_big_chunk, sizeof g_big_chunk) < 0) break;
}

static uint64_t g_sw_closed_ms;                            /* when the server let the connection go */
static int g_sw_close_code;                                /* and with which close code */
static void ws_close_backlog(KlWsServerConn *ws, uint16_t code, const char *reason, size_t len,
                             void *ud) {
    (void)ws; (void)reason; (void)len; (void)ud;
    if (g_sw_closed_ms == 0) { g_sw_closed_ms = kl_monotonic_ms(); g_sw_close_code = code; }
}

/* The client's view of the server's frames: headers parsed incrementally, payloads skipped, PINGs
 * answered with a masked PONG, a CLOSE noted. */
typedef struct {
    uint8_t  hdr[14];
    size_t   hdr_len, hdr_need;
    uint64_t remain;
    int      opcode;
    uint8_t  ctrl[125];
    size_t   ctrl_len;
    int      pings, close_seen;
} SlowWsReader;

static void slow_ws_feed(SlowWsReader *r, int fd, const uint8_t *p, size_t n) {
    while (n > 0) {
        if (r->remain == 0 && r->hdr_need == 0) { r->hdr_len = 0; r->hdr_need = 2; }
        if (r->hdr_len < r->hdr_need) {                    /* frame header */
            r->hdr[r->hdr_len++] = *p++;
            n--;
            if (r->hdr_len == 2) {
                unsigned l7 = r->hdr[1] & 0x7F;
                r->hdr_need = 2 + (l7 == 126 ? 2 : l7 == 127 ? 8 : 0);
            }
            if (r->hdr_len < r->hdr_need) continue;
            unsigned l7 = r->hdr[1] & 0x7F;
            uint64_t len = l7;
            if (l7 == 126) len = ((uint64_t)r->hdr[2] << 8) | r->hdr[3];
            if (l7 == 127) { len = 0; for (int i = 2; i < 10; i++) len = (len << 8) | r->hdr[i]; }
            r->opcode = r->hdr[0] & 0x0F;
            r->remain = len;
            r->ctrl_len = 0;
            r->hdr_need = 0;
            if (r->opcode == 0x8) r->close_seen = 1;
        } else {                                           /* payload */
            size_t take = r->remain < n ? (size_t)r->remain : n;
            if (r->opcode >= 0x8 && r->ctrl_len + take <= sizeof r->ctrl) {
                memcpy(r->ctrl + r->ctrl_len, p, take);
                r->ctrl_len += take;
            }
            r->remain -= take;
            p += take;
            n -= take;
        }
        if (r->hdr_need == 0 && r->remain == 0 && r->opcode == 0x9) {   /* a whole PING: PONG it */
            uint8_t pong[2 + 4 + 125];
            static const uint8_t mask[4] = {1, 2, 3, 4};
            pong[0] = 0x8A;
            pong[1] = (uint8_t)(0x80 | r->ctrl_len);
            memcpy(pong + 2, mask, 4);
            for (size_t i = 0; i < r->ctrl_len; i++) pong[6 + i] = r->ctrl[i] ^ mask[i & 3];
            (void)kl_test_sockwrite(fd, (const char *)pong, 6 + r->ctrl_len);
            r->pings++;
            r->opcode = 0;
        }
    }
}

static KlHttpServer sw_srv;

/* A client that reads a large backlog slowly, answering every ping it gets to, is alive. Its PONG
 * cannot arrive while the ping waits behind the backlog, and on a completion loop no receive is
 * even posted while the connection's output is queued: the connection was failed with Close 1001 at
 * the second ping interval and closed under the reader. The backlog moving is the answer.
 *
 * Not on Windows: its loopback takes the whole backlog into the kernel at once (one overlapped send
 * that completes at once on IOCP, non-blocking sends that never fill on WSAPoll), so the server
 * holds no backlog and sees an unanswered ping like any other (the ping is behind data it can no
 * longer see). Readiness elsewhere (the backlog waits in the drain), io_uring and pollcomp (bounded
 * socket buffers, the send moves in parts) are where it applies. */
UTEST(completion_output, a_slow_websocket_reader_answering_pings_is_kept_alive) {
#if defined(_WIN32)
    UTEST_SKIP("Windows loopback takes the whole backlog into the kernel at once");
#endif
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 8 };
    ASSERT_EQ(0, kl_http_server_init(&sw_srv, &cfg));
    KlWsServerConfig wcfg;
    kl_ws_server_config_init(&wcfg);
    wcfg.callbacks.on_open = ws_open_backlog;
    wcfg.callbacks.on_close = ws_close_backlog;
    wcfg.ping_interval_ms = 100;
    g_sw_closed_ms = 0;
    g_sw_close_code = 0;
    uint64_t sw_start_ms = kl_monotonic_ms();
    ASSERT_EQ(0, kl_http_server_ws_upgrade(&sw_srv, "/ws", &wcfg));
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &sw_srv);
    wait_for_bind(&sw_srv);

    SlowWsReader rd;
    memset(&rd, 0, sizeof rd);
    int closed = 0, upgraded = 0;
    size_t got = 0;
    int fd = connect_rcvbuf(kl_http_server_bound_port(&sw_srv), 4096);
    if (fd >= 0) {
        const char *rq = "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                         "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                         "Sec-WebSocket-Version: 13\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        static uint8_t buf[16 * 1024];
        char head[1024];
        size_t head_len = 0;
        uint64_t start = kl_monotonic_ms();
        while (kl_monotonic_ms() - start < 4000) {         /* a completion loop sweeps ~1/s */
            if (kl_test_poll1(fd, 0, 50) <= 0) continue;
            size_t want = upgraded ? sizeof buf : 1;       /* the 101 a byte at a time */
            kl_ssize_t n = kl_test_sockread(fd, buf, want);
            if (n <= 0) { closed = 1; break; }
            if (!upgraded) {
                if (head_len < sizeof head - 1) head[head_len++] = (char)buf[0];
                head[head_len] = '\0';
                if (strstr(head, "\r\n\r\n")) upgraded = strstr(head, " 101 ") != NULL;
                continue;
            }
            got += (size_t)n;
            slow_ws_feed(&rd, fd, buf, (size_t)n);
            if (rd.close_seen) break;
            kl_test_sleep_ms(10);                          /* a slow reader */
        }
    }
    uint64_t client_done_ms = kl_monotonic_ms();
    if (fd >= 0) kl_test_closesock(fd);
    kl_http_server_stop(&sw_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&sw_srv);
    int released_early = g_sw_closed_ms != 0 && g_sw_closed_ms < client_done_ms;
    printf("  slow reader: %zu bytes in 4 s, pings answered %d, close %d, eof %d, released early %d"
           " (server close code %d at %d ms)\n",
           got, rd.pings, rd.close_seen, closed, released_early, g_sw_close_code,
           g_sw_closed_ms ? (int)(g_sw_closed_ms - sw_start_ms) : -1);
    ASSERT_TRUE(upgraded);
    ASSERT_GT(got, (size_t)0);
    ASSERT_LT(got, (size_t)SLOW_CHUNKS * BIG_CHUNK);       /* still going: the test covered it */
    ASSERT_FALSE(released_early);                          /* was: failed at the second interval */
    ASSERT_FALSE(rd.close_seen);                           /* was: Close 1001 */
    ASSERT_FALSE(closed);                                  /* was: the connection closed */
}

/* ── 100 Continue over TLS ────────────────────────────────────────────────────────────────────── */

static void handle_upload(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_json(res, 200, "{\"ok\":true}", 11);
}

static KlHttpServer ct_srv;

/* On a completion loop the 100 Continue went into the TLS engine's output and stayed there until the
 * final response: a client that waits for it before sending the body (as curl does, for a second)
 * waited for nothing. */
UTEST(completion_output, tls_100_continue_is_sent_before_the_body) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .tls = &tls_cfg, .max_connections = 8 };
    ASSERT_EQ(0, kl_http_server_init(&ct_srv, &cfg));
    kl_http_server_route(&ct_srv, "POST", "/up", handle_upload, NULL, kl_http_body_reader_buffer);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &ct_srv);
    wait_for_bind(&ct_srv);

    char interim[256], final[1024];
    int closed = 0;
    interim[0] = final[0] = '\0';
    int fd = connect_rcvbuf(kl_http_server_bound_port(&ct_srv), 0);
    if (fd >= 0) {
        const char *rq = "POST /up HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n"
                         "Expect: 100-continue\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        kl_ssize_t n = 0;                                  /* the interim response, before any body */
        if (kl_test_poll1(fd, 0, 1000) > 0)
            n = kl_test_sockread(fd, interim, sizeof interim - 1);
        interim[n > 0 ? n : 0] = '\0';
        (void)kl_test_sockwrite(fd, "hello", 5);
        (void)read_until_close(fd, final, sizeof final, 2000, &closed);
        kl_test_closesock(fd);
    }
    kl_http_server_stop(&ct_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&ct_srv);
    ASSERT_TRUE(strstr(interim, "100 Continue") != NULL);  /* was (completion): nothing in 1 s */
    ASSERT_TRUE(strstr(interim, "200 OK") != NULL || strstr(final, "200 OK") != NULL);
}

/* ── A streamed response that does not belong to a pooled connection ─────────────────────────────
 * On a completion loop a streamed response hands its bytes to its connection's output queue,
 * found from the response's address inside the connection. An HTTP/2 stream's response is not
 * inside a connection: the lookup read and wrote unrelated memory. A response that is not a pooled
 * connection's own must be refused. Built on the heap with nothing around it, so a stray lookup
 * reads out of bounds (caught on the sanitizer lanes). */
static KlHttpServer own_srv;

UTEST(completion_output, a_streamed_response_outside_a_pooled_connection_is_refused) {
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4 };
    ASSERT_EQ(0, kl_http_server_init(&own_srv, &cfg));
    KlAllocator alloc = kl_allocator_default();
    KlHttpResponse *res = (KlHttpResponse *)malloc(sizeof *res);
    ASSERT_TRUE(res != NULL);
    ASSERT_EQ(0, kl_http_response_init(res, &alloc));
    res->ctx = kl_http_server_event_ctx(&own_srv);
    res->conn_fd = KL_INVALID_SOCKET;
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    int rc = kl_http_response_begin_stream(res, 200, &w, &wc);
    if (rc == 0) rc = w(wc, "x", 1);
    kl_http_response_free(res);
    free(res);
    kl_http_server_free(&own_srv);
    ASSERT_EQ(-1, rc);
}

/* ── Long transfers that keep moving are not idle ─────────────────────────────────────────────── */

/* Read everything until the peer closes, slowly but steadily (64 KiB, then a pause). Returns the
 * byte count; *closed when the read ended on the peer's close. */
static size_t read_paced(int fd, int pause_ms, int *closed) {
    static char chunk[64 * 1024];
    size_t total = 0;
    *closed = 0;
    for (;;) {
        if (kl_test_poll1(fd, 0, 3000) <= 0) break;
        kl_ssize_t n = kl_test_sockread(fd, chunk, sizeof chunk);
        if (n == 0) { *closed = 1; break; }
        if (n < 0) break;
        total += (size_t)n;
        kl_test_sleep_ms(pause_ms);
    }
    return total;
}

#define LONG_BYTES (16u * 1024u * 1024u)

/* A streamed response produced in the handler is one output queue on a completion loop, closed once
 * it is out. Its send moved bytes the whole time, but the sweep's check for a connection closing
 * after its output ran before send progress was counted, so it was released at read_timeout_ms.
 * 960 KiB fits the stream's outbound buffer, so readiness takes it too; the client reads it slowly
 * enough to outlast a 200 ms read timeout. */
#define LONG_STREAM_CHUNKS 15
static void handle_long_stream(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    if (kl_http_response_begin_stream(res, 200, &w, &wc) < 0) return;
    memset(g_big_chunk, 'S', sizeof g_big_chunk);
    for (int i = 0; i < LONG_STREAM_CHUNKS; i++) w(wc, g_big_chunk, sizeof g_big_chunk);
    kl_http_response_end_stream(res);
}

static KlHttpServer ls_srv;

UTEST(completion_output, a_long_streamed_download_that_moves_is_not_timed_out) {
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4, .read_timeout_ms = 200 };
    ASSERT_EQ(0, kl_http_server_init(&ls_srv, &cfg));
    kl_http_server_route(&ls_srv, "GET", "/long", handle_long_stream, NULL, NULL);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &ls_srv);
    wait_for_bind(&ls_srv);
    size_t got = 0;
    int closed = 0;
    int fd = connect_rcvbuf(kl_http_server_bound_port(&ls_srv), 16 * 1024);
    if (fd >= 0) {
        const char *rq = "GET /long HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        got = read_paced(fd, 40, &closed);
        kl_test_closesock(fd);
    }
    kl_http_server_stop(&ls_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&ls_srv);
    ASSERT_TRUE(got > (size_t)LONG_STREAM_CHUNKS * BIG_CHUNK);   /* was (completion): cut at ~200 ms */
    ASSERT_TRUE(closed);
}

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
/* A file body goes out zero-copy as one send op. On pollcomp the file bytes it moved were not
 * counted as progress (only the head), so a long download was cut at read_timeout_ms. */
static char g_long_file[64];
static void handle_long_file(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    int fd = open(g_long_file, O_RDONLY);
    if (fd < 0) { kl_http_response_json(res, 500, "{}", 2); return; }
    kl_http_response_file(res, fd, LONG_BYTES);
}

static KlHttpServer lf_srv;

UTEST(completion_output, a_long_file_download_that_moves_is_not_timed_out) {
    snprintf(g_long_file, sizeof g_long_file, "/tmp/keel_long_file_%d", (int)getpid());
    int wfd = open(g_long_file, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    ASSERT_TRUE(wfd >= 0);
    memset(g_big_chunk, 'F', sizeof g_big_chunk);
    for (unsigned i = 0; i < LONG_BYTES / BIG_CHUNK; i++)
        ASSERT_EQ((long)BIG_CHUNK, (long)write(wfd, g_big_chunk, BIG_CHUNK));
    close(wfd);
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4, .read_timeout_ms = 400 };
    ASSERT_EQ(0, kl_http_server_init(&lf_srv, &cfg));
    kl_http_server_route(&lf_srv, "GET", "/file", handle_long_file, NULL, NULL);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &lf_srv);
    wait_for_bind(&lf_srv);
    size_t got = 0;
    int closed = 0;
    int fd = connect_rcvbuf(kl_http_server_bound_port(&lf_srv), 16 * 1024);
    if (fd >= 0) {
        const char *rq = "GET /file HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        got = read_paced(fd, 10, &closed);
        kl_test_closesock(fd);
    }
    kl_http_server_stop(&lf_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&lf_srv);
    unlink(g_long_file);
    ASSERT_TRUE(got > (size_t)LONG_BYTES);                 /* was (pollcomp): cut at ~400 ms */
    ASSERT_TRUE(closed);
}
#endif

/* ── WebSocket output to a client that stops reading is bounded ───────────────────────────────── */

/* Every frame went onto the output queue, which took everything, so sending to a client that never
 * reads grew server memory without bound (a WebSocket connection is exempt from the idle sweep). A
 * send must start failing once the backlog is large, as it does on readiness once the socket fills. */
static int g_ws_sent_ok;
static void ws_open_flood(KlWsServerConn *ws, void *ud) {
    (void)ud;
    memset(g_big_chunk, 'B', sizeof g_big_chunk);
    int sent = 0;
    for (int i = 0; i < BIG_CHUNKS; i++) {
        if (kl_ws_server_send_binary(ws, g_big_chunk, sizeof g_big_chunk) < 0) break;
        sent++;
    }
    T_STORE(g_ws_sent_ok, sent);
}

static KlHttpServer wsb_srv;

UTEST(completion_output, a_websocket_backlog_to_a_stalled_reader_is_bounded) {
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4 };
    ASSERT_EQ(0, kl_http_server_init(&wsb_srv, &cfg));
    KlWsServerConfig wcfg;
    kl_ws_server_config_init(&wcfg);
    wcfg.callbacks.on_open = ws_open_flood;
    ASSERT_EQ(0, kl_http_server_ws_upgrade(&wsb_srv, "/ws", &wcfg));
    g_ws_sent_ok = -1;
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &wsb_srv);
    wait_for_bind(&wsb_srv);
    int a = connect_rcvbuf(kl_http_server_bound_port(&wsb_srv), 4096);
    if (a >= 0) {
        const char *rq = "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                         "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                         "Sec-WebSocket-Version: 13\r\n\r\n";
        (void)kl_test_sockwrite(a, rq, strlen(rq));
    }
    for (int i = 0; i < 300 && T_LOAD(g_ws_sent_ok) < 0; i++) kl_test_sleep_ms(10);
    kl_test_sleep_ms(200);
    int sent_ok = T_LOAD(g_ws_sent_ok);
    if (a >= 0) kl_test_closesock(a);
    kl_http_server_stop(&wsb_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&wsb_srv);
    ASSERT_TRUE(sent_ok >= 0);
    ASSERT_LT(sent_ok, BIG_CHUNKS);                        /* was (completion): all 64 MiB accepted */
}

/* The bound applies to the proposed write, not only to bytes already queued. With an empty queue a
 * single payload larger than 1 MiB used to be accepted in full before later writes saw backpressure. */
#define OVERSIZED_FRAME_BYTES ((1024u * 1024u) + 1u)
static char g_oversized_frame[OVERSIZED_FRAME_BYTES];
static int g_oversized_frame_rc;

static void ws_open_oversized_frame(KlWsServerConn *ws, void *ud) {
    (void)ud;
    memset(g_oversized_frame, 'O', sizeof g_oversized_frame);
    g_oversized_frame_rc = kl_ws_server_send_binary(ws, g_oversized_frame,
                                                     sizeof g_oversized_frame);
}

static KlHttpServer wso_srv;

/* An HTTP/2 session hands over a frame whole and keeps one the queue refuses, so a frame larger than
 * the whole bound was refused for good, even by an idle queue, and its connection never sent again.
 * An idle queue now takes it; the bound still holds everything queued behind it. A WebSocket, whose
 * drain splits a large backlog into pieces, keeps the strict bound. */
UTEST(completion_output, one_http2_frame_larger_than_the_queue_bound_goes_out_when_idle) {
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 2 };
    ASSERT_EQ(0, kl_http_server_init(&wso_srv, &cfg));
    int completion = (kl_internal_event_caps(&wso_srv.ev.loop) & KL_EVENT_CAP_COMPLETION) != 0;
    kl_http_server_free(&wso_srv);
    if (!completion) UTEST_SKIP("The transport queue allowance applies only to completion backends");

    const size_t bound = (size_t)1 << 20;
    KlHttpConn c;
    memset(&c, 0, sizeof(c));
    c.state = KL_HTTP_CONN_HTTP2;
    EXPECT_EQ(0, kl_internal_comp_http2_queue_full(&c, bound));
    EXPECT_EQ(0, kl_internal_comp_http2_queue_full(&c, 2 * bound));   /* was 1: refused while idle, forever */
    c.comp_tlsq_len = 1;                                     /* one byte waiting to be posted */
    EXPECT_EQ(1, kl_internal_comp_http2_queue_full(&c, 2 * bound));
    EXPECT_EQ(1, kl_internal_comp_http2_queue_full(&c, bound));       /* the allowance, not the frame, is short */
    EXPECT_EQ(0, kl_internal_comp_http2_queue_full(&c, bound - 1));
    c.comp_tlsq_len = 0;
    c.state = KL_HTTP_CONN_WEBSOCKET;
    EXPECT_EQ(1, kl_internal_comp_ws_queue_full(&c, 2 * bound));      /* a WebSocket keeps the strict bound */
}

UTEST(completion_output, one_oversized_websocket_write_cannot_cross_the_queue_bound) {
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 2 };
    ASSERT_EQ(0, kl_http_server_init(&wso_srv, &cfg));
    if (!(kl_internal_event_caps(&wso_srv.ev.loop) & KL_EVENT_CAP_COMPLETION)) {
        kl_http_server_free(&wso_srv);
        UTEST_SKIP("The transport queue allowance applies only to completion backends");
    }
    KlWsServerConfig wcfg;
    kl_ws_server_config_init(&wcfg);
    wcfg.callbacks.on_open = ws_open_oversized_frame;
    ASSERT_EQ(0, kl_http_server_ws_upgrade(&wso_srv, "/ws", &wcfg));
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &wso_srv);
    wait_for_bind(&wso_srv);
    g_oversized_frame_rc = 1;
    int fd = connect_rcvbuf(kl_http_server_bound_port(&wso_srv), 4096);
    if (fd >= 0) {
        const char *rq = "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                         "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                         "Sec-WebSocket-Version: 13\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
    }
    for (int i = 0; i < 300 && g_oversized_frame_rc == 1; i++) kl_test_sleep_ms(10);
    if (fd >= 0) kl_test_closesock(fd);
    kl_http_server_stop(&wso_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&wso_srv);
    ASSERT_EQ(-1, g_oversized_frame_rc);
}

static int g_large_drain_many, g_large_drain_rc;
static void ws_open_large_drain(KlWsServerConn *ws, void *ud) {
    (void)ud;
    g_large_drain_rc = kl_ws_server_enable_drain(ws, 4u * 1024u * 1024u);
    memset(g_oversized_frame, 'O', sizeof g_oversized_frame);
    int count = g_large_drain_many ? 40 : 1;
    size_t len = g_large_drain_many ? BIG_CHUNK : sizeof g_oversized_frame;
    for (int i = 0; i < count && g_large_drain_rc == 0; i++)
        g_large_drain_rc = kl_ws_server_send_binary(ws, g_oversized_frame, len);
    if (g_large_drain_rc == 0) g_large_drain_rc = kl_ws_server_close(ws, 1000, NULL, 0);
}

static void large_ws_drain_case(int *utest_result, int many) {
    KlHttpServer server;
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 2 };
    ASSERT_EQ(0, kl_http_server_init(&server, &cfg));
    KlWsServerConfig wcfg;
    kl_ws_server_config_init(&wcfg);
    wcfg.callbacks.on_open = ws_open_large_drain;
    ASSERT_EQ(0, kl_http_server_ws_upgrade(&server, "/ws", &wcfg));
    g_large_drain_many = many;
    g_large_drain_rc = -1;
    size_t cap = 3u * 1024u * 1024u;
    char *buf = malloc(cap);
    ASSERT_TRUE(buf != NULL);
    buf[0] = '\0';
    KlPlatThread thread;
    ASSERT_EQ(0, kl_internal_plat_thread_create(&thread, server_thread_fn, &server));
    wait_for_bind(&server);
    int fd = connect_rcvbuf(kl_http_server_bound_port(&server), 0);
    size_t got = 0;
    if (fd >= 0) {
        const char *rq = "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                         "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                         "Sec-WebSocket-Version: 13\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        int closed;
        got = (size_t)read_until_close(fd, buf, cap, 2000, &closed);
        kl_test_closesock(fd);
    }
    kl_http_server_stop(&server);
    kl_internal_plat_thread_join(&thread);
    kl_http_server_free(&server);
    int rc = g_large_drain_rc;
    char *head_end = strstr(buf, "\r\n\r\n");
    size_t at = head_end ? (size_t)(head_end + 4 - buf) : got;
    int intact = head_end != NULL;
    int count = many ? 40 : 1;
    size_t len = many ? BIG_CHUNK : sizeof g_oversized_frame;
    for (int i = 0; i < count && intact; i++) {
        if (got - at < 10 || (unsigned char)buf[at] != 0x82 ||
            (unsigned char)buf[at + 1] != 127) { intact = 0; break; }
        uint64_t frame_len = 0;
        for (int j = 2; j < 10; j++) frame_len = (frame_len << 8) | (unsigned char)buf[at + j];
        at += 10;
        if (frame_len != len || got - at < len) { intact = 0; break; }
        for (size_t j = 0; j < len; j++)
            if (buf[at + j] != 'O') { intact = 0; break; }
        at += len;
    }
    free(buf);
    ASSERT_EQ(0, rc);
    ASSERT_TRUE(intact);
}

UTEST(completion_output, an_oversized_frame_in_a_large_drain_makes_progress) {
    large_ws_drain_case(utest_result, 0);
}

UTEST(completion_output, accumulated_small_frames_in_a_large_drain_make_progress) {
    large_ws_drain_case(utest_result, 1);
}

/* ── TLS output written outside a drive goes out ────────────────────────────────────────────────
 * On a completion loop TLS writes land in the engine's output ring, which only a drive moved onto
 * the output queue. Output written from elsewhere (the sweep's auto-ping, a frame sent from a
 * timer, the drain's Close or GOAWAY) waited until the client sent something; a client answering
 * pings never got one, so it looked dead and was closed. The ping must reach an idle client that
 * answers it, and the connection must stay open. */
static KlHttpServer tp_srv;

UTEST(completion_output, a_tls_websocket_auto_ping_reaches_an_idle_client) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .tls = &tls_cfg, .max_connections = 4 };
    ASSERT_EQ(0, kl_http_server_init(&tp_srv, &cfg));
    KlWsServerConfig wcfg;
    kl_ws_server_config_init(&wcfg);
    wcfg.ping_interval_ms = 150;
    ASSERT_EQ(0, kl_http_server_ws_upgrade(&tp_srv, "/ws", &wcfg));
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &tp_srv);
    wait_for_bind(&tp_srv);

    int pings = 0, close_seen = 0, eof = 0;
    int fd = connect_rcvbuf(kl_http_server_bound_port(&tp_srv), 0);
    if (fd >= 0) {
        const char *rq = "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                         "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                         "Sec-WebSocket-Version: 13\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        unsigned char b[512];
        size_t have = 0;
        int upgraded = 0;
        uint64_t start = kl_monotonic_ms();
        while (kl_monotonic_ms() - start < 3000 && !close_seen && !eof) {   /* sweeps run ~1/s */
            if (kl_test_poll1(fd, 0, 50) <= 0) continue;
            kl_ssize_t n = kl_test_sockread(fd, b + have, sizeof b - have);
            if (n <= 0) { eof = 1; break; }
            have += (size_t)n;
            if (!upgraded) {                               /* skip the 101 head */
                unsigned char *e = NULL;
                for (size_t i = 0; i + 3 < have; i++)
                    if (b[i] == '\r' && b[i + 1] == '\n' && b[i + 2] == '\r' && b[i + 3] == '\n') {
                        e = b + i + 4;
                        break;
                    }
                if (!e) continue;
                upgraded = 1;
                have -= (size_t)(e - b);
                memmove(b, e, have);
            }
            while (have >= 2) {                            /* server frames: unmasked, small */
                size_t plen = b[1] & 0x7F;
                if (plen > 125 || have < 2 + plen) break;
                unsigned op = b[0] & 0x0F;
                if (op == 0x9) {                           /* PING: answer with a masked PONG */
                    pings++;
                    unsigned char pong[2 + 4 + 125];
                    pong[0] = 0x8A;
                    pong[1] = (unsigned char)(0x80 | plen);
                    memset(pong + 2, 0, 4);                /* zero mask: payload unchanged */
                    memcpy(pong + 6, b + 2, plen);
                    (void)kl_test_sockwrite(fd, pong, 6 + plen);
                } else if (op == 0x8) {
                    close_seen = 1;
                }
                have -= 2 + plen;
                memmove(b, b + 2 + plen, have);
            }
        }
        kl_test_closesock(fd);
    }
    kl_http_server_stop(&tp_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&tp_srv);
    ASSERT_GT(pings, 0);
    ASSERT_FALSE(close_seen);                              /* was (completion): Close 1001 */
    ASSERT_FALSE(eof);
}

/* ── A response reset by its handler still streams ──────────────────────────────────────────────
 * kl_http_response_reset cleared the mark that the response is a pooled connection's own, so a
 * handler that reset its response and then streamed got a failed stream on a completion loop. */
static void handle_reset_then_stream(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_header(res, "X-Discarded", "1");
    kl_http_response_reset(res);
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    if (kl_http_response_begin_stream(res, 200, &w, &wc) < 0) return;
    w(wc, "streamed-after-reset", 20);
    kl_http_response_end_stream(res);
}

static KlHttpServer rs_srv;

UTEST(completion_output, a_stream_after_a_response_reset_still_goes_out) {
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4 };
    ASSERT_EQ(0, kl_http_server_init(&rs_srv, &cfg));
    kl_http_server_route(&rs_srv, "GET", "/rs", handle_reset_then_stream, NULL, NULL);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &rs_srv);
    wait_for_bind(&rs_srv);
    char buf[1024];
    int closed = 0;
    buf[0] = '\0';
    int fd = connect_rcvbuf(kl_http_server_bound_port(&rs_srv), 0);
    if (fd >= 0) {
        const char *rq = "GET /rs HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        (void)read_until_close(fd, buf, sizeof buf, 2000, &closed);
        kl_test_closesock(fd);
    }
    kl_http_server_stop(&rs_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&rs_srv);
    ASSERT_TRUE(strstr(buf, "streamed-after-reset") != NULL);   /* was (completion): no body */
}

/* ── A frame sent from on_close(1006) is refused ────────────────────────────────────────────────
 * A WebSocket that dies without a Close (the client just goes) is released, and its on_close(1006)
 * runs inside the release. A frame the application sent from there went to a connection being torn
 * down: on a completion loop (since TLS output is queued at once) it was posted as a send whose
 * completion then arrived for a slot already back in the pool, uncounted, and a failed one released
 * that slot a second time. The connection is gone, so such a send now fails on every loop, and the
 * pool stays consistent: no connection left counted, every slot still serving. */
static int g_bye_sent, g_bye_closes;
static void ws_bye_on_close(KlWsServerConn *ws, uint16_t code, const char *reason, size_t len,
                            void *ud) {
    (void)code; (void)reason; (void)len; (void)ud;
    if (kl_ws_server_send_text(ws, "bye", 3) == 0) g_bye_sent++;
    g_bye_closes++;
}

static KlHttpServer bc_srv;

UTEST(completion_output, a_send_from_on_close_after_an_abnormal_closure_is_refused) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .tls = &tls_cfg, .max_connections = 4 };
    ASSERT_EQ(0, kl_http_server_init(&bc_srv, &cfg));
    KlWsServerConfig wcfg;
    kl_ws_server_config_init(&wcfg);
    wcfg.callbacks.on_close = ws_bye_on_close;
    ASSERT_EQ(0, kl_http_server_ws_upgrade(&bc_srv, "/ws", &wcfg));
    kl_http_server_route(&bc_srv, "GET", "/hello", handle_hello, NULL, NULL);
    KlTestStatsProbe probe;
    ASSERT_EQ(0, kl_test_stats_probe_init(&probe, &bc_srv));
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &bc_srv);
    wait_for_bind(&bc_srv);
    int port = kl_http_server_bound_port(&bc_srv);
    g_bye_sent = g_bye_closes = 0;

    for (int round = 0; round < 4; round++) {             /* each one a dead client's release */
        int fd = connect_rcvbuf(port, 0);
        if (fd < 0) continue;
        const char *rq = "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                         "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                         "Sec-WebSocket-Version: 13\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        char head[512];
        if (kl_test_poll1(fd, 0, 1000) > 0) (void)kl_test_sockread(fd, head, sizeof head);
        kl_test_closesock(fd);                             /* gone, no Close */
        kl_test_sleep_ms(100);
    }
    kl_test_sleep_ms(300);
    KlHttpServerStats st;
    const int st_probe = kl_test_stats_probe_get(&probe, &st);
    int served = 0;
    for (int i = 0; i < 4; i++) served += hello_answered(port);
    kl_http_server_stop(&bc_srv);
    kl_internal_plat_thread_join(&tid);
    kl_test_stats_probe_free(&probe);
    kl_http_server_free(&bc_srv);
    ASSERT_EQ(g_bye_closes, 4);                            /* every dead client's on_close ran */
    ASSERT_EQ(g_bye_sent, 0);                              /* was 4: the frame was taken */
    ASSERT_EQ(st_probe, 0);                              /* the loop answered the probe */
    ASSERT_EQ(st.active_connections, 0);
    ASSERT_EQ(served, 4);
}

/* ── A TLS stream written while suspended goes out ──────────────────────────────────────────────
 * A handler that starts a stream, suspends, and pushes chunks from a timer (an event feed): over TLS
 * on a completion loop the chunks only reached the engine's ring, and nothing moved them onto the
 * output queue until the connection resumed. Readiness and plaintext send them as written. */
typedef struct {
    KlAsyncOp op;
    KlAsyncToken tok;      /* this suspension, from kl_async_suspend */
    KlHttpResponse *res;
    KlHttpResponseWriteFn w;
    void *wc;
} SuspStream;
static SuspStream g_ss;
static KlHttpServer ss_srv;

static void ss_resume(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    g_ss.w(g_ss.wc, "end;", 4);
    kl_http_response_end_stream(g_ss.res);
}
static void ss_push(void *ud) {
    (void)ud;
    g_ss.w(g_ss.wc, "pushed-while-suspended;", 23);
}
static void ss_finish(void *ud) {
    (void)ud;
    kl_async_complete(&ss_srv, g_ss.tok);
}
static void handle_suspended_stream(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    memset(&g_ss, 0, sizeof g_ss);
    g_ss.res = res;
    if (kl_http_response_begin_stream(res, 200, &g_ss.w, &g_ss.wc) < 0) return;
    g_ss.w(g_ss.wc, "first;", 6);
    g_ss.op.on_resume = ss_resume;
    if (kl_async_suspend(&ss_srv, kl_http_request_conn(req), &g_ss.op, &g_ss.tok) < 0) return;
    (void)kl_timer_add(kl_http_server_event_ctx(&ss_srv), 50, ss_push, NULL);
    (void)kl_timer_add(kl_http_server_event_ctx(&ss_srv), 2000, ss_finish, NULL);
}

UTEST(completion_output, a_tls_stream_written_while_suspended_goes_out) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .tls = &tls_cfg, .max_connections = 4 };
    ASSERT_EQ(0, kl_http_server_init(&ss_srv, &cfg));
    kl_http_server_route(&ss_srv, "GET", "/feed", handle_suspended_stream, NULL, NULL);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &ss_srv);
    wait_for_bind(&ss_srv);
    char buf[2048];
    size_t have = 0;
    buf[0] = '\0';
    int fd = connect_rcvbuf(kl_http_server_bound_port(&ss_srv), 0);
    if (fd >= 0) {
        const char *rq = "GET /feed HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        uint64_t start = kl_monotonic_ms();
        while (kl_monotonic_ms() - start < 1000 && !strstr(buf, "pushed-while-suspended")) {
            if (kl_test_poll1(fd, 0, 50) <= 0) continue;
            kl_ssize_t n = kl_test_sockread(fd, buf + have, sizeof buf - 1 - have);
            if (n <= 0) break;
            have += (size_t)n;
            buf[have] = '\0';
        }
        kl_test_closesock(fd);
    }
    kl_http_server_stop(&ss_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&ss_srv);
    ASSERT_TRUE(strstr(buf, "first;") != NULL);
    ASSERT_TRUE(strstr(buf, "pushed-while-suspended") != NULL);   /* was (completion): at resume */
}

/* ── A suspended TLS stream to a client that stops reading is bounded ───────────────────────────
 * The producer of a stream gets backpressure: once what the client has not taken reaches the
 * stream's bounds, a write fails instead of memory growing. A TLS stream written from a timer while
 * its connection is suspended had every chunk moved onto the connection's output queue, which grew
 * without bound for a client that stopped reading. 8 MiB are offered; far less may be taken. */
#define BP_CHUNKS 128
typedef struct {
    KlAsyncOp op;
    KlAsyncToken tok;      /* this suspension, from kl_async_suspend */
    KlHttpResponse *res;
    KlHttpResponseWriteFn w;
    void *wc;
    int suspended, pushed, taken;
} BpStream;
static BpStream g_bp;
static KlHttpServer bp_srv;

static void bp_resume(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    kl_http_response_end_stream(g_bp.res);
}
static void bp_push(void *ud) {
    (void)ud;
    g_bp.pushed = 1;
    memset(g_big_chunk, 'P', sizeof g_big_chunk);
    for (int i = 0; i < BP_CHUNKS; i++) {
        if (g_bp.w(g_bp.wc, g_big_chunk, sizeof g_big_chunk) < 0) break;
        g_bp.taken++;
    }
}
static void bp_finish(void *ud) {
    (void)ud;
    kl_async_complete(&bp_srv, g_bp.tok);
}
static void handle_bp_stream(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    memset(&g_bp, 0, sizeof g_bp);
    g_bp.res = res;
    if (kl_http_response_begin_stream(res, 200, &g_bp.w, &g_bp.wc) < 0) return;
    g_bp.op.on_resume = bp_resume;
    if (kl_async_suspend(&bp_srv, kl_http_request_conn(req), &g_bp.op, &g_bp.tok) < 0) return;
    g_bp.suspended = 1;
    (void)kl_timer_add(kl_http_server_event_ctx(&bp_srv), 100, bp_push, NULL);
    (void)kl_timer_add(kl_http_server_event_ctx(&bp_srv), 800, bp_finish, NULL);
}

UTEST(completion_output, a_suspended_tls_stream_to_a_stalled_client_is_bounded) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .tls = &tls_cfg, .max_connections = 4 };
    ASSERT_EQ(0, kl_http_server_init(&bp_srv, &cfg));
    kl_http_server_route(&bp_srv, "GET", "/bp", handle_bp_stream, NULL, NULL);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &bp_srv);
    wait_for_bind(&bp_srv);
    int fd = connect_rcvbuf(kl_http_server_bound_port(&bp_srv), 4096);    /* reads nothing */
    if (fd >= 0) {
        const char *rq = "GET /bp HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        kl_test_sleep_ms(1200);
        kl_test_closesock(fd);
    }
    kl_http_server_stop(&bp_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&bp_srv);
    ASSERT_TRUE(g_bp.suspended);
    ASSERT_TRUE(g_bp.pushed);
    ASSERT_LT(g_bp.taken, BP_CHUNKS / 2);                  /* was (completion): all 8 MiB taken */
}

/* ── A suspended connection that dies is cancelled, not resumed ─────────────────────────────────
 * A suspended streaming connection whose client resets: on a completion loop the failed send of a
 * chunk written meanwhile released the connection but left its async op registered, so the later
 * kl_async_complete resumed a slot already back in the pool (or a new client's). The op must end
 * exactly once: on_cancel when the connection died first (completion), on_resume otherwise
 * (readiness, which finds out at the resume); and the pool must stay consistent. */
typedef struct {
    KlAsyncOp op;
    KlAsyncToken tok;      /* this suspension, from kl_async_suspend */
    KlHttpResponse *res;
    KlHttpResponseWriteFn w;
    void *wc;
    int suspended, resumed, cancelled;
} DeadStream;
static DeadStream g_ds;
static KlHttpServer ds_srv;

static void ds_resume(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    g_ds.resumed++;
    g_ds.w(g_ds.wc, "end;", 4);
    kl_http_response_end_stream(g_ds.res);
}
static void ds_cancel(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    g_ds.cancelled++;
}
static void ds_push(void *ud) {
    (void)ud;
    if (g_ds.cancelled) return;
    (void)g_ds.w(g_ds.wc, "pushed;", 7);
}
static void ds_finish(void *ud) {
    (void)ud;
    kl_async_complete(&ds_srv, g_ds.tok);                  /* a no-op once cancelled */
}
static void handle_dead_stream(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    memset(&g_ds, 0, sizeof g_ds);
    g_ds.res = res;
    if (kl_http_response_begin_stream(res, 200, &g_ds.w, &g_ds.wc) < 0) return;
    g_ds.w(g_ds.wc, "first;", 6);
    g_ds.op.on_resume = ds_resume;
    g_ds.op.on_cancel = ds_cancel;
    if (kl_async_suspend(&ds_srv, kl_http_request_conn(req), &g_ds.op, &g_ds.tok) < 0) return;
    g_ds.suspended = 1;
    (void)kl_timer_add(kl_http_server_event_ctx(&ds_srv), 300, ds_push, NULL);
    (void)kl_timer_add(kl_http_server_event_ctx(&ds_srv), 400, ds_push, NULL);
    (void)kl_timer_add(kl_http_server_event_ctx(&ds_srv), 900, ds_finish, NULL);
}

UTEST(completion_output, a_suspended_connection_that_dies_is_cancelled_not_resumed) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .tls = &tls_cfg, .max_connections = 4 };
    ASSERT_EQ(0, kl_http_server_init(&ds_srv, &cfg));
    kl_http_server_route(&ds_srv, "GET", "/ds", handle_dead_stream, NULL, NULL);
    kl_http_server_route(&ds_srv, "GET", "/hello", handle_hello, NULL, NULL);
    KlTestStatsProbe probe;
    ASSERT_EQ(0, kl_test_stats_probe_init(&probe, &ds_srv));
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &ds_srv);
    wait_for_bind(&ds_srv);
    int port = kl_http_server_bound_port(&ds_srv);
    int fd = connect_rcvbuf(port, 0);
    if (fd >= 0) {
        const char *rq = "GET /ds HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        char got[1024];
        size_t have = 0;
        got[0] = '\0';
        uint64_t start = kl_monotonic_ms();                /* the head and the first chunk, whole */
        while (kl_monotonic_ms() - start < 1000 && !strstr(got, "first;")) {
            if (kl_test_poll1(fd, 0, 50) <= 0) continue;
            kl_ssize_t n = kl_test_sockread(fd, got + have, sizeof got - 1 - have);
            if (n <= 0) break;
            have += (size_t)n;
            got[have] = '\0';
        }
        struct linger lg;
        memset(&lg, 0, sizeof lg);
        lg.l_onoff = 1;                                    /* then gone, with a reset */
        lg.l_linger = 0;
        (void)setsockopt(fd, SOL_SOCKET, SO_LINGER, (const char *)&lg, sizeof lg);
        kl_test_closesock(fd);
    }
    kl_test_sleep_ms(1300);                                /* the pushes, then the finish */
    KlHttpServerStats st;
    const int st_probe = kl_test_stats_probe_get(&probe, &st);
    int served = 0;
    for (int i = 0; i < 4; i++) served += hello_answered(port);
    kl_http_server_stop(&ds_srv);
    kl_internal_plat_thread_join(&tid);
    kl_test_stats_probe_free(&probe);
    kl_http_server_free(&ds_srv);
    ASSERT_TRUE(g_ds.suspended);
    ASSERT_EQ(g_ds.resumed + g_ds.cancelled, 1);           /* exactly one end */
    ASSERT_EQ(st_probe, 0);                              /* the loop answered the probe */
    ASSERT_EQ(st.active_connections, 0);                   /* was (completion): released twice */
    ASSERT_EQ(served, 4);
}

/* ── TLS WebSocket output to a client that stops reading is bounded ─────────────────────────────
 * The TLS twins of the two tests above. Each TLS write's ciphertext was moved from the engine's
 * bounded ring onto the uncapped output queue at once, so a TLS WebSocket send never saw a full
 * buffer: a client that stopped reading grew server memory without bound, and one frame over the
 * queue's bound was taken whole. */
static KlHttpServer twsb_srv;

UTEST(completion_output, a_tls_websocket_backlog_to_a_stalled_reader_is_bounded) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .tls = &tls_cfg, .max_connections = 4 };
    ASSERT_EQ(0, kl_http_server_init(&twsb_srv, &cfg));
    KlWsServerConfig wcfg;
    kl_ws_server_config_init(&wcfg);
    wcfg.callbacks.on_open = ws_open_flood;
    ASSERT_EQ(0, kl_http_server_ws_upgrade(&twsb_srv, "/ws", &wcfg));
    g_ws_sent_ok = -1;
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &twsb_srv);
    wait_for_bind(&twsb_srv);
    int a = connect_rcvbuf(kl_http_server_bound_port(&twsb_srv), 4096);
    if (a >= 0) {
        const char *rq = "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                         "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                         "Sec-WebSocket-Version: 13\r\n\r\n";
        (void)kl_test_sockwrite(a, rq, strlen(rq));
    }
    for (int i = 0; i < 300 && T_LOAD(g_ws_sent_ok) < 0; i++) kl_test_sleep_ms(10);
    kl_test_sleep_ms(200);
    int sent_ok = T_LOAD(g_ws_sent_ok);
    if (a >= 0) kl_test_closesock(a);
    kl_http_server_stop(&twsb_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&twsb_srv);
    ASSERT_TRUE(sent_ok >= 0);
    ASSERT_LT(sent_ok, BIG_CHUNKS);                        /* was (completion): all 64 MiB accepted */
}

static KlHttpServer twso_srv;

UTEST(completion_output, one_oversized_tls_websocket_write_cannot_cross_the_queue_bound) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .tls = &tls_cfg, .max_connections = 2 };
    ASSERT_EQ(0, kl_http_server_init(&twso_srv, &cfg));
    if (!(kl_internal_event_caps(&twso_srv.ev.loop) & KL_EVENT_CAP_COMPLETION)) {
        kl_http_server_free(&twso_srv);
        UTEST_SKIP("The transport queue allowance applies only to completion backends");
    }
    KlWsServerConfig wcfg;
    kl_ws_server_config_init(&wcfg);
    wcfg.callbacks.on_open = ws_open_oversized_frame;
    ASSERT_EQ(0, kl_http_server_ws_upgrade(&twso_srv, "/ws", &wcfg));
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &twso_srv);
    wait_for_bind(&twso_srv);
    g_oversized_frame_rc = 1;
    int fd = connect_rcvbuf(kl_http_server_bound_port(&twso_srv), 4096);
    if (fd >= 0) {
        const char *rq = "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                         "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                         "Sec-WebSocket-Version: 13\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
    }
    for (int i = 0; i < 300 && g_oversized_frame_rc == 1; i++) kl_test_sleep_ms(10);
    if (fd >= 0) kl_test_closesock(fd);
    kl_http_server_stop(&twso_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&twso_srv);
    ASSERT_EQ(-1, g_oversized_frame_rc);                   /* was (completion): taken whole */
}

/* ── A frame past the queue bound without a drain fails at once ─────────────────────────────────
 * Without a drain a WebSocket frame is written whole or not at all. On a completion loop a frame
 * that cannot fit the output queue's producer bound is refused as would-block, and nothing on the
 * loop thread can make room while the frame is being written: the queue only moves on a send
 * completion. Retrying the refused write KL_HTTP_CONN_WRITE_SPIN_MAX times only burned the loop
 * before the same failure. The frame must fail on its first refusal (or before writing anything),
 * with the same result: -1. Counted through the connection's refusal counter. Plaintext and TLS. */
static int g_fast_fail_rc;
static unsigned g_fast_fail_refusals;

static void ws_open_oversized_counted(KlWsServerConn *ws, void *ud) {
    (void)ud;
    memset(g_oversized_frame, 'F', sizeof g_oversized_frame);
    unsigned before = ws->conn->comp_ws_refused;
    int rc = kl_ws_server_send_binary(ws, g_oversized_frame, sizeof g_oversized_frame);
    g_fast_fail_refusals = ws->conn->comp_ws_refused - before;
    g_fast_fail_rc = rc;
}

static KlHttpServer ff_srv;

/* 0 = ran, 1 = skipped (readiness has no queue bound), -1 = setup failed. */
static int run_oversized_counted(KlTlsConfig *tls_cfg) {
    KlHttpServerConfig cfg = { .port = 0, .tls = tls_cfg, .max_connections = 2 };
    if (kl_http_server_init(&ff_srv, &cfg) != 0) return -1;
    if (!(kl_internal_event_caps(&ff_srv.ev.loop) & KL_EVENT_CAP_COMPLETION)) {
        kl_http_server_free(&ff_srv);
        return 1;
    }
    KlWsServerConfig wcfg;
    kl_ws_server_config_init(&wcfg);
    wcfg.callbacks.on_open = ws_open_oversized_counted;
    if (kl_http_server_ws_upgrade(&ff_srv, "/ws", &wcfg) != 0) {
        kl_http_server_free(&ff_srv);
        return -1;
    }
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &ff_srv);
    wait_for_bind(&ff_srv);
    g_fast_fail_rc = 1;
    g_fast_fail_refusals = 0;
    int fd = connect_rcvbuf(kl_http_server_bound_port(&ff_srv), 4096);
    if (fd >= 0) {
        const char *rq = "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                         "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                         "Sec-WebSocket-Version: 13\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
    }
    for (int i = 0; i < 300 && g_fast_fail_rc == 1; i++) kl_test_sleep_ms(10);
    if (fd >= 0) kl_test_closesock(fd);
    kl_http_server_stop(&ff_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&ff_srv);
    return 0;
}

UTEST(completion_output, a_tls_websocket_frame_past_the_bound_without_a_drain_fails_at_once) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    int r = run_oversized_counted(&tls_cfg);
    ASSERT_NE(-1, r);
    if (r == 1) UTEST_SKIP("The transport queue allowance applies only to completion backends");
    ASSERT_EQ(-1, g_fast_fail_rc);                         /* the same result as before */
    ASSERT_LE(g_fast_fail_refusals, 1u);                   /* was: 257 (1 + 256 retries) */
}

UTEST(completion_output, a_websocket_frame_past_the_bound_without_a_drain_fails_at_once) {
    int r = run_oversized_counted(NULL);
    ASSERT_NE(-1, r);
    if (r == 1) UTEST_SKIP("The transport queue allowance applies only to completion backends");
    ASSERT_EQ(-1, g_fast_fail_rc);
    ASSERT_LE(g_fast_fail_refusals, 1u);                   /* was: 257 (1 + 256 retries) */
}

/* ── A streamed response follows the connection's drive model, not a provider bit ──────────────
 * The streamed response's outbound writer chose the completion output queue by testing the socket
 * provider for the OVERLAPPED capability. A provider installed on a completion loop's context
 * without that bit (written into the shared context rather than negotiated) made the stream go out
 * through synchronous sends on the loop thread instead, past the connection's output queue. To a
 * client that pauses, those sends would-block (or block outright, where accepted sockets are
 * blocking), and the driver then retried the stream's backlog in a loop until the client read it:
 * no other connection was served meanwhile. The choice belongs to how the connection is driven.
 * Readiness: the stamp changes nothing (the bit was never set), and the stream is unchanged. */
static KlHttpServer stamp_srv;
static KlSocketProvider g_stamped_provider;
static const KlSocketProvider *g_stamp_orig;
static int g_stamp_done;

/* On the loop thread, from the handler: replace the context's provider with a copy of it that lacks
 * the OVERLAPPED bit (restored after the loop has stopped), and shrink this connection's send
 * buffer so a client that pauses makes a synchronous send would-block at once. */
static void handle_long_stream_stamped(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    KlEventCtx *ev = kl_http_server_event_ctx(&stamp_srv);
    if (!g_stamp_done && ev->sockets) {
        g_stamp_orig = ev->sockets;
        g_stamped_provider = *ev->sockets;
        g_stamped_provider.capabilities &= ~(uint64_t)KL_SOCK_CAP_OVERLAPPED;
        ev->sockets = &g_stamped_provider;
        g_stamp_done = 1;
    }
    int sb = 4096;
    int sfd = (int)kl_http_request_conn(req)->stream.fd;
    (void)setsockopt(sfd, SOL_SOCKET, SO_SNDBUF, (const char *)&sb, sizeof sb);
    handle_long_stream(req, res, ctx);
}

UTEST(completion_output, a_stream_on_a_provider_stamped_without_the_overlapped_bit_does_not_stall_the_loop) {
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 8 };
    ASSERT_EQ(0, kl_http_server_init(&stamp_srv, &cfg));
    kl_http_server_route(&stamp_srv, "GET", "/long", handle_long_stream_stamped, NULL, NULL);
    kl_http_server_route(&stamp_srv, "GET", "/hello", handle_hello, NULL, NULL);
    g_stamp_done = 0;
    g_stamp_orig = NULL;
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &stamp_srv);
    wait_for_bind(&stamp_srv);
    int port = kl_http_server_bound_port(&stamp_srv);

    /* A asks for 960 KiB (it fits the stream's outbound buffer on either model) and pauses. */
    int a = connect_rcvbuf(port, 4096);
    if (a >= 0) {
        const char *rq = "GET /long HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(a, rq, strlen(rq));
    }
    kl_test_sleep_ms(300);
    int answered = hello_answered(port);                   /* while A is paused */
    size_t got = 0;
    int closed = 0;
    if (a >= 0) {                                          /* then A reads it all */
        got = read_paced(a, 0, &closed);
        kl_test_closesock(a);
    }
    int stamped = g_stamp_done;
    int completion = (kl_internal_event_caps(&stamp_srv.ev.loop) & KL_EVENT_CAP_COMPLETION) != 0;
    kl_http_server_stop(&stamp_srv);
    kl_internal_plat_thread_join(&tid);
    if (g_stamp_done) kl_http_server_event_ctx(&stamp_srv)->sockets = g_stamp_orig;
    kl_http_server_free(&stamp_srv);
    ASSERT_TRUE(stamped || !completion);                  /* the stamp took on a completion loop */
    ASSERT_TRUE(answered);                                 /* was (completion): no answer in 2 s */
    ASSERT_TRUE(got > (size_t)LONG_STREAM_CHUNKS * BIG_CHUNK);
    ASSERT_TRUE(closed);
}

/* A small send buffer on the server's side of an accepted connection, so a client that pauses or
 * reads slowly makes the server's sends would-block (Windows loopback otherwise takes far more). */
static void shrink_sndbuf(KlHttpConn *c) {
    int sb = 4096;
    int sfd = (int)c->stream.fd;
    (void)setsockopt(sfd, SOL_SOCKET, SO_SNDBUF, (const char *)&sb, sizeof sb);
}

/* ── A WebSocket backlog queued from another connection's event goes out ────────────────────────
 * Readiness: connection A's on_message sends a backlog to connection B, whose client reads steadily
 * and sends nothing. The frames that would-block went into B's drain, but WRITE interest was set only
 * after B's own event, and B had none: the backlog sat until B's client sent something. */
#define XW_FRAME  (32 * 1024)                              /* 4-byte frame header each */
#define XW_FRAMES 64                                       /* 2 MiB */
static char g_xw_frame[XW_FRAME];
static KlWsServerConn *g_xw_conns[2];
static int g_xw_opened, g_xw_sent;
static KlHttpServer xw_srv;

static void xw_open(KlWsServerConn *ws, void *ud) {
    (void)ud;
    (void)kl_ws_server_enable_drain(ws, 0);                /* unlimited: the whole backlog is kept */
    shrink_sndbuf(ws->conn);
    int n = T_LOAD(g_xw_opened);
    if (n < 2) g_xw_conns[n] = ws;
    T_STORE(g_xw_opened, n + 1);
}

static void xw_message(KlWsServerConn *ws, const char *data, size_t len, int is_binary, void *ud) {
    (void)data; (void)len; (void)is_binary; (void)ud;
    if (ws != g_xw_conns[1] || !g_xw_conns[0]) return;     /* A asks for B's backlog */
    memset(g_xw_frame, 'X', sizeof g_xw_frame);
    for (int i = 0; i < XW_FRAMES; i++) {
        if (kl_ws_server_send_binary(g_xw_conns[0], g_xw_frame, sizeof g_xw_frame) < 0) break;
        g_xw_sent++;
    }
}

static void xw_close(KlWsServerConn *ws, uint16_t code, const char *reason, size_t len, void *ud) {
    (void)code; (void)reason; (void)len; (void)ud;
    for (int i = 0; i < 2; i++)
        if (g_xw_conns[i] == ws) g_xw_conns[i] = NULL;
}

/* Upgrade on a fresh connection; the fd once the 101 is read (a byte at a time: nothing past it). */
static int ws_connect_upgraded(int port, int rcvbuf) {
    int fd = connect_rcvbuf(port, rcvbuf);
    if (fd < 0) return -1;
    const char *rq = "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                     "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                     "Sec-WebSocket-Version: 13\r\n\r\n";
    (void)kl_test_sockwrite(fd, rq, strlen(rq));
    char head[1024];
    size_t head_len = 0;
    head[0] = '\0';
    uint64_t start = kl_monotonic_ms();
    while (kl_monotonic_ms() - start < 2000 && !strstr(head, "\r\n\r\n")) {
        if (kl_test_poll1(fd, 0, 50) <= 0) continue;
        char ch;
        if (kl_test_sockread(fd, &ch, 1) != 1) break;
        if (head_len < sizeof head - 1) { head[head_len++] = ch; head[head_len] = '\0'; }
    }
    if (!strstr(head, " 101 ")) { kl_test_closesock(fd); return -1; }
    return fd;
}

UTEST(completion_output, a_websocket_backlog_sent_from_another_connection_goes_out) {
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 8 };
    ASSERT_EQ(0, kl_http_server_init(&xw_srv, &cfg));
    KlWsServerConfig wcfg;
    kl_ws_server_config_init(&wcfg);
    wcfg.callbacks.on_open = xw_open;
    wcfg.callbacks.on_message = xw_message;
    wcfg.callbacks.on_close = xw_close;
    ASSERT_EQ(0, kl_http_server_ws_upgrade(&xw_srv, "/ws", &wcfg));
    g_xw_conns[0] = g_xw_conns[1] = NULL;
    g_xw_opened = 0;
    g_xw_sent = 0;
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &xw_srv);
    wait_for_bind(&xw_srv);
    int port = kl_http_server_bound_port(&xw_srv);

    size_t want = (size_t)XW_FRAMES * (XW_FRAME + 4), got = 0;
    int b = ws_connect_upgraded(port, 4096);               /* the subscriber: reads, never sends */
    for (int i = 0; i < 200 && T_LOAD(g_xw_opened) < 1; i++) kl_test_sleep_ms(10);
    int a = ws_connect_upgraded(port, 0);                  /* the publisher */
    for (int i = 0; i < 200 && T_LOAD(g_xw_opened) < 2; i++) kl_test_sleep_ms(10);
    if (a >= 0 && b >= 0) {
        static const uint8_t go[] = { 0x81, 0x82, 1, 2, 3, 4, 'g' ^ 1, 'o' ^ 2 };   /* masked "go" */
        (void)kl_test_sockwrite(a, (const char *)go, sizeof go);
        static char buf[16 * 1024];
        uint64_t start = kl_monotonic_ms(), last = start;
        while (got < want && kl_monotonic_ms() - start < 10000 && kl_monotonic_ms() - last < 2000) {
            if (kl_test_poll1(b, 0, 50) <= 0) continue;
            kl_ssize_t n = kl_test_sockread(b, buf, sizeof buf);
            if (n <= 0) break;
            got += (size_t)n;
            last = kl_monotonic_ms();
            kl_test_sleep_ms(1);                           /* slow but steady */
        }
    }
    if (a >= 0) kl_test_closesock(a);
    if (b >= 0) kl_test_closesock(b);
    kl_http_server_stop(&xw_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&xw_srv);
    printf("  cross-connection backlog: %zu of %zu bytes, %d frames queued\n", got, want, g_xw_sent);
    ASSERT_TRUE(a >= 0 && b >= 0);
    ASSERT_EQ(g_xw_sent, XW_FRAMES);
    ASSERT_EQ(got, want);                                  /* was (readiness): stalled in B's drain */
}

/* ── A plaintext stream written while suspended keeps moving ────────────────────────────────────
 * Readiness: a handler starts a stream, suspends, and pushes chunks from a timer (an event feed).
 * The client pauses reading, then reads steadily. Once a write would-block, the drain held bytes,
 * and a later write only appended to it without trying the socket; the suspended connection has no
 * WRITE interest, so nothing more went out until the resume (or the drain's cap failed the stream). */
#define SF_CHUNK  2048
#define SF_CHUNKS 60
typedef struct {
    KlAsyncOp op;
    KlAsyncToken tok;      /* this suspension, from kl_async_suspend */
    KlHttpResponse *res;
    KlHttpResponseWriteFn w;
    void *wc;
    int next, done, failed;
    uint64_t resumed_ms;
} SfStream;
static SfStream g_sf;
static KlHttpServer sf_srv;

static void sf_resume(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    g_sf.resumed_ms = kl_monotonic_ms();
    kl_http_response_end_stream(g_sf.res);
}
static void sf_push(void *ud) {
    (void)ud;
    if (g_sf.done || g_sf.failed) return;
    if (g_sf.next < SF_CHUNKS) {                           /* a numbered chunk */
        char chunk[SF_CHUNK];
        memset(chunk, '.', sizeof chunk);
        int hl = snprintf(chunk, sizeof chunk, "<D%03d>", g_sf.next);
        chunk[hl] = '.';
        if (g_sf.w(g_sf.wc, chunk, sizeof chunk) < 0) { g_sf.failed = 1; return; }
        g_sf.next++;
    } else if (g_sf.w(g_sf.wc, "h;", 2) < 0) {             /* then a heartbeat */
        g_sf.failed = 1;
        return;
    }
    (void)kl_timer_add(kl_http_server_event_ctx(&sf_srv), 20, sf_push, NULL);
}
static void sf_finish(void *ud) {
    (void)ud;
    g_sf.done = 1;
    kl_async_complete(&sf_srv, g_sf.tok);
}
static void handle_suspended_feed(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    memset(&g_sf, 0, sizeof g_sf);
    g_sf.res = res;
    KlHttpConn *c = kl_http_request_conn(req);
    shrink_sndbuf(c);
    if (kl_http_response_begin_stream(res, 200, &g_sf.w, &g_sf.wc) < 0) return;
    g_sf.op.on_resume = sf_resume;
    if (kl_async_suspend(&sf_srv, c, &g_sf.op, &g_sf.tok) < 0) return;
    (void)kl_timer_add(kl_http_server_event_ctx(&sf_srv), 20, sf_push, NULL);
    (void)kl_timer_add(kl_http_server_event_ctx(&sf_srv), 6000, sf_finish, NULL);
}

UTEST(completion_output, a_stream_written_while_suspended_keeps_moving) {
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4 };
    ASSERT_EQ(0, kl_http_server_init(&sf_srv, &cfg));
    kl_http_server_route(&sf_srv, "GET", "/feed", handle_suspended_feed, NULL, NULL);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &sf_srv);
    wait_for_bind(&sf_srv);
    char last[16];
    snprintf(last, sizeof last, "<D%03d>", SF_CHUNKS - 1);
    static char buf[256 * 1024];
    size_t have = 0;
    buf[0] = '\0';
    int seen_last = 0;
    int fd = connect_rcvbuf(kl_http_server_bound_port(&sf_srv), 4096);
    if (fd >= 0) {
        const char *rq = "GET /feed HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        kl_test_sleep_ms(500);                             /* a pause: the server's sends block */
        uint64_t start = kl_monotonic_ms();                /* then steady reading, well before */
        while (kl_monotonic_ms() - start < 4000) {         /* the resume at 6 s */
            if (kl_test_poll1(fd, 0, 50) <= 0) continue;
            kl_ssize_t n = kl_test_sockread(fd, buf + have, sizeof buf - 1 - have);
            if (n <= 0) break;
            have += (size_t)n;
            buf[have] = '\0';
            if (strstr(buf, last)) { seen_last = 1; break; }
            if (have > sizeof buf - 4096) break;
        }
        kl_test_closesock(fd);
    }
    kl_http_server_stop(&sf_srv);
    kl_internal_plat_thread_join(&tid);
    uint64_t resumed_ms = g_sf.resumed_ms;                 /* read after the join */
    int pushed = g_sf.next, failed = g_sf.failed;
    kl_http_server_free(&sf_srv);
    printf("  suspended feed: %zu bytes read, %d of %d chunks pushed, failed %d\n",
           have, pushed, SF_CHUNKS, failed);
    ASSERT_EQ(resumed_ms, (uint64_t)0);                    /* all of it while still suspended */
    ASSERT_FALSE(failed);
    ASSERT_TRUE(seen_last);                                /* was (readiness): stuck until resume */
}

/* ── A suspended stream paced on on_drain completes ────────────────────────────────────────────────
 * The producer writes while suspended until its drain holds PACE_HIGH bytes, then stops and waits for
 * on_drain (the drain emptied) to go on; nothing else wakes it. On a readiness loop the suspended fd was
 * out of the loop, so nothing flushed the drain and on_drain never fired: the stream stalled for good
 * (until the client hung up). Both axes must deliver every byte, with on_drain doing the pacing. */
#define PACE_TOTAL (4 * 1024 * 1024)
#define PACE_CHUNK (16 * 1024)
#define PACE_HIGH  (256 * 1024)
typedef struct {
    KlAsyncOp op;
    KlAsyncToken tok;      /* this suspension, from kl_async_suspend */
    KlHttpResponse *res;
    KlHttpResponseWriteFn w;
    void *wc;
    size_t sent;
    int paused, drains, failed, ended;
} PaceStream;
static PaceStream g_pace;
static int g_pace_cancelled;   /* polled by the test thread: atomic (atomic_flags.h) */
static KlHttpServer pace_srv;

static void pace_pump(void *ud);
static void pace_on_drain(void *ud) {
    (void)ud;
    g_pace.drains++;
    if (g_pace.paused) {                                  /* resume from the loop, not inside the flush */
        g_pace.paused = 0;
        (void)kl_timer_add(kl_http_server_event_ctx(&pace_srv), 0, pace_pump, NULL);
    }
}
static void pace_resume(KlAsyncOp *op, void *ud) { (void)op; (void)ud; }
static void pace_cancel(KlAsyncOp *op, void *ud) { (void)op; (void)ud; T_INC(g_pace_cancelled); }
static void pace_pump(void *ud) {
    (void)ud;
    if (g_pace.failed || T_LOAD(g_pace_cancelled) || g_pace.ended) return;
    static char chunk[PACE_CHUNK];
    memset(chunk, 'p', sizeof chunk);
    while (g_pace.sent < PACE_TOTAL) {
        if (kl_drain_buffered(&g_pace.res->drain) >= PACE_HIGH) { g_pace.paused = 1; return; }
        if (g_pace.w(g_pace.wc, chunk, sizeof chunk) < 0) {
            g_pace.failed = 1;                            /* the client is gone: end the op, as an */
            kl_async_cancel(&pace_srv, g_pace.tok);       /* application would on a failed write */
            return;
        }
        g_pace.sent += sizeof chunk;
    }
    g_pace.ended = 1;
    kl_http_response_end_stream(g_pace.res);
    kl_async_complete(&pace_srv, g_pace.tok);
}
static void handle_paced(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    memset(&g_pace, 0, sizeof g_pace);
    T_STORE(g_pace_cancelled, 0);
    g_pace.res = res;
    KlHttpConn *c = kl_http_request_conn(req);
    shrink_sndbuf(c);
    if (kl_http_response_begin_stream(res, 200, &g_pace.w, &g_pace.wc) < 0) return;
    kl_drain_on_drain(&res->drain, pace_on_drain, NULL);
    g_pace.op.on_resume = pace_resume;
    g_pace.op.on_cancel = pace_cancel;
    if (kl_async_suspend(&pace_srv, c, &g_pace.op, &g_pace.tok) < 0) return;
    (void)kl_timer_add(kl_http_server_event_ctx(&pace_srv), 0, pace_pump, NULL);
}

UTEST(completion_output, a_suspended_stream_paced_on_on_drain_completes) {
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4 };
    ASSERT_EQ(0, kl_http_server_init(&pace_srv, &cfg));
    kl_http_server_route(&pace_srv, "GET", "/paced", handle_paced, NULL, NULL);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &pace_srv);
    wait_for_bind(&pace_srv);
    size_t got = 0;
    int ended = 0;
    int fd = connect_rcvbuf(kl_http_server_bound_port(&pace_srv), 4096);
    if (fd >= 0) {
        const char *rq = "GET /paced HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        kl_test_sleep_ms(300);                            /* the server fills its drain and pauses */
        static char buf[64 * 1024];
        char tail[8] = {0};
        uint64_t start = kl_monotonic_ms();
        while (kl_monotonic_ms() - start < 10000) {
            if (kl_test_poll1(fd, 0, 200) <= 0) continue;
            kl_ssize_t n = kl_test_sockread(fd, buf, sizeof buf);
            if (n <= 0) break;
            got += (size_t)n;
            size_t keep = (size_t)n < 5 ? (size_t)n : 5;      /* the last 5 bytes seen: "0\r\n\r\n" */
            memmove(tail, tail + keep, 5 - keep);
            memcpy(tail + 5 - keep, buf + n - keep, keep);
            if (memcmp(tail, "0\r\n\r\n", 5) == 0) { ended = 1; break; }
        }
        kl_test_closesock(fd);
    }
    int cancelled = T_LOAD(g_pace_cancelled);   /* before the stop: its teardown must not count */
    kl_http_server_stop(&pace_srv);
    kl_internal_plat_thread_join(&tid);
    int drains = g_pace.drains, failed = g_pace.failed;
    kl_http_server_free(&pace_srv);
    printf("  paced stream: %zu bytes read, %d drains, cancelled %d, failed %d\n",
           got, drains, cancelled, failed);
    ASSERT_FALSE(failed);
    ASSERT_EQ(cancelled, 0);
    ASSERT_TRUE(drains > 0);                              /* the producer was paced by on_drain */
    ASSERT_TRUE(got > (size_t)PACE_TOTAL);                /* every byte, plus framing */
    ASSERT_TRUE(ended);                                   /* was (readiness): stalled at the pause */
}

/* A client that goes away while the paced stream's output waits: the op is cancelled exactly once,
 * whoever sees it first (the readiness write watch's failed flush or reset peek, the hang-up watch, or
 * the producer's own failed write, on which it cancels as an application would), with the hang-up
 * watch on (the default) and off. Nothing is left suspended. Before the write watch, the producer
 * waited on an on_drain that never came and nothing ended the op. */
static void pace_abandon_case(int *utest_result, KlHttpSuspendHangup policy) {
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4, .suspended_hangup = policy };
    ASSERT_EQ(0, kl_http_server_init(&pace_srv, &cfg));
    kl_http_server_route(&pace_srv, "GET", "/paced", handle_paced, NULL, NULL);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &pace_srv);
    wait_for_bind(&pace_srv);
    int fd = connect_rcvbuf(kl_http_server_bound_port(&pace_srv), 4096);
    size_t got = 0;
    if (fd >= 0) {                                        /* no early return: the server must stop */
        const char *rq = "GET /paced HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        static char buf[64 * 1024];
        while (got < 64 * 1024) {                         /* read some, so the stream is moving */
            if (kl_test_poll1(fd, 0, 2000) <= 0) break;
            kl_ssize_t n = kl_test_sockread(fd, buf, sizeof buf);
            if (n <= 0) break;
            got += (size_t)n;
        }
        kl_test_closesock(fd);                            /* unread data: the close resets */
        for (int i = 0; i < 300 && !T_LOAD(g_pace_cancelled); i++) kl_test_sleep_ms(10);
    }
    int cancelled = T_LOAD(g_pace_cancelled);   /* before the stop: the stop's own teardown must not count */
    kl_http_server_stop(&pace_srv);
    kl_internal_plat_thread_join(&tid);
    int ended = g_pace.ended;
    /* Nothing is left suspended, so nothing is left on the hang-up sweep: a reset reported to the
     * write watch as a bare READ (macOS poll) once cancelled the op but kept its sweep count, and the
     * sweep timer then re-armed itself every second for good. */
    int sweep_conns = pace_srv.hup_sweep_conns, sweep_armed = pace_srv.hup_sweep_armed;
    kl_http_server_free(&pace_srv);
    ASSERT_TRUE(fd >= 0);
    ASSERT_TRUE(got > 0);
    ASSERT_FALSE(ended);
    ASSERT_EQ(cancelled, 1);                              /* exactly once, before free */
    ASSERT_EQ(sweep_conns, 0);
    ASSERT_EQ(sweep_armed, 0);
}
UTEST(completion_output, a_paced_stream_whose_client_leaves_is_cancelled_once) {
    pace_abandon_case(utest_result, KL_HTTP_SUSPEND_HANGUP_CANCEL);
}
UTEST(completion_output, a_paced_stream_whose_client_leaves_is_cancelled_once_without_the_hangup_watch) {
    pace_abandon_case(utest_result, KL_HTTP_SUSPEND_HANGUP_OFF);
}
UTEST(completion_output, a_paced_stream_whose_client_leaves_is_cancelled_once_under_reset_only) {
    pace_abandon_case(utest_result, KL_HTTP_SUSPEND_HANGUP_RESET_ONLY);
}

/* A client that half-closes (shutdown SHUT_WR) while the paced stream's output waits, and keeps
 * reading: the whole 4 MiB stream must still arrive, ended, with the producer paced only by on_drain
 * (it writes nothing more than the stream), under RESET_ONLY (a kept half-close) and OFF (no hang-up
 * watch), and without the loop spinning: process CPU stays well below the transfer's wall time.
 * WSAPoll reported the FIN to the write watch on every call, so a half-closed stream either spun or
 * stopped; the Windows readiness backend is select() now, which keeps write readiness. */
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
    return ru.ru_utime.tv_sec * 1000.0 + ru.ru_utime.tv_usec / 1000.0 +
           ru.ru_stime.tv_sec * 1000.0 + ru.ru_stime.tv_usec / 1000.0;
#endif
}

static void half_close_case(int *utest_result, KlHttpSuspendHangup policy) {
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4, .suspended_hangup = policy };
    ASSERT_EQ(0, kl_http_server_init(&pace_srv, &cfg));
    kl_http_server_route(&pace_srv, "GET", "/paced", handle_paced, NULL, NULL);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &pace_srv);
    wait_for_bind(&pace_srv);
    int fd = connect_rcvbuf(kl_http_server_bound_port(&pace_srv), 4096);
    size_t got = 0;
    int ended = 0;
    double cpu_ms = 0, wall_ms = 0;
    if (fd >= 0) {
        const char *rq = "GET /paced HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        kl_test_sleep_ms(300);                            /* the server fills its drain and pauses */
#if defined(_WIN32)
        (void)shutdown((SOCKET)fd, SD_SEND);              /* half-close; still reading */
#else
        (void)shutdown(fd, SHUT_WR);                      /* half-close; still reading */
#endif
        /* A pause with the client not reading: the server's output waits behind a half-closed
         * peer. A loop that spins on the FIN burns CPU here with no progress to show for it. */
        double c0 = process_cpu_ms();
        uint64_t t0 = kl_monotonic_ms();
        kl_test_sleep_ms(1000);
        cpu_ms = process_cpu_ms() - c0;
        wall_ms = (double)(kl_monotonic_ms() - t0);
        static char buf[64 * 1024];
        char tail[8] = {0};
        uint64_t start = kl_monotonic_ms();
        while (kl_monotonic_ms() - start < 15000) {
            if (kl_test_poll1(fd, 0, 200) <= 0) continue;
            kl_ssize_t n = kl_test_sockread(fd, buf, sizeof buf);
            if (n <= 0) break;
            got += (size_t)n;
            size_t keep = (size_t)n < 5 ? (size_t)n : 5;      /* the last 5 bytes seen: "0\r\n\r\n" */
            memmove(tail, tail + keep, 5 - keep);
            memcpy(tail + 5 - keep, buf + n - keep, keep);
            if (memcmp(tail, "0\r\n\r\n", 5) == 0) { ended = 1; break; }
        }
        kl_test_closesock(fd);
    }
    int cancelled = T_LOAD(g_pace_cancelled);   /* before the stop, as above */
    kl_http_server_stop(&pace_srv);
    kl_internal_plat_thread_join(&tid);
    int failed = g_pace.failed, drains = g_pace.drains;
    size_t sent = g_pace.sent;
    kl_http_server_free(&pace_srv);
    printf("  half-closed paced stream (%s): %zu bytes read, %d drains, cancelled %d, failed %d, "
           "%.0f ms CPU over a %.0f ms stalled pause\n",
           policy == KL_HTTP_SUSPEND_HANGUP_OFF ? "OFF" : "RESET_ONLY", got, drains, cancelled,
           failed, cpu_ms, wall_ms);
    ASSERT_TRUE(fd >= 0);
    ASSERT_EQ(cancelled, 0);                              /* a half-close is kept, not cancelled */
    ASSERT_FALSE(failed);
    ASSERT_EQ(sent, (size_t)PACE_TOTAL);                  /* the producer wrote the stream, no more */
    ASSERT_TRUE(drains > 0);                              /* paced by on_drain alone */
    ASSERT_TRUE(got > (size_t)PACE_TOTAL);                /* every byte, plus framing */
    ASSERT_TRUE(ended);                                   /* and the terminating chunk */
    ASSERT_LT(cpu_ms, wall_ms * 0.5);                     /* no spin while the output waits */
}
UTEST(completion_output, a_half_closed_paced_stream_completes_under_reset_only) {
    half_close_case(utest_result, KL_HTTP_SUSPEND_HANGUP_RESET_ONLY);
}
UTEST(completion_output, a_half_closed_paced_stream_completes_without_the_hangup_watch) {
    half_close_case(utest_result, KL_HTTP_SUSPEND_HANGUP_OFF);
}

/* ── A client's half-close while the server's final output is still queued ──────────────────────
 *
 * Every completion backend reports a client's FIN as an orderly end of input (completion.h,
 * KL_COMP_READ: ok=1 with no bytes) and a reset or other failure as ok=0. The driver relies on the
 * difference: after an orderly end it still sends what is queued (a streamed answer, a linger's tail,
 * a close_notify, a GOAWAY, a Close frame), after a failure it closes at once. A backend that reported
 * the FIN as a failure would cut the queued output off. Two paths through comp_on_read:
 *   - CUT:    the handler streams an answer larger than the sockets take, ends it, then awaits the
 *             body; the client sends none, half-closes, and only then reads. The body is cut, the
 *             connection closes once the queued answer is out (kl_internal_comp_close_after_output).
 *   - REJECT: the same, but the client sends part of the body and the reader refuses it: the answer
 *             (whose head is out) is finished while the rest of the body is discarded
 *             (reject_discard). The client's FIN stops the reading, the answer goes on
 *             (reject_input_eof).
 * Either way the client must read the whole answer, its terminating chunk, then the close. */
#define HC_CHUNKS 256                                      /* 16 MiB: more than both sockets take */
static int g_hc_refuse;

typedef struct { KlHttpBodyReader base; KlAllocator *alloc; } HcReader;
static int hc_on_data(KlHttpBodyReader *r, const char *d, size_t n) {
    (void)r; (void)d; (void)n;
    return g_hc_refuse ? -1 : 0;
}
static void hc_noop(KlHttpBodyReader *r) { (void)r; }
static void hc_destroy(KlHttpBodyReader *r) {
    HcReader *h = (HcReader *)r;
    kl_free(h->alloc, h, sizeof *h);
}
static KlHttpBodyReader *hc_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    (void)req; (void)ud;
    HcReader *h = kl_malloc(alloc, sizeof *h);
    if (!h) return NULL;
    memset(h, 0, sizeof *h);
    h->base.on_data = hc_on_data;
    h->base.on_complete = hc_noop;
    h->base.on_error = hc_noop;
    h->base.destroy = hc_destroy;
    h->alloc = alloc;
    return &h->base;
}
static void hc_stream_then_await(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    if (kl_http_response_begin_stream(res, 200, &w, &wc) < 0) return;
    memset(g_big_chunk, 'H', sizeof g_big_chunk);
    for (int i = 0; i < HC_CHUNKS; i++) (void)w(wc, g_big_chunk, sizeof g_big_chunk);
    (void)kl_http_response_end_stream(res);
    (void)kl_http_request_await_body(req);
}

static void half_close_queued_case(int *utest_result, int refuse) {
    KlHttpServer srv;
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4, .read_timeout_ms = 10000,
                               .body_timeout_ms = 60000, .header_timeout_ms = -1 };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    if (!(kl_internal_event_caps(&kl_http_server_event_ctx(&srv)->loop) & KL_EVENT_CAP_COMPLETION)) {
        kl_http_server_free(&srv);
        UTEST_SKIP("The completion driver's end-of-input handling");
    }
    g_hc_refuse = refuse;
    kl_http_server_route_streaming_async(&srv, "POST", "/hc", hc_stream_then_await, NULL, hc_factory);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &srv);
    wait_for_bind(&srv);
    int fd = connect_rcvbuf(kl_http_server_bound_port(&srv), 4096);
    size_t got = 0;
    int ended = 0, closed = 0;
    if (fd >= 0) {
        const char *rq = "POST /hc HTTP/1.1\r\nHost: x\r\nContent-Length: 100000\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        kl_test_sleep_ms(300);                            /* the answer fills both sockets */
        if (refuse) {
            (void)kl_test_sockwrite(fd, "0123456789", 10);   /* refused: the rest is discarded */
            kl_test_sleep_ms(200);
        }
#if defined(_WIN32)
        (void)shutdown((SOCKET)fd, SD_SEND);              /* half-close; the answer is still queued */
#else
        (void)shutdown(fd, SHUT_WR);                      /* half-close; the answer is still queued */
#endif
        kl_test_sleep_ms(300);                            /* the server sees the FIN first */
        static char buf[64 * 1024];
        char tail[8] = {0};
        uint64_t start = kl_monotonic_ms();
        while (kl_monotonic_ms() - start < 20000) {
            if (kl_test_poll1(fd, 0, 200) <= 0) continue;
            kl_ssize_t n = kl_test_sockread(fd, buf, sizeof buf);
            if (n == 0) { closed = 1; break; }
            if (n < 0) break;
            got += (size_t)n;
            size_t keep = (size_t)n < 5 ? (size_t)n : 5;      /* the last 5 bytes seen: "0\r\n\r\n" */
            memmove(tail, tail + keep, 5 - keep);
            memcpy(tail + 5 - keep, buf + n - keep, keep);
            if (memcmp(tail, "0\r\n\r\n", 5) == 0) ended = 1;
        }
        kl_test_closesock(fd);
    }
    kl_http_server_stop(&srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&srv);
    printf("  half-close with queued output (%s): %zu bytes read, ended %d, closed %d\n",
           refuse ? "rejected body" : "cut body", got, ended, closed);
    ASSERT_TRUE(fd >= 0);
    ASSERT_TRUE(got > (size_t)HC_CHUNKS * BIG_CHUNK);     /* every byte of the answer, plus framing */
    ASSERT_TRUE(ended);                                   /* and its terminating chunk */
    ASSERT_TRUE(closed);                                  /* then the server's orderly close */
}
UTEST(completion_output, a_half_close_while_the_answer_is_queued_delivers_it) {
    half_close_queued_case(utest_result, 0);
}
UTEST(completion_output, a_half_close_while_a_rejected_body_is_discarded_delivers_the_answer) {
    half_close_queued_case(utest_result, 1);
}

/* ── A buffered response larger than the backend's send_max ──────────────────────────────────────
 *
 * A completion backend may cap one post_send (KlCompletionOps.send_max): EFI copies a send into a
 * buffer of that size and fails a longer post. The output queue honoured the cap, but a buffered
 * plaintext response was posted whole, so on such a backend any response above the cap failed and
 * the connection closed with nothing sent. The compiled-in completion backend is wrapped here as a
 * runtime provider whose post_send enforces a 4 KiB cap the way EFI does; a 64 KiB buffered response
 * must still arrive whole. Completion backends only. */
#ifndef KEEL_NO_COMPLETION   /* kl_comp_ops_builtin exists only with the completion axis */
#define SMAX_CAP  4096u
#define SMAX_BODY (64 * 1024)
static char g_smax_body[SMAX_BODY];
static int  g_smax_oversized;     /* posts the wrapper refused */
static KlCompletionOps g_smax_comp;
static KlEventOps      g_smax_ops;
static const KlEventProvider g_smax_prov = { &g_smax_ops, "send-max-cap" };

static int  smax_init(KlEventLoop *l) { return kl_event_init_builtin(l); }
static int  smax_add(KlEventLoop *l, KlSocketHandle fd, KlEventMask m, void *u) {
    return kl_event_add_builtin(l, fd, m, u);
}
static int  smax_mod(KlEventLoop *l, KlSocketHandle fd, KlEventMask m, void *u) {
    return kl_event_mod_builtin(l, fd, m, u);
}
static int  smax_del(KlEventLoop *l, KlSocketHandle fd) { return kl_event_del_builtin(l, fd); }
static int  smax_wait(KlEventLoop *l, KlEvent *o, int mx, int to) {
    return kl_event_wait_builtin(l, o, mx, to);
}
static void smax_close(KlEventLoop *l) { kl_event_close_builtin(l); }
static unsigned smax_caps(const KlEventLoop *l) { return kl_event_caps_builtin(l); }
static const struct KlSocketProvider *smax_native(const KlEventLoop *l) {
    return kl_event_native_provider_builtin(l);
}
static int smax_post_send(KlStream *st, const KlIoVec *iov, int n, size_t total) {
    if (total > SMAX_CAP) { g_smax_oversized++; return -1; }   /* as EFI's el_post_send */
    return kl_comp_ops_builtin()->post_send(st, iov, n, total);
}

static void handle_smax(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    memset(g_smax_body, 'S', sizeof g_smax_body);
    kl_http_response_status(res, 200);
    kl_http_response_body_borrow(res, g_smax_body, sizeof g_smax_body);
}

static KlHttpServer smax_srv;

UTEST(completion_output, a_buffered_response_above_send_max_arrives_whole) {
    KlEventLoop probe;
    memset(&probe, 0, sizeof(probe));
    if (!kl_comp_ops_builtin() || !(kl_event_caps_builtin(&probe) & KL_EVENT_CAP_COMPLETION))
        UTEST_SKIP("send_max applies only to completion backends");
    g_smax_comp = *kl_comp_ops_builtin();
    g_smax_comp.post_send = smax_post_send;
    g_smax_comp.send_max = SMAX_CAP;
    memset(&g_smax_ops, 0, sizeof(g_smax_ops));
    g_smax_ops.init = smax_init; g_smax_ops.add = smax_add; g_smax_ops.mod = smax_mod;
    g_smax_ops.del = smax_del; g_smax_ops.wait = smax_wait; g_smax_ops.close = smax_close;
    g_smax_ops.caps = smax_caps; g_smax_ops.native_provider = smax_native;
    g_smax_ops.completion = &g_smax_comp;
    g_smax_oversized = 0;

    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4 };
    cfg.event_provider = &g_smax_prov;
    ASSERT_EQ(0, kl_http_server_init(&smax_srv, &cfg));
    kl_http_server_route(&smax_srv, "GET", "/big", handle_smax, NULL, NULL);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &smax_srv);
    wait_for_bind(&smax_srv);

    static char buf[SMAX_BODY + 1024];
    int closed = 0;
    kl_ssize_t got = 0;
    int fd = connect_rcvbuf(kl_http_server_bound_port(&smax_srv), 0);
    if (fd >= 0) {
        const char *rq = "GET /big HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        got = read_until_close(fd, buf, sizeof buf, 3000, &closed);
        kl_test_closesock(fd);
    }
    int oversized = g_smax_oversized;
    kl_http_server_stop(&smax_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&smax_srv);

    const char *body = strstr(buf, "\r\n\r\n");
    size_t body_len = body ? (size_t)(got - (body + 4 - buf)) : 0;
    ASSERT_EQ(0, oversized);                         /* was 1: the whole response in one post */
    ASSERT_TRUE(strncmp(buf, "HTTP/1.1 200", 12) == 0);
    ASSERT_EQ((size_t)SMAX_BODY, body_len);
}

/* The output queue a buffered response above send_max is copied onto grows to the response's size.
 * Once that response is out on a kept-alive connection the queue gives the buffer back, rather than
 * holding a second copy of the connection's largest response until the slot is released. A second
 * request on the same connection reports the queue capacity from its handler (on the loop thread). */
static void handle_smax_cap(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    const KlHttpConn *c = kl_http_request_conn(req);
    char out[32];
    int n = snprintf(out, sizeof out, "cap=%lu", (unsigned long)c->comp_tlsq_cap);
    kl_http_response_status(res, 200);
    kl_http_response_body_copy(res, out, (size_t)n);
}

/* Read one response of `body_len` body bytes (headers end with the blank line). Bytes read. */
static kl_ssize_t read_response_of(int fd, char *buf, size_t buflen, size_t body_len) {
    kl_ssize_t total = 0;
    while (total < (kl_ssize_t)buflen - 1) {
        buf[total] = '\0';
        const char *hdr_end = strstr(buf, "\r\n\r\n");
        if (hdr_end && (size_t)(total - (hdr_end + 4 - buf)) >= body_len) break;
        if (kl_test_poll1(fd, 0, 3000) <= 0) break;
        kl_ssize_t n = kl_test_sockread(fd, buf + total, buflen - (size_t)total - 1);
        if (n <= 0) break;
        total += n;
    }
    buf[total] = '\0';
    return total;
}

UTEST(completion_output, the_queue_gives_back_a_large_response_buffer_at_keep_alive) {
    KlEventLoop probe;
    memset(&probe, 0, sizeof(probe));
    if (!kl_comp_ops_builtin() || !(kl_event_caps_builtin(&probe) & KL_EVENT_CAP_COMPLETION))
        UTEST_SKIP("send_max applies only to completion backends");
    g_smax_comp = *kl_comp_ops_builtin();
    g_smax_comp.post_send = smax_post_send;
    g_smax_comp.send_max = SMAX_CAP;
    memset(&g_smax_ops, 0, sizeof(g_smax_ops));
    g_smax_ops.init = smax_init; g_smax_ops.add = smax_add; g_smax_ops.mod = smax_mod;
    g_smax_ops.del = smax_del; g_smax_ops.wait = smax_wait; g_smax_ops.close = smax_close;
    g_smax_ops.caps = smax_caps; g_smax_ops.native_provider = smax_native;
    g_smax_ops.completion = &g_smax_comp;
    g_smax_oversized = 0;

    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4 };
    cfg.event_provider = &g_smax_prov;
    ASSERT_EQ(0, kl_http_server_init(&smax_srv, &cfg));
    kl_http_server_route(&smax_srv, "GET", "/big", handle_smax, NULL, NULL);
    kl_http_server_route(&smax_srv, "GET", "/cap", handle_smax_cap, NULL, NULL);
    static KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &smax_srv);
    wait_for_bind(&smax_srv);

    static char buf[SMAX_BODY + 1024];
    static char buf2[1024];
    int closed = 0;
    kl_ssize_t got = 0;
    buf[0] = buf2[0] = '\0';
    int fd = connect_rcvbuf(kl_http_server_bound_port(&smax_srv), 0);
    if (fd >= 0) {
        const char *rq = "GET /big HTTP/1.1\r\nHost: x\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        got = read_response_of(fd, buf, sizeof buf, SMAX_BODY);
        const char *rq2 = "GET /cap HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq2, strlen(rq2));
        (void)read_until_close(fd, buf2, sizeof buf2, 3000, &closed);
        kl_test_closesock(fd);
    }
    kl_http_server_stop(&smax_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&smax_srv);

    const char *body = strstr(buf, "\r\n\r\n");
    size_t body_len = body ? (size_t)(got - (body + 4 - buf)) : 0;
    ASSERT_EQ((size_t)SMAX_BODY, body_len);
    const char *capp = strstr(buf2, "cap=");
    ASSERT_TRUE(capp != NULL);
    unsigned long cap = strtoul(capp + 4, NULL, 10);
    ASSERT_LE(cap, 32768ul);                     /* was >= 64 KiB: kept until the slot's release */
}
#endif /* !KEEL_NO_COMPLETION */

/* ── A streamed response left unended once its backlog is out ───────────────────────────────────
 * A handler that streams more than the socket takes at once and returns without ending the stream
 * (and without suspending) has given the response up: what it wrote is all there is. Had all of it
 * gone out inline, the connection would have closed at once; with a backlog it is flushed first and
 * must then end the same way. Readiness kept the drained connection SENDING with WRITE armed and
 * nothing to send: a busy loop on every tick, and the activity time each wakeup refreshed kept the
 * idle sweep from ever ending it. Completion treated the drained response as complete and kept the
 * connection for another request after a chunked body with no terminating chunk. Either way the
 * client saw no end within its read window, which is what these tests check.
 *
 * Which model each test discriminates: the two handler-return tests fail only on readiness (on a
 * completion loop the queue takes every write while the handler runs, so nothing is buffered at its
 * return and the connection already closed); the resume test fails on both. */
#define UE_CHUNKS 15                                       /* 960 KiB: fits the outbound buffer */
static KlHttpServer ue_srv;
static int g_ue_written;

static void handle_unended(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    shrink_sndbuf(kl_http_request_conn(req));
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    if (kl_http_response_begin_stream(res, 200, &w, &wc) < 0) return;
    memset(g_big_chunk, 'U', sizeof g_big_chunk);
    for (int i = 0; i < UE_CHUNKS; i++)
        if (w(wc, g_big_chunk, sizeof g_big_chunk) == 0) g_ue_written++;
}

/* Read until the peer closes or `idle_ms` pass with nothing to read. Counts the bytes. The servers
 * here use a read timeout well past the read window, so only the response itself can end it. */
static size_t read_count_until_close(int fd, int idle_ms, int *closed) {
    static char chunk[64 * 1024];
    size_t total = 0;
    *closed = 0;
    for (;;) {
        if (kl_test_poll1(fd, 0, idle_ms) <= 0) break;
        kl_ssize_t n = kl_test_sockread(fd, chunk, sizeof chunk);
        if (n == 0) { *closed = 1; break; }
        if (n < 0) break;
        total += (size_t)n;
    }
    return total;
}

static void run_unended_stream(int use_tls, size_t *got, int *closed) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4, .read_timeout_ms = 5000 };
    if (use_tls) cfg.tls = &tls_cfg;
    *got = 0;
    *closed = 0;
    g_ue_written = 0;
    if (kl_http_server_init(&ue_srv, &cfg) < 0) return;
    kl_http_server_route(&ue_srv, "GET", "/unended", handle_unended, NULL, NULL);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &ue_srv);
    wait_for_bind(&ue_srv);
    int fd = connect_rcvbuf(kl_http_server_bound_port(&ue_srv), 4096);
    if (fd >= 0) {
        const char *rq = "GET /unended HTTP/1.1\r\nHost: x\r\n\r\n";   /* keep-alive */
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        kl_test_sleep_ms(300);                             /* the server's sends block meanwhile */
        *got = read_count_until_close(fd, 1500, closed);
        kl_test_closesock(fd);
    }
    kl_http_server_stop(&ue_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&ue_srv);
}

UTEST(completion_output, a_drained_stream_left_unended_ends_the_connection) {
    size_t got = 0;
    int closed = 0;
    run_unended_stream(0, &got, &closed);
    printf("  unended stream: %zu bytes, closed %d\n", got, closed);
    ASSERT_EQ(g_ue_written, UE_CHUNKS);
    ASSERT_TRUE(got > (size_t)UE_CHUNKS * BIG_CHUNK);      /* everything written arrived */
    ASSERT_TRUE(closed);                                   /* was (readiness): spun on WRITE */
}

UTEST(completion_output, a_drained_tls_stream_left_unended_ends_the_connection) {
    size_t got = 0;
    int closed = 0;
    run_unended_stream(1, &got, &closed);
    printf("  unended TLS stream: %zu bytes, closed %d\n", got, closed);
    ASSERT_EQ(g_ue_written, UE_CHUNKS);
    ASSERT_TRUE(got > (size_t)UE_CHUNKS * BIG_CHUNK);
    ASSERT_TRUE(closed);                                   /* was (readiness): spun on WRITE */
}

/* The same once a suspension ends: a producer that wrote a backlog while suspended (to a client
 * reading slowly) and resumes without ending the stream. On a completion loop this is how a drain
 * is still pending at the resume (while the handler runs, the queue takes everything). */
#define UR_CHUNKS 24                                       /* 1.5 MiB: past the completion queue */
typedef struct {
    KlAsyncOp op;
    KlAsyncToken tok;      /* this suspension, from kl_async_suspend */
    KlHttpResponseWriteFn w;
    void *wc;
    int accepted, resumed;
} UnendedResume;
static UnendedResume g_ur;
static KlHttpServer ur_srv;

static void ur_resume(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    g_ur.resumed = 1;                                      /* and does not end the stream */
}
static void ur_push(void *ud) {
    (void)ud;
    memset(g_big_chunk, 'R', sizeof g_big_chunk);
    for (int i = 0; i < UR_CHUNKS; i++)
        if (g_ur.w(g_ur.wc, g_big_chunk, sizeof g_big_chunk) == 0) g_ur.accepted++;
    kl_async_complete(&ur_srv, g_ur.tok);
}
static void handle_unended_resume(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    memset(&g_ur, 0, sizeof g_ur);
    KlHttpConn *c = kl_http_request_conn(req);
    shrink_sndbuf(c);
    /* An outbound buffer that holds the whole push, so no write fails on either model. */
    if (kl_http_response_enable_drain(res, res->alloc, 4u << 20) < 0) return;
    if (kl_http_response_begin_stream(res, 200, &g_ur.w, &g_ur.wc) < 0) return;
    g_ur.op.on_resume = ur_resume;
    if (kl_async_suspend(&ur_srv, c, &g_ur.op, &g_ur.tok) < 0) return;
    (void)kl_timer_add(kl_http_server_event_ctx(&ur_srv), 50, ur_push, NULL);
}

UTEST(completion_output, a_stream_resumed_unended_with_a_backlog_ends_the_connection) {
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4, .read_timeout_ms = 5000 };
    ASSERT_EQ(0, kl_http_server_init(&ur_srv, &cfg));
    kl_http_server_route(&ur_srv, "GET", "/resume", handle_unended_resume, NULL, NULL);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &ur_srv);
    wait_for_bind(&ur_srv);
    size_t got = 0;
    int closed = 0;
    int fd = connect_rcvbuf(kl_http_server_bound_port(&ur_srv), 4096);
    if (fd >= 0) {
        const char *rq = "GET /resume HTTP/1.1\r\nHost: x\r\n\r\n";     /* keep-alive */
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        kl_test_sleep_ms(400);                             /* pushed and resumed meanwhile */
        got = read_count_until_close(fd, 1500, &closed);
        kl_test_closesock(fd);
    }
    int accepted = g_ur.accepted, resumed = g_ur.resumed;
    kl_http_server_stop(&ur_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&ur_srv);
    printf("  resumed unended: %d chunks taken, %zu bytes, closed %d\n", accepted, got, closed);
    ASSERT_TRUE(resumed);
    ASSERT_EQ(accepted, UR_CHUNKS);
    ASSERT_TRUE(got > (size_t)accepted * BIG_CHUNK);       /* everything taken arrived */
    ASSERT_TRUE(closed);              /* was: readiness spun on WRITE, completion kept it alive */
}

/* ── An idle event stream waits for its producer past the read timeout ──────────────────────────
 * The way to push events later: start the stream, suspend, write from a timer (or a watcher, or
 * another connection's event), and end it from the resume. A suspended connection is exempt from
 * the idle timeout and is not in the loop, so an event stream quiet for longer than read_timeout_ms
 * is neither cut off nor woken, on either model. */
typedef struct {
    KlAsyncOp op;
    KlAsyncToken tok;      /* this suspension, from kl_async_suspend */
    KlHttpSse sse;
    int resumed;
} IdleSse;
static IdleSse g_is;
static KlHttpServer is_srv;

static void is_resume(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    g_is.resumed = 1;
    (void)kl_http_sse_end(&g_is.sse);
}
static void is_push(void *ud) {
    (void)ud;
    (void)kl_http_sse_event(&g_is.sse, NULL, "two", 3, NULL);
    kl_async_complete(&is_srv, g_is.tok);
}
static void handle_idle_sse(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    memset(&g_is, 0, sizeof g_is);
    if (kl_http_sse_begin(res, &g_is.sse) < 0) return;
    (void)kl_http_sse_event(&g_is.sse, NULL, "one", 3, NULL);
    g_is.op.on_resume = is_resume;
    if (kl_async_suspend(&is_srv, kl_http_request_conn(req), &g_is.op, &g_is.tok) < 0) return;
    (void)kl_timer_add(kl_http_server_event_ctx(&is_srv), 600, is_push, NULL);   /* 3x the timeout */
}

UTEST(completion_output, an_idle_suspended_event_stream_outlives_the_read_timeout) {
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4, .read_timeout_ms = 200 };
    ASSERT_EQ(0, kl_http_server_init(&is_srv, &cfg));
    kl_http_server_route(&is_srv, "GET", "/events", handle_idle_sse, NULL, NULL);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &is_srv);
    wait_for_bind(&is_srv);
    static char buf[4096];
    int closed = 0;
    buf[0] = '\0';
    int fd = connect_rcvbuf(kl_http_server_bound_port(&is_srv), 0);
    if (fd >= 0) {
        /* Connection: close: an ended stream is otherwise kept alive for the next request. */
        const char *rq = "GET /events HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        (void)read_until_close(fd, buf, sizeof buf, 2000, &closed);
        kl_test_closesock(fd);
    }
    int resumed = g_is.resumed;
    kl_http_server_stop(&is_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&is_srv);
    ASSERT_TRUE(resumed);
    ASSERT_TRUE(strstr(buf, "b\r\ndata: one\n\n\r\n") != NULL);  /* one chunk per event */
    ASSERT_TRUE(strstr(buf, "b\r\ndata: two\n\n\r\n") != NULL);
    ASSERT_TRUE(strstr(buf, "0\r\n\r\n") != NULL);        /* the stream's end */
    ASSERT_TRUE(strstr(buf, " 408 ") == NULL);
    ASSERT_TRUE(closed);
}

/* ── A stream ended twice, over a real connection ────────────────────────────────────────────
 * The response-object tests show the second "0\r\n\r\n" and what it does to a reused response.
 * This is the same defect through a real KlHttpServer on a real TCP connection, so the wire is the
 * server's own output rather than a test driving the response API.
 *
 * Scope, measured rather than assumed. In THIS configuration the handler writes a few bytes that are
 * all accepted inside the handler, and the driver ends the response there: the connection is closed
 * after it, with no Connection: header (a buffered response on the same server build does answer a
 * second request on the same connection). That closure belongs to the all-accepted-inline path and is
 * NOT a property of streamed responses generally: when the terminating chunk is not fully flushed
 * inside the handler -- the outbound buffer still holds bytes at handler return, which is what
 * kl_http_response_enable_drain() produces under backpressure -- the response is finished on the
 * writable path, the ordinary keep-alive rules apply, and a second request is answered on the same
 * connection (measured, 4 MiB and 8 MiB streamed bodies with a bounded client receive window). So no
 * claim is made here either way about closure under backpressure; the contract is the bound, not a
 * close (docs/contracts/streaming.md: a stream that never got its terminating chunk is never kept
 * alive, and a buffered remainder is bounded by KlDrain.max_size).
 *
 * What this test pins is therefore the part that holds on every path: the response ends AT its single
 * terminating chunk with nothing trailing it -- those trailing bytes are what a client reads as the
 * start of the next response, and what a proxy in front of the server has to make sense of. The
 * reused-connection case is covered directly at the response layer by
 * response.the_next_response_after_a_double_ended_stream_starts_at_the_right_boundary.
 */
static KlHttpServer te_srv;
static char te_first[4096];
static kl_ssize_t te_first_len = -1;
static int te_first_closed = -1;

static void handle_end_twice(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    if (kl_http_response_begin_stream(res, 200, &w, &wc) < 0) return;
    w(wc, "abc", 3);
    (void)kl_http_response_end_stream(res);
    (void)kl_http_response_end_stream(res);      /* the double close */
}

static int te_count_term(const char *b, size_t n) {
    int hits = 0;
    for (size_t i = 0; i + 5 <= n; i++)
        if (memcmp(b + i, "0\r\n\r\n", 5) == 0) hits++;
    return hits;
}

static void te_run(void) {
    te_first[0] = '\0';
    te_first_len = -1;
    te_first_closed = -1;
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4, .read_timeout_ms = 5000 };
    if (kl_http_server_init(&te_srv, &cfg) < 0) return;
    kl_http_server_route(&te_srv, "GET", "/twice", handle_end_twice, NULL, NULL);
    KlPlatThread tid;
    if (kl_internal_plat_thread_create(&tid, server_thread_fn, &te_srv) != 0) {
        kl_http_server_free(&te_srv);
        return;
    }
    wait_for_bind(&te_srv);
    int fd = connect_rcvbuf(kl_http_server_bound_port(&te_srv), 0);
    if (fd >= 0) {
        const char *rq1 = "GET /twice HTTP/1.1\r\nHost: x\r\n\r\n";       /* keep-alive */
        (void)kl_test_sockwrite(fd, rq1, strlen(rq1));
        te_first_len = read_until_close(fd, te_first, sizeof te_first, 600, &te_first_closed);
        kl_test_closesock(fd);
    }
    kl_http_server_stop(&te_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&te_srv);
}

UTEST(completion_output, ending_a_stream_twice_leaves_the_connection_framing_clean) {
    te_run();                                    /* server stopped before any assert */

    ASSERT_TRUE(te_first_len > 0);
    printf("  first response: %lld byte(s), terminators=%d, closed=%d\n",
           (long long)te_first_len, te_count_term(te_first, (size_t)te_first_len), te_first_closed);

    ASSERT_EQ(te_count_term(te_first, (size_t)te_first_len), 1);      /* was 2 */
    /* The response ends AT its terminating chunk: nothing follows it on the connection. */
    ASSERT_TRUE((size_t)te_first_len >= 5 &&
                memcmp(te_first + te_first_len - 5, "0\r\n\r\n", 5) == 0);
    ASSERT_TRUE(strstr(te_first, "3\r\nabc\r\n") != NULL);
    /* The exact length: status line + Transfer-Encoding + empty line + one chunk + one terminator.
     * The unfixed wire is 5 bytes longer -- the stray terminator, byte for byte. */
    ASSERT_EQ((size_t)te_first_len, (size_t)60);
    /* Not asserted: whether the server closed. On this all-accepted-inline path the connection ends
     * after the response either way, and on other streamed paths it does not (see the scope note), so
     * closure says nothing about this defect. Recorded, not judged. */
    printf("  (connection closed by the server: %d)\n", te_first_closed);
}

/* ── A legacy on_drain producer is bounded on a completion loop ─────────────────────────────────
 * The classic backpressure loop: write until the response's drain holds bytes, then wait for its
 * on_drain and write again. On a completion loop on_drain fired while the driver was moving the
 * backlog onto the output queue, with the queue's bound lifted for the driver, so every write the
 * producer made from it was taken too: one callback accepted 8 MiB for a client that was not
 * reading. on_drain now fires after the move, and writes from it are bounded like any other. The
 * whole stream must still arrive, in full, once the client reads. Completion backends only. */
#define LD_TOTAL     160       /* 10 MiB in 64 KiB chunks */
#define LD_PER_CALL  128       /* what one on_drain offers at most: 8 MiB */
typedef struct {
    KlAsyncOp op;
    KlAsyncToken tok;      /* this suspension, from kl_async_suspend */
    KlHttpResponse *res;
    KlHttpResponseWriteFn w;
    void *wc;
    int total, calls, max_per_call, failed, finishing, drain_on;
    int early;                /* complete the op early, with bytes in the drain; the producer ends */
    int completing, finish_tries, completed_pending, completed, calls_after;
} LdStream;
static LdStream g_ld;
static int g_ld_early;
static KlHttpServer ld_srv;

static void ld_resume(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    if (!g_ld.early) kl_http_response_end_stream(g_ld.res);
}
static void ld_finish(void *ud) {
    (void)ud;
    /* The early case completes only while bytes wait in the drain: the path under test is the
     * driver moving them when the connection starts sending. */
    if (g_ld.early && !kl_drain_pending(&g_ld.res->drain)) {
        if (++g_ld.finish_tries < 2000) {
            (void)kl_timer_add(kl_http_server_event_ctx(&ld_srv), 1, ld_finish, NULL);
            return;
        }
        g_ld.failed = 1;
    }
    g_ld.completed_pending = g_ld.early && kl_drain_pending(&g_ld.res->drain);
    g_ld.completed = 1;                        /* before: the driver may call on_drain from inside */
    kl_async_complete(&ld_srv, g_ld.tok);
}
static void ld_refill(void *ud) {
    (void)ud;
    if (g_ld.failed || g_ld.finishing) return;
    g_ld.calls++;
    if (g_ld.completed) g_ld.calls_after++;
    int n = 0;
    while (n < LD_PER_CALL && g_ld.total < LD_TOTAL) {
        if (g_ld.w(g_ld.wc, g_big_chunk, sizeof g_big_chunk) < 0) { g_ld.failed = 1; return; }
        n++;
        g_ld.total++;
        if (kl_drain_pending(&g_ld.res->drain)) break;       /* backpressure: wait for on_drain */
    }
    if (n > g_ld.max_per_call) g_ld.max_per_call = n;
    if (g_ld.early) {
        /* The op completes while bytes wait in the drain; the driver then moves them itself (the
         * connection's send path) and this callback keeps refilling until it ends the stream. */
        if (!g_ld.completing && g_ld.total >= 20 && kl_drain_pending(&g_ld.res->drain)) {
            g_ld.completing = 1;
            (void)kl_timer_add(kl_http_server_event_ctx(&ld_srv), 0, ld_finish, NULL);
        }
        if (g_ld.total >= LD_TOTAL) {
            g_ld.finishing = 1;
            if (kl_http_response_end_stream(g_ld.res) < 0) g_ld.failed = 1;
        }
        return;
    }
    if (g_ld.total >= LD_TOTAL) {
        g_ld.finishing = 1;
        (void)kl_timer_add(kl_http_server_event_ctx(&ld_srv), 0, ld_finish, NULL);
    }
}
static void ld_start(void *ud) {
    (void)ud;
    g_ld.drain_on = g_ld.res->drain_enabled;
    if (!g_ld.drain_on) { g_ld.failed = 1; return; }
    kl_drain_on_drain(&g_ld.res->drain, ld_refill, NULL);
    ld_refill(NULL);
}
static void handle_legacy_drain(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    memset(&g_ld, 0, sizeof g_ld);
    g_ld.early = g_ld_early;
    g_ld.res = res;
    memset(g_big_chunk, 'L', sizeof g_big_chunk);
    if (kl_http_response_begin_stream(res, 200, &g_ld.w, &g_ld.wc) < 0) return;
    g_ld.op.on_resume = ld_resume;
    if (kl_async_suspend(&ld_srv, kl_http_request_conn(req), &g_ld.op, &g_ld.tok) < 0) return;
    (void)kl_timer_add(kl_http_server_event_ctx(&ld_srv), 20, ld_start, NULL);
}

static void legacy_drain_case(int *utest_result, int tls, int early) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 2, .tls = tls ? &tls_cfg : NULL };
    ASSERT_EQ(0, kl_http_server_init(&ld_srv, &cfg));
    if (!(kl_internal_event_caps(&ld_srv.ev.loop) & KL_EVENT_CAP_COMPLETION)) {
        kl_http_server_free(&ld_srv);
        UTEST_SKIP("The output queue's driver bypass exists only on completion backends");
    }
    kl_http_server_route(&ld_srv, "GET", "/ld", handle_legacy_drain, NULL, NULL);
    g_ld_early = early;
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &ld_srv);
    wait_for_bind(&ld_srv);
    size_t got = 0;
    int closed = 0;
    int fd = connect_rcvbuf(kl_http_server_bound_port(&ld_srv), 64 * 1024);
    if (fd >= 0) {
        const char *rq = "GET /ld HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        kl_test_sleep_ms(300);                       /* not reading: the producer meets the bound */
        got = read_paced(fd, 0, &closed);            /* then everything, to the close */
        kl_test_closesock(fd);
    }
    kl_http_server_stop(&ld_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&ld_srv);
    printf("  legacy on_drain (%s%s): %d chunks in %d calls, at most %d per call, %zu bytes read\n",
           tls ? "tls" : "plain", early ? ", completed early" : "", g_ld.total, g_ld.calls, g_ld.max_per_call, got);
    ASSERT_TRUE(g_ld.drain_on);
    ASSERT_FALSE(g_ld.failed);
    ASSERT_GT(g_ld.calls, 1);
    if (early) {
        /* Once the op has completed the response is the driver's: it ends when its buffer empties
         * with nothing more written (http_connection.c, conn_stream_given_up). What on_drain writes
         * before it returns, the end of the stream included, is still this response's, and is sent
         * before the response completes (it used to complete at the old end mark, with the rest
         * still in the drain). Those writes are bounded too: they used to be taken without limit
         * (128 chunks in one callback). */
        ASSERT_TRUE(g_ld.completing);
        ASSERT_TRUE(g_ld.completed_pending);           /* the op completed with the drain holding bytes */
        ASSERT_GE(g_ld.calls_after, 1);                /* and on_drain was called after it: the path */
        ASSERT_LE(g_ld.max_per_call, 40);
        ASSERT_EQ(g_ld.total, LD_TOTAL);
        ASSERT_GE(got, (size_t)LD_TOTAL * BIG_CHUNK);  /* all of it went out, in full */
        ASSERT_TRUE(closed);
        return;
    }
    ASSERT_EQ(g_ld.total, LD_TOTAL);
    /* One call may fill the queue's room (1 MiB, 16 chunks) and the drain behind it: far below the
     * 128 one call could add before. */
    ASSERT_LE(g_ld.max_per_call, 40);
    ASSERT_GE(got, (size_t)LD_TOTAL * BIG_CHUNK);    /* all of it went out, in full */
    ASSERT_TRUE(closed);
}
UTEST(completion_output, a_legacy_on_drain_producer_is_bounded) { legacy_drain_case(utest_result, 0, 0); }
UTEST(completion_output, a_legacy_on_drain_tls_producer_is_bounded) { legacy_drain_case(utest_result, 1, 0); }
/* The same producer after its op completed with bytes still in the drain: the connection's send
 * path moves them, the on_drain it fires is bounded too, and what it writes (up to the end of the
 * stream) is delivered in full before the response completes. */
UTEST(completion_output, a_legacy_on_drain_producer_after_completion_is_bounded) { legacy_drain_case(utest_result, 0, 1); }
UTEST(completion_output, a_legacy_on_drain_tls_producer_after_completion_is_bounded) { legacy_drain_case(utest_result, 1, 1); }

/* ── Bounded streaming on a live connection: try_write and the writable edge ─────────────────────
 * A suspended producer that writes only through kl_http_response_stream_try_write and waits for the
 * writable edge on WOULD_BLOCK: the whole stream arrives byte-exact (the client de-chunks and checks
 * every byte), the response's pending output never exceeds its capacity, and the edge does the
 * pacing. Both axes; plaintext and (mock) TLS. */
#define SA_TOTAL  (8u * 1024u * 1024u)
#define SA_CHUNK  (16u * 1024u)
#define SA_CAP    (64u * 1024u)
static unsigned char sa_byte(size_t k) { return (unsigned char)((k * 131u) ^ (k >> 10)); }
typedef struct {
    KlAsyncOp op;
    KlAsyncToken tok;      /* this suspension, from kl_async_suspend */
    KlHttpResponse *res;
    size_t sent, total, max_pending, cap;
    size_t max_held;               /* independent of the API: drain + output queue, read directly */
    KlHttpConn *conn;
    int mixed;                     /* after each WOULD_BLOCK, write one byte through the legacy writer */
    KlHttpResponseWriteFn w;
    void *wc;
    int would_blocks, edges, edges_after_end, ended, completed;
    KlHttpStreamStatus failed;     /* 0 (ACCEPTED) = none */
} SaStream;
static SaStream g_sa;
static int g_sa_cancelled;   /* polled by the test thread: atomic (atomic_flags.h) */
static int g_sa_mixed;
static KlHttpServer sa_srv;

static void sa_pump(void);
static void sa_on_writable(void *ud) {
    (void)ud;
    g_sa.edges++;
    if (g_sa.ended || T_LOAD(g_sa_cancelled)) { g_sa.edges_after_end++; return; }
    sa_pump();                                       /* a progress point: writing here is allowed */
}
static void sa_resume(KlAsyncOp *op, void *ud) { (void)op; (void)ud; g_sa.completed = 1; }
static void sa_cancel(KlAsyncOp *op, void *ud) { (void)op; (void)ud; T_INC(g_sa_cancelled); }
static void sa_pump(void) {
    static unsigned char chunk[SA_CAP];
    /* Mixed: chunks that frame to exactly the capacity ("fff8\r\n" + 65528 + CRLF), so any byte
     * still pending makes the write WOULD_BLOCK, and the drain is often nearly empty when it does. */
    const size_t csz = g_sa.mixed ? SA_CAP - 8 : SA_CHUNK;
    while (g_sa.sent < g_sa.total) {
        size_t n = g_sa.total - g_sa.sent < csz ? g_sa.total - g_sa.sent : csz;
        for (size_t i = 0; i < n; i++) chunk[i] = sa_byte(g_sa.sent + i);
        KlHttpStreamStatus st = kl_http_response_stream_try_write(g_sa.res, chunk, n);
        if (st == KL_HTTP_STREAM_WOULD_BLOCK) {
            g_sa.would_blocks++;
            /* Only when it fits: the legacy writer fails fatally at its cap (a chunk of 1 frames to
             * 6 bytes), and a drain can sit exactly at the capacity (Windows took none of it). */
            if (g_sa.mixed && kl_drain_buffered(&g_sa.res->drain) + 6 <= g_sa.cap) {
                /* A legacy write meanwhile (the next payload byte, so the stream stays exact): it
                 * can empty the drain while the edge is armed, which must still fire. */
                unsigned char one = sa_byte(g_sa.sent);
                if (g_sa.w(g_sa.wc, (const char *)&one, 1) < 0) {
                    g_sa.failed = KL_HTTP_STREAM_ERROR;
                    kl_async_cancel(&sa_srv, g_sa.tok);
                    return;
                }
                g_sa.sent += 1;
            }
            return;                                  /* wait for the edge */
        }
        if (st != KL_HTTP_STREAM_ACCEPTED) {
            g_sa.failed = st;
            kl_async_cancel(&sa_srv, g_sa.tok);      /* as an application would on a failed write */
            return;
        }
        g_sa.sent += n;
        size_t p = kl_http_response_stream_pending(g_sa.res);
        if (p > g_sa.max_pending) g_sa.max_pending = p;
        /* What Keel really holds, read from the structures themselves (white-box), so a pending
         * count that missed a queue could not hide it. */
        size_t held = kl_drain_buffered(&g_sa.res->drain) +
                      (size_t)(g_sa.conn->comp_tlsq_appended - g_sa.conn->comp_tlsq_sent);
        if (held > g_sa.max_held) g_sa.max_held = held;
    }
    g_sa.ended = 1;
    kl_http_response_end_stream(g_sa.res);
    kl_async_complete(&sa_srv, g_sa.tok);
}
static void sa_start(void *ud) { (void)ud; sa_pump(); }
static void handle_sa(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    int mixed = g_sa_mixed;
    memset(&g_sa, 0, sizeof g_sa);
    T_STORE(g_sa_cancelled, 0);
    g_sa.mixed = mixed;
    g_sa.res = res;
    g_sa.total = SA_TOTAL;
    KlHttpConn *c = kl_http_request_conn(req);
    g_sa.conn = c;
    shrink_sndbuf(c);
    if (kl_http_response_begin_stream(res, 200, &g_sa.w, &g_sa.wc) < 0) return;
    g_sa.cap = kl_http_response_stream_capacity(res);
    (void)kl_http_response_stream_on_writable(res, sa_on_writable, NULL);
    g_sa.op.on_resume = sa_resume;
    g_sa.op.on_cancel = sa_cancel;
    if (kl_async_suspend(&sa_srv, c, &g_sa.op, &g_sa.tok) < 0) return;
    (void)kl_timer_add(kl_http_server_event_ctx(&sa_srv), 0, sa_start, NULL);
}

/* De-chunk `raw` (after the head) into `out`; returns payload bytes, or -1 on a framing error.
 * *ended = 1 when the terminating chunk was seen. */
static long sa_dechunk(const char *raw, size_t n, unsigned char *out, size_t cap, int *ended) {
    const char *p = raw, *end = raw + n;
    const char *body = NULL;
    for (const char *q = p; q + 3 < end; q++)
        if (q[0] == '\r' && q[1] == '\n' && q[2] == '\r' && q[3] == '\n') { body = q + 4; break; }
    if (!body) return -1;
    p = body;
    size_t got = 0;
    *ended = 0;
    while (p < end) {
        size_t sz = 0;
        int digits = 0;
        while (p < end && *p != '\r') {
            char ch = *p++;
            int v = ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 :
                    ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
            if (v < 0) return -1;
            sz = sz * 16 + (size_t)v;
            digits++;
        }
        if (!digits || end - p < 2 || p[1] != '\n') return -1;
        p += 2;
        if (sz == 0) { *ended = 1; break; }
        if ((size_t)(end - p) < sz + 2 || got + sz > cap) return -1;
        memcpy(out + got, p, sz);
        got += sz;
        p += sz;
        if (p[0] != '\r' || p[1] != '\n') return -1;
        p += 2;
    }
    return (long)got;
}

static void bounded_stream_case(int *utest_result, int tls, int mixed) {
    g_sa_mixed = mixed;
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4, .stream_capacity = SA_CAP,
                               .tls = tls ? &tls_cfg : NULL };
    ASSERT_EQ(0, kl_http_server_init(&sa_srv, &cfg));
    kl_http_server_route(&sa_srv, "GET", "/sa", handle_sa, NULL, NULL);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &sa_srv);
    wait_for_bind(&sa_srv);
    size_t raw_cap = SA_TOTAL + SA_TOTAL / 8 + 65536;
    char *raw = malloc(raw_cap);
    unsigned char *body = malloc(SA_TOTAL);
    ASSERT_TRUE(raw && body);
    size_t raw_len = 0;
    int fd = connect_rcvbuf(kl_http_server_bound_port(&sa_srv), 8192);
    if (fd >= 0) {
        const char *rq = "GET /sa HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        /* Not reading at first: the producer meets its bound (some loopbacks, e.g. Windows, take
         * everything inline from a client that reads at once). Then mixed reads continuously, so the
         * socket often has room when a legacy byte follows a refusal. */
        kl_test_sleep_ms(300);
        uint64_t start = kl_monotonic_ms();
        while (kl_monotonic_ms() - start < 30000 && raw_len < raw_cap) {
            if (kl_test_poll1(fd, 0, 500) <= 0) continue;
            kl_ssize_t n = kl_test_sockread(fd, raw + raw_len, raw_cap - raw_len);
            if (n <= 0) break;
            raw_len += (size_t)n;
            if (raw_len >= 5 && memcmp(raw + raw_len - 5, "0\r\n\r\n", 5) == 0) break;
        }
        kl_test_closesock(fd);
    }
    kl_http_server_stop(&sa_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&sa_srv);
    int ended = 0;
    long got = sa_dechunk(raw, raw_len, body, SA_TOTAL, &ended);
    size_t mismatch = (size_t)-1;
    for (long i = 0; got > 0 && i < got; i++)
        if (body[i] != sa_byte((size_t)i)) { mismatch = (size_t)i; break; }
    printf("  bounded stream (%s): %ld payload bytes, ended %d, %d would-blocks, %d edges, "
           "max pending %zu (held %zu) of %zu, failed %d, cancelled %d\n", tls ? "tls" : "plain", got,
           ended, g_sa.would_blocks, g_sa.edges, g_sa.max_pending, g_sa.max_held, g_sa.cap,
           (int)g_sa.failed, T_LOAD(g_sa_cancelled));
    free(raw);
    free(body);
    ASSERT_EQ(g_sa.cap, (size_t)SA_CAP);
    ASSERT_EQ((int)g_sa.failed, 0);
    ASSERT_EQ(T_LOAD(g_sa_cancelled), 0);
    ASSERT_TRUE(g_sa.completed);
    ASSERT_EQ(got, (long)SA_TOTAL);                  /* every byte ... */
    ASSERT_EQ(mismatch, (size_t)-1);                 /* ... in order, exact */
    ASSERT_TRUE(ended);
    ASSERT_GT(g_sa.would_blocks, 0);                 /* the bound was met ... */
    ASSERT_GE(g_sa.edges, g_sa.would_blocks);        /* ... and every WOULD_BLOCK got its edge */
    if (!mixed) {                                    /* mixing forfeits the bound (documented) */
        ASSERT_LE(g_sa.max_pending, (size_t)SA_CAP); /* one bound, never exceeded ... */
        ASSERT_LE(g_sa.max_held, (size_t)SA_CAP);    /* ... by what is really held either */
    }
    ASSERT_EQ(g_sa.edges_after_end, 0);
}
UTEST(completion_output, a_bounded_stream_is_paced_by_the_writable_edge) { bounded_stream_case(utest_result, 0, 0); }
UTEST(completion_output, a_bounded_tls_stream_is_paced_by_the_writable_edge) { bounded_stream_case(utest_result, 1, 0); }
/* Mixed writers: a legacy write after each WOULD_BLOCK. The edge must still come every time (on
 * readiness the legacy write could empty the drain, and the write watch went with it). */
UTEST(completion_output, a_bounded_stream_mixed_with_legacy_writes_still_gets_its_edge) {
    bounded_stream_case(utest_result, 0, 1);
}

/* The client goes away while the producer waits for the edge: the op is cancelled once and the edge
 * never fires after it. */
UTEST(completion_output, a_bounded_stream_whose_client_leaves_is_cancelled_without_an_edge) {
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4, .stream_capacity = SA_CAP };
    ASSERT_EQ(0, kl_http_server_init(&sa_srv, &cfg));
    kl_http_server_route(&sa_srv, "GET", "/sa", handle_sa, NULL, NULL);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &sa_srv);
    wait_for_bind(&sa_srv);
    int fd = connect_rcvbuf(kl_http_server_bound_port(&sa_srv), 4096);
    size_t got = 0;
    if (fd >= 0) {
        const char *rq = "GET /sa HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        static char buf[64 * 1024];
        while (got < 32 * 1024) {                    /* read a little, so the stream is moving */
            if (kl_test_poll1(fd, 0, 2000) <= 0) break;
            kl_ssize_t n = kl_test_sockread(fd, buf, sizeof buf);
            if (n <= 0) break;
            got += (size_t)n;
        }
        kl_test_sleep_ms(200);                       /* the producer is now blocked on its bound */
        kl_test_closesock(fd);                       /* unread data: the close resets */
        for (int i = 0; i < 300 && !T_LOAD(g_sa_cancelled); i++) kl_test_sleep_ms(10);
        kl_test_sleep_ms(100);                       /* any late edge would fire meanwhile */
    }
    int cancelled = T_LOAD(g_sa_cancelled);      /* before the stop: its teardown must not count */
    kl_http_server_stop(&sa_srv);
    kl_internal_plat_thread_join(&tid);
    int edges_after = g_sa.edges_after_end, wb = g_sa.would_blocks;
    kl_http_server_free(&sa_srv);
    ASSERT_TRUE(got > 0);
    ASSERT_GT(wb, 0);                                /* it really was waiting on the edge */
    ASSERT_EQ(cancelled, 1);
    ASSERT_EQ(edges_after, 0);
    ASSERT_FALSE(g_sa.completed);
}

/* After the writable edge, a producer that writes nothing more for a while: the edge fired exactly
 * once, the connection stays suspended and idle (no writes, no further callbacks), the WRITE
 * interest is gone once nothing needs it (white-box: no write watch), and the loop does not spin
 * (process CPU stays far below the idle window's wall time). Then the stream ends normally. */
typedef struct {
    KlAsyncOp op;
    KlAsyncToken tok;      /* this suspension, from kl_async_suspend */
    KlHttpResponse *res;
    KlHttpConn *conn;
    volatile int writes_after_edge, ended, completed, cancelled;
} IdStream;
static IdStream g_id;
static KlHttpServer id_srv;
/* Polled by the test thread: atomics (atomic_flags.h). The connection's write watch and state are
 * loop-owned, so the stats probe's loop hook samples them. */
static int g_id_edges, g_id_wb, g_id_watched, g_id_suspended;
static void id_sample_on_loop(KlHttpServer *srv, void *ud) {
    (void)srv; (void)ud;
    if (!g_id.conn) return;
    T_STORE(g_id_watched, g_id.conn->stream_write_watched);
    T_STORE(g_id_suspended, g_id.conn->state == KL_HTTP_CONN_SUSPENDED);
}

static void id_finish(void *ud) {
    (void)ud;
    if (g_id.cancelled) return;
    g_id.ended = 1;
    kl_http_response_end_stream(g_id.res);
    kl_async_complete(&id_srv, g_id.tok);
}
static void id_on_writable(void *ud) {
    (void)ud;
    T_INC(g_id_edges);                               /* and write nothing: idle from here */
    (void)kl_timer_add(kl_http_server_event_ctx(&id_srv), 1500, id_finish, NULL);
}
static void id_fill(void *ud) {
    (void)ud;
    static unsigned char chunk[SA_CHUNK];
    memset(chunk, 'i', sizeof chunk);
    for (int i = 0; i < 64; i++) {
        KlHttpStreamStatus st = kl_http_response_stream_try_write(g_id.res, chunk, sizeof chunk);
        if (st == KL_HTTP_STREAM_WOULD_BLOCK) { T_INC(g_id_wb); return; }
        if (st != KL_HTTP_STREAM_ACCEPTED) { kl_async_cancel(&id_srv, g_id.tok); return; }
        if (T_LOAD(g_id_edges)) g_id.writes_after_edge++;
    }
}
static void id_resume(KlAsyncOp *op, void *ud) { (void)op; (void)ud; g_id.completed = 1; }
static void id_cancel(KlAsyncOp *op, void *ud) { (void)op; (void)ud; g_id.cancelled = 1; }
static int g_id_no_callback;
static void handle_idle_after_edge(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    memset((void *)&g_id, 0, sizeof g_id);
    T_STORE(g_id_edges, 0);
    T_STORE(g_id_wb, 0);
    g_id.res = res;
    KlHttpConn *c = kl_http_request_conn(req);
    g_id.conn = c;
    shrink_sndbuf(c);
    KlHttpResponseWriteFn w;
    void *wc;
    if (kl_http_response_begin_stream(res, 200, &w, &wc) < 0) return;
    if (!g_id_no_callback) (void)kl_http_response_stream_on_writable(res, id_on_writable, NULL);
    else (void)kl_timer_add(kl_http_server_event_ctx(&id_srv), 1500, id_finish, NULL);
    g_id.op.on_resume = id_resume;
    g_id.op.on_cancel = id_cancel;
    if (kl_async_suspend(&id_srv, c, &g_id.op, &g_id.tok) < 0) return;
    (void)kl_timer_add(kl_http_server_event_ctx(&id_srv), 0, id_fill, NULL);
}

static void idle_case(int *utest_result, int no_callback) {
    g_id_no_callback = no_callback;
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4, .stream_capacity = SA_CAP };
    ASSERT_EQ(0, kl_http_server_init(&id_srv, &cfg));
    kl_http_server_route(&id_srv, "GET", "/idle", handle_idle_after_edge, NULL, NULL);
    g_id.conn = NULL;
    KlTestStatsProbe probe;
    ASSERT_EQ(0, kl_test_stats_probe_init(&probe, &id_srv));
    probe.on_loop = id_sample_on_loop;
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &id_srv);
    wait_for_bind(&id_srv);
    int fd = connect_rcvbuf(kl_http_server_bound_port(&id_srv), 8192);
    int ended = 0, watched_idle = -1, suspended_idle = 0, edges_at_start = 0;
    double cpu_ms = 0, wall_ms = 0;
    if (fd >= 0) {
        const char *rq = "GET /idle HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        kl_test_sleep_ms(200);                       /* not reading: the producer is refused */
        static char buf[64 * 1024];
        char tail[8] = {0};
        int measured = 0;
        uint64_t start = kl_monotonic_ms(), edge_seen = 0;
        while (kl_monotonic_ms() - start < 10000) {
            /* With no callback there is no edge: idle from the refusal on (the client reads it). */
            if ((T_LOAD(g_id_edges) || (no_callback && T_LOAD(g_id_wb))) && !edge_seen)
                edge_seen = kl_monotonic_ms();
            if (edge_seen && !measured && kl_monotonic_ms() - edge_seen >= 200) {
                /* Everything the producer wrote has been read; it now waits on nothing. */
                measured = 1;
                edges_at_start = T_LOAD(g_id_edges);
                KlHttpServerStats st;                /* samples the conn on the loop (white-box) */
                if (kl_test_stats_probe_get(&probe, &st) == 0) {
                    watched_idle = T_LOAD(g_id_watched);   /* no WRITE interest */
                    suspended_idle = T_LOAD(g_id_suspended);
                }
                double c0 = process_cpu_ms();
                uint64_t t0 = kl_monotonic_ms();
                kl_test_sleep_ms(800);               /* the idle window (the stream ends at 1.5 s) */
                cpu_ms = process_cpu_ms() - c0;
                wall_ms = (double)(kl_monotonic_ms() - t0);
            }
            if (kl_test_poll1(fd, 0, 50) <= 0) continue;
            kl_ssize_t n = kl_test_sockread(fd, buf, sizeof buf);
            if (n <= 0) break;
            size_t keep = (size_t)n < 5 ? (size_t)n : 5;
            memmove(tail, tail + keep, 5 - keep);
            memcpy(tail + 5 - keep, buf + n - keep, keep);
            if (memcmp(tail, "0\r\n\r\n", 5) == 0) { ended = 1; break; }
        }
        kl_test_closesock(fd);
    }
    kl_http_server_stop(&id_srv);
    kl_internal_plat_thread_join(&tid);
    kl_test_stats_probe_free(&probe);
    int edges = T_LOAD(g_id_edges), wb = T_LOAD(g_id_wb), writes_after = g_id.writes_after_edge;
    /* Read after the join: the stream's end is written before kl_async_complete runs on_resume, so
     * a client that has read the end may still be ahead of the server thread. */
    int completed = g_id.completed, cancelled = g_id.cancelled;
    kl_http_server_free(&id_srv);
    printf("  idle after edge: %d edges, %d would-blocks, write watch %d, suspended %d, "
           "%.0f ms CPU over %.0f ms idle\n", edges, wb, watched_idle, suspended_idle, cpu_ms, wall_ms);
    ASSERT_TRUE(fd >= 0);
    ASSERT_EQ(wb, 1);                                /* refused once ... */
    ASSERT_EQ(edges, no_callback ? 0 : 1);           /* ... so exactly one edge (none: no callback) */
    ASSERT_EQ(edges_at_start, no_callback ? 0 : 1);
    ASSERT_EQ(writes_after, 0);                      /* the producer wrote nothing after it */
    ASSERT_EQ(watched_idle, 0);                      /* no WRITE interest left */
    ASSERT_TRUE(suspended_idle);                     /* still suspended, just idle */
    ASSERT_LT(cpu_ms, wall_ms * 0.25);               /* no spin */
    ASSERT_TRUE(ended);
    ASSERT_TRUE(completed);
    ASSERT_FALSE(cancelled);
}

UTEST(completion_output, after_the_writable_edge_an_idle_producer_costs_nothing) { idle_case(utest_result, 0); }
/* The same refusal with no writable callback installed (a producer that paces itself on
 * kl_http_response_stream_pending from a timer): the armed edge has nobody to call, so it must not
 * hold a write watch on an always-writable socket. */
UTEST(completion_output, a_refused_producer_without_a_writable_callback_costs_nothing) { idle_case(utest_result, 1); }

/* ── A writable callback installed after the refusal, once the output has gone ───────────────────
 * The producer's first WOULD_BLOCK comes with no callback installed. It waits (polling pending from a
 * timer, test side only) until everything it wrote has gone, then installs the callback. The refusal
 * is remembered, so the loop must deliver one deferred edge, promptly (well inside the server's 1 s
 * poll timeout), with nothing in flight and no further client I/O. Completion loops lost it (only a
 * send completion fired the edge, and none was left); readiness keeps it through the write watch.
 * Variants: the callback replaced before the edge (only the new one fires), the op cancelled or
 * completed before the edge (no edge at all), a producer that is refused with no callback again and
 * again (each later edge also comes from the deferred path), TLS, and a callback that re-arms its
 * edge with nothing in flight (the loop must not spin). Never from inside the install call. */
enum { LA_LATE, LA_REPLACE, LA_CANCEL, LA_COMPLETE, LA_REARM, LA_SPIN };
#define LA_CHUNK        (16u * 1024u)
#define LA_RAW_CAP      (16u * 1024u * 1024u)
#define LA_LATE_CYCLES  3        /* REARM: refusals with no callback, each resolved by a late install */
#define LA_PROMPT_MS    500      /* half the server loop's 1 s poll timeout */
typedef struct {
    KlAsyncOp op;
    KlAsyncToken tok;      /* this suspension, from kl_async_suspend */
    KlHttpResponse *res;
    int mode;
    size_t sent, total;
    int would_blocks, a_fires, b_fires, fires_in_install, fires_after_end, failed, ended;
    int fn_installed, in_install, late_installs, late_waiting, late_fires, spin_fires, spin_stop;
    uint64_t install_ms, max_late_delay_ms;
    int cancelled, completed;    /* the client thread reads these while the loop runs: kl_atomic */
} LaStream;
static LaStream g_la;
static int g_la_mode;
static KlHttpServer la_srv;

static KlEventCtx *la_ctx(void) { return kl_http_server_event_ctx(&la_srv); }
static void la_pump(void);
static void la_fn_a(void *ud) {
    (void)ud;
    g_la.a_fires++;
    if (g_la.in_install) g_la.fires_in_install++;
}
static void la_spin_stop(void *ud) { (void)ud; g_la.spin_stop = 1; }
static void la_fn_b(void *ud) {
    (void)ud;
    g_la.b_fires++;
    if (g_la.in_install) g_la.fires_in_install++;
    if (g_la.ended || kl_atomic_load_int(&g_la.cancelled)) { g_la.fires_after_end++; return; }
    if (g_la.late_waiting) {                      /* the deferred edge of a late install */
        g_la.late_waiting = 0;
        g_la.late_fires++;
        uint64_t d = kl_monotonic_ms() - g_la.install_ms;
        if (d > g_la.max_late_delay_ms) g_la.max_late_delay_ms = d;
    }
    if (g_la.mode == LA_SPIN && !g_la.spin_stop) {
        /* White-box: re-arm with nothing pending or in flight, a state the API cannot reach (a refusal
         * needs pending bytes, and those are always posted). The loop must still not spin on it. */
        if (++g_la.spin_fires == 1) (void)kl_timer_add(la_ctx(), 300, la_spin_stop, NULL);
        g_la.res->stream_writable_armed = 1;
        return;
    }
    if (g_la.mode == LA_REARM && g_la.late_installs < LA_LATE_CYCLES) {
        (void)kl_http_response_stream_on_writable(g_la.res, NULL, NULL);  /* refused next with none */
        g_la.fn_installed = 0;
    }
    la_pump();
}
static void la_resume(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    kl_atomic_store_int(&g_la.completed, 1);
}
static void la_cancel(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    kl_atomic_store_int(&g_la.cancelled, kl_atomic_load_int(&g_la.cancelled) + 1);
}
static void la_finish(void) {
    g_la.ended = 1;
    kl_http_response_end_stream(g_la.res);
    kl_async_complete(&la_srv, g_la.tok);
}
/* T1: install the callback (in REPLACE, the one to be replaced). */
static void la_install(void *ud) {
    (void)ud;
    if (g_la.ended || kl_atomic_load_int(&g_la.cancelled)) return;
    g_la.in_install = 1;
    int first = g_la.late_installs == 0;
    (void)kl_http_response_stream_on_writable(g_la.res,
                                              g_la.mode == LA_REPLACE && first ? la_fn_a : la_fn_b,
                                              NULL);
    g_la.in_install = 0;
    g_la.fn_installed = 1;
    g_la.late_installs++;
    g_la.install_ms = kl_monotonic_ms();
}
/* T2: a separate callback after T1 and before the deferred edge: replace, cancel or complete. */
static void la_act(void *ud) {
    (void)ud;
    if (g_la.ended || kl_atomic_load_int(&g_la.cancelled)) return;
    if (g_la.mode == LA_REPLACE)
        (void)kl_http_response_stream_on_writable(g_la.res, la_fn_b, NULL);
    else if (g_la.mode == LA_CANCEL)
        kl_async_cancel(&la_srv, g_la.tok);
    else if (g_la.mode == LA_COMPLETE)
        la_finish();
}
static void la_poll(void *ud) {
    (void)ud;
    if (g_la.ended || kl_atomic_load_int(&g_la.cancelled)) return;
    if (kl_http_response_stream_pending(g_la.res) > 0) {       /* not drained yet: look again */
        (void)kl_timer_add(la_ctx(), 5, la_poll, NULL);
        return;
    }
    /* Drained. T1 and T2 are added from inside a timer callback, so both wait for the NEXT
     * kl_timer_fire (timer.c: a timer added while timers fire waits for the next call) and fire there
     * together, T1 first (deadline order, then id). On a completion loop that call runs after the
     * tick's edge pass and before the next tick's; on readiness the edge needs the next wait's
     * writable report. Either way T2 runs after the install and before the deferred edge could. */
    (void)kl_timer_add(la_ctx(), 0, la_install, NULL);
    if (g_la.late_installs == 0 &&
        (g_la.mode == LA_REPLACE || g_la.mode == LA_CANCEL || g_la.mode == LA_COMPLETE))
        (void)kl_timer_add(la_ctx(), 0, la_act, NULL);
}
static void la_pump(void) {
    static unsigned char chunk[LA_CHUNK];
    while (g_la.sent < g_la.total) {
        size_t n = g_la.total - g_la.sent < LA_CHUNK ? g_la.total - g_la.sent : LA_CHUNK;
        for (size_t i = 0; i < n; i++) chunk[i] = sa_byte(g_la.sent + i);
        KlHttpStreamStatus st = kl_http_response_stream_try_write(g_la.res, chunk, n);
        if (st == KL_HTTP_STREAM_WOULD_BLOCK) {
            g_la.would_blocks++;
            if (!g_la.fn_installed) {
                /* Refused with no callback: the first time, decide the rest of the stream (one chunk,
                 * or enough to be refused again and again); then install once the output has gone. */
                if (g_la.late_installs == 0)
                    g_la.total = g_la.sent + (g_la.mode == LA_REARM ? 2u * 1024u * 1024u : LA_CHUNK);
                g_la.late_waiting = 1;
                (void)kl_timer_add(la_ctx(), 5, la_poll, NULL);
            }
            return;
        }
        if (st != KL_HTTP_STREAM_ACCEPTED) {
            g_la.failed = (int)st;
            kl_async_cancel(&la_srv, g_la.tok);
            return;
        }
        g_la.sent += n;
    }
    la_finish();
}
static void la_start(void *ud) { (void)ud; la_pump(); }
static void handle_la(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    memset(&g_la, 0, sizeof g_la);
    g_la.mode = g_la_mode;
    g_la.res = res;
    g_la.total = LA_RAW_CAP / 2;                    /* until the first refusal decides the rest */
    KlHttpConn *c = kl_http_request_conn(req);
    shrink_sndbuf(c);
    KlHttpResponseWriteFn w;
    void *wc;
    if (kl_http_response_begin_stream(res, 200, &w, &wc) < 0) return;
    g_la.op.on_resume = la_resume;
    g_la.op.on_cancel = la_cancel;
    if (kl_async_suspend(&la_srv, c, &g_la.op, &g_la.tok) < 0) return;
    (void)kl_timer_add(la_ctx(), 0, la_start, NULL);
}

static void late_install_case(int *utest_result, int mode, int tls) {
    g_la_mode = mode;
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4, .stream_capacity = SA_CAP,
                               .tls = tls ? &tls_cfg : NULL };
    ASSERT_EQ(0, kl_http_server_init(&la_srv, &cfg));
    if (mode == LA_SPIN && !(kl_internal_event_caps(&la_srv.ev.loop) & KL_EVENT_CAP_COMPLETION)) {
        kl_http_server_free(&la_srv);
        /* Readiness watches the socket for an armed edge: a writable socket reports at every wait, so
         * this unreachable state is level-triggered there by design. */
        UTEST_SKIP("The edge pass and its spin guard exist only on completion loops");
    }
    kl_http_server_route(&la_srv, "GET", "/la", handle_la, NULL, NULL);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &la_srv);
    wait_for_bind(&la_srv);
    char *raw = malloc(LA_RAW_CAP);
    unsigned char *body = malloc(LA_RAW_CAP);
    ASSERT_TRUE(raw && body);
    size_t raw_len = 0;
    int fd = connect_rcvbuf(kl_http_server_bound_port(&la_srv), 8192);
    if (fd >= 0) {
        const char *rq = "GET /la HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        kl_test_sleep_ms(300);                       /* not reading: the producer is refused */
        /* Then read, paced, until the end, the close, or 5 s with nothing (a lost edge). */
        while (raw_len < LA_RAW_CAP) {
            if (kl_test_poll1(fd, 0, 5000) <= 0) break;
            size_t room = LA_RAW_CAP - raw_len < 16384 ? LA_RAW_CAP - raw_len : 16384;
            kl_ssize_t n = kl_test_sockread(fd, raw + raw_len, room);
            if (n <= 0) break;
            raw_len += (size_t)n;
            if (raw_len >= 5 && memcmp(raw + raw_len - 5, "0\r\n\r\n", 5) == 0) break;
            kl_test_sleep_ms(1);
        }
        kl_test_closesock(fd);
        for (int i = 0; i < 300 && mode == LA_CANCEL && !kl_atomic_load_int(&g_la.cancelled); i++)
            kl_test_sleep_ms(10);
        kl_test_sleep_ms(100);                       /* any late edge would fire meanwhile */
    }
    kl_http_server_stop(&la_srv);
    kl_internal_plat_thread_join(&tid);                       /* everything below reads after the join */
    kl_http_server_free(&la_srv);
    int ended = 0;
    long got = raw_len ? sa_dechunk(raw, raw_len, body, LA_RAW_CAP, &ended) : -1;
    size_t mismatch = (size_t)-1;
    for (long i = 0; got > 0 && i < got; i++)
        if (body[i] != sa_byte((size_t)i)) { mismatch = (size_t)i; break; }
    const int cancelled = kl_atomic_load_int(&g_la.cancelled);
    const int completed = kl_atomic_load_int(&g_la.completed);
    printf("  late install (mode %d%s): %ld of %zu payload bytes, ended %d, %d would-blocks, "
           "%d late installs, %d late edges (max %llu ms), A %d, B %d, spin %d, in-install %d, "
           "after-end %d, cancelled %d, completed %d, failed %d\n", mode, tls ? ", tls" : "", got,
           g_la.sent, ended, g_la.would_blocks, g_la.late_installs, g_la.late_fires,
           (unsigned long long)g_la.max_late_delay_ms, g_la.a_fires, g_la.b_fires, g_la.spin_fires,
           g_la.fires_in_install, g_la.fires_after_end, cancelled, completed, g_la.failed);
    free(raw);
    free(body);
    ASSERT_TRUE(fd >= 0);
    ASSERT_GE(g_la.would_blocks, 1);                 /* refused before any callback was there */
    ASSERT_GE(g_la.late_installs, 1);
    ASSERT_EQ(g_la.fires_in_install, 0);             /* never from inside the install */
    ASSERT_EQ(g_la.a_fires, 0);                      /* a replaced callback never fires */
    ASSERT_EQ(g_la.fires_after_end, 0);
    ASSERT_EQ(g_la.failed, 0);
    if (mode == LA_CANCEL) {
        ASSERT_EQ(cancelled, 1);
        ASSERT_EQ(g_la.b_fires, 0);                  /* cancelled before the deferred edge: none */
        ASSERT_FALSE(completed);
        return;
    }
    ASSERT_EQ(cancelled, 0);
    ASSERT_TRUE(completed);
    ASSERT_EQ(got, (long)g_la.sent);                 /* every byte written ... */
    ASSERT_EQ(mismatch, (size_t)-1);                 /* ... in order, exact */
    ASSERT_TRUE(ended);
    if (mode == LA_COMPLETE) {
        ASSERT_EQ(g_la.b_fires, 0);                  /* completed before the deferred edge: none */
        return;
    }
    ASSERT_EQ(g_la.sent, g_la.total);
    ASSERT_LT(g_la.max_late_delay_ms, (uint64_t)LA_PROMPT_MS);   /* prompt: no full wait first */
    if (mode == LA_SPIN) {
        ASSERT_EQ(g_la.late_fires, 1);
        ASSERT_LE(g_la.spin_fires, 10);              /* a handful of ticks, not a spinning loop */
        return;
    }
    if (mode == LA_REARM) {
        ASSERT_EQ(g_la.late_installs, LA_LATE_CYCLES);   /* refused with no callback each time ... */
        ASSERT_EQ(g_la.late_fires, LA_LATE_CYCLES);      /* ... and each got its deferred edge */
    } else {
        ASSERT_EQ(g_la.would_blocks, 1);
        ASSERT_EQ(g_la.late_fires, 1);
    }
    ASSERT_EQ(g_la.b_fires, g_la.would_blocks);      /* each refusal got exactly one edge */
}

UTEST(completion_output, a_writable_callback_installed_after_the_output_went_gets_its_edge) {
    late_install_case(utest_result, LA_LATE, 0);
}
UTEST(completion_output, a_tls_writable_callback_installed_after_the_output_went_gets_its_edge) {
    late_install_case(utest_result, LA_LATE, 1);
}
UTEST(completion_output, a_writable_callback_replaced_before_its_late_edge_fires_only_the_new_one) {
    late_install_case(utest_result, LA_REPLACE, 0);
}
UTEST(completion_output, a_late_writable_callback_whose_op_is_cancelled_never_fires) {
    late_install_case(utest_result, LA_CANCEL, 0);
}
UTEST(completion_output, a_late_writable_callback_whose_op_completes_never_fires) {
    late_install_case(utest_result, LA_COMPLETE, 0);
}
UTEST(completion_output, a_producer_refused_with_no_callback_again_gets_each_late_edge) {
    late_install_case(utest_result, LA_REARM, 0);
}
UTEST(completion_output, a_tls_producer_refused_with_no_callback_again_gets_each_late_edge) {
    late_install_case(utest_result, LA_REARM, 1);
}
UTEST(completion_output, a_late_edge_rearmed_with_nothing_in_flight_does_not_spin_the_loop) {
    late_install_case(utest_result, LA_SPIN, 0);
}

/* ── A handler that sends its own buffered response ──────────────────────────────────────────────
 * A response has exactly one output driver. On a completion loop the server's completion machinery
 * owns the transmission of a pooled connection's response: once the handler returns it builds the
 * response's bytes and posts them itself. A handler that also called kl_http_response_send() put the
 * response on the wire twice (the direct write, then the driver's post, which ignores send_offset):
 * the whole response arrived twice. The direct send is refused there and writes nothing, so the
 * driver's copy is the only one. On a readiness loop the call is the established direct flush and the
 * driver resumes from send_offset, so it stays legitimate. Either way the client gets exactly one
 * response per request, and the next one starts on the next byte. */
static KlHttpServer dsend_srv;
static int g_dsend_rc[2];
static int g_dsend_calls;

static void handle_direct_send(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    int i = g_dsend_calls < 2 ? g_dsend_calls : 1;
    g_dsend_calls++;
    kl_http_response_status(res, 200);
    (void)kl_http_response_header(res, "Content-Type", "text/plain");
    kl_http_response_body_borrow(res, i == 0 ? "first-body" : "second-body!", i == 0 ? 10 : 12);
    g_dsend_rc[i] = kl_http_response_send(res);
}

/* Read one response: its head and then exactly Content-Length body bytes (or stop at 2 s). Returns
 * the bytes read; *body points at the body inside buf. Bytes past the response stay unread. */
static size_t dsend_read_one(int fd, char *buf, size_t cap, const char **body, size_t *body_len) {
    size_t got = 0;
    *body = NULL;
    *body_len = 0;
    while (got < cap - 1) {
        size_t want = 1;                                   /* the head, a byte at a time */
        char *eoh = NULL;
        buf[got] = '\0';
        if ((eoh = strstr(buf, "\r\n\r\n")) != NULL) {
            const char *cl = strstr(buf, "Content-Length: ");
            size_t clen = cl ? (size_t)strtoul(cl + 16, NULL, 10) : 0;
            size_t head = (size_t)(eoh + 4 - buf);
            if (got >= head + clen) { *body = buf + head; *body_len = clen; break; }
            want = head + clen - got;
        }
        if (kl_test_poll1(fd, 0, 2000) <= 0) break;
        kl_ssize_t n = kl_test_sockread(fd, buf + got, want < cap - 1 - got ? want : cap - 1 - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    buf[got] = '\0';
    return got;
}

/* Bytes that arrive within `ms` when nothing more is owed. */
static size_t dsend_extra(int fd, int ms) {
    char junk[1024];
    size_t total = 0;
    while (kl_test_poll1(fd, 0, ms) > 0) {
        kl_ssize_t n = kl_test_sockread(fd, junk, sizeof junk);
        if (n <= 0) break;
        total += (size_t)n;
    }
    return total;
}

static void direct_send_case(int *utest_result, int use_tls) {
    KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4 };
    if (use_tls) cfg.tls = &tls_cfg;
    g_dsend_calls = 0;
    g_dsend_rc[0] = g_dsend_rc[1] = 99;
    ASSERT_EQ(0, kl_http_server_init(&dsend_srv, &cfg));
    kl_http_server_route(&dsend_srv, "GET", "/direct", handle_direct_send, NULL, NULL);
    const int completion =
        (kl_internal_event_caps(&kl_http_server_event_ctx(&dsend_srv)->loop) & KL_EVENT_CAP_COMPLETION) != 0;
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, server_thread_fn, &dsend_srv);
    wait_for_bind(&dsend_srv);

    char r1[1024], r2[1024];
    const char *b1 = NULL, *b2 = NULL;
    size_t b1_len = 0, b2_len = 0, extra1 = 0, extra2 = 0;
    r1[0] = r2[0] = '\0';
    int fd = connect_rcvbuf(kl_http_server_bound_port(&dsend_srv), 0);
    if (fd >= 0) {
        const char *rq = "GET /direct HTTP/1.1\r\nHost: x\r\n\r\n";      /* keep-alive */
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        (void)dsend_read_one(fd, r1, sizeof r1, &b1, &b1_len);
        extra1 = dsend_extra(fd, 300);                    /* was (completion): the response again */
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        (void)dsend_read_one(fd, r2, sizeof r2, &b2, &b2_len);
        extra2 = dsend_extra(fd, 300);
        kl_test_closesock(fd);
    }
    kl_http_server_stop(&dsend_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&dsend_srv);

    printf("  direct send (%s): rc %d/%d, extra bytes %zu/%zu\n", completion ? "completion" : "readiness",
           g_dsend_rc[0], g_dsend_rc[1], extra1, extra2);
    ASSERT_EQ(0, strncmp(r1, "HTTP/1.1 200 OK\r\n", 17));
    ASSERT_TRUE(strstr(r1 + 1, "HTTP/1.1") == NULL);     /* one status line, not a head inside it */
    ASSERT_TRUE(b1 != NULL);
    ASSERT_EQ((size_t)10, b1_len);
    ASSERT_EQ(0, memcmp(b1, "first-body", 10));
    ASSERT_EQ((size_t)0, extra1);
    ASSERT_EQ(0, strncmp(r2, "HTTP/1.1 200 OK\r\n", 17)); /* the next response, on the next byte */
    ASSERT_TRUE(strstr(r2 + 1, "HTTP/1.1") == NULL);
    ASSERT_TRUE(b2 != NULL);
    ASSERT_EQ((size_t)12, b2_len);
    ASSERT_EQ(0, memcmp(b2, "second-body!", 12));
    ASSERT_EQ((size_t)0, extra2);
    ASSERT_EQ(2, g_dsend_calls);
    if (completion) {                                      /* the driver owns it: refused */
        ASSERT_EQ(-1, g_dsend_rc[0]);
        ASSERT_EQ(-1, g_dsend_rc[1]);
    } else {                                               /* a direct flush (TLS: partial) */
        ASSERT_TRUE(g_dsend_rc[0] >= 0);
        ASSERT_TRUE(g_dsend_rc[1] >= 0);
    }
}

UTEST(completion_output, a_handler_that_sends_its_own_response_puts_it_on_the_wire_once) {
    direct_send_case(utest_result, 0);
}
UTEST(completion_output, a_tls_handler_that_sends_its_own_response_puts_it_on_the_wire_once) {
    direct_send_case(utest_result, 1);
}

UTEST_MAIN();
