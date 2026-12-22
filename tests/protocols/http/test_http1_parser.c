#include "utest.h"
#include <keel/http1_parser.h>
#include <keel/http_body_reader.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

UTEST(parser, create_and_destroy) {
    KlAllocator a = kl_allocator_default();
    KlHttp1Parser *p = kl_http1_parser_llhttp(&a);
    ASSERT_TRUE(p != NULL);
    p->destroy(p);
}

UTEST(parser, parse_simple_get) {
    KlAllocator a = kl_allocator_default();
    KlHttp1Parser *p = kl_http1_parser_llhttp(&a);

    const char *raw = "GET /hello HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "\r\n";
    size_t len = strlen(raw);

    KlHttpRequest req;
    memset(&req, 0, sizeof(req));
    size_t consumed = 0;

    /* First parse returns HEADERS_OK */
    KlHttp1ParseResult result = p->parse(p, &req, raw, len, &consumed);
    ASSERT_EQ(result, KL_HTTP1_PARSE_HEADERS_OK);
    ASSERT_EQ(req.method_len, (size_t)3);
    ASSERT_EQ(memcmp(req.method, "GET", 3), 0);
    ASSERT_EQ(req.path_len, (size_t)6);
    ASSERT_EQ(memcmp(req.path, "/hello", 6), 0);
    ASSERT_EQ(req.version_major, 1);
    ASSERT_EQ(req.version_minor, 1);
    ASSERT_EQ(req.num_headers, 1);

    /* Resume with remaining data to complete */
    size_t leftover = len - consumed;
    if (leftover > 0) {
        size_t consumed2 = 0;
        result = p->parse(p, &req, raw + consumed, leftover, &consumed2);
        ASSERT_EQ(result, KL_HTTP1_PARSE_OK);
    }

    p->destroy(p);
}

UTEST(parser, parse_with_query) {
    KlAllocator a = kl_allocator_default();
    KlHttp1Parser *p = kl_http1_parser_llhttp(&a);

    const char *raw = "GET /search?q=test&page=2 HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "\r\n";
    size_t len = strlen(raw);

    KlHttpRequest req;
    memset(&req, 0, sizeof(req));
    size_t consumed = 0;

    KlHttp1ParseResult result = p->parse(p, &req, raw, len, &consumed);
    ASSERT_EQ(result, KL_HTTP1_PARSE_HEADERS_OK);
    ASSERT_EQ(req.path_len, (size_t)7);
    ASSERT_EQ(memcmp(req.path, "/search", 7), 0);
    ASSERT_TRUE(req.query != NULL);
    ASSERT_EQ(req.query_len, (size_t)13);
    ASSERT_EQ(memcmp(req.query, "q=test&page=2", 13), 0);

    p->destroy(p);
}

UTEST(parser, parse_post_with_body) {
    KlAllocator a = kl_allocator_default();
    KlHttp1Parser *p = kl_http1_parser_llhttp(&a);

    const char *raw = "POST /data HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Content-Length: 13\r\n"
                      "\r\n"
                      "{\"key\":\"val\"}";
    size_t len = strlen(raw);

    KlHttpRequest req;
    memset(&req, 0, sizeof(req));
    size_t consumed = 0;

    /* Headers first */
    KlHttp1ParseResult result = p->parse(p, &req, raw, len, &consumed);
    ASSERT_EQ(result, KL_HTTP1_PARSE_HEADERS_OK);
    ASSERT_EQ(req.method_len, (size_t)4);
    ASSERT_EQ(memcmp(req.method, "POST", 4), 0);
    ASSERT_EQ(req.content_length, (size_t)13);

    /* Set up buffer reader to receive body */
    KlHttpBodyReader *br = kl_http_body_reader_buffer(&a, &req, NULL);
    ASSERT_TRUE(br != NULL);
    req.body_reader = br;

    /* Resume parse with remaining data; body forwarded to reader */
    size_t leftover = len - consumed;
    ASSERT_TRUE(leftover > 0);
    size_t consumed2 = 0;
    result = p->parse(p, &req, raw + consumed, leftover, &consumed2);
    ASSERT_EQ(result, KL_HTTP1_PARSE_OK);

    KlHttpBufReader *buf = (KlHttpBufReader *)br;
    ASSERT_EQ(buf->len, (size_t)13);
    ASSERT_EQ(memcmp(buf->data, "{\"key\":\"val\"}", 13), 0);

    br->destroy(br);
    p->destroy(p);
}

