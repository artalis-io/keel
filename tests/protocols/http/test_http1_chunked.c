#include "utest.h"
#include <keel/http1_chunked.h>
#include "http1_chunked_internal.h"   /* kl_internal_http1_chunked_decode_used: the caller's stop decision */
#include <string.h>

/* --- Mock body reader that accumulates data into a buffer --- */

typedef struct {
    KlHttpBodyReader base;
    char data[65536];
    size_t len;
    int reject_after;  /* return -1 after this many bytes; 0 = never */
} MockReader;

static int mock_on_data(KlHttpBodyReader *self, const char *data, size_t len) {
    MockReader *m = (MockReader *)self;
    if (m->reject_after > 0 && m->len + len > (size_t)m->reject_after)
        return -1;
    memcpy(m->data + m->len, data, len);
    m->len += len;
    return 0;
}

static void mock_noop(KlHttpBodyReader *self) { (void)self; }

static MockReader make_mock(void) {
    MockReader m;
    memset(&m, 0, sizeof(m));
    m.base.on_data = mock_on_data;
    m.base.on_complete = mock_noop;
    m.base.on_error = mock_noop;
    m.base.destroy = mock_noop;
    return m;
}

/* --- Tests --- */

UTEST(chunked, single_chunk) {
    KlHttp1ChunkedDecoder dec;
    kl_http1_chunked_init(&dec);
    MockReader m = make_mock();

    const char *input = "5\r\nhello\r\n0\r\n\r\n";
    int rc = kl_http1_chunked_decode(&dec, input, strlen(input), &m.base);
    ASSERT_EQ(rc, 1);
    ASSERT_EQ(m.len, (size_t)5);
    ASSERT_TRUE(memcmp(m.data, "hello", 5) == 0);
}

UTEST(chunked, multi_chunk) {
    KlHttp1ChunkedDecoder dec;
    kl_http1_chunked_init(&dec);
    MockReader m = make_mock();

    const char *input = "5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n";
    int rc = kl_http1_chunked_decode(&dec, input, strlen(input), &m.base);
    ASSERT_EQ(rc, 1);
    ASSERT_EQ(m.len, (size_t)11);
    ASSERT_TRUE(memcmp(m.data, "hello world", 11) == 0);
}

UTEST(chunked, empty_body) {
    KlHttp1ChunkedDecoder dec;
    kl_http1_chunked_init(&dec);
    MockReader m = make_mock();

    const char *input = "0\r\n\r\n";
    int rc = kl_http1_chunked_decode(&dec, input, strlen(input), &m.base);
    ASSERT_EQ(rc, 1);
    ASSERT_EQ(m.len, (size_t)0);
}

UTEST(chunked, large_hex) {
    KlHttp1ChunkedDecoder dec;
    kl_http1_chunked_init(&dec);
    MockReader m = make_mock();

    /* "a" = 10 decimal */
    const char *input = "a\r\n0123456789\r\n0\r\n\r\n";
    int rc = kl_http1_chunked_decode(&dec, input, strlen(input), &m.base);
    ASSERT_EQ(rc, 1);
    ASSERT_EQ(m.len, (size_t)10);
    ASSERT_TRUE(memcmp(m.data, "0123456789", 10) == 0);
}

UTEST(chunked, uppercase_hex) {
    KlHttp1ChunkedDecoder dec;
    kl_http1_chunked_init(&dec);
    MockReader m = make_mock();

    /* "A" = 10 decimal */
    char body[32];
    memset(body, 'X', 10);
    char input[64];
    memcpy(input, "A\r\n", 3);
    memcpy(input + 3, body, 10);
    memcpy(input + 13, "\r\n0\r\n\r\n", 7);

    int rc = kl_http1_chunked_decode(&dec, input, 20, &m.base);
    ASSERT_EQ(rc, 1);
    ASSERT_EQ(m.len, (size_t)10);
}

