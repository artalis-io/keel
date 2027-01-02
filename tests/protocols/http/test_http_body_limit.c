/* test_http_body_limit.c: KlHttpServerConfig.max_body_size bounds every HTTP/1.1 route.
 *
 * The server's body limit applies to routes with a body reader (buffered, streaming,
 * streaming-async, custom) exactly as to routes without one:
 *   - a Content-Length over it is answered 413 before the reader exists (no factory call, no
 *     100 Continue), after the pre-body middleware;
 *   - a chunked body is counted as it is decoded and refused 413 at the chunk that would cross it,
 *     and the reader never receives a byte beyond it (whether the chunks came with the head or in
 *     later reads);
 *   - a body of exactly the limit is accepted;
 *   - a reader's tighter limit still refuses first;
 *   - a raised limit admits a body over the 1 MB default, and 0 selects that default.
 *
 * Real server on loopback; the suite is enrolled on the readiness and completion lanes, so the
 * same observable result is asserted on every event backend. The reader's counters are written on
 * the server thread and read only after the server thread is joined.
 */
#include "utest.h"
#include <keel/keel.h>
#include "net_compat.h"
#include "platform_thread.h"   /* Keel PAL threads: portable to MSVC */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BL_LIMIT 1000u   /* the server limit most cases run with */

static KlHttpServer bl_server;
static KlPlatThread bl_tid;
static int bl_port;
static int bl_live;

/* What the counting reader saw, across every reader the server made. */
static int    g_factory_calls;
static size_t g_received;        /* bytes delivered to on_data, all readers */
static size_t g_max_reader_len;  /* the most any single reader held */
static int    g_errors;
static int    g_completes;
static int    g_mw_calls;
static int    g_handler_calls;

typedef struct {
    KlHttpBodyReader base;
    KlAllocator *alloc;
    size_t len;
    size_t own_limit;            /* 0: none */
    const KlHttpRequest *req;    /* streaming-async: the request to answer from on_error */
    KlHttpResponse *res;
    int answer_on_error;
} BlReader;

static int bl_on_data(KlHttpBodyReader *self, const char *data, size_t len) {
    BlReader *r = (BlReader *)self;
    (void)data;
    if (r->own_limit && len > r->own_limit - r->len) return -1;
    r->len += len;
    g_received += len;
    if (r->len > g_max_reader_len) g_max_reader_len = r->len;
    return 0;
}
static void bl_on_complete(KlHttpBodyReader *self) { (void)self; g_completes++; }
static void bl_on_error(KlHttpBodyReader *self) {
    BlReader *r = (BlReader *)self;
    g_errors++;
    if (r->answer_on_error && r->req) {
        /* A streaming-async handler's own answer to the failed body: it stands. */
        kl_http_response_error(r->res, 422, "own answer");
        (void)kl_http_request_send_response(r->req);
    }
}
static void bl_destroy(KlHttpBodyReader *self) {
    BlReader *r = (BlReader *)self;
    kl_free(r->alloc, r, sizeof(*r));
}

/* user_data: the reader's own limit, by value (0 = none). */
static KlHttpBodyReader *bl_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    (void)req;
    g_factory_calls++;
    BlReader *r = kl_malloc(alloc, sizeof(*r));
    if (!r) return NULL;
    memset(r, 0, sizeof(*r));
    r->base.on_data = bl_on_data;
    r->base.on_complete = bl_on_complete;
    r->base.on_error = bl_on_error;
    r->base.destroy = bl_destroy;
    r->alloc = alloc;
    r->own_limit = (size_t)ud;
    return &r->base;
}

/* Plain route: answers with the body length its reader holds. */
static void bl_handler(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    g_handler_calls++;
    const BlReader *r = (const BlReader *)req->body_reader;
    char out[64];
    int n = snprintf(out, sizeof out, "n=%zu", r ? r->len : (size_t)0);
    kl_http_response_status(res, 200);
    kl_http_response_body_copy(res, out, (size_t)n);
}

/* Built-in buffer reader route: answers with the length it holds. */
static void bl_buf_handler(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    g_handler_calls++;
    const KlHttpBufReader *br = (const KlHttpBufReader *)req->body_reader;
    char out[64];
    int n = snprintf(out, sizeof out, "n=%zu", br ? br->len : (size_t)0);
    kl_http_response_status(res, 200);
    kl_http_response_body_copy(res, out, (size_t)n);
}

/* Streaming route: parks on the body; answers once it is complete. */
static void bl_stream_handler(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    g_handler_calls++;
    if (req->body_reader && g_completes == 0) {
        (void)kl_http_request_await_body(req);
        return;
    }
    kl_http_response_status(res, 200);
    kl_http_response_body_copy(res, "done", 4);
}