UTEST(parser, parse_multiple_headers) {
    KlAllocator a = kl_allocator_default();
    KlHttp1Parser *p = kl_http1_parser_llhttp(&a);

    const char *raw = "GET / HTTP/1.1\r\n"
                      "Host: example.com\r\n"
                      "Accept: text/html\r\n"
                      "Connection: keep-alive\r\n"
                      "\r\n";
    size_t len = strlen(raw);

    KlHttpRequest req;
    memset(&req, 0, sizeof(req));
    size_t consumed = 0;

    KlHttp1ParseResult result = p->parse(p, &req, raw, len, &consumed);
    ASSERT_EQ(result, KL_HTTP1_PARSE_HEADERS_OK);
    ASSERT_EQ(req.num_headers, 3);

    p->destroy(p);
}

UTEST(parser, incomplete_request) {
    KlAllocator a = kl_allocator_default();
    KlHttp1Parser *p = kl_http1_parser_llhttp(&a);

    const char *raw = "GET /hello HTTP/1.1\r\n";
    size_t len = strlen(raw);

    KlHttpRequest req;
    memset(&req, 0, sizeof(req));
    size_t consumed = 0;

    KlHttp1ParseResult result = p->parse(p, &req, raw, len, &consumed);
    ASSERT_EQ(result, KL_HTTP1_PARSE_INCOMPLETE);

    p->destroy(p);
}

UTEST(parser, reset_between_requests) {
    KlAllocator a = kl_allocator_default();
    KlHttp1Parser *p = kl_http1_parser_llhttp(&a);

    const char *raw1 = "GET /first HTTP/1.1\r\nHost: localhost\r\n\r\n";
    KlHttpRequest req1;
    memset(&req1, 0, sizeof(req1));
    size_t consumed1 = 0;
    KlHttp1ParseResult r1 = p->parse(p, &req1, raw1, strlen(raw1), &consumed1);
    /* May get HEADERS_OK or OK depending on message completeness */
    ASSERT_TRUE(r1 == KL_HTTP1_PARSE_HEADERS_OK || r1 == KL_HTTP1_PARSE_OK);

    p->reset(p);

    const char *raw2 = "POST /second HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n";
    KlHttpRequest req2;
    memset(&req2, 0, sizeof(req2));
    size_t consumed2 = 0;
    KlHttp1ParseResult r2 = p->parse(p, &req2, raw2, strlen(raw2), &consumed2);
    ASSERT_TRUE(r2 == KL_HTTP1_PARSE_HEADERS_OK || r2 == KL_HTTP1_PARSE_OK);
    ASSERT_EQ(memcmp(req2.method, "POST", 4), 0);

    p->destroy(p);
}

UTEST(parser, chunked_cl_te_conflict) {
    KlAllocator a = kl_allocator_default();
    KlHttp1Parser *p = kl_http1_parser_llhttp(&a);

    /* Both Content-Length and Transfer-Encoding: chunked.
     * llhttp (correctly) rejects this as a parse error to prevent
     * CL/TE request smuggling. Our on_headers_complete zeroing of
     * content_length is defense-in-depth for other parser backends. */
    const char *raw = "POST /data HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Content-Length: 100\r\n"
                      "Transfer-Encoding: chunked\r\n"
                      "\r\n";
    size_t len = strlen(raw);

    KlHttpRequest req;
    memset(&req, 0, sizeof(req));
    size_t consumed = 0;

    KlHttp1ParseResult result = p->parse(p, &req, raw, len, &consumed);
    /* llhttp rejects conflicting CL+TE headers outright */
    ASSERT_EQ(result, KL_HTTP1_PARSE_ERROR);

    p->destroy(p);
}

