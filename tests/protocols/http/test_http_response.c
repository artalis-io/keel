#include "utest.h"
#include <keel/http_response.h>
#include <keel/http_sse.h>
#include <keel/event_ctx.h>
#include <keel/socket.h>
#include <keel/tls.h>
#include "event_caps.h"   /* kl_event_caps: the loop's drive model decides the stream writer */
#include "http_response_internal.h"
#include "http_conn_internal.h"       /* white box: a response embedded in its connection */
#include "http_internal.h"            /* white box: conn_write / conn_write_all on a marked session */
#include <keel/http_compress.h>
#include "net_compat.h"
#include <string.h>
#include <stdlib.h>
#include <fcntl.h>
#include <errno.h>

UTEST(response, init_and_free) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);
    ASSERT_TRUE(res.hdr_buf != NULL);
    ASSERT_EQ(res.status, 200);
    kl_http_response_free(&res);
}

UTEST(response, stream_writev_rejects_length_sum_overflow) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);
    res.body_mode = KL_HTTP_BODY_STREAM;   /* an open stream: one that was not is refused first */
    res.headers_sent = 1;
    KlIoVec iov[2] = {
        { .base = (void *)"x", .len = SIZE_MAX },
        { .base = (void *)"y", .len = 1 },
    };

    ASSERT_EQ(kl_http_response_stream_writev(&res, iov, 2), -1);
    ASSERT_EQ(res.stream_error, 1);
    kl_http_response_free(&res);
}

UTEST(response, set_status) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);
    kl_http_response_status(&res, 404);
    ASSERT_EQ(res.status, 404);
    kl_http_response_free(&res);
}

UTEST(response, add_headers) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);
    kl_http_response_header(&res, "Content-Type", "text/plain");
    ASSERT_TRUE(res.hdr_len > 0);
    ASSERT_TRUE(strstr(res.hdr_buf, "Content-Type: text/plain\r\n") != NULL);
    kl_http_response_free(&res);
}

UTEST(response, body_buffer) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);
    kl_http_response_body_borrow(&res, "hello", 5);
    ASSERT_EQ(res.body_mode, KL_HTTP_BODY_BUFFER);
    ASSERT_EQ(res.body_len, (size_t)5);
    ASSERT_EQ(memcmp(res.body, "hello", 5), 0);
    kl_http_response_free(&res);
}

UTEST(response, json_convenience) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);
    kl_http_response_json(&res, 200, "{\"ok\":true}", 11);
    ASSERT_EQ(res.status, 200);
    ASSERT_EQ(res.body_mode, KL_HTTP_BODY_BUFFER);
    ASSERT_TRUE(strstr(res.hdr_buf, "application/json") != NULL);
    kl_http_response_free(&res);
}

UTEST(response, error_convenience) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);
    kl_http_response_error(&res, 500, "Internal Server Error");
    ASSERT_EQ(res.status, 500);
    ASSERT_EQ(res.body_mode, KL_HTTP_BODY_BUFFER);
    kl_http_response_free(&res);
}

UTEST(response, send_to_pipe) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);

    int pipefd[2];
    ASSERT_EQ(kl_test_socketpair(pipefd), 0);

    res.conn_fd = pipefd[1];
    kl_http_response_json(&res, 200, "{\"ok\":true}", 11);

    int r = kl_http_response_send(&res);
    ASSERT_EQ(r, 0);
    kl_test_closesock(pipefd[1]);

    char buf[1024];
    kl_ssize_t n = kl_test_sockread(pipefd[0], buf, sizeof(buf) - 1);
    ASSERT_TRUE(n > 0);
    buf[n] = '\0';
    kl_test_closesock(pipefd[0]);

    /* Verify HTTP response format */
    ASSERT_TRUE(strstr(buf, "HTTP/1.1 200 OK\r\n") != NULL);
    ASSERT_TRUE(strstr(buf, "Content-Type: application/json\r\n") != NULL);
    ASSERT_TRUE(strstr(buf, "Content-Length: 11\r\n") != NULL);
    ASSERT_TRUE(strstr(buf, "{\"ok\":true}") != NULL);

    kl_http_response_free(&res);
}

UTEST(response, head_suppresses_body) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);

    int pipefd[2];
    ASSERT_EQ(kl_test_socketpair(pipefd), 0);

    res.conn_fd = pipefd[1];
    res.head_request = 1;
    kl_http_response_json(&res, 200, "{\"ok\":true}", 11);

    int r = kl_http_response_send(&res);
    ASSERT_EQ(r, 0);
    kl_test_closesock(pipefd[1]);

    char buf[1024];
    kl_ssize_t n = kl_test_sockread(pipefd[0], buf, sizeof(buf) - 1);
    ASSERT_TRUE(n > 0);
    buf[n] = '\0';
    kl_test_closesock(pipefd[0]);

    /* Headers should be present including Content-Length */
    ASSERT_TRUE(strstr(buf, "HTTP/1.1 200 OK\r\n") != NULL);
    ASSERT_TRUE(strstr(buf, "Content-Length: 11\r\n") != NULL);

    /* Body should NOT be present */
    char *body_start = strstr(buf, "\r\n\r\n");
    ASSERT_TRUE(body_start != NULL);
    body_start += 4;
    ASSERT_EQ((size_t)(n - (body_start - buf)), (size_t)0);

    kl_http_response_free(&res);
}

UTEST(response, keep_alive_conditional) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);

    int pipefd[2];
    ASSERT_EQ(kl_test_socketpair(pipefd), 0);

    res.conn_fd = pipefd[1];
    res.keep_alive = 0;
    kl_http_response_body_borrow(&res, "hi", 2);

    int r = kl_http_response_send(&res);
    ASSERT_EQ(r, 0);
    kl_test_closesock(pipefd[1]);

    char buf[1024];
    kl_ssize_t n = kl_test_sockread(pipefd[0], buf, sizeof(buf) - 1);
    ASSERT_TRUE(n > 0);
    buf[n] = '\0';
    kl_test_closesock(pipefd[0]);

    /* No keep-alive header when flag is 0 */
    ASSERT_TRUE(strstr(buf, "Connection: keep-alive") == NULL);

    /* Now test with keep_alive = 1 */
    kl_http_response_free(&res);
    kl_http_response_init(&res, &a);
    ASSERT_EQ(kl_test_socketpair(pipefd), 0);
    res.conn_fd = pipefd[1];
    res.keep_alive = 1;
    kl_http_response_body_borrow(&res, "hi", 2);

    r = kl_http_response_send(&res);
    ASSERT_EQ(r, 0);
    kl_test_closesock(pipefd[1]);

    n = kl_test_sockread(pipefd[0], buf, sizeof(buf) - 1);
    ASSERT_TRUE(n > 0);
    buf[n] = '\0';
    kl_test_closesock(pipefd[0]);

    ASSERT_TRUE(strstr(buf, "Connection: keep-alive") != NULL);

    kl_http_response_free(&res);
}

UTEST(response, streaming_chunked) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);

    int pipefd[2];
    ASSERT_EQ(kl_test_socketpair(pipefd), 0);

    res.conn_fd = pipefd[1];
    kl_http_response_header(&res, "Content-Type", "text/plain");

    KlHttpResponseWriteFn write_fn;
    void *write_ctx;
    ASSERT_EQ(kl_http_response_begin_stream(&res, 200, &write_fn, &write_ctx), 0);

    write_fn(write_ctx, "hello", 5);
    write_fn(write_ctx, " world", 6);

    ASSERT_EQ(kl_http_response_end_stream(&res), 0);
    kl_test_closesock(pipefd[1]);

    char buf[2048];
    kl_ssize_t n = kl_test_sockread(pipefd[0], buf, sizeof(buf) - 1);
    ASSERT_TRUE(n > 0);
    buf[n] = '\0';
    kl_test_closesock(pipefd[0]);

    /* Verify chunked encoding */
    ASSERT_TRUE(strstr(buf, "Transfer-Encoding: chunked\r\n") != NULL);
    ASSERT_TRUE(strstr(buf, "5\r\nhello\r\n") != NULL);
    ASSERT_TRUE(strstr(buf, "6\r\n world\r\n") != NULL);
    ASSERT_TRUE(strstr(buf, "0\r\n\r\n") != NULL);

    kl_http_response_free(&res);
}

/* A standalone streamed response whose event ctx names the built-in socket provider explicitly (as
 * KlHttpServerConfig.sockets = kl_socket_provider_posix() / _winsock() does). The stream writer
 * follows the loop's drive model, never the provider's capability bits (the provider advertises
 * datagram support, which must not be read as anything else):
 *   - readiness: a synchronous send/recv provider, so the chunks go out through kl_sock_send;
 *   - completion: output goes only through a pooled connection's output queue, which a standalone
 *     response does not have, so the stream is refused whatever the provider (as
 *     completion_output.a_streamed_response_outside_a_pooled_connection_is_refused). */
UTEST(response, streaming_chunked_explicit_builtin_provider) {
    KlAllocator a = kl_allocator_default();
    KlEventCtx ectx;
    ASSERT_EQ(kl_event_ctx_init(&ectx, &a), 0);
    int completion = (kl_event_caps(&ectx.loop) & KL_EVENT_CAP_COMPLETION) != 0;
#ifdef _WIN32
    ectx.sockets = kl_socket_provider_winsock();
#else
    ectx.sockets = kl_socket_provider_posix();
#endif

    KlHttpResponse res;
    kl_http_response_init(&res, &a);
    res.ctx = &ectx;

    int pipefd[2];
    ASSERT_EQ(kl_test_socketpair(pipefd), 0);
    res.conn_fd = pipefd[1];

    /* Every outcome is captured first and asserted after the fds, response and ctx are released. */
    KlHttpResponseWriteFn write_fn = NULL;
    void *write_ctx = NULL;
    int begin = kl_http_response_begin_stream(&res, 200, &write_fn, &write_ctx);
    int w1 = -1, w2 = -1, end = -1;
    if (begin == 0) {
        w1 = write_fn(write_ctx, "hello", 5);
        w2 = write_fn(write_ctx, " world", 6);
    }
    int st_err = res.stream_error;
    if (begin == 0) end = kl_http_response_end_stream(&res);
    kl_test_closesock(pipefd[1]);

    char buf[2048];
    kl_ssize_t n = kl_test_sockread(pipefd[0], buf, sizeof(buf) - 1);
    kl_test_closesock(pipefd[0]);
    kl_http_response_free(&res);
    kl_event_ctx_free(&ectx);

    if (completion) {
        ASSERT_EQ(begin, -1);   /* the status line already goes through the stream writer: refused */
        ASSERT_EQ(st_err, 1);
        ASSERT_TRUE(n <= 0);    /* nothing was sent synchronously on the loop thread */
        return;
    }
    ASSERT_EQ(begin, 0);   /* the status line and headers already go through the stream writer */
    ASSERT_EQ(w1, 0);
    ASSERT_EQ(w2, 0);
    ASSERT_EQ(st_err, 0);
    ASSERT_EQ(end, 0);
    ASSERT_TRUE(n > 0);
    buf[n] = '\0';
    ASSERT_TRUE(strstr(buf, "5\r\nhello\r\n") != NULL);
    ASSERT_TRUE(strstr(buf, "6\r\n world\r\n") != NULL);
    ASSERT_TRUE(strstr(buf, "0\r\n\r\n") != NULL);
}

/* ── Audit coverage tests ───────────────────────────────────────────── */

UTEST(response, reset_reuses_buffer) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);

    kl_http_response_header(&res, "X-Test", "value");
    ASSERT_TRUE(res.hdr_len > 0);

    char *old_buf = res.hdr_buf;
    size_t old_cap = res.hdr_cap;
    kl_http_response_reset(&res);

    /* Buffer pointer and capacity preserved after reset */
    ASSERT_EQ(res.hdr_buf, old_buf);
    ASSERT_EQ(res.hdr_cap, old_cap);
    /* Header content cleared */
    ASSERT_EQ(res.hdr_len, (size_t)0);
    /* Status reset to 200 */
    ASSERT_EQ(res.status, 200);

    kl_http_response_free(&res);
}

UTEST(response, file_mode) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);

    kl_http_response_file(&res, 42, 1024);
    ASSERT_EQ(res.body_mode, KL_HTTP_BODY_FILE);
    ASSERT_EQ(res.file_fd, 42);
    ASSERT_EQ(res.file_size, (uint64_t)1024);
    ASSERT_EQ(res.file_offset, (uint64_t)0);

    /* Prevent close(42) from hitting a real fd */
    res.file_fd = -1;
    kl_http_response_free(&res);
}

UTEST(response, body_null_data_ignored) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);

    /* NULL data with len > 0 should be silently ignored */
    kl_http_response_body_borrow(&res, NULL, 100);
    /* body_mode should remain unset (0) */
    ASSERT_EQ(res.body_mode, 0);

    kl_http_response_free(&res);
}

UTEST(response, header_injection_rejected) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);

    /* Headers with \r\n in name or value should be silently dropped */
    kl_http_response_header(&res, "X-Evil\r\nInjection", "value");
    ASSERT_EQ(res.hdr_len, (size_t)0);

    kl_http_response_header(&res, "X-Good", "value\r\nInjection: bad");
    ASSERT_EQ(res.hdr_len, (size_t)0);

    kl_http_response_free(&res);
}

/* ── Fix 1: Response API return values ──────────────────────────────── */

UTEST(response, header_returns_0_on_success) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);
    ASSERT_EQ(kl_http_response_header(&res, "Content-Type", "text/plain"), 0);
    ASSERT_EQ(kl_http_response_header(&res, "X-Custom", "value"), 0);
    kl_http_response_free(&res);
}

