/* Header ownership and replacement on HTTP/2 (docs/contracts/streaming.md, "Header ownership"): the
 * fields a stream's answer is submitted with after a sequence of response operations, through a mock
 * session that records them (printed, so a run records them). The HTTP/2 answer is built from the
 * same header lines as HTTP/1.1 (tests/protocols/http/test_http_response_headers.c). */
#include "utest.h"
#include "../../../src/protocols/http/http_conn_internal.h"
#include <keel/keel.h>
#include <keel/http2.h>
#include <keel/http2_server.h>
#include "http2_internal.h"
#include "kl_atomic.h"
#include <keel/http_connection.h>
#include <keel/http_router.h>
#include <keel/http_compress.h>
#include <keel/http_sse.h>
#include <keel/http_cors.h>
#include <stdio.h>
#include <string.h>
#include "net_compat.h"

/* Case-insensitive ASCII comparison of n bytes (no <strings.h>: MSVC has none). */
static int hd_ncasecmp(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        int x = (unsigned char)a[i], y = (unsigned char)b[i];
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return x - y;
        if (x == 0) return 0;
    }
    return 0;
}

typedef struct {
    KlHttp2ServerSession base;
    int submits, stream_submits, resets;
    uint32_t reset_code;
    int status;
    int n;
    char names[80][128];
    char values[80][256];
    KlHttp2ServerCallbacks cb;
    void *ud;
} PMock;

static PMock g_m;

static void rec(PMock *m, int status, const char **nm, const char **vl, int n) {
    m->status = status;
    m->n = n < 80 ? n : 80;
    for (int i = 0; i < m->n; i++) {
        snprintf(m->names[i], sizeof m->names[i], "%s", nm[i]);
        snprintf(m->values[i], sizeof m->values[i], "%s", vl[i]);
    }
}
static kl_ssize_t pm_recv(KlHttp2ServerSession *s, const void *d, size_t l) {
    (void)s; (void)d; return (kl_ssize_t)l;
}
static int pm_submit(KlHttp2ServerSession *s, uint32_t id, int status, const char **nm,
                     const char **vl, int n, const void *body, size_t blen) {
    (void)id; (void)body; (void)blen;
    PMock *m = (PMock *)s;
    m->submits++;
    rec(m, status, nm, vl, n);
    return 0;
}
static int pm_submit_stream(KlHttp2ServerSession *s, uint32_t id, int status, const char **nm,
                            const char **vl, int n) {
    (void)id;
    PMock *m = (PMock *)s;
    m->stream_submits++;
    rec(m, status, nm, vl, n);
    return 0;
}
static int pm_zero(KlHttp2ServerSession *s) { (void)s; return 0; }
static void pm_destroy(KlHttp2ServerSession *s) { (void)s; }
static int pm_resume(KlHttp2ServerSession *s, uint32_t id) { (void)s; (void)id; return 0; }
static int pm_reset(KlHttp2ServerSession *s, uint32_t id, uint32_t c) {
    (void)id;
    PMock *m = (PMock *)s;
    m->resets++;
    m->reset_code = c;
    return 0;
}
static int pm_upgrade(KlHttp2ServerSession *s, const char *st, size_t l, int head) {
    (void)s; (void)st; (void)l; (void)head; return 0;
}
static KlHttp2ServerSession *pm_factory(KlAllocator *a, KlHttp2ServerCallbacks *cb, void *ud) {
    (void)a;
    PMock *m = &g_m;
    m->base.recv = pm_recv;
    m->base.submit_response = pm_submit;
    m->base.want_write = pm_zero;
    m->base.flush = pm_zero;
    m->base.shutdown = pm_zero;
    m->base.destroy = pm_destroy;
    m->base.submit_stream_response = pm_submit_stream;
    m->base.resume_body = pm_resume;
    m->base.reset_stream = pm_reset;
    m->base.upgrade = pm_upgrade;
    m->cb = *cb;
    m->ud = ud;
    return &m->base;
}

/* ── A shrinking codec ─────────────────────────────────────────────────────────────── */