UTEST(parser, chunked_te_only) {
    KlAllocator a = kl_allocator_default();
    KlHttp1Parser *p = kl_http1_parser_llhttp(&a);

    /* Transfer-Encoding: chunked without Content-Length */
    const char *raw = "POST /data HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Transfer-Encoding: chunked\r\n"
                      "\r\n";
    size_t len = strlen(raw);

    KlHttpRequest req;
    memset(&req, 0, sizeof(req));
    size_t consumed = 0;

    KlHttp1ParseResult result = p->parse(p, &req, raw, len, &consumed);
    ASSERT_EQ(result, KL_HTTP1_PARSE_HEADERS_OK);
    ASSERT_EQ(req.chunked, 1);
    ASSERT_EQ(req.content_length, (size_t)0);

    p->destroy(p);
}

/* A Content-Length that size_t cannot hold is refused, never truncated: 4294967296 would read as
 * 0 on a 32-bit build, and the body would then be parsed as the next request. Where size_t is 64
 * bits wide the value fits, and the parser reports it exactly. */
UTEST(parser, content_length_wider_than_size_t_is_refused) {
    KlAllocator a = kl_allocator_default();
    KlHttp1Parser *p = kl_http1_parser_llhttp(&a);

    const char *raw = "POST /data HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Content-Length: 4294967296\r\n"
                      "\r\n";
    size_t len = strlen(raw);

    KlHttpRequest req;
    memset(&req, 0, sizeof(req));
    size_t consumed = 0;

    KlHttp1ParseResult result = p->parse(p, &req, raw, len, &consumed);
    p->destroy(p);
    if ((uint64_t)SIZE_MAX < UINT64_C(4294967296)) {
        ASSERT_EQ(result, KL_HTTP1_PARSE_ERROR);
    } else {
        ASSERT_EQ(result, KL_HTTP1_PARSE_HEADERS_OK);
        ASSERT_EQ((uint64_t)req.content_length, UINT64_C(4294967296));
    }
}

/* Parse one request head in a single call; *req receives what the parser reported. */
static KlHttp1ParseResult parse_head(const char *raw, KlHttpRequest *req) {
    KlAllocator a = kl_allocator_default();
    KlHttp1Parser *p = kl_http1_parser_llhttp(&a);
    memset(req, 0, sizeof(*req));
    size_t consumed = 0;
    KlHttp1ParseResult result = p->parse(p, req, raw, strlen(raw), &consumed);
    p->destroy(p);
    return result;
}

/* RFC 9112 6.3: a request whose Transfer-Encoding does not end in chunked has no determinable
 * body length. It is refused at the end of its head, never reported as a body-less request: the
 * body would otherwise be parsed as the next request on the connection. */
UTEST(parser, te_not_ending_in_chunked_is_refused) {
    static const char *const codings[] = {
        "gzip", "identity", "xchunked", "chunkedx", "chunked;foo", "gzip;q=1", ",",
        "deflate, identity",
        "chunked, gzip",   /* llhttp refuses this one while reading the field */
    };
    for (size_t i = 0; i < sizeof codings / sizeof codings[0]; i++) {
        char raw[256];
        snprintf(raw, sizeof raw,
                 "POST /data HTTP/1.1\r\n"
                 "Host: localhost\r\n"
                 "Transfer-Encoding: %s\r\n"
                 "\r\n", codings[i]);
        KlHttpRequest req;
        KlHttp1ParseResult result = parse_head(raw, &req);
        if (result != KL_HTTP1_PARSE_ERROR)
            printf("  Transfer-Encoding: %s parsed as %d (chunked=%d keep_alive=%d)\n",
                   codings[i], (int)result, req.chunked, req.keep_alive);
        EXPECT_EQ(result, KL_HTTP1_PARSE_ERROR);
    }
}