UTEST(response, header_returns_minus1_on_crlf) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);
    ASSERT_EQ(kl_http_response_header(&res, "X-Evil\r\n", "value"), -1);
    ASSERT_EQ(kl_http_response_header(&res, "X-Good", "val\r\nue"), -1);
    ASSERT_EQ(kl_http_response_header(&res, NULL, "value"), -1);
    ASSERT_EQ(kl_http_response_header(&res, "X-Good", NULL), -1);
    /* Header buffer should be untouched after failures */
    ASSERT_EQ(res.hdr_len, (size_t)0);
    kl_http_response_free(&res);
}

/* Failing allocator for rollback tests */
static void *fail_malloc(void *ctx, size_t size) {
    (void)ctx; (void)size; return NULL;
}
static void *fail_realloc(void *ctx, void *ptr, size_t old, size_t new_size) {
    (void)ctx; (void)ptr; (void)old; (void)new_size; return NULL;
}
static void fail_free(void *ctx, void *ptr, size_t size) {
    (void)ctx; (void)ptr; (void)size;
}

UTEST(response, header_rollback_on_alloc_failure) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);

    /* Add a header that succeeds */
    ASSERT_EQ(kl_http_response_header(&res, "X-First", "ok"), 0);
    size_t len_after_first = res.hdr_len;
    ASSERT_TRUE(len_after_first > 0);

    /* Switch to failing allocator: cap stays small so next append triggers realloc */
    KlAllocator fail = { .malloc = fail_malloc, .realloc = fail_realloc, .free = fail_free };
    res.alloc = &fail;
    /* Force a realloc by filling remaining capacity */
    res.hdr_len = res.hdr_cap;  /* pretend buffer is full */

    int rc = kl_http_response_header(&res, "X-Huge", "this-should-fail");
    ASSERT_EQ(rc, -1);
    /* hdr_len should be rolled back to what we set (hdr_cap) */
    ASSERT_EQ(res.hdr_len, res.hdr_cap);

    /* Restore original allocator for cleanup */
    res.alloc = &a;
    res.hdr_len = len_after_first;  /* restore valid state for free */
    kl_http_response_free(&res);
}

UTEST(response, body_copy_returns_minus1_on_alloc_failure) {
    KlAllocator fail = { .malloc = fail_malloc, .realloc = fail_realloc, .free = fail_free };
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);

    /* Switch to failing allocator */
    res.alloc = &fail;
    int rc = kl_http_response_body_copy(&res, "hello", 5);
    ASSERT_EQ(rc, -1);

    /* Restore for cleanup */
    res.alloc = &a;
    kl_http_response_free(&res);
}

/* An allocator that fails on request and otherwise uses the default one, so a test can let one
 * body_copy succeed and make the next one fail on the same response. */
typedef struct { KlAllocator base; int fail; } SwitchAlloc;
static void *switch_malloc(void *ctx, size_t size) {
    SwitchAlloc *s = ctx;
    return s->fail ? NULL : s->base.malloc(s->base.ctx, size);
}
static void *switch_realloc(void *ctx, void *ptr, size_t old, size_t new_size) {
    SwitchAlloc *s = ctx;
    return s->fail ? NULL : s->base.realloc(s->base.ctx, ptr, old, new_size);
}
static void switch_free(void *ctx, void *ptr, size_t size) {
    SwitchAlloc *s = ctx;
    s->base.free(s->base.ctx, ptr, size);
}
static KlAllocator switch_alloc(SwitchAlloc *s) {
    s->base = kl_allocator_default();
    s->fail = 0;
    KlAllocator a = { .malloc = switch_malloc, .realloc = switch_realloc, .free = switch_free,
                      .ctx = s };
    return a;
}

/* A failed body_copy leaves the response as it was: the previous owned body, its length, mode and
 * ownership, and that body is what a send then transmits. */
UTEST(response, body_copy_failure_keeps_the_previous_owned_body) {
    SwitchAlloc sa;
    KlAllocator a = switch_alloc(&sa);
    KlHttpResponse res;
    ASSERT_EQ(kl_http_response_init(&res, &a), 0);

    char first[48];
    memset(first, 'P', sizeof first);
    ASSERT_EQ(kl_http_response_body_copy(&res, first, sizeof first), 0);
    const char *body = res.body;
    char *owned = res.body_owned;
    size_t owned_size = res.body_owned_size;

    sa.fail = 1;
    ASSERT_EQ(kl_http_response_body_copy(&res, "replacement", 11), -1);
    sa.fail = 0;

    EXPECT_EQ(res.body_mode, KL_HTTP_BODY_BUFFER);
    EXPECT_TRUE(res.body == body);
    EXPECT_TRUE(res.body_owned == owned);
    EXPECT_EQ(res.body_owned_size, owned_size);
    EXPECT_EQ(res.body_len, sizeof first);
    EXPECT_EQ(memcmp(res.body, first, sizeof first), 0);

    int sv[2];
    ASSERT_EQ(kl_test_socketpair(sv), 0);
    res.conn_fd = sv[1];
    ASSERT_EQ(kl_http_response_send(&res), 0);
    kl_test_closesock(sv[1]);
    char buf[1024];
    size_t got = 0;
    for (;;) {
        kl_ssize_t n = kl_test_sockread(sv[0], buf + got, sizeof buf - 1 - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    buf[got] = '\0';
    kl_test_closesock(sv[0]);
    EXPECT_TRUE(strstr(buf, "Content-Length: 48\r\n") != NULL);
    const char *sep = strstr(buf, "\r\n\r\n");
    ASSERT_TRUE(sep != NULL);
    EXPECT_EQ(got - (size_t)(sep + 4 - buf), sizeof first);
    EXPECT_EQ(memcmp(sep + 4, first, sizeof first), 0);

    kl_http_response_free(&res);
}

/* The same holds for a borrowed body: a failed copy neither drops it nor claims ownership. */
UTEST(response, body_copy_failure_keeps_a_borrowed_body) {
    SwitchAlloc sa;
    KlAllocator a = switch_alloc(&sa);
    KlHttpResponse res;
    ASSERT_EQ(kl_http_response_init(&res, &a), 0);
    static const char lent[] = "borrowed";
    kl_http_response_body_borrow(&res, lent, sizeof lent - 1);

    sa.fail = 1;
    ASSERT_EQ(kl_http_response_body_copy(&res, "other", 5), -1);
    sa.fail = 0;
    EXPECT_EQ(res.body_mode, KL_HTTP_BODY_BUFFER);
    EXPECT_TRUE(res.body == lent);
    EXPECT_EQ(res.body_len, sizeof lent - 1);
    EXPECT_TRUE(res.body_owned == NULL);
    EXPECT_EQ(res.body_owned_size, (size_t)0);

    /* And a response with no body yet keeps none. */
    KlHttpResponse empty;
    ASSERT_EQ(kl_http_response_init(&empty, &a), 0);
    sa.fail = 1;
    ASSERT_EQ(kl_http_response_body_copy(&empty, "other", 5), -1);
    sa.fail = 0;
    EXPECT_EQ(empty.body_mode, KL_HTTP_BODY_NONE);
    EXPECT_TRUE(empty.body_owned == NULL);
    EXPECT_EQ(empty.body_len, (size_t)0);

    kl_http_response_free(&empty);
    kl_http_response_free(&res);
}

/* The source may lie inside the body the response already owns: it is copied before that body
 * is freed. */
UTEST(response, body_copy_from_the_current_owned_body) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    ASSERT_EQ(kl_http_response_init(&res, &a), 0);
    ASSERT_EQ(kl_http_response_body_copy(&res, "0123456789", 10), 0);
    ASSERT_EQ(kl_http_response_body_copy(&res, res.body + 3, 4), 0);
    EXPECT_EQ(res.body_len, (size_t)4);
    EXPECT_EQ(memcmp(res.body, "3456", 4), 0);
    EXPECT_TRUE(res.body == res.body_owned);

    /* A large owned body (above typical mmap thresholds), copied from an offset into itself. */
    enum { BIG = 200000, OFF = 10, SUB = 150000 };
    char *big = malloc(BIG);
    ASSERT_TRUE(big != NULL);
    for (size_t i = 0; i < BIG; i++) big[i] = (char)('a' + (i % 26));
    ASSERT_EQ(kl_http_response_body_copy(&res, big, BIG), 0);
    ASSERT_EQ(kl_http_response_body_copy(&res, res.body + OFF, SUB), 0);
    EXPECT_EQ(res.body_len, (size_t)SUB);
    EXPECT_EQ(memcmp(res.body, big + OFF, SUB), 0);
    free(big);
    kl_http_response_free(&res);
}

/* Length 0 sets an empty body (NULL data allowed) and frees an owned one; NULL with a length is
 * refused and changes nothing. */
UTEST(response, body_copy_empty_and_null_semantics) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    ASSERT_EQ(kl_http_response_init(&res, &a), 0);
    ASSERT_EQ(kl_http_response_body_copy(&res, "abc", 3), 0);
    const char *body = res.body;
    ASSERT_EQ(kl_http_response_body_copy(&res, NULL, 3), -1);
    EXPECT_TRUE(res.body == body);
    EXPECT_EQ(res.body_len, (size_t)3);
    ASSERT_EQ(kl_http_response_body_copy(&res, NULL, 0), 0);
    EXPECT_EQ(res.body_mode, KL_HTTP_BODY_BUFFER);
    EXPECT_EQ(res.body_len, (size_t)0);
    EXPECT_TRUE(res.body != NULL);
    EXPECT_TRUE(res.body_owned == NULL);
    EXPECT_EQ(res.body_owned_size, (size_t)0);
    kl_http_response_free(&res);
}

UTEST(response, body_copy_returns_0_on_success) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);
    ASSERT_EQ(kl_http_response_body_copy(&res, "hello", 5), 0);
    ASSERT_EQ(res.body_len, (size_t)5);
    ASSERT_EQ(memcmp(res.body, "hello", 5), 0);
    /* Empty body */
    ASSERT_EQ(kl_http_response_body_copy(&res, "", 0), 0);
    ASSERT_EQ(res.body_len, (size_t)0);
    kl_http_response_free(&res);
}

UTEST(response, json_returns_0_on_success) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);
    ASSERT_EQ(kl_http_response_json(&res, 200, "{}", 2), 0);
    ASSERT_EQ(res.status, 200);
    kl_http_response_free(&res);
}

UTEST(response, error_returns_0_on_success) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);
    ASSERT_EQ(kl_http_response_error(&res, 500, "fail"), 0);
    ASSERT_EQ(res.status, 500);
    kl_http_response_free(&res);
}

/* ── Fix 2: Buffer send partial/resume ─────────────────────────────── */

UTEST(response, buffer_send_returns_1_on_eagain) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);

    /* Use a socketpair so we can fill the send buffer */
    int sv[2];
    ASSERT_EQ(kl_test_socketpair(sv), 0);

    /* Set non-blocking */
    kl_test_set_nonblock(sv[0]);

    /* Fill the send buffer to trigger EAGAIN */
    char fill[65536];
    memset(fill, 'X', sizeof(fill));
    while (1) {
        kl_ssize_t w = kl_test_sockwrite(sv[0], fill, sizeof(fill));
        if (w < 0) break;
    }

    res.conn_fd = sv[0];
    kl_http_response_body_borrow(&res, "test body", 9);

    int r = kl_http_response_send(&res);
    /* Should return 1 (partial) or 0 (if EAGAIN returned 0 bytes, offset stays 0) */
    ASSERT_TRUE(r == 0 || r == 1);

    kl_test_closesock(sv[0]);
    kl_test_closesock(sv[1]);
    kl_http_response_free(&res);
}

UTEST(response, buffer_send_resumes_from_offset) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);

    int pipefd[2];
    ASSERT_EQ(kl_test_socketpair(pipefd), 0);

    res.conn_fd = pipefd[1];
    kl_http_response_body_borrow(&res, "hello world", 11);

    /* Send should complete (pipe has enough buffer) */
    int r;
    int iterations = 0;
    do {
        r = kl_http_response_send(&res);
        iterations++;
    } while (r == 1 && iterations < 100);
    ASSERT_EQ(r, 0);
    /* send_offset should equal total size */
    ASSERT_TRUE(res.send_offset > 0);

    kl_test_closesock(pipefd[1]);

    /* Verify output */
    char buf[1024];
    kl_ssize_t n = kl_test_sockread(pipefd[0], buf, sizeof(buf) - 1);
    ASSERT_TRUE(n > 0);
    buf[n] = '\0';
    kl_test_closesock(pipefd[0]);

    ASSERT_TRUE(strstr(buf, "HTTP/1.1 200 OK\r\n") != NULL);
    ASSERT_TRUE(strstr(buf, "hello world") != NULL);

    kl_http_response_free(&res);
}

UTEST(response, send_offset_reset_on_response_reset) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);
    res.send_offset = 42;
    kl_http_response_reset(&res);
    ASSERT_EQ(res.send_offset, (size_t)0);
    kl_http_response_free(&res);
}

/* Ending a stream on a HEAD response marks it ended. It returned early for HEAD (nothing to write)
 * before setting stream_ended, so a HEAD stream that reached SENDING never completed: readiness
 * spun on WRITE, and a completion loop held the slot. */
UTEST(response, end_stream_on_head_marks_the_stream_ended) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);
    res.head_request = 1;
    res.body_mode = KL_HTTP_BODY_STREAM;
    int rc = kl_http_response_end_stream(&res);
    int ended = res.stream_ended;
    kl_http_response_free(&res);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(ended, 1);                         /* was 0 */
}

