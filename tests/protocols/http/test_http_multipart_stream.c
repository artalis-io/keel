#include "utest.h"
#include <keel/keel.h>
#include <keel/http_body_reader_multipart.h>
#include "http_body_reader_multipart_internal.h"   /* white-box: parser work counter */
#include <stdint.h>  /* SIZE_MAX */
#include <stdio.h>   /* fprintf */
#include <stdlib.h>  /* abort */
#include <string.h>

/*
 * Streaming multipart parser tests.
 *
 * The parser is pull-shaped:
 *   on_data appends bytes to an internal buffer;
 *   kl_http_multipart_next returns one event per call.
 *
 * Most tests feed the body in a single on_data call and drive
 * kl_http_multipart_next to completion, asserting on the event sequence
 * and per-part metadata/bytes. A few tests slice the body across
 * multiple on_data calls to exercise cross-chunk delimiter handling
 * and NEED_DATA back-pressure.
 *
 * All test-side allocations go through the keel allocator API so that
 * sanitizer accounting matches what the production code uses. Naked
 * malloc/realloc/free are intentionally absent from this file.
 */

/* ── Fixtures ──────────────────────────────────────────────────────── */

static KlHttpRequest make_mp_request(const char *content_type) {
    KlHttpRequest req = {0};
    req.method = "POST";
    req.method_len = 4;
    req.path = "/upload";
    req.path_len = 7;
    req.headers[0].name = "Content-Type";
    req.headers[0].name_len = 12;
    req.headers[0].value = content_type;
    req.headers[0].value_len = strlen(content_type);
    req.num_headers = 1;
    return req;
}

/* In-memory collector for one part. body_cap is tracked because kl_free
 * needs the original allocation size; the NUL byte is part of the cap. */
typedef struct {
    char  *name;       size_t name_len;
    char  *filename;   size_t filename_len;
    char  *ctype;      size_t ctype_len;
    char  *body;       size_t body_len;
    size_t body_cap;
} CollectedPart;

typedef struct {
    KlAllocator   *alloc;
    CollectedPart *parts;
    int            count;
    int            cap;
    KlHttpMultipartEvent last_event;
    KlHttpMultipartErrorCode last_error;
} Collector;

/* Abort on alloc failure: test code can't recover meaningfully and
 * silent NULL returns hide bugs. */
static void mp_test_oom(void) {
    fprintf(stderr, "test fixture allocation failure\n");
    abort();
}

static void collector_init(Collector *c, KlAllocator *a) {
    memset(c, 0, sizeof(*c));
    c->alloc = a;
}

static char *xdup(KlAllocator *a, const char *s, size_t n) {
    if (!s) return NULL;
    char *d = kl_malloc(a, n + 1);
    if (!d) mp_test_oom();
    if (n > 0) memcpy(d, s, n);
    d[n] = '\0';
    return d;
}

static void xfree(KlAllocator *a, char *p, size_t n) {
    if (p) kl_free(a, p, n + 1);  /* +1 for the NUL */
}

static void collector_add_part(Collector *c, const KlHttpMultipartPartMeta *m) {
    if (c->count >= c->cap) {
        int    nc       = c->cap ? c->cap * 2 : 4;
        size_t old_sz   = (size_t)c->cap * sizeof(*c->parts);
        size_t new_sz   = (size_t)nc     * sizeof(*c->parts);
        CollectedPart *np = kl_realloc(c->alloc, c->parts, old_sz, new_sz);
        if (!np) mp_test_oom();
        c->parts = np;
        c->cap   = nc;
    }
    CollectedPart *p = &c->parts[c->count++];
    memset(p, 0, sizeof(*p));
    if (m) {
        p->name         = xdup(c->alloc, m->name, m->name_len);
        p->name_len     = m->name_len;
        p->filename     = xdup(c->alloc, m->filename, m->filename_len);
        p->filename_len = m->filename_len;
        p->ctype        = xdup(c->alloc, m->content_type, m->content_type_len);
        p->ctype_len    = m->content_type_len;
    }
}

static void collector_append_body(Collector *c, const char *data, size_t n) {
    if (c->count == 0) return;
    CollectedPart *p = &c->parts[c->count - 1];
    size_t need = p->body_len + n + 1;
    if (need > p->body_cap) {
        size_t nc = p->body_cap ? p->body_cap : need;
        while (nc < need) nc *= 2;
        char *nb = kl_realloc(c->alloc, p->body, p->body_cap, nc);
        if (!nb) mp_test_oom();
        p->body     = nb;
        p->body_cap = nc;
    }
    memcpy(p->body + p->body_len, data, n);
    p->body_len += n;
    p->body[p->body_len] = '\0';
}

static void collector_free(Collector *c) {
    for (int i = 0; i < c->count; i++) {
        CollectedPart *p = &c->parts[i];
        xfree(c->alloc, p->name,     p->name_len);
        xfree(c->alloc, p->filename, p->filename_len);
        xfree(c->alloc, p->ctype,    p->ctype_len);
        if (p->body)
            kl_free(c->alloc, p->body, p->body_cap);
    }
    if (c->parts)
        kl_free(c->alloc, c->parts, (size_t)c->cap * sizeof(*c->parts));
    memset(c, 0, sizeof(*c));
}

/*
 * Drive the iterator until DONE or ERROR. Assumes the entire body has
 * been fed via on_data before calling, so NEED_DATA implies a malformed
 * truncation (treated as error).
 */
static void collect_eager(KlHttpBodyReader *br, Collector *c) {
    for (;;) {
        KlHttpMultipartPartMeta meta;
        const char *data = NULL;
        size_t      data_len = 0;
        KlHttpMultipartEvent e = kl_http_multipart_next(br, &meta, &data, &data_len);
        c->last_event = e;
        switch (e) {
        case KL_HTTP_MP_EVT_PART_BEGIN:
            collector_add_part(c, &meta);
            break;
        case KL_HTTP_MP_EVT_PART_DATA:
            collector_append_body(c, data, data_len);
            break;
        case KL_HTTP_MP_EVT_PART_END:
            break;
        case KL_HTTP_MP_EVT_DONE:
            return;
        case KL_HTTP_MP_EVT_NEED_DATA:
            /* Treat unexpected NEED_DATA after a full feed as error. */
            c->last_error = kl_http_multipart_last_error(br);
            return;
        case KL_HTTP_MP_EVT_ERROR:
            c->last_error = kl_http_multipart_last_error(br);
            return;
        }
    }
}

/* ── Factory-level rejection ──────────────────────────────────────── */

UTEST(mp, reject_non_multipart_content_type) {
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = make_mp_request("application/json");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);
    ASSERT_TRUE(br == NULL);
}

UTEST(mp, reject_missing_boundary) {
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = make_mp_request("multipart/form-data");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);
    ASSERT_TRUE(br == NULL);
}

UTEST(mp, reject_oversized_boundary) {
    KlAllocator a = kl_allocator_default();
    /* 71-byte boundary → over RFC 2046's 70 limit */
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; boundary="
        "01234567890123456789012345678901234567890123456789"
        "012345678901234567890");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);
    ASSERT_TRUE(br == NULL);
}

UTEST(mp, accept_quoted_boundary) {
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; boundary=\"qb123\"");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);
    ASSERT_TRUE(br != NULL);

    const char *body =
        "--qb123\r\n"
        "Content-Disposition: form-data; name=\"x\"\r\n\r\n"
        "value\r\n"
        "--qb123--\r\n";
    ASSERT_EQ(br->on_data(br, body, strlen(body)), 0);
    br->on_complete(br);

    Collector c; collector_init(&c, &a);
    collect_eager(br, &c);
    ASSERT_EQ(c.last_event, KL_HTTP_MP_EVT_DONE);
    ASSERT_EQ(c.count, 1);
    ASSERT_STREQ(c.parts[0].name, "x");
    ASSERT_STREQ(c.parts[0].body, "value");

    collector_free(&c);
    br->destroy(br);
}

/* ── Happy paths ──────────────────────────────────────────────────── */