/* Streaming-async route: parks on the body; its reader answers a failed body itself (422). */
static void bl_async_handler(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud; (void)res;
    g_handler_calls++;
    BlReader *r = (BlReader *)req->body_reader;
    if (r) { r->req = req; r->res = res; r->answer_on_error = 1; }
    (void)kl_http_request_await_body(req);
}

/* Streaming-async route whose reader leaves the failed body to the server (its 413). */
static void bl_async_plain_handler(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud; (void)res;
    g_handler_calls++;
    (void)kl_http_request_await_body(req);
}

static int bl_count_mw(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)res; (void)ud;
    g_mw_calls++;
    return 0;
}

static void bl_thread(void *a) { (void)a; kl_http_server_run(&bl_server); }

static void bl_stop(void) {
    if (!bl_live) return;
    kl_http_server_stop(&bl_server);
    kl_internal_plat_thread_join(&bl_tid);
    bl_live = 0;
    kl_http_server_free(&bl_server);
}

static int bl_start(size_t max_body_size) {
    bl_stop();   /* a failed assertion returns from the test body before its own stop */
    g_factory_calls = 0; g_received = 0; g_max_reader_len = 0;
    g_errors = 0; g_completes = 0; g_mw_calls = 0; g_handler_calls = 0;
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_body_size = max_body_size };
    if (kl_http_server_init(&bl_server, &cfg) != 0) return -1;
    kl_http_server_route(&bl_server, "POST", "/count", bl_handler, NULL, bl_factory);
    kl_http_server_route(&bl_server, "POST", "/tight", bl_handler, (void *)(size_t)100, bl_factory);
    kl_http_server_route(&bl_server, "POST", "/buf", bl_buf_handler, NULL, kl_http_body_reader_buffer);
    kl_http_server_route(&bl_server, "POST", "/none", bl_handler, NULL, NULL);
    kl_http_server_route_streaming(&bl_server, "POST", "/stream", bl_stream_handler, NULL, bl_factory);
    kl_http_server_route_streaming_async(&bl_server, "POST", "/async", bl_async_handler, NULL,
                                         bl_factory);
    kl_http_server_route_streaming_async(&bl_server, "POST", "/async-plain", bl_async_plain_handler,
                                         NULL, bl_factory);
    kl_http_server_use(&bl_server, "POST", "/count", bl_count_mw, NULL);
    if (kl_internal_plat_thread_create(&bl_tid, bl_thread, NULL) != 0) return -1;
    bl_live = 1;
    for (int i = 0; i < 400 && kl_http_server_bound_port(&bl_server) == 0; i++) kl_test_sleep_ms(5);
    bl_port = kl_http_server_bound_port(&bl_server);
    return bl_port > 0 ? 0 : -1;
}

static int bl_connect(void) {
    int fd = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)bl_port);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0) { kl_test_closesock(fd); return -1; }
    kl_test_set_rcvtimeo(fd, 5000);   /* a regression fails rather than hangs */
    return fd;
}

static int bl_write_all(int fd, const char *p, size_t n) {
    while (n > 0) {
        long w = kl_test_sockwrite(fd, p, n);
        if (w <= 0) return -1;
        p += w; n -= (size_t)w;
    }
    return 0;
}

/* Read until the peer ends the connection or the receive timeout fires. */
static long bl_read_all(int fd, char *buf, size_t cap) {
    long total = 0;
    for (;;) {
        long n = kl_test_sockread(fd, buf + total, cap - (size_t)total - 1);
        if (n <= 0) break;
        total += n;
        if ((size_t)total >= cap - 1) break;
    }
    buf[total] = '\0';
    return total;
}

/* Send `head`, then `body` (in one write with the head when `with_head`, else after a pause, so
 * it reaches the server in a later read), and read the answer. */
static void bl_exchange(const char *head, const char *body, size_t body_len, int with_head,
                        char *out, size_t cap) {
    out[0] = '\0';
    int fd = bl_connect();
    if (fd < 0) return;
    if (with_head) {
        size_t hl = strlen(head);
        char *all = malloc(hl + body_len);
        if (all) {
            memcpy(all, head, hl);
            if (body_len) memcpy(all + hl, body, body_len);
            (void)bl_write_all(fd, all, hl + body_len);
            free(all);
        }
    } else {
        (void)bl_write_all(fd, head, strlen(head));
        kl_test_sleep_ms(50);
        if (body_len) (void)bl_write_all(fd, body, body_len);
    }
    (void)bl_read_all(fd, out, cap);
    kl_test_closesock(fd);
}

