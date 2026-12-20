#include "utest.h"
#include <keel/http_response.h>
#include <keel/http_sse.h>
#include <keel/event_ctx.h>
#include <keel/socket.h>
#include <keel/tls.h>     /* KlTls: a fake session for the HEAD file resend test */
#include "event_caps.h"   /* kl_internal_event_caps: the loop's drive model decides the stream writer */
#include "http_response_internal.h"
#include <keel/http_compress.h>
#include "net_compat.h"
#include <stdint.h>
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

    ASSERT_EQ(kl_internal_http_response_stream_writev(&res, iov, 2), -1);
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
 *     completion_output.a_streamed_response_outside_a_pooled_connection_is_refused). Its first
 *     write is refused, so nothing of the head left: the begin leaves the response uncommitted,
 *     with no stream error and its headers as they were, for a fallback body. */
UTEST(response, streaming_chunked_explicit_builtin_provider) {
    KlAllocator a = kl_allocator_default();
    KlEventCtx ectx;
    ASSERT_EQ(kl_event_ctx_init(&ectx, &a), 0);
    int completion = (kl_internal_event_caps(&ectx.loop) & KL_EVENT_CAP_COMPLETION) != 0;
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
    int committed = kl_http_response_committed(&res);
    size_t hdr_len = res.hdr_len;
    if (begin == 0) end = kl_http_response_end_stream(&res);
    kl_test_closesock(pipefd[1]);

    char buf[2048];
    kl_ssize_t n = kl_test_sockread(pipefd[0], buf, sizeof(buf) - 1);
    kl_test_closesock(pipefd[0]);
    kl_http_response_free(&res);
    kl_event_ctx_free(&ectx);

    if (completion) {
        ASSERT_EQ(begin, -1);   /* the status line already goes through the stream writer: refused */
        ASSERT_EQ(st_err, 0);   /* nothing of the head left: not failed, not committed */
        ASSERT_EQ(committed, 0);
        ASSERT_EQ(hdr_len, (size_t)0);   /* no Transfer-Encoding left behind */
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

/* kl_http_response_json and kl_http_response_error: on -1 the response is unchanged. A snapshot of
 * everything they could touch: the status, the header block byte for byte, and the body. */
typedef struct {
    int status;
    size_t hdr_len;
    char hdr[1024];
    KlHttpBodyMode body_mode;
    const char *body;
    size_t body_len;
    char *body_owned;
    size_t body_owned_size;
} RespSnap;

static void resp_snap(const KlHttpResponse *r, RespSnap *s) {
    s->status = r->status;
    s->hdr_len = r->hdr_len;
    memcpy(s->hdr, r->hdr_buf, r->hdr_len < sizeof s->hdr ? r->hdr_len : sizeof s->hdr);
    s->body_mode = r->body_mode;
    s->body = r->body;
    s->body_len = r->body_len;
    s->body_owned = r->body_owned;
    s->body_owned_size = r->body_owned_size;
}

static int resp_same(const KlHttpResponse *r, const RespSnap *s) {
    return r->status == s->status && r->hdr_len == s->hdr_len && s->hdr_len <= sizeof s->hdr &&
           memcmp(r->hdr_buf, s->hdr, s->hdr_len) == 0 && r->body_mode == s->body_mode &&
           r->body == s->body && r->body_len == s->body_len && r->body_owned == s->body_owned &&
           r->body_owned_size == s->body_owned_size;
}

/* A response with a status, a header and a body set, padded with one more header so that exactly
 * `room` bytes are left before the header buffer must grow. */
static int resp_prepared(KlHttpResponse *r, KlAllocator *a, size_t room) {
    static const char prev[] = "previous body";
    char pad[512];
    if (kl_http_response_init(r, a) != 0) return -1;
    kl_http_response_status(r, 201);
    if (kl_http_response_header(r, "X-Keep", "1") != 0) return -1;
    if (kl_http_response_body_copy(r, prev, sizeof prev - 1) != 0) return -1;
    size_t want = r->hdr_cap - r->hdr_len - room - 9;   /* "X-Pad: " and "\r\n" */
    if (want >= sizeof pad) return -1;
    memset(pad, 'p', want);
    pad[want] = '\0';
    if (kl_http_response_header(r, "X-Pad", pad) != 0) return -1;
    return r->hdr_cap - r->hdr_len == room ? 0 : -1;
}

/* 0: json, 1: error, 2: error with a NULL message. */
static int resp_convenience(KlHttpResponse *r, int which) {
    if (which == 0) return kl_http_response_json(r, 404, "{\"e\":1}", 7);
    return kl_http_response_error(r, 503, which == 1 ? "busy" : NULL);
}

/* The Content-Type append fails on allocation: with no room at all, and with room for the header
 * name only (written past the header block's end and rolled back). Both setters return -1 and the
 * status, the header bytes and the body are exactly as before. */
UTEST(response, json_error_alloc_failure_changes_nothing) {
    static const size_t rooms[] = { 0, 12 };   /* 12: "Content-Type" fits, ": " does not */
    for (int which = 0; which < 3; which++) {
        for (size_t i = 0; i < sizeof rooms / sizeof rooms[0]; i++) {
            SwitchAlloc sa;
            KlAllocator a = switch_alloc(&sa);
            KlHttpResponse res;
            ASSERT_EQ(resp_prepared(&res, &a, rooms[i]), 0);
            size_t cap = res.hdr_cap;
            RespSnap before;
            resp_snap(&res, &before);

            sa.fail = 1;
            EXPECT_EQ(resp_convenience(&res, which), -1);
            sa.fail = 0;
            EXPECT_TRUE(resp_same(&res, &before));
            EXPECT_EQ(res.status, 201);
            EXPECT_EQ(res.hdr_cap, cap);

            /* The response stays usable: the same call now succeeds. */
            EXPECT_EQ(resp_convenience(&res, which), 0);
            EXPECT_EQ(res.status, which == 0 ? 404 : 503);
            kl_http_response_free(&res);
        }
    }
}

/* The header block refuses to grow past what a size_t can count (the append's own bound, reached
 * here by forging hdr_len, no allocation involved): the same, nothing changes. */
UTEST(response, json_error_header_bound_changes_nothing) {
    for (int which = 0; which < 3; which++) {
        KlAllocator a = kl_allocator_default();
        KlHttpResponse res;
        ASSERT_EQ(resp_prepared(&res, &a, 40), 0);
        size_t real_len = res.hdr_len;
        res.hdr_len = SIZE_MAX - 4;           /* no room for "Content-Type" */
        int status = res.status;
        const char *body = res.body;
        size_t body_len = res.body_len;
        KlHttpBodyMode mode = res.body_mode;

        EXPECT_EQ(resp_convenience(&res, which), -1);
        EXPECT_EQ(res.hdr_len, SIZE_MAX - 4);
        res.hdr_len = real_len;
        EXPECT_EQ(res.status, status);
        EXPECT_TRUE(res.body == body);
        EXPECT_EQ(res.body_len, body_len);
        EXPECT_EQ(res.body_mode, mode);
        kl_http_response_free(&res);
    }
}

/* Success is unchanged: the status, exactly one Content-Type line appended after the headers
 * already there (growing the block when it is full), and the borrowed body. */
UTEST(response, json_error_success_unchanged) {
    static const size_t rooms[] = { 0, 12, 100 };
    for (int which = 0; which < 3; which++) {
        for (size_t i = 0; i < sizeof rooms / sizeof rooms[0]; i++) {
            KlAllocator a = kl_allocator_default();
            KlHttpResponse res;
            ASSERT_EQ(resp_prepared(&res, &a, rooms[i]), 0);
            RespSnap before;
            resp_snap(&res, &before);
            ASSERT_EQ(resp_convenience(&res, which), 0);

            const char *line = which == 0 ? "Content-Type: application/json\r\n"
                                          : "Content-Type: text/plain\r\n";
            size_t ll = strlen(line);
            EXPECT_EQ(res.hdr_len, before.hdr_len + ll);
            EXPECT_EQ(memcmp(res.hdr_buf, before.hdr, before.hdr_len), 0);
            EXPECT_EQ(memcmp(res.hdr_buf + before.hdr_len, line, ll), 0);
            EXPECT_EQ(res.status, which == 0 ? 404 : 503);
            EXPECT_EQ(res.body_mode, KL_HTTP_BODY_BUFFER);
            if (which == 0) {
                EXPECT_EQ(res.body_len, (size_t)7);
                EXPECT_EQ(memcmp(res.body, "{\"e\":1}", 7), 0);
            } else if (which == 1) {
                EXPECT_EQ(res.body_len, (size_t)4);
                EXPECT_EQ(memcmp(res.body, "busy", 4), 0);
            } else {
                EXPECT_EQ(res.body_len, (size_t)0);
            }
            /* The owned body the borrow replaced stays the response's, freed with it. */
            EXPECT_TRUE(res.body_owned == before.body_owned);
            kl_http_response_free(&res);
        }
    }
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

/* The buffered body setters with NULL data and a length: each is refused before anything changes
 * (status, headers and the body already set stay as they are), kl_http_response_json included, as
 * kl_http_response_body_copy and kl_http_response_body_compress already were.
 * kl_http_response_body_borrow returns nothing: it leaves the response as it is. NULL data with
 * no length is a valid empty body for every one of them. */
static int bn_identity(KlCompress *self, const char *in, size_t n, char **out, size_t *ol,
                       KlAllocator *a) {
    (void)self;
    *out = kl_malloc(a, n);
    if (!*out) return -1;
    memcpy(*out, in, n);
    *ol = n;
    return 0;
}
static int bn_feed(KlCompress *self, const char *d, size_t l, int f,
                   int (*emit)(void *, const char *, size_t), void *c) {
    (void)self; (void)f;
    return l ? emit(c, d, l) : 0;
}
static const char *bn_enc(KlCompress *self) { (void)self; return "x-test"; }
static int g_bn_made;
static void bn_destroy(KlCompress *self) { (void)self; }
static KlCompress g_bn_codec = { bn_identity, bn_feed, bn_enc, NULL, bn_destroy, NULL };
static KlCompress *bn_factory(KlCompressCtx *ctx, KlAllocator *a) {
    (void)ctx; (void)a;
    g_bn_made++;
    return &g_bn_codec;
}

/* The header block holds exactly hdr_len bytes: search within them (memmem is not portable). */
static int bn_has(const char *buf, size_t len, const char *pat) {
    size_t m = strlen(pat);
    for (size_t i = 0; buf && i + m <= len; i++)
        if (memcmp(buf + i, pat, m) == 0) return 1;
    return 0;
}

enum { BN_BORROW, BN_COPY, BN_JSON, BN_COMPRESS, BN_N };
static int bn_set(int site, KlHttpResponse *res, const char *data, size_t len) {
    KlCompressConfig cc = { .factory = bn_factory };
    switch (site) {
    case BN_BORROW: kl_http_response_body_borrow(res, data, len); return 0;
    case BN_COPY:   return kl_http_response_body_copy(res, data, len);
    case BN_JSON:   return kl_http_response_json(res, 500, data, len);
    default:        return kl_http_response_body_compress(res, &cc, data, len);
    }
}

UTEST(response, body_setters_refuse_null_data_with_a_length_and_change_nothing) {
    for (int site = 0; site < BN_N; site++) {
        KlAllocator a = kl_allocator_default();
        KlHttpResponse res;
        ASSERT_EQ(0, kl_http_response_init(&res, &a));
        ASSERT_EQ(0, kl_http_response_body_copy(&res, "OLD", 3));
        size_t hdr = res.hdr_len;
        g_bn_made = 0;
        int rc = bn_set(site, &res, NULL, 3);
        if (site != BN_BORROW) EXPECT_EQ(-1, rc);
        EXPECT_EQ(200, res.status);                      /* the status is not changed */
        EXPECT_EQ(hdr, res.hdr_len);                     /* nor a header added */
        EXPECT_EQ(KL_HTTP_BODY_BUFFER, res.body_mode);
        EXPECT_EQ((size_t)3, res.body_len);              /* the body set before stays */
        EXPECT_TRUE(res.body != NULL && memcmp(res.body, "OLD", 3) == 0);
        EXPECT_EQ(0, g_bn_made);                         /* no codec made */
        kl_http_response_free(&res);
    }
}

UTEST(response, body_setters_take_null_data_with_no_length_as_an_empty_body) {
    for (int site = 0; site < BN_N; site++) {
        KlAllocator a = kl_allocator_default();
        KlHttpResponse res;
        ASSERT_EQ(0, kl_http_response_init(&res, &a));
        ASSERT_EQ(0, kl_http_response_body_copy(&res, "OLD", 3));
        EXPECT_EQ(0, bn_set(site, &res, NULL, 0));
        EXPECT_EQ(KL_HTTP_BODY_BUFFER, res.body_mode);
        EXPECT_EQ((size_t)0, res.body_len);
        if (site == BN_JSON) {
            EXPECT_EQ(500, res.status);
            EXPECT_TRUE(bn_has(res.hdr_buf, res.hdr_len, "Content-Type: application/json\r\n"));
        }
        kl_http_response_free(&res);
    }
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
 * records what reached the wire. The progress point (kl_internal_http_response_stream_progress) is called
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
    kl_internal_http_response_stream_progress(&t->res);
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
    kl_internal_http_response_stream_progress(&t.res);              /* pending == capacity: no edge */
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
    kl_internal_http_response_stream_progress(&t.res);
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

/* ── The legacy writers' invalid input: the bounded writer's rule ─────────────────────────────────
 * kl_internal_http_response_stream_write (the writer from begin_stream) and kl_internal_http_response_stream_writev
 * refuse an invalid write on an open stream as the bounded writer does: -1, the stream failed
 * (sticky, the end refused), nothing emitted. The arguments are checked before the HEAD shortcut. */
enum { LW_NULL_DATA, LW_V_NULL_BASE, LW_V_NULL_IOV, LW_V_IOVCNT_NEG, LW_V_IOVCNT_OVER, LW_V_OVERFLOW,
       LW_N };
static int lw_invalid(int site, KlHttpResponse *res) {
    KlIoVec iov[KL_HTTP_STREAM_IOV_MAX + 1];
    for (int i = 0; i <= KL_HTTP_STREAM_IOV_MAX; i++) iov[i] = (KlIoVec){ .base = "x", .len = 1 };
    switch (site) {
    case LW_NULL_DATA:     return kl_internal_http_response_stream_write(res, NULL, 5);
    case LW_V_NULL_BASE:   iov[1] = (KlIoVec){ .base = NULL, .len = 5 };   /* after a valid entry */
                           return kl_internal_http_response_stream_writev(res, iov, 2);
    case LW_V_NULL_IOV:    return kl_internal_http_response_stream_writev(res, NULL, 1);
    case LW_V_IOVCNT_NEG:  return kl_internal_http_response_stream_writev(res, iov, -1);
    case LW_V_IOVCNT_OVER: return kl_internal_http_response_stream_writev(res, iov, KL_HTTP_STREAM_IOV_MAX + 1);
    default:               iov[0].len = SIZE_MAX;                  /* the total overflows; never read */
                           return kl_internal_http_response_stream_writev(res, iov, 2);
    }
}

UTEST(stream_legacy_invalid, every_invalid_write_fails_the_stream_and_emits_nothing) {
    for (int head = 0; head <= 1; head++) {
        for (int site = 0; site < LW_N; site++) {
            Gate t;
            ASSERT_EQ(gate_begin(&t, 1024), 0);
            t.res.head_request = head;
            if (!head) ASSERT_EQ(kl_internal_http_response_stream_write(&t.res, "ab", 2), 0);
            size_t pending = kl_http_response_stream_pending(&t.res);
            ASSERT_EQ(-1, lw_invalid(site, &t.res));
            EXPECT_EQ(1, t.res.stream_error);
            EXPECT_EQ(pending, kl_http_response_stream_pending(&t.res));   /* nothing added */
            EXPECT_EQ(-1, kl_internal_http_response_stream_write(&t.res, "x", 1));   /* sticky */
            EXPECT_EQ(-1, kl_http_response_end_stream(&t.res));
            EXPECT_FALSE(t.res.stream_ended);
            t.g.open = 1;
            (void)kl_drain_flush(&t.res.drain);
            EXPECT_EQ(t.g.wire_len, head ? (size_t)0 : (size_t)7);       /* "2\r\nab\r\n" only */
            kl_http_response_free(&t.res);
        }
    }
}

/* Valid input keeps its behaviour: an empty write (NULL data with no length, a NULL vector with no
 * count, an empty entry with a NULL base) is taken and emits nothing, on HEAD too; HEAD takes a
 * valid write and emits nothing. */
UTEST(stream_legacy_invalid, empty_writes_and_head_stay_valid) {
    for (int head = 0; head <= 1; head++) {
        Gate t;
        ASSERT_EQ(gate_begin(&t, 1024), 0);
        t.res.head_request = head;
        KlIoVec v[2] = { { NULL, 0 }, { "ab", 2 } };
        EXPECT_EQ(0, kl_internal_http_response_stream_write(&t.res, NULL, 0));
        EXPECT_EQ(0, kl_internal_http_response_stream_writev(&t.res, NULL, 0));
        EXPECT_EQ(0, kl_internal_http_response_stream_writev(&t.res, v, 1));
        EXPECT_EQ((size_t)0, kl_http_response_stream_pending(&t.res));
        EXPECT_EQ(0, kl_internal_http_response_stream_writev(&t.res, v, 2));     /* a NULL empty entry */
        EXPECT_EQ(0, t.res.stream_error);
        EXPECT_EQ(head ? (size_t)0 : (size_t)7, kl_http_response_stream_pending(&t.res));
        EXPECT_EQ(0, kl_http_response_end_stream(&t.res));
        t.g.open = 1;
        (void)kl_drain_flush(&t.res.drain);
        if (head) EXPECT_EQ((size_t)0, t.g.wire_len);
        else {
            EXPECT_EQ((size_t)12, t.g.wire_len);
            EXPECT_EQ(0, memcmp(t.g.wire, "2\r\nab\r\n0\r\n\r\n", 12));
        }
        kl_http_response_free(&t.res);
    }
}

/* No open stream: refused before the arguments are looked at, nothing changed (not sticky); no
 * response at all: -1. As the bounded writer answers CLOSED and ERROR there. */
UTEST(stream_legacy_invalid, no_stream_is_refused_without_failing_it) {
    EXPECT_EQ(-1, kl_internal_http_response_stream_write(NULL, NULL, 5));
    EXPECT_EQ(-1, kl_internal_http_response_stream_writev(NULL, NULL, 1));
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    ASSERT_EQ(kl_http_response_init(&res, &a), 0);
    for (int site = 0; site < LW_N; site++) {
        ASSERT_EQ(-1, lw_invalid(site, &res));                          /* not begun */
        EXPECT_EQ(0, res.stream_error);
    }
    kl_http_response_free(&res);
    Gate t;
    ASSERT_EQ(gate_begin(&t, 1024), 0);
    ASSERT_EQ(0, kl_http_response_end_stream(&t.res));
    for (int site = 0; site < LW_N; site++) {
        ASSERT_EQ(-1, lw_invalid(site, &t.res));                        /* ended */
        EXPECT_EQ(0, t.res.stream_error);
    }
    EXPECT_EQ(0, kl_http_response_end_stream(&t.res));                  /* still ended cleanly */
    kl_http_response_free(&t.res);
}

/* A NULL base with the smallest length is invalid too, for both legacy writers and the bounded one:
 * each fails the stream and emits nothing. */
UTEST(stream_legacy_invalid, a_null_base_of_length_one_fails_the_stream) {
    for (int site = 0; site < 3; site++) {
        Gate t;
        ASSERT_EQ(gate_begin(&t, 1024), 0);
        KlIoVec v[2] = { { "a", 1 }, { NULL, 1 } };
        if (site == 0) EXPECT_EQ(-1, kl_internal_http_response_stream_write(&t.res, NULL, 1));
        else if (site == 1) EXPECT_EQ(-1, kl_internal_http_response_stream_writev(&t.res, v, 2));
        else EXPECT_EQ(KL_HTTP_STREAM_ERROR, kl_http_response_stream_try_writev(&t.res, v, 2));
        EXPECT_EQ(1, t.res.stream_error);
        EXPECT_EQ((size_t)0, kl_http_response_stream_pending(&t.res));
        EXPECT_EQ(-1, kl_http_response_end_stream(&t.res));
        kl_http_response_free(&t.res);
    }
}

/* ERROR takes precedence over TOO_LARGE: a vector whose total overflows and that also holds a NULL
 * base with a length is invalid, so the bounded writer fails the stream rather than answer
 * TOO_LARGE. The lengths are never read. */
UTEST(stream_legacy_invalid, an_invalid_entry_beats_an_overflowing_total) {
    Gate t;
    ASSERT_EQ(gate_begin(&t, 1024), 0);
    static char big[1];
    KlIoVec v[3] = { { big, SIZE_MAX / 2 }, { big, SIZE_MAX / 2 }, { NULL, 1 } };
    EXPECT_EQ(KL_HTTP_STREAM_ERROR, kl_http_response_stream_try_writev(&t.res, v, 3));
    EXPECT_EQ(1, t.res.stream_error);
    kl_http_response_free(&t.res);
    /* Without the NULL entry the same total is TOO_LARGE and the stream is not failed. */
    ASSERT_EQ(gate_begin(&t, 1024), 0);
    EXPECT_EQ(KL_HTTP_STREAM_TOO_LARGE, kl_http_response_stream_try_writev(&t.res, v, 2));
    EXPECT_EQ(0, t.res.stream_error);
    kl_http_response_free(&t.res);
}

/* The bounded writer, for reference: the same inputs, ERROR and the stream failed, HEAD included. */
UTEST(stream_legacy_invalid, the_bounded_writer_refuses_the_same_inputs) {
    for (int head = 0; head <= 1; head++) {
        for (int site = 0; site < LW_V_OVERFLOW; site++) {             /* overflow: TOO_LARGE */
            Gate t;
            ASSERT_EQ(gate_begin(&t, 1024), 0);
            t.res.head_request = head;
            KlIoVec iov[KL_HTTP_STREAM_IOV_MAX + 1];
            for (int i = 0; i <= KL_HTTP_STREAM_IOV_MAX; i++) iov[i] = (KlIoVec){ "x", 1 };
            KlHttpStreamStatus st;
            switch (site) {
            case LW_NULL_DATA:    st = kl_http_response_stream_try_write(&t.res, NULL, 5); break;
            case LW_V_NULL_BASE:  iov[1] = (KlIoVec){ NULL, 5 };
                                  st = kl_http_response_stream_try_writev(&t.res, iov, 2); break;
            case LW_V_NULL_IOV:   st = kl_http_response_stream_try_writev(&t.res, NULL, 1); break;
            case LW_V_IOVCNT_NEG: st = kl_http_response_stream_try_writev(&t.res, iov, -1); break;
            default: st = kl_http_response_stream_try_writev(&t.res, iov, KL_HTTP_STREAM_IOV_MAX + 1);
            }
            EXPECT_EQ(KL_HTTP_STREAM_ERROR, st);
            EXPECT_EQ(1, t.res.stream_error);
            kl_http_response_free(&t.res);
        }
    }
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
    EXPECT_EQ(kl_internal_http_response_stream_write(&t.res, p, 3000), 0);
    EXPECT_EQ(kl_internal_http_response_stream_write(&t.res, p, 3000), -1);   /* past it: fatal, as before */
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
    EXPECT_EQ(kl_internal_http_response_stream_write(&t.res, "abc", 3), 0);
    EXPECT_EQ(kl_http_response_end_stream(&t.res), 0);
    EXPECT_EQ(kl_internal_http_response_stream_write(&t.res, "late", 4), -1);   /* was 0, and on the wire */
    KlIoVec v = { (void *)"late", 4 };
    EXPECT_EQ(kl_internal_http_response_stream_writev(&t.res, &v, 1), -1);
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
    (void)kl_internal_http_response_stream_write(&g_od->res, "TAIL", 4);
    (void)kl_http_response_end_stream(&g_od->res);
}
UTEST(stream_termination, send_is_not_done_while_on_drain_refilled_the_drain) {
    static Gate t;
    ASSERT_EQ(gate_begin(&t, 4096), 0);
    g_od = &t;
    g_od_calls = 0;
    EXPECT_EQ(kl_internal_http_response_stream_write(&t.res, "abc", 3), 0);     /* buffered: gate closed */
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
    EXPECT_EQ(kl_internal_http_response_stream_write(&t.res, "abc", 3), 0);
    EXPECT_EQ(kl_http_response_end_stream(&t.res), 0);
    size_t before = t.g.wire_len;
    kl_http_response_reset(&t.res);
    EXPECT_EQ(kl_http_response_stream_try_write(&t.res, "x", 1), KL_HTTP_STREAM_CLOSED);
    EXPECT_EQ(kl_internal_http_response_stream_write(&t.res, "x", 1), -1);      /* was 0, a chunk on the wire */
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
    EXPECT_EQ(kl_internal_http_response_stream_write(&t.res, "abc", 3), 0);   /* begun, not ended */
    size_t before = t.g.wire_len;
    kl_http_response_free(&t.res);
    EXPECT_EQ(kl_http_response_stream_try_write(&t.res, "x", 1), KL_HTTP_STREAM_CLOSED);  /* was ERROR */
    EXPECT_FALSE(t.res.stream_error);
    EXPECT_EQ(kl_internal_http_response_stream_write(&t.res, "x", 1), -1);
    EXPECT_EQ(kl_http_response_end_stream(&t.res), -1);
    EXPECT_EQ(kl_http_response_stream_pending(&t.res), (size_t)0);
    EXPECT_EQ(kl_http_response_stream_on_writable(&t.res, gate_on_writable, &t), 0);
    kl_internal_http_response_stream_progress(&t.res);                          /* never fires: no stream */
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
    EXPECT_EQ(kl_internal_http_response_stream_write(&t.res, "abc", 3), 0);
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

/* ── A stream sink (an HTTP/2 stream's response): body bytes go to the sink, unframed ──────────── */

typedef struct {
    int begins, ends, fail_begin, aborts, fails;
    int fail_write, fail_end;   /* the transport refuses every write / the end (a failed session) */
    char buf[256];
    size_t len, taken;          /* taken: bytes the "transport" pulled (pending = len - taken) */
    int last_bounded;
} FakeSink;

static int fs_begin(void *ctx) { FakeSink *f = ctx; f->begins++; return f->fail_begin ? -1 : 0; }
static int fs_write(void *ctx, const KlIoVec *iov, int iovcnt, size_t len, int bounded) {
    FakeSink *f = ctx;
    f->last_bounded = bounded;
    if (f->fail_write) return -1;
    if (!bounded && f->len - f->taken + len > 64) return -1;      /* the hard cap (= capacity) */
    for (int i = 0; i < iovcnt; i++) {
        if (f->len + iov[i].len > sizeof(f->buf)) return -1;
        memcpy(f->buf + f->len, iov[i].base, iov[i].len);
        f->len += iov[i].len;
    }
    return 0;
}
static int fs_end(void *ctx) { FakeSink *f = ctx; f->ends++; return f->fail_end ? -1 : 0; }
static size_t fs_pending(const void *ctx) { const FakeSink *f = ctx; return f->len - f->taken; }
static int fs_abort(void *ctx) {
    FakeSink *f = ctx;
    if (f->aborts) return -1;                     /* the transport's own once */
    f->aborts++;
    f->len = f->taken = 0;                        /* the buffer is dropped */
    return 0;
}
static void fs_fail(void *ctx) { FakeSink *f = ctx; f->fails++; }
static const KlHttpStreamSink fake_sink = { fs_begin, fs_write, fs_end, fs_pending, fs_abort,
                                            fs_fail };

static int g_close_calls, g_close_completed;
static void on_sink_close(void *ctx, int completed) {
    (void)ctx;
    g_close_calls++;
    g_close_completed = completed;
}
static int g_sink_edges;
static void on_sink_edge(void *ctx) { (void)ctx; g_sink_edges++; }

static void sink_res(KlHttpResponse *res, KlAllocator *a, FakeSink *f) {
    memset(f, 0, sizeof(*f));
    kl_http_response_init(res, a);
    res->conn_fd = KL_INVALID_SOCKET;               /* no HTTP/1.1 target, as an HTTP/2 stream */
    res->stream_sink = &fake_sink;
    res->stream_sink_ctx = f;
    res->stream_capacity = 64;
}

/* The body reaches the sink unframed (no chunk size lines), admission is against the payload alone,
 * and the end is the sink's, once. */
UTEST(response, sink_takes_the_body_unframed_and_bounded) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    FakeSink f;
    sink_res(&res, &a, &f);
    KlHttpResponseWriteFn w; void *wc;
    ASSERT_EQ(0, kl_http_response_begin_stream(&res, 200, &w, &wc));
    ASSERT_EQ(1, f.begins);
    ASSERT_EQ(-1, kl_http_response_begin_stream(&res, 200, &w, &wc));   /* one stream */
    ASSERT_EQ(1, f.begins);
    ASSERT_EQ(0, kl_http_response_stream_on_writable(&res, on_sink_edge, NULL));
    g_sink_edges = 0;

    ASSERT_EQ(KL_HTTP_STREAM_ACCEPTED, kl_http_response_stream_try_write(&res, "hello", 5));
    ASSERT_EQ(1, f.last_bounded);
    ASSERT_EQ((size_t)5, f.len);
    ASSERT_EQ(0, memcmp(f.buf, "hello", 5));                           /* no "5\r\n" framing */
    ASSERT_EQ((size_t)5, kl_http_response_stream_pending(&res));
    ASSERT_EQ(KL_HTTP_STREAM_TOO_LARGE, kl_http_response_stream_try_write(&res, f.buf, 65));
    char fill[59];
    memset(fill, 'x', sizeof(fill));
    ASSERT_EQ(KL_HTTP_STREAM_ACCEPTED, kl_http_response_stream_try_write(&res, fill, 59));  /* = 64 */
    ASSERT_EQ(KL_HTTP_STREAM_WOULD_BLOCK, kl_http_response_stream_try_write(&res, "!", 1));
    ASSERT_EQ(KL_HTTP_STREAM_WOULD_BLOCK, kl_internal_http_response_stream_admit(&res, 1));
    ASSERT_EQ((size_t)64, f.len);                                       /* nothing of it taken */
    f.taken = 10;                                                       /* the transport pulled */
    kl_internal_http_response_stream_progress(&res);
    ASSERT_EQ(1, g_sink_edges);                                         /* the edge fires once */
    ASSERT_EQ(KL_HTTP_STREAM_ACCEPTED, kl_http_response_stream_try_write(&res, "!", 1));

    ASSERT_EQ(0, kl_http_response_end_stream(&res));
    ASSERT_EQ(0, kl_http_response_end_stream(&res));                   /* idempotent */
    ASSERT_EQ(1, f.ends);
    ASSERT_EQ(KL_HTTP_STREAM_CLOSED, kl_http_response_stream_try_write(&res, "x", 1));
    kl_http_response_free(&res);
}

/* The legacy writer is not admitted against the bound but stops at the sink's cap: past it the
 * stream fails (sticky), as an HTTP/1.1 drain fails at its cap. */
UTEST(response, sink_legacy_writer_fails_past_the_cap) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    FakeSink f;
    sink_res(&res, &a, &f);
    KlHttpResponseWriteFn w; void *wc;
    ASSERT_EQ(0, kl_http_response_begin_stream(&res, 200, &w, &wc));
    char big[40];
    memset(big, 'y', sizeof(big));
    ASSERT_EQ(0, w(wc, big, sizeof(big)));
    ASSERT_EQ(0, f.last_bounded);
    ASSERT_EQ(-1, w(wc, big, sizeof(big)));                             /* 80 > 64 */
    ASSERT_EQ(KL_HTTP_STREAM_ERROR, kl_http_response_stream_try_write(&res, "z", 1));
    ASSERT_EQ(-1, kl_http_response_end_stream(&res));
    ASSERT_EQ(0, f.ends);
    kl_http_response_free(&res);
}

/* A refused begin leaves the response un-begun; HEAD takes everything, emits nothing, and its end
 * is the head's (the sink is not asked to end a body it never had). */
UTEST(response, sink_refused_begin_and_head) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    FakeSink f;
    KlHttpResponseWriteFn w; void *wc;

    sink_res(&res, &a, &f);
    f.fail_begin = 1;
    ASSERT_EQ(-1, kl_http_response_begin_stream(&res, 200, &w, &wc));
    ASSERT_EQ(0, res.headers_sent);
    ASSERT_EQ(-1, kl_http_response_stream_on_close(&res, on_sink_close, NULL));  /* no stream */
    kl_http_response_free(&res);

    sink_res(&res, &a, &f);
    res.head_request = 1;
    ASSERT_EQ(0, kl_http_response_begin_stream(&res, 200, &w, &wc));
    ASSERT_EQ(KL_HTTP_STREAM_ACCEPTED, kl_http_response_stream_try_write(&res, "body", 4));
    ASSERT_EQ(0, w(wc, "body", 4));
    ASSERT_EQ((size_t)0, f.len);
    ASSERT_EQ(0, kl_http_response_end_stream(&res));
    ASSERT_EQ(0, f.ends);
    kl_http_response_free(&res);
}

/* The close notification: only on a begun sink stream (an HTTP/1.1 producer has its op's on_cancel),
 * fired once by the transport, and no writable edge after it. */
UTEST(response, stream_on_close_is_for_sink_streams_and_fires_once) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    ASSERT_EQ(-1, kl_http_response_stream_on_close(NULL, on_sink_close, NULL));

    kl_http_response_init(&res, &a);                /* an HTTP/1.1 response */
    ASSERT_EQ(-1, kl_http_response_stream_on_close(&res, on_sink_close, NULL));
    kl_http_response_free(&res);

    FakeSink f;
    sink_res(&res, &a, &f);
    ASSERT_EQ(-1, kl_http_response_stream_on_close(&res, on_sink_close, NULL));  /* not begun */
    KlHttpResponseWriteFn w; void *wc;
    ASSERT_EQ(0, kl_http_response_begin_stream(&res, 200, &w, &wc));
    ASSERT_EQ(0, kl_http_response_stream_on_close(&res, on_sink_close, NULL));
    ASSERT_EQ(0, kl_http_response_stream_on_writable(&res, on_sink_edge, NULL));
    char fill[64];
    memset(fill, 'q', sizeof(fill));
    ASSERT_EQ(KL_HTTP_STREAM_ACCEPTED, kl_http_response_stream_try_write(&res, fill, 64));
    ASSERT_EQ(KL_HTTP_STREAM_WOULD_BLOCK, kl_http_response_stream_try_write(&res, "q", 1));
    g_close_calls = 0; g_sink_edges = 0;
    res.stream_ended = 1;                            /* sealed, as the transport does first */
    kl_internal_http_response_stream_closed(&res, 0);
    kl_internal_http_response_stream_closed(&res, 1);         /* a second report is not a second call */
    ASSERT_EQ(1, g_close_calls);
    ASSERT_EQ(0, g_close_completed);
    f.taken = 64;
    kl_internal_http_response_stream_progress(&res);
    ASSERT_EQ(0, g_sink_edges);                       /* no edge after the close */
    kl_http_response_free(&res);
}

/* A begun stream's body is the stream: the body setters refuse it and change nothing (they used to
 * turn an open HTTP/2 stream into a buffered response that could never end). */
UTEST(response, body_setters_refuse_a_begun_stream) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    FakeSink f;
    sink_res(&res, &a, &f);
    ASSERT_EQ(0, kl_http_response_error(&res, 404, "before"));          /* not begun: allowed */
    kl_http_response_free(&res);

    sink_res(&res, &a, &f);
    KlHttpResponseWriteFn w; void *wc;
    ASSERT_EQ(0, kl_http_response_begin_stream(&res, 200, &w, &wc));
    size_t hdr_len = res.hdr_len;
    ASSERT_EQ(-1, kl_http_response_error(&res, 404, "Not Found"));
    ASSERT_EQ(-1, kl_http_response_json(&res, 500, "{}", 2));
    ASSERT_EQ(-1, kl_http_response_body_copy(&res, "x", 1));
    kl_http_response_body_borrow(&res, "y", 1);
    kl_http_response_file(&res, 3, 10);
    ASSERT_EQ(KL_HTTP_BODY_STREAM, res.body_mode);
    ASSERT_EQ(200, res.status);
    ASSERT_EQ(hdr_len, res.hdr_len);                                    /* no header added */
    ASSERT_EQ(-1, res.file_fd);
    ASSERT_EQ(KL_HTTP_STREAM_ACCEPTED, kl_http_response_stream_try_write(&res, "ok", 2));
    ASSERT_EQ(0, kl_http_response_end_stream(&res));
    ASSERT_EQ(1, f.ends);
    kl_http_response_free(&res);
}