UTEST(mp, single_field) {
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; boundary=abc123");

    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);
    ASSERT_TRUE(br != NULL);

    const char *body =
        "--abc123\r\n"
        "Content-Disposition: form-data; name=\"field1\"\r\n"
        "\r\n"
        "value1"
        "\r\n--abc123--\r\n";
    ASSERT_EQ(br->on_data(br, body, strlen(body)), 0);
    br->on_complete(br);

    Collector c; collector_init(&c, &a);
    collect_eager(br, &c);
    ASSERT_EQ(c.last_event, KL_HTTP_MP_EVT_DONE);
    ASSERT_EQ(c.count, 1);
    ASSERT_STREQ(c.parts[0].name, "field1");
    ASSERT_EQ(c.parts[0].body_len, (size_t)6);
    ASSERT_STREQ(c.parts[0].body, "value1");
    ASSERT_TRUE(c.parts[0].filename == NULL);
    ASSERT_TRUE(c.parts[0].ctype == NULL);

    collector_free(&c);
    br->destroy(br);
}

UTEST(mp, two_fields) {
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; boundary=sep");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);

    const char *body =
        "--sep\r\n"
        "Content-Disposition: form-data; name=\"a\"\r\n\r\n"
        "alpha\r\n"
        "--sep\r\n"
        "Content-Disposition: form-data; name=\"b\"\r\n\r\n"
        "beta\r\n"
        "--sep--\r\n";
    ASSERT_EQ(br->on_data(br, body, strlen(body)), 0);
    br->on_complete(br);

    Collector c; collector_init(&c, &a);
    collect_eager(br, &c);
    ASSERT_EQ(c.last_event, KL_HTTP_MP_EVT_DONE);
    ASSERT_EQ(c.count, 2);
    ASSERT_STREQ(c.parts[0].name, "a");
    ASSERT_STREQ(c.parts[0].body, "alpha");
    ASSERT_STREQ(c.parts[1].name, "b");
    ASSERT_STREQ(c.parts[1].body, "beta");

    collector_free(&c);
    br->destroy(br);
}

UTEST(mp, file_upload) {
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; boundary=fileBnd");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);

    const char *body =
        "--fileBnd\r\n"
        "Content-Disposition: form-data; name=\"file\"; filename=\"test.txt\"\r\n"
        "Content-Type: text/plain\r\n"
        "\r\n"
        "file contents here"
        "\r\n--fileBnd--\r\n";
    ASSERT_EQ(br->on_data(br, body, strlen(body)), 0);
    br->on_complete(br);

    Collector c; collector_init(&c, &a);
    collect_eager(br, &c);
    ASSERT_EQ(c.last_event, KL_HTTP_MP_EVT_DONE);
    ASSERT_EQ(c.count, 1);
    ASSERT_STREQ(c.parts[0].name, "file");
    ASSERT_STREQ(c.parts[0].filename, "test.txt");
    ASSERT_STREQ(c.parts[0].ctype, "text/plain");
    ASSERT_STREQ(c.parts[0].body, "file contents here");

    collector_free(&c);
    br->destroy(br);
}

UTEST(mp, binary_body) {
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; boundary=BIN");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);

    /* Build body manually so we can include NUL bytes. */
    const char *prefix =
        "--BIN\r\n"
        "Content-Disposition: form-data; name=\"blob\"; filename=\"f.bin\"\r\n"
        "Content-Type: application/octet-stream\r\n\r\n";
    const char binary[8] = { 0x00, 0xff, 0x10, 0x20, 0x00, 0x7f, 0x80, 0x01 };
    const char *suffix = "\r\n--BIN--\r\n";

    char buf[256];
    size_t off = 0;
    memcpy(buf + off, prefix, strlen(prefix)); off += strlen(prefix);
    memcpy(buf + off, binary, sizeof(binary));  off += sizeof(binary);
    memcpy(buf + off, suffix, strlen(suffix));  off += strlen(suffix);

    ASSERT_EQ(br->on_data(br, buf, off), 0);
    br->on_complete(br);

    Collector c; collector_init(&c, &a);
    collect_eager(br, &c);
    ASSERT_EQ(c.last_event, KL_HTTP_MP_EVT_DONE);
    ASSERT_EQ(c.count, 1);
    ASSERT_EQ(c.parts[0].body_len, (size_t)8);
    ASSERT_EQ(memcmp(c.parts[0].body, binary, 8), 0);

    collector_free(&c);
    br->destroy(br);
}

UTEST(mp, three_fields_with_preamble) {
    /* Some clients prepend an explanatory preamble before the first
     * boundary. The parser must skip it. */
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; boundary=BND");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);

    const char *body =
        "This is the preamble, ignore me.\r\n"
        "--BND\r\n"
        "Content-Disposition: form-data; name=\"one\"\r\n\r\n1\r\n"
        "--BND\r\n"
        "Content-Disposition: form-data; name=\"two\"\r\n\r\n2\r\n"
        "--BND\r\n"
        "Content-Disposition: form-data; name=\"three\"\r\n\r\n3\r\n"
        "--BND--\r\n";
    ASSERT_EQ(br->on_data(br, body, strlen(body)), 0);
    br->on_complete(br);

    Collector c; collector_init(&c, &a);
    collect_eager(br, &c);
    ASSERT_EQ(c.last_event, KL_HTTP_MP_EVT_DONE);
    ASSERT_EQ(c.count, 3);
    ASSERT_STREQ(c.parts[0].body, "1");
    ASSERT_STREQ(c.parts[1].body, "2");
    ASSERT_STREQ(c.parts[2].body, "3");

    collector_free(&c);
    br->destroy(br);
}

/* ── Cross-chunk delivery ─────────────────────────────────────────── */

UTEST(mp, body_byte_by_byte) {
    /* Feed every byte through a separate on_data call. */
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; boundary=BB");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);

    const char *body =
        "--BB\r\n"
        "Content-Disposition: form-data; name=\"x\"\r\n\r\n"
        "hello world"
        "\r\n--BB--\r\n";
    for (size_t i = 0; i < strlen(body); i++)
        ASSERT_EQ(br->on_data(br, body + i, 1), 0);
    br->on_complete(br);

    Collector c; collector_init(&c, &a);
    collect_eager(br, &c);
    ASSERT_EQ(c.last_event, KL_HTTP_MP_EVT_DONE);
    ASSERT_EQ(c.count, 1);
    ASSERT_STREQ(c.parts[0].body, "hello world");

    collector_free(&c);
    br->destroy(br);
}

UTEST(mp, delimiter_split_across_chunks) {
    /* Carefully fragment so the boundary sequence is split between two
     * on_data calls: the parser must keep the trailing potential-
     * boundary prefix and not flush it as PART_DATA. */
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; boundary=XYZ");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);

    const char *part_a =
        "--XYZ\r\n"
        "Content-Disposition: form-data; name=\"q\"\r\n\r\n"
        "answer\r\n--XY";       /* first chunk ends mid-boundary */
    const char *part_b =
        "Z--\r\n";              /* terminator continues here */

    ASSERT_EQ(br->on_data(br, part_a, strlen(part_a)), 0);
    ASSERT_EQ(br->on_data(br, part_b, strlen(part_b)), 0);
    br->on_complete(br);

    Collector c; collector_init(&c, &a);
    collect_eager(br, &c);
    ASSERT_EQ(c.last_event, KL_HTTP_MP_EVT_DONE);
    ASSERT_EQ(c.count, 1);
    ASSERT_STREQ(c.parts[0].body, "answer");

    collector_free(&c);
    br->destroy(br);
}

UTEST(mp, drain_then_need_data_then_resume) {
    /* Pull events incrementally. Get PART_BEGIN, some DATA, then
     * NEED_DATA when input drains. Feed more, resume. */
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; boundary=R");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);

    const char *chunk1 =
        "--R\r\n"
        "Content-Disposition: form-data; name=\"f\"\r\n\r\n"
        "abc";  /* part body, no terminator yet */
    ASSERT_EQ(br->on_data(br, chunk1, strlen(chunk1)), 0);

    KlHttpMultipartPartMeta m;
    const char *d = NULL;
    size_t dn = 0;

    KlHttpMultipartEvent e = kl_http_multipart_next(br, &m, &d, &dn);
    ASSERT_EQ(e, KL_HTTP_MP_EVT_PART_BEGIN);
    ASSERT_TRUE(memcmp(m.name, "f", m.name_len) == 0);

    /* Body is "abc" but we don't know if a delimiter is starting next.
     * Parser must hold back delimiter_len - 1 trailing bytes. So we
     * should NOT get all 3 bytes back yet. */
    e = kl_http_multipart_next(br, &m, &d, &dn);
    ASSERT_EQ(e, KL_HTTP_MP_EVT_NEED_DATA);

    /* Feed more body. */
    const char *chunk2 = "def";
    ASSERT_EQ(br->on_data(br, chunk2, strlen(chunk2)), 0);

    /* Should now get some bytes (head of "abcdef"); exact length
     * depends on the delimiter length, but at least 1. */
    e = kl_http_multipart_next(br, &m, &d, &dn);
    ASSERT_EQ(e, KL_HTTP_MP_EVT_PART_DATA);
    ASSERT_TRUE(dn > 0);

    /* Feed the terminator. */
    const char *chunk3 = "\r\n--R--\r\n";
    ASSERT_EQ(br->on_data(br, chunk3, strlen(chunk3)), 0);
    br->on_complete(br);

    /* Drain remaining DATA + PART_END + DONE. */
    size_t collected = dn;  /* already returned some */
    for (;;) {
        e = kl_http_multipart_next(br, &m, &d, &dn);
        if (e == KL_HTTP_MP_EVT_PART_DATA) { collected += dn; continue; }
        if (e == KL_HTTP_MP_EVT_PART_END)  continue;
        if (e == KL_HTTP_MP_EVT_DONE)      break;
        ASSERT_TRUE(0);  /* unexpected */
    }
    ASSERT_EQ(collected, (size_t)6);  /* abc + def */

    br->destroy(br);
}