/* A chunked body of chunks of `chunk` bytes each, `n` of them, then the terminal chunk. */
static size_t bl_chunked(char *dst, size_t chunk, int n) {
    size_t o = 0;
    for (int i = 0; i < n; i++) {
        char line[2 * sizeof(size_t) + 3];
        int written = snprintf(line, sizeof line, "%zx\r\n", chunk);
        if (written < 0 || (size_t)written >= sizeof line) return 0;
        memcpy(dst + o, line, (size_t)written);
        o += (size_t)written;
        memset(dst + o, 'c', chunk);
        o += chunk;
        memcpy(dst + o, "\r\n", 2); o += 2;
    }
    memcpy(dst + o, "0\r\n\r\n", 5);
    return o + 5;
}

static int bl_status(const char *resp, int code) {
    char want[32];
    snprintf(want, sizeof want, "HTTP/1.1 %d", code);
    return strncmp(resp, want, strlen(want)) == 0;
}

/* ── Content-Length ─────────────────────────────────────────────────────────── */

/* A reader route with a Content-Length over the limit: 413 before the reader exists (the
 * pre-body middleware has run; the factory, the handler and a 100 Continue have not). */
UTEST(body_limit, reader_content_length_over_limit_413_before_reader) {
    ASSERT_EQ(0, bl_start(BL_LIMIT));
    char resp[2048];
    const char *head = "POST /count HTTP/1.1\r\nHost: x\r\nContent-Length: 1001\r\n"
                       "Expect: 100-continue\r\nConnection: close\r\n\r\n";
    bl_exchange(head, NULL, 0, 1, resp, sizeof resp);
    bl_stop();
    EXPECT_TRUE(bl_status(resp, 413));           /* first: no 100 Continue ahead of it */
    EXPECT_EQ(g_mw_calls, 1);
    EXPECT_EQ(g_factory_calls, 0);
    EXPECT_EQ(g_handler_calls, 0);
    EXPECT_EQ(g_received, (size_t)0);
}

/* The same on the built-in buffer reader, a streaming route and a streaming-async route (whose
 * handler would run before any body byte): none is reached. */
UTEST(body_limit, every_reader_kind_content_length_over_limit_413) {
    const char *paths[] = { "/buf", "/stream", "/async", "/async-plain", "/none" };
    for (size_t i = 0; i < sizeof paths / sizeof paths[0]; i++) {
        ASSERT_EQ(0, bl_start(BL_LIMIT));
        char head[256], resp[2048];
        snprintf(head, sizeof head, "POST %s HTTP/1.1\r\nHost: x\r\nContent-Length: 5000\r\n"
                                    "Connection: close\r\n\r\n", paths[i]);
        char body[512];
        memset(body, 'b', sizeof body);
        bl_exchange(head, body, sizeof body, 1, resp, sizeof resp);
        bl_stop();
        EXPECT_TRUE(bl_status(resp, 413));
        EXPECT_EQ(g_factory_calls, 0);
        EXPECT_EQ(g_handler_calls, 0);
    }
}

/* Exactly the limit is accepted, and the reader gets every byte. */
UTEST(body_limit, reader_content_length_at_limit_accepted) {
    ASSERT_EQ(0, bl_start(BL_LIMIT));
    char body[BL_LIMIT];
    memset(body, 'a', sizeof body);
    char resp[2048];
    bl_exchange("POST /count HTTP/1.1\r\nHost: x\r\nContent-Length: 1000\r\nConnection: close\r\n\r\n",
                body, sizeof body, 0, resp, sizeof resp);
    bl_stop();
    EXPECT_TRUE(bl_status(resp, 200));
    EXPECT_TRUE(strstr(resp, "n=1000") != NULL);
    EXPECT_EQ(g_received, (size_t)BL_LIMIT);
}

/* ── Chunked ────────────────────────────────────────────────────────────────── */

/* A chunked body that crosses the limit: 413, and the reader received nothing beyond the limit
 * (the two whole chunks before the crossing one, 800 bytes). Both with the chunks read along with
 * the head and in a later read. */
UTEST(body_limit, reader_chunked_crossing_413_no_byte_beyond) {
    static char body[4096];
    size_t blen = bl_chunked(body, 400, 3);       /* 1200 > 1000 at the third chunk */
    for (int with_head = 0; with_head <= 1; with_head++) {
        ASSERT_EQ(0, bl_start(BL_LIMIT));
        char resp[2048];
        bl_exchange("POST /count HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n"
                    "Connection: close\r\n\r\n", body, blen, with_head, resp, sizeof resp);
        bl_stop();
        EXPECT_TRUE(bl_status(resp, 413));
        EXPECT_EQ(g_factory_calls, 1);
        EXPECT_EQ(g_received, (size_t)800);
        EXPECT_TRUE(g_max_reader_len <= BL_LIMIT);
        EXPECT_EQ(g_errors, 1);
        EXPECT_EQ(g_completes, 0);
        EXPECT_EQ(g_handler_calls, 0);
    }
}