static KlCompress g_pc;
static int pc_compress(KlCompress *self, const char *in, size_t in_len, char **out,
                       size_t *out_len, KlAllocator *alloc) {
    (void)self; (void)in; (void)in_len;
    *out = kl_malloc(alloc, 1);
    if (!*out) return -1;
    (*out)[0] = 'Z';
    *out_len = 1;
    return 0;
}
static int pc_feed(KlCompress *self, const char *data, size_t len, int flush,
                   int (*emit)(void *ctx, const char *data, size_t len), void *emit_ctx) {
    (void)self; (void)flush;
    return (data && len) ? emit(emit_ctx, data, len) : 0;
}
static const char *pc_encoding(KlCompress *self) { (void)self; return "x-probe"; }
static void pc_destroy(KlCompress *self) { (void)self; }
static KlCompress *pc_factory(KlCompressCtx *ctx, KlAllocator *alloc) {
    (void)ctx; (void)alloc;
    memset(&g_pc, 0, sizeof g_pc);
    g_pc.compress = pc_compress; g_pc.feed = pc_feed;
    g_pc.encoding = pc_encoding; g_pc.destroy = pc_destroy;
    return &g_pc;
}
static KlCompressConfig g_ccfg = { NULL, pc_factory, NULL };

/* ── Scenarios, one per route ──────────────────────────────────────────────────────── */

enum { S_JSON_ERROR = 1, S_ERROR_JSON, S_APPCT_JSON, S_JSON_APPCT, S_COMPRESS_BORROW,
       S_COMPRESS_COMPRESS, S_APPCE_COMPRESS, S_APPCL, S_APPCT_SSE,
       S_LIM_JSON, S_LIM_STREAM, S_LIM_HOP, S_GUARD_BUF, S_GUARD_STREAM, S_GUARD_COMMITTED,
       S_LAST = S_GUARD_COMMITTED };

/* ── The application field limit (KL_HTTP_RESPONSE_MAX_HEADERS) ─────────────────────────────── */

static int g_refused, g_begin_rc;

/* n attempts at X-App-00.. : the refusals go in g_refused. */
static void lim_add(KlHttpResponse *res, int n) {
    g_refused = 0;
    for (int i = 0; i < n; i++) {
        char name[32];
        snprintf(name, sizeof name, "X-App-%02d", i);
        g_refused += kl_http_response_header(res, name, "v") < 0;
    }
}

/* White-box: append n raw lines past what kl_http_response_header() admits, so the block exceeds
 * KL_HDR_MAX_LINES (no valid operation sequence can: this is how the guard is forced). */
static void force_lines(KlHttpResponse *res, int n) {
    static const char line[] = "X-Raw: 1\r\n";
    size_t add = (size_t)n * (sizeof line - 1);
    if (res->hdr_len + add > res->hdr_cap) {
        size_t cap = (res->hdr_len + add) * 2;
        char *b = kl_realloc(res->alloc, res->hdr_buf, res->hdr_cap, cap);
        if (!b) return;
        res->hdr_buf = b;
        res->hdr_cap = cap;
    }
    for (int i = 0; i < n; i++) {
        memcpy(res->hdr_buf + res->hdr_len, line, sizeof line - 1);
        res->hdr_len += sizeof line - 1;
    }
}