/* Abort: only a begun sink stream; it drops the buffer through the sink and terminates the stream
 * (writes ERROR, end -1, no edge, a second abort -1); the close notification is the transport's. */
UTEST(response, stream_abort_terminates_a_sink_stream_once) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    ASSERT_EQ(-1, kl_http_response_stream_abort(NULL));
    kl_http_response_init(&res, &a);                /* an HTTP/1.1 response */
    ASSERT_EQ(-1, kl_http_response_stream_abort(&res));
    kl_http_response_free(&res);

    FakeSink f;
    sink_res(&res, &a, &f);
    ASSERT_EQ(-1, kl_http_response_stream_abort(&res));                 /* not begun */
    ASSERT_EQ(0, f.aborts);
    KlHttpResponseWriteFn w; void *wc;
    ASSERT_EQ(0, kl_http_response_begin_stream(&res, 200, &w, &wc));
    ASSERT_EQ(0, kl_http_response_stream_on_close(&res, on_sink_close, NULL));
    ASSERT_EQ(0, kl_http_response_stream_on_writable(&res, on_sink_edge, NULL));
    char fill[64];
    memset(fill, 'a', sizeof(fill));
    ASSERT_EQ(KL_HTTP_STREAM_ACCEPTED, kl_http_response_stream_try_write(&res, fill, 64));
    ASSERT_EQ(KL_HTTP_STREAM_WOULD_BLOCK, kl_http_response_stream_try_write(&res, "a", 1));
    g_close_calls = 0; g_sink_edges = 0;

    ASSERT_EQ(0, kl_http_response_stream_abort(&res));
    ASSERT_EQ(1, f.aborts);
    ASSERT_EQ((size_t)0, kl_http_response_stream_pending(&res));        /* buffer dropped */
    ASSERT_EQ(0, g_close_calls);                    /* never from inside the call */
    ASSERT_EQ(-1, kl_http_response_stream_abort(&res));
    ASSERT_EQ(1, f.aborts);
    ASSERT_EQ(KL_HTTP_STREAM_ERROR, kl_http_response_stream_try_write(&res, "a", 1));
    ASSERT_EQ(-1, w(wc, "a", 1));
    ASSERT_EQ(-1, kl_http_response_end_stream(&res));
    ASSERT_EQ(0, f.ends);
    kl_internal_http_response_stream_progress(&res);
    ASSERT_EQ(0, g_sink_edges);                     /* the armed edge was dropped */
    kl_internal_http_response_stream_closed(&res, 0);        /* the transport reports the reset */
    ASSERT_EQ(1, g_close_calls);
    ASSERT_EQ(0, g_close_completed);
    kl_http_response_free(&res);
}

