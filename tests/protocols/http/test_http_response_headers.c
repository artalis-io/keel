/* Header ownership and replacement (docs/contracts/streaming.md, "Header ownership"): what an
 * HTTP/1.1 head carries after a sequence of response operations, and what a refused or failed
 * operation leaves. The wire tests build one response, send it over a socket pair and count the
 * head's fields by name (the head is printed so a run records it). Derived lines go with their
 * body, an application value takes precedence over a derived one (Content-Encoding excepted: it is
 * refused), framing fields are the framework's, and a -1 leaves the previous configuration whole.
 * Before the contract the head carried both values in every "Main:" case below. */
#include "utest.h"
#include <keel/http_router.h>
#include <keel/http_request.h>
#include <keel/http_response.h>
#include <keel/http_sse.h>
#include <keel/http_compress.h>
#include "http_response_internal.h"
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
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* Files for a file body (binary mode on Windows), and the descriptor check. */
#if defined(_WIN32)
#include <io.h>
#include <fcntl.h>
#include <sys/stat.h>
#define HD_OPEN_RD(p) _open((p), _O_RDONLY | _O_BINARY)
typedef struct _stat HdStat;
#define HD_FSTAT(fd, st) _fstat((fd), (st))
#else
#include <fcntl.h>
#include <sys/stat.h>
#define HD_OPEN_RD(p) open((p), O_RDONLY | O_CLOEXEC)
typedef struct stat HdStat;
#define HD_FSTAT(fd, st) fstat((fd), (st))
#endif

/* A file holding `data`, opened for reading; its name goes in `name` (removed by the caller once the
 * response closed the descriptor). -1 on failure. */
static int hd_file(char *name, size_t cap, const char *data) {
    snprintf(name, cap, "keel_hdr_own_%u_%u.tmp", (unsigned)rand(), (unsigned)rand());
    FILE *f = fopen(name, "wb");
    if (!f) return -1;
    size_t n = strlen(data);
    int ok = fwrite(data, 1, n, f) == n;
    if (fclose(f) != 0 || !ok) return -1;
    return HD_OPEN_RD(name);
}
static int hd_fd_open(int fd) {
    HdStat st;
    return fd >= 0 && HD_FSTAT(fd, &st) == 0;
}

/* ── A codec that always shrinks: "Z" + the first byte ─────────────────────────────── */

typedef struct { KlCompress base; } PComp;
static PComp g_pc;

static int pc_compress(KlCompress *self, const char *in, size_t in_len, char **out,
                       size_t *out_len, KlAllocator *alloc) {
    (void)self;
    *out = kl_malloc(alloc, 2);
    if (!*out) return -1;
    (*out)[0] = 'Z';
    (*out)[1] = in_len ? in[0] : '-';
    *out_len = 2;
    return 0;
}
static int pc_feed(KlCompress *self, const char *data, size_t len, int flush,
                   int (*emit)(void *ctx, const char *data, size_t len), void *emit_ctx) {
    (void)self; (void)flush;
    if (data && len) return emit(emit_ctx, data, len);
    return 0;
}
static const char *pc_encoding(KlCompress *self) { (void)self; return "x-probe"; }
static void pc_destroy(KlCompress *self) { (void)self; }
static KlCompress *pc_factory(KlCompressCtx *ctx, KlAllocator *alloc) {
    (void)ctx; (void)alloc;
    memset(&g_pc, 0, sizeof g_pc);
    g_pc.base.compress = pc_compress;
    g_pc.base.feed = pc_feed;
    g_pc.base.encoding = pc_encoding;
    g_pc.base.destroy = pc_destroy;
    return &g_pc.base;
}
static KlCompressConfig g_ccfg = { NULL, pc_factory, NULL };

/* ── Head capture ───────────────────────────────────────────────────────────────────── */

typedef struct {
    KlAllocator a;
    KlHttpResponse res;
    int sv[2];
    char wire[8192];
    size_t wire_len;
    size_t head_len;     /* up to and including the blank line */
} Probe;

static void probe_init(Probe *p) {
    memset(p, 0, sizeof *p);
    p->a = kl_allocator_default();
    kl_http_response_init(&p->res, &p->a);
    kl_test_socketpair(p->sv);
    p->res.conn_fd = p->sv[1];
    p->res.keep_alive = 1;          /* as the connection layer sets it on a kept-alive request */
}

/* Send whatever the response holds (a buffered or file body; a begun stream is ended), then read
 * the wire and print the head under `name`. */
static void probe_finish(Probe *p, const char *name) {
    if (p->res.body_mode == KL_HTTP_BODY_STREAM) {
        if (p->res.headers_sent) (void)kl_http_response_end_stream(&p->res);
        while (kl_http_response_send(&p->res) > 0) {}
    } else {
        int r;
        while ((r = kl_http_response_send(&p->res)) > 0) {}
    }
    kl_test_closesock(p->sv[1]);
    p->res.conn_fd = KL_INVALID_SOCKET;
    for (;;) {
        long n = kl_test_sockread(p->sv[0], p->wire + p->wire_len, sizeof p->wire - 1 - p->wire_len);
        if (n <= 0) break;
        p->wire_len += (size_t)n;
    }
    p->wire[p->wire_len] = '\0';
    const char *e = strstr(p->wire, "\r\n\r\n");
    p->head_len = e ? (size_t)(e - p->wire) + 4 : p->wire_len;
    printf("---- H1 %s ----\n%.*s", name, (int)p->head_len, p->wire);
    fflush(stdout);
}

static void probe_free(Probe *p) {
    kl_test_closesock(p->sv[0]);
    kl_http_response_free(&p->res);
}

/* Fields named `name` (case-insensitive) in the head; the value of the n-th into val. */
static int field_count(const Probe *p, const char *name, int nth, char *val, size_t vcap) {
    size_t nl = strlen(name);
    int count = 0;
    const char *s = strstr(p->wire, "\r\n");          /* skip the status line */
    if (!s) return 0;
    s += 2;
    const char *end = p->wire + p->head_len;
    while (s < end) {
        const char *eol = strstr(s, "\r\n");
        if (!eol || eol == s) break;
        if ((size_t)(eol - s) > nl && s[nl] == ':' && hd_ncasecmp(s, name, nl) == 0) {
            if (count == nth && val) {
                const char *v = s + nl + 1;
                while (*v == ' ') v++;
                size_t vl = (size_t)(eol - v);
                if (vl >= vcap) vl = vcap - 1;
                memcpy(val, v, vl);
                val[vl] = '\0';
            }
            count++;
        }
        s = eol + 2;
    }
    return count;
}

#define COUNT(p, n) field_count((p), (n), 0, NULL, 0)

static const char *field(const Probe *p, const char *name, char *buf, size_t cap) {
    buf[0] = '\0';
    field_count(p, name, 0, buf, cap);
    return buf;
}

/* ── json / error / explicit Content-Type ──────────────────────────────────────────── */

/* The reported symptom. Main: two Content-Type fields (application/json, then text/plain). */
UTEST(hdr_own, json_then_error) {
    Probe p; probe_init(&p);
    ASSERT_EQ(kl_http_response_json(&p.res, 200, "{\"a\":1}", 7), 0);
    ASSERT_EQ(kl_http_response_error(&p.res, 500, "boom"), 0);
    probe_finish(&p, "json_then_error");
    char v[128];
    int ct = COUNT(&p, "Content-Type");
    field(&p, "Content-Type", v, sizeof v);
    probe_free(&p);
    EXPECT_EQ(ct, 1);
    EXPECT_STREQ(v, "text/plain");
}

UTEST(hdr_own, error_then_json) {
    Probe p; probe_init(&p);
    ASSERT_EQ(kl_http_response_error(&p.res, 404, "nope"), 0);
    ASSERT_EQ(kl_http_response_json(&p.res, 200, "{}", 2), 0);
    probe_finish(&p, "error_then_json");
    char v[128];
    int ct = COUNT(&p, "Content-Type");
    field(&p, "Content-Type", v, sizeof v);
    probe_free(&p);
    EXPECT_EQ(ct, 1);
    EXPECT_STREQ(v, "application/json");
}

UTEST(hdr_own, json_then_json) {
    Probe p; probe_init(&p);
    ASSERT_EQ(kl_http_response_json(&p.res, 200, "{}", 2), 0);
    ASSERT_EQ(kl_http_response_json(&p.res, 201, "[]", 2), 0);
    probe_finish(&p, "json_then_json");
    int ct = COUNT(&p, "Content-Type");
    probe_free(&p);
    EXPECT_EQ(ct, 1);
}

/* json derived a type for its body; a raw body setter replaces the body and derives none. Main: the
 * JSON type labels the plain bytes. (Open question 2: whether a raw setter drops it.) */
UTEST(hdr_own, json_then_borrow) {
    Probe p; probe_init(&p);
    ASSERT_EQ(kl_http_response_json(&p.res, 200, "{}", 2), 0);
    kl_http_response_body_borrow(&p.res, "plain", 5);
    probe_finish(&p, "json_then_borrow");
    int ct = COUNT(&p, "Content-Type");
    probe_free(&p);
    EXPECT_EQ(ct, 0);
}

/* An application's explicit Content-Type wins over the one json derives, in either order. Main:
 * both are sent. */
UTEST(hdr_own, app_content_type_then_json) {
    Probe p; probe_init(&p);
    ASSERT_EQ(kl_http_response_header(&p.res, "Content-Type", "application/problem+json"), 0);
    ASSERT_EQ(kl_http_response_json(&p.res, 400, "{}", 2), 0);
    probe_finish(&p, "app_content_type_then_json");
    char v[128];
    int ct = COUNT(&p, "Content-Type");
    field(&p, "Content-Type", v, sizeof v);
    probe_free(&p);
    EXPECT_EQ(ct, 1);
    EXPECT_STREQ(v, "application/problem+json");
}