/* A Transfer-Encoding field with no coding at all (empty, or whitespace only) does not end in
 * chunked either: it is refused, never read as a request without a body or framed by a
 * Content-Length beside it. */
UTEST(parser, te_without_a_coding_is_refused) {
    static const char *const fields[] = {
        "Transfer-Encoding:\r\n",
        "Transfer-Encoding: \r\n",
        "Transfer-Encoding: \t  \t\r\n",
        "transfer-encoding:\r\n",
        "Transfer-Encoding:\r\nContent-Length: 5\r\n",
        "Content-Length: 5\r\nTransfer-Encoding:\r\n",   /* llhttp refuses this order itself */
    };
    for (size_t i = 0; i < sizeof fields / sizeof fields[0]; i++) {
        char raw[256];
        snprintf(raw, sizeof raw,
                 "POST /data HTTP/1.1\r\n"
                 "Host: localhost\r\n"
                 "%s"
                 "\r\n", fields[i]);
        KlHttpRequest req;
        KlHttp1ParseResult result = parse_head(raw, &req);
        if (result != KL_HTTP1_PARSE_ERROR)
            printf("  field %zu parsed as %d (chunked=%d content_length=%zu keep_alive=%d)\n",
                   i, (int)result, req.chunked, req.content_length, req.keep_alive);
        EXPECT_EQ(result, KL_HTTP1_PARSE_ERROR);
    }
}

/* The same rule across two Transfer-Encoding lines: the last coding listed is the final one. */
UTEST(parser, te_split_over_two_lines_not_ending_in_chunked_is_refused) {
    KlHttpRequest req;
    KlHttp1ParseResult result = parse_head("POST /data HTTP/1.1\r\n"
                                           "Host: localhost\r\n"
                                           "Transfer-Encoding: chunked\r\n"
                                           "Transfer-Encoding: gzip\r\n"
                                           "\r\n", &req);
    ASSERT_EQ(result, KL_HTTP1_PARSE_ERROR);
}

/* A coding list that ends in chunked is framed by chunked and accepted. */
UTEST(parser, te_ending_in_chunked_is_accepted) {
    KlHttpRequest req;
    KlHttp1ParseResult result = parse_head("POST /data HTTP/1.1\r\n"
                                           "Host: localhost\r\n"
                                           "Transfer-Encoding: gzip, chunked\r\n"
                                           "\r\n", &req);
    ASSERT_EQ(result, KL_HTTP1_PARSE_HEADERS_OK);
    ASSERT_EQ(req.chunked, 1);
    ASSERT_EQ(req.keep_alive, 1);
    ASSERT_EQ(req.content_length, (size_t)0);
}

/* RFC 9112 6.1: an HTTP/1.0 request with Transfer-Encoding is answered and the connection closed,
 * whatever its Connection header asks for. */
UTEST(parser, http10_chunked_request_is_not_kept_alive) {
    KlHttpRequest req;
    KlHttp1ParseResult result = parse_head("POST /data HTTP/1.0\r\n"
                                           "Host: localhost\r\n"
                                           "Connection: keep-alive\r\n"
                                           "Transfer-Encoding: chunked\r\n"
                                           "\r\n", &req);
    ASSERT_EQ(result, KL_HTTP1_PARSE_HEADERS_OK);
    ASSERT_EQ(req.chunked, 1);
    ASSERT_EQ(req.keep_alive, 0);
}

/* An HTTP/1.0 request without Transfer-Encoding keeps the keep-alive it asks for. */
UTEST(parser, http10_keep_alive_without_te_is_kept) {
    KlHttpRequest req;
    KlHttp1ParseResult result = parse_head("POST /data HTTP/1.0\r\n"
                                           "Host: localhost\r\n"
                                           "Connection: keep-alive\r\n"
                                           "Content-Length: 0\r\n"
                                           "\r\n", &req);
    ASSERT_EQ(result, KL_HTTP1_PARSE_HEADERS_OK);
    ASSERT_EQ(req.keep_alive, 1);
}

UTEST_MAIN();