/* ═══════════════════════════════════════════════════════════════════
 * Ending a stream twice must emit one terminating chunk, not two.
 *
 * kl_http_response_end_stream() guards on stream_error and on head_request, but never on the
 * stream_ended flag it sets itself. Called twice it writes "0\r\n\r\n" twice. One terminating chunk
 * is what ends a chunked body: the second one is not part of the response, it is the first thing the
 * client sees where the *next* response on the connection must start. And because stream_ended is
 * then 1, the server's "a stream that was never ended is never kept alive" rule does not fire, so on
 * a stream the driver does keep (which path it takes decides: docs/contracts/streaming.md) the stray
 * framing is already behind the client when the next response begins.
 * A handler closing its own stream and a helper that also closes it (kl_http_sse_end, a compress
 * wrapper) is an easy way to get there.
 *
 * The wire is the contract here, so these tests read it.
 * ═══════════════════════════════════════════════════════════════════ */

/* Occurrences of the chunked terminating chunk. The bodies below are fixed, so no chunk content can
 * be mistaken for it. */
static int count_terminators(const char *buf, size_t n) {
    int hits = 0;
    for (size_t i = 0; i + 5 <= n; i++)
        if (memcmp(buf + i, "0\r\n\r\n", 5) == 0) hits++;
    return hits;
}

/* Read everything currently on the pair. The writes under test are synchronous, so by the time the
 * calls have returned the whole of it is buffered. */
static size_t read_all_now(int fd, char *buf, size_t cap) {
    size_t total = 0;
    int first = 1;
    while (total + 1 < cap) {
        if (kl_test_poll1(fd, 0, first ? 300 : 0) <= 0) break;
        first = 0;
        long n = kl_test_sockread(fd, buf + total, cap - 1 - total);
        if (n <= 0) break;
        total += (size_t)n;
    }
    buf[total] = '\0';
    return total;
}

UTEST(response, a_stream_ended_twice_emits_one_terminating_chunk) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);
    int pipefd[2];
    ASSERT_EQ(kl_test_socketpair(pipefd), 0);
    res.conn_fd = pipefd[1];

    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    ASSERT_EQ(kl_http_response_begin_stream(&res, 200, &w, &wc), 0);
    w(wc, "abc", 3);

    int first = kl_http_response_end_stream(&res);
    int second = kl_http_response_end_stream(&res);
    int third = kl_http_response_end_stream(&res);
    kl_test_closesock(pipefd[1]);

    char buf[4096];
    size_t n = read_all_now(pipefd[0], buf, sizeof buf);
    kl_test_closesock(pipefd[0]);

    printf("  wire: %zu byte(s), terminating chunks: %d\n", n, count_terminators(buf, n));
    ASSERT_EQ(count_terminators(buf, n), 1);           /* was 3: one end per call */
    ASSERT_TRUE(strstr(buf, "3\r\nabc\r\n") != NULL);   /* the body is unchanged */
    /* The whole response ends at its terminator: nothing trails it. */
    ASSERT_EQ(n, strlen("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n0\r\n\r\n"));

    /* A stream that is already ended reports success again rather than turning into an error: a
     * caller that checks the return value must not be sent down a failure path for a no-op. */
    ASSERT_EQ(first, 0);
    ASSERT_EQ(second, 0);
    ASSERT_EQ(third, 0);

    kl_http_response_free(&res);
}

UTEST(response, a_repeated_end_stream_leaves_the_completed_stream_alone) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);
    int pipefd[2];
    ASSERT_EQ(kl_test_socketpair(pipefd), 0);
    res.conn_fd = pipefd[1];

    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    ASSERT_EQ(kl_http_response_begin_stream(&res, 200, &w, &wc), 0);
    w(wc, "abc", 3);
    ASSERT_EQ(kl_http_response_end_stream(&res), 0);

    int ended = res.stream_ended, err = res.stream_error, body_mode = (int)res.body_mode;
    ASSERT_EQ(res.drain_enabled, 1);

    ASSERT_EQ(kl_http_response_end_stream(&res), 0);

    /* No state transition of any kind on the second call: already terminal, and terminal is where
     * it must stay. No second error flag, no mode change, nothing newly buffered. */
    ASSERT_EQ(res.stream_ended, ended);
    ASSERT_EQ(res.stream_error, 0);
    ASSERT_EQ(err, 0);
    ASSERT_EQ((int)res.body_mode, body_mode);

    kl_test_closesock(pipefd[1]);
    kl_test_closesock(pipefd[0]);
    kl_http_response_free(&res);
}

/* The damage is what the next response on the same connection inherits. Reuse the response the way
 * the server does (kl_http_response_reset) and put a second, buffered response on the same socket. */
UTEST(response, the_next_response_after_a_double_ended_stream_starts_at_the_right_boundary) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);
    int pipefd[2];
    ASSERT_EQ(kl_test_socketpair(pipefd), 0);
    res.conn_fd = pipefd[1];

    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    ASSERT_EQ(kl_http_response_begin_stream(&res, 200, &w, &wc), 0);
    w(wc, "abc", 3);
    ASSERT_EQ(kl_http_response_end_stream(&res), 0);
    ASSERT_EQ(kl_http_response_end_stream(&res), 0);   /* the double close */

    /* Keep-alive reuse, exactly as the connection driver does it between requests. */
    kl_http_response_reset(&res);
    kl_http_response_status(&res, 200);
    kl_http_response_body_copy(&res, "SECOND", 6);
    ASSERT_EQ(kl_http_response_send(&res), 0);
    kl_test_closesock(pipefd[1]);

    char buf[8192];
    size_t n = read_all_now(pipefd[0], buf, sizeof buf);
    kl_test_closesock(pipefd[0]);

    printf("  two responses on one connection, %zu byte(s), terminators: %d\n", n,
           count_terminators(buf, n));
    ASSERT_EQ(count_terminators(buf, n), 1);

    /* Walk the wire as a client would: the first response ends at its terminator and the second
     * begins on the very next byte. A stray terminator makes this byte offset wrong. */
    const char *term = NULL;
    for (size_t i = 0; i + 5 <= n; i++)
        if (memcmp(buf + i, "0\r\n\r\n", 5) == 0) { term = buf + i; break; }
    ASSERT_TRUE(term != NULL);
    const char *next = term + 5;
    ASSERT_TRUE((size_t)(next - buf) < n);
    ASSERT_TRUE(strncmp(next, "HTTP/1.1 200 OK\r\n", sizeof("HTTP/1.1 200 OK\r\n") - 1) == 0);
    /* was: "0\r\n\r\nHTTP/1.1 200 OK..." -- the stray terminator occupied the boundary */
    ASSERT_TRUE(strstr(next, "SECOND") != NULL);

    kl_http_response_free(&res);
}

/* A failed termination is not a completed one: the failure must keep propagating, and the retry
 * must not be turned into a silent success by an idempotence guard. */
UTEST(response, a_failed_termination_keeps_failing_and_emits_nothing) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);
    int pipefd[2];
    ASSERT_EQ(kl_test_socketpair(pipefd), 0);
    res.conn_fd = pipefd[1];

    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    ASSERT_EQ(kl_http_response_begin_stream(&res, 200, &w, &wc), 0);
    w(wc, "abc", 3);

    /* Take the write target away, so terminating the stream fails at the transport. */
    kl_test_closesock(pipefd[1]);

    int first = kl_http_response_end_stream(&res);
    int second = kl_http_response_end_stream(&res);
    int third = kl_http_response_end_stream(&res);

    ASSERT_EQ(first, -1);      /* the transport failed */
    ASSERT_EQ(second, -1);     /* still failing: not converted into success */
    ASSERT_EQ(third, -1);
    ASSERT_EQ(res.stream_error, 1);
    ASSERT_EQ(res.stream_ended, 0);

    char buf[2048];
    size_t n = read_all_now(pipefd[0], buf, sizeof buf);
    kl_test_closesock(pipefd[0]);
    ASSERT_EQ(count_terminators(buf, n), 0);           /* the terminator never got out */
    ASSERT_TRUE(strstr(buf, "3\r\nabc\r\n") != NULL);   /* what was written before it did */

    kl_http_response_free(&res);
}

/* end_stream() with no stream to end (never begun) is refused and writes nothing. It used to put a
 * bare terminating chunk on the connection: the same bytes a stale end_stream() writes after the
 * response was reset for the connection's next request, where they precede that response. */
UTEST(response, end_stream_without_a_begin_stream_is_refused_and_writes_nothing) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);
    int pipefd[2];
    ASSERT_EQ(kl_test_socketpair(pipefd), 0);
    res.conn_fd = pipefd[1];

    int rc = kl_http_response_end_stream(&res);
    int ended_after = res.stream_ended;
    kl_test_closesock(pipefd[1]);

    char buf[2048];
    size_t n = read_all_now(pipefd[0], buf, sizeof buf);
    kl_test_closesock(pipefd[0]);

    printf("  end_stream with no begin_stream: rc=%d, %zu byte(s), terminators=%d\n",
           rc, n, count_terminators(buf, n));
    ASSERT_EQ(rc, -1);                       /* no stream: nothing to end */
    ASSERT_EQ(ended_after, 0);
    ASSERT_EQ(n, (size_t)0);                 /* was: a bare "0\r\n\r\n" */

    kl_http_response_free(&res);
}

/* Send a response with `code` over a socket pair; return 1 if the wire starts with `expect`. */
static int status_line_is(int code, const char *expect) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    if (kl_http_response_init(&res, &a) < 0) return 0;
    int sv[2];
    if (kl_test_socketpair(sv) != 0) { kl_http_response_free(&res); return 0; }
    res.conn_fd = sv[1];
    kl_http_response_status(&res, code);
    kl_http_response_body_borrow(&res, "x", 1);
    int rc = kl_http_response_send(&res);
    kl_test_closesock(sv[1]);
    char buf[512];
    kl_ssize_t n = kl_test_sockread(sv[0], buf, sizeof(buf) - 1);
    kl_test_closesock(sv[0]);
    kl_http_response_free(&res);
    if (rc != 0 || n <= 0) return 0;
    buf[n] = '\0';
    size_t el = strlen(expect);
    int ok = ((size_t)n >= el && memcmp(buf, expect, el) == 0);
    if (!ok) {
        char *eol = strstr(buf, "\r\n");
        if (eol) *eol = '\0';
        printf("  status %d sent as \"%s\"\n", code, buf);
    }
    return ok;
}

/* A valid status code goes out as itself: with its reason phrase when it is a registered code,
 * with an empty reason (allowed by HTTP/1.1) when it is not. Only a code outside 100-599 is
 * replaced, by 500. */
UTEST(response, status_line_keeps_every_valid_code) {
    ASSERT_TRUE(status_line_is(200, "HTTP/1.1 200 OK\r\n"));
    ASSERT_TRUE(status_line_is(404, "HTTP/1.1 404 Not Found\r\n"));
    ASSERT_TRUE(status_line_is(412, "HTTP/1.1 412 Precondition Failed\r\n"));
    ASSERT_TRUE(status_line_is(416, "HTTP/1.1 416 Range Not Satisfiable\r\n"));
    ASSERT_TRUE(status_line_is(426, "HTTP/1.1 426 Upgrade Required\r\n"));
    ASSERT_TRUE(status_line_is(451, "HTTP/1.1 451 Unavailable For Legal Reasons\r\n"));
    ASSERT_TRUE(status_line_is(501, "HTTP/1.1 501 Not Implemented\r\n"));
    ASSERT_TRUE(status_line_is(299, "HTTP/1.1 299 \r\n"));
    ASSERT_TRUE(status_line_is(499, "HTTP/1.1 499 \r\n"));
    ASSERT_TRUE(status_line_is(599, "HTTP/1.1 599 \r\n"));
    ASSERT_TRUE(status_line_is(600, "HTTP/1.1 500 Internal Server Error\r\n"));
    ASSERT_TRUE(status_line_is(99, "HTTP/1.1 500 Internal Server Error\r\n"));
}

/* A 1xx is interim: it can never be the final response this builder frames (Content-Length and a
 * body). Sent as one, a client waits for the real final response or reads the body as the next
 * status line. 100 Continue and 101 Switching Protocols are written by their own paths, so a
 * handler that sets any 1xx still gets 500, as before the status table was widened. */
UTEST(response, a_handler_set_1xx_is_not_sent_as_a_final_response) {
    ASSERT_TRUE(status_line_is(100, "HTTP/1.1 500 Internal Server Error\r\n"));   /* was: 100 Continue */
    ASSERT_TRUE(status_line_is(101, "HTTP/1.1 500 Internal Server Error\r\n"));
    ASSERT_TRUE(status_line_is(103, "HTTP/1.1 500 Internal Server Error\r\n"));
    ASSERT_TRUE(status_line_is(150, "HTTP/1.1 500 Internal Server Error\r\n"));
    ASSERT_TRUE(status_line_is(199, "HTTP/1.1 500 Internal Server Error\r\n"));
    ASSERT_TRUE(status_line_is(200, "HTTP/1.1 200 OK\r\n"));
}

/* ── end_stream is never refused by the stream's bound ──────────────────────────────────────────
 * A producer that filled the response's drain to its cap (a client that is not reading) must still
 * be able to end the response: the 5-byte terminating chunk gets a reserved allowance past the cap,
 * behind everything already accepted. A real failure (a drain already in error) still fails. */
static kl_ssize_t blocked_send(void *ctx, KlSocketHandle fd, const void *buf, size_t len) {
    (void)ctx; (void)fd; (void)buf; (void)len;
    return 0;                                         /* takes nothing: everything is buffered */
}
static unsigned es_readiness_caps(const KlEventLoop *loop) { (void)loop; return KL_EVENT_CAP_READINESS; }