static int g_compress_rc;
static void scenario(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req;
    switch ((int)(intptr_t)ud) {
    case S_JSON_ERROR:
        kl_http_response_json(res, 200, "{}", 2);
        kl_http_response_error(res, 500, "boom");
        break;
    case S_ERROR_JSON:
        kl_http_response_error(res, 404, "nope");
        kl_http_response_json(res, 200, "{}", 2);
        break;
    case S_APPCT_JSON:
        kl_http_response_header(res, "Content-Type", "application/problem+json");
        kl_http_response_json(res, 400, "{}", 2);
        break;
    case S_JSON_APPCT:
        kl_http_response_json(res, 200, "{}", 2);
        kl_http_response_header(res, "Content-Type", "application/vnd.x+json");
        break;
    case S_COMPRESS_BORROW:
        kl_http_response_body_compress(res, &g_ccfg, "hello world", 11);
        kl_http_response_body_borrow(res, "plain", 5);
        break;
    case S_COMPRESS_COMPRESS:
        kl_http_response_body_compress(res, &g_ccfg, "hello world", 11);
        kl_http_response_body_compress(res, &g_ccfg, "hello again", 11);
        break;
    case S_APPCE_COMPRESS:
        kl_http_response_header(res, "Content-Encoding", "gzip");
        g_compress_rc = kl_http_response_body_compress(res, &g_ccfg, "hello world", 11);
        if (g_compress_rc < 0) kl_http_response_body_borrow(res, "GZ", 2);
        break;
    case S_APPCL:
        kl_http_response_header(res, "Content-Length", "5");
        kl_http_response_body_borrow(res, "hello world", 11);
        break;
    case S_APPCT_SSE: {
        static KlHttpSse sse;
        kl_http_response_header(res, "Content-Type", "text/event-stream; charset=utf-8");
        kl_http_sse_begin(res, &sse);
        break;
    }
    case S_LIM_JSON:
        lim_add(res, 70);
        kl_http_response_json(res, 201, "{}", 2);
        break;
    case S_LIM_STREAM: {
        static KlHttpSse sse;
        lim_add(res, 70);
        g_begin_rc = kl_http_sse_begin(res, &sse);
        if (g_begin_rc == 0) (void)kl_http_response_end_stream(res);
        break;
    }
    case S_LIM_HOP:
        lim_add(res, 60);
        kl_http_response_header(res, "Connection", "close");
        kl_http_response_header(res, "Keep-Alive", "timeout=5");
        kl_http_response_header(res, "Proxy-Connection", "x");
        kl_http_response_header(res, "TE", "trailers");
        g_refused += kl_http_response_header(res, "X-Over", "v") < 0;
        kl_http_response_json(res, 200, "{}", 2);
        break;
    case S_GUARD_BUF:
        lim_add(res, 64);
        kl_http_response_json(res, 200, "{}", 2);
        force_lines(res, 5);                          /* 70 lines: one past KL_HDR_MAX_LINES */
        break;
    case S_GUARD_STREAM: {
        KlHttpResponseWriteFn w;
        void *wc;
        lim_add(res, 64);
        force_lines(res, 6);
        g_begin_rc = kl_http_response_begin_stream(res, 200, &w, &wc);
        break;
    }
    case S_GUARD_COMMITTED:
        lim_add(res, 64);
        kl_http_response_json(res, 200, "{}", 2);
        force_lines(res, 5);
        res->head_committed = 1;                      /* white-box: committed before assembly */
        break;
    default: break;
    }
}

/* App pre-body middleware that labels every response (as a JSON API's middleware might). */
static int mw_json_label(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    kl_http_response_header(res, "Content-Type", "application/json");
    return 0;
}

typedef struct {
    KlAllocator a;
    KlHttpRouter router;
    KlHttp2ServerConfig cfg;
    KlHttpConn conn;
    int pfd[2];
} H2;

static void h2_open(H2 *h, int with_mw) {
    memset(h, 0, sizeof *h);
    memset(&g_m, 0, sizeof g_m);
    h->a = kl_allocator_default();
    kl_http_router_init(&h->router, &h->a);
    for (int s = S_JSON_ERROR; s <= S_LAST; s++) {
        char path[16];
        snprintf(path, sizeof path, "/s%d", s);
        /* the router keeps the pattern pointer: use static storage */
        static char paths[16][16];
        memcpy(paths[s], path, sizeof path);
        kl_http_router_add(&h->router, "GET", paths[s], scenario, (void *)(intptr_t)s, NULL);
    }
    if (with_mw) kl_http_router_use(&h->router, "*", "/*", mw_json_label, NULL);
    h->cfg.factory = pm_factory;
    kl_test_socketpair(h->pfd);
    h->conn.stream.fd = h->pfd[1];
    h->conn.stream.alloc = &h->a;
    kl_http2_server_upgrade(&h->conn, &h->router, &h->cfg, NULL, 0);
}

static void h2_req(H2 *h, const char *method, const char *path, const char *name) {
    g_m.cb.on_request(g_m.ud, 1, method, strlen(method), path, strlen(path), NULL, 0, NULL, NULL, 0,
                      NULL, 0);
    g_m.cb.on_stream_end(g_m.ud, 1);
    printf("---- H2 %s ----\n:status %d (submits %d, stream submits %d)\n", name, g_m.status,
           g_m.submits, g_m.stream_submits);
    for (int i = 0; i < g_m.n; i++) printf("%s: %s\n", g_m.names[i], g_m.values[i]);
    fflush(stdout);
    (void)h;
}

static void h2_get(H2 *h, const char *path, const char *name) { h2_req(h, "GET", path, name); }

static void h2_close(H2 *h) {
    kl_http2_server_cleanup(&h->conn);
    kl_test_closesock(h->pfd[0]);
    kl_test_closesock(h->pfd[1]);
    kl_http_router_free(&h->router);
}

static int count(const char *name, char *val, size_t cap) {
    int n = 0;
    if (val) val[0] = '\0';
    for (int i = 0; i < g_m.n; i++)
        if (hd_ncasecmp(g_m.names[i], name, strlen(name) + 1) == 0) {
            if (n == 0 && val) snprintf(val, cap, "%s", g_m.values[i]);
            n++;
        }
    return n;
}