UTEST(chunked, chunk_extensions) {
    KlHttp1ChunkedDecoder dec;
    kl_http1_chunked_init(&dec);
    MockReader m = make_mock();

    const char *input = "5;ext=val\r\nhello\r\n0\r\n\r\n";
    int rc = kl_http1_chunked_decode(&dec, input, strlen(input), &m.base);
    ASSERT_EQ(rc, 1);
    ASSERT_EQ(m.len, (size_t)5);
    ASSERT_TRUE(memcmp(m.data, "hello", 5) == 0);
}

UTEST(chunked, trailers) {
    KlHttp1ChunkedDecoder dec;
    kl_http1_chunked_init(&dec);
    MockReader m = make_mock();

    const char *input = "5\r\nhello\r\n0\r\n"
                        "Trailer-Key: value\r\n"
                        "\r\n";
    int rc = kl_http1_chunked_decode(&dec, input, strlen(input), &m.base);
    ASSERT_EQ(rc, 1);
    ASSERT_EQ(m.len, (size_t)5);
    ASSERT_TRUE(memcmp(m.data, "hello", 5) == 0);
}

UTEST(chunked, byte_at_a_time) {
    KlHttp1ChunkedDecoder dec;
    kl_http1_chunked_init(&dec);
    MockReader m = make_mock();

    const char *input = "5\r\nhello\r\n3\r\nfoo\r\n0\r\n\r\n";
    size_t total = strlen(input);
    int rc = 0;

    for (size_t i = 0; i < total; i++) {
        rc = kl_http1_chunked_decode(&dec, input + i, 1, &m.base);
        if (rc != 0) break;
    }
    ASSERT_EQ(rc, 1);
    ASSERT_EQ(m.len, (size_t)8);
    ASSERT_TRUE(memcmp(m.data, "hellofoo", 8) == 0);
}

UTEST(chunked, invalid_hex) {
    KlHttp1ChunkedDecoder dec;
    kl_http1_chunked_init(&dec);
    MockReader m = make_mock();

    const char *input = "5G\r\nhello\r\n0\r\n\r\n";
    int rc = kl_http1_chunked_decode(&dec, input, strlen(input), &m.base);
    ASSERT_EQ(rc, -1);
}

UTEST(chunked, overflow_hex) {
    KlHttp1ChunkedDecoder dec;
    kl_http1_chunked_init(&dec);
    MockReader m = make_mock();

    /* 17 hex digits: exceeds 16-digit max */
    const char *input = "12345678901234567\r\n";
    int rc = kl_http1_chunked_decode(&dec, input, strlen(input), &m.base);
    ASSERT_EQ(rc, -1);
}

UTEST(chunked, missing_crlf) {
    KlHttp1ChunkedDecoder dec;
    kl_http1_chunked_init(&dec);
    MockReader m = make_mock();

    /* LF without CR after chunk size */
    const char *input = "5\nhello\r\n0\r\n\r\n";
    int rc = kl_http1_chunked_decode(&dec, input, strlen(input), &m.base);
    ASSERT_EQ(rc, -1);
}

UTEST(chunked, reader_reject) {
    KlHttp1ChunkedDecoder dec;
    kl_http1_chunked_init(&dec);
    MockReader m = make_mock();
    m.reject_after = 3;  /* reject after 3 bytes */

    const char *input = "5\r\nhello\r\n0\r\n\r\n";
    int rc = kl_http1_chunked_decode(&dec, input, strlen(input), &m.base);
    ASSERT_EQ(rc, -1);
}

UTEST(chunked, null_reader_discard) {
    KlHttp1ChunkedDecoder dec;
    kl_http1_chunked_init(&dec);

    /* NULL reader: data is consumed but discarded */
    const char *input = "5\r\nhello\r\n0\r\n\r\n";
    int rc = kl_http1_chunked_decode(&dec, input, strlen(input), NULL);
    ASSERT_EQ(rc, 1);
    ASSERT_EQ(dec.total_body, (size_t)5);
}

UTEST(chunked, multiple_trailers) {
    KlHttp1ChunkedDecoder dec;
    kl_http1_chunked_init(&dec);
    MockReader m = make_mock();

    const char *input = "3\r\nabc\r\n0\r\n"
                        "Trailer1: val1\r\n"
                        "Trailer2: val2\r\n"
                        "\r\n";
    int rc = kl_http1_chunked_decode(&dec, input, strlen(input), &m.base);
    ASSERT_EQ(rc, 1);
    ASSERT_EQ(m.len, (size_t)3);
    ASSERT_TRUE(memcmp(m.data, "abc", 3) == 0);
}