UTEST(hdr_own, json_then_app_content_type) {
    Probe p; probe_init(&p);
    ASSERT_EQ(kl_http_response_json(&p.res, 200, "{}", 2), 0);
    ASSERT_EQ(kl_http_response_header(&p.res, "Content-Type", "application/vnd.x+json"), 0);
    probe_finish(&p, "json_then_app_content_type");
    char v[128];
    int ct = COUNT(&p, "Content-Type");
    field(&p, "Content-Type", v, sizeof v);
    probe_free(&p);
    EXPECT_EQ(ct, 1);
    EXPECT_STREQ(v, "application/vnd.x+json");
}

/* ── file / body ───────────────────────────────────────────────────────────────────── */

/* Control: no derived field is involved; the framework's Content-Length follows the last body. */
UTEST(hdr_own, file_then_borrow_control) {
    char path[96];
    int fd = hd_file(path, sizeof path, "0123456789");
    ASSERT_TRUE(fd >= 0);
    Probe p; probe_init(&p);
    kl_http_response_file(&p.res, fd, 10);
    kl_http_response_body_borrow(&p.res, "abc", 3);
    probe_finish(&p, "file_then_borrow_control");
    char v[64];
    int cl = COUNT(&p, "Content-Length");
    field(&p, "Content-Length", v, sizeof v);
    probe_free(&p);
    remove(path);
    EXPECT_EQ(cl, 1);
    EXPECT_STREQ(v, "3");
}

/* ── compression ───────────────────────────────────────────────────────────────────── */

/* The compressed body is replaced by a plain one: its Content-Encoding and Vary must go with it.
 * Main: "Content-Encoding: x-probe" labels the plain bytes (a client decodes them and fails). */
UTEST(hdr_own, compress_then_borrow) {
    Probe p; probe_init(&p);
    ASSERT_EQ(kl_http_response_body_compress(&p.res, &g_ccfg, "hello world", 11), 0);
    kl_http_response_body_borrow(&p.res, "plain", 5);
    probe_finish(&p, "compress_then_borrow");
    int ce = COUNT(&p, "Content-Encoding"), vary = COUNT(&p, "Vary");
    probe_free(&p);
    EXPECT_EQ(ce, 0);
    EXPECT_EQ(vary, 0);
}

UTEST(hdr_own, compress_then_json) {
    Probe p; probe_init(&p);
    ASSERT_EQ(kl_http_response_body_compress(&p.res, &g_ccfg, "hello world", 11), 0);
    ASSERT_EQ(kl_http_response_json(&p.res, 200, "{}", 2), 0);
    probe_finish(&p, "compress_then_json");
    int ce = COUNT(&p, "Content-Encoding"), ct = COUNT(&p, "Content-Type");
    probe_free(&p);
    EXPECT_EQ(ce, 0);
    EXPECT_EQ(ct, 1);
}

/* Main: two Content-Encoding fields, which a client reads as "x-probe, x-probe" (applied twice),
 * and two Vary fields. */
UTEST(hdr_own, compress_then_compress) {
    Probe p; probe_init(&p);
    ASSERT_EQ(kl_http_response_body_compress(&p.res, &g_ccfg, "hello world", 11), 0);
    ASSERT_EQ(kl_http_response_body_compress(&p.res, &g_ccfg, "hello again", 11), 0);
    probe_finish(&p, "compress_then_compress");
    int ce = COUNT(&p, "Content-Encoding"), vary = COUNT(&p, "Vary");
    probe_free(&p);
    EXPECT_EQ(ce, 1);
    EXPECT_EQ(vary, 1);
}

/* An application's own Content-Encoding (it says its bytes are already encoded): compression is
 * refused and changes nothing, so the response never carries two codings. Main: "gzip" and
 * "x-probe", i.e. the client decodes twice. */
UTEST(hdr_own, app_content_encoding_then_compress) {
    Probe p; probe_init(&p);
    ASSERT_EQ(kl_http_response_header(&p.res, "Content-Encoding", "gzip"), 0);
    size_t hl = p.res.hdr_len;
    int rc = kl_http_response_body_compress(&p.res, &g_ccfg, "hello world", 11);
    int mode = p.res.body_mode;
    size_t hl2 = p.res.hdr_len;
    kl_http_response_body_borrow(&p.res, "GZ", 2);
    probe_finish(&p, "app_content_encoding_then_compress");
    char v[64];
    int ce = COUNT(&p, "Content-Encoding");
    field(&p, "Content-Encoding", v, sizeof v);
    probe_free(&p);
    EXPECT_EQ(rc, -1);
    EXPECT_EQ(mode, (int)KL_HTTP_BODY_NONE);
    EXPECT_EQ(hl2, hl);
    EXPECT_EQ(ce, 1);
    EXPECT_STREQ(v, "gzip");
}

/* Control: a list field owned by two parties (CORS' Vary: Origin, compression's Vary:
 * Accept-Encoding). Both values must survive; two lines or one combined line are equivalent. */
UTEST(hdr_own, vary_from_cors_and_compress_control) {
    Probe p; probe_init(&p);
    ASSERT_EQ(kl_http_response_header(&p.res, "Vary", "Origin"), 0);
    ASSERT_EQ(kl_http_response_body_compress(&p.res, &g_ccfg, "hello world", 11), 0);
    probe_finish(&p, "vary_from_cors_and_compress_control");
    int origin = strstr(p.wire, "Origin") != NULL;
    int ae = strstr(p.wire, "Accept-Encoding") != NULL;
    probe_free(&p);
    EXPECT_TRUE(origin);
    EXPECT_TRUE(ae);
}

/* ── framing fields ────────────────────────────────────────────────────────────────── */

/* Main: the application's "Content-Length: 5" and the framework's "Content-Length: 11" are both
 * sent (RFC 9112 6.3: a recipient treats differing values as an unrecoverable error). Proposed: the
 * framing fields are the framework's; the application's is refused. */
UTEST(hdr_own, app_content_length_vs_framework) {
    Probe p; probe_init(&p);
    int rc = kl_http_response_header(&p.res, "Content-Length", "5");
    kl_http_response_body_borrow(&p.res, "hello world", 11);
    probe_finish(&p, "app_content_length_vs_framework");
    char v[64];
    int cl = COUNT(&p, "Content-Length");
    field(&p, "Content-Length", v, sizeof v);
    probe_free(&p);
    EXPECT_EQ(rc, -1);
    EXPECT_EQ(cl, 1);
    EXPECT_STREQ(v, "11");
}

/* Main: "Transfer-Encoding: chunked" beside the framework's Content-Length on a buffered body (RFC
 * 9112 6.1: a server MUST NOT send both). */
UTEST(hdr_own, app_transfer_encoding_on_buffered) {
    Probe p; probe_init(&p);
    int rc = kl_http_response_header(&p.res, "Transfer-Encoding", "chunked");
    kl_http_response_body_borrow(&p.res, "hello world", 11);
    probe_finish(&p, "app_transfer_encoding_on_buffered");
    int te = COUNT(&p, "Transfer-Encoding"), cl = COUNT(&p, "Content-Length");
    probe_free(&p);
    EXPECT_EQ(rc, -1);
    EXPECT_EQ(te, 0);
    EXPECT_EQ(cl, 1);
}

/* Main: the application's chunked plus the begin's own: two Transfer-Encoding fields, read as
 * "chunked, chunked" (chunked applied twice). */
UTEST(hdr_own, app_transfer_encoding_then_begin) {
    Probe p; probe_init(&p);
    int rc = kl_http_response_header(&p.res, "Transfer-Encoding", "chunked");
    KlHttpResponseWriteFn w; void *wc;
    ASSERT_EQ(kl_http_response_begin_stream(&p.res, 200, &w, &wc), 0);
    ASSERT_EQ(w(wc, "x", 1), 0);
    probe_finish(&p, "app_transfer_encoding_then_begin");
    int te = COUNT(&p, "Transfer-Encoding");
    probe_free(&p);
    EXPECT_EQ(rc, -1);
    EXPECT_EQ(te, 1);
}

/* Informative (no assertion on the count): an application Connection field without "close" keeps
 * the framework's keep-alive beside it (documented; a list field, so legal). */
UTEST(hdr_own, app_connection_record) {
    Probe p; probe_init(&p);
    ASSERT_EQ(kl_http_response_header(&p.res, "Connection", "x-hint"), 0);
    kl_http_response_body_borrow(&p.res, "ok", 2);
    probe_finish(&p, "app_connection_record");
    int c = COUNT(&p, "Connection");
    probe_free(&p);
    EXPECT_GE(c, 1);
}

/* ── streams ───────────────────────────────────────────────────────────────────────── */

/* Main: the application's Content-Type and SSE's text/event-stream are both sent. Proposed: the
 * explicit one wins (open question 3: or SSE refuses). */
UTEST(hdr_own, app_content_type_then_sse) {
    Probe p; probe_init(&p);
    ASSERT_EQ(kl_http_response_header(&p.res, "Content-Type", "text/event-stream; charset=utf-8"), 0);
    KlHttpSse sse;
    ASSERT_EQ(kl_http_sse_begin(&p.res, &sse), 0);
    probe_finish(&p, "app_content_type_then_sse");
    int ct = COUNT(&p, "Content-Type");
    probe_free(&p);
    EXPECT_EQ(ct, 1);
}