static void end_stream_at_cap_case(int *utest_result, int poisoned) {
    static const KlSocketOps socket_ops = { .send = blocked_send, .name = "blocked" };
    static const KlEventOps event_ops = { .caps = es_readiness_caps };
    KlSocketProvider provider = { .ops = &socket_ops, .context = NULL };
    KlEventCtx event_ctx;
    memset(&event_ctx, 0, sizeof event_ctx);
    event_ctx.loop.ops = &event_ops;
    event_ctx.sockets = &provider;
    KlAllocator alloc = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &alloc);
    res.conn_fd = 1;
    res.ctx = &event_ctx;
    ASSERT_EQ(kl_http_response_enable_drain(&res, &alloc, 4096), 0);
    res.body_mode = KL_HTTP_BODY_STREAM;   /* a begun stream (its head is taken as sent) */
    res.headers_sent = 1;
    static char fill[4096];
    memset(fill, 'f', sizeof fill);
    ASSERT_EQ(kl_drain_write(&res.drain, fill, sizeof fill), 0);   /* the drain is at its cap */
    ASSERT_EQ(res.drain.buf_len, (size_t)4096);
    if (poisoned) {
        EXPECT_LT(kl_drain_write(&res.drain, "x", 1), 0);          /* past the cap: sticky error */
        EXPECT_EQ(kl_http_response_end_stream(&res), -1);           /* a real failure is reported */
        EXPECT_FALSE(res.stream_ended);
    } else {
        EXPECT_EQ(kl_http_response_end_stream(&res), 0);
        EXPECT_TRUE(res.stream_ended);
        EXPECT_EQ(res.drain.buf_len, (size_t)4096 + 5); /* behind what was accepted */
        EXPECT_EQ(memcmp(res.drain.buf + 4096, "0\r\n\r\n", 5), 0);
        EXPECT_EQ(res.drain.max_size, (size_t)4096);               /* the allowance is not kept */
        EXPECT_EQ(kl_http_response_end_stream(&res), 0);           /* repeated: success, ... */
        EXPECT_EQ(res.drain.buf_len, (size_t)4096 + 5);            /* ... and no second terminator */
        EXPECT_EQ(res.drain.max_size, (size_t)4096);
        EXPECT_LT(kl_drain_write(&res.drain, "x", 1), 0);          /* the cap still holds after */
    }
    kl_http_response_free(&res);
}
UTEST(http_response, end_stream_is_not_refused_by_a_full_drain) { end_stream_at_cap_case(utest_result, 0); }
UTEST(http_response, end_stream_on_a_failed_drain_still_fails) { end_stream_at_cap_case(utest_result, 1); }

/* ── Bounded streaming: kl_http_response_stream_try_writev and the writable edge ───────────────────
 * A response over a fake socket provider whose send takes everything or nothing on demand, and
 * records what reached the wire. The progress point (kl_http_response_stream_progress) is called
 * directly, as the server's flush points do. */
typedef struct {
    int open;                 /* 1 = send takes everything, 0 = takes nothing (would-block) */
    char wire[1 << 16];
    size_t wire_len;
} GateSend;
static kl_ssize_t gate_send(void *ctx, KlSocketHandle fd, const void *buf, size_t len) {
    GateSend *g = ctx;
    (void)fd;
    if (!g->open) return 0;
    size_t room = sizeof g->wire - g->wire_len;
    size_t n = len < room ? len : room;
    memcpy(g->wire + g->wire_len, buf, n);
    g->wire_len += n;
    return (kl_ssize_t)n;
}
static unsigned gate_caps(const KlEventLoop *loop) { (void)loop; return KL_EVENT_CAP_READINESS; }

typedef struct {
    GateSend g;
    KlSocketProvider provider;
    KlEventCtx ev;
    KlAllocator alloc;
    KlHttpResponse res;
    int fired;
} Gate;
static const KlSocketOps g_gate_ops = { .send = gate_send, .name = "gate" };
static const KlEventOps g_gate_ev = { .caps = gate_caps };
static void gate_on_writable(void *ctx) { ((Gate *)ctx)->fired++; }

/* A begun stream with capacity `cap`; the head is on the wire (gate open), then the gate closes. */
static int gate_begin(Gate *t, size_t cap) {
    memset(t, 0, sizeof *t);
    t->provider = (KlSocketProvider){ .ops = &g_gate_ops, .context = &t->g };
    t->ev.loop.ops = &g_gate_ev;
    t->ev.sockets = &t->provider;
    t->alloc = kl_allocator_default();
    if (kl_http_response_init(&t->res, &t->alloc) < 0) return -1;
    t->res.conn_fd = 1;
    t->res.ctx = &t->ev;
    t->res.stream_capacity = cap;
    t->g.open = 1;
    KlHttpResponseWriteFn w;
    void *wc;
    if (kl_http_response_begin_stream(&t->res, 200, &w, &wc) < 0) return -1;
    t->g.wire_len = 0;                      /* forget the head: the tests look at chunks */
    t->g.open = 0;
    return kl_http_response_stream_on_writable(&t->res, gate_on_writable, t);
}
/* Let the socket take everything again, flush, and run the progress point. */
static void gate_progress(Gate *t) {
    t->g.open = 1;
    (void)kl_drain_flush(&t->res.drain);
    kl_http_response_stream_progress(&t->res);
}

UTEST(stream_admission, statuses_before_begin_after_end_and_on_null) {
    EXPECT_EQ(kl_http_response_stream_try_write(NULL, "x", 1), KL_HTTP_STREAM_ERROR);
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    ASSERT_EQ(kl_http_response_init(&res, &a), 0);
    EXPECT_EQ(kl_http_response_stream_try_write(&res, "x", 1), KL_HTTP_STREAM_CLOSED);  /* not begun */
    kl_http_response_free(&res);
    Gate t;
    ASSERT_EQ(gate_begin(&t, 4096), 0);
    t.g.open = 1;
    EXPECT_EQ(kl_http_response_stream_try_write(&t.res, "abc", 3), KL_HTTP_STREAM_ACCEPTED);
    EXPECT_EQ(kl_http_response_end_stream(&t.res), 0);
    EXPECT_EQ(kl_http_response_stream_try_write(&t.res, "x", 1), KL_HTTP_STREAM_CLOSED); /* ended */
    EXPECT_EQ(t.g.wire_len, (size_t)(3 + 3 + 2 + 5));     /* "3\r\nabc\r\n" + "0\r\n\r\n" */
    EXPECT_EQ(memcmp(t.g.wire, "3\r\nabc\r\n0\r\n\r\n", t.g.wire_len), 0);
    kl_http_response_free(&t.res);
}

UTEST(stream_admission, zero_length_is_accepted_and_emits_nothing) {
    Gate t;
    ASSERT_EQ(gate_begin(&t, 4096), 0);
    t.g.open = 1;
    EXPECT_EQ(kl_http_response_stream_try_write(&t.res, NULL, 0), KL_HTTP_STREAM_ACCEPTED);
    KlIoVec v[2] = { { (void *)"", 0 }, { NULL, 0 } };
    EXPECT_EQ(kl_http_response_stream_try_writev(&t.res, v, 2), KL_HTTP_STREAM_ACCEPTED);
    EXPECT_EQ(t.g.wire_len, (size_t)0);                   /* never a zero-size chunk */
    kl_http_response_free(&t.res);
}

UTEST(stream_admission, too_large_is_permanent_and_takes_nothing) {
    Gate t;
    ASSERT_EQ(gate_begin(&t, 1024), 0);
    static char big[2048];
    memset(big, 'b', sizeof big);
    t.g.open = 1;
    /* 1024 payload bytes frame to 1024 + "400\r\n" + "\r\n": past a 1024 capacity. */
    EXPECT_EQ(kl_http_response_stream_try_write(&t.res, big, 1024), KL_HTTP_STREAM_TOO_LARGE);
    EXPECT_EQ(kl_http_response_stream_try_write(&t.res, big, 1024 - 6), KL_HTTP_STREAM_TOO_LARGE);
    EXPECT_EQ(kl_http_response_stream_try_write(&t.res, big, 1024 - 7), KL_HTTP_STREAM_ACCEPTED);
    KlIoVec huge[2] = { { big, SIZE_MAX / 2 }, { big, SIZE_MAX / 2 } };   /* overflows */
    EXPECT_EQ(kl_http_response_stream_try_writev(&t.res, huge, 2), KL_HTTP_STREAM_TOO_LARGE);
    EXPECT_EQ(t.g.wire_len, (size_t)1024);                 /* only the one accepted chunk */
    EXPECT_FALSE(t.res.stream_error);                      /* TOO_LARGE does not poison */
    EXPECT_EQ(kl_http_response_stream_try_write(&t.res, "ok", 2), KL_HTTP_STREAM_ACCEPTED);
    kl_http_response_free(&t.res);
}

UTEST(stream_admission, would_block_takes_nothing_then_the_edge_fires_once) {
    Gate t;
    ASSERT_EQ(gate_begin(&t, 1024), 0);
    static char p[600];
    memset(p, 'p', sizeof p);
    EXPECT_EQ(kl_http_response_stream_try_write(&t.res, p, sizeof p), KL_HTTP_STREAM_ACCEPTED);
    size_t pending = kl_http_response_stream_pending(&t.res);
    EXPECT_EQ(pending, (size_t)(5 + 600 + 2));             /* "258\r\n" + 600 + "\r\n" buffered */
    /* A three-piece vector (500 bytes, 507 framed) that does not fit the 417 left: nothing of it,
     * framing included, is taken. */
    KlIoVec v[3] = { { p, 200 }, { p, 200 }, { p, 100 } };
    EXPECT_EQ(kl_http_response_stream_try_writev(&t.res, v, 3), KL_HTTP_STREAM_WOULD_BLOCK);
    EXPECT_EQ(kl_http_response_stream_pending(&t.res), pending);   /* no header, payload or CRLF */
    EXPECT_TRUE(t.res.stream_writable_armed);
    EXPECT_EQ(t.fired, 0);                                 /* never from inside the write */
    gate_progress(&t);                                     /* drained: fires */
    EXPECT_EQ(t.fired, 1);
    EXPECT_FALSE(t.res.stream_writable_armed);             /* firing disarmed it */
    gate_progress(&t);
    EXPECT_EQ(t.fired, 1);                                 /* at most once per arming */
    EXPECT_EQ(kl_http_response_stream_try_writev(&t.res, v, 3), KL_HTTP_STREAM_ACCEPTED);
    /* The chunk went out whole, in order after the first: framing intact. */
    EXPECT_EQ(memcmp(t.g.wire + 607, "1f4\r\n", 5), 0);
    EXPECT_EQ(t.g.wire_len, (size_t)(607 + 5 + 500 + 2));
    kl_http_response_free(&t.res);
}

UTEST(stream_admission, no_edge_while_pending_is_at_capacity) {
    Gate t;
    ASSERT_EQ(gate_begin(&t, 1024), 0);
    static char p[1024];
    memset(p, 'p', sizeof p);
    EXPECT_EQ(kl_http_response_stream_try_write(&t.res, p, 1024 - 7), KL_HTTP_STREAM_ACCEPTED);
    EXPECT_EQ(kl_http_response_stream_try_write(&t.res, "x", 1), KL_HTTP_STREAM_WOULD_BLOCK);
    kl_http_response_stream_progress(&t.res);              /* pending == capacity: no edge */
    EXPECT_EQ(t.fired, 0);
    EXPECT_TRUE(t.res.stream_writable_armed);
    gate_progress(&t);
    EXPECT_EQ(t.fired, 1);
    kl_http_response_free(&t.res);
}

UTEST(stream_admission, a_retry_that_still_does_not_fit_re_arms) {
    Gate t;
    ASSERT_EQ(gate_begin(&t, 1024), 0);
    static char p[700];
    memset(p, 'p', sizeof p);
    /* 520 payload bytes frame to 527: one fits a 1024 capacity, two do not. */
    EXPECT_EQ(kl_http_response_stream_try_write(&t.res, p, 520), KL_HTTP_STREAM_ACCEPTED);
    EXPECT_EQ(kl_http_response_stream_try_write(&t.res, p, 520), KL_HTTP_STREAM_WOULD_BLOCK);
    /* A little room frees (10 bytes leave): below capacity, so the edge fires... */
    t.g.open = 1;
    t.g.wire_len = sizeof t.g.wire - 10;                   /* the "socket" takes 10 bytes */
    (void)kl_drain_flush(&t.res.drain);
    t.g.open = 0;
    kl_http_response_stream_progress(&t.res);
    EXPECT_EQ(t.fired, 1);
    /* ...but the retry still does not fit (517 + 527 > 1024): WOULD_BLOCK again, which re-arms. */
    EXPECT_EQ(kl_http_response_stream_try_write(&t.res, p, 520), KL_HTTP_STREAM_WOULD_BLOCK);
    EXPECT_TRUE(t.res.stream_writable_armed);
    t.g.wire_len = 0;
    gate_progress(&t);
    EXPECT_EQ(t.fired, 2);                                 /* the next progress point fires again */
    EXPECT_EQ(kl_http_response_stream_try_write(&t.res, p, 520), KL_HTTP_STREAM_ACCEPTED);
    kl_http_response_free(&t.res);
}