/* ── Caps ─────────────────────────────────────────────────────────── */

UTEST(mp, max_part_size_exceeded_yields_part_too_large) {
    KlAllocator a = kl_allocator_default();
    KlHttpMultipartConfig cfg = {0};
    cfg.max_part_size = 4;
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; boundary=LIM");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, &cfg);

    const char *body =
        "--LIM\r\n"
        "Content-Disposition: form-data; name=\"x\"\r\n\r\n"
        "12345"   /* 5 bytes; cap is 4 */
        "\r\n--LIM--\r\n";
    ASSERT_EQ(br->on_data(br, body, strlen(body)), 0);
    br->on_complete(br);

    Collector c; collector_init(&c, &a);
    collect_eager(br, &c);
    ASSERT_EQ(c.last_event, KL_HTTP_MP_EVT_ERROR);
    ASSERT_EQ(c.last_error, KL_HTTP_MP_ERR_PART_TOO_LARGE);

    collector_free(&c);
    br->destroy(br);
}

UTEST(mp, max_total_size_exceeded_yields_total_too_large) {
    KlAllocator a = kl_allocator_default();
    KlHttpMultipartConfig cfg = {0};
    cfg.max_total_size = 30;
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; boundary=TOT");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, &cfg);

    const char *body =
        "--TOT\r\n"
        "Content-Disposition: form-data; name=\"x\"\r\n\r\n"
        "............"   /* push total over 30 */
        "\r\n--TOT--\r\n";
    /* on_data itself signals failure. */
    int rc = br->on_data(br, body, strlen(body));
    ASSERT_EQ(rc, -1);
    ASSERT_EQ(kl_http_multipart_last_error(br), KL_HTTP_MP_ERR_TOTAL_TOO_LARGE);

    br->destroy(br);
}

UTEST(mp, max_parts_exceeded_yields_too_many_parts) {
    KlAllocator a = kl_allocator_default();
    KlHttpMultipartConfig cfg = {0};
    cfg.max_parts = 2;
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; boundary=MP");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, &cfg);

    const char *body =
        "--MP\r\n"
        "Content-Disposition: form-data; name=\"a\"\r\n\r\n1\r\n"
        "--MP\r\n"
        "Content-Disposition: form-data; name=\"b\"\r\n\r\n2\r\n"
        "--MP\r\n"
        "Content-Disposition: form-data; name=\"c\"\r\n\r\n3\r\n"
        "--MP--\r\n";
    ASSERT_EQ(br->on_data(br, body, strlen(body)), 0);
    br->on_complete(br);

    Collector c; collector_init(&c, &a);
    collect_eager(br, &c);
    ASSERT_EQ(c.last_event, KL_HTTP_MP_EVT_ERROR);
    ASSERT_EQ(c.last_error, KL_HTTP_MP_ERR_TOO_MANY_PARTS);
    /* First two parts were accepted before the cap tripped. */
    ASSERT_EQ(c.count, 2);

    collector_free(&c);
    br->destroy(br);
}

UTEST(mp, max_input_buffer_exceeded) {
    /* Set a tiny input buffer (1 KiB). A small body that totals more
     * than 1 KiB before the consumer drains via kl_http_multipart_next will
     * make on_data return -1 with KL_HTTP_MP_ERR_INPUT_OVERFLOW. */
    KlAllocator a = kl_allocator_default();
    KlHttpMultipartConfig cfg = {0};
    cfg.max_input_buffer = 1024;
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; boundary=IO");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, &cfg);

    /* Build a > 1024 KiB body without draining. */
    size_t big_n = 2048;
    char *big = kl_malloc(&a, big_n);
    ASSERT_TRUE(big != NULL);
    memset(big, 'A', big_n);
    int rc = br->on_data(br, big, big_n);
    ASSERT_EQ(rc, -1);
    ASSERT_EQ(kl_http_multipart_last_error(br), KL_HTTP_MP_ERR_INPUT_OVERFLOW);

    kl_free(&a, big, big_n);
    br->destroy(br);
}

UTEST(mp, headers_oversize) {
    /* Set an explicit per-part headers cap, tighter than the default. */
    KlAllocator a = kl_allocator_default();
    KlHttpMultipartConfig cfg = {0};
    cfg.max_headers_size = 512;
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; boundary=HO");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, &cfg);

    /* Build > 512 bytes of header lines for the first part. */
    char header_line[80];
    memset(header_line, 'X', sizeof(header_line) - 2);
    header_line[sizeof(header_line) - 2] = '\r';
    header_line[sizeof(header_line) - 1] = '\n';

    const char *opener = "--HO\r\n";
    ASSERT_EQ(br->on_data(br, opener, strlen(opener)), 0);
    for (int i = 0; i < 20; i++) {
        ASSERT_EQ(br->on_data(br, header_line, sizeof(header_line)), 0);
    }
    br->on_complete(br);

    Collector c; collector_init(&c, &a);
    collect_eager(br, &c);
    ASSERT_EQ(c.last_event, KL_HTTP_MP_EVT_ERROR);
    ASSERT_EQ(c.last_error, KL_HTTP_MP_ERR_HEADERS_TOO_LARGE);

    collector_free(&c);
    br->destroy(br);
}

UTEST(mp, malformed_disposition_yields_error) {
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; boundary=E");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);

    /* Content-Disposition without name= attribute. */
    const char *body =
        "--E\r\n"
        "Content-Disposition: form-data\r\n\r\n"
        "value\r\n"
        "--E--\r\n";
    ASSERT_EQ(br->on_data(br, body, strlen(body)), 0);
    br->on_complete(br);

    Collector c; collector_init(&c, &a);
    collect_eager(br, &c);
    ASSERT_EQ(c.last_event, KL_HTTP_MP_EVT_ERROR);
    ASSERT_EQ(c.last_error, KL_HTTP_MP_ERR_MALFORMED);

    collector_free(&c);
    br->destroy(br);
}

UTEST(mp, premature_eof_mid_part_yields_error) {
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; boundary=PE");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);

    /* No closing boundary: connection truncated. */
    const char *body =
        "--PE\r\n"
        "Content-Disposition: form-data; name=\"x\"\r\n\r\n"
        "partial";
    ASSERT_EQ(br->on_data(br, body, strlen(body)), 0);
    br->on_complete(br);

    Collector c; collector_init(&c, &a);
    collect_eager(br, &c);
    ASSERT_EQ(c.last_event, KL_HTTP_MP_EVT_ERROR);
    ASSERT_EQ(c.last_error, KL_HTTP_MP_ERR_PREMATURE_EOF);

    collector_free(&c);
    br->destroy(br);
}

UTEST(mp, on_error_marks_reader) {
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; boundary=OE");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);

    br->on_error(br);
    ASSERT_EQ(kl_http_multipart_last_error(br), KL_HTTP_MP_ERR_PREMATURE_EOF);

    KlHttpMultipartEvent e = kl_http_multipart_next(br, NULL, NULL, NULL);
    ASSERT_EQ(e, KL_HTTP_MP_EVT_ERROR);

    br->destroy(br);
}

/* ── Coverage extensions from c-audit recommendations ──────────────── */