UTEST(hdr_own, app_content_encoding_then_compress_stream) {
    Probe p; probe_init(&p);
    ASSERT_EQ(kl_http_response_header(&p.res, "Content-Encoding", "br"), 0);
    size_t hl = p.res.hdr_len;
    KlHttpCompressStream cs;
    memset(&cs, 0x5a, sizeof cs);
    int rc = kl_http_compress_stream_begin(&p.res, &g_ccfg, 200, &cs);
    int untouched = ((unsigned char *)&cs)[0] == 0x5a;
    int mode = p.res.body_mode;
    size_t hl2 = p.res.hdr_len;
    kl_http_response_body_borrow(&p.res, "BR", 2);
    probe_finish(&p, "app_content_encoding_then_compress_stream");
    int ce = COUNT(&p, "Content-Encoding");
    probe_free(&p);
    EXPECT_EQ(rc, -1);
    EXPECT_TRUE(untouched);
    EXPECT_EQ(mode, (int)KL_HTTP_BODY_NONE);
    EXPECT_EQ(hl2, hl);
    EXPECT_EQ(ce, 1);
}

/* Record only (no assertion): the framework's Content-Length on a 204 (RFC 9110 8.6: a server MUST
 * NOT send one with 1xx or 204). Status-specific framing is deferred, outside this contract. */
UTEST(hdr_own, status_204_content_length_record) {
    Probe p; probe_init(&p);
    ASSERT_EQ(kl_http_response_status(&p.res, 204), 0);
    probe_finish(&p, "status_204_content_length_record");
    int cl = COUNT(&p, "Content-Length");
    probe_free(&p);
    EXPECT_GE(cl, 0);
}

/* ── Provenance: application and derived lines of one field ────────────────────────── */

/* Lines named `name` in the response's header block (not the wire): the configured view. */
static int hdr_count(const KlHttpResponse *r, const char *name) {
    size_t nl = strlen(name), i = 0;
    int n = 0;
    while (i < r->hdr_len) {
        size_t e = i;
        while (e < r->hdr_len && r->hdr_buf[e] != '\n') e++;
        if (e - i > nl && r->hdr_buf[i + nl] == ':' && hd_ncasecmp(r->hdr_buf + i, name, nl) == 0) n++;
        i = e + 1;
    }
    return n;
}

static int hdr_has(const KlHttpResponse *r, const char *line) {
    size_t ll = strlen(line);
    for (size_t i = 0; i + ll <= r->hdr_len; i++)
        if ((i == 0 || r->hdr_buf[i - 1] == '\n') && memcmp(r->hdr_buf + i, line, ll) == 0) return 1;
    return 0;
}

/* CORS' Vary: Origin is the application's; compression's Vary: Accept-Encoding goes with its body. */
UTEST(hdr_prov, vary_origin_then_compress_then_borrow) {
    Probe p; probe_init(&p);
    ASSERT_EQ(kl_http_response_header(&p.res, "Vary", "Origin"), 0);
    ASSERT_EQ(kl_http_response_body_compress(&p.res, &g_ccfg, "hello world", 11), 0);
    EXPECT_EQ(hdr_count(&p.res, "Vary"), 2);
    kl_http_response_body_borrow(&p.res, "plain", 5);
    EXPECT_EQ(hdr_count(&p.res, "Vary"), 1);
    EXPECT_TRUE(hdr_has(&p.res, "Vary: Origin\r\n"));
    EXPECT_EQ(hdr_count(&p.res, "Content-Encoding"), 0);
    probe_free(&p);
}

/* The application itself says Vary: Accept-Encoding (exactly the derived bytes) before compressing:
 * compression derives no second one, and the application's survives the body's replacement. */
UTEST(hdr_prov, app_vary_accept_encoding_then_compress) {
    Probe p; probe_init(&p);
    ASSERT_EQ(kl_http_response_header(&p.res, "Vary", "Accept-Encoding"), 0);
    ASSERT_EQ(kl_http_response_body_compress(&p.res, &g_ccfg, "hello world", 11), 0);
    EXPECT_EQ(hdr_count(&p.res, "Vary"), 1);
    EXPECT_EQ(hdr_count(&p.res, "Content-Encoding"), 1);
    ASSERT_EQ(kl_http_response_body_compress(&p.res, &g_ccfg, "hello again", 11), 0);
    EXPECT_EQ(hdr_count(&p.res, "Vary"), 1);
    kl_http_response_body_borrow(&p.res, "plain", 5);
    EXPECT_EQ(hdr_count(&p.res, "Vary"), 1);       /* the application's */
    EXPECT_EQ(hdr_count(&p.res, "Content-Encoding"), 0);
    probe_free(&p);
}

/* ... and after compressing: the application's member supersedes the derived one (one line listing
 * Accept-Encoding), and it outlives the compressed body. */
UTEST(hdr_prov, compress_then_app_vary_accept_encoding) {
    Probe p; probe_init(&p);
    ASSERT_EQ(kl_http_response_body_compress(&p.res, &g_ccfg, "hello world", 11), 0);
    ASSERT_EQ(kl_http_response_header(&p.res, "Vary", "accept-encoding, Origin"), 0);
    EXPECT_EQ(hdr_count(&p.res, "Vary"), 1);
    EXPECT_TRUE(hdr_has(&p.res, "Vary: accept-encoding, Origin\r\n"));
    kl_http_response_body_borrow(&p.res, "plain", 5);
    EXPECT_EQ(hdr_count(&p.res, "Vary"), 1);
    EXPECT_TRUE(hdr_has(&p.res, "Vary: accept-encoding, Origin\r\n"));
    EXPECT_EQ(hdr_count(&p.res, "Content-Encoding"), 0);
    probe_free(&p);
}

/* A Vary that does not list the token is added beside the derived member, which keeps its lifetime. */
UTEST(hdr_prov, compress_then_app_vary_origin) {
    Probe p; probe_init(&p);
    ASSERT_EQ(kl_http_response_body_compress(&p.res, &g_ccfg, "hello world", 11), 0);
    ASSERT_EQ(kl_http_response_header(&p.res, "Vary", "Origin"), 0);
    EXPECT_EQ(hdr_count(&p.res, "Vary"), 2);
    ASSERT_EQ(kl_http_response_body_compress(&p.res, &g_ccfg, "hello again", 11), 0);
    EXPECT_EQ(hdr_count(&p.res, "Vary"), 2);
    kl_http_response_body_borrow(&p.res, "plain", 5);
    EXPECT_EQ(hdr_count(&p.res, "Vary"), 1);
    EXPECT_TRUE(hdr_has(&p.res, "Vary: Origin\r\n"));
    probe_free(&p);
}

/* Ownership is not multiplicity: an application field added twice is sent twice, and a derived
 * setter adds no third. */
UTEST(hdr_prov, app_header_twice_then_json) {
    Probe p; probe_init(&p);
    ASSERT_EQ(kl_http_response_header(&p.res, "Content-Type", "text/a"), 0);
    ASSERT_EQ(kl_http_response_header(&p.res, "Content-Type", "text/b"), 0);
    ASSERT_EQ(kl_http_response_json(&p.res, 200, "{}", 2), 0);
    probe_finish(&p, "app_header_twice_then_json");
    int ct = COUNT(&p, "Content-Type");
    probe_free(&p);
    EXPECT_EQ(ct, 2);
}

/* Content-Encoding over a compressed body is refused and changes nothing. */
UTEST(hdr_prov, app_content_encoding_over_compressed_body_refused) {
    Probe p; probe_init(&p);
    ASSERT_EQ(kl_http_response_body_compress(&p.res, &g_ccfg, "hello world", 11), 0);
    size_t hl = p.res.hdr_len;
    int marks = p.res.hdr_derived;
    EXPECT_EQ(kl_http_response_header(&p.res, "content-encoding", "gzip"), -1);
    EXPECT_EQ(p.res.hdr_len, hl);
    EXPECT_EQ(p.res.hdr_derived, marks);
    /* On a plain body it is the application's statement, and accepted. */
    kl_http_response_body_borrow(&p.res, "GZ", 2);
    EXPECT_EQ(kl_http_response_header(&p.res, "Content-Encoding", "gzip"), 0);
    probe_free(&p);
}

/* Framing names are refused in any letter case, and the refusal changes nothing. */
UTEST(hdr_prov, framing_refused_any_case) {
    Probe p; probe_init(&p);
    size_t hl = p.res.hdr_len;
    EXPECT_EQ(kl_http_response_header(&p.res, "content-length", "3"), -1);
    EXPECT_EQ(kl_http_response_header(&p.res, "TRANSFER-ENCODING", "gzip"), -1);
    EXPECT_EQ(p.res.hdr_len, hl);
    EXPECT_EQ(kl_http_response_header(&p.res, "Content-Lengthy", "3"), 0);   /* another name */
    probe_free(&p);
}

/* SSE defers to an application Cache-Control as to a Content-Type. */
UTEST(hdr_prov, app_cache_control_then_sse) {
    Probe p; probe_init(&p);
    ASSERT_EQ(kl_http_response_header(&p.res, "Cache-Control", "no-store"), 0);
    KlHttpSse sse;
    ASSERT_EQ(kl_http_sse_begin(&p.res, &sse), 0);
    probe_finish(&p, "app_cache_control_then_sse");
    char v[64];
    int cc = COUNT(&p, "Cache-Control"), ct = COUNT(&p, "Content-Type");
    field(&p, "Cache-Control", v, sizeof v);
    probe_free(&p);
    EXPECT_EQ(cc, 1);
    EXPECT_STREQ(v, "no-store");
    EXPECT_EQ(ct, 1);
}

/* Compression that does not shrink the body, and an empty one, are plain bodies: no derived line of
 * the previous body is left. */