UTEST(h2_hdr_own, json_then_error) {
    H2 h; h2_open(&h, 0);
    h2_get(&h, "/s1", "json_then_error");
    char v[128];
    int ct = count("content-type", v, sizeof v);
    h2_close(&h);
    EXPECT_EQ(ct, 1);
    EXPECT_STREQ(v, "text/plain");
}

UTEST(h2_hdr_own, error_then_json) {
    H2 h; h2_open(&h, 0);
    h2_get(&h, "/s2", "error_then_json");
    char v[128];
    int ct = count("content-type", v, sizeof v);
    h2_close(&h);
    EXPECT_EQ(ct, 1);
    EXPECT_STREQ(v, "application/json");
}

UTEST(h2_hdr_own, app_content_type_then_json) {
    H2 h; h2_open(&h, 0);
    h2_get(&h, "/s3", "app_content_type_then_json");
    char v[128];
    int ct = count("content-type", v, sizeof v);
    h2_close(&h);
    EXPECT_EQ(ct, 1);
    EXPECT_STREQ(v, "application/problem+json");
}

UTEST(h2_hdr_own, json_then_app_content_type) {
    H2 h; h2_open(&h, 0);
    h2_get(&h, "/s4", "json_then_app_content_type");
    char v[128];
    int ct = count("content-type", v, sizeof v);
    h2_close(&h);
    EXPECT_EQ(ct, 1);
    EXPECT_STREQ(v, "application/vnd.x+json");
}

UTEST(h2_hdr_own, compress_then_borrow) {
    H2 h; h2_open(&h, 0);
    h2_get(&h, "/s5", "compress_then_borrow");
    int ce = count("content-encoding", NULL, 0), vary = count("vary", NULL, 0);
    h2_close(&h);
    EXPECT_EQ(ce, 0);
    EXPECT_EQ(vary, 0);
}

UTEST(h2_hdr_own, compress_then_compress) {
    H2 h; h2_open(&h, 0);
    h2_get(&h, "/s6", "compress_then_compress");
    int ce = count("content-encoding", NULL, 0), vary = count("vary", NULL, 0);
    h2_close(&h);
    EXPECT_EQ(ce, 1);
    EXPECT_EQ(vary, 1);
}

UTEST(h2_hdr_own, app_content_encoding_then_compress) {
    H2 h; h2_open(&h, 0);
    g_compress_rc = 0;
    h2_get(&h, "/s7", "app_content_encoding_then_compress");
    char v[64];
    int ce = count("content-encoding", v, sizeof v);
    h2_close(&h);
    EXPECT_EQ(g_compress_rc, -1);          /* refused: the application's encoding is not reinterpreted */
    EXPECT_EQ(ce, 1);
    EXPECT_STREQ(v, "gzip");
}

/* Main: the application's "content-length: 5" was submitted beside an 11-byte body (RFC 9113
 * 8.1.1: a mismatch makes the response malformed). Now the header is refused: none is submitted. */
UTEST(h2_hdr_own, app_content_length) {
    H2 h; h2_open(&h, 0);
    h2_get(&h, "/s8", "app_content_length");
    int cl = count("content-length", NULL, 0);
    h2_close(&h);
    EXPECT_EQ(cl, 0);
}

UTEST(h2_hdr_own, app_content_type_then_sse) {
    H2 h; h2_open(&h, 0);
    h2_get(&h, "/s9", "app_content_type_then_sse");
    int ct = count("content-type", NULL, 0);
    h2_close(&h);
    EXPECT_EQ(ct, 1);
}

/* Framework-issued answer after an application header (pre-body middleware labels every response
 * application/json; the path has no route: the framework's 404 text). The framework answers through
 * kl_http_response_error, so the application's Content-Type takes precedence, as for any derived
 * setter. Main: both. Recorded: the rejection header policy is deferred (streaming.md). */
UTEST(h2_hdr_own, framework_404_after_app_content_type_record) {
    H2 h; h2_open(&h, 1);
    h2_get(&h, "/missing", "framework_404_after_app_content_type_record");
    char v[64];
    int ct = count("content-type", v, sizeof v);
    int status = g_m.status;
    h2_close(&h);
    EXPECT_EQ(status, 404);
    EXPECT_EQ(ct, 1);
    EXPECT_STREQ(v, "application/json");
}