UTEST(stream_admission, accepted_disarms_and_no_edge_after_end_or_reset) {
    Gate t;
    ASSERT_EQ(gate_begin(&t, 1024), 0);
    static char p[600];
    memset(p, 'p', sizeof p);
    EXPECT_EQ(kl_http_response_stream_try_write(&t.res, p, 600), KL_HTTP_STREAM_ACCEPTED);
    EXPECT_EQ(kl_http_response_stream_try_write(&t.res, p, 600), KL_HTTP_STREAM_WOULD_BLOCK);
    EXPECT_EQ(kl_http_response_stream_try_write(&t.res, p, 10), KL_HTTP_STREAM_ACCEPTED);
    EXPECT_FALSE(t.res.stream_writable_armed);             /* an accepted write disarms */
    gate_progress(&t);
    EXPECT_EQ(t.fired, 0);
    t.g.open = 0;
    EXPECT_EQ(kl_http_response_stream_try_write(&t.res, p, 600), KL_HTTP_STREAM_ACCEPTED);
    EXPECT_EQ(kl_http_response_stream_try_write(&t.res, p, 600), KL_HTTP_STREAM_WOULD_BLOCK);
    EXPECT_EQ(kl_http_response_end_stream(&t.res), 0);     /* ended with the edge armed */
    gate_progress(&t);
    EXPECT_EQ(t.fired, 0);                                 /* an ended stream has no edge */
    kl_http_response_reset(&t.res);                        /* reset clears edge and callback */
    EXPECT_FALSE(t.res.stream_writable_armed);
    EXPECT_TRUE(t.res.stream_writable_fn == NULL);
    kl_http_response_free(&t.res);
}

UTEST(stream_admission, end_stream_fits_behind_a_full_stream) {
    Gate t;
    ASSERT_EQ(gate_begin(&t, 1024), 0);
    static char p[1024];
    memset(p, 'p', sizeof p);
    EXPECT_EQ(kl_http_response_stream_try_write(&t.res, p, 1024 - 7), KL_HTTP_STREAM_ACCEPTED);
    EXPECT_EQ(kl_http_response_stream_pending(&t.res), (size_t)1024);   /* exactly at capacity */
    EXPECT_EQ(kl_http_response_end_stream(&t.res), 0);     /* the terminal chunk still fits */
    t.g.open = 1;
    (void)kl_drain_flush(&t.res.drain);
    EXPECT_EQ(t.g.wire_len, (size_t)(1024 + 5));
    EXPECT_EQ(memcmp(t.g.wire + 1024, "0\r\n\r\n", 5), 0);
    kl_http_response_free(&t.res);
}

UTEST(stream_admission, invalid_arguments_fail_the_stream) {
    Gate t;
    ASSERT_EQ(gate_begin(&t, 1024), 0);
    KlIoVec v[1] = { { NULL, 3 } };
    EXPECT_EQ(kl_http_response_stream_try_writev(&t.res, v, 1), KL_HTTP_STREAM_ERROR);
    EXPECT_EQ(kl_http_response_stream_try_write(&t.res, "x", 1), KL_HTTP_STREAM_ERROR);  /* sticky */
    EXPECT_EQ(kl_http_response_end_stream(&t.res), -1);
    kl_http_response_free(&t.res);
    ASSERT_EQ(gate_begin(&t, 1024), 0);
    EXPECT_EQ(kl_http_response_stream_try_writev(&t.res, NULL, 2), KL_HTTP_STREAM_ERROR);
    kl_http_response_free(&t.res);
}

UTEST(stream_admission, capacity_defaults_and_a_smaller_drain_cap_bounds_it) {
    Gate t;
    ASSERT_EQ(gate_begin(&t, 0), 0);
    EXPECT_EQ(kl_http_response_stream_capacity(&t.res), (size_t)(1u << 20));   /* the default */
    kl_http_response_free(&t.res);
    /* A drain the caller enabled with a smaller hard cap: admission never lets it refuse part of a
     * chunk, so the capacity is that cap. */
    memset(&t, 0, sizeof t);
    t.provider = (KlSocketProvider){ .ops = &g_gate_ops, .context = &t.g };
    t.ev.loop.ops = &g_gate_ev;
    t.ev.sockets = &t.provider;
    t.alloc = kl_allocator_default();
    ASSERT_EQ(kl_http_response_init(&t.res, &t.alloc), 0);
    t.res.conn_fd = 1;
    t.res.ctx = &t.ev;
    ASSERT_EQ(kl_http_response_enable_drain(&t.res, &t.alloc, 300), 0);
    EXPECT_EQ(kl_http_response_stream_capacity(&t.res), (size_t)300);
    kl_http_response_free(&t.res);
}

UTEST(stream_admission, the_stream_capacity_also_caps_the_legacy_writer) {
    Gate t;
    ASSERT_EQ(gate_begin(&t, 4096), 0);
    EXPECT_EQ(t.res.drain.max_size, (size_t)4096);         /* begin_stream used the capacity */
    static char p[4096];
    memset(p, 'p', sizeof p);
    EXPECT_EQ(kl_http_response_stream_write(&t.res, p, 3000), 0);
    EXPECT_EQ(kl_http_response_stream_write(&t.res, p, 3000), -1);   /* past it: fatal, as before */
    EXPECT_TRUE(t.res.stream_error);
    kl_http_response_free(&t.res);
    ASSERT_EQ(gate_begin(&t, 0), 0);
    EXPECT_EQ(t.res.drain.max_size, (size_t)(1u << 20));  /* unset: the 1 MiB it always was */
    kl_http_response_free(&t.res);
}

UTEST(stream_admission, a_head_response_takes_everything_and_emits_nothing) {
    Gate t;
    ASSERT_EQ(gate_begin(&t, 64), 0);
    t.res.head_request = 1;
    static char p[4096];
    EXPECT_EQ(kl_http_response_stream_try_write(&t.res, p, sizeof p), KL_HTTP_STREAM_ACCEPTED);
    EXPECT_EQ(kl_http_response_stream_pending(&t.res), (size_t)0);
    kl_http_response_free(&t.res);
}

/* ── Termination is final: nothing follows the terminating chunk ─────────────────────────────────
 * Once end_stream() succeeded, no writer may add body bytes: a chunk after the terminator is read by
 * the client as the start of the next response on the connection. And a response that was reset (a
 * kept-alive connection's next request) or released answers every stream call as closed and writes
 * nothing. */

UTEST(stream_termination, a_write_after_end_is_refused_and_emits_nothing) {
    Gate t;
    ASSERT_EQ(gate_begin(&t, 4096), 0);
    t.g.open = 1;
    EXPECT_EQ(kl_http_response_stream_write(&t.res, "abc", 3), 0);
    EXPECT_EQ(kl_http_response_end_stream(&t.res), 0);
    EXPECT_EQ(kl_http_response_stream_write(&t.res, "late", 4), -1);   /* was 0, and on the wire */
    KlIoVec v = { (void *)"late", 4 };
    EXPECT_EQ(kl_http_response_stream_writev(&t.res, &v, 1), -1);
    EXPECT_EQ(kl_http_response_stream_try_write(&t.res, "late", 4), KL_HTTP_STREAM_CLOSED);
    EXPECT_EQ(kl_http_response_end_stream(&t.res), 0);                  /* still idempotent */
    EXPECT_FALSE(t.res.stream_error);                                   /* the ended body is intact */
    EXPECT_EQ(t.g.wire_len, (size_t)13);
    EXPECT_EQ(memcmp(t.g.wire, "3\r\nabc\r\n0\r\n\r\n", 13), 0);
    kl_http_response_free(&t.res);
}

/* on_drain writes the last chunk and ends the stream into the drain it was called for having
 * emptied: the response is not done, and kl_http_response_send must say so (it said "done", and the
 * connection was reset with the tail and the terminator still buffered). */
static Gate *g_od;
static int g_od_calls;
static void od_end(void *ctx) {
    (void)ctx;
    if (g_od_calls++) return;
    g_od->g.open = 0;                                 /* the socket is full again */
    (void)kl_http_response_stream_write(&g_od->res, "TAIL", 4);
    (void)kl_http_response_end_stream(&g_od->res);
}
UTEST(stream_termination, send_is_not_done_while_on_drain_refilled_the_drain) {
    static Gate t;
    ASSERT_EQ(gate_begin(&t, 4096), 0);
    g_od = &t;
    g_od_calls = 0;
    EXPECT_EQ(kl_http_response_stream_write(&t.res, "abc", 3), 0);     /* buffered: gate closed */
    kl_drain_on_drain(&t.res.drain, od_end, NULL);
    t.g.open = 1;
    EXPECT_EQ(kl_http_response_send(&t.res), 1);       /* was 0: the tail is still buffered */
    EXPECT_EQ(g_od_calls, 1);
    EXPECT_TRUE(t.res.stream_ended);
    EXPECT_TRUE(kl_drain_pending(&t.res.drain));
    t.g.open = 1;
    EXPECT_EQ(kl_http_response_send(&t.res), 0);       /* now it is all out */
    EXPECT_EQ(t.g.wire_len, (size_t)(8 + 9 + 5));
    EXPECT_EQ(memcmp(t.g.wire, "3\r\nabc\r\n4\r\nTAIL\r\n0\r\n\r\n", t.g.wire_len), 0);
    kl_http_response_free(&t.res);
}

/* After kl_http_response_reset (keep-alive reuse) a stale producer's calls write nothing on the
 * connection, which now carries the next request's response. */
UTEST(stream_termination, stream_calls_after_reset_answer_closed_and_write_nothing) {
    Gate t;
    ASSERT_EQ(gate_begin(&t, 4096), 0);
    t.g.open = 1;
    EXPECT_EQ(kl_http_response_stream_write(&t.res, "abc", 3), 0);
    EXPECT_EQ(kl_http_response_end_stream(&t.res), 0);
    size_t before = t.g.wire_len;
    kl_http_response_reset(&t.res);
    EXPECT_EQ(kl_http_response_stream_try_write(&t.res, "x", 1), KL_HTTP_STREAM_CLOSED);
    EXPECT_EQ(kl_http_response_stream_write(&t.res, "x", 1), -1);      /* was 0, a chunk on the wire */
    EXPECT_EQ(kl_http_response_end_stream(&t.res), -1);                /* was 0, a bare terminator */
    EXPECT_EQ(kl_http_response_stream_pending(&t.res), (size_t)0);
    EXPECT_EQ(t.g.wire_len, before);
    kl_http_response_free(&t.res);
}

/* After kl_http_response_free (the connection was released) the same: CLOSED, -1, nothing written,
 * rather than ERROR (a stream state that outlived its buffers) or a write to the old socket. */
UTEST(stream_termination, stream_calls_after_free_answer_closed_and_write_nothing) {
    Gate t;
    ASSERT_EQ(gate_begin(&t, 4096), 0);
    t.g.open = 1;
    EXPECT_EQ(kl_http_response_stream_write(&t.res, "abc", 3), 0);   /* begun, not ended */
    size_t before = t.g.wire_len;
    kl_http_response_free(&t.res);
    EXPECT_EQ(kl_http_response_stream_try_write(&t.res, "x", 1), KL_HTTP_STREAM_CLOSED);  /* was ERROR */
    EXPECT_FALSE(t.res.stream_error);
    EXPECT_EQ(kl_http_response_stream_write(&t.res, "x", 1), -1);
    EXPECT_EQ(kl_http_response_end_stream(&t.res), -1);
    EXPECT_EQ(kl_http_response_stream_pending(&t.res), (size_t)0);
    EXPECT_EQ(kl_http_response_stream_on_writable(&t.res, gate_on_writable, &t), 0);
    kl_http_response_stream_progress(&t.res);                          /* never fires: no stream */
    EXPECT_EQ(t.fired, 0);
    KlHttpResponseWriteFn w;
    void *wc;
    EXPECT_EQ(kl_http_response_begin_stream(&t.res, 200, &w, &wc), -1);   /* refused ... */
    EXPECT_EQ((int)t.res.body_mode, (int)KL_HTTP_BODY_NONE);              /* ... changing nothing */
    EXPECT_EQ(t.g.wire_len, before);
    kl_http_response_free(&t.res);                                     /* a second free is harmless */
}

/* One stream per response: a second begin (after the first, or after its end) is refused and writes
 * nothing, for the response itself and for SSE. It used to write a whole second head after the
 * terminating chunk and leave a response that could never be ended. */
UTEST(stream_termination, a_second_begin_is_refused_and_writes_nothing) {
    Gate t;
    ASSERT_EQ(gate_begin(&t, 4096), 0);          /* begun (its head forgotten by the gate) */
    t.g.open = 1;
    KlHttpResponseWriteFn w;
    void *wc;
    size_t hdr_len = t.res.hdr_len;
    EXPECT_EQ(kl_http_response_begin_stream(&t.res, 200, &w, &wc), -1);   /* begun: refused */
    EXPECT_EQ(kl_http_response_stream_write(&t.res, "abc", 3), 0);
    EXPECT_EQ(kl_http_response_end_stream(&t.res), 0);
    size_t wire = t.g.wire_len;
    EXPECT_EQ(kl_http_response_begin_stream(&t.res, 200, &w, &wc), -1);   /* ended: refused */
    KlHttpSse sse;
    EXPECT_EQ(kl_http_sse_begin(&t.res, &sse), -1);
    EXPECT_EQ(t.g.wire_len, wire);                                        /* was: a second head */
    EXPECT_EQ(t.res.hdr_len, hdr_len);                                    /* no header re-appended */
    EXPECT_EQ(memcmp(t.g.wire + wire - 5, "0\r\n\r\n", 5), 0);
    kl_http_response_free(&t.res);
}