static KlCompress *pc_factory_expand(KlCompressCtx *ctx, KlAllocator *alloc);
UTEST(hdr_prov, compress_fallbacks_are_plain) {
    Probe p; probe_init(&p);
    ASSERT_EQ(kl_http_response_body_compress(&p.res, &g_ccfg, "hello world", 11), 0);
    ASSERT_EQ(kl_http_response_body_compress(&p.res, &g_ccfg, "", 0), 0);
    EXPECT_EQ(hdr_count(&p.res, "Content-Encoding"), 0);
    EXPECT_EQ(hdr_count(&p.res, "Vary"), 0);
    ASSERT_EQ(kl_http_response_json(&p.res, 200, "{}", 2), 0);
    KlCompressConfig ex = { NULL, pc_factory_expand, NULL };
    ASSERT_EQ(kl_http_response_body_compress(&p.res, &ex, "ab", 2), 0);
    EXPECT_EQ(hdr_count(&p.res, "Content-Type"), 0);
    EXPECT_EQ(hdr_count(&p.res, "Content-Encoding"), 0);
    EXPECT_EQ(p.res.hdr_derived, 0);
    probe_free(&p);
}

/* A file body derives nothing: the json Content-Type goes. */
UTEST(hdr_prov, json_then_file) {
    char path[96];
    int fd = hd_file(path, sizeof path, "0123");
    ASSERT_TRUE(fd >= 0);
    Probe p; probe_init(&p);
    ASSERT_EQ(kl_http_response_json(&p.res, 200, "{}", 2), 0);
    kl_http_response_file(&p.res, fd, 4);
    probe_finish(&p, "json_then_file");
    int ct = COUNT(&p, "Content-Type");
    probe_free(&p);
    remove(path);
    EXPECT_EQ(ct, 0);
}

/* ── A -1 preserves the configuration (failing allocator at every step) ──────────────────────────────── */

/* Fails every allocation once `left` successful ones have been made (left < 0: never fails). */
typedef struct { KlAllocator base; int left; } CountAlloc;
static void *ca_malloc(void *ctx, size_t n) {
    CountAlloc *c = ctx;
    if (c->left == 0) return NULL;
    if (c->left > 0) c->left--;
    return malloc(n);
}
static void *ca_realloc(void *ctx, void *p, size_t o, size_t n) {
    CountAlloc *c = ctx; (void)o;
    if (c->left == 0) return NULL;
    if (c->left > 0) c->left--;
    return realloc(p, n);
}
static void ca_free(void *ctx, void *p, size_t n) { (void)ctx; (void)n; free(p); }
static KlAllocator *ca_init(CountAlloc *c) {
    c->base.malloc = ca_malloc; c->base.realloc = ca_realloc; c->base.free = ca_free;
    c->base.ctx = c; c->left = -1;
    return &c->base;
}

static int g_pc_factory_fail, g_pc_compress_fail;
static KlCompress *pc_factory_failing(KlCompressCtx *ctx, KlAllocator *alloc) {
    if (g_pc_factory_fail) return NULL;
    KlCompress *c = pc_factory(ctx, alloc);
    return c;
}
static int pc_compress_failing(KlCompress *self, const char *in, size_t in_len, char **out,
                               size_t *out_len, KlAllocator *alloc) {
    if (g_pc_compress_fail) return -1;
    return pc_compress(self, in, in_len, out, out_len, alloc);
}
static KlCompress *pc_factory_codec_fail(KlCompressCtx *ctx, KlAllocator *alloc) {
    KlCompress *c = pc_factory(ctx, alloc);
    c->compress = pc_compress_failing;
    return c;
}
static KlCompress *pc_factory_expand_impl(void);
static KlCompress *pc_factory_expand(KlCompressCtx *ctx, KlAllocator *alloc) {
    (void)ctx; (void)alloc;
    return pc_factory_expand_impl();
}
static int pc_compress_expand(KlCompress *self, const char *in, size_t in_len, char **out,
                              size_t *out_len, KlAllocator *alloc) {
    (void)self; (void)in;
    *out = kl_malloc(alloc, in_len + 8);
    if (!*out) return -1;
    memset(*out, 'X', in_len + 8);
    *out_len = in_len + 8;
    return 0;
}
static KlCompress *pc_factory_expand_impl(void) {
    pc_factory(NULL, NULL);
    g_pc.base.compress = pc_compress_expand;
    return &g_pc.base;
}

typedef struct {
    int status, derived, mode, fd, fd_open;
    size_t hdr_len, body_len, owned_size;
    const char *body;
    char *owned;
    char hdr[4096];
} Snap;

static void snap(const KlHttpResponse *r, Snap *s) {
    memset(s, 0, sizeof *s);
    s->status = r->status; s->derived = r->hdr_derived; s->mode = (int)r->body_mode;
    s->fd = r->file_fd; s->fd_open = hd_fd_open(r->file_fd);
    s->hdr_len = r->hdr_len; s->body_len = r->body_len; s->owned_size = r->body_owned_size;
    s->body = r->body; s->owned = r->body_owned;
    memcpy(s->hdr, r->hdr_buf, r->hdr_len < sizeof s->hdr ? r->hdr_len : sizeof s->hdr);
}

static int same(const KlHttpResponse *r, const Snap *s) {
    Snap now;
    snap(r, &now);
    return now.status == s->status && now.derived == s->derived && now.mode == s->mode &&
           now.fd == s->fd && now.fd_open == s->fd_open && now.hdr_len == s->hdr_len &&
           now.body_len == s->body_len && now.owned_size == s->owned_size && now.body == s->body &&
           now.owned == s->owned && memcmp(now.hdr, s->hdr, s->hdr_len) == 0;
}

/* The previous configuration: 0 a compressed (owned) body with its derived Content-Encoding and
 * Vary; 1 a file body (an open descriptor) after json; 2 a json body; each beside an application
 * header, with the header block exactly full, so any line added needs the buffer to grow. */
static char g_prep_file[96];
static int prepare(KlHttpResponse *r, KlAllocator *a, int prev, int *fd_out) {
    *fd_out = -1;
    if (kl_http_response_init(r, a) != 0) return -1;
    r->status = 201;
    if (kl_http_response_header(r, "X-Keep", "1") != 0) return -1;
    if (prev == 0 && kl_http_response_body_compress(r, &g_ccfg, "hello world", 11) != 0) return -1;
    if (prev == 1) {
        int fd = hd_file(g_prep_file, sizeof g_prep_file, "");
        if (fd < 0) return -1;
        if (kl_http_response_json(r, 202, "{}", 2) != 0) return -1;
        kl_http_response_file(r, fd, 0);
        *fd_out = fd;
    }
    if (prev == 2 && kl_http_response_json(r, 202, "{\"a\":1}", 7) != 0) return -1;
    r->status = 201;
    char pad[1024];
    size_t want = r->hdr_cap - r->hdr_len - 9;   /* "X-Pad: " and "\r\n" */
    if (want >= sizeof pad) return -1;
    memset(pad, 'p', want);
    pad[want] = '\0';
    if (kl_http_response_header(r, "X-Pad", pad) != 0) return -1;
    return r->hdr_cap == r->hdr_len ? 0 : -1;
}

enum { OP_JSON, OP_ERROR, OP_HDR_CT, OP_HDR_VARY, OP_COPY, OP_COMPRESS, OP_COMPRESS_FACTORY,
       OP_COMPRESS_CODEC, OP_N };

static int run_op(KlHttpResponse *r, int op) {
    KlCompressConfig failing = { NULL, pc_factory_failing, NULL };
    switch (op) {
    case OP_JSON:    return kl_http_response_json(r, 404, "{\"e\":1}", 7);
    case OP_ERROR:   return kl_http_response_error(r, 503, "busy");
    case OP_HDR_CT:  return kl_http_response_header(r, "Content-Type", "application/x-app");
    case OP_HDR_VARY: return kl_http_response_header(r, "Vary", "Accept-Encoding");
    case OP_COPY:    return kl_http_response_body_copy(r, "copied", 6);
    case OP_COMPRESS: return kl_http_response_body_compress(r, &g_ccfg, "zzzzzzzzzzzz", 12);
    case OP_COMPRESS_FACTORY:
        g_pc_factory_fail = 1;
        { int rc = kl_http_response_body_compress(r, &failing, "zzzzzzzzzzzz", 12);
          g_pc_factory_fail = 0; return rc; }
    case OP_COMPRESS_CODEC: {
        KlCompressConfig cf = { NULL, pc_factory_codec_fail, NULL };
        g_pc_compress_fail = 1;
        int rc = kl_http_response_body_compress(r, &cf, "zzzzzzzzzzzz", 12);
        g_pc_compress_fail = 0;
        return rc;
    }
    default: return -1;
    }
}

/* Every operation, from every previous configuration, failing at each of its allocations in turn
 * (and through a failing compression session and codec): -1 leaves the status, the header lines
 * and which are derived, the body mode, the body, the owned body and the file descriptor (still
 * open) exactly as they were. The loop ends at the first budget the operation succeeds with. */