UTEST(mp, empty_name_attribute_rejected_as_malformed) {
    /* L11 fix: name="" or name= with no value is malformed because the
     * form-field key cannot meaningfully be empty. Distinct from the
     * filename case which DOES accept empty. */
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; boundary=EN");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);

    const char *body =
        "--EN\r\n"
        "Content-Disposition: form-data; name=\"\"\r\n"
        "\r\n"
        "v\r\n"
        "--EN--\r\n";
    ASSERT_EQ(br->on_data(br, body, strlen(body)), 0);
    br->on_complete(br);

    Collector c; collector_init(&c, &a);
    collect_eager(br, &c);
    ASSERT_EQ(c.last_event, KL_HTTP_MP_EVT_ERROR);
    ASSERT_EQ(c.last_error, KL_HTTP_MP_ERR_MALFORMED);

    collector_free(&c);
    br->destroy(br);
}

UTEST(mp, empty_filename_attribute) {
    /* filename="" was supplied. Should produce a zero-length but
     * non-NULL filename string (a positive signal that the client
     * sent the attribute, vs. omitting it). */
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; boundary=EF");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);

    const char *body =
        "--EF\r\n"
        "Content-Disposition: form-data; name=\"f\"; filename=\"\"\r\n"
        "Content-Type: application/octet-stream\r\n\r\n"
        "x"
        "\r\n--EF--\r\n";
    ASSERT_EQ(br->on_data(br, body, strlen(body)), 0);
    br->on_complete(br);

    Collector c; collector_init(&c, &a);
    collect_eager(br, &c);
    ASSERT_EQ(c.last_event, KL_HTTP_MP_EVT_DONE);
    ASSERT_EQ(c.count, 1);
    ASSERT_TRUE(c.parts[0].filename != NULL);
    ASSERT_EQ(c.parts[0].filename_len, (size_t)0);
    ASSERT_STREQ(c.parts[0].filename, "");

    collector_free(&c);
    br->destroy(br);
}

UTEST(mp, empty_content_type_header) {
    /* Content-Type: <blank> is unusual but well-formed. The parser
     * should accept it and report ctype_len == 0. */
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; boundary=EC");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);

    const char *body =
        "--EC\r\n"
        "Content-Disposition: form-data; name=\"x\"\r\n"
        "Content-Type: \r\n"
        "\r\n"
        "v"
        "\r\n--EC--\r\n";
    ASSERT_EQ(br->on_data(br, body, strlen(body)), 0);
    br->on_complete(br);

    Collector c; collector_init(&c, &a);
    collect_eager(br, &c);
    ASSERT_EQ(c.last_event, KL_HTTP_MP_EVT_DONE);
    ASSERT_EQ(c.count, 1);
    ASSERT_TRUE(c.parts[0].ctype != NULL);
    ASSERT_EQ(c.parts[0].ctype_len, (size_t)0);

    collector_free(&c);
    br->destroy(br);
}

UTEST(mp, zero_body_part_immediate_boundary) {
    /* A part with no body bytes between headers and the next boundary.
     * Must emit PART_BEGIN then PART_END with no intervening PART_DATA. */
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; boundary=ZB");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);

    const char *body =
        "--ZB\r\n"
        "Content-Disposition: form-data; name=\"empty\"\r\n\r\n"
        "\r\n--ZB\r\n"
        "Content-Disposition: form-data; name=\"after\"\r\n\r\n"
        "value"
        "\r\n--ZB--\r\n";
    ASSERT_EQ(br->on_data(br, body, strlen(body)), 0);
    br->on_complete(br);

    /* Walk the events explicitly to verify the sequence. */
    KlHttpMultipartPartMeta m;
    const char *d = NULL;
    size_t dn = 0;

    ASSERT_EQ(kl_http_multipart_next(br, &m, &d, &dn), KL_HTTP_MP_EVT_PART_BEGIN);
    ASSERT_TRUE(memcmp(m.name, "empty", m.name_len) == 0);
    /* No PART_DATA: the next event is PART_END. */
    ASSERT_EQ(kl_http_multipart_next(br, &m, &d, &dn), KL_HTTP_MP_EVT_PART_END);

    ASSERT_EQ(kl_http_multipart_next(br, &m, &d, &dn), KL_HTTP_MP_EVT_PART_BEGIN);
    ASSERT_TRUE(memcmp(m.name, "after", m.name_len) == 0);
    ASSERT_EQ(kl_http_multipart_next(br, &m, &d, &dn), KL_HTTP_MP_EVT_PART_DATA);
    ASSERT_EQ(dn, (size_t)5);
    ASSERT_TRUE(memcmp(d, "value", 5) == 0);
    ASSERT_EQ(kl_http_multipart_next(br, &m, &d, &dn), KL_HTTP_MP_EVT_PART_END);
    ASSERT_EQ(kl_http_multipart_next(br, &m, &d, &dn), KL_HTTP_MP_EVT_DONE);

    br->destroy(br);
}

UTEST(mp, rejects_subtype_prefix_collision) {
    /* "multipart/form-data-extra" must NOT be accepted as form-data
     * even though it shares the prefix. */
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = make_mp_request(
        "multipart/form-data-extra; boundary=PC");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);
    ASSERT_TRUE(br == NULL);
}

UTEST(mp, headers_cap_not_tripped_by_co_resident_body) {
    /* Regression for the case where a single chunk carries
     * [small headers + large body]. The HEADERS state must NOT count
     * the body bytes toward max_headers_size: only the bytes up to
     * \r\n\r\n. */
    KlAllocator a = kl_allocator_default();
    KlHttpMultipartConfig cfg = {0};
    cfg.max_headers_size = 256;  /* tighter than total body */
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; boundary=CR");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, &cfg);
    ASSERT_TRUE(br != NULL);

    /* Body has ~80 bytes of headers and ~2 KiB of body bytes: all in
     * a single on_data call. */
    const char *prefix =
        "--CR\r\n"
        "Content-Disposition: form-data; name=\"f\"\r\n"
        "Content-Type: application/octet-stream\r\n\r\n";
    size_t prefix_len = strlen(prefix);

    size_t body_n = 2048;
    char  *buf    = kl_malloc(&a, prefix_len + body_n + 16);
    ASSERT_TRUE(buf != NULL);
    memcpy(buf, prefix, prefix_len);
    memset(buf + prefix_len, 'X', body_n);
    const char *suffix = "\r\n--CR--\r\n";
    memcpy(buf + prefix_len + body_n, suffix, strlen(suffix));
    size_t total = prefix_len + body_n + strlen(suffix);

    ASSERT_EQ(br->on_data(br, buf, total), 0);
    br->on_complete(br);

    Collector c; collector_init(&c, &a);
    collect_eager(br, &c);
    ASSERT_EQ(c.last_event, KL_HTTP_MP_EVT_DONE);
    ASSERT_EQ(c.count, 1);
    ASSERT_EQ(c.parts[0].body_len, body_n);

    collector_free(&c);
    kl_free(&a, buf, prefix_len + body_n + 16);
    br->destroy(br);
}

UTEST(mp, case_insensitive_boundary_param) {
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; BOUNDARY=CI");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);
    ASSERT_TRUE(br != NULL);

    const char *body =
        "--CI\r\n"
        "Content-Disposition: form-data; name=\"x\"\r\n\r\n"
        "v\r\n"
        "--CI--\r\n";
    ASSERT_EQ(br->on_data(br, body, strlen(body)), 0);
    br->on_complete(br);

    Collector c; collector_init(&c, &a);
    collect_eager(br, &c);
    ASSERT_EQ(c.last_event, KL_HTTP_MP_EVT_DONE);
    ASSERT_EQ(c.count, 1);
    ASSERT_STREQ(c.parts[0].name, "x");
    ASSERT_STREQ(c.parts[0].body, "v");

    collector_free(&c);
    br->destroy(br);
}

UTEST(mp, case_insensitive_name_and_filename) {
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; boundary=NI");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);

    const char *body =
        "--NI\r\n"
        "Content-Disposition: form-data; NAME=\"upload\"; FileName=\"r.txt\"\r\n"
        "\r\n"
        "data\r\n"
        "--NI--\r\n";
    ASSERT_EQ(br->on_data(br, body, strlen(body)), 0);
    br->on_complete(br);

    Collector c; collector_init(&c, &a);
    collect_eager(br, &c);
    ASSERT_EQ(c.last_event, KL_HTTP_MP_EVT_DONE);
    ASSERT_EQ(c.count, 1);
    ASSERT_STREQ(c.parts[0].name, "upload");
    ASSERT_STREQ(c.parts[0].filename, "r.txt");
    ASSERT_STREQ(c.parts[0].body, "data");

    collector_free(&c);
    br->destroy(br);
}