/* The legitimate first begin still works, including on a HEAD response, and SSE's. */
UTEST(stream_termination, a_first_begin_and_a_head_begin_still_work) {
    Gate t;
    ASSERT_EQ(gate_begin(&t, 4096), 0);
    kl_http_response_free(&t.res);
    KlHttpSse sse;
    memset(&t, 0, sizeof t);
    t.provider = (KlSocketProvider){ .ops = &g_gate_ops, .context = &t.g };
    t.ev.loop.ops = &g_gate_ev;
    t.ev.sockets = &t.provider;
    t.alloc = kl_allocator_default();
    ASSERT_EQ(kl_http_response_init(&t.res, &t.alloc), 0);
    t.res.conn_fd = 1;
    t.res.ctx = &t.ev;
    t.res.head_request = 1;
    t.g.open = 1;
    EXPECT_EQ(kl_http_sse_begin(&t.res, &sse), 0);
    EXPECT_TRUE(t.res.headers_sent);
    EXPECT_EQ(kl_http_response_end_stream(&t.res), 0);
    EXPECT_EQ(kl_http_sse_begin(&t.res, &sse), -1);
    kl_http_response_free(&t.res);
}

/* ── A file body's descriptor ─────────────────────────────────────────────────────────────────
 * kl_http_response_file hands the descriptor to the response. When another body replaces the file
 * body (another file, borrow, copy, json, error, compress), the response closes it there, once; a
 * re-set of the descriptor it already holds keeps it. A setter that fails takes
 * nothing and closes nothing. "Once" is checked with a sentinel: as soon as the descriptor is seen
 * closed, a file of another size is put on that very number, so any later close of the number
 * (by the reset or the free) would close the sentinel instead. */
#if defined(_WIN32)
#include <io.h>
#include <sys/stat.h>
#define FO_OPEN(p) _open((p), _O_RDONLY | _O_BINARY)
#define FO_CLOSE(fd) _close(fd)
#define FO_DUP2(a, b) _dup2((a), (b))
typedef struct _stat FoStat;
#define FO_FSTAT(fd, st) _fstat((fd), (st))
#else
#include <unistd.h>
#include <sys/stat.h>
#define FO_OPEN(p) open((p), O_RDONLY | O_CLOEXEC)
#define FO_CLOSE(fd) close(fd)
#define FO_DUP2(a, b) dup2((a), (b))
typedef struct stat FoStat;
#define FO_FSTAT(fd, st) fstat((fd), (st))
#endif

#define FO_A_BODY "file-A-body"              /* the replaced file */
#define FO_B_BODY "file-B-body-longer"       /* the replacing file */
#define FO_S_BODY "sentinel-on-a-closed-number" /* put on a number the response closed */
static char g_fo_a[64], g_fo_b[64], g_fo_s[64];

static int fo_write(const char *path, const char *data) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    size_t n = strlen(data);
    int ok = fwrite(data, 1, n, f) == n;
    return fclose(f) == 0 && ok ? 0 : -1;
}
static int fo_files(void) {
    unsigned r = (unsigned)rand();
    snprintf(g_fo_a, sizeof g_fo_a, "keel_fo_a_%u.tmp", r);
    snprintf(g_fo_b, sizeof g_fo_b, "keel_fo_b_%u.tmp", r);
    snprintf(g_fo_s, sizeof g_fo_s, "keel_fo_s_%u.tmp", r);
    return fo_write(g_fo_a, FO_A_BODY) == 0 && fo_write(g_fo_b, FO_B_BODY) == 0 &&
           fo_write(g_fo_s, FO_S_BODY) == 0 ? 0 : -1;
}
static void fo_files_remove(void) {
    remove(g_fo_a);
    remove(g_fo_b);
    remove(g_fo_s);
}
/* 1 while fd is open on a file of exactly `size` bytes. */
static int fo_is(int fd, size_t size) {
    FoStat st;
    return fd >= 0 && FO_FSTAT(fd, &st) == 0 && (size_t)st.st_size == size;
}
#define FO_IS_A(fd) fo_is((fd), sizeof FO_A_BODY - 1)
#define FO_IS_B(fd) fo_is((fd), sizeof FO_B_BODY - 1)
#define FO_IS_S(fd) fo_is((fd), sizeof FO_S_BODY - 1)
/* Put the sentinel on descriptor number `fd`, which is closed now. 1 when it holds the number. */
static int fo_plant(int fd) {
    int s = FO_OPEN(g_fo_s);
    if (s < 0) return 0;
    if (s == fd) return 1;
    int ok = FO_DUP2(s, fd) == fd;
    (void)FO_CLOSE(s);
    return ok;
}

/* A codec whose output is its input: never smaller, so the body is sent as it is. */
static int fo_identity(KlCompress *self, const char *in, size_t n, char **out, size_t *ol,
                       KlAllocator *a) {
    (void)self;
    *out = kl_malloc(a, n);
    if (!*out) return -1;
    memcpy(*out, in, n);
    *ol = n;
    return 0;
}
static int fo_feed(KlCompress *self, const char *d, size_t l, int f,
                   int (*emit)(void *, const char *, size_t), void *c) {
    (void)self; (void)f;
    return l ? emit(c, d, l) : 0;
}
static const char *fo_enc(KlCompress *self) { (void)self; return "x-test"; }
static void fo_destroy(KlCompress *self) { (void)self; }
static KlCompress g_fo_same_codec = { fo_identity, fo_feed, fo_enc, NULL, fo_destroy, NULL };
static KlCompress *fo_same_factory(KlCompressCtx *ctx, KlAllocator *a) {
    (void)ctx; (void)a;
    return &g_fo_same_codec;
}

/* A codec whose output is half its input: the compressed body is kept (Content-Encoding set). */
static int fo_half(KlCompress *self, const char *in, size_t n, char **out, size_t *ol,
                   KlAllocator *a) {
    (void)self;
    size_t m = n / 2 ? n / 2 : 1;
    *out = kl_malloc(a, m);
    if (!*out) return -1;
    memcpy(*out, in, m);
    *ol = m;
    return 0;
}
static KlCompress g_fo_codec = { fo_half, fo_feed, fo_enc, NULL, fo_destroy, NULL };
static KlCompress *fo_factory(KlCompressCtx *ctx, KlAllocator *a) {
    (void)ctx; (void)a;
    return &g_fo_codec;
}
static KlCompress *fo_no_factory(KlCompressCtx *ctx, KlAllocator *a) {
    (void)ctx; (void)a;
    return NULL;
}

enum { RK_FILE, RK_BORROW, RK_EMPTY, RK_COPY, RK_JSON, RK_ERROR, RK_COMPRESS, RK_COMPRESS_PLAIN,
       RK_COMPRESS_EMPTY, RK_KINDS };
static const char *const g_fo_names[RK_KINDS] = {
    "file", "borrow", "empty", "copy", "json", "error", "compress", "compress (kept plain)",
    "compress (empty)" };

/* Replace the response's body with one of each kind. *fd2 receives the replacing file's
 * descriptor (RK_FILE only). */
static int fo_replace(KlHttpResponse *res, int kind, int *fd2) {
    static const char body[] = "a buffered body, long enough to halve";
    KlCompressConfig half = { .factory = fo_factory };
    KlCompressConfig same = { .factory = fo_same_factory };   /* not smaller: sent as it is */
    *fd2 = -1;
    switch (kind) {
    case RK_FILE:
        *fd2 = FO_OPEN(g_fo_b);
        if (*fd2 < 0) return -1;
        kl_http_response_file(res, *fd2, sizeof FO_B_BODY - 1);
        return res->file_fd == *fd2 ? 0 : -1;
    case RK_BORROW: kl_http_response_body_borrow(res, body, sizeof body - 1); return 0;
    case RK_EMPTY: kl_http_response_body_borrow(res, NULL, 0); return 0;
    case RK_COPY: return kl_http_response_body_copy(res, body, sizeof body - 1);
    case RK_JSON: return kl_http_response_json(res, 201, "{}", 2);
    case RK_ERROR: return kl_http_response_error(res, 404, "nope");
    case RK_COMPRESS: return kl_http_response_body_compress(res, &half, body, sizeof body - 1);
    case RK_COMPRESS_PLAIN: return kl_http_response_body_compress(res, &same, body, sizeof body - 1);
    case RK_COMPRESS_EMPTY: return kl_http_response_body_compress(res, &half, NULL, 0);
    default: return -1;
    }
}

UTEST(response_file_owner, a_replaced_file_body_is_closed_once_at_replacement) {
    ASSERT_EQ(fo_files(), 0);
    int fails = 0;
    for (int kind = 0; kind < RK_KINDS; kind++) {
        KlAllocator a = kl_allocator_default();
        KlHttpResponse res;
        int fd1 = FO_OPEN(g_fo_a);
        int ok_init = kl_http_response_init(&res, &a) == 0 && fd1 >= 0;
        kl_http_response_file(&res, fd1, sizeof FO_A_BODY - 1);
        int taken = res.file_fd == fd1;
        int fd2 = -1;
        int rc = fo_replace(&res, kind, &fd2);
        int closed = !FO_IS_A(fd1);                          /* closed at the replacement */
        int planted = closed && fo_plant(fd1);
        int fd_after = res.file_fd;
        int mode_ok = res.body_mode == (kind == RK_FILE ? KL_HTTP_BODY_FILE : KL_HTTP_BODY_BUFFER);
        kl_http_response_free(&res);
        int open_after_free = FO_IS_A(fd1);                  /* the replaced file, leaked */
        int sentinel_intact = planted && FO_IS_S(fd1);       /* the free closed nothing twice */
        int fd2_closed = kind != RK_FILE || !FO_IS_B(fd2);   /* the kept file: closed by the free */
        if (planted || open_after_free) (void)FO_CLOSE(fd1);
        if (kind == RK_FILE && !fd2_closed) (void)FO_CLOSE(fd2);
        printf("  file -> %-21s: rc %d, closed at replacement %d, file_fd %s, open after free %d, "
               "closed once %d\n", g_fo_names[kind], rc, closed,
               fd_after == -1 ? "-1" : fd_after == fd2 ? "new fd" : "OLD fd", open_after_free,
               sentinel_intact);
        int ok = ok_init && taken && rc == 0 && closed && planted && sentinel_intact &&
                 !open_after_free && fd2_closed && mode_ok &&
                 fd_after == (kind == RK_FILE ? fd2 : -1);
        fails += !ok;
    }
    fo_files_remove();
    ASSERT_EQ(fails, 0);
}

/* The descriptor the response already holds, set again (the same size or another): kept, not
 * closed, and closed once by the free. */
UTEST(response_file_owner, the_same_descriptor_set_again_is_kept) {
    ASSERT_EQ(fo_files(), 0);
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    ASSERT_EQ(kl_http_response_init(&res, &a), 0);
    int fd = FO_OPEN(g_fo_a);
    ASSERT_GE(fd, 0);
    kl_http_response_file(&res, fd, sizeof FO_A_BODY - 1);
    kl_http_response_file(&res, fd, sizeof FO_A_BODY - 1);
    int kept1 = FO_IS_A(fd) && res.file_fd == fd;
    kl_http_response_file(&res, fd, 3);                     /* another size: still the same file */
    int kept2 = FO_IS_A(fd) && res.file_fd == fd && res.file_size == 3 &&
                res.body_mode == KL_HTTP_BODY_FILE;
    kl_http_response_free(&res);
    int closed = !FO_IS_A(fd);
    if (!closed) (void)FO_CLOSE(fd);
    fo_files_remove();
    EXPECT_TRUE(kept1);
    EXPECT_TRUE(kept2);
    EXPECT_TRUE(closed);
}

/* A setter that fails on a response with a file body changes nothing: the descriptor stays open
 * and the response's, and the free closes it. */
UTEST(response_file_owner, a_failed_setter_closes_nothing) {
    ASSERT_EQ(fo_files(), 0);
    SwitchAlloc sa;
    KlAllocator a = switch_alloc(&sa);
    KlHttpResponse res;
    ASSERT_EQ(kl_http_response_init(&res, &a), 0);
    int fd = FO_OPEN(g_fo_a);
    ASSERT_GE(fd, 0);
    kl_http_response_file(&res, fd, sizeof FO_A_BODY - 1);
    /* No room left in the header block: the json/error header append must grow it. */
    char pad[512];
    size_t want = res.hdr_cap - res.hdr_len - 9;           /* "X-Pad: " and "\r\n" */
    ASSERT_LT(want, sizeof pad);
    memset(pad, 'p', want);
    pad[want] = '\0';
    ASSERT_EQ(kl_http_response_header(&res, "X-Pad", pad), 0);
    ASSERT_EQ(res.hdr_cap, res.hdr_len);

    KlCompressConfig half = { .factory = fo_factory };
    KlCompressConfig none = { .factory = fo_no_factory };
    int rcs[7];
    kl_http_response_body_borrow(&res, NULL, 5);           /* NULL with a length: ignored */
    rcs[0] = kl_http_response_body_copy(&res, NULL, 5);
    rcs[1] = kl_http_response_body_compress(&res, &half, NULL, 5);
    rcs[2] = kl_http_response_body_compress(&res, &none, "abcdef", 6);   /* no codec */
    sa.fail = 1;                                            /* allocation failures */
    rcs[3] = kl_http_response_body_copy(&res, "abcdef", 6);
    rcs[4] = kl_http_response_json(&res, 200, "{}", 2);
    rcs[5] = kl_http_response_error(&res, 500, "x");
    rcs[6] = kl_http_response_body_compress(&res, &half, "abcdefgh", 8);
    sa.fail = 0;
    int kept = FO_IS_A(fd) && res.file_fd == fd && res.body_mode == KL_HTTP_BODY_FILE &&
               res.file_size == sizeof FO_A_BODY - 1;
    kl_http_response_free(&res);
    int closed = !FO_IS_A(fd);
    if (!closed) (void)FO_CLOSE(fd);
    for (int i = 0; i < 7; i++) EXPECT_EQ(rcs[i], -1);
    EXPECT_TRUE(kept);
    EXPECT_TRUE(closed);
    fo_files_remove();
}