/* h2c: stream 1 carries the HTTP/1.1 phase's application headers, not the lines a body setter
 * derived there (their body is not carried). */
static void plain_handler(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    kl_http_response_body_borrow(res, "ok", 2);
}
/* The HTTP/1.1 phase's response: 0 a json body (a derived Content-Type) beside X-Mw and Vary: Origin;
 * 1 a compressed body (derived Content-Encoding and Vary: Accept-Encoding) beside the same two. */
static void h2c_carry_case(int *utest_result, int phase) {
    H2 h;
    memset(&h, 0, sizeof h);
    memset(&g_m, 0, sizeof g_m);
    h.a = kl_allocator_default();
    kl_http_router_init(&h.router, &h.a);
    kl_http_router_add(&h.router, "GET", "/test", plain_handler, NULL, NULL);
    h.cfg.factory = pm_factory;
    ASSERT_EQ(kl_test_socketpair(h.pfd), 0);
    h.conn.stream.fd = h.pfd[1];
    h.conn.stream.alloc = &h.a;
    KlHttpRequest *r = &h.conn.req;
    r->method = "GET"; r->method_len = 3; r->path = "/test"; r->path_len = 5;
    r->headers[0].name = "Host"; r->headers[0].name_len = 4;
    r->headers[0].value = "example"; r->headers[0].value_len = 7;
    r->headers[1].name = "Upgrade"; r->headers[1].name_len = 7;
    r->headers[1].value = "h2c"; r->headers[1].value_len = 3;
    r->headers[2].name = "HTTP2-Settings"; r->headers[2].name_len = 14;
    r->headers[2].value = "AAMAAABk"; r->headers[2].value_len = 8;
    r->num_headers = 3;
    ASSERT_EQ(kl_http_response_init(&h.conn.res, &h.a), 0);
    ASSERT_EQ(kl_http_response_header(&h.conn.res, "X-Mw", "ran"), 0);
    ASSERT_EQ(kl_http_response_header(&h.conn.res, "Vary", "Origin"), 0);
    if (phase == 0)
        ASSERT_EQ(kl_http_response_json(&h.conn.res, 200, "{}", 2), 0);   /* derived in the HTTP/1.1 phase */
    else
        ASSERT_EQ(kl_http_response_body_compress(&h.conn.res, &g_ccfg, "hello world", 11), 0);
    int rc = kl_http2_server_upgrade_from_h1(&h.conn, &h.router, &h.cfg, NULL, 0);
    printf("---- H2 h2c_carry phase %d ----\n:status %d\n", phase, g_m.status);
    for (int i = 0; i < g_m.n; i++) printf("%s: %s\n", g_m.names[i], g_m.values[i]);
    char vary[64];
    int mw = count("x-mw", NULL, 0), nvary = count("vary", vary, sizeof vary);
    int ct = count("content-type", NULL, 0), ce = count("content-encoding", NULL, 0);
    kl_http2_server_cleanup(&h.conn);
    kl_http_response_free(&h.conn.res);
    kl_test_closesock(h.pfd[0]);
    kl_test_closesock(h.pfd[1]);
    kl_http_router_free(&h.router);
    EXPECT_EQ(rc, (int)KL_HTTP_CONN_HTTP2);
    EXPECT_EQ(mw, 1);
    EXPECT_EQ(nvary, 1);              /* the application's Origin, not the Accept-Encoding member */
    EXPECT_STREQ(vary, "Origin");
    EXPECT_EQ(ct, 0);
    EXPECT_EQ(ce, 0);
}
UTEST(h2_hdr_own, h2c_carry_skips_derived_lines) { h2c_carry_case(utest_result, 0); }
UTEST(h2_hdr_own, h2c_carry_keeps_app_vary_beside_a_compressed_body) { h2c_carry_case(utest_result, 1); }

/* ── The application field limit on HTTP/2 ─────────────────────────────────────────────────── */

/* Fields named X-App-NN submitted, and whether each of the first `expect` is there exactly once. */
static int app_fields_submitted(int expect, int *each_once) {
    int n = 0;
    *each_once = 1;
    for (int i = 0; i < 70; i++) {
        char name[32];
        snprintf(name, sizeof name, "x-app-%02d", i);
        int c = count(name, NULL, 0);
        if (i < expect && c != 1) *each_once = 0;
        if (i >= expect && c != 0) *each_once = 0;
        n += c;
    }
    return n;
}