/* ── kl_http_response_stream_fail ──────────────────────────────────────────────────────────────── */

/* Refusals change nothing: NULL, a response with no stream, a buffered body, an ended stream, and a
 * sink stream not begun. */
UTEST(stream_fail, refusals_change_nothing) {
    ASSERT_EQ(-1, kl_http_response_stream_fail(NULL));
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    ASSERT_EQ(0, kl_http_response_init(&res, &a));
    ASSERT_EQ(-1, kl_http_response_stream_fail(&res));                 /* no stream */
    ASSERT_EQ(KL_HTTP_BODY_NONE, res.body_mode);
    ASSERT_EQ(0, res.stream_error);
    ASSERT_EQ(0, kl_http_response_json(&res, 200, "{}", 2));
    ASSERT_EQ(-1, kl_http_response_stream_fail(&res));                 /* a buffered body */
    ASSERT_EQ(KL_HTTP_BODY_BUFFER, res.body_mode);
    ASSERT_EQ(0, res.stream_error);
    kl_http_response_free(&res);

    Gate t;                                                             /* a buffered body, sent */
    memset(&t, 0, sizeof t);
    t.provider = (KlSocketProvider){ .ops = &g_gate_ops, .context = &t.g };
    t.ev.loop.ops = &g_gate_ev;
    t.ev.sockets = &t.provider;
    t.alloc = kl_allocator_default();
    ASSERT_EQ(0, kl_http_response_init(&t.res, &t.alloc));
    t.res.conn_fd = 1;
    t.res.ctx = &t.ev;
    t.g.open = 1;
    ASSERT_EQ(0, kl_http_response_json(&t.res, 200, "{}", 2));
    (void)kl_http_response_send(&t.res);
    ASSERT_EQ(1, t.res.headers_sent);
    ASSERT_EQ(-1, kl_http_response_stream_fail(&t.res));
    ASSERT_EQ(0, t.res.stream_error);
    ASSERT_EQ(KL_HTTP_BODY_BUFFER, t.res.body_mode);
    kl_http_response_free(&t.res);

    ASSERT_EQ(0, gate_begin(&t, 4096));                                 /* an ended stream */
    t.g.open = 1;
    ASSERT_EQ(KL_HTTP_STREAM_ACCEPTED, kl_http_response_stream_try_write(&t.res, "abc", 3));
    ASSERT_EQ(0, kl_http_response_end_stream(&t.res));
    ASSERT_EQ(-1, kl_http_response_stream_fail(&t.res));
    ASSERT_EQ(1, t.res.stream_ended);
    ASSERT_EQ(0, t.res.stream_error);
    ASSERT_EQ(0, memcmp(t.g.wire, "3\r\nabc\r\n0\r\n\r\n", t.g.wire_len));   /* terminator kept */
    kl_http_response_free(&t.res);

    FakeSink f;                                       /* a sink response, no stream: the body check */
    sink_res(&res, &a, &f);
    ASSERT_EQ(-1, kl_http_response_stream_fail(&res));
    ASSERT_EQ(0, f.fails);
    kl_http_response_free(&res);

    sink_res(&res, &a, &f);                           /* a sink stream whose begin was refused */
    f.fail_begin = 1;
    KlHttpResponseWriteFn w; void *wc;
    ASSERT_EQ(-1, kl_http_response_begin_stream(&res, 200, &w, &wc));
    ASSERT_EQ(KL_HTTP_BODY_STREAM, res.body_mode);
    ASSERT_EQ(0, res.headers_sent);
    ASSERT_EQ(-1, kl_http_response_stream_fail(&res));
    ASSERT_EQ(0, f.fails);
    ASSERT_EQ(0, res.stream_error);
    kl_http_response_free(&res);
}