UTEST(mp, tab_terminates_unquoted_boundary_param) {
    /* RFC 2046 allows linear whitespace including TAB between MIME
     * parameters. An unquoted boundary followed by a tab must not
     * fold the tab into the boundary string. */
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; boundary=TB\t");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);
    ASSERT_TRUE(br != NULL);

    const char *body =
        "--TB\r\n"
        "Content-Disposition: form-data; name=\"x\"\r\n\r\n"
        "ok\r\n"
        "--TB--\r\n";
    ASSERT_EQ(br->on_data(br, body, strlen(body)), 0);
    br->on_complete(br);

    Collector c; collector_init(&c, &a);
    collect_eager(br, &c);
    ASSERT_EQ(c.last_event, KL_HTTP_MP_EVT_DONE);
    ASSERT_EQ(c.count, 1);
    ASSERT_STREQ(c.parts[0].body, "ok");

    collector_free(&c);
    br->destroy(br);
}

UTEST(mp, duplicate_content_type_header_no_leak) {
    /* Two Content-Type headers in the same part. The second wins;
     * the first allocation must be freed (ASan would catch the leak). */
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; boundary=DC");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);

    const char *body =
        "--DC\r\n"
        "Content-Disposition: form-data; name=\"f\"\r\n"
        "Content-Type: application/json\r\n"
        "Content-Type: text/plain\r\n"
        "\r\n"
        "hello\r\n"
        "--DC--\r\n";
    ASSERT_EQ(br->on_data(br, body, strlen(body)), 0);
    br->on_complete(br);

    Collector c; collector_init(&c, &a);
    collect_eager(br, &c);
    ASSERT_EQ(c.last_event, KL_HTTP_MP_EVT_DONE);
    ASSERT_EQ(c.count, 1);
    /* Second Content-Type wins. */
    ASSERT_STREQ(c.parts[0].ctype, "text/plain");

    collector_free(&c);
    br->destroy(br);
}

UTEST(mp, name_does_not_collide_with_other_param_suffix) {
    /* Regression: `somename=` must NOT be matched as `name=`.
     * Real `name=` parameter must win. */
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; boundary=NC");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);

    const char *body =
        "--NC\r\n"
        "Content-Disposition: form-data; somename=ghost; name=real\r\n"
        "\r\n"
        "value\r\n"
        "--NC--\r\n";
    ASSERT_EQ(br->on_data(br, body, strlen(body)), 0);
    br->on_complete(br);

    Collector c; collector_init(&c, &a);
    collect_eager(br, &c);
    ASSERT_EQ(c.last_event, KL_HTTP_MP_EVT_DONE);
    ASSERT_EQ(c.count, 1);
    ASSERT_STREQ(c.parts[0].name, "real");

    collector_free(&c);
    br->destroy(br);
}

UTEST(mp, filename_does_not_collide_with_other_param_suffix) {
    /* Regression for filename=. */
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; boundary=FC");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);

    const char *body =
        "--FC\r\n"
        "Content-Disposition: form-data; name=\"f\"; myfilename=ghost; filename=real.txt\r\n"
        "\r\n"
        "v\r\n"
        "--FC--\r\n";
    ASSERT_EQ(br->on_data(br, body, strlen(body)), 0);
    br->on_complete(br);

    Collector c; collector_init(&c, &a);
    collect_eager(br, &c);
    ASSERT_EQ(c.last_event, KL_HTTP_MP_EVT_DONE);
    ASSERT_EQ(c.count, 1);
    ASSERT_STREQ(c.parts[0].filename, "real.txt");

    collector_free(&c);
    br->destroy(br);
}

UTEST(mp, boundary_does_not_collide_with_other_param_suffix) {
    /* Regression at factory layer. `xboundary=` must NOT match;
     * real `boundary=` must win. */
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; xboundary=ghost; boundary=REAL");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);
    ASSERT_TRUE(br != NULL);

    /* Use the real boundary in the body to prove it parsed correctly. */
    const char *body =
        "--REAL\r\n"
        "Content-Disposition: form-data; name=\"x\"\r\n\r\n"
        "ok\r\n"
        "--REAL--\r\n";
    ASSERT_EQ(br->on_data(br, body, strlen(body)), 0);
    br->on_complete(br);

    Collector c; collector_init(&c, &a);
    collect_eager(br, &c);
    ASSERT_EQ(c.last_event, KL_HTTP_MP_EVT_DONE);
    ASSERT_EQ(c.count, 1);
    ASSERT_STREQ(c.parts[0].body, "ok");

    collector_free(&c);
    br->destroy(br);
}

UTEST(mp, unquoted_param_trims_trailing_lws) {
    /* L9 regression: trailing space / tab on an unquoted token is
     * stripped from name and filename. */
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; boundary=TR");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);

    const char *body =
        "--TR\r\n"
        "Content-Disposition: form-data; name=trimmed \t; filename=fname \t\r\n"
        "\r\n"
        "v\r\n"
        "--TR--\r\n";
    ASSERT_EQ(br->on_data(br, body, strlen(body)), 0);
    br->on_complete(br);

    Collector c; collector_init(&c, &a);
    collect_eager(br, &c);
    ASSERT_EQ(c.last_event, KL_HTTP_MP_EVT_DONE);
    ASSERT_EQ(c.count, 1);
    ASSERT_STREQ(c.parts[0].name, "trimmed");
    ASSERT_STREQ(c.parts[0].filename, "fname");

    collector_free(&c);
    br->destroy(br);
}

/* Parse one part with the given Content-Disposition value; fill `c`. */
static void parse_one_disposition(KlAllocator *a, const char *disposition, Collector *c) {
    KlHttpRequest req = make_mp_request("multipart/form-data; boundary=QS");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(a, &req, NULL);
    char body[512];
    int n = snprintf(body, sizeof(body),
                     "--QS\r\nContent-Disposition: %s\r\n\r\nv\r\n--QS--\r\n", disposition);
    collector_init(c, a);
    if (!br || n <= 0 || (size_t)n >= sizeof(body)) { c->last_event = KL_HTTP_MP_EVT_ERROR; return; }
    if (br->on_data(br, body, (size_t)n) == 0) {
        br->on_complete(br);
        collect_eager(br, c);
    } else {
        c->last_event = KL_HTTP_MP_EVT_ERROR;
    }
    br->destroy(br);
}

/* A parameter is found only outside quoted strings: "name=" inside a quoted filename is part of
 * the filename, not the field name. */
UTEST(mp, param_inside_quoted_string_is_not_a_param) {
    KlAllocator a = kl_allocator_default();
    Collector c;
    parse_one_disposition(&a, "form-data; filename=\"x; name=evil\"; name=\"real\"", &c);
    ASSERT_EQ(c.last_event, KL_HTTP_MP_EVT_DONE);
    ASSERT_EQ(c.count, 1);
    ASSERT_STREQ(c.parts[0].name, "real");
    ASSERT_STREQ(c.parts[0].filename, "x; name=evil");
    collector_free(&c);
}

/* A backslash-escaped quote does not end a quoted string, so what follows it is still quoted. */
UTEST(mp, escaped_quote_does_not_end_quoted_string) {
    KlAllocator a = kl_allocator_default();
    Collector c;
    parse_one_disposition(&a, "form-data; filename=\"a\\\"; name=evil\"; name=\"real\"", &c);
    ASSERT_EQ(c.last_event, KL_HTTP_MP_EVT_DONE);
    ASSERT_EQ(c.count, 1);
    ASSERT_STREQ(c.parts[0].name, "real");
    collector_free(&c);
}

/* The same holds for the boundary parameter of the request Content-Type. */
UTEST(mp, boundary_inside_quoted_string_is_not_a_param) {
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; x=\"; boundary=EVIL\"; boundary=REAL");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);
    ASSERT_TRUE(br != NULL);

    const char *body =
        "--REAL\r\n"
        "Content-Disposition: form-data; name=\"x\"\r\n\r\n"
        "ok\r\n"
        "--REAL--\r\n";
    ASSERT_EQ(br->on_data(br, body, strlen(body)), 0);
    br->on_complete(br);

    Collector c; collector_init(&c, &a);
    collect_eager(br, &c);
    br->destroy(br);
    ASSERT_EQ(c.last_event, KL_HTTP_MP_EVT_DONE);
    ASSERT_EQ(c.count, 1);
    ASSERT_STREQ(c.parts[0].body, "ok");
    collector_free(&c);
}