/* kl_http_response_reset closes a kept file body once, and a reused response's next file body is
 * its own: a replacement after the reset closes only that one. */
UTEST(response_file_owner, a_reset_closes_the_kept_file_once) {
    ASSERT_EQ(fo_files(), 0);
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    ASSERT_EQ(kl_http_response_init(&res, &a), 0);
    int fd1 = FO_OPEN(g_fo_a);
    ASSERT_GE(fd1, 0);
    kl_http_response_file(&res, fd1, sizeof FO_A_BODY - 1);
    kl_http_response_reset(&res);
    int closed1 = !FO_IS_A(fd1);
    int planted = closed1 && fo_plant(fd1);
    int fd2 = FO_OPEN(g_fo_b);
    ASSERT_GE(fd2, 0);
    kl_http_response_file(&res, fd2, sizeof FO_B_BODY - 1);
    kl_http_response_body_borrow(&res, "x", 1);
    int closed2 = !FO_IS_B(fd2);
    kl_http_response_free(&res);
    int intact = planted && FO_IS_S(fd1);
    if (planted) (void)FO_CLOSE(fd1);
    if (!closed2) (void)FO_CLOSE(fd2);
    fo_files_remove();
    EXPECT_TRUE(closed1);
    EXPECT_TRUE(intact);
    EXPECT_TRUE(closed2);
}

/* A HEAD response's head is the whole response, on a second send as on the first: a handler that
 * sent its HEAD file response itself (readiness) is sent again by the driver, and that send writes
 * nothing. Was: the second send skipped the head (already out) and sent the file body after it. */
UTEST(response_file_owner, a_head_file_response_sent_again_writes_no_body) {
    ASSERT_EQ(fo_files(), 0);
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    ASSERT_EQ(kl_http_response_init(&res, &a), 0);
    int sv[2];
    ASSERT_EQ(kl_test_socketpair(sv), 0);
    res.conn_fd = sv[1];
    res.head_request = 1;
    int fd = FO_OPEN(g_fo_a);
    ASSERT_GE(fd, 0);
    kl_http_response_file(&res, fd, sizeof FO_A_BODY - 1);
    int first = kl_http_response_send(&res);
    char buf[1024];
    long n1 = kl_test_poll1(sv[0], 0, 200) > 0 ? kl_test_sockread(sv[0], buf, sizeof buf - 1) : 0;
    if (n1 > 0) buf[n1] = '\0';
    const char *he = n1 > 0 ? strstr(buf, "\r\n\r\n") : NULL;
    int head_only = he && strstr(buf, "Content-Length: 11\r\n") != NULL && he + 4 == buf + n1;
    int second = kl_http_response_send(&res);
    long n2 = kl_test_poll1(sv[0], 0, 100) > 0 ? kl_test_sockread(sv[0], buf, sizeof buf - 1) : 0;
    kl_http_response_free(&res);
    kl_test_closesock(sv[0]);
    kl_test_closesock(sv[1]);
    fo_files_remove();
    EXPECT_EQ(0, first);
    EXPECT_TRUE(head_only);
    EXPECT_EQ(0, second);
    EXPECT_EQ(0L, n2);                       /* was 11: the file body */
}

/* The same on the two pread paths of a file body: a socket provider without sendfile (the gate
 * provider above) and a TLS session (a fake one that records its plaintext). Each send that follows
 * the one that wrote the head writes nothing. */
typedef struct {
    KlTls tls;                /* first: the response holds a KlTls * to this */
    char wire[1024];
    size_t wire_len;
} HeadTls;
static kl_ssize_t head_tls_write(KlTls *self, KlSocketHandle fd, const void *buf, size_t len) {
    HeadTls *t = (HeadTls *)self;
    (void)fd;
    size_t room = sizeof t->wire - t->wire_len;
    size_t n = len < room ? len : room;
    memcpy(t->wire + t->wire_len, buf, n);
    t->wire_len += n;
    return (kl_ssize_t)n;
}
static void head_file_sent_again_case(int *utest_result, int via_tls) {
    ASSERT_EQ(fo_files(), 0);
    Gate t;
    memset(&t, 0, sizeof t);
    HeadTls ht;
    memset(&ht, 0, sizeof ht);
    ht.tls.write = head_tls_write;
    t.alloc = kl_allocator_default();
    ASSERT_EQ(kl_http_response_init(&t.res, &t.alloc), 0);
    if (via_tls) {
        t.res.tls = &ht.tls;
    } else {
        t.provider = (KlSocketProvider){ .ops = &g_gate_ops, .context = &t.g };
        t.ev.loop.ops = &g_gate_ev;
        t.ev.sockets = &t.provider;
        t.res.ctx = &t.ev;
        t.g.open = 1;
    }
    t.res.conn_fd = 1;
    t.res.head_request = 1;
    int fd = FO_OPEN(g_fo_a);
    ASSERT_GE(fd, 0);
    kl_http_response_file(&t.res, fd, sizeof FO_A_BODY - 1);
    const char *wire = via_tls ? ht.wire : t.g.wire;
    const size_t *wire_len = via_tls ? &ht.wire_len : &t.g.wire_len;
    int first = kl_http_response_send(&t.res);
    size_t n1 = *wire_len;
    char head[1024];
    memcpy(head, wire, n1 < sizeof head - 1 ? n1 : sizeof head - 1);
    head[n1 < sizeof head - 1 ? n1 : sizeof head - 1] = '\0';
    const char *he = strstr(head, "\r\n\r\n");
    int head_only = he && strstr(head, "Content-Length: 11\r\n") != NULL && he + 4 == head + n1;
    int second = kl_http_response_send(&t.res);
    size_t n2 = *wire_len - n1;
    kl_http_response_free(&t.res);
    fo_files_remove();
    EXPECT_EQ(0, first);
    EXPECT_TRUE(head_only);
    EXPECT_EQ(0, second);
    EXPECT_EQ((size_t)0, n2);                /* was 11: the file body */
}
UTEST(response_file_owner, a_head_file_response_sent_again_over_a_provider_writes_no_body) {
    head_file_sent_again_case(utest_result, 0);
}
UTEST(response_file_owner, a_head_file_response_sent_again_over_tls_writes_no_body) {
    head_file_sent_again_case(utest_result, 1);
}

/* ── A buffered or file response whose TLS send fails part way ──────────────────────────────────
 * kl_http_response_send over a TLS session that fails (-1), or whose WANT_WRITE spin gives up, part
 * way through a buffered or file response. The session's state is unknown from then on: a record may
 * be partly out, and a fatal error means no more application data may be written to it. A partly
 * sent response is not a delivered one, so the response is failed (stream_error) and no later send
 * writes to that session again: not a handler's direct send followed by the server driver's, not a
 * retry on a later writable event. Here the transport is made to take bytes again after the
 * failure, as a session that does not latch its error would: a later send must still fail and write
 * nothing (before: it wrote the rest, or the whole response again, and reported the response sent).
 * "Committed" is headers_sent: a response whose head may be on the wire. */
#define SF_FILE_BODY "FILE-BODY-0123456789"
static const char SF_BODY[] = "a buffered body, long enough to halve";
static char g_sf_file[64];
/* The default allocator, set up on first use: the cases run in the order the platform's test
 * registration gives them, so none may depend on another having run first. */
static KlAllocator *sf_alloc(void) {
    static KlAllocator a;
    static int ready;
    if (!ready) { a = kl_allocator_default(); ready = 1; }
    return &a;
}

static int sf_files(void) {
    if (g_sf_file[0]) return 0;
    snprintf(g_sf_file, sizeof g_sf_file, "keel_sf_file_%u.tmp", (unsigned)rand());
    return fo_write(g_sf_file, SF_FILE_BODY);
}
static void sf_files_remove(void) {
    if (!g_sf_file[0]) return;
    remove(g_sf_file);
    g_sf_file[0] = '\0';
}

/* A TLS transport standing in for the socket: it takes g_bf_budget bytes, then blocks (0) or fails
 * (-1), recording what it took. */
static char g_bf_wire[4096];
static size_t g_bf_wn, g_bf_budget;
static int g_bf_then_fail, g_bf_tls_calls;
static kl_ssize_t bf_tls_write(KlTls *tls, KlSocketHandle fd, const void *d, size_t n) {
    (void)tls; (void)fd;
    g_bf_tls_calls++;
    if (g_bf_budget == 0) return g_bf_then_fail ? -1 : 0;
    size_t k = n < g_bf_budget ? n : g_bf_budget;
    if (k > sizeof g_bf_wire - g_bf_wn) k = sizeof g_bf_wire - g_bf_wn;
    memcpy(g_bf_wire + g_bf_wn, d, k);
    g_bf_wn += k;
    g_bf_budget -= k;
    return (kl_ssize_t)k;
}

enum { SF_BUFFER, SF_FILE };
static size_t sf_file_head_len(void) {           /* the head a file response's send writes */
    KlHttpResponse r;
    if (kl_http_response_init(&r, sf_alloc()) < 0) return 0;
    int fd = FO_OPEN(g_sf_file);
    if (fd < 0) { kl_http_response_free(&r); return 0; }
    kl_http_response_file(&r, fd, sizeof SF_FILE_BODY - 1);
    char cl[48];
    KlIoVec iov[7];
    size_t total = 0;
    if (kl_http_response_build_iovec(&r, iov, 7, cl, sizeof cl, &total) < 0) total = 0;
    kl_http_response_free(&r);
    return total;
}
static void sf_tls_case(int *utest_result, int mode, size_t budget, int then_fail) {
    ASSERT_EQ(0, sf_files());
    static KlTls tls;
    memset(&tls, 0, sizeof tls);
    tls.write = bf_tls_write;
    g_bf_wn = 0;
    g_bf_budget = budget;
    g_bf_then_fail = then_fail;
    g_bf_tls_calls = 0;
    KlHttpResponse r;
    ASSERT_EQ(0, kl_http_response_init(&r, sf_alloc()));
    r.tls = &tls;
    if (mode == SF_FILE) {
        int fd = FO_OPEN(g_sf_file);
        ASSERT_TRUE(fd >= 0);
        kl_http_response_file(&r, fd, sizeof SF_FILE_BODY - 1);
    } else {
        ASSERT_EQ(0, kl_http_response_body_copy(&r, SF_BODY, sizeof SF_BODY - 1));
    }
    int rc, sends = 0;
    do { rc = kl_http_response_send(&r); } while (rc == 1 && ++sends < 64);   /* event ticks */
    size_t on_wire = g_bf_wn;
    int failed = r.stream_error, committed = r.headers_sent;
    int calls = g_bf_tls_calls;
    g_bf_budget = sizeof g_bf_wire;                   /* the session would take anything now */
    int later = kl_http_response_send(&r);           /* a later send: driver, writable event */
    size_t later_wn = g_bf_wn;
    int later_calls = g_bf_tls_calls - calls;
    printf("  tls %s (budget %zu, %s): send %d, on wire %zu, committed %d, failed %d; "
           "later send %d, %d session writes, on wire %zu\n",
           mode == SF_FILE ? "file" : "buffered", budget, then_fail ? "then fails" : "then blocks",
           rc, on_wire, committed, failed, later, later_calls, later_wn);
    kl_http_response_free(&r);
    sf_files_remove();
    ASSERT_EQ(-1, rc);
    ASSERT_EQ(1, committed);
    ASSERT_EQ(1, failed);                             /* was 0: not failed */
    ASSERT_EQ(-1, later);                             /* was 0 or 1: sent on a failed session */
    ASSERT_EQ(0, later_calls);                        /* was >= 1: the failed session written */
    ASSERT_EQ(on_wire, later_wn);                     /* nothing followed the failure */
}

UTEST(send_fail, tls_a_buffered_response_cut_off_by_a_session_failure_is_failed) {
    sf_tls_case(utest_result, SF_BUFFER, 20, 1);     /* the status line and 3 header bytes */
}
UTEST(send_fail, tls_a_buffered_response_whose_session_failed_on_the_head_is_failed) {
    sf_tls_case(utest_result, SF_BUFFER, 0, 1);
}
UTEST(send_fail, tls_a_file_head_whose_session_failed_on_its_first_byte_is_failed) {
    sf_tls_case(utest_result, SF_FILE, 0, 1);
}
UTEST(send_fail, tls_a_file_head_whose_want_write_spin_gave_up_is_failed) {
    sf_tls_case(utest_result, SF_FILE, 0, 0);        /* nothing counted: a record may be partly out */
}
UTEST(send_fail, tls_a_file_body_cut_off_by_a_session_failure_is_failed) {
    ASSERT_EQ(0, sf_files());
    size_t head = sf_file_head_len();
    ASSERT_GT(head, (size_t)0);
    sf_tls_case(utest_result, SF_FILE, head + 5, 1);  /* the head and 5 body bytes, then -1 */
}

/* The file body's progress after a failure counts what the transport accepted, no more and no less:
 * file_offset is the body bytes the session (or socket) took before it failed, so nothing is read
 * again and resent behind them. Over TLS (the session takes the head and 5 body bytes, then fails),
 * and over a plaintext provider with no sendfile (the pread fallback: the socket takes the head and 5
 * body bytes, then fails for good), where a provider whose failure is not sticky would otherwise
 * take a later send's re-read of the chunk: the 5 bytes on the wire twice. */