UTEST(chunked, split_across_calls) {
    KlHttp1ChunkedDecoder dec;
    kl_http1_chunked_init(&dec);
    MockReader m = make_mock();

    /* Split in the middle of chunk data */
    const char *p1 = "5\r\nhel";
    const char *p2 = "lo\r\n0\r\n\r\n";

    int rc = kl_http1_chunked_decode(&dec, p1, strlen(p1), &m.base);
    ASSERT_EQ(rc, 0);

    rc = kl_http1_chunked_decode(&dec, p2, strlen(p2), &m.base);
    ASSERT_EQ(rc, 1);
    ASSERT_EQ(m.len, (size_t)5);
    ASSERT_TRUE(memcmp(m.data, "hello", 5) == 0);
}

UTEST(chunked, no_digits_before_cr) {
    KlHttp1ChunkedDecoder dec;
    kl_http1_chunked_init(&dec);
    MockReader m = make_mock();

    /* CR with no hex digits: error */
    const char *input = "\r\n";
    int rc = kl_http1_chunked_decode(&dec, input, strlen(input), &m.base);
    ASSERT_EQ(rc, -1);
}

UTEST(chunked, no_digits_before_semicolon) {
    KlHttp1ChunkedDecoder dec;
    kl_http1_chunked_init(&dec);
    MockReader m = make_mock();

    /* Semicolon with no hex digits: error */
    const char *input = ";ext\r\n";
    int rc = kl_http1_chunked_decode(&dec, input, strlen(input), &m.base);
    ASSERT_EQ(rc, -1);
}

/* --- Extensions and trailers: line endings, control bytes, length (the chunk-extension smuggling
 * class). A front end that ends a chunk-size line at a bare LF frames the body differently from a
 * decoder that skips to the next CR, so a bare LF, and any control byte, is an error; and the bytes
 * of an extension or a trailer section are capped (they count toward no body limit). --- */

/* Feed `s` whole, then again one byte at a time; both verdicts must equal `want`. */
static int decode_both_ways(const char *s, size_t n, int want) {
    KlHttp1ChunkedDecoder dec;
    kl_http1_chunked_init(&dec);
    if (kl_http1_chunked_decode(&dec, s, n, NULL) != want) return 0;
    kl_http1_chunked_init(&dec);
    int rc = 0;
    for (size_t i = 0; i < n && rc == 0; i++) rc = kl_http1_chunked_decode(&dec, s + i, 1, NULL);
    return rc == want;
}

UTEST(chunked, extension_bare_lf_rejected) {
    /* Decoded as "5;x" + LF here, the next line is the data; skipped to the CR, "hello" became
     * part of the extension and the data started after it. */
    const char *input = "5;x\nhello\r\n0\r\n\r\n";
    ASSERT_TRUE(decode_both_ways(input, strlen(input), -1));
}

UTEST(chunked, extension_control_byte_rejected) {
    const char in1[] = "5;a\x01" "b\r\nhello\r\n0\r\n\r\n";
    ASSERT_TRUE(decode_both_ways(in1, sizeof in1 - 1, -1));
    const char in2[] = "5;a\x7f\r\nhello\r\n0\r\n\r\n";
    ASSERT_TRUE(decode_both_ways(in2, sizeof in2 - 1, -1));
    const char in3[] = "5;a\0b\r\nhello\r\n0\r\n\r\n";
    ASSERT_TRUE(decode_both_ways(in3, sizeof in3 - 1, -1));
}

UTEST(chunked, extension_lone_cr_rejected) {
    const char *input = "5;a\rb\r\nhello\r\n0\r\n\r\n";
    ASSERT_TRUE(decode_both_ways(input, strlen(input), -1));
}