UTEST(mp, rejects_null_alloc_or_req) {
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = make_mp_request(
        "multipart/form-data; boundary=NA");
    ASSERT_TRUE(kl_http_body_reader_multipart(NULL, &req, NULL) == NULL);
    ASSERT_TRUE(kl_http_body_reader_multipart(&a, NULL, NULL) == NULL);
}

UTEST(mp, wrong_reader_kind_in_next_yields_error) {
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = {0};
    KlHttpBodyReader *bufr = kl_http_body_reader_buffer(&a, &req, NULL);
    ASSERT_TRUE(bufr != NULL);
    /* Pass a KlHttpBufReader to kl_http_multipart_next: must not crash. */
    KlHttpMultipartEvent e = kl_http_multipart_next(bufr, NULL, NULL, NULL);
    ASSERT_EQ(e, KL_HTTP_MP_EVT_ERROR);
    ASSERT_EQ(kl_http_multipart_last_error(bufr), KL_HTTP_MP_ERR_NONE);
    bufr->destroy(bufr);
}

/* ── Part-header search cost and cap ─────────────────────────────── */

/* Drive the iterator until it asks for more input (or ends); body slices are
 * copied before the next on_data, as the borrowed-slice contract requires. */
static KlHttpMultipartEvent collect_until_need(KlHttpBodyReader *br, Collector *c) {
    for (;;) {
        KlHttpMultipartPartMeta meta;
        const char *data = NULL;
        size_t      data_len = 0;
        KlHttpMultipartEvent e = kl_http_multipart_next(br, &meta, &data, &data_len);
        c->last_event = e;
        if (e == KL_HTTP_MP_EVT_PART_BEGIN) collector_add_part(c, &meta);
        else if (e == KL_HTTP_MP_EVT_PART_DATA) collector_append_body(c, data, data_len);
        else if (e == KL_HTTP_MP_EVT_PART_END) continue;
        else {
            if (e == KL_HTTP_MP_EVT_ERROR) c->last_error = kl_http_multipart_last_error(br);
            return e;
        }
    }
}

/* Feed `frags` fragments of `frag_len` header bytes that never end, running the
 * parser after each one (as the server does per read), and return the bytes the
 * terminator search examined. */
static size_t mp_unterminated_header_work(int frags, size_t frag_len) {
    KlAllocator a = kl_allocator_default();
    KlHttpMultipartConfig cfg = {0};
    cfg.max_headers_size = SIZE_MAX;   /* no practical limit: measure the search, not the cap */
    KlHttpRequest req = make_mp_request("multipart/form-data; boundary=LIN");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, &cfg);
    if (!br) return 0;
    char *frag = kl_malloc(&a, frag_len);
    if (!frag) mp_test_oom();
    memset(frag, 'h', frag_len);
    frag[frag_len - 2] = '\r';         /* line ends but the block never does */
    frag[frag_len - 1] = '\n';
    const char *opener = "--LIN\r\n";
    size_t work = 0;
    if (br->on_data(br, opener, strlen(opener)) == 0) {
        for (int i = 0; i < frags; i++) {
            if (br->on_data(br, frag, frag_len) != 0) break;
            if (kl_http_multipart_next(br, NULL, NULL, NULL) != KL_HTTP_MP_EVT_NEED_DATA) break;
        }
        work = keel__http_multipart_work(br);
    }
    kl_free(&a, frag, frag_len);
    br->destroy(br);
    return work;
}

UTEST(mp, part_header_search_is_linear_in_bytes_received) {
    /* An unterminated header block arriving in many fragments used to be
     * rescanned from its first byte on every fragment: quadratic CPU on the
     * loop thread. Each search now resumes where the last one stopped (less 3
     * bytes), so the work is the bytes received plus a constant per fragment,
     * and 4x the input costs about 4x the work, not 16x. */
    const size_t frag_len = 1024;
    size_t w1 = mp_unterminated_header_work(256, frag_len);    /* 256 KiB */
    size_t w4 = mp_unterminated_header_work(1024, frag_len);   /*   1 MiB */
    ASSERT_GT(w1, (size_t)0);
    ASSERT_LE(w1, 256 * (frag_len + 3));
    ASSERT_LE(w4, 1024 * (frag_len + 3));
    ASSERT_LE(w4, 4 * w1 + 4096);
}

/* The body after which every split below is checked. */
static const char mp_split_body[] =
    "--SPL\r\n"
    "Content-Disposition: form-data; name=\"f\"\r\n"
    "X-Pad: a\r\n\r\n"
    "value\r\n--SPL--\r\n";

static void mp_check_split_parts(int *utest_result, const Collector *c) {
    ASSERT_EQ(c->last_event, KL_HTTP_MP_EVT_DONE);
    ASSERT_EQ(c->count, 1);
    ASSERT_STREQ(c->parts[0].name, "f");
    ASSERT_STREQ(c->parts[0].body, "value");
}

UTEST(mp, header_terminator_split_at_every_position) {
    /* Two fragments, split at every byte position, with the parser run between
     * them: every split of "\r\n\r\n" (1+3, 2+2, 3+1) and every split inside the
     * header lines must still find the end of the headers exactly once. */
    KlAllocator a = kl_allocator_default();
    const size_t len = sizeof(mp_split_body) - 1;
    for (size_t k = 1; k < len; k++) {
        KlHttpRequest req = make_mp_request("multipart/form-data; boundary=SPL");
        KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);
        ASSERT_TRUE(br != NULL);
        Collector c; collector_init(&c, &a);
        ASSERT_EQ(br->on_data(br, mp_split_body, k), 0);
        KlHttpMultipartEvent e = collect_until_need(br, &c);
        /* DONE once the closing delimiter is complete (its CRLF is epilogue). */
        ASSERT_TRUE(e == KL_HTTP_MP_EVT_NEED_DATA || e == KL_HTTP_MP_EVT_DONE);
        ASSERT_EQ(br->on_data(br, mp_split_body + k, len - k), 0);
        br->on_complete(br);
        collect_until_need(br, &c);
        mp_check_split_parts(utest_result, &c);
        collector_free(&c);
        br->destroy(br);
    }
}

UTEST(mp, header_terminator_found_fed_byte_by_byte) {
    /* One byte per fragment, parser run after each: the terminator's four bytes
     * arrive in four separate searches. */
    KlAllocator a = kl_allocator_default();
    const size_t len = sizeof(mp_split_body) - 1;
    KlHttpRequest req = make_mp_request("multipart/form-data; boundary=SPL");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);
    ASSERT_TRUE(br != NULL);
    Collector c; collector_init(&c, &a);
    for (size_t i = 0; i < len; i++) {
        ASSERT_EQ(br->on_data(br, mp_split_body + i, 1), 0);
        KlHttpMultipartEvent e = collect_until_need(br, &c);
        ASSERT_TRUE(e == KL_HTTP_MP_EVT_NEED_DATA || e == KL_HTTP_MP_EVT_DONE);
    }
    br->on_complete(br);
    collect_until_need(br, &c);
    mp_check_split_parts(utest_result, &c);
    collector_free(&c);
    br->destroy(br);
}

/* A one-part body whose header block is exactly `hdr_bytes` long (terminator
 * included). The caller frees *out_len + 1 bytes. */
static char *mp_body_with_header_block(KlAllocator *a, size_t hdr_bytes, size_t *out_len) {
    static const char opener[] = "--CAP\r\n";
    static const char disp[]   = "Content-Disposition: form-data; name=\"c\"\r\nX-Pad: ";
    static const char tail[]   = "\r\n\r\n";
    static const char rest[]   = "ok\r\n--CAP--\r\n";
    size_t fixed = (sizeof(disp) - 1) + (sizeof(tail) - 1);
    if (hdr_bytes < fixed) mp_test_oom();
    size_t pad = hdr_bytes - fixed;
    size_t n = (sizeof(opener) - 1) + hdr_bytes + (sizeof(rest) - 1);
    char *b = kl_malloc(a, n + 1);
    if (!b) mp_test_oom();
    char *p = b;
    memcpy(p, opener, sizeof(opener) - 1); p += sizeof(opener) - 1;
    memcpy(p, disp, sizeof(disp) - 1);     p += sizeof(disp) - 1;
    memset(p, 'p', pad);                   p += pad;
    memcpy(p, tail, sizeof(tail) - 1);     p += sizeof(tail) - 1;
    memcpy(p, rest, sizeof(rest) - 1);     p += sizeof(rest) - 1;
    *p = '\0';
    *out_len = n;
    return b;
}