/* HTTP/1.1: a begun stream with a write waiting on the edge. The call fails it as Keel's own failures
 * do: no callback from inside it, the edge disarmed (and never fired after), later writes ERROR, the
 * end refused - and it is idempotent. Nothing reaches the wire after it, terminator included. */
UTEST(stream_fail, http11_fails_once_without_a_callback) {
    Gate t;
    ASSERT_EQ(0, gate_begin(&t, 64));
    char fill[64];
    memset(fill, 'f', sizeof fill);
    KlHttpStreamStatus st;
    do st = kl_http_response_stream_try_write(&t.res, fill, 32);
    while (st == KL_HTTP_STREAM_ACCEPTED);
    ASSERT_EQ(KL_HTTP_STREAM_WOULD_BLOCK, st);
    ASSERT_EQ(1, t.res.stream_writable_armed);
    size_t before = t.g.wire_len;

    ASSERT_EQ(0, kl_http_response_stream_fail(&t.res));
    ASSERT_EQ(0, t.fired);                                              /* nothing ran inside it */
    ASSERT_EQ(0, t.res.stream_writable_armed);                          /* the edge is disarmed */
    ASSERT_EQ(1, t.res.stream_error);
    ASSERT_EQ(0, kl_http_response_stream_fail(&t.res));                 /* idempotent */
    ASSERT_EQ(KL_HTTP_STREAM_ERROR, kl_http_response_stream_try_write(&t.res, "x", 1));
    ASSERT_EQ(-1, kl_http_response_end_stream(&t.res));                 /* it can never complete */
    gate_progress(&t);                                                  /* room again */
    ASSERT_EQ(0, t.fired);                                              /* no edge after it */
    ASSERT_TRUE(t.g.wire_len >= before);                                /* accepted bytes may flow */
    ASSERT_TRUE(t.g.wire_len < 5 ||
                memcmp(t.g.wire + t.g.wire_len - 5, "0\r\n\r\n", 5) != 0);   /* no terminator */
    ASSERT_EQ(0, kl_http_response_stream_fail(&t.res));
    kl_http_response_free(&t.res);
}

/* A head that could not be written is not a stream to fail: a begin refused by a real allocation
 * failure (the Transfer-Encoding header) leaves a stream body with no head out, and the call refuses
 * it and changes nothing - the response can still be answered as an error response. */
static int g_fail_realloc;
static void *fa_malloc(void *c, size_t n) { (void)c; return malloc(n); }
static void *fa_realloc(void *c, void *p, size_t o, size_t n) {
    (void)c; (void)o;
    return g_fail_realloc ? NULL : realloc(p, n);
}
static void fa_free(void *c, void *p, size_t n) { (void)c; (void)n; free(p); }
UTEST(stream_fail, a_head_refused_by_an_allocation_failure_is_not_failed) {
    Gate t;
    memset(&t, 0, sizeof t);
    t.provider = (KlSocketProvider){ .ops = &g_gate_ops, .context = &t.g };
    t.ev.loop.ops = &g_gate_ev;
    t.ev.sockets = &t.provider;
    t.alloc = (KlAllocator){ .malloc = fa_malloc, .realloc = fa_realloc, .free = fa_free };
    ASSERT_EQ(0, kl_http_response_init(&t.res, &t.alloc));
    t.res.conn_fd = 1;
    t.res.ctx = &t.ev;
    t.g.open = 1;
    /* Fill the header buffer exactly: the next header needs it to grow. */
    size_t room = t.res.hdr_cap - t.res.hdr_len - (sizeof "X-Pad: \r\n" - 1);
    char *pad = malloc(room + 1);
    ASSERT_TRUE(pad != NULL);
    memset(pad, 'p', room);
    pad[room] = '\0';
    ASSERT_EQ(0, kl_http_response_header(&t.res, "X-Pad", pad));
    free(pad);
    ASSERT_EQ(t.res.hdr_cap, t.res.hdr_len);
    g_fail_realloc = 1;
    KlHttpResponseWriteFn w; void *wc;
    ASSERT_EQ(-1, kl_http_response_begin_stream(&t.res, 200, &w, &wc));
    g_fail_realloc = 0;
    ASSERT_EQ(KL_HTTP_BODY_STREAM, t.res.body_mode);                    /* the state Keel leaves */
    ASSERT_EQ(0, t.res.headers_sent);
    ASSERT_EQ((size_t)0, t.g.wire_len);

    ASSERT_EQ(-1, kl_http_response_stream_fail(&t.res));
    ASSERT_EQ(0, t.res.stream_error);                                   /* unchanged */
    ASSERT_EQ(KL_HTTP_BODY_STREAM, t.res.body_mode);
    ASSERT_EQ(0, t.res.headers_sent);
    kl_http_response_free(&t.res);
}

/* A response with no wire (an HTTP/1.1 target missing): its begin fails after it became a stream;
 * the call refuses that too. */
UTEST(stream_fail, a_begin_without_a_wire_is_not_failed) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    ASSERT_EQ(0, kl_http_response_init(&res, &a));
    res.conn_fd = KL_INVALID_SOCKET;
    KlHttpResponseWriteFn w; void *wc;
    ASSERT_EQ(-1, kl_http_response_begin_stream(&res, 200, &w, &wc));
    ASSERT_EQ(KL_HTTP_BODY_STREAM, res.body_mode);
    ASSERT_EQ(-1, kl_http_response_stream_fail(&res));
    ASSERT_EQ(0, res.stream_error);
    kl_http_response_free(&res);
}

/* A sink stream (HTTP/2's shape): the sink is told once, keeps what it buffered (a failure is not an
 * abort), no edge or close notification runs from inside the call, and a second call does not tell
 * the sink again. */
UTEST(stream_fail, a_sink_stream_is_failed_through_its_sink_once) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    FakeSink f;
    sink_res(&res, &a, &f);
    KlHttpResponseWriteFn w; void *wc;
    ASSERT_EQ(0, kl_http_response_begin_stream(&res, 200, &w, &wc));
    ASSERT_EQ(0, kl_http_response_stream_on_close(&res, on_sink_close, NULL));
    ASSERT_EQ(0, kl_http_response_stream_on_writable(&res, on_sink_edge, NULL));
    char fill[64];
    memset(fill, 'a', sizeof(fill));
    ASSERT_EQ(KL_HTTP_STREAM_ACCEPTED, kl_http_response_stream_try_write(&res, fill, 64));
    ASSERT_EQ(KL_HTTP_STREAM_WOULD_BLOCK, kl_http_response_stream_try_write(&res, "a", 1));
    g_close_calls = 0; g_sink_edges = 0;

    ASSERT_EQ(0, kl_http_response_stream_fail(&res));
    ASSERT_EQ(1, f.fails);
    ASSERT_EQ(0, f.aborts);
    ASSERT_EQ((size_t)64, kl_http_response_stream_pending(&res));       /* not dropped */
    ASSERT_EQ(0, g_close_calls);
    ASSERT_EQ(0, g_sink_edges);
    ASSERT_EQ(0, kl_http_response_stream_fail(&res));
    ASSERT_EQ(1, f.fails);                                              /* told once */
    ASSERT_EQ(KL_HTTP_STREAM_ERROR, kl_http_response_stream_try_write(&res, "a", 1));
    ASSERT_EQ(-1, w(wc, "a", 1));
    ASSERT_EQ(-1, kl_http_response_end_stream(&res));
    ASSERT_EQ(0, f.ends);
    f.taken = 64;
    kl_internal_http_response_stream_progress(&res);
    ASSERT_EQ(0, g_sink_edges);
    kl_internal_http_response_stream_closed(&res, 0);                            /* the transport's reset */
    ASSERT_EQ(1, g_close_calls);
    ASSERT_EQ(0, g_close_completed);
    kl_http_response_free(&res);
}

/* A refusal changes nothing at all: the whole response is byte-identical after it, for every state
 * the stream writes do not treat as a begun, live stream (they answer CLOSED there) and for a HEAD
 * stream (no body to fail). */
static int fail_refused_unchanged(KlHttpResponse *res) {
    KlHttpResponse before;
    memcpy(&before, res, sizeof before);
    int rc = kl_http_response_stream_fail(res);
    return rc == -1 && memcmp(&before, res, sizeof before) == 0;
}
UTEST(stream_fail, every_refusal_leaves_the_response_byte_identical) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    ASSERT_EQ(0, kl_http_response_init(&res, &a));
    ASSERT_TRUE(fail_refused_unchanged(&res));                          /* not a stream */
    ASSERT_EQ(0, kl_http_response_json(&res, 200, "{}", 2));
    ASSERT_TRUE(fail_refused_unchanged(&res));                          /* a buffered body */
    kl_http_response_free(&res);

    Gate t;
    ASSERT_EQ(0, gate_begin(&t, 4096));                                 /* a reset response */
    t.g.open = 1;
    ASSERT_EQ(KL_HTTP_STREAM_ACCEPTED, kl_http_response_stream_try_write(&t.res, "abc", 3));
    kl_http_response_reset(&t.res);
    ASSERT_EQ(KL_HTTP_STREAM_CLOSED, kl_http_response_stream_try_write(&t.res, "x", 1));
    ASSERT_TRUE(fail_refused_unchanged(&t.res));
    kl_http_response_free(&t.res);
    ASSERT_TRUE(fail_refused_unchanged(&t.res));                        /* released, storage valid */

    ASSERT_EQ(0, gate_begin(&t, 4096));                                 /* ended, terminator held */
    ASSERT_EQ(KL_HTTP_STREAM_ACCEPTED, kl_http_response_stream_try_write(&t.res, "abc", 3));
    ASSERT_EQ(0, kl_http_response_end_stream(&t.res));
    ASSERT_TRUE(kl_drain_buffered(&t.res.drain) > 0);
    ASSERT_TRUE(fail_refused_unchanged(&t.res));
    t.g.open = 1;
    (void)kl_drain_flush(&t.res.drain);
    ASSERT_EQ(0, memcmp(t.g.wire, "3\r\nabc\r\n0\r\n\r\n", t.g.wire_len));
    kl_http_response_free(&t.res);

    memset(&t, 0, sizeof t);                                            /* a HEAD stream */
    t.provider = (KlSocketProvider){ .ops = &g_gate_ops, .context = &t.g };
    t.ev.loop.ops = &g_gate_ev;
    t.ev.sockets = &t.provider;
    t.alloc = kl_allocator_default();
    ASSERT_EQ(0, kl_http_response_init(&t.res, &t.alloc));
    t.res.conn_fd = 1;
    t.res.ctx = &t.ev;
    t.res.head_request = 1;
    t.g.open = 1;
    KlHttpResponseWriteFn w; void *wc;
    ASSERT_EQ(0, kl_http_response_begin_stream(&t.res, 200, &w, &wc));
    ASSERT_EQ(1, t.res.headers_sent);
    ASSERT_TRUE(fail_refused_unchanged(&t.res));
    ASSERT_EQ(0, kl_http_response_end_stream(&t.res));
    kl_http_response_free(&t.res);

    FakeSink f;                                                         /* sink: head not out */
    sink_res(&res, &a, &f);
    f.fail_begin = 1;
    ASSERT_EQ(-1, kl_http_response_begin_stream(&res, 200, &w, &wc));
    ASSERT_TRUE(fail_refused_unchanged(&res));
    ASSERT_EQ(0, f.fails);
    kl_http_response_free(&res);

    sink_res(&res, &a, &f);                                             /* sink: closed by peer */
    ASSERT_EQ(0, kl_http_response_begin_stream(&res, 200, &w, &wc));
    res.stream_ended = 1;                                               /* as h2_stream_closed seals */
    kl_internal_http_response_stream_closed(&res, 0);
    ASSERT_TRUE(fail_refused_unchanged(&res));
    ASSERT_EQ(0, f.fails);
    kl_http_response_free(&res);

    /* sink: sealed with its edge still armed, its close not yet notified. A connection going away
     * seals every stream before it notifies any (h2_streams_release_all), so another stream's close
     * notification can reach this one in that state: refused, the armed edge left as it is. */
    sink_res(&res, &a, &f);
    ASSERT_EQ(0, kl_http_response_begin_stream(&res, 200, &w, &wc));
    ASSERT_EQ(0, kl_http_response_stream_on_writable(&res, on_sink_edge, NULL));
    char sfill[64];
    memset(sfill, 's', sizeof sfill);
    ASSERT_EQ(KL_HTTP_STREAM_ACCEPTED, kl_http_response_stream_try_write(&res, sfill, 64));
    ASSERT_EQ(KL_HTTP_STREAM_WOULD_BLOCK, kl_http_response_stream_try_write(&res, "s", 1));
    ASSERT_EQ(1, res.stream_writable_armed);
    res.stream_ended = 1;                                               /* sealed, not yet closed */
    ASSERT_TRUE(fail_refused_unchanged(&res));
    ASSERT_EQ(1, res.stream_writable_armed);
    ASSERT_EQ(0, f.fails);
    kl_internal_http_response_stream_closed(&res, 0);
    kl_http_response_free(&res);

    sink_res(&res, &a, &f);                                             /* sink: a buffered body */
    ASSERT_EQ(0, kl_http_response_json(&res, 200, "{}", 2));
    ASSERT_TRUE(fail_refused_unchanged(&res));
    ASSERT_EQ(0, f.fails);
    kl_http_response_free(&res);
}