static char g_sp_wire[4096];
static size_t g_sp_wn, g_sp_budget;
static int g_sp_calls;
static KlIoStatus g_sp_last;
static kl_ssize_t sp_send(void *ctx, KlSocketHandle fd, const void *d, size_t n) {
    (void)ctx; (void)fd;
    g_sp_calls++;
    if (g_sp_budget == 0) { g_sp_last = KL_IO_FATAL; return -1; }
    size_t k = n < g_sp_budget ? n : g_sp_budget;
    if (k > sizeof g_sp_wire - g_sp_wn) k = sizeof g_sp_wire - g_sp_wn;
    memcpy(g_sp_wire + g_sp_wn, d, k);
    g_sp_wn += k;
    g_sp_budget -= k;
    return (kl_ssize_t)k;
}
static KlIoStatus sp_io_status(void *ctx) { (void)ctx; return g_sp_last; }
static const KlSocketOps g_sp_ops = { .send = sp_send, .io_status = sp_io_status, .name = "no-sendfile" };

UTEST(send_fail, a_file_body_cut_off_counts_what_the_transport_took) {
    ASSERT_EQ(0, sf_files());
    size_t head = sf_file_head_len();
    ASSERT_GT(head, (size_t)0);
    for (int plain = 0; plain < 2; plain++) {
        static KlTls tls;
        memset(&tls, 0, sizeof tls);
        tls.write = bf_tls_write;
        KlSocketProvider prov = { .ops = &g_sp_ops, .context = NULL };
        KlEventCtx ev;
        memset(&ev, 0, sizeof ev);
        ev.sockets = &prov;
        g_bf_wn = g_sp_wn = 0;
        g_bf_budget = g_sp_budget = head + 5;
        g_bf_then_fail = 1;
        g_bf_tls_calls = g_sp_calls = 0;
        KlHttpResponse r;
        ASSERT_EQ(0, kl_http_response_init(&r, sf_alloc()));
        if (plain) {
            r.conn_fd = (KlSocketHandle)1;            /* the provider ignores it */
            r.ctx = &ev;
        } else {
            r.tls = &tls;
        }
        int fd = FO_OPEN(g_sf_file);
        ASSERT_TRUE(fd >= 0);
        kl_http_response_file(&r, fd, sizeof SF_FILE_BODY - 1);
        int rc, sends = 0;
        do { rc = kl_http_response_send(&r); } while (rc == 1 && ++sends < 64);
        size_t on_wire = plain ? g_sp_wn : g_bf_wn;
        uint64_t off = r.file_offset;
        int failed = r.stream_error, calls = plain ? g_sp_calls : g_bf_tls_calls;
        g_bf_budget = g_sp_budget = sizeof g_sp_wire;  /* the transport would take anything now */
        int later = kl_http_response_send(&r);
        int later_calls = (plain ? g_sp_calls : g_bf_tls_calls) - calls;
        size_t later_wn = plain ? g_sp_wn : g_bf_wn;
        printf("  %s file body: send %d, on wire %zu (head %zu), file_offset %llu, failed %d; "
               "later send %d, %d writes, on wire %zu\n", plain ? "plaintext (pread)" : "tls", rc,
               on_wire, head, (unsigned long long)off, failed, later, later_calls, later_wn);
        kl_http_response_free(&r);
        ASSERT_EQ(-1, rc);
        ASSERT_EQ(head + 5, on_wire);
        ASSERT_EQ((uint64_t)5, off);                  /* was 0: the 5 accepted bytes not counted */
        ASSERT_EQ(1, failed);
        ASSERT_EQ(-1, later);
        ASSERT_EQ(0, later_calls);
        ASSERT_EQ(on_wire, later_wn);                 /* was head + 10: the 5 bytes again */
    }
    sf_files_remove();
}

/* The plaintext sendfile branch: the head goes out through the provider's send, then its sendfile
 * fails for good (KL_IO_FATAL) after moving 5 bytes of the body. The response is failed as every
 * other file body branch fails it: no later send calls the provider again. Before: the send
 * returned -1 and left the response unfailed, so a later send went back to sendfile. */
static int g_sp_sendfiles;
static kl_ssize_t sp_sendfile(void *ctx, KlSocketHandle out_fd, int in_fd, uint64_t *offset,
                              size_t count) {
    (void)ctx; (void)out_fd; (void)in_fd; (void)count;
    if (g_sp_sendfiles++ == 0) { *offset += 5; return 5; }
    g_sp_last = KL_IO_FATAL;
    return -1;
}
static const KlSocketOps g_spf_ops = { .send = sp_send, .io_status = sp_io_status,
                                       .sendfile = sp_sendfile, .name = "sendfile-fails" };

UTEST(send_fail, a_plaintext_sendfile_body_that_fails_is_failed) {
    ASSERT_EQ(0, sf_files());
    KlSocketProvider prov = { .ops = &g_spf_ops, .context = NULL };
    KlEventCtx ev;
    memset(&ev, 0, sizeof ev);
    ev.sockets = &prov;
    g_sp_wn = 0;
    g_sp_budget = sizeof g_sp_wire;
    g_sp_calls = g_sp_sendfiles = 0;
    KlHttpResponse r;
    ASSERT_EQ(0, kl_http_response_init(&r, sf_alloc()));
    r.conn_fd = (KlSocketHandle)1;
    r.ctx = &ev;
    int fd = FO_OPEN(g_sf_file);
    ASSERT_TRUE(fd >= 0);
    kl_http_response_file(&r, fd, sizeof SF_FILE_BODY - 1);
    int rc, sends = 0;
    do { rc = kl_http_response_send(&r); } while (rc == 1 && ++sends < 64);
    int failed = r.stream_error, calls = g_sp_calls + g_sp_sendfiles;
    uint64_t off = r.file_offset;
    int later = kl_http_response_send(&r);
    int later_calls = g_sp_calls + g_sp_sendfiles - calls;
    printf("  plaintext sendfile body: send %d, file_offset %llu, failed %d; later send %d, %d calls\n",
           rc, (unsigned long long)off, failed, later, later_calls);
    kl_http_response_free(&r);
    sf_files_remove();
    ASSERT_EQ(-1, rc);
    ASSERT_EQ((uint64_t)5, off);
    ASSERT_EQ(1, failed);                             /* was 0 */
    ASSERT_EQ(-1, later);
    ASSERT_EQ(0, later_calls);                        /* was 1: sendfile again */
}

/* White box: the stream paths that write to the session directly mark the connection too. A server
 * connection's stream always runs through its outbound buffer (kl_http_response_begin_stream enables
 * it whenever the response has an allocator, and the drain writer marks the connection), so the
 * direct paths run only for a response with no outbound buffer. Here one is embedded in a
 * KlHttpConn, as a pooled connection's is (stream_inflight), with its allocator cleared so no
 * buffer is enabled: a begin whose head fails, a chunk that fails and an end that fails each fail
 * the response and mark the connection (kl_http_conn_res_tls_failed: tls_failed, which the release
 * and the pool's teardown read to skip close_notify). */
enum { IM_BEGIN, IM_CHUNK, IM_END };
static void im_case(int *utest_result, int which) {
    static KlTls tls;
    memset(&tls, 0, sizeof tls);
    tls.write = bf_tls_write;
    KlHttpConn *c = calloc(1, sizeof *c);
    ASSERT_TRUE(c != NULL);
    ASSERT_EQ(0, kl_http_response_init(&c->res, sf_alloc()));
    c->tls = &tls;
    c->res.tls = &tls;
    c->res.stream_inflight = 1;                       /* the connection's own response */
    KlAllocator *alloc = c->res.alloc;
    c->res.alloc = NULL;                              /* no outbound buffer: the direct paths */
    g_bf_wn = 0;
    g_bf_budget = which == IM_BEGIN ? 0 : sizeof g_bf_wire;
    g_bf_then_fail = 1;
    g_bf_tls_calls = 0;
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    int rb = kl_http_response_begin_stream(&c->res, 200, &w, &wc);
    int rw = 0, re = 0;
    if (which == IM_CHUNK) {
        g_bf_budget = 0;                              /* the session fails from here */
        rw = w ? w(wc, "chunk", 5) : -2;
    } else if (which == IM_END) {
        rw = w ? w(wc, "chunk", 5) : -2;
        g_bf_budget = 0;
        re = kl_http_response_end_stream(&c->res);
    }
    int failed = c->res.stream_error, marked = c->tls_failed;
    printf("  direct %s: begin %d, write %d, end %d; failed %d, connection marked %d\n",
           which == IM_BEGIN ? "begin" : which == IM_CHUNK ? "chunk" : "end",
           rb, rw, re, failed, marked);
    c->res.alloc = alloc;
    c->res.stream_inflight = 0;
    kl_http_response_free(&c->res);
    free(c);
    ASSERT_EQ(which == IM_BEGIN ? -1 : 0, rb);
    if (which == IM_CHUNK) ASSERT_EQ(-1, rw);
    if (which == IM_END) { ASSERT_EQ(0, rw); ASSERT_EQ(-1, re); }
    ASSERT_EQ(1, failed);
    ASSERT_EQ(1, marked);                             /* was 0 with the path's mark dropped */
}
UTEST(send_fail, tls_a_direct_begin_that_fails_marks_its_connection) { im_case(utest_result, IM_BEGIN); }
UTEST(send_fail, tls_a_direct_chunk_that_fails_marks_its_connection) { im_case(utest_result, IM_CHUNK); }
UTEST(send_fail, tls_a_direct_end_that_fails_marks_its_connection) { im_case(utest_result, IM_END); }

/* White box: the connection-level writes. conn_write (a WebSocket or HTTP/2 frame, a rejection
 * answer) refuses a session the connection marked failed without calling it, and conn_write_all that
 * gives up a refused (WANT_WRITE) readiness write marks the session, as a record of those bytes may
 * be left partly out. */
static int g_cw_calls;
static kl_ssize_t cw_write(KlTls *tls, KlSocketHandle fd, const void *d, size_t n) {
    (void)tls; (void)fd; (void)d; (void)n;
    g_cw_calls++;
    return 0;                                         /* WANT_WRITE, always */
}
UTEST(send_fail, tls_conn_write_refuses_a_marked_session_and_a_given_up_write_marks_it) {
    static KlTls tls;
    memset(&tls, 0, sizeof tls);
    tls.write = cw_write;
    KlHttpConn *c = calloc(1, sizeof *c);
    ASSERT_TRUE(c != NULL);
    c->tls = &tls;
    g_cw_calls = 0;
    int spun = conn_write_all(c, "x", 1);              /* never taken: given up */
    int calls = g_cw_calls, marked = c->tls_failed;
    g_cw_calls = 0;
    kl_ssize_t after = conn_write(c, "y", 1);          /* the marked session */
    int after_calls = g_cw_calls;
    printf("  conn_write_all gave up %d after %d writes, marked %d; conn_write then %zd, %d writes\n",
           spun, calls, marked, (ssize_t)after, after_calls);
    free(c);
    ASSERT_EQ(-1, spun);
    ASSERT_GT(calls, 1);
    ASSERT_EQ(1, marked);                             /* was 0: the spin gave up unmarked */
    ASSERT_EQ(-1, (int)after);
    ASSERT_EQ(0, after_calls);                        /* was 1: the failed session written */
}

/* The other side of the contract: a TLS session that only defers (WANT_WRITE, 0) part way through a
 * buffered response does not fail it. The session takes exactly the status line (the first segment,
 * 17 bytes), so the next send's write is answered 0 at a segment boundary: the send yields (1) with
 * nothing taken, nothing is marked, and a later send with room resumes at send_offset and completes
 * it (0), every byte once. */
UTEST(send_fail, tls_a_buffered_response_whose_session_blocks_part_way_resumes) {
    static KlTls tls;
    memset(&tls, 0, sizeof tls);
    tls.write = bf_tls_write;
    g_bf_wn = 0;
    g_bf_budget = 17;                                 /* "HTTP/1.1 200 OK\r\n", the first segment */
    g_bf_then_fail = 0;                               /* then blocks: WANT_WRITE */
    g_bf_tls_calls = 0;
    KlHttpResponse r;
    ASSERT_EQ(0, kl_http_response_init(&r, sf_alloc()));
    r.tls = &tls;
    ASSERT_EQ(0, kl_http_response_body_copy(&r, SF_BODY, sizeof SF_BODY - 1));
    int first = kl_http_response_send(&r);           /* takes the status line, 17 */
    int calls1 = g_bf_tls_calls;
    size_t wn1 = g_bf_wn;
    int second = kl_http_response_send(&r);          /* the session answers 0: WANT_WRITE */
    int blocked_write = g_bf_tls_calls == calls1 + 1 && g_bf_wn == wn1;
    int failed = r.stream_error;
    g_bf_budget = sizeof g_bf_wire;
    int rc, sends = 0;
    do { rc = kl_http_response_send(&r); } while (rc == 1 && ++sends < 64);
    char cl[48];
    KlIoVec iov[7];
    size_t total = 0;
    ASSERT_GT(kl_http_response_build_iovec(&r, iov, 7, cl, sizeof cl, &total), 0);
    printf("  tls blocks part way: %d then %d (failed %d), then %d; on wire %zu of %zu\n", first,
           second, failed, rc, g_bf_wn, total);
    int whole = g_bf_wn == total && memcmp(g_bf_wire + g_bf_wn - (sizeof SF_BODY - 1), SF_BODY,
                                           sizeof SF_BODY - 1) == 0;
    kl_http_response_free(&r);
    ASSERT_EQ(1, first);
    ASSERT_EQ((size_t)17, wn1);
    ASSERT_TRUE(blocked_write);                       /* the session was asked and took nothing */
    ASSERT_EQ(1, second);                             /* yields: not -1 */
    ASSERT_EQ(0, failed);
    ASSERT_EQ(0, rc);
    ASSERT_TRUE(whole);
}


UTEST_MAIN();
