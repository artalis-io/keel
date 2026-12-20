/*
 * libFuzzer harness for the HTTP parser, and for the chunked body decoder's stop property: decoding
 * that stops after arbitrary on_data calls (the caller's KlHttp1ChunkedStopFn) and then continues on
 * exactly the rest, fed in arbitrary pieces, gives the same body bytes and the same outcome (done,
 * error, needs more; on done, the same end of the body) as one uninterrupted decode. Only the way
 * the bytes are cut into on_data calls may differ. The decoder's body limit (max_body, the server's
 * max_body_size on a reader route), drawn from the input: whatever the cut, the reader is never
 * handed a byte past it, the decoded total never exceeds it, and a refusal is the same refusal.
 *
 * Build:
 *   make fuzz  (requires clang with -fsanitize=fuzzer support)
 *
 * Run:
 *   ./fuzz/fuzz_parser fuzz/corpus_parser/ -max_total_time=60
 */
#include <keel/allocator.h>
#include <keel/http1_parser.h>
#include <keel/http_request.h>
#include "../src/protocols/http/http1_chunked_internal.h"   /* kl_internal_http1_chunked_decode_used */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    KlHttpBodyReader base;
    unsigned char *buf;
    size_t len, cap;
    size_t limit;          /* > 0: refuse a delivery past this many bytes */
    size_t max_body;       /* > 0: the decoder's body limit (kl_internal_http1_chunked_decode_used) */
    size_t delivered;      /* every byte handed to on_data, refused deliveries included */
    unsigned calls;
    uint32_t mask;         /* stop after on_data call k when bit (k-1) % 32 is set */
} FzReader;

static int fz_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    FzReader *r = (FzReader *)self;
    r->calls++;
    if (n == 0 || r->len + n > r->cap) abort();               /* never empty, never past the input */
    r->delivered += n;
    if (r->max_body && r->delivered > r->max_body) abort();   /* never a byte past the body limit */
    if (r->limit && r->len + n > r->limit) return -1;
    memcpy(r->buf + r->len, d, n);
    r->len += n;
    return 0;
}
static void fz_noop(KlHttpBodyReader *self) { (void)self; }
static int fz_stop(void *ctx) {
    FzReader *r = ctx;
    return (int)((r->mask >> ((r->calls - 1) & 31u)) & 1u);
}

/* Decode `in` fed in pieces of `piece` bytes (0: whole), stopping where r->mask says. */
static int fz_decode(const unsigned char *in, size_t n, size_t piece, FzReader *r, size_t *end) {
    KlHttp1ChunkedDecoder dec;
    kl_http1_chunked_init(&dec);
    size_t pos = 0;
    int rc = 0;
    *end = 0;
    while (pos < n) {
        size_t avail = n - pos;
        if (piece && avail > piece) avail = piece;
        size_t used = 0;
        rc = kl_internal_http1_chunked_decode_used(&dec, (const char *)in + pos, avail, &r->base, &used,
                                          r->mask ? fz_stop : NULL, r, r->max_body);
        if (rc == KL_HTTP1_CHUNKED_STOPPED) {
            /* A stop splits the input, after a delivery, at the end of that chunk's bytes. */
            if (used == 0 || used >= avail || dec.state != KL_HTTP1_CHUNK_DATA_CR) abort();
            pos += used;
            rc = 0;
            continue;
        }
        if (rc == 1) { *end = pos + used; break; }
        if (rc < 0) break;
        if (used != avail) abort();
        pos += avail;
    }
    if (rc >= 0 && dec.total_body != r->len) abort();
    if (r->max_body && dec.total_body > r->max_body) abort();
    return rc;
}

static void chunked_stop_property(const unsigned char *in, size_t n, uint32_t mask, size_t piece,
                                  size_t limit, size_t max_body) {
    if (n == 0) return;
    unsigned char *a = malloc(n), *b = malloc(n);
    if (!a || !b) { free(a); free(b); return; }
    FzReader ra = { .base = { fz_on_data, fz_noop, fz_noop, fz_noop }, .buf = a, .cap = n,
                    .limit = limit, .max_body = max_body };
    FzReader rb = ra;
    rb.buf = b;
    rb.mask = mask ? mask : 1u;
    size_t ea = 0, eb = 0;
    int ca = fz_decode(in, n, 0, &ra, &ea);
    int cb = fz_decode(in, n, piece, &rb, &eb);
    if (ca != cb) abort();
    if (ca == 1 && ea != eb) abort();
    if (!limit && !max_body) {
        if (ra.len != rb.len || memcmp(a, b, ra.len) != 0) abort();
    } else {   /* a refusal cuts the body where a delivery crosses a limit: a common prefix */
        size_t m = ra.len < rb.len ? ra.len : rb.len;
        if (memcmp(a, b, m) != 0) abort();
        if (ca >= 0 && ra.len != rb.len) abort();
    }
    free(a);
    free(b);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    KlAllocator alloc = kl_allocator_default();
    KlHttp1Parser *parser = kl_http1_parser_llhttp(&alloc);
    if (!parser) return 0;

    KlHttpRequest req;
    memset(&req, 0, sizeof(req));

    size_t consumed = 0;
    KlHttp1ParseResult pr = parser->parse(parser, &req,
                                      (const char *)data, size, &consumed);

    /* If headers parsed, try feeding remaining bytes as body */
    if (pr == KL_HTTP1_PARSE_HEADERS_OK && consumed < size) {
        size_t body_consumed = 0;
        parser->parse(parser, &req,
                      (const char *)data + consumed, size - consumed,
                      &body_consumed);
    }

    parser->reset(parser);

    /* Second parse to exercise reset path */
    memset(&req, 0, sizeof(req));
    consumed = 0;
    parser->parse(parser, &req, (const char *)data, size, &consumed);

    parser->destroy(parser);

    /* The stop property: on the input as a chunked body after a 7-byte schedule (stop mask, piece
     * size, delivery limit, decoder body limit), and on the body of a chunked request. data[5]: bit
     * 0 selects the reader limit data[6]; bit 1 the decoder's body limit, 1 + data[5] >> 2 (1..64),
     * small enough for short inputs to cross it. */
    if (size > 7) {
        uint32_t mask = (uint32_t)data[0] | (uint32_t)data[1] << 8 | (uint32_t)data[2] << 16 |
                        (uint32_t)data[3] << 24;
        size_t piece = data[4];
        size_t limit = (data[5] & 1) ? (size_t)data[6] : 0;
        size_t max_body = (data[5] & 2) ? 1u + (size_t)(data[5] >> 2) : 0;
        chunked_stop_property(data + 7, size - 7, mask, piece, limit, max_body);
    }
    parser = kl_http1_parser_llhttp(&alloc);
    if (parser) {
        memset(&req, 0, sizeof(req));
        consumed = 0;
        if (parser->parse(parser, &req, (const char *)data, size, &consumed) ==
                KL_HTTP1_PARSE_HEADERS_OK && req.chunked && consumed < size)
            chunked_stop_property(data + consumed, size - consumed, 0x55555555u ^ (uint32_t)size,
                                  size % 7, 0, (size % 3 == 1) ? 1u + size / 8u : 0);
        parser->destroy(parser);
    }
    return 0;
}