/* Buffered (and HEAD): 70 attempts, 6 refused, and the answer carries all 64 accepted fields and the
 * derived content-type. Before the limit every attempt reported success and the answer carried the
 * first 64 lines only: x-app-64..69 and the content-type were dropped. */
UTEST(h2_hdr_limit, buffered_and_head_carry_every_accepted_field) {
    const char *methods[2] = { "GET", "HEAD" };
    for (int m = 0; m < 2; m++) {
        H2 h; h2_open(&h, 0);
        char path[16];
        snprintf(path, sizeof path, "/s%d", S_LIM_JSON);
        h2_req(&h, methods[m], path, m ? "limit_head" : "limit_buffered");
        int once;
        int apps = app_fields_submitted(64, &once);
        char v[64];
        int ct = count("content-type", v, sizeof v);
        int n = g_m.n, status = g_m.status, submits = g_m.submits;
        h2_close(&h);
        EXPECT_EQ(g_refused, 6);
        EXPECT_EQ(submits, 1);
        EXPECT_EQ(status, 201);
        EXPECT_EQ(apps, 64);
        EXPECT_TRUE(once);
        EXPECT_EQ(ct, 1);
        EXPECT_STREQ(v, "application/json");
        EXPECT_EQ(n, 65);
    }
}

/* Streamed (and its HEAD form, submitted whole by the sink's begin): the same through the sink, with
 * the stream's derived content-type and cache-control. */
UTEST(h2_hdr_limit, streamed_and_head_carry_every_accepted_field) {
    const char *methods[2] = { "GET", "HEAD" };
    for (int m = 0; m < 2; m++) {
        H2 h; h2_open(&h, 0);
        char path[16];
        snprintf(path, sizeof path, "/s%d", S_LIM_STREAM);
        g_begin_rc = -2;
        h2_req(&h, methods[m], path, m ? "limit_stream_head" : "limit_stream");
        int once;
        int apps = app_fields_submitted(64, &once);
        int ct = count("content-type", NULL, 0), cc = count("cache-control", NULL, 0);
        int n = g_m.n, status = g_m.status, ss = g_m.stream_submits, sub = g_m.submits;
        h2_close(&h);
        EXPECT_EQ(g_begin_rc, 0);
        EXPECT_EQ(g_refused, 6);
        EXPECT_EQ(status, 200);
        EXPECT_EQ(ss + sub, 1);
        EXPECT_EQ((m ? sub : ss), 1);
        EXPECT_EQ(apps, 64);
        EXPECT_TRUE(once);
        EXPECT_EQ(ct, 1);
        EXPECT_EQ(cc, 1);
        EXPECT_EQ(n, 66);
    }
}

/* Connection-specific application fields count against the limit (they are the application's lines)
 * and are not sent; every other accepted field is. */
UTEST(h2_hdr_limit, connection_specific_fields_count_and_are_stripped) {
    H2 h; h2_open(&h, 0);
    char path[16];
    snprintf(path, sizeof path, "/s%d", S_LIM_HOP);
    h2_get(&h, path, "limit_hop_by_hop");
    int once;
    int apps = app_fields_submitted(60, &once);
    int hop = count("connection", NULL, 0) + count("keep-alive", NULL, 0) +
              count("proxy-connection", NULL, 0) + count("te", NULL, 0);
    int ct = count("content-type", NULL, 0), over = count("x-over", NULL, 0);
    int n = g_m.n;
    h2_close(&h);
    EXPECT_EQ(g_refused, 1);                          /* X-Over: the 65th application field */
    EXPECT_EQ(apps, 60);
    EXPECT_TRUE(once);
    EXPECT_EQ(hop, 0);
    EXPECT_EQ(over, 0);
    EXPECT_EQ(ct, 1);
    EXPECT_EQ(n, 61);
}

/* h2c: an HTTP/1.1-phase response holding 64 application fields and a derived line: stream 1 carries
 * all 64 (the derived line stays behind with its body) beside its own body's derived content-type. */