/* Idempotent: once failed (by the call, by Keel's own failure, or by an abort) the call answers 0 and
 * the response is byte-identical after it; the sink is not told again. */
UTEST(stream_fail, an_already_failed_stream_answers_0_unchanged) {
    Gate t;
    ASSERT_EQ(0, gate_begin(&t, 4096));
    t.g.open = 1;
    ASSERT_EQ(KL_HTTP_STREAM_ERROR, kl_http_response_stream_try_writev(&t.res, NULL, 1));   /* Keel's */
    ASSERT_EQ(1, t.res.stream_error);
    KlHttpResponse before;
    memcpy(&before, &t.res, sizeof before);
    ASSERT_EQ(0, kl_http_response_stream_fail(&t.res));
    ASSERT_EQ(0, memcmp(&before, &t.res, sizeof before));
    kl_http_response_free(&t.res);

    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    FakeSink f;
    sink_res(&res, &a, &f);
    KlHttpResponseWriteFn w; void *wc;
    ASSERT_EQ(0, kl_http_response_begin_stream(&res, 200, &w, &wc));
    ASSERT_EQ(0, kl_http_response_stream_abort(&res));
    memcpy(&before, &res, sizeof before);
    ASSERT_EQ(0, kl_http_response_stream_fail(&res));
    ASSERT_EQ(0, memcmp(&before, &res, sizeof before));
    ASSERT_EQ(0, f.fails);
    kl_http_response_free(&res);
}

/* ── kl_internal_http_response_stream_error: every failure the response layer records ───────────────────── */

enum { RE_NULL_BASE, RE_IOVCNT_OVER, RE_IOVCNT_NEG, RE_NULL_IOV, RE_LEGACY_NULL_IOV,
       RE_LEGACY_CAP, RE_LEGACY_NULL_DATA, RE_LEGACY_V_NULL_BASE, RE_LEGACY_IOVCNT_NEG,
       RE_LEGACY_IOVCNT_OVER, RE_SINK_WRITE, RE_SINK_END, RE_N };

static int re_trigger(int site, KlHttpResponse *res) {
    KlIoVec iov[KL_HTTP_STREAM_IOV_MAX + 1];
    for (int i = 0; i <= KL_HTTP_STREAM_IOV_MAX; i++) iov[i] = (KlIoVec){ .base = "x", .len = 1 };
    static char big[128];
    switch (site) {
    case RE_NULL_BASE:   return kl_http_response_stream_try_write(res, NULL, 3) == KL_HTTP_STREAM_ERROR;
    case RE_IOVCNT_OVER: return kl_http_response_stream_try_writev(res, iov, KL_HTTP_STREAM_IOV_MAX + 1)
                                == KL_HTTP_STREAM_ERROR;
    case RE_IOVCNT_NEG:  return kl_http_response_stream_try_writev(res, iov, -1) == KL_HTTP_STREAM_ERROR;
    case RE_NULL_IOV:    return kl_http_response_stream_try_writev(res, NULL, 1) == KL_HTTP_STREAM_ERROR;
    case RE_LEGACY_NULL_IOV: return kl_internal_http_response_stream_writev(res, NULL, 1) == -1;
    case RE_LEGACY_CAP:  return kl_internal_http_response_stream_write(res, big, sizeof big) == -1;
    case RE_LEGACY_NULL_DATA:   return kl_internal_http_response_stream_write(res, NULL, 3) == -1;
    case RE_LEGACY_V_NULL_BASE: iov[1] = (KlIoVec){ .base = NULL, .len = 3 };
                                return kl_internal_http_response_stream_writev(res, iov, 2) == -1;
    case RE_LEGACY_IOVCNT_NEG:  return kl_internal_http_response_stream_writev(res, iov, -1) == -1;
    case RE_LEGACY_IOVCNT_OVER: return kl_internal_http_response_stream_writev(res, iov,
                                                                      KL_HTTP_STREAM_IOV_MAX + 1) == -1;
    case RE_SINK_WRITE:  ((FakeSink *)res->stream_sink_ctx)->fail_write = 1;   /* sink responses only */
                         return kl_http_response_stream_try_write(res, "c", 1) == KL_HTTP_STREAM_ERROR;
    default:             ((FakeSink *)res->stream_sink_ctx)->fail_end = 1;
                         return kl_http_response_end_stream(res) == -1;
    }
}

/* A sink stream (HTTP/2's shape): each failure the response layer records tells the sink, once,
 * keeps what it buffered and runs nothing; a second failure, and kl_http_response_stream_fail after
 * it, tell it nothing more. */
UTEST(stream_error, each_recorded_failure_tells_a_sink_once) {
    for (int site = 0; site < RE_N; site++) {
        KlAllocator a = kl_allocator_default();
        KlHttpResponse res;
        FakeSink f;
        sink_res(&res, &a, &f);
        KlHttpResponseWriteFn w; void *wc;
        ASSERT_EQ(0, kl_http_response_begin_stream(&res, 200, &w, &wc));
        ASSERT_EQ(0, kl_http_response_stream_on_close(&res, on_sink_close, NULL));
        ASSERT_EQ(KL_HTTP_STREAM_ACCEPTED, kl_http_response_stream_try_write(&res, "ab", 2));
        g_close_calls = 0;
        ASSERT_TRUE(re_trigger(site, &res));
        ASSERT_EQ(1, res.stream_error);
        ASSERT_EQ(1, f.fails);
        ASSERT_EQ(0, f.aborts);
        ASSERT_EQ((size_t)2, kl_http_response_stream_pending(&res));    /* not dropped */
        ASSERT_EQ(0, g_close_calls);
        ASSERT_TRUE(re_trigger(RE_NULL_BASE, &res));
        ASSERT_EQ(0, kl_http_response_stream_fail(&res));
        ASSERT_EQ(1, f.fails);                                          /* told once */
        ASSERT_EQ(-1, kl_http_response_end_stream(&res));
        ASSERT_EQ(site == RE_SINK_END ? 1 : 0, f.ends);                 /* the refused end only */
        kl_internal_http_response_stream_closed(&res, 0);
        ASSERT_EQ(1, g_close_calls);
        kl_http_response_free(&res);
    }
}

/* A compressed stream whose output the sink refuses: the response's write fails (the sink told
 * once) and then the compressed stream's own bounded failure records it again; the sink is not
 * told a second time. */
static int stage_codec_feed(KlCompress *self, const char *data, size_t len, int flush,
                            int (*emit)(void *ctx, const char *data, size_t len), void *ectx) {
    (void)self; (void)flush;
    return len ? emit(ectx, data, len) : 0;
}
static int stage_codec_compress(KlCompress *self, const char *in, size_t n, char **out, size_t *ol,
                                KlAllocator *a) {
    (void)self; (void)in; (void)n; (void)out; (void)ol; (void)a;
    return -1;
}
static const char *stage_codec_enc(KlCompress *self) { (void)self; return "x-test"; }
static void stage_codec_destroy(KlCompress *self) { (void)self; }
static size_t stage_codec_bound(KlCompress *self, size_t len, int final) {
    (void)self; (void)final;
    return len + 8;
}
static KlCompress g_stage_codec = { stage_codec_compress, stage_codec_feed, stage_codec_enc, NULL,
                                    stage_codec_destroy, stage_codec_bound };
static KlCompress *stage_codec_factory(KlCompressCtx *ctx, KlAllocator *a) {
    (void)ctx; (void)a;
    return &g_stage_codec;
}
UTEST(stream_error, a_compressed_write_the_sink_refuses_tells_it_once) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    FakeSink f;
    sink_res(&res, &a, &f);
    KlCompressConfig cc = { .factory = stage_codec_factory };
    KlHttpCompressStream cs;
    ASSERT_EQ(0, kl_http_compress_stream_begin(&res, &cc, 200, &cs));
    ASSERT_EQ(KL_HTTP_STREAM_ACCEPTED, kl_http_compress_stream_try_write(&cs, "ab", 2));
    f.fail_write = 1;
    ASSERT_EQ(KL_HTTP_STREAM_ERROR, kl_http_compress_stream_try_write(&cs, "cd", 2));
    ASSERT_EQ(1, res.stream_error);
    ASSERT_EQ(1, f.fails);                                              /* once, not twice */
    kl_http_compress_stream_release(&cs);
    kl_http_response_free(&res);
}

/* ── The legacy compressed writer: a codec failure fails the response's stream too ─────────────────
 * kl_http_compress_stream_write and kl_http_compress_stream_end whose codec fails, and a write
 * refused as invalid (NULL data with a length, through the bounded or the legacy writer), leave the
 * compressed stream unable to finish: the response's stream fails with it
 * (kl_internal_http_response_stream_error), so it can never be ended cleanly around a truncated codec member
 * or a body missing what the producer meant to write. On a sink (HTTP/2) the sink is told once and nothing runs
 * from inside the call; on HTTP/1.x nothing is written and the driven send refuses to finish it. */
static int g_lc_fail;                                /* 1: every feed fails */
static int lc_feed(KlCompress *self, const char *data, size_t len, int flush,
                   int (*emit)(void *ctx, const char *data, size_t len), void *ectx) {
    (void)self; (void)flush;
    if (g_lc_fail) return -1;
    return len ? emit(ectx, data, len) : 0;
}
static KlCompress g_lc_codec = { stage_codec_compress, lc_feed, stage_codec_enc, NULL,
                                 stage_codec_destroy, stage_codec_bound };
static KlCompress *lc_factory(KlCompressCtx *ctx, KlAllocator *a) {
    (void)ctx; (void)a;
    return &g_lc_codec;
}

/* The same codec without flush_bound: a bounded call on it is refused (never fed). */
static KlCompress g_lc_unbounded = { stage_codec_compress, lc_feed, stage_codec_enc, NULL,
                                     stage_codec_destroy, NULL };

enum { LC_WRITE, LC_END, LC_NULL_TRY, LC_UNB_TRY_WRITE, LC_UNB_TRY_END, LC_NULL_WRITE, LC_N };
static int lc_trigger(int site, KlHttpCompressStream *cs) {
    switch (site) {
    case LC_WRITE: g_lc_fail = 1; return kl_http_compress_stream_write(cs, "cd", 2) == -1;
    case LC_END:   g_lc_fail = 1; return kl_http_compress_stream_end(cs) == -1;
    case LC_NULL_TRY: return kl_http_compress_stream_try_write(cs, NULL, 3) == KL_HTTP_STREAM_ERROR;
    case LC_NULL_WRITE: return kl_http_compress_stream_write(cs, NULL, 3) == -1;   /* never fed */
    case LC_UNB_TRY_WRITE: cs->comp = &g_lc_unbounded;
                   return kl_http_compress_stream_try_write(cs, "cd", 2) == KL_HTTP_STREAM_ERROR;
    case LC_UNB_TRY_END: cs->comp = &g_lc_unbounded;
                   return kl_http_compress_stream_try_end(cs) == KL_HTTP_STREAM_ERROR;
    default:       return 0;
    }
}
static int lc_released_by(int site) { return site == LC_END || site == LC_UNB_TRY_END; }

UTEST(stream_error, a_legacy_compressed_failure_tells_a_sink_once) {
    for (int site = 0; site < LC_N; site++) {
        KlAllocator a = kl_allocator_default();
        KlHttpResponse res;
        FakeSink f;
        sink_res(&res, &a, &f);
        KlCompressConfig cc = { .factory = lc_factory };
        KlHttpCompressStream cs;
        g_lc_fail = 0;
        ASSERT_EQ(0, kl_http_compress_stream_begin(&res, &cc, 200, &cs));
        ASSERT_EQ(0, kl_http_response_stream_on_close(&res, on_sink_close, NULL));
        ASSERT_EQ(0, kl_http_compress_stream_write(&cs, "ab", 2));
        g_close_calls = 0;
        ASSERT_TRUE(lc_trigger(site, &cs));
        ASSERT_EQ(1, cs.error);
        ASSERT_EQ(1, res.stream_error);
        ASSERT_EQ(1, f.fails);
        ASSERT_EQ(0, f.aborts);
        ASSERT_EQ((size_t)2, kl_http_response_stream_pending(&res));    /* not dropped */
        ASSERT_EQ(0, g_close_calls);                                    /* nothing ran inside */
        /* Everything later is refused and tells the sink nothing more. */
        ASSERT_EQ(-1, kl_http_compress_stream_write(&cs, "ef", 2));
        ASSERT_EQ(lc_released_by(site) ? KL_HTTP_STREAM_CLOSED : KL_HTTP_STREAM_ERROR,
                  kl_http_compress_stream_try_write(&cs, NULL, 3));   /* an end released it */
        ASSERT_EQ(-1, kl_http_compress_stream_end(&cs));
        ASSERT_EQ(0, kl_http_response_stream_fail(&res));
        ASSERT_EQ(-1, kl_http_response_end_stream(&res));
        ASSERT_EQ(1, f.fails);                                          /* told once */
        ASSERT_EQ(0, f.ends);
        kl_http_compress_stream_release(&cs);
        kl_internal_http_response_stream_closed(&res, 0);
        ASSERT_EQ(1, g_close_calls);
        kl_http_response_free(&res);
    }
    g_lc_fail = 0;
}