UTEST(chunked, valid_extensions_accepted) {
    /* BWS (SP / HTAB) inside, several extensions, a quoted value, obs-text. */
    const char input[] = "5;a=1;\tb = \"q v\";c\x80\r\nhello\r\n0;last\r\n\r\n";
    ASSERT_TRUE(decode_both_ways(input, sizeof input - 1, 1));
    KlHttp1ChunkedDecoder dec;
    kl_http1_chunked_init(&dec);
    MockReader m = make_mock();
    ASSERT_EQ(kl_http1_chunked_decode(&dec, input, sizeof input - 1, &m.base), 1);
    ASSERT_EQ(m.len, (size_t)5);
    ASSERT_TRUE(memcmp(m.data, "hello", 5) == 0);
}

UTEST(chunked, over_long_extension_rejected) {
    static char input[20000];
    size_t n = 0;
    input[n++] = '5';
    input[n++] = ';';
    memset(input + n, 'a', 16384);
    n += 16384;
    memcpy(input + n, "\r\nhello\r\n0\r\n\r\n", 14);
    n += 14;
    ASSERT_TRUE(decode_both_ways(input, n, -1));
}

UTEST(chunked, moderate_extension_accepted) {
    static char input[2000];
    size_t n = 0;
    input[n++] = '5';
    input[n++] = ';';
    memset(input + n, 'a', 1000);
    n += 1000;
    memcpy(input + n, "\r\nhello\r\n0\r\n\r\n", 14);
    n += 14;
    ASSERT_TRUE(decode_both_ways(input, n, 1));
}

UTEST(chunked, trailer_bare_lf_rejected) {
    const char *in1 = "5\r\nhello\r\n0\r\nX: y\n\r\n";
    ASSERT_TRUE(decode_both_ways(in1, strlen(in1), -1));
    const char *in2 = "5\r\nhello\r\n0\r\n\n";            /* a bare-LF final line */
    ASSERT_TRUE(decode_both_ways(in2, strlen(in2), -1));
}

UTEST(chunked, trailer_control_byte_rejected) {
    const char in1[] = "5\r\nhello\r\n0\r\nX: \x01y\r\n\r\n";
    ASSERT_TRUE(decode_both_ways(in1, sizeof in1 - 1, -1));
    const char in2[] = "5\r\nhello\r\n0\r\nX: y\x7f\r\n\r\n";
    ASSERT_TRUE(decode_both_ways(in2, sizeof in2 - 1, -1));
    const char in3[] = "5\r\nhello\r\n0\r\nX: y\rz\r\n\r\n";   /* a lone CR */
    ASSERT_TRUE(decode_both_ways(in3, sizeof in3 - 1, -1));
}

UTEST(chunked, valid_trailers_accepted) {
    const char input[] = "5\r\nhello\r\n0\r\nA: 1\r\nB:\tv w \x80\r\n\r\n";
    ASSERT_TRUE(decode_both_ways(input, sizeof input - 1, 1));
}

UTEST(chunked, over_long_trailer_line_rejected) {
    static char input[20000];
    size_t n = 0;
    memcpy(input, "5\r\nhello\r\n0\r\nX: ", 16);
    n += 16;
    memset(input + n, 'v', 16384);
    n += 16384;
    memcpy(input + n, "\r\n\r\n", 4);
    n += 4;
    ASSERT_TRUE(decode_both_ways(input, n, -1));
}

UTEST(chunked, over_long_trailer_section_rejected) {
    /* Many short lines: each is small, the section is not. */
    static char input[40000];
    size_t n = 0;
    memcpy(input, "5\r\nhello\r\n0\r\n", 13);
    n += 13;
    for (int i = 0; i < 600; i++) {
        memcpy(input + n, "X-Trailer: 0123456789abcdef0123456789\r\n", 39);
        n += 39;
    }
    memcpy(input + n, "\r\n", 2);
    n += 2;
    ASSERT_TRUE(decode_both_ways(input, n, -1));
}

/* --- A caller's stop decision (kl_internal_http1_chunked_decode_used with a stop predicate). The decoder
 * asks after each on_data while input remains; a stop leaves the rest of the input undecoded and the
 * decoder where it was, so feeding that rest next gives the same body and the same outcome as a
 * decode that never stopped. --- */