UTEST(hdr_atomic, every_failure_point_keeps_the_configuration) {
    int failures = 0;
    for (int prev = 0; prev < 3; prev++) {
        for (int op = 0; op < OP_N; op++) {
            int succeeded = 0;
            for (int budget = 0; budget < 16; budget++) {
                CountAlloc ca;
                KlAllocator *a = ca_init(&ca);
                KlHttpResponse r;
                int fd;
                ASSERT_EQ(prepare(&r, a, prev, &fd), 0);
                Snap before;
                snap(&r, &before);
                ca.left = budget;
                int rc = run_op(&r, op);
                ca.left = -1;
                if (rc == 0) {
                    succeeded = 1;
                    kl_http_response_free(&r);
                    if (prev == 1) remove(g_prep_file);
                    break;
                }
                failures++;
                if (!same(&r, &before))
                    printf("changed: prev %d op %d budget %d\n", prev, op, budget);
                EXPECT_TRUE(same(&r, &before));
                kl_http_response_free(&r);
                if (prev == 1) remove(g_prep_file);
                if (op == OP_COMPRESS_FACTORY || op == OP_COMPRESS_CODEC) break;   /* not budgeted */
            }
            /* Every budgeted operation succeeds once its allocations are allowed: the loop reached
             * every one of its failure points. */
            if (op != OP_COMPRESS_FACTORY && op != OP_COMPRESS_CODEC) EXPECT_TRUE(succeeded);
        }
    }
    EXPECT_GE(failures, 3 * 6);
}

/* A begin that fails at its derived headers' room changes nothing. */
UTEST(hdr_atomic, begin_header_room_failure_keeps_the_configuration) {
    for (int which = 0; which < 2; which++) {
        CountAlloc ca;
        KlAllocator *a = ca_init(&ca);
        KlHttpResponse r;
        ASSERT_EQ(kl_http_response_init(&r, a), 0);
        ASSERT_EQ(kl_http_response_header(&r, "X-Keep", "1"), 0);
        char pad[1024];
        size_t want = r.hdr_cap - r.hdr_len - 9;
        memset(pad, 'p', want); pad[want] = '\0';
        ASSERT_EQ(kl_http_response_header(&r, "X-Pad", pad), 0);
        int sv[2];
        ASSERT_EQ(kl_test_socketpair(sv), 0);
        r.conn_fd = sv[1];
        Snap before;
        snap(&r, &before);
        ca.left = 0;
        int rc;
        if (which == 0) { KlHttpSse sse; rc = kl_http_sse_begin(&r, &sse); }
        else { KlHttpCompressStream cs; rc = kl_http_compress_stream_begin(&r, &g_ccfg, 200, &cs); }
        ca.left = -1;
        EXPECT_EQ(rc, -1);
        EXPECT_TRUE(same(&r, &before));
        EXPECT_EQ(kl_http_response_committed(&r), 0);
        kl_test_closesock(sv[0]);
        kl_test_closesock(sv[1]);
        r.conn_fd = KL_INVALID_SOCKET;
        kl_http_response_free(&r);
    }
}

/* The begins at every allocation budget, from a header block exactly full and from one with room for
 * the derived lines only (so the begin's own Transfer-Encoding is the line that needs the buffer to
 * grow, after its derive succeeded). A begin that fails with nothing out keeps the status, the
 * header lines and the marks (its body mode becomes a stream: "a failed begin", streaming.md); each
 * loop ends with a begin that succeeds. */
static int fill_to(KlHttpResponse *r, size_t room) {
    char pad[2048];
    if (r->hdr_cap - r->hdr_len < room + 9) return -1;
    size_t want = r->hdr_cap - r->hdr_len - room - 9;
    if (want >= sizeof pad) return -1;
    memset(pad, 'p', want);
    pad[want] = '\0';
    if (kl_http_response_header(r, "X-Pad", pad) != 0) return -1;
    return r->hdr_cap - r->hdr_len == room ? 0 : -1;
}
UTEST(hdr_atomic, begins_at_every_budget) {
    /* derived lines: SSE "Content-Type: text/event-stream\r\n" (33) + "Cache-Control: no-cache\r\n"
     * (25); compression "Content-Encoding: x-probe\r\n" (27) + "Vary: Accept-Encoding\r\n" (23) */
    static const size_t room[2][2] = { { 0, 58 }, { 0, 50 } };
    for (int which = 0; which < 2; which++) {
        for (int ri = 0; ri < 2; ri++) {
            int succeeded = 0, failed = 0;
            for (int budget = 0; budget < 32 && !succeeded; budget++) {
                CountAlloc ca;
                KlAllocator *a = ca_init(&ca);
                KlHttpResponse r;
                ASSERT_EQ(kl_http_response_init(&r, a), 0);
                ASSERT_EQ(kl_http_response_header(&r, "Vary", "Origin"), 0);
                ASSERT_EQ(fill_to(&r, room[which][ri]), 0);
                int sv[2];
                ASSERT_EQ(kl_test_socketpair(sv), 0);
                r.conn_fd = sv[1];
                Snap before;
                snap(&r, &before);
                ca.left = budget;
                int rc;
                KlHttpCompressStream cs;
                if (which == 0) { KlHttpSse sse; rc = kl_http_sse_begin(&r, &sse); }
                else rc = kl_http_compress_stream_begin(&r, &g_ccfg, 200, &cs);
                ca.left = -1;
                if (rc == 0) {
                    succeeded = 1;
                    if (which == 1) (void)kl_http_compress_stream_end(&cs);
                } else {
                    failed++;
                    EXPECT_EQ(kl_http_response_committed(&r), 0);
                    Snap after;
                    snap(&r, &after);
                    after.mode = before.mode;   /* a failed begin leaves a stream body mode */
                    EXPECT_TRUE(after.mode == before.mode && after.status == before.status &&
                                after.derived == before.derived && after.hdr_len == before.hdr_len &&
                                memcmp(r.hdr_buf, before.hdr, before.hdr_len) == 0);
                    EXPECT_TRUE(r.body_mode == KL_HTTP_BODY_NONE || r.body_mode == KL_HTTP_BODY_STREAM);
                    /* the fallback carries one Content-Type and none of the begin's lines */
                    ASSERT_EQ(kl_http_response_json(&r, 500, "{}", 2), 0);
                    EXPECT_EQ(hdr_count(&r, "Content-Type"), 1);
                    EXPECT_EQ(hdr_count(&r, "Transfer-Encoding"), 0);
                    EXPECT_EQ(hdr_count(&r, "Vary"), 1);
                    EXPECT_EQ(hdr_count(&r, "Cache-Control"), 0);
                    EXPECT_EQ(hdr_count(&r, "Content-Encoding"), 0);
                }
                kl_test_closesock(sv[0]);
                kl_test_closesock(sv[1]);
                r.conn_fd = KL_INVALID_SOCKET;
                kl_http_response_free(&r);
            }
            EXPECT_TRUE(succeeded);
            EXPECT_GE(failed, 1);
        }
    }
}

/* A codec whose encoding label has CR or LF, or is NULL: -1 and nothing changed (an owned previous
 * body kept). */
static const char *bad_label(KlCompress *self) { (void)self; return "gzip\r\nX-Evil: 1"; }
static const char *null_label(KlCompress *self) { (void)self; return NULL; }
static int g_label_mode;
static KlCompress *label_factory(KlCompressCtx *ctx, KlAllocator *alloc) {
    KlCompress *c = pc_factory(ctx, alloc);
    c->encoding = g_label_mode ? null_label : bad_label;
    return c;
}
UTEST(hdr_atomic, codec_label_bad_or_null) {
    for (int m = 0; m < 2; m++) {
        for (int streamed = 0; streamed < 2; streamed++) {
            KlAllocator a = kl_allocator_default();
            KlHttpResponse r;
            ASSERT_EQ(kl_http_response_init(&r, &a), 0);
            g_label_mode = m;
            KlCompressConfig cf = { NULL, label_factory, NULL };
            if (!streamed) {
                ASSERT_EQ(kl_http_response_body_copy(&r, "owned", 5), 0);
                ASSERT_EQ(kl_http_response_json(&r, 201, "{}", 2), 0);
            }
            Snap before;
            snap(&r, &before);
            int rc;
            if (!streamed) {
                rc = kl_http_response_body_compress(&r, &cf, "hello world", 11);
            } else {
                KlHttpCompressStream cs;
                rc = kl_http_compress_stream_begin(&r, &cf, 200, &cs);
            }
            EXPECT_EQ(rc, -1);
            EXPECT_TRUE(same(&r, &before));
            kl_http_response_free(&r);
        }
    }
}

/* ── A field name with ':' or an empty name is refused (the invariants rely on it) ─── */

/* Was: the line "Content-Type: text/html; x: y" was taken by header() as some other field, but by
 * the derived-line search as a Content-Type, so the next replacement removed the application's line
 * and left a derived one orphaned. */
UTEST(hdr_name, colon_in_name_refused_keeps_i1) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse r;
    ASSERT_EQ(kl_http_response_init(&r, &a), 0);
    ASSERT_EQ(kl_http_response_json(&r, 200, "{}", 2), 0);            /* derived Content-Type */
    size_t hl = r.hdr_len;
    int marks = r.hdr_derived;
    EXPECT_EQ(kl_http_response_header(&r, "Content-Type: text/html; x", "y"), -1);
    EXPECT_EQ(r.hdr_len, hl);
    EXPECT_EQ(r.hdr_derived, marks);
    ASSERT_EQ(kl_http_response_json(&r, 200, "{}", 2), 0);
    kl_http_response_body_borrow(&r, "p", 1);
    EXPECT_EQ(hdr_count(&r, "Content-Type"), 0);                      /* the derived one went */
    EXPECT_EQ(r.hdr_derived, 0);
    kl_http_response_free(&r);
}

/* Was: "Content-Encoding: br, x" sidestepped the refusal of Content-Encoding over a compressed body. */
UTEST(hdr_name, colon_in_name_content_encoding_over_compressed_refused) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse r;
    ASSERT_EQ(kl_http_response_init(&r, &a), 0);
    ASSERT_EQ(kl_http_response_body_compress(&r, &g_ccfg, "hello world", 11), 0);
    EXPECT_EQ(kl_http_response_header(&r, "Content-Encoding", "br"), -1);
    EXPECT_EQ(kl_http_response_header(&r, "Content-Encoding: br, x", "y"), -1);
    EXPECT_EQ(hdr_count(&r, "Content-Encoding"), 1);
    kl_http_response_free(&r);
}