/* HTTP/1.x: the failure writes nothing (no terminating chunk, now or later), the end is refused, and
 * the driven send (the connection's, after the handover) answers -1 so the connection closes rather
 * than wait for an end that can never come. */
UTEST(stream_error, a_legacy_compressed_failure_fails_an_http11_stream) {
    for (int site = 0; site < LC_N; site++) {
        Gate t;
        memset(&t, 0, sizeof t);
        t.provider = (KlSocketProvider){ .ops = &g_gate_ops, .context = &t.g };
        t.ev.loop.ops = &g_gate_ev;
        t.ev.sockets = &t.provider;
        t.alloc = kl_allocator_default();
        ASSERT_EQ(0, kl_http_response_init(&t.res, &t.alloc));
        t.res.conn_fd = 1;
        t.res.ctx = &t.ev;
        t.res.stream_capacity = 4096;
        t.g.open = 1;
        KlCompressConfig cc = { .factory = lc_factory };
        KlHttpCompressStream cs;
        g_lc_fail = 0;
        ASSERT_EQ(0, kl_http_compress_stream_begin(&t.res, &cc, 200, &cs));
        ASSERT_EQ(0, kl_http_compress_stream_write(&cs, "ab", 2));
        size_t wire = t.g.wire_len;
        size_t held = kl_http_response_stream_pending(&t.res);
        ASSERT_TRUE(lc_trigger(site, &cs));
        ASSERT_EQ(1, cs.error);
        ASSERT_EQ(1, t.res.stream_error);
        ASSERT_EQ(0, t.res.stream_ended);
        ASSERT_EQ(wire, t.g.wire_len);                                  /* nothing written */
        ASSERT_EQ(held, kl_http_response_stream_pending(&t.res));
        ASSERT_EQ(-1, kl_http_response_end_stream(&t.res));              /* never terminated */
        ASSERT_EQ(-1, kl_http_compress_stream_end(&cs));
        ASSERT_EQ(held, kl_http_response_stream_pending(&t.res));
        ASSERT_EQ(-1, kl_internal_http_response_send_driven(&t.res));             /* the driver closes */
        ASSERT_EQ(wire, t.g.wire_len);                                  /* still no terminator */
        kl_http_compress_stream_release(&cs);
        kl_http_response_free(&t.res);
    }
    g_lc_fail = 0;
}

/* A legacy finish on a compressed stream marked failed while its response's stream is still open
 * cannot finish it either: the open stream fails then, once, rather than stay open with nothing
 * left to end it. Every failure Keel records on a compressed stream now fails an open response
 * itself, so the state is set directly here (white-box): this is the finish's own safeguard. */
UTEST(stream_error, a_legacy_end_after_an_earlier_failure_fails_the_stream) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    FakeSink f;
    sink_res(&res, &a, &f);
    g_lc_fail = 0;
    KlHttpCompressStream cs;
    KlCompressConfig cc = { .factory = lc_factory };
    ASSERT_EQ(0, kl_http_compress_stream_begin(&res, &cc, 200, &cs));
    ASSERT_EQ(0, kl_http_compress_stream_write(&cs, "ab", 2));
    cs.error = 1;                                        /* failed, the response not (yet) */
    ASSERT_EQ(0, res.stream_error);
    ASSERT_EQ(-1, kl_http_compress_stream_end(&cs));
    ASSERT_EQ(1, res.stream_error);
    ASSERT_EQ(1, f.fails);
    ASSERT_EQ(0, f.ends);
    ASSERT_EQ(-1, kl_http_response_end_stream(&res));
    kl_http_response_free(&res);
}

/* The legacy writer's refusals on a stream that is over (ended directly, or reset for the next
 * request) are not failures of the response: they leave it as it is (the ended body intact, a reset
 * response free for its next use). */
UTEST(stream_error, a_legacy_compressed_refusal_on_an_ended_stream_fails_nothing) {
    for (int reset = 0; reset <= 1; reset++) {
        KlAllocator a = kl_allocator_default();
        KlHttpResponse res;
        FakeSink f;
        sink_res(&res, &a, &f);
        KlCompressConfig cc = { .factory = lc_factory };
        KlHttpCompressStream cs;
        g_lc_fail = 0;
        ASSERT_EQ(0, kl_http_compress_stream_begin(&res, &cc, 200, &cs));
        ASSERT_EQ(0, kl_http_compress_stream_write(&cs, "ab", 2));
        if (reset) {
            kl_http_response_reset(&res);
            res.stream_sink = &fake_sink;             /* as a kept connection's next response */
            res.stream_sink_ctx = &f;
        } else {
            ASSERT_EQ(0, kl_http_response_end_stream(&res));
        }
        g_lc_fail = 1;                                /* would fail, if it were fed */
        cs.comp = &g_lc_unbounded;                    /* and no bounded call can use it */
        ASSERT_EQ(KL_HTTP_STREAM_ERROR, kl_http_compress_stream_try_write(&cs, "cd", 2));
        ASSERT_EQ(0, res.stream_error);
        cs.error = 0;
        ASSERT_EQ(KL_HTTP_STREAM_ERROR, kl_http_compress_stream_try_end(&cs));   /* released */
        ASSERT_EQ(0, res.stream_error);
        cs.comp = &g_lc_codec;                        /* the legacy calls on the same response */
        cs.res = &res;
        cs.error = 0;
        ASSERT_EQ(-1, kl_http_compress_stream_write(&cs, NULL, 3));   /* invalid: refused only */
        ASSERT_EQ(0, res.stream_error);
        cs.error = 0;
        ASSERT_EQ(-1, kl_http_compress_stream_write(&cs, "cd", 2));
        ASSERT_EQ(KL_HTTP_STREAM_ERROR, kl_http_compress_stream_try_write(&cs, NULL, 3));
        ASSERT_EQ(-1, kl_http_compress_stream_end(&cs));
        ASSERT_EQ(0, res.stream_error);
        ASSERT_EQ(0, f.fails);
        ASSERT_EQ(reset ? 0 : 1, f.ends);
        if (!reset) ASSERT_EQ(0, kl_http_response_end_stream(&res));   /* still ended, intact */
        kl_http_compress_stream_release(&cs);
        kl_http_response_free(&res);
    }
    g_lc_fail = 0;
}

/* A sink stream that cannot be failed any more is not told: a HEAD stream (its head is the whole
 * response) and an aborted one (the abort already reset it). The write still answers ERROR. */
UTEST(stream_error, a_sink_stream_that_cannot_fail_is_not_told) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    FakeSink f;
    KlHttpResponseWriteFn w; void *wc;
    sink_res(&res, &a, &f);
    res.head_request = 1;
    ASSERT_EQ(0, kl_http_response_begin_stream(&res, 200, &w, &wc));
    ASSERT_TRUE(re_trigger(RE_NULL_BASE, &res));
    ASSERT_EQ(0, f.fails);
    kl_http_response_free(&res);

    sink_res(&res, &a, &f);
    ASSERT_EQ(0, kl_http_response_begin_stream(&res, 200, &w, &wc));
    ASSERT_EQ(0, kl_http_response_stream_abort(&res));
    ASSERT_EQ(KL_HTTP_STREAM_ERROR, kl_http_response_stream_try_write(&res, NULL, 3));
    ASSERT_EQ(0, f.fails);
    kl_http_response_free(&res);
}

/* HTTP/1.x (no sink): a recorded failure changes the stream_error flag and nothing else in the
 * response, exactly as before the helper; nothing reaches the wire. */
UTEST(stream_error, http11_records_the_flag_alone) {
    for (int site = 0; site < RE_N; site++) {
        if (site >= RE_LEGACY_CAP) continue;          /* a drain past its cap: covered elsewhere;
                                                         the sink refusals need a sink */
        Gate t;
        ASSERT_EQ(0, gate_begin(&t, 4096));
        ASSERT_EQ(KL_HTTP_STREAM_ACCEPTED, kl_http_response_stream_try_write(&t.res, "ab", 2));
        size_t wire = t.g.wire_len;
        KlHttpResponse before;
        memcpy(&before, &t.res, sizeof before);
        ASSERT_TRUE(re_trigger(site, &t.res));
        before.stream_error = 1;
        ASSERT_EQ(0, memcmp(&before, &t.res, sizeof before));
        ASSERT_EQ(wire, t.g.wire_len);
        ASSERT_EQ(0, t.fired);
        kl_http_response_free(&t.res);
    }
}

/* The call acts on the response it is given and on nothing else: a second live stream (another
 * connection's response) is byte-identical after it and still writes and ends. */
UTEST(stream_fail, acts_only_on_its_own_response) {
    Gate a1, b1;
    ASSERT_EQ(0, gate_begin(&a1, 4096));
    ASSERT_EQ(0, gate_begin(&b1, 4096));
    a1.g.open = b1.g.open = 1;
    ASSERT_EQ(KL_HTTP_STREAM_ACCEPTED, kl_http_response_stream_try_write(&a1.res, "aa", 2));
    ASSERT_EQ(KL_HTTP_STREAM_ACCEPTED, kl_http_response_stream_try_write(&b1.res, "bb", 2));
    KlHttpResponse before;
    memcpy(&before, &b1.res, sizeof before);
    ASSERT_EQ(0, kl_http_response_stream_fail(&a1.res));
    ASSERT_EQ(0, memcmp(&before, &b1.res, sizeof before));
    ASSERT_EQ(KL_HTTP_STREAM_ERROR, kl_http_response_stream_try_write(&a1.res, "a", 1));
    ASSERT_EQ(KL_HTTP_STREAM_ACCEPTED, kl_http_response_stream_try_write(&b1.res, "b", 1));
    ASSERT_EQ(0, kl_http_response_end_stream(&b1.res));
    (void)kl_drain_flush(&b1.res.drain);
    ASSERT_EQ(0, memcmp(b1.g.wire + b1.g.wire_len - 5, "0\r\n\r\n", 5));
    kl_http_response_free(&a1.res);
    kl_http_response_free(&b1.res);

    KlAllocator a = kl_allocator_default();                             /* sinks: only its own told */
    KlHttpResponse r1, r2;
    FakeSink f1, f2;
    sink_res(&r1, &a, &f1);
    sink_res(&r2, &a, &f2);
    KlHttpResponseWriteFn w; void *wc;
    ASSERT_EQ(0, kl_http_response_begin_stream(&r1, 200, &w, &wc));
    ASSERT_EQ(0, kl_http_response_begin_stream(&r2, 200, &w, &wc));
    ASSERT_EQ(0, kl_http_response_stream_fail(&r1));
    ASSERT_EQ(1, f1.fails);
    ASSERT_EQ(0, f2.fails);
    ASSERT_EQ(0, r2.stream_error);
    kl_http_response_free(&r1);
    kl_http_response_free(&r2);
}

/* Nothing runs from inside the call: not the drain's on_drain (even with the drain emptied), not the
 * writable edge, not the close notification; and nothing reaches the wire from it. */
static int g_sf_drains;
static void sf_on_drain(void *ctx) { (void)ctx; g_sf_drains++; }
UTEST(stream_fail, no_callback_and_no_byte_from_inside_the_call) {
    Gate t;
    ASSERT_EQ(0, gate_begin(&t, 64));
    char fill[32];
    memset(fill, 'f', sizeof fill);
    KlHttpStreamStatus st;
    do st = kl_http_response_stream_try_write(&t.res, fill, sizeof fill);
    while (st == KL_HTTP_STREAM_ACCEPTED);
    ASSERT_EQ(KL_HTTP_STREAM_WOULD_BLOCK, st);
    g_sf_drains = 0;
    kl_drain_on_drain(&t.res.drain, sf_on_drain, NULL);
    t.g.open = 1;                                   /* the socket could take it all: still nothing */
    size_t wire = t.g.wire_len;
    size_t buffered = kl_drain_buffered(&t.res.drain);
    ASSERT_EQ(0, kl_http_response_stream_fail(&t.res));
    ASSERT_EQ(0, t.fired);
    ASSERT_EQ(0, g_sf_drains);
    ASSERT_EQ(wire, t.g.wire_len);                  /* it sends nothing */
    ASSERT_EQ(buffered, kl_drain_buffered(&t.res.drain));   /* and drops nothing */
    kl_http_response_free(&t.res);

    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    FakeSink f;
    sink_res(&res, &a, &f);
    KlHttpResponseWriteFn w; void *wc;
    ASSERT_EQ(0, kl_http_response_begin_stream(&res, 200, &w, &wc));
    ASSERT_EQ(0, kl_http_response_stream_on_close(&res, on_sink_close, NULL));
    g_close_calls = 0;
    ASSERT_EQ(0, kl_http_response_stream_fail(&res));
    ASSERT_EQ(0, g_close_calls);
    ASSERT_EQ(0, f.ends);
    ASSERT_EQ(0, f.aborts);
    kl_internal_http_response_stream_closed(&res, 0);
    ASSERT_EQ(1, g_close_calls);
    kl_http_response_free(&res);
}