static KlHttpMultipartErrorCode mp_parse_header_block(size_t hdr_bytes, const KlHttpMultipartConfig *cfg,
                                                      KlHttpMultipartEvent *last) {
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = make_mp_request("multipart/form-data; boundary=CAP");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, (void *)cfg);
    if (!br) { *last = KL_HTTP_MP_EVT_ERROR; return KL_HTTP_MP_ERR_NOMEM; }
    size_t n = 0;
    char *body = mp_body_with_header_block(&a, hdr_bytes, &n);
    /* 512-byte reads, parser run after each, as a server delivers them. */
    Collector c; collector_init(&c, &a);
    KlHttpMultipartEvent e = KL_HTTP_MP_EVT_NEED_DATA;
    for (size_t off = 0; off < n && e == KL_HTTP_MP_EVT_NEED_DATA; off += 512) {
        size_t m = n - off < 512 ? n - off : 512;
        if (br->on_data(br, body + off, m) != 0) { e = KL_HTTP_MP_EVT_ERROR; break; }
        e = collect_until_need(br, &c);
    }
    if (e == KL_HTTP_MP_EVT_NEED_DATA) {
        br->on_complete(br);
        e = collect_until_need(br, &c);
    }
    *last = e;
    KlHttpMultipartErrorCode err = kl_http_multipart_last_error(br);
    collector_free(&c);
    kl_free(&a, body, n + 1);
    br->destroy(br);
    return err;
}

UTEST(mp, default_header_cap_is_8k) {
    /* A zero (or absent) max_headers_size is a finite 8 KiB cap, not unlimited:
     * a header block of exactly the cap parses, one byte more is refused. */
    KlHttpMultipartEvent last;
    ASSERT_EQ(mp_parse_header_block(KL_HTTP_MP_DEFAULT_MAX_HEADERS_SIZE, NULL, &last),
              KL_HTTP_MP_ERR_NONE);
    ASSERT_EQ(last, KL_HTTP_MP_EVT_DONE);
    ASSERT_EQ(mp_parse_header_block(KL_HTTP_MP_DEFAULT_MAX_HEADERS_SIZE + 1, NULL, &last),
              KL_HTTP_MP_ERR_HEADERS_TOO_LARGE);
    ASSERT_EQ(last, KL_HTTP_MP_EVT_ERROR);

    KlHttpMultipartConfig zero = {0};
    ASSERT_EQ(mp_parse_header_block(KL_HTTP_MP_DEFAULT_MAX_HEADERS_SIZE + 1, &zero, &last),
              KL_HTTP_MP_ERR_HEADERS_TOO_LARGE);
}

UTEST(mp, header_cap_explicit_values_are_honoured) {
    KlHttpMultipartEvent last;
    KlHttpMultipartConfig big = {0};
    big.max_headers_size = 64 * 1024;          /* above the default */
    ASSERT_EQ(mp_parse_header_block(32 * 1024, &big, &last), KL_HTTP_MP_ERR_NONE);
    ASSERT_EQ(last, KL_HTTP_MP_EVT_DONE);

    KlHttpMultipartConfig unlimited = {0};
    unlimited.max_headers_size = SIZE_MAX;     /* the documented "no practical limit" */
    ASSERT_EQ(mp_parse_header_block(100 * 1024, &unlimited, &last), KL_HTTP_MP_ERR_NONE);
    ASSERT_EQ(last, KL_HTTP_MP_EVT_DONE);
}

/* ── Many parts, buffered and interleaved: linear work, intact parts ── */

/* Body for part i: a deterministic pattern of a size that varies with i (0 included). */
static size_t mp_gen_body_len(int i) { return (size_t)((i * 37) % 300); }
static char mp_gen_body_byte(int i, size_t j) { return (char)('a' + (char)((i * 7 + (int)j) % 26)); }

/* A body of `parts` parts named p<i>; the caller frees *out_len + 1 bytes. */
static char *mp_gen_many_parts(KlAllocator *a, int parts, size_t *out_len) {
    size_t cap = 64, n = 0;
    for (int i = 0; i < parts; i++) cap += 96 + mp_gen_body_len(i);
    char *b = kl_malloc(a, cap + 1);
    if (!b) mp_test_oom();
    for (int i = 0; i < parts; i++) {
        n += (size_t)snprintf(b + n, cap - n,
                              "--MANY\r\nContent-Disposition: form-data; name=\"p%d\"\r\n\r\n", i);
        for (size_t j = 0; j < mp_gen_body_len(i); j++) b[n++] = mp_gen_body_byte(i, j);
        b[n++] = '\r'; b[n++] = '\n';
    }
    n += (size_t)snprintf(b + n, cap - n, "--MANY--\r\n");
    *out_len = n;
    return b;
}

/* Feed the body in `chunk`-byte on_data calls; pull after each one (interleaved) or only
 * after on_complete. Checks every part's name and bytes; returns the parser's work, or 0
 * on any mismatch. */
static size_t mp_run_many_parts(int parts, size_t chunk, int interleaved, size_t max_input) {
    KlAllocator a = kl_allocator_default();
    KlHttpMultipartConfig cfg = {0};
    cfg.max_input_buffer = max_input;
    KlHttpRequest req = make_mp_request("multipart/form-data; boundary=MANY");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, &cfg);
    if (!br) return 0;
    size_t n = 0;
    char *body = mp_gen_many_parts(&a, parts, &n);
    Collector c; collector_init(&c, &a);
    KlHttpMultipartEvent e = KL_HTTP_MP_EVT_NEED_DATA;
    int bad = 0;
    for (size_t off = 0; off < n; off += chunk) {
        size_t m = n - off < chunk ? n - off : chunk;
        if (br->on_data(br, body + off, m) != 0) { bad = 1; break; }
        if (interleaved) {
            e = collect_until_need(br, &c);
            if (e != KL_HTTP_MP_EVT_NEED_DATA && e != KL_HTTP_MP_EVT_DONE) { bad = 1; break; }
        }
    }
    br->on_complete(br);
    if (!bad) e = collect_until_need(br, &c);
    if (bad || e != KL_HTTP_MP_EVT_DONE || c.count != parts) bad = 1;
    for (int i = 0; !bad && i < parts; i++) {
        char want[16];
        snprintf(want, sizeof want, "p%d", i);
        if (!c.parts[i].name || strcmp(c.parts[i].name, want) != 0 ||
            c.parts[i].body_len != mp_gen_body_len(i)) { bad = 1; break; }
        for (size_t j = 0; j < c.parts[i].body_len; j++)
            if (c.parts[i].body[j] != mp_gen_body_byte(i, j)) { bad = 1; break; }
    }
    size_t work = bad ? 0 : keel__http_multipart_work(br);
    if (bad) fprintf(stderr, "many-parts mismatch: parts=%d chunk=%zu interleaved=%d max_input=%zu\n",
                     parts, chunk, interleaved, max_input);
    collector_free(&c);
    kl_free(&a, body, n + 1);
    br->destroy(br);
    return work;
}

UTEST(mp, many_parts_buffered_whole_is_linear) {
    /* All of the body buffered before the first pull: consuming each event used to move the
     * whole remaining input to the front, quadratic in the number of events. Consumption now
     * advances an offset, so 4x the parts costs about 4x the work. */
    size_t w1 = mp_run_many_parts(1000, 8192, 0, 0);
    size_t w4 = mp_run_many_parts(4000, 8192, 0, 0);
    ASSERT_GT(w1, (size_t)0);
    ASSERT_GT(w4, (size_t)0);
    ASSERT_LE(w4, 4 * w1 + 65536);
}

UTEST(mp, many_parts_interleaved_is_linear) {
    /* Pulling after each 8 KiB read: the consumed prefix is compacted only when on_data needs
     * the room and it is at least as large as what remains, so each moved byte is paid for. */
    size_t w1 = mp_run_many_parts(1000, 8192, 1, 0);
    size_t w4 = mp_run_many_parts(4000, 8192, 1, 0);
    ASSERT_GT(w1, (size_t)0);
    ASSERT_GT(w4, (size_t)0);
    ASSERT_LE(w4, 4 * w1 + 65536);
}