static void json_handler(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    kl_http_response_json(res, 200, "{}", 2);
}
UTEST(h2_hdr_limit, h2c_carry_takes_64_application_fields) {
    H2 h;
    memset(&h, 0, sizeof h);
    memset(&g_m, 0, sizeof g_m);
    h.a = kl_allocator_default();
    kl_http_router_init(&h.router, &h.a);
    kl_http_router_add(&h.router, "GET", "/test", json_handler, NULL, NULL);
    h.cfg.factory = pm_factory;
    ASSERT_EQ(kl_test_socketpair(h.pfd), 0);
    h.conn.stream.fd = h.pfd[1];
    h.conn.stream.alloc = &h.a;
    KlHttpRequest *r = &h.conn.req;
    r->method = "GET"; r->method_len = 3; r->path = "/test"; r->path_len = 5;
    r->headers[0].name = "Host"; r->headers[0].name_len = 4;
    r->headers[0].value = "example"; r->headers[0].value_len = 7;
    r->headers[1].name = "Upgrade"; r->headers[1].name_len = 7;
    r->headers[1].value = "h2c"; r->headers[1].value_len = 3;
    r->headers[2].name = "HTTP2-Settings"; r->headers[2].name_len = 14;
    r->headers[2].value = "AAMAAABk"; r->headers[2].value_len = 8;
    r->num_headers = 3;
    ASSERT_EQ(kl_http_response_init(&h.conn.res, &h.a), 0);
    lim_add(&h.conn.res, 65);
    EXPECT_EQ(g_refused, 1);
    ASSERT_EQ(kl_http_response_body_compress(&h.conn.res, &g_ccfg, "hello world", 11), 0);
    int rc = kl_http2_server_upgrade_from_h1(&h.conn, &h.router, &h.cfg, NULL, 0);
    printf("---- H2 h2c_carry_limit ----\n:status %d (%d fields)\n", g_m.status, g_m.n);
    int once;
    int apps = app_fields_submitted(64, &once);
    int ct = count("content-type", NULL, 0), ce = count("content-encoding", NULL, 0);
    int vary = count("vary", NULL, 0), n = g_m.n;
    kl_http2_server_cleanup(&h.conn);
    kl_http_response_free(&h.conn.res);
    kl_test_closesock(h.pfd[0]);
    kl_test_closesock(h.pfd[1]);
    kl_http_router_free(&h.router);
    EXPECT_EQ(rc, (int)KL_HTTP_CONN_HTTP2);
    EXPECT_EQ(apps, 64);
    EXPECT_TRUE(once);
    EXPECT_EQ(ct, 1);
    EXPECT_EQ(ce, 0);
    EXPECT_EQ(vary, 0);
    EXPECT_EQ(n, 65);
}

/* The head assembly guard, forced white-box (no accepted operation sequence reaches it). A mutable
 * response is answered with the framework's 500, never a truncated head. */
UTEST(h2_hdr_limit, guard_answers_500_for_a_mutable_response) {
    H2 h; h2_open(&h, 0);
    kl_atomic_store_int(&kl_internal_http2_head_guard_expected, 1);
    int trips = kl_atomic_load_int(&kl_internal_http2_head_guard_trips);
    char path[16];
    snprintf(path, sizeof path, "/s%d", S_GUARD_BUF);
    h2_get(&h, path, "guard_buffered");
    char v[64];
    int ct = count("content-type", v, sizeof v), apps = count("x-app-00", NULL, 0);
    int n = g_m.n, status = g_m.status, submits = g_m.submits, resets = g_m.resets;
    h2_close(&h);
    kl_atomic_store_int(&kl_internal_http2_head_guard_expected, 0);
    EXPECT_EQ(kl_atomic_load_int(&kl_internal_http2_head_guard_trips), trips + 1);
    EXPECT_EQ(submits, 1);
    EXPECT_EQ(status, 500);
    EXPECT_EQ(n, 1);
    EXPECT_EQ(ct, 1);
    EXPECT_STREQ(v, "text/plain");
    EXPECT_EQ(apps, 0);
    EXPECT_EQ(resets, 0);
}

/* A begin that trips the guard is refused with nothing submitted (the response stays mutable); the
 * stream's answer is then the framework's 500. */
UTEST(h2_hdr_limit, guard_refuses_a_begin_then_500) {
    H2 h; h2_open(&h, 0);
    kl_atomic_store_int(&kl_internal_http2_head_guard_expected, 1);
    int trips = kl_atomic_load_int(&kl_internal_http2_head_guard_trips);
    g_begin_rc = 0;
    char path[16];
    snprintf(path, sizeof path, "/s%d", S_GUARD_STREAM);
    h2_get(&h, path, "guard_stream");
    int n = g_m.n, status = g_m.status, submits = g_m.submits, ss = g_m.stream_submits;
    h2_close(&h);
    kl_atomic_store_int(&kl_internal_http2_head_guard_expected, 0);
    EXPECT_EQ(g_begin_rc, -1);
    EXPECT_EQ(ss, 0);
    EXPECT_EQ(submits, 1);
    EXPECT_EQ(status, 500);
    EXPECT_EQ(n, 1);
    EXPECT_EQ(kl_atomic_load_int(&kl_internal_http2_head_guard_trips), trips + 2);  /* the begin, then the answer */
}