/* A file body larger than the send paths can count (size_t: 4 GiB - 1 on a 32-bit build) is
 * refused at its head, before any byte goes out, rather than announced and sent truncated (2^32 + N
 * bytes as "Content-Length: N"). The bound is lowered here to exercise it on a 64-bit host; HEAD
 * keeps the file itself out of it, the head alone carries the length. */
UTEST(response, a_file_larger_than_the_send_paths_count_is_refused_at_its_head) {
    KlAllocator a = kl_allocator_default();
    uint64_t saved = kl_internal_http_response_file_max;
    ASSERT_EQ(saved, (uint64_t)SIZE_MAX);
    /* Every assertion that can return early runs before the bound is lowered or after it is
     * restored, so a failure here never leaves it lowered for the rest of the binary. */
    int over_pfd[2], fit_pfd[2];
    ASSERT_EQ(kl_test_socketpair(over_pfd), 0);
    if (kl_test_socketpair(fit_pfd) != 0) {
        kl_test_closesock(over_pfd[0]); kl_test_closesock(over_pfd[1]);
        ASSERT_TRUE(0);
    }
    kl_internal_http_response_file_max = 4096;

    int over_build, over_send, fit_build, fit_send;
    size_t over_n, fit_n;
    char over_buf[512], fit_buf[512];
    {
        KlHttpResponse res;
        kl_http_response_init(&res, &a);
        int *pfd = over_pfd;
        res.conn_fd = pfd[1];
        res.head_request = 1;
        kl_http_response_file(&res, -1, 4097);
        char cl_buf[48]; KlIoVec iov[7]; size_t total = 0;
        over_build = kl_internal_http_response_build_iovec(&res, iov, 7, cl_buf, sizeof cl_buf, &total);
        over_send = kl_http_response_send(&res);
        over_n = read_all_now(pfd[0], over_buf, sizeof over_buf);
        kl_test_closesock(pfd[0]); kl_test_closesock(pfd[1]);
        res.file_fd = -1;
        kl_http_response_free(&res);
    }
    {
        KlHttpResponse res;
        kl_http_response_init(&res, &a);
        int *pfd = fit_pfd;
        res.conn_fd = pfd[1];
        res.head_request = 1;
        kl_http_response_file(&res, -1, 4096);
        char cl_buf[48]; KlIoVec iov[7]; size_t total = 0;
        fit_build = kl_internal_http_response_build_iovec(&res, iov, 7, cl_buf, sizeof cl_buf, &total);
        fit_send = kl_http_response_send(&res);
        fit_n = read_all_now(pfd[0], fit_buf, sizeof fit_buf);
        kl_test_closesock(pfd[0]); kl_test_closesock(pfd[1]);
        res.file_fd = -1;
        kl_http_response_free(&res);
    }
    kl_internal_http_response_file_max = saved;

    ASSERT_EQ(-1, over_build);
    ASSERT_EQ(-1, over_send);
    ASSERT_EQ((size_t)0, over_n);                 /* not one byte of a head */
    ASSERT_GT(fit_build, 0);
    ASSERT_EQ(0, fit_send);
    ASSERT_GT(fit_n, (size_t)0);
    ASSERT_TRUE(strstr(fit_buf, "Content-Length: 4096\r\n") != NULL);
}

/* ── A handler's own Connection: close, as the head is assembled ───────────────────────────────
 * kl_internal_http_response_build_iovec on a kept-alive response whose handler set the Connection fields
 * below: the head carries them and, only when one lists the close option (a case-insensitive token
 * of the comma-separated list, RFC 9110 section 7.6.1), no Connection: keep-alive, and the
 * response notes that the connection ends (close_notice, which the connection layer acts on). */
typedef struct {
    char head[1024];
    int  keep_alive_lines;   /* "Connection: keep-alive" lines in the head */
    int  connection_lines;   /* every Connection line */
    int  close_notice;
    int  keep_alive;
} AcHead;

static void ac_build(int *utest_result, const char *const *values, int n, AcHead *out) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    ASSERT_EQ(kl_http_response_init(&res, &a), 0);
    res.keep_alive = 1;
    for (int i = 0; i < n; i++)
        ASSERT_EQ(kl_http_response_header(&res, "Connection", values[i]), 0);
    kl_http_response_json(&res, 200, "{}", 2);
    char cl_buf[48];
    KlIoVec iov[7];
    size_t total = 0;
    int cnt = kl_internal_http_response_build_iovec(&res, iov, 7, cl_buf, sizeof cl_buf, &total);
    ASSERT_GT(cnt, 0);
    memset(out, 0, sizeof *out);
    size_t off = 0;
    for (int i = 0; i < cnt; i++) {
        ASSERT_LT(off + iov[i].len, sizeof out->head);
        memcpy(out->head + off, iov[i].base, iov[i].len);
        off += iov[i].len;
    }
    ASSERT_EQ(off, total);
    for (const char *p = out->head; (p = strstr(p, "\r\nConnection:")) != NULL; p += 2) {
        out->connection_lines++;
        if (strncmp(p, "\r\nConnection: keep-alive\r\n", 26) == 0) out->keep_alive_lines++;
    }
    out->close_notice = res.close_notice;
    out->keep_alive = res.keep_alive;
    kl_http_response_free(&res);
}

static void ac_expect(int *utest_result, const char *const *values, int n, int closes) {
    AcHead h;
    memset(&h, 0, sizeof h);
    ac_build(utest_result, values, n, &h);
    if (*utest_result) return;   /* the build itself failed (reported there) */
    EXPECT_EQ(h.close_notice, closes);
    EXPECT_EQ(h.keep_alive, !closes);
    EXPECT_EQ(h.keep_alive_lines, closes ? 0 : 1);
    EXPECT_EQ(h.connection_lines, n + (closes ? 0 : 1));   /* the handler's own, nothing else */
}

UTEST(response_app_close, close_in_the_second_of_two_fields) {
    const char *v[] = { "upgrade", "close" };
    ac_expect(utest_result, v, 2, 1);
}
UTEST(response_app_close, close_in_the_first_of_two_fields) {
    const char *v[] = { "Close", "x-foo" };
    ac_expect(utest_result, v, 2, 1);
}
UTEST(response_app_close, empty_list_elements) {
    const char *v[] = { ",,close," };
    ac_expect(utest_result, v, 1, 1);
}
UTEST(response_app_close, leading_and_trailing_ows_with_tabs) {
    const char *v[] = { "\t foo \t,\t CLOSE\t " };
    ac_expect(utest_result, v, 1, 1);
}
UTEST(response_app_close, a_quoted_close_is_not_the_option) {
    const char *v[] = { "\"close\"" };
    ac_expect(utest_result, v, 1, 0);
}
UTEST(response_app_close, a_token_containing_close_is_not_the_option) {
    const char *v[] = { "closed, x-close, close-ish" };
    ac_expect(utest_result, v, 1, 0);
}
UTEST(response_app_close, no_connection_field_keeps_alive) {
    ac_expect(utest_result, NULL, 0, 0);
}

/* ── A response used after kl_http_response_free ─────────────────────────────────────────────────
 * What a pointer kept past its request meets once its connection was released: the slot's response
 * is freed (no header buffer, capacity 0). Every write on it must be refused without touching the
 * allocator; a header append used to double the zero capacity into kl_realloc(p, 0), outside the
 * allocator contract (on glibc it freed the buffer and left it dangling, on macOS it never ended).
 * The checking allocator below records any zero-size request instead of forwarding it, and counts
 * live bytes, so the tests see the misuse on every platform without depending on what the C
 * library does with it. */
typedef struct {
    KlAllocator base;
    size_t live;          /* bytes allocated and not yet freed */
    int zero_requests;    /* kl_malloc / kl_realloc asked for 0 bytes (outside the contract) */
} RelAlloc;

static void *rel_malloc(void *ctx, size_t size) {
    RelAlloc *r = ctx;
    if (size == 0) { r->zero_requests++; return NULL; }
    void *p = kl_malloc(&r->base, size);
    if (p) r->live += size;
    return p;
}
static void *rel_realloc(void *ctx, void *ptr, size_t old_size, size_t new_size) {
    RelAlloc *r = ctx;
    if (new_size == 0) { r->zero_requests++; return NULL; }
    void *p = kl_realloc(&r->base, ptr, old_size, new_size);
    if (p) r->live = r->live - old_size + new_size;
    return p;
}
static void rel_free(void *ctx, void *ptr, size_t size) {
    RelAlloc *r = ctx;
    if (!ptr) return;
    r->live -= size;
    kl_free(&r->base, ptr, size);
}
static KlAllocator rel_alloc(RelAlloc *r) {
    memset(r, 0, sizeof(*r));
    r->base = kl_allocator_default();
    KlAllocator a = { .malloc = rel_malloc, .realloc = rel_realloc, .free = rel_free, .ctx = r };
    return a;
}

#if !defined(_WIN32)
#include <unistd.h>
#define REL_BOUND() alarm(20)      /* a growth loop that never ends fails the run, not hangs it */
#define REL_UNBOUND() alarm(0)
#else
#define REL_BOUND() ((void)0)
#define REL_UNBOUND() ((void)0)
#endif

UTEST(response_released, every_write_on_a_freed_response_is_refused) {
    REL_BOUND();
    RelAlloc r;
    KlAllocator a = rel_alloc(&r);
    KlHttpResponse res;
    ASSERT_EQ(kl_http_response_init(&res, &a), 0);
    kl_http_response_free(&res);
    ASSERT_TRUE(res.hdr_buf == NULL);

    EXPECT_EQ(kl_http_response_header(&res, "X-Late", "1"), -1);
    EXPECT_EQ(kl_http_response_json(&res, 201, "{}", 2), -1);
    EXPECT_EQ(kl_http_response_error(&res, 500, "late"), -1);
    EXPECT_EQ(kl_http_response_body_copy(&res, "late", 4), -1);
    kl_http_response_body_borrow(&res, "late", 4);
    kl_http_response_file(&res, 12345, 10);          /* refused: the descriptor stays the caller's */
    kl_http_response_status(&res, 404);
    EXPECT_EQ(kl_http_response_send(&res), -1);
    EXPECT_EQ(kl_http_response_enable_drain(&res, &a, 0), -1);
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    EXPECT_EQ(kl_http_response_begin_stream(&res, 200, &w, &wc), -1);
    KlHttpSse sse;
    EXPECT_EQ(kl_http_sse_begin(&res, &sse), -1);

    /* Nothing changed, nothing was allocated, nothing asked of the allocator outside its contract. */
    EXPECT_TRUE(res.hdr_buf == NULL);
    EXPECT_EQ(res.hdr_cap, (size_t)0);
    EXPECT_EQ(res.hdr_len, (size_t)0);
    EXPECT_EQ(res.status, 200);
    EXPECT_EQ((int)res.body_mode, (int)KL_HTTP_BODY_NONE);
    EXPECT_TRUE(res.body == NULL);
    EXPECT_TRUE(res.body_owned == NULL);
    EXPECT_EQ(res.file_fd, -1);
    EXPECT_EQ(r.zero_requests, 0);
    EXPECT_EQ(r.live, (size_t)0);
    kl_http_response_free(&res);
    EXPECT_EQ(r.live, (size_t)0);
    REL_UNBOUND();
}

/* A released response reset and used again: the misuse is refused, and kl_http_response_reset then
 * leaves a response that works, exactly what it would have been. The server's next connection on
 * the slot goes through kl_http_response_init instead (conn_init_response: the released response
 * has no header buffer); it went through reset only when the misuse had left a dangling buffer
 * behind, which a refused write no longer does. */
UTEST(response_released, a_reset_after_a_refused_write_gives_a_whole_response) {
    REL_BOUND();
    RelAlloc r;
    KlAllocator a = rel_alloc(&r);
    KlHttpResponse res;
    ASSERT_EQ(kl_http_response_init(&res, &a), 0);
    kl_http_response_free(&res);
    EXPECT_EQ(kl_http_response_header(&res, "X-Late", "1"), -1);   /* the kept pointer's write */

    kl_http_response_reset(&res);                                   /* the next request begins */
    ASSERT_TRUE(res.hdr_buf != NULL);
    ASSERT_TRUE(res.hdr_cap > 0);
    int sv[2];
    ASSERT_EQ(kl_test_socketpair(sv), 0);
    res.conn_fd = sv[1];
    ASSERT_EQ(kl_http_response_json(&res, 200, "{\"ok\":true}", 11), 0);
    ASSERT_EQ(kl_http_response_send(&res), 0);
    kl_test_closesock(sv[1]);
    char buf[1024];
    kl_ssize_t n = kl_test_sockread(sv[0], buf, sizeof(buf) - 1);
    kl_test_closesock(sv[0]);
    ASSERT_TRUE(n > 0);
    buf[n] = '\0';
    EXPECT_STREQ(buf, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                      "Content-Length: 11\r\n\r\n{\"ok\":true}");
    EXPECT_TRUE(strstr(buf, "X-Late") == NULL);

    res.conn_fd = KL_INVALID_SOCKET;
    kl_http_response_free(&res);
    EXPECT_EQ(r.zero_requests, 0);
    EXPECT_EQ(r.live, (size_t)0);
    REL_UNBOUND();
}

UTEST(response_released, a_second_free_is_harmless) {
    RelAlloc r;
    KlAllocator a = rel_alloc(&r);
    KlHttpResponse res;
    ASSERT_EQ(kl_http_response_init(&res, &a), 0);
    ASSERT_EQ(kl_http_response_header(&res, "X-A", "1"), 0);
    ASSERT_EQ(kl_http_response_body_copy(&res, "abc", 3), 0);
    kl_http_response_free(&res);
    EXPECT_EQ(r.live, (size_t)0);
    kl_http_response_free(&res);
    kl_http_response_free(&res);
    EXPECT_EQ(r.live, (size_t)0);
    EXPECT_TRUE(res.hdr_buf == NULL);
    EXPECT_EQ(r.zero_requests, 0);
}