typedef struct {
    MockReader m;
    int calls;          /* on_data calls so far */
    unsigned mask;      /* stop after on_data call k when bit (k-1) is set; ~0u: after every one */
    int asked;          /* times the predicate was consulted */
} StopReader;

static int stop_on_data(KlHttpBodyReader *self, const char *data, size_t len) {
    StopReader *r = (StopReader *)self;
    r->calls++;
    return mock_on_data(self, data, len);
}

static int stop_pred(void *ctx) {
    StopReader *r = ctx;
    r->asked++;
    return r->calls >= 1 && r->calls <= 32 && ((r->mask >> (r->calls - 1)) & 1u);
}

static StopReader make_stop_reader(unsigned mask) {
    StopReader r;
    memset(&r, 0, sizeof r);
    r.m = make_mock();
    r.m.base.on_data = stop_on_data;
    r.mask = mask;
    return r;
}

typedef struct {
    int rc;             /* 1 done, 0 needs more, -1 error */
    size_t end;         /* on a 1: offset in the input where the body ended */
    size_t len;         /* bytes delivered */
    char data[512];
    int stops;
} DecodeRun;

/* Decode `in` fed in pieces of `piece` bytes (0: whole), stopping where `mask` says and then
 * continuing on exactly the rest. Each stop must leave input undecoded and have decoded some. */
static int run_with_stops(const char *in, size_t n, size_t piece, unsigned mask, DecodeRun *out) {
    KlHttp1ChunkedDecoder dec;
    kl_http1_chunked_init(&dec);
    StopReader r = make_stop_reader(mask);
    memset(out, 0, sizeof *out);
    size_t pos = 0;
    int rc = 0;
    while (pos < n) {
        size_t avail = n - pos;
        if (piece && avail > piece) avail = piece;
        size_t used = 0;
        rc = kl_internal_http1_chunked_decode_used(&dec, in + pos, avail, &r.m.base, &used, stop_pred, &r, 0);
        if (rc == KL_HTTP1_CHUNKED_STOPPED) {
            if (used == 0 || used >= avail) return 0;            /* a stop always splits the input */
            if (dec.state != KL_HTTP1_CHUNK_DATA_CR) return 0;   /* only after a chunk's bytes */
            out->stops++;
            pos += used;
            rc = 0;
            continue;
        }
        if (rc == 1) { out->end = pos + used; break; }
        if (rc < 0) break;
        if (used != avail) return 0;
        pos += avail;
    }
    out->rc = rc;
    out->len = r.m.len;
    if (r.m.len > sizeof out->data) return 0;
    memcpy(out->data, r.m.data, r.m.len);
    return dec.total_body == r.m.len;
}

static int same_run(const DecodeRun *a, const DecodeRun *b) {
    return a->rc == b->rc && a->len == b->len && memcmp(a->data, b->data, a->len) == 0 &&
           (a->rc != 1 || a->end == b->end);
}

/* Every stop placement (one stop after each delivery, or after all of them) and every way of
 * feeding the input in pieces: the body, the outcome and where the body ended are the same as an
 * uninterrupted whole decode. Pieces of one byte put the stop point between a chunk's CR and LF,
 * and every later state at a feed boundary. */
static int stops_change_nothing(const char *in, size_t n) {
    DecodeRun ref, got;
    if (!run_with_stops(in, n, 0, 0, &ref) || ref.stops != 0) return 0;
    unsigned masks[34];
    int nm = 0;
    masks[nm++] = ~0u;
    for (int k = 0; k < 32; k++) masks[nm++] = 1u << k;
    for (size_t piece = 0; piece <= n; piece++) {
        for (int i = 0; i < nm; i++) {
            if (!run_with_stops(in, n, piece, masks[i], &got)) return 0;
            if (!same_run(&ref, &got)) return 0;
        }
    }
    return 1;
}

UTEST(chunked_stop, several_chunks_in_one_buffer) {
    const char *in = "5\r\nAAAAA\r\n5\r\nBBBBB\r\n5\r\nCCCCC\r\n0\r\n\r\n";
    ASSERT_TRUE(stops_change_nothing(in, strlen(in)));
    DecodeRun got;
    ASSERT_TRUE(run_with_stops(in, strlen(in), 0, ~0u, &got));
    ASSERT_EQ(got.stops, 3);                  /* after each chunk: the terminal chunk is never passed */
    ASSERT_EQ(got.rc, 1);
    ASSERT_EQ(got.len, (size_t)15);
    ASSERT_TRUE(memcmp(got.data, "AAAAABBBBBCCCCC", 15) == 0);
}