UTEST(hdr_name, empty_or_colon_names_refused_others_kept) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse r;
    ASSERT_EQ(kl_http_response_init(&r, &a), 0);
    EXPECT_EQ(kl_http_response_header(&r, "", "v"), -1);
    EXPECT_EQ(kl_http_response_header(&r, ":", "v"), -1);
    EXPECT_EQ(kl_http_response_header(&r, "X:Y", "v"), -1);
    EXPECT_EQ(r.hdr_len, (size_t)0);
    EXPECT_EQ(kl_http_response_header(&r, "X-Ok", "a:b"), 0);         /* ':' in a value is fine */
    EXPECT_EQ(kl_http_response_header(&r, "X Odd", "v"), 0);          /* no other name validation */
    kl_http_response_free(&r);
}

/* Which lines kl_internal_http_response_line_derived classifies as derived: an application Vary: Origin
 * beside the derived Accept-Encoding member is not, nor an application Content-Type; the lines
 * compression derived are. */
UTEST(hdr_prov, line_derived_classification) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse r;
    ASSERT_EQ(kl_http_response_init(&r, &a), 0);
    ASSERT_EQ(kl_http_response_header(&r, "Vary", "Origin"), 0);
    size_t l0 = r.hdr_len;
    ASSERT_EQ(kl_http_response_header(&r, "Content-Type", "text/x"), 0);
    size_t l1 = r.hdr_len;
    ASSERT_EQ(kl_http_response_body_compress(&r, &g_ccfg, "hello world", 11), 0);
    EXPECT_EQ(kl_internal_http_response_line_derived(&r, 0, l0), 0);
    EXPECT_EQ(kl_internal_http_response_line_derived(&r, l0, l1 - l0), 0);
    size_t i = l1, n = 0;
    while (i < r.hdr_len) {
        size_t e = i;
        while (e < r.hdr_len && r.hdr_buf[e] != '\n') e++;
        e++;
        EXPECT_EQ(kl_internal_http_response_line_derived(&r, i, e - i), 1);
        n++;
        i = e;
    }
    EXPECT_EQ(n, (size_t)2);
    EXPECT_EQ(kl_internal_http_response_line_derived(&r, r.hdr_len + 1, 0), 0);
    kl_http_response_free(&r);
    EXPECT_EQ(kl_internal_http_response_derive(&r, NULL), -1);                 /* released */
    EXPECT_EQ(kl_internal_http_response_header_framework(&r, "a", "b"), -1);
}

/* keep-alive reuse clears the marks with the lines. */
UTEST(hdr_prov, reset_clears_marks) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse r;
    ASSERT_EQ(kl_http_response_init(&r, &a), 0);
    ASSERT_EQ(kl_http_response_body_compress(&r, &g_ccfg, "hello world", 11), 0);
    ASSERT_EQ(kl_http_response_json(&r, 200, "{}", 2), 0);
    EXPECT_EQ(r.hdr_derived, KL_HDR_DRV_CT);
    kl_http_response_reset(&r);
    EXPECT_EQ(r.hdr_derived, 0);
    EXPECT_EQ(r.hdr_len, (size_t)0);
    ASSERT_EQ(kl_http_response_header(&r, "Content-Type", "text/x"), 0);
    ASSERT_EQ(kl_http_response_json(&r, 200, "{}", 2), 0);
    EXPECT_EQ(hdr_count(&r, "Content-Type"), 1);
    EXPECT_EQ(r.hdr_derived, 0);
    kl_http_response_free(&r);
}

/* ── Begin undo ────────────────────────────────────────────────────────────────────── */

/* A begin with no write target fails with nothing out: the lines it derived are taken back with its
 * own, and a fallback json then carries exactly one Content-Type (and no Cache-Control or
 * Content-Encoding). */
UTEST(hdr_undo, failed_begin_takes_its_derived_lines_back) {
    for (int which = 0; which < 2; which++) {
        KlAllocator a = kl_allocator_default();
        KlHttpResponse r;
        ASSERT_EQ(kl_http_response_init(&r, &a), 0);
        r.conn_fd = KL_INVALID_SOCKET;   /* no write target */
        ASSERT_EQ(kl_http_response_header(&r, "Vary", "Origin"), 0);
        size_t hl = r.hdr_len;
        int rc;
        if (which == 0) { KlHttpSse sse; rc = kl_http_sse_begin(&r, &sse); }
        else { KlHttpCompressStream cs; rc = kl_http_compress_stream_begin(&r, &g_ccfg, 200, &cs); }
        EXPECT_EQ(rc, -1);
        EXPECT_EQ(kl_http_response_committed(&r), 0);
        EXPECT_EQ(r.hdr_len, hl);
        EXPECT_EQ(r.hdr_derived, 0);
        ASSERT_EQ(kl_http_response_json(&r, 500, "{}", 2), 0);
        EXPECT_EQ(hdr_count(&r, "Content-Type"), 1);
        EXPECT_EQ(hdr_count(&r, "Cache-Control"), 0);
        EXPECT_EQ(hdr_count(&r, "Content-Encoding"), 0);
        EXPECT_EQ(hdr_count(&r, "Vary"), 1);
        EXPECT_TRUE(hdr_has(&r, "Vary: Origin\r\n"));
        kl_http_response_free(&r);
    }
}

/* A begun SSE stream keeps its derived lines (the response is committed; nothing can change them). */
UTEST(hdr_undo, begun_stream_keeps_its_lines) {
    Probe p; probe_init(&p);
    KlHttpSse sse;
    ASSERT_EQ(kl_http_sse_begin(&p.res, &sse), 0);
    EXPECT_EQ(p.res.hdr_derived, (KL_HDR_DRV_CT | KL_HDR_DRV_CC));
    EXPECT_EQ(kl_http_response_header(&p.res, "Content-Type", "text/plain"), -1);
    EXPECT_EQ(hdr_count(&p.res, "Content-Type"), 1);
    probe_finish(&p, "begun_stream_keeps_its_lines");
    probe_free(&p);
}

/* ── Router inspection: hdr_buf is the complete configured view ────────────────────── */

static int mw_vary_origin(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    kl_http_response_header(res, "Vary", "Origin");
    return 0;
}
static void h_compress_then_json(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    kl_http_response_body_compress(res, &g_ccfg, "hello world", 11);
    kl_http_response_json(res, 200, "{}", 2);
}
static void h_app_type_then_compress(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    kl_http_response_header(res, "Content-Type", "text/csv");
    kl_http_response_body_compress(res, &g_ccfg, "a,b,c,d,e,f", 11);
}

UTEST(hdr_router, dispatch_shows_the_configured_lines) {
    KlAllocator a = kl_allocator_default();
    KlHttpRouter rt;
    kl_http_router_init(&rt, &a);
    kl_http_router_add(&rt, "GET", "/j", h_compress_then_json, NULL, NULL);
    kl_http_router_add(&rt, "GET", "/c", h_app_type_then_compress, NULL, NULL);
    kl_http_router_use(&rt, "*", "/*", mw_vary_origin, NULL);

    KlHttpRequest q;
    memset(&q, 0, sizeof q);
    q.method = "GET"; q.method_len = 3; q.path = "/j"; q.path_len = 2;
    KlHttpResponse r;
    kl_http_response_init(&r, &a);
    ASSERT_EQ(kl_http_router_dispatch_synthetic(&rt, &q, &r, 1), 200);
    EXPECT_EQ(r.hdr_len, strlen("Vary: Origin\r\nContent-Type: application/json\r\n"));
    EXPECT_EQ(memcmp(r.hdr_buf, "Vary: Origin\r\nContent-Type: application/json\r\n", r.hdr_len), 0);
    kl_http_response_free(&r);

    memset(&q, 0, sizeof q);
    q.method = "GET"; q.method_len = 3; q.path = "/c"; q.path_len = 2;
    kl_http_response_init(&r, &a);
    ASSERT_EQ(kl_http_router_dispatch_synthetic(&rt, &q, &r, 1), 200);
    const char *want = "Vary: Origin\r\nContent-Type: text/csv\r\n"
                       "Content-Encoding: x-probe\r\nVary: Accept-Encoding\r\n";
    EXPECT_EQ(r.hdr_len, strlen(want));
    EXPECT_EQ(memcmp(r.hdr_buf, want, r.hdr_len), 0);
    kl_http_response_free(&r);
    kl_http_router_free(&rt);
}

/* ── NULL: every header-ownership entry point refuses a NULL response ─────────────── */

/* The merged NULL contract (kl_internal_http_response_released answers 1 for NULL): each public entry point
 * this contract touches refuses a NULL response without touching it, and so do the internal helpers
 * it added, which are otherwise reached only after that test. */