UTEST(mp, parts_intact_across_compactions) {
    /* Odd read sizes, so delimiters, header blocks and bodies straddle reads and the buffer is
     * compacted mid-part; and a tight max_input_buffer, which forces compaction to make room
     * rather than growth. */
    const size_t chunks[] = { 1, 7, 100, 1000, 4093, 8192, 65536 };
    for (size_t k = 0; k < sizeof chunks / sizeof chunks[0]; k++) {
        EXPECT_GT(mp_run_many_parts(300, chunks[k], 1, 0), (size_t)0);
        EXPECT_GT(mp_run_many_parts(300, chunks[k], 0, 0), (size_t)0);
    }
    EXPECT_GT(mp_run_many_parts(300, 1000, 1, 2048), (size_t)0);
    EXPECT_GT(mp_run_many_parts(300, 1500, 1, 2048), (size_t)0);
}

/* ── A moving allocator: the input buffer is never grown in place ──── */

/* Every realloc moves to a new block and releases the old one, which is kept (not returned to the
 * inner allocator) and filled with 0xDD until the test ends. A reader that kept a pointer into its
 * input across a growth then reads poison, not the stale bytes a real realloc often leaves behind,
 * and a write into a released block shows as damaged poison. Built on the default allocator, so
 * this file still makes no direct malloc/realloc/free call. */
#define MV_HDR 64   /* keeps the payload at the inner allocator's alignment */
typedef struct MvBlk { struct MvBlk *next; size_t size; int freed; } MvBlk;
typedef struct {
    KlAllocator inner;
    MvBlk      *blocks;
    int         moves;
    int         size_errors;   /* a resize or free stated a size other than the block's */
} MvAlloc;

static void *mv_malloc(void *ctx, size_t n) {
    MvAlloc *m = ctx;
    if (n > SIZE_MAX - MV_HDR) return NULL;
    char *raw = kl_malloc(&m->inner, MV_HDR + n);
    if (!raw) return NULL;
    MvBlk *b = (MvBlk *)(void *)raw;
    b->size = n; b->freed = 0; b->next = m->blocks; m->blocks = b;
    return raw + MV_HDR;
}
static void mv_free(void *ctx, void *p, size_t n) {
    MvAlloc *m = ctx;
    MvBlk *b = (MvBlk *)(void *)((char *)p - MV_HDR);
    if (b->size != n || b->freed) m->size_errors++;
    memset(p, 0xDD, b->size);
    b->freed = 1;
}
static void *mv_realloc(void *ctx, void *p, size_t o, size_t n) {
    MvAlloc *m = ctx;
    void *q = mv_malloc(ctx, n);
    if (!q) return NULL;
    if (p) {
        MvBlk *b = (MvBlk *)(void *)((char *)p - MV_HDR);
        if (b->size != o) m->size_errors++;
        memcpy(q, p, b->size < n ? b->size : n);
        mv_free(ctx, p, b->size);
        m->moves++;
    }
    return q;
}
static void mv_init(MvAlloc *m, KlAllocator *out) {
    memset(m, 0, sizeof(*m));
    m->inner = kl_allocator_default();
    out->malloc = mv_malloc; out->realloc = mv_realloc; out->free = mv_free; out->ctx = m;
}
/* Released blocks whose poison was overwritten; blocks never released (leaks). */
static int mv_damaged(const MvAlloc *m, int *live) {
    int d = 0; *live = 0;
    for (const MvBlk *b = m->blocks; b; b = b->next) {
        if (!b->freed) { (*live)++; continue; }
        const unsigned char *u = (const unsigned char *)b + MV_HDR;
        for (size_t k = 0; k < b->size; k++) if (u[k] != 0xDD) { d++; break; }
    }
    return d;
}
static void mv_release(MvAlloc *m) {
    while (m->blocks) {
        MvBlk *b = m->blocks;
        m->blocks = b->next;
        kl_free(&m->inner, b, MV_HDR + b->size);
    }
}

/* Part bodies that grow, so the input buffer keeps growing while earlier bytes are still unread. */
static size_t mv_body_len(int i) { static const size_t L[] = { 50, 700, 3000, 11000, 33000, 5 }; return L[i]; }
static char mv_body_byte(int i, size_t j) { return (char)('A' + (char)((i * 5 + (int)(j % 251)) % 26)); }
#define MV_PARTS 6

UTEST(mp, parts_intact_when_every_growth_moves_the_buffer) {
    /* A body fed in growing reads, pulling 0, 1 or 2 events after each (never draining), so the
     * input buffer grows while it holds unread bytes after a consumed prefix: each growth moves it,
     * and the reader must find its unread input in the new block. PART_BEGIN's meta is read after
     * a further read (it stays valid until the next kl_http_multipart_next). */
    MvAlloc mv; KlAllocator a; mv_init(&mv, &a);
    KlAllocator plain = kl_allocator_default();
    size_t cap = 64;
    for (int i = 0; i < MV_PARTS; i++) cap += 128 + mv_body_len(i);
    char *body = kl_malloc(&plain, cap);
    ASSERT_TRUE(body != NULL);
    size_t n = 0;
    for (int i = 0; i < MV_PARTS; i++) {
        n += (size_t)snprintf(body + n, cap - n,
                              "--MOVE\r\nContent-Disposition: form-data; name=\"m%d\"\r\n\r\n", i);
        for (size_t j = 0; j < mv_body_len(i); j++) body[n++] = mv_body_byte(i, j);
        body[n++] = '\r'; body[n++] = '\n';
    }
    n += (size_t)snprintf(body + n, cap - n, "--MOVE--\r\n");

    KlHttpRequest req = make_mp_request("multipart/form-data; boundary=MOVE");
    KlHttpBodyReader *br = kl_http_body_reader_multipart(&a, &req, NULL);
    ASSERT_TRUE(br != NULL);
    Collector c; collector_init(&c, &plain);
    int bad = 0, round = 0, meta_bad = 0;
    size_t off = 0, chunk = 37;
    while (off < n && !bad) {
        size_t m = n - off < chunk ? n - off : chunk;
        if (br->on_data(br, body + off, m) != 0) { bad = 1; break; }
        off += m;
        chunk = chunk * 3 / 2 + 11;
        for (int k = 0; k < round % 3; k++) {
            KlHttpMultipartPartMeta meta;
            const char *data = NULL; size_t dlen = 0;
            KlHttpMultipartEvent e = kl_http_multipart_next(br, &meta, &data, &dlen);
            if (e == KL_HTTP_MP_EVT_PART_BEGIN) {
                if (off < n) {                       /* another read before the meta is used */
                    size_t m2 = n - off < chunk ? n - off : chunk;
                    if (br->on_data(br, body + off, m2) != 0) { bad = 1; break; }
                    off += m2;
                }
                char want[16];
                snprintf(want, sizeof want, "m%d", c.count);
                if (meta.name_len != strlen(want) || memcmp(meta.name, want, meta.name_len) != 0)
                    meta_bad++;
                collector_add_part(&c, &meta);
            } else if (e == KL_HTTP_MP_EVT_PART_DATA) {
                collector_append_body(&c, data, dlen);
            } else if (e == KL_HTTP_MP_EVT_NEED_DATA || e == KL_HTTP_MP_EVT_PART_END) {
                continue;
            } else {
                bad = 1; break;
            }
        }
        round++;
    }
    br->on_complete(br);
    KlHttpMultipartEvent last = bad ? KL_HTTP_MP_EVT_ERROR : collect_until_need(br, &c);
    EXPECT_EQ(last, KL_HTTP_MP_EVT_DONE);
    EXPECT_EQ(meta_bad, 0);
    EXPECT_EQ(c.count, MV_PARTS);
    int wrong = 0;
    for (int i = 0; i < c.count && i < MV_PARTS; i++) {
        char want[16];
        snprintf(want, sizeof want, "m%d", i);
        if (!c.parts[i].name || strcmp(c.parts[i].name, want) != 0 ||
            c.parts[i].body_len != mv_body_len(i)) { wrong++; continue; }
        for (size_t j = 0; j < c.parts[i].body_len; j++)
            if (c.parts[i].body[j] != mv_body_byte(i, j)) { wrong++; break; }
    }
    EXPECT_EQ(wrong, 0);
    EXPECT_GT(mv.moves, 2);                          /* the input buffer did grow, and move */
    collector_free(&c);
    br->destroy(br);
    kl_free(&plain, body, cap);
    int live = 0;
    EXPECT_EQ(mv_damaged(&mv, &live), 0);            /* nothing written into a released block */
    EXPECT_EQ(live, 0);                              /* the reader released every block */
    EXPECT_EQ(mv.size_errors, 0);
    mv_release(&mv);
}

UTEST_MAIN();