/* A chunked body of exactly the limit is accepted. */
UTEST(body_limit, reader_chunked_at_limit_accepted) {
    static char body[4096];
    size_t blen = bl_chunked(body, 500, 2);
    ASSERT_EQ(0, bl_start(BL_LIMIT));
    char resp[2048];
    bl_exchange("POST /count HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n"
                "Connection: close\r\n\r\n", body, blen, 0, resp, sizeof resp);
    bl_stop();
    EXPECT_TRUE(bl_status(resp, 200));
    EXPECT_TRUE(strstr(resp, "n=1000") != NULL);
    EXPECT_EQ(g_errors, 0);
}

/* Streaming routes: the crossing chunk fails the body with on_error, as any refused body does.
 * Where nothing chose an answer the server's 413 goes out; a streaming-async handler that answers
 * from on_error keeps its own answer (not clobbered with 413). Either way no byte past the limit
 * reached the reader. */
UTEST(body_limit, streaming_routes_chunked_crossing) {
    static char body[4096];
    size_t blen = bl_chunked(body, 400, 3);
    struct { const char *path; int status; } cases[] = {
        { "/stream", 413 }, { "/async-plain", 413 }, { "/async", 422 },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        for (int with_head = 0; with_head <= 1; with_head++) {
            ASSERT_EQ(0, bl_start(BL_LIMIT));
            char head[256], resp[2048];
            snprintf(head, sizeof head, "POST %s HTTP/1.1\r\nHost: x\r\n"
                     "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n", cases[i].path);
            bl_exchange(head, body, blen, with_head, resp, sizeof resp);
            bl_stop();
            EXPECT_TRUE(bl_status(resp, cases[i].status));
            EXPECT_EQ(g_received, (size_t)800);
            EXPECT_EQ(g_errors, 1);
            EXPECT_EQ(g_completes, 0);
        }
    }
}

/* ── Reader limits and the configured value ─────────────────────────────────── */

/* A reader's own, tighter limit refuses first: 413 for a body well under the server's. */
UTEST(body_limit, tighter_reader_limit_wins) {
    ASSERT_EQ(0, bl_start(BL_LIMIT));
    char body[500];
    memset(body, 't', sizeof body);
    char resp[2048];
    bl_exchange("POST /tight HTTP/1.1\r\nHost: x\r\nContent-Length: 500\r\nConnection: close\r\n\r\n",
                body, sizeof body, 0, resp, sizeof resp);
    bl_stop();
    EXPECT_TRUE(bl_status(resp, 413));
    EXPECT_EQ(g_factory_calls, 1);                /* the reader refused, not the server */
    EXPECT_TRUE(g_received <= 100);
    EXPECT_EQ(g_errors, 1);
}

/* 2 MiB on a reader route: refused under the default (max_body_size 0 selects 1 MB), admitted
 * once the limit is raised. 1 MB exactly passes under the default. */
UTEST(body_limit, default_and_raised_limit) {
    const size_t big = 2u << 20;
    char *body = malloc(big);
    ASSERT_TRUE(body != NULL);
    memset(body, 'u', big);
    char head[256], resp[2048];

    ASSERT_EQ(0, bl_start(0));                    /* 0: the 1 MB default */
    snprintf(head, sizeof head, "POST /count HTTP/1.1\r\nHost: x\r\nContent-Length: %zu\r\n"
                                "Connection: close\r\n\r\n", big);
    bl_exchange(head, NULL, 0, 1, resp, sizeof resp);
    bl_stop();
    EXPECT_TRUE(bl_status(resp, 413));
    EXPECT_EQ(g_factory_calls, 0);

    ASSERT_EQ(0, bl_start(0));
    snprintf(head, sizeof head, "POST /count HTTP/1.1\r\nHost: x\r\nContent-Length: %zu\r\n"
                                "Connection: close\r\n\r\n", (size_t)KL_HTTP_SERVER_DEFAULT_MAX_BODY_SIZE);
    bl_exchange(head, body, KL_HTTP_SERVER_DEFAULT_MAX_BODY_SIZE, 0, resp, sizeof resp);
    bl_stop();
    EXPECT_TRUE(bl_status(resp, 200));
    EXPECT_EQ(g_received, (size_t)KL_HTTP_SERVER_DEFAULT_MAX_BODY_SIZE);

    ASSERT_EQ(0, bl_start(4u << 20));             /* raised */
    snprintf(head, sizeof head, "POST /buf HTTP/1.1\r\nHost: x\r\nContent-Length: %zu\r\n"
                                "Connection: close\r\n\r\n", big);
    bl_exchange(head, body, big, 0, resp, sizeof resp);
    bl_stop();
    EXPECT_TRUE(bl_status(resp, 200));
    EXPECT_TRUE(strstr(resp, "n=2097152") != NULL);
    free(body);
}

UTEST_MAIN();