UTEST(hdr_null, every_entry_point_refuses_a_null_response) {
    EXPECT_EQ(kl_http_response_header(NULL, "Content-Type", "text/plain"), -1);
    EXPECT_EQ(kl_http_response_header(NULL, "Content-Length", "1"), -1);
    EXPECT_EQ(kl_http_response_header(NULL, "Content-Encoding", "gzip"), -1);
    EXPECT_EQ(kl_http_response_header(NULL, "Vary", "Accept-Encoding"), -1);
    EXPECT_EQ(kl_http_response_json(NULL, 200, "{}", 2), -1);
    EXPECT_EQ(kl_http_response_error(NULL, 500, "x"), -1);
    EXPECT_EQ(kl_http_response_body_copy(NULL, "x", 1), -1);
    kl_http_response_body_borrow(NULL, "x", 1);         /* returns without effect */
    kl_http_response_file(NULL, -1, 0);
    EXPECT_EQ(kl_http_response_body_compress(NULL, &g_ccfg, "hello world", 11), -1);
    KlHttpCompressStream cs;
    EXPECT_EQ(kl_http_compress_stream_begin(NULL, &g_ccfg, 200, &cs), -1);
    KlHttpSse sse;
    EXPECT_EQ(kl_http_sse_begin(NULL, &sse), -1);
    const KlHttpDerived d = { .content_type = "text/plain" };
    EXPECT_EQ(kl_internal_http_response_derive(NULL, &d), -1);
    EXPECT_EQ(kl_internal_http_response_derive(NULL, NULL), -1);
    EXPECT_EQ(kl_internal_http_response_app_holds(NULL, KL_HDR_DRV_CT), 0);
    EXPECT_EQ(kl_internal_http_response_line_derived(NULL, 0, 4), 0);
    EXPECT_EQ(kl_internal_http_response_header_framework(NULL, "Transfer-Encoding", "chunked"), -1);
}

/* On a live response the new refusals change nothing, a NULL name or value included. */
UTEST(hdr_null, null_name_or_value_and_framing_change_nothing) {
    Probe p; probe_init(&p);
    ASSERT_EQ(kl_http_response_json(&p.res, 200, "{}", 2), 0);
    size_t hl = p.res.hdr_len;
    int marks = p.res.hdr_derived;
    EXPECT_EQ(kl_http_response_header(&p.res, NULL, "x"), -1);
    EXPECT_EQ(kl_http_response_header(&p.res, "Content-Type", NULL), -1);
    EXPECT_EQ(kl_internal_http_response_header_framework(&p.res, NULL, "x"), -1);
    EXPECT_EQ(kl_internal_http_response_header_framework(&p.res, "X", NULL), -1);
    EXPECT_EQ(p.res.hdr_len, hl);
    EXPECT_EQ(p.res.hdr_derived, marks);
    probe_free(&p);
}

/* ── The application field limit (KL_HTTP_RESPONSE_MAX_HEADERS) ─────────────────────────────── */

/* Add n application fields X-App-<from + i>: the number accepted. */
static int add_app(KlHttpResponse *r, int from, int n) {
    int ok = 0;
    for (int i = 0; i < n; i++) {
        char name[32];
        snprintf(name, sizeof name, "X-App-%02d", from + i);
        if (kl_http_response_header(r, name, "v") == 0) ok++;
    }
    return ok;
}

/* The bound and its reserve: the constants the rest of this suite relies on. */
UTEST(hdr_limit, constants) {
    EXPECT_EQ(KL_HTTP_RESPONSE_MAX_HEADERS, 64);
    EXPECT_EQ(KL_HDR_DERIVED_LINES, 4);
    EXPECT_EQ(KL_HDR_FRAMEWORK_LINES, 1);
    EXPECT_EQ(KL_HDR_MAX_LINES, KL_HTTP_RESPONSE_MAX_HEADERS + 5);
}

/* 64 application fields are accepted; the 65th is refused and changes nothing (the header buffer,
 * its length and capacity, the ownership marks, the status, the body). */
UTEST(hdr_limit, boundary_64_accepted_65_refused) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse r;
    ASSERT_EQ(kl_http_response_init(&r, &a), 0);
    ASSERT_EQ(kl_http_response_status(&r, 201), 0);
    EXPECT_EQ(add_app(&r, 0, 63), 63);
    EXPECT_EQ(kl_internal_http_response_app_fields(&r), 63);
    EXPECT_EQ(kl_http_response_header(&r, "X-App-63", "v"), 0);        /* the 64th */
    EXPECT_EQ(kl_internal_http_response_app_fields(&r), 64);
    Snap before;
    snap(&r, &before);
    size_t cap = r.hdr_cap;
    char *buf = r.hdr_buf;
    EXPECT_EQ(kl_http_response_header(&r, "X-App-64", "v"), -1);       /* the 65th */
    EXPECT_TRUE(same(&r, &before));
    EXPECT_EQ(r.hdr_cap, cap);
    EXPECT_TRUE(r.hdr_buf == buf);
    EXPECT_EQ(kl_internal_http_response_app_fields(&r), 64);
    EXPECT_EQ(kl_internal_http_response_hdr_lines(&r), 64);
    EXPECT_EQ(hdr_count(&r, "X-App-63"), 1);
    EXPECT_EQ(hdr_count(&r, "X-App-64"), 0);
    kl_http_response_free(&r);
}

/* The limit counts lines, not names: the same field added again counts again. */
UTEST(hdr_limit, repeated_fields_each_count) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse r;
    ASSERT_EQ(kl_http_response_init(&r, &a), 0);
    int ok = 0;
    for (int i = 0; i < 62; i++) ok += kl_http_response_header(&r, "Set-Cookie", "a=b") == 0;
    ok += kl_http_response_header(&r, "Vary", "Origin") == 0;
    ok += kl_http_response_header(&r, "Vary", "Origin") == 0;
    EXPECT_EQ(ok, 64);
    EXPECT_EQ(kl_http_response_header(&r, "Set-Cookie", "a=b"), -1);
    EXPECT_EQ(kl_http_response_header(&r, "Vary", "Origin"), -1);
    EXPECT_EQ(hdr_count(&r, "Set-Cookie"), 62);
    EXPECT_EQ(hdr_count(&r, "Vary"), 2);
    kl_http_response_free(&r);
}

/* A full response still takes every body: the derived lines are in the reserve, and replacing the
 * body (with its derived lines) consumes no application capacity. */
UTEST(hdr_limit, derived_lines_fit_beside_a_full_response) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse r;
    ASSERT_EQ(kl_http_response_init(&r, &a), 0);
    ASSERT_EQ(add_app(&r, 0, 64), 64);
    ASSERT_EQ(kl_http_response_json(&r, 200, "{}", 2), 0);
    EXPECT_EQ(hdr_count(&r, "Content-Type"), 1);
    ASSERT_EQ(kl_http_response_error(&r, 500, "boom"), 0);
    EXPECT_EQ(hdr_count(&r, "Content-Type"), 1);
    ASSERT_EQ(kl_http_response_body_compress(&r, &g_ccfg, "hello world", 11), 0);
    EXPECT_EQ(hdr_count(&r, "Content-Encoding"), 1);
    EXPECT_EQ(hdr_count(&r, "Vary"), 1);
    EXPECT_EQ(hdr_count(&r, "Content-Type"), 0);
    kl_http_response_body_borrow(&r, "plain", 5);
    EXPECT_EQ(hdr_count(&r, "Content-Encoding"), 0);
    ASSERT_EQ(kl_http_response_json(&r, 200, "{}", 2), 0);
    EXPECT_EQ(kl_internal_http_response_app_fields(&r), 64);
    EXPECT_EQ(kl_internal_http_response_hdr_lines(&r), 65);
    EXPECT_EQ(add_app(&r, 64, 1), 0);
    kl_http_response_free(&r);

    /* body replacement below the limit: the 64th application field is still accepted after it */
    ASSERT_EQ(kl_http_response_init(&r, &a), 0);
    ASSERT_EQ(add_app(&r, 0, 63), 63);
    for (int i = 0; i < 8; i++) {
        ASSERT_EQ(kl_http_response_json(&r, 200, "{}", 2), 0);
        ASSERT_EQ(kl_http_response_body_compress(&r, &g_ccfg, "hello world", 11), 0);
        ASSERT_EQ(kl_http_response_error(&r, 404, "x"), 0);
    }
    EXPECT_EQ(kl_internal_http_response_app_fields(&r), 63);
    EXPECT_EQ(add_app(&r, 63, 2), 1);
    kl_http_response_free(&r);
}

/* The streams' derived lines and the HTTP/1.1 begin's Transfer-Encoding fit too, and every line
 * reaches the wire. */
UTEST(hdr_limit, begins_beside_a_full_response) {
    for (int which = 0; which < 2; which++) {
        Probe p; probe_init(&p);
        ASSERT_EQ(add_app(&p.res, 0, 64), 64);
        KlHttpSse sse;
        KlHttpCompressStream cs;
        if (which == 0) ASSERT_EQ(kl_http_sse_begin(&p.res, &sse), 0);
        else ASSERT_EQ(kl_http_compress_stream_begin(&p.res, &g_ccfg, 200, &cs), 0);
        EXPECT_EQ(kl_internal_http_response_app_fields(&p.res), 64);
        EXPECT_EQ(kl_internal_http_response_hdr_lines(&p.res), 64 + 2 + 1);
        if (which == 1) (void)kl_http_compress_stream_end(&cs);
        probe_finish(&p, which == 0 ? "limit_sse_begin" : "limit_compress_stream_begin");
        int apps = 0;
        for (int i = 0; i < 64; i++) {
            char name[32];
            snprintf(name, sizeof name, "X-App-%02d", i);
            apps += COUNT(&p, name);
        }
        EXPECT_EQ(apps, 64);
        EXPECT_EQ(COUNT(&p, "Transfer-Encoding"), 1);
        if (which == 0) {
            EXPECT_EQ(COUNT(&p, "Content-Type"), 1);
            EXPECT_EQ(COUNT(&p, "Cache-Control"), 1);
        } else {
            EXPECT_EQ(COUNT(&p, "Content-Encoding"), 1);
            EXPECT_EQ(COUNT(&p, "Vary"), 1);
        }
        probe_free(&p);
    }
}

/* The reserve covers the worst block: 64 application lines, every derived field at once (white-box:
 * no single setter derives all four), and the begin's framing line. The block then holds exactly
 * KL_HDR_MAX_LINES lines: the runtime side of the compile-time checks in http_response.c. */