UTEST(chunked_stop, extensions_trailers_and_what_follows) {
    const char *in = "3;x=1\r\nabc\r\n4\r\ndefg\r\nA;e=\"v\"\r\n0123456789\r\n0;last\r\n"
                     "T: v\r\nU: w\r\n\r\nGET / HTTP/1.1\r\n";
    ASSERT_TRUE(stops_change_nothing(in, strlen(in)));
    DecodeRun got;
    ASSERT_TRUE(run_with_stops(in, strlen(in), 0, 1u, &got));
    ASSERT_EQ(got.rc, 1);
    ASSERT_EQ(got.end, strlen(in) - strlen("GET / HTTP/1.1\r\n"));   /* the pipelined request */
}

UTEST(chunked_stop, malformed_after_the_stop_point) {
    /* The error lies past the stop: it is found when the rest is fed, as without the stop. */
    const char *bad_crlf = "3\r\nabc\r\n3\r\ndefXX0\r\n\r\n";
    ASSERT_TRUE(stops_change_nothing(bad_crlf, strlen(bad_crlf)));
    const char *bad_size = "3\r\nabc\r\nzz\r\n";
    ASSERT_TRUE(stops_change_nothing(bad_size, strlen(bad_size)));
    DecodeRun got;
    ASSERT_TRUE(run_with_stops(bad_size, strlen(bad_size), 0, ~0u, &got));
    ASSERT_EQ(got.stops, 1);
    ASSERT_EQ(got.rc, -1);
    ASSERT_EQ(got.len, (size_t)3);
}

UTEST(chunked_stop, incomplete_body_needs_more_either_way) {
    const char *in = "4\r\nabcd\r\n6\r\nefgh";      /* the second chunk is short */
    ASSERT_TRUE(stops_change_nothing(in, strlen(in)));
    DecodeRun got;
    ASSERT_TRUE(run_with_stops(in, strlen(in), 0, ~0u, &got));
    ASSERT_EQ(got.rc, 0);
    ASSERT_EQ(got.len, (size_t)8);
}

/* The predicate is the caller's: asked only after an on_data with input left, never for a delivery
 * that ends the input, never without a reader, and never after a refused on_data (the error wins). */
UTEST(chunked_stop, asked_only_after_a_delivery_with_input_left) {
    KlHttp1ChunkedDecoder dec;
    StopReader r;
    size_t used;

    const char *ends = "5\r\nhello";             /* the delivery ends the input */
    kl_http1_chunked_init(&dec);
    r = make_stop_reader(~0u);
    ASSERT_EQ(kl_internal_http1_chunked_decode_used(&dec, ends, strlen(ends), &r.m.base, &used, stop_pred, &r, 0), 0);
    ASSERT_EQ(r.asked, 0);
    ASSERT_EQ(used, strlen(ends));
    ASSERT_EQ(dec.state, KL_HTTP1_CHUNK_DATA_CR);

    const char *two = "1\r\na\r\n1\r\nb\r\n0\r\n\r\n";
    kl_http1_chunked_init(&dec);                 /* no reader: nothing is delivered, nothing asked */
    r = make_stop_reader(~0u);
    ASSERT_EQ(kl_internal_http1_chunked_decode_used(&dec, two, strlen(two), NULL, &used, stop_pred, &r, 0), 1);
    ASSERT_EQ(r.asked, 0);

    kl_http1_chunked_init(&dec);                 /* a refused on_data is an error, not a stop */
    r = make_stop_reader(~0u);
    MockReader rej = make_mock();
    rej.reject_after = 1;
    const char *big = "2\r\nab\r\n0\r\n\r\n";
    ASSERT_EQ(kl_internal_http1_chunked_decode_used(&dec, big, strlen(big), &rej.base, &used, stop_pred, &r, 0), -1);
    ASSERT_EQ(r.asked, 0);
    ASSERT_EQ(dec.state, KL_HTTP1_CHUNK_ERROR);

    kl_http1_chunked_init(&dec);                 /* the public decoder never stops */
    MockReader m = make_mock();
    ASSERT_EQ(kl_http1_chunked_decode(&dec, two, strlen(two), &m.base), 1);
    ASSERT_EQ(m.len, (size_t)2);
}