/* The same sequences with the default allocator, as a server's response uses it: no crash, no
 * hang, no corruption seen by the sanitizers. */
UTEST(response_released, the_default_allocator_survives_the_misuse_and_a_reuse) {
    REL_BOUND();
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    ASSERT_EQ(kl_http_response_init(&res, &a), 0);
    kl_http_response_free(&res);
    EXPECT_EQ(kl_http_response_header(&res, "X-Late", "1"), -1);
    EXPECT_EQ(kl_http_response_json(&res, 200, "{}", 2), -1);
    kl_http_response_free(&res);                       /* what a pool teardown would do here */
    kl_http_response_reset(&res);                      /* then a reset, as a caller's reuse does */
    ASSERT_EQ(kl_http_response_json(&res, 200, "{}", 2), 0);
    ASSERT_EQ(kl_http_response_header(&res, "X-Next", "2"), 0);
    EXPECT_EQ(res.status, 200);
    kl_http_response_free(&res);
    kl_http_response_free(&res);
    REL_UNBOUND();
}

/* ── A file body's descriptor ─────────────────────────────────────────────────────────────────
 * kl_http_response_file hands the descriptor to the response. When another body replaces the file
 * body (another file, borrow, copy, json, error, compress), the response closes it there, once; a
 * re-set of the descriptor it already holds keeps it. A setter that is refused or fails takes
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
static KlCompress g_fo_codec = { fo_half, bn_feed, bn_enc, NULL, bn_destroy, NULL };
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
    KlCompressConfig same = { .factory = bn_factory };   /* not smaller: sent as it is */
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

/* A setter that is refused or fails on a response with a file body changes nothing: the
 * descriptor stays open and the response's, and the free closes it. */
UTEST(response_file_owner, a_failed_or_refused_setter_closes_nothing) {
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
    int rcs[8];
    kl_http_response_body_borrow(&res, NULL, 5);           /* NULL with a length: refused */
    rcs[0] = kl_http_response_body_copy(&res, NULL, 5);
    rcs[1] = kl_http_response_json(&res, 200, NULL, 5);
    rcs[2] = kl_http_response_body_compress(&res, &half, NULL, 5);
    rcs[3] = kl_http_response_body_compress(&res, &none, "abcdef", 6);   /* no codec */
    sa.fail = 1;                                            /* allocation failures */
    rcs[4] = kl_http_response_body_copy(&res, "abcdef", 6);
    rcs[5] = kl_http_response_json(&res, 200, "{}", 2);
    rcs[6] = kl_http_response_error(&res, 500, "x");
    rcs[7] = kl_http_response_body_compress(&res, &half, "abcdefgh", 8);
    sa.fail = 0;
    int kept = FO_IS_A(fd) && res.file_fd == fd && res.body_mode == KL_HTTP_BODY_FILE &&
               res.file_size == sizeof FO_A_BODY - 1;
    kl_http_response_free(&res);
    int closed = !FO_IS_A(fd);
    if (!closed) (void)FO_CLOSE(fd);
    for (int i = 0; i < 8; i++) EXPECT_EQ(rcs[i], -1);
    EXPECT_TRUE(kept);
    EXPECT_TRUE(closed);

    /* A begun stream refuses every setter: a file offered to it stays the caller's, and nothing
     * else is closed. */
    ASSERT_EQ(kl_http_response_init(&res, &a), 0);
    res.body_mode = KL_HTTP_BODY_STREAM;                   /* begun: the head is out */
    res.headers_sent = 1;
    int fd2 = FO_OPEN(g_fo_b);
    ASSERT_GE(fd2, 0);
    kl_http_response_file(&res, fd2, sizeof FO_B_BODY - 1);
    int refused = res.file_fd != fd2;
    kl_http_response_body_borrow(&res, "x", 1);
    int brc = kl_http_response_body_copy(&res, "x", 1);
    kl_http_response_free(&res);
    int callers = FO_IS_B(fd2);                             /* still open: never the response's */

    /* A released response refuses it the same way. */
    kl_http_response_file(&res, fd2, sizeof FO_B_BODY - 1);
    int refused2 = res.file_fd != fd2;
    kl_http_response_free(&res);
    int callers2 = FO_IS_B(fd2);
    if (callers2) (void)FO_CLOSE(fd2);
    fo_files_remove();
    EXPECT_TRUE(refused);
    EXPECT_EQ(brc, -1);
    EXPECT_TRUE(callers);
    EXPECT_TRUE(refused2);
    EXPECT_TRUE(callers2);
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

/* The same on a provider without sendfile (pread + provider send) and on TLS (pread + tls->write):
 * each path writes the head on the first send and nothing on the second. */
typedef struct {
    KlTls tls;                /* first: the response holds a KlTls * */
    GateSend g;
} HeadTls;
static kl_ssize_t head_tls_write(KlTls *self, KlSocketHandle fd, const void *buf, size_t len) {
    return gate_send(&((HeadTls *)(void *)self)->g, fd, buf, len);
}
static void head_file_twice(int *utest_result, int use_tls) {
    ASSERT_EQ(fo_files(), 0);
    Gate t;
    memset(&t, 0, sizeof t);
    t.provider = (KlSocketProvider){ .ops = &g_gate_ops, .context = &t.g };   /* no sendfile op */
    t.ev.loop.ops = &g_gate_ev;
    t.ev.sockets = &t.provider;
    t.alloc = kl_allocator_default();
    static HeadTls ht;
    memset(&ht, 0, sizeof ht);
    ht.tls.write = head_tls_write;
    ht.g.open = 1;
    t.g.open = 1;
    ASSERT_EQ(kl_http_response_init(&t.res, &t.alloc), 0);
    t.res.conn_fd = 1;
    t.res.ctx = &t.ev;
    if (use_tls) t.res.tls = &ht.tls;
    t.res.head_request = 1;
    int fd = FO_OPEN(g_fo_a);
    ASSERT_GE(fd, 0);
    kl_http_response_file(&t.res, fd, sizeof FO_A_BODY - 1);
    GateSend *g = use_tls ? &ht.g : &t.g;
    int first = kl_http_response_send(&t.res);
    size_t head_len = g->wire_len;
    g->wire[g->wire_len < sizeof g->wire ? g->wire_len : sizeof g->wire - 1] = '\0';
    const char *he = strstr(g->wire, "\r\n\r\n");
    int head_only = he && strstr(g->wire, "Content-Length: 11\r\n") != NULL &&
                    he + 4 == g->wire + head_len;
    int second = kl_http_response_send(&t.res);
    size_t after = g->wire_len;
    t.res.tls = NULL;
    kl_http_response_free(&t.res);
    fo_files_remove();
    EXPECT_EQ(0, first);
    EXPECT_TRUE(head_only);
    EXPECT_EQ(0, second);
    EXPECT_EQ(head_len, after);              /* was head_len + 11: the file body */
}
UTEST(response_file_owner, a_head_file_response_sent_again_writes_no_body_without_sendfile) {
    head_file_twice(utest_result, 0);
}
UTEST(response_file_owner, a_head_file_response_sent_again_writes_no_body_over_tls) {
    head_file_twice(utest_result, 1);
}

/* A HEAD file response whose head was cut off part way (the transport took part of it, then failed)
 * is committed and failed (headers_sent, stream_error). A further send must fail too, before the
 * HEAD shortcut: it writes nothing and returns -1, so the connection closes after the partial head
 * rather than treating the response as complete. */
typedef struct {
    size_t budget;            /* bytes the transport takes before it fails */
    size_t wire_len;
    int calls_after;          /* send calls once the budget is spent */
} CutSend;
static kl_ssize_t cut_send(void *ctx, KlSocketHandle fd, const void *buf, size_t len) {
    CutSend *c = ctx;
    (void)fd;
    (void)buf;
    if (c->wire_len >= c->budget) { c->calls_after++; return -1; }
    size_t n = c->budget - c->wire_len < len ? c->budget - c->wire_len : len;
    c->wire_len += n;
    return (kl_ssize_t)n;
}
static const KlSocketOps g_cut_ops = { .send = cut_send, .name = "cut" };
UTEST(response_file_owner, a_head_file_response_cut_off_part_way_fails_every_later_send) {
    ASSERT_EQ(fo_files(), 0);
    CutSend c;
    memset(&c, 0, sizeof c);
    c.budget = 5;                              /* "HTTP/": part of the status line */
    KlSocketProvider prov = { .ops = &g_cut_ops, .context = &c };
    KlEventCtx ev;
    memset(&ev, 0, sizeof ev);
    ev.loop.ops = &g_gate_ev;
    ev.sockets = &prov;
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    ASSERT_EQ(kl_http_response_init(&res, &a), 0);
    res.conn_fd = 1;
    res.ctx = &ev;
    res.head_request = 1;
    int fd = FO_OPEN(g_fo_a);
    ASSERT_GE(fd, 0);
    kl_http_response_file(&res, fd, sizeof FO_A_BODY - 1);
    int first = kl_http_response_send(&res);
    int headers_sent = res.headers_sent, failed = res.stream_error;
    size_t wire_after_first = c.wire_len;
    int second = kl_http_response_send(&res);
    size_t wire_after_second = c.wire_len;
    kl_http_response_free(&res);
    fo_files_remove();
    EXPECT_EQ(-1, first);
    EXPECT_EQ((size_t)5, wire_after_first);
    EXPECT_EQ(1, headers_sent);                /* committed: part of the head left */
    EXPECT_EQ(1, failed);
    EXPECT_EQ(-1, second);                     /* not 0: the response is failed, not complete */
    EXPECT_EQ(wire_after_first, wire_after_second);
}

/* A NULL response is refused as a released one is: every setter returns -1 (the void ones return)
 * without touching anything, so a caller that passes kl_http_conn_response() of a connection it no
 * longer holds, or a NULL from its own lookup, gets the refusal contract rather than a crash. One
 * test per setter, so a crash names its setter. */
UTEST(response_null, status_refuses_a_null_response) {
    EXPECT_EQ(-1, kl_http_response_status(NULL, 404));
}

UTEST(response_null, header_refuses_a_null_response) {
    EXPECT_EQ(-1, kl_http_response_header(NULL, "X-A", "1"));
    EXPECT_EQ(-1, kl_http_response_header(NULL, NULL, NULL));
}

UTEST(response_null, body_copy_refuses_a_null_response) {
    EXPECT_EQ(-1, kl_http_response_body_copy(NULL, "x", 1));
    EXPECT_EQ(-1, kl_http_response_body_copy(NULL, NULL, 0));
}

UTEST(response_null, json_refuses_a_null_response) {
    EXPECT_EQ(-1, kl_http_response_json(NULL, 201, "{}", 2));
}

UTEST(response_null, error_refuses_a_null_response) {
    EXPECT_EQ(-1, kl_http_response_error(NULL, 500, "e"));
    EXPECT_EQ(-1, kl_http_response_error(NULL, 500, NULL));
}

UTEST(response_null, body_borrow_ignores_a_null_response) {
    kl_http_response_body_borrow(NULL, "x", 1);   /* returns nothing: reaching here is the test */
    kl_http_response_body_borrow(NULL, NULL, 0);
    EXPECT_TRUE(1);
}

UTEST(response_null, file_ignores_a_null_response) {
    ASSERT_EQ(fo_files(), 0);
    int fd = FO_OPEN(g_fo_a);
    ASSERT_GE(fd, 0);
    kl_http_response_file(NULL, fd, sizeof FO_A_BODY - 1);   /* refused: the fd stays the caller's */
    EXPECT_TRUE(FO_IS_A(fd));                     /* still open on the same file */
    EXPECT_EQ(0, FO_CLOSE(fd));
    fo_files_remove();
}

/* The neighbours that already refused a NULL response, kept that way. */
UTEST(response_null, the_other_setters_already_refused_a_null_response) {
    KlAllocator a = kl_allocator_default();
    KlCompressConfig cc = { .factory = bn_factory };
    g_bn_made = 0;
    EXPECT_EQ(-1, kl_http_response_body_compress(NULL, &cc, "x", 1));
    EXPECT_EQ(0, g_bn_made);
    EXPECT_EQ(-1, kl_http_response_enable_drain(NULL, &a, 0));
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    EXPECT_EQ(-1, kl_http_response_begin_stream(NULL, 200, &w, &wc));
    EXPECT_TRUE(w == NULL && wc == NULL);
    EXPECT_EQ(0, kl_http_response_committed(NULL));
}

/* On a live response, a NULL header name or value is refused and changes nothing. */
UTEST(response_null, header_refuses_a_null_name_or_value_and_changes_nothing) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    ASSERT_EQ(0, kl_http_response_init(&res, &a));
    ASSERT_EQ(0, kl_http_response_header(&res, "X-A", "1"));
    ASSERT_EQ(0, kl_http_response_status(&res, 202));
    size_t len = res.hdr_len, cap = res.hdr_cap;
    char before[256];
    ASSERT_TRUE(len <= sizeof before);
    memcpy(before, res.hdr_buf, len);

    EXPECT_EQ(-1, kl_http_response_header(&res, NULL, "1"));
    EXPECT_EQ(-1, kl_http_response_header(&res, "X-B", NULL));
    EXPECT_EQ(-1, kl_http_response_header(&res, NULL, NULL));

    EXPECT_EQ(len, res.hdr_len);
    EXPECT_EQ(cap, res.hdr_cap);
    EXPECT_EQ(0, memcmp(before, res.hdr_buf, len));
    EXPECT_EQ(202, res.status);
    EXPECT_EQ((int)KL_HTTP_BODY_NONE, (int)res.body_mode);
    EXPECT_EQ(0, kl_http_response_committed(&res));
    kl_http_response_free(&res);
}

UTEST_MAIN();