/* A response already committed when the guard trips is never replaced: nothing is submitted and its
 * stream is reset (INTERNAL_ERROR), as for a failed stream. */
UTEST(h2_hdr_limit, guard_resets_a_committed_response) {
    H2 h; h2_open(&h, 0);
    kl_atomic_store_int(&kl_internal_http2_head_guard_expected, 1);
    int trips = kl_atomic_load_int(&kl_internal_http2_head_guard_trips);
    char path[16];
    snprintf(path, sizeof path, "/s%d", S_GUARD_COMMITTED);
    h2_get(&h, path, "guard_committed");
    int submits = g_m.submits, ss = g_m.stream_submits, resets = g_m.resets;
    uint32_t code = g_m.reset_code;
    h2_close(&h);
    kl_atomic_store_int(&kl_internal_http2_head_guard_expected, 0);
    EXPECT_EQ(kl_atomic_load_int(&kl_internal_http2_head_guard_trips), trips + 1);
    EXPECT_EQ(submits, 0);
    EXPECT_EQ(ss, 0);
    EXPECT_EQ(resets, 1);
    EXPECT_EQ(code, 2u);
}

/* CORS after a pre-body middleware began the stream (the handler being its producer): the stream
 * is reset (INTERNAL_ERROR), the handler never runs, and nothing replaces the submitted head. */
static int g_cc_handler_ran;
static KlHttpResponseWriteFn g_cc_w;
static void *g_cc_ctx;
static int cc_begin_mw(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    if (kl_http_response_begin_stream(res, 200, &g_cc_w, &g_cc_ctx) < 0) return 1;
    (void)g_cc_w(g_cc_ctx, "early;", 6);
    return 0;
}
static void cc_producer(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    g_cc_handler_ran = 1;
    (void)g_cc_w(g_cc_ctx, "late", 4);
    (void)kl_http_response_end_stream(res);
}
UTEST(h2_hdr_limit, cors_on_a_committed_stream_resets_it) {
    H2 h;
    memset(&h, 0, sizeof h);
    memset(&g_m, 0, sizeof g_m);
    g_cc_handler_ran = 0;
    h.a = kl_allocator_default();
    kl_http_router_init(&h.router, &h.a);
    kl_http_router_add(&h.router, "GET", "/p", cc_producer, NULL, NULL);
    static KlHttpCorsConfig cors;
    kl_http_cors_init(&cors);
    kl_http_router_use(&h.router, "*", "/p", cc_begin_mw, NULL);
    kl_http_router_use(&h.router, "*", "/p", kl_http_cors_middleware, &cors);
    h.cfg.factory = pm_factory;
    ASSERT_EQ(kl_test_socketpair(h.pfd), 0);
    h.conn.stream.fd = h.pfd[1];
    h.conn.stream.alloc = &h.a;
    kl_http2_server_upgrade(&h.conn, &h.router, &h.cfg, NULL, 0);
    const char *hn[1] = { "origin" }, *hv[1] = { "https://a.example" };
    size_t hnl[1] = { 6 }, hvl[1] = { 17 };
    g_m.cb.on_request(g_m.ud, 1, "GET", 3, "/p", 2, NULL, 0, hn, hv, hnl, hvl, 1);
    g_m.cb.on_stream_end(g_m.ud, 1);
    printf("---- H2 cors_on_committed_stream ----\nstream submits %d, submits %d, resets %d (code %u)\n",
           g_m.stream_submits, g_m.submits, g_m.resets, (unsigned)g_m.reset_code);
    int ss = g_m.stream_submits, sub = g_m.submits, resets = g_m.resets;
    uint32_t code = g_m.reset_code;
    int acao = count("access-control-allow-origin", NULL, 0);
    h2_close(&h);
    EXPECT_EQ(ss, 1);                             /* the middleware's head, as submitted */
    EXPECT_EQ(sub, 0);                            /* no 500 or other answer replaced it */
    EXPECT_EQ(resets, 1);
    EXPECT_EQ(code, 2u);
    EXPECT_EQ(acao, 0);
    EXPECT_EQ(g_cc_handler_ran, 0);
}

UTEST_MAIN()