UTEST(hdr_limit, reserve_covers_the_largest_block) {
    Probe p; probe_init(&p);
    ASSERT_EQ(add_app(&p.res, 0, 64), 64);
    const KlHttpDerived d = { .content_type = "text/x", .content_encoding = "x-probe",
                              .vary_accept_encoding = 1, .cache_control = "no-store" };
    ASSERT_EQ(kl_internal_http_response_derive(&p.res, &d), 0);
    EXPECT_EQ(p.res.hdr_derived, KL_HDR_DRV_ALL);
    KlHttpResponseWriteFn w;
    void *wc;
    ASSERT_EQ(kl_http_response_begin_stream(&p.res, 200, &w, &wc), 0);
    EXPECT_EQ(kl_internal_http_response_hdr_lines(&p.res), KL_HDR_MAX_LINES);
    EXPECT_EQ(kl_internal_http_response_app_fields(&p.res), KL_HTTP_RESPONSE_MAX_HEADERS);
    /* a framing field is written once at most, and only a framing field */
    EXPECT_EQ(kl_internal_http_response_header_framework(&p.res, "Transfer-Encoding", "chunked"), -1);
    EXPECT_EQ(kl_internal_http_response_header_framework(&p.res, "X-Other", "1"), -1);
    EXPECT_EQ(kl_internal_http_response_hdr_lines(&p.res), KL_HDR_MAX_LINES);
    probe_finish(&p, "limit_largest_block");
    EXPECT_EQ(COUNT(&p, "Transfer-Encoding"), 1);
    EXPECT_EQ(COUNT(&p, "Cache-Control"), 1);
    probe_free(&p);
}

/* An application value that would supersede a derived line counts as one more field: at the limit it
 * is refused and the derived line stays; below it, it takes the derived line's place. */
UTEST(hdr_limit, supersede_at_and_below_the_limit) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse r;
    /* at the limit: Content-Type over json, Vary: Accept-Encoding over compression, Cache-Control
     * over a derived one (white-box derive: SSE, its only setter, begins the stream) */
    for (int which = 0; which < 3; which++) {
        ASSERT_EQ(kl_http_response_init(&r, &a), 0);
        ASSERT_EQ(add_app(&r, 0, 64), 64);
        const KlHttpDerived dcc = { .cache_control = "no-cache" };
        if (which == 0) ASSERT_EQ(kl_http_response_json(&r, 200, "{}", 2), 0);
        else if (which == 1) ASSERT_EQ(kl_http_response_body_compress(&r, &g_ccfg, "hello world", 11), 0);
        else ASSERT_EQ(kl_internal_http_response_derive(&r, &dcc), 0);
        Snap before;
        snap(&r, &before);
        int rc = which == 0 ? kl_http_response_header(&r, "Content-Type", "text/x")
               : which == 1 ? kl_http_response_header(&r, "Vary", "Accept-Encoding")
                            : kl_http_response_header(&r, "Cache-Control", "max-age=1");
        EXPECT_EQ(rc, -1);
        EXPECT_TRUE(same(&r, &before));
        EXPECT_EQ(r.hdr_derived, before.derived);
        kl_http_response_free(&r);
    }
    /* below: 63 application fields, then the supersede is the 64th */
    ASSERT_EQ(kl_http_response_init(&r, &a), 0);
    ASSERT_EQ(add_app(&r, 0, 63), 63);
    ASSERT_EQ(kl_http_response_json(&r, 200, "{}", 2), 0);
    EXPECT_EQ(kl_http_response_header(&r, "Content-Type", "text/x"), 0);
    EXPECT_EQ((r.hdr_derived & KL_HDR_DRV_CT), 0);
    EXPECT_EQ(hdr_count(&r, "Content-Type"), 1);
    EXPECT_TRUE(hdr_has(&r, "Content-Type: text/x\r\n"));
    EXPECT_EQ(kl_internal_http_response_app_fields(&r), 64);
    EXPECT_EQ(kl_internal_http_response_hdr_lines(&r), 64);
    EXPECT_EQ(add_app(&r, 63, 1), 0);
    /* a later derived setter defers to it and adds nothing */
    ASSERT_EQ(kl_http_response_error(&r, 500, "x"), 0);
    EXPECT_EQ(kl_internal_http_response_hdr_lines(&r), 64);
    kl_http_response_free(&r);
}

/* At the limit the other refusals keep their meaning and change nothing either. */
UTEST(hdr_limit, other_refusals_at_the_limit) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse r;
    ASSERT_EQ(kl_http_response_init(&r, &a), 0);
    ASSERT_EQ(add_app(&r, 0, 64), 64);
    ASSERT_EQ(kl_http_response_body_compress(&r, &g_ccfg, "hello world", 11), 0);
    Snap before;
    snap(&r, &before);
    EXPECT_EQ(kl_http_response_header(&r, "Content-Length", "5"), -1);
    EXPECT_EQ(kl_http_response_header(&r, "Transfer-Encoding", "chunked"), -1);
    EXPECT_EQ(kl_http_response_header(&r, "Content-Encoding", "gzip"), -1);
    EXPECT_EQ(kl_http_response_header(&r, "X-Bad", "a\r\nb"), -1);
    EXPECT_EQ(kl_http_response_header(&r, "", "x"), -1);
    EXPECT_TRUE(same(&r, &before));
    kl_http_response_free(&r);
}

/* An allocation failure in header() is refused with nothing changed, below the limit; at the limit
 * the call is refused before any allocation is tried. */
UTEST(hdr_limit, allocation_failure_refused_unchanged) {
    CountAlloc ca;
    KlAllocator *a = ca_init(&ca);
    KlHttpResponse r;
    ASSERT_EQ(kl_http_response_init(&r, a), 0);
    ASSERT_EQ(add_app(&r, 0, 10), 10);
    ASSERT_EQ(fill_to(&r, 0), 0);                     /* exactly full: the next line must grow it */
    int apps = kl_internal_http_response_app_fields(&r);
    Snap before;
    snap(&r, &before);
    ca.left = 0;
    EXPECT_EQ(kl_http_response_header(&r, "X-More", "v"), -1);
    EXPECT_TRUE(same(&r, &before));
    EXPECT_EQ(kl_internal_http_response_app_fields(&r), apps);
    ca.left = -1;
    EXPECT_EQ(kl_http_response_header(&r, "X-More", "v"), 0);
    EXPECT_EQ(kl_internal_http_response_app_fields(&r), apps + 1);
    ASSERT_EQ(add_app(&r, 100, 64 - apps - 1), 64 - apps - 1);
    EXPECT_EQ(kl_internal_http_response_app_fields(&r), 64);
    ca.left = 0;                                       /* any allocation would fail */
    snap(&r, &before);
    EXPECT_EQ(kl_http_response_header(&r, "X-Over", "v"), -1);
    EXPECT_TRUE(same(&r, &before));
    ca.left = -1;
    kl_http_response_free(&r);
}

/* Keep-alive reuse starts the count again. */
UTEST(hdr_limit, reset_clears_the_count) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse r;
    ASSERT_EQ(kl_http_response_init(&r, &a), 0);
    ASSERT_EQ(add_app(&r, 0, 64), 64);
    ASSERT_EQ(kl_http_response_json(&r, 200, "{}", 2), 0);
    EXPECT_EQ(add_app(&r, 64, 1), 0);
    kl_http_response_reset(&r);
    EXPECT_EQ(kl_internal_http_response_app_fields(&r), 0);
    EXPECT_EQ(add_app(&r, 0, 64), 64);
    EXPECT_EQ(add_app(&r, 64, 1), 0);
    kl_http_response_free(&r);
    EXPECT_EQ(kl_internal_http_response_app_fields(&r), 0);     /* released */
    kl_http_response_reset(&r);                       /* allocated again */
    EXPECT_EQ(add_app(&r, 0, 65), 64);
    kl_http_response_free(&r);
}

/* HTTP/1.1 wire: 70 attempts and a json body: 6 refused, and the head carries exactly the 64
 * accepted fields, the derived Content-Type and the framing (Content-Length, Connection). */
UTEST(hdr_limit, h1_wire_carries_exactly_what_was_accepted) {
    Probe p; probe_init(&p);
    int refused = 0;
    for (int i = 0; i < 70; i++) {
        char name[32];
        snprintf(name, sizeof name, "X-App-%02d", i);
        refused += kl_http_response_header(&p.res, name, "v") < 0;
    }
    EXPECT_EQ(refused, 6);
    ASSERT_EQ(kl_http_response_json(&p.res, 201, "{}", 2), 0);
    probe_finish(&p, "limit_h1_wire");
    int apps = 0, lines = 0;
    for (int i = 0; i < 70; i++) {
        char name[32];
        snprintf(name, sizeof name, "X-App-%02d", i);
        int c = COUNT(&p, name);
        if (i < 64) EXPECT_EQ(c, 1);
        else EXPECT_EQ(c, 0);
        apps += c;
    }
    for (const char *s = strstr(p.wire, "\r\n"); s && s < p.wire + p.head_len - 4; s = strstr(s + 2, "\r\n"))
        lines++;
    EXPECT_EQ(apps, 64);
    EXPECT_EQ(COUNT(&p, "Content-Type"), 1);
    EXPECT_EQ(COUNT(&p, "Content-Length"), 1);
    EXPECT_EQ(strncmp(p.wire, "HTTP/1.1 201", 12), 0);
    EXPECT_EQ(lines, 64 + 1 + 1 + 1);                 /* + Content-Type, Content-Length, Connection */
    probe_free(&p);
}

UTEST_MAIN()