/* Feed all of `in`, continuing on exactly the rest after each stop (each must split the input and
 * leave the decoder after a chunk's bytes). The outcome; *end is where the body ended on a 1. */
static int feed_through_stops(KlHttp1ChunkedDecoder *dec, StopReader *r, const char *in, size_t n,
                              size_t *end, int *bad) {
    size_t pos = 0, used = 0;
    for (;;) {
        int rc = kl_internal_http1_chunked_decode_used(dec, in + pos, n - pos, &r->m.base, &used, stop_pred, r, 0);
        if (rc != KL_HTTP1_CHUNKED_STOPPED) {
            *end = pos + used;
            return rc;
        }
        if (used == 0 || used >= n - pos || dec->state != KL_HTTP1_CHUNK_DATA_CR) *bad = 1;
        pos += used;
    }
}

/* Entered in each state with a predicate that always stops: the decoder runs that state's framing
 * as usual and stops only after a delivery, at the end of that chunk's bytes, with the rest left
 * for the next call; continuing on it until the input is used gives the uninterrupted result. */
UTEST(chunked_stop, stop_from_every_state) {
    static const struct {
        const char *prefix;              /* leaves the decoder in `state` */
        KlHttp1ChunkedState state;
        const char *rest;
    } cases[] = {
        { "",                        KL_HTTP1_CHUNK_SIZE,       "3\r\nabc\r\n2\r\nde\r\n0\r\n\r\n" },
        { "3",                       KL_HTTP1_CHUNK_SIZE,       "\r\nabc\r\n2\r\nde\r\n0\r\n\r\n" },
        { "3;ext",                   KL_HTTP1_CHUNK_EXT,        "=1\r\nabc\r\n2\r\nde\r\n0\r\n\r\n" },
        { "3\r",                     KL_HTTP1_CHUNK_SIZE_CR,    "\nabc\r\n2\r\nde\r\n0\r\n\r\n" },
        { "3\r\na",                  KL_HTTP1_CHUNK_DATA,       "bc\r\n2\r\nde\r\n0\r\n\r\n" },
        { "3\r\nabc",                KL_HTTP1_CHUNK_DATA_CR,    "\r\n2\r\nde\r\n0\r\n\r\n" },
        { "3\r\nabc\r",              KL_HTTP1_CHUNK_DATA_CR,    "\n2\r\nde\r\n0\r\n\r\n" },
        { "1\r\nz\r\n3\r\nabc\r\n2", KL_HTTP1_CHUNK_SIZE,       "\r\nde\r\n0\r\n\r\n" },
        { "3\r\nabc\r\n0\r\n",       KL_HTTP1_CHUNK_TRAILER,    "T: v\r\n\r\nNEXT" },
        { "3\r\nabc\r\n0\r\nT: v\r", KL_HTTP1_CHUNK_TRAILER_CR, "\n\r\nNEXT" },
        { "3\r\nabc\r\n0\r\n\r\n",   KL_HTTP1_CHUNK_DONE,       "NEXT" },
        { "3X",                      KL_HTTP1_CHUNK_ERROR,      "\r\nabc\r\n0\r\n\r\n" },
        { "3\r\nabc\r\n3\r\ndefX",   KL_HTTP1_CHUNK_ERROR,      "\r\n0\r\n\r\n" },
    };
    for (size_t k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        char whole[128];
        size_t pl = strlen(cases[k].prefix), rl = strlen(cases[k].rest);
        memcpy(whole, cases[k].prefix, pl);
        memcpy(whole + pl, cases[k].rest, rl);
        DecodeRun ref;
        ASSERT_TRUE(run_with_stops(whole, pl + rl, 0, 0, &ref));

        KlHttp1ChunkedDecoder dec;
        kl_http1_chunked_init(&dec);
        StopReader r = make_stop_reader(~0u);
        int bad = 0;
        size_t end = 0;
        int rc = feed_through_stops(&dec, &r, cases[k].prefix, pl, &end, &bad);
        ASSERT_EQ(dec.state, cases[k].state);
        if (rc == 0) {
            rc = feed_through_stops(&dec, &r, cases[k].rest, rl, &end, &bad);
            end += pl;
        }
        ASSERT_FALSE(bad);
        ASSERT_EQ(rc, ref.rc);
        if (rc == 1) ASSERT_EQ(end, ref.end);
        ASSERT_EQ(r.m.len, ref.len);
        ASSERT_TRUE(memcmp(r.m.data, ref.data, ref.len) == 0);
    }
}

/* --- The body limit (max_body): chunk data that would take the decoded body past it fails the
 * decode before any of it reaches the reader; exactly the limit passes. --- */

UTEST(chunked, max_body_exact_passes) {
    KlHttp1ChunkedDecoder dec;
    kl_http1_chunked_init(&dec);
    MockReader m = make_mock();
    const char *in = "4\r\nabcd\r\n6\r\nefghij\r\n0\r\n\r\n";
    ASSERT_EQ(kl_internal_http1_chunked_decode_used(&dec, in, strlen(in), &m.base, NULL, NULL, NULL, 10), 1);
    ASSERT_EQ(m.len, (size_t)10);
    ASSERT_EQ(dec.total_body, (size_t)10);
}

UTEST(chunked, max_body_crossing_chunk_not_delivered) {
    KlHttp1ChunkedDecoder dec;
    kl_http1_chunked_init(&dec);
    MockReader m = make_mock();
    const char *in = "4\r\nabcd\r\n7\r\nefghijk\r\n0\r\n\r\n";   /* 11 > 10 at the second chunk */
    ASSERT_EQ(kl_internal_http1_chunked_decode_used(&dec, in, strlen(in), &m.base, NULL, NULL, NULL, 10), -1);
    ASSERT_EQ(m.len, (size_t)4);                  /* the first chunk only */
    ASSERT_TRUE(memcmp(m.data, "abcd", 4) == 0);
    ASSERT_EQ(dec.state, KL_HTTP1_CHUNK_ERROR);
}

/* The crossing chunk split across two reads: the part that fits is delivered (still within the
 * limit), and the read that would pass it fails with nothing more delivered. */
UTEST(chunked, max_body_crossing_across_reads) {
    KlHttp1ChunkedDecoder dec;
    kl_http1_chunked_init(&dec);
    MockReader m = make_mock();
    const char *a = "c\r\nabcdef";                 /* a 12-byte chunk, 6 of its bytes */
    const char *b = "ghijkl\r\n0\r\n\r\n";
    ASSERT_EQ(kl_internal_http1_chunked_decode_used(&dec, a, strlen(a), &m.base, NULL, NULL, NULL, 10), 0);
    ASSERT_EQ(m.len, (size_t)6);
    ASSERT_EQ(kl_internal_http1_chunked_decode_used(&dec, b, strlen(b), &m.base, NULL, NULL, NULL, 10), -1);
    ASSERT_EQ(m.len, (size_t)6);
    ASSERT_TRUE(m.len <= 10);
}

/* 0 is no limit; the public kl_http1_chunked_decode() applies none. */
UTEST(chunked, max_body_zero_is_unbounded) {
    KlHttp1ChunkedDecoder dec;
    kl_http1_chunked_init(&dec);
    MockReader m = make_mock();
    const char *in = "4\r\nabcd\r\n7\r\nefghijk\r\n0\r\n\r\n";
    ASSERT_EQ(kl_internal_http1_chunked_decode_used(&dec, in, strlen(in), &m.base, NULL, NULL, NULL, 0), 1);
    ASSERT_EQ(m.len, (size_t)11);
    kl_http1_chunked_init(&dec);
    m = make_mock();
    ASSERT_EQ(kl_http1_chunked_decode(&dec, in, strlen(in), &m.base), 1);
    ASSERT_EQ(m.len, (size_t)11);
}

UTEST_MAIN();
