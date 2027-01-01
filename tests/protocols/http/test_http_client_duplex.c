/* The peer withholds write capacity until the client services incoming control
 * traffic. A synthetic TLS provider retains exact retry state and exposes the
 * optional buffer transport. All requests use the public synchronous API. */
#include "utest.h"
#include <keel/keel.h>
#include "net_compat.h"
#include "http_client_internal.h" /* acquire the client-keyed pool entry for vtable checks */
#include <string.h>
#include <stdio.h>

typedef struct DuplexPeer DuplexPeer;
typedef struct {
    KlTls base;
    KlAllocator alloc;
    DuplexPeer *peer;
    const KlSocketProvider *sockets;
    unsigned char output[32768];
    size_t output_len, response_off;
    int memory, response, pending_write, retried, extra, handshake_input, operations;
    size_t blocked_len;
    const unsigned char *borrowed;
    size_t borrowed_len;
} DuplexTls;

struct DuplexPeer {
    DuplexTls *session;
    int pair[2], ticket, retry_input, sockets, closes, destroyed, shutdowns;
    int early, retry, stall, bad_read, callbacks, delivered, write_calls;
    int close_records, recv_calls, send_calls, control_on_empty, generated_control, extra_wire, extra_read;
    int restart_handshake, handshake_calls, released_pending, abandon_at, abandon_advances;
    int raw_signals, ticket_signal, response_signal;
    unsigned pending_checksum;
    size_t retried_len;
    size_t partial;
    char request[1024];
    size_t request_len;
};

static int dp_nonblock(void *ctx, KlSocketHandle fd) {
    (void)ctx;
    return kl_test_set_nonblock(fd);
}
static KlSocketHandle dp_socket(void *ctx, int domain, int type, int protocol) {
    DuplexPeer *p = ctx;
    (void)domain; (void)type; (void)protocol;
    if (kl_test_socketpair(p->pair) < 0) return KL_INVALID_SOCKET;
    if (p->sockets) { p->request_len = 0; p->request[0] = 0; p->ticket = p->retry_input = 0; }
    ++p->sockets;
    return p->pair[0];
}
static int dp_connect(void *ctx, KlSocketHandle fd, const KlSockAddr *addr) {
    (void)ctx; (void)fd; (void)addr;
    return 0;
}
static int dp_close(void *ctx, KlSocketHandle fd) {
    DuplexPeer *p = ctx;
    int result = kl_test_closesock(fd);
    p->pair[0] = -1;
    if (p->pair[1] >= 0) { kl_test_closesock(p->pair[1]); p->pair[1] = -1; }
    ++p->closes;
    return result;
}
static KlIoStatus dp_status(void *ctx) { (void)ctx; return KL_IO_WOULD_BLOCK; }
static kl_ssize_t dp_send(void *ctx, KlSocketHandle fd, const void *buf, size_t len) {
    DuplexPeer *p = ctx;
    (void)fd;
    ++p->send_calls;
    if (len == 1 && *(const char *)buf == 'K') { p->extra_wire = 1; return 1; }
    if (!p->ticket) {
        if (p->raw_signals && !p->ticket_signal) {
            if (kl_sockdef_send(p->pair[1], "T", 1) != 1) return -1;
            p->ticket_signal = 1;
        }
        return -1;
    }
    if (len == 1 && *(const char *)buf == '!') { ++p->close_records; return 1; }
    size_t n = len;
    if (p->partial && n > p->partial) n = p->partial;
    if (n > sizeof p->request - p->request_len - 1) return -1;
    memcpy(p->request + p->request_len, buf, n);
    p->request_len += n;
    p->request[p->request_len] = 0;
    if (p->raw_signals && !p->response_signal && strstr(p->request, "\r\n\r\n")) {
        if (kl_sockdef_send(p->pair[1], "R", 1) != 1) return -1;
        p->response_signal = 1;
    }
    return (kl_ssize_t)n;
}
static kl_ssize_t dp_recv(void *ctx, KlSocketHandle fd, void *buf, size_t len) {
    DuplexPeer *p = ctx;
    (void)fd;
    ++p->recv_calls;
    if (!len) return 0;
    if (p->restart_handshake && p->session && !p->session->handshake_input) {
        *(char *)buf = 'H'; return 1;
    }
    if (p->extra_wire) { p->extra_wire = 0; *(char *)buf = 'E'; return 1; }
    if (!p->ticket) {
        if (p->raw_signals) {
            char marker;
            if (!p->ticket_signal || kl_sockdef_recv(fd, &marker, 1) != 1 || marker != 'T') return -1;
        }
        p->ticket = 1; *(char *)buf = 'T'; return 1;
    }
    if (p->session && p->session->pending_write && !p->retry_input && !p->stall) {
        p->retry_input = 1; *(char *)buf = 'I'; return 1;
    }
    char *end = strstr(p->request, "\r\n\r\n");
    if (end && p->session && !p->session->response) {
        size_t body = p->request_len - (size_t)(end + 4 - p->request);
        int chunked = strstr(p->request, "Transfer-Encoding: chunked") != NULL;
        if (p->early || (chunked ? strstr(end + 4, "0\r\n\r\n") != NULL : body >= 6)) {
            if (p->raw_signals) {
                char marker;
                if (kl_sockdef_recv(fd, &marker, 1) != 1 || marker != 'R') return -1;
            }
            *(char *)buf = 'R'; return 1;
        }
    }
    return -1;
}
static kl_ssize_t dp_peek(void *ctx, KlSocketHandle fd, void *buf, size_t len) {
    (void)ctx; (void)fd; (void)buf; (void)len; return -1;
}
static const KlSocketOps dp_ops = {
    .set_nonblocking = dp_nonblock, .socket = dp_socket, .connect = dp_connect,
    .close = dp_close, .send = dp_send, .recv = dp_recv, .recv_peek = dp_peek,
    .io_status = dp_status
};

static KlTlsResult dt_handshake(KlTls *self, KlSocketHandle fd) {
    DuplexTls *t = (DuplexTls *)self;
    ++t->operations;
    (void)fd;
    ++t->peer->handshake_calls;
    return t->peer->restart_handshake && !t->handshake_input ? KL_TLS_WANT_READ : KL_TLS_OK;
}
static kl_ssize_t dt_write(KlTls *self, KlSocketHandle fd, const void *buf, size_t len) {
    DuplexTls *t = (DuplexTls *)self;
    ++t->operations;
    ++t->peer->write_calls;
    if (!t->memory) {
        kl_ssize_t n = t->sockets->ops->send(t->sockets->context, fd, buf, len);
        return n < 0 ? 0 : n;
    }
    if (t->peer->retry && !t->retried) {
        if (!t->pending_write) t->blocked_len = len;
        else {
            t->peer->retried_len = len;
            if (len != t->blocked_len) return -1;
        }
        t->pending_write = 1;
        t->borrowed = buf; t->borrowed_len = len;
        if (!t->peer->retry_input) return 0;
        t->retried = 1; t->pending_write = 0;
        t->borrowed = NULL; t->borrowed_len = 0;
    }
    if (len > sizeof t->output - t->output_len) return 0;
    memcpy(t->output + t->output_len, buf, len);
    t->output_len += len;
    return (kl_ssize_t)len;
}
static kl_ssize_t dt_read(KlTls *self, KlSocketHandle fd, void *buf, size_t cap) {
    DuplexTls *t = (DuplexTls *)self;
    ++t->operations;
    if (t->pending_write) { ++t->peer->bad_read; return -1; }
    if (!t->memory) {
        char input;
        if (t->sockets->ops->recv(t->sockets->context, fd, &input, 1) > 0 && input == 'R')
            t->response = 1;
    }
    if (t->extra) {
        if (cap < 5) return -1;
        memcpy(buf, "extra", 5); t->extra = 0; ++t->peer->extra_read; return 5;
    }
    if (!t->response) return 0;
    const char *response = t->peer->early
        ? "HTTP/1.1 103 Early Hints\r\nLink: </x>\r\n\r\nHTTP/1.1 417 Rejected\r\nContent-Length: 3\r\nConnection: keep-alive\r\n\r\nyes"
        : "HTTP/1.1 200 OK\r\nContent-Length: 3\r\nConnection: keep-alive\r\n\r\nyes";
    size_t len = strlen(response) - t->response_off;
    if (len > cap) len = cap;
    if (!len) {
        if (t->peer->control_on_empty && !t->peer->generated_control) {
            t->peer->generated_control = 1;
            t->output[t->output_len++] = 'K';
        }
        return 0;
    }
    memcpy(buf, response + t->response_off, len);
    t->response_off += len;
    if (t->response_off == strlen(response)) ++t->peer->delivered;
    return (kl_ssize_t)len;
}
static int dt_feed(KlTls *self, const void *buf, size_t len) {
    DuplexTls *t = (DuplexTls *)self;
    t->memory = 1;
    for (size_t i = 0; i < len; i++)
        if (((const char *)buf)[i] == 'R') t->response = 1;
        else if (((const char *)buf)[i] == 'E') t->extra = 1;
        else if (((const char *)buf)[i] == 'H') t->handshake_input = 1;
    return 0;
}
static kl_ssize_t dt_drain(KlTls *self, void *buf, size_t cap) {
    DuplexTls *t = (DuplexTls *)self;
    size_t n = t->output_len < cap ? t->output_len : cap;
    if (n) memcpy(buf, t->output, n);
    memmove(t->output, t->output + n, t->output_len - n);
    t->output_len -= n;
    return (kl_ssize_t)n;
}
static KlTlsResult dt_shutdown(KlTls *self, KlSocketHandle fd) {
    DuplexTls *t = (DuplexTls *)self;
    ++t->operations;
    ++t->peer->shutdowns;
    if (!t->memory) return t->sockets->ops->send(t->sockets->context, fd, "!", 1) == 1 ? KL_TLS_OK : KL_TLS_WANT_WRITE;
    t->output[t->output_len++] = '!';
    return KL_TLS_OK;
}
static size_t dt_pending(KlTls *self) { (void)self; return 0; }
static void dt_release_pending(DuplexTls *t) {
    if (t->pending_write && t->borrowed) {
        for (size_t i = 0; i < t->borrowed_len; i++)
            t->peer->pending_checksum += ((const volatile unsigned char *)t->borrowed)[i];
        ++t->peer->released_pending;
    }
    t->borrowed = NULL; t->borrowed_len = 0;
}
static void dt_reset(KlTls *self) {
    DuplexTls *t = (DuplexTls *)self;
    dt_release_pending(t);
    t->output_len = t->response_off = t->blocked_len = 0;
    t->response = t->pending_write = t->retried = t->extra = t->handshake_input = 0;
    t->peer->ticket = t->peer->retry_input = 0;
    t->peer->request_len = 0; t->peer->request[0] = 0;
}
static void dt_destroy(KlTls *self) {
    DuplexTls *t = (DuplexTls *)self;
    dt_release_pending(t);
    if (t->peer->abandon_at) {
        if (t->operations + 1 != t->peer->abandon_at) ++t->peer->abandon_advances;
        t->peer->abandon_at = 0;
    }
    ++t->peer->destroyed; t->peer->session = NULL;
    kl_free(&t->alloc, t, sizeof(*t));
}
static int dt_hostname(KlTls *self, const char *name) { (void)self; return strcmp(name, "127.0.0.1"); }
static void dt_sockets(KlTls *self, const KlSocketProvider *sockets) { ((DuplexTls *)self)->sockets = sockets; }
static KlTls *dt_factory(KlTlsCtx *ctx, KlAllocator *alloc) {
    DuplexPeer *p = (DuplexPeer *)ctx;
    DuplexTls *t = kl_malloc(alloc, sizeof(*t));
    if (!t) return NULL;
    memset(t, 0, sizeof(*t));
    t->peer = p; t->alloc = *alloc; p->session = t;
    t->base = (KlTls){ .handshake = dt_handshake, .read = dt_read, .write = dt_write,
        .shutdown = dt_shutdown, .pending = dt_pending, .reset = dt_reset,
        .destroy = dt_destroy, .set_hostname = dt_hostname, .set_socket_provider = dt_sockets,
        .feed_input = dt_feed, .drain_output = dt_drain };
    return &t->base;
}

static kl_ssize_t dp_body(char *buf, size_t cap, void *data) {
    DuplexPeer *p = data;
    if (p->callbacks++) return 0;
    if (cap < 6) return -1;
    memcpy(buf, "hello!", 6); return 6;
}

static void exercise_duplex(int *utest_result, int early, int retry, int stream, int pool, int extra) {
    DuplexPeer p = { .pair = {-1, -1}, .early = early, .retry = retry, .partial = 3, .control_on_empty = extra };
    KlSocketProvider sockets = { .ops = &dp_ops, .context = &p, .capabilities = KL_SOCK_CAP_NATIVE_FD };
    KlTlsConfig tls = { .ctx = (KlTlsCtx *)&p, .factory = dt_factory };
    KlHttpClientConfig cfg = { .tls = &tls, .sockets = &sockets, .timeout_ms = 25 };
    KlAllocator alloc = kl_allocator_default();
    KlHttpClientResponse response = {0};
    KlHttpClientStreamCfg streaming = { .body_read = dp_body, .user_data = &p };
    KlHttpClientPool cpool;
    memset(&cpool, 0, sizeof cpool);
    int rc;
    if (pool) {
        ASSERT_EQ(kl_http_client_pool_init(&cpool, NULL, &alloc, NULL), 0);
        rc = kl_http_client_request_pooled(&cpool, &alloc, &cfg, "POST", "https://127.0.0.1/", NULL, 0, "hello!", 6, &response);
    } else
        rc = kl_http_client_request_s(&alloc, &cfg, "POST", "https://127.0.0.1/", NULL, 0,
                                     stream ? NULL : "hello!", stream ? 0 : 6,
                                     stream ? &streaming : NULL, &response);
    EXPECT_EQ(rc, 0);
    EXPECT_EQ(response.status, early ? 417 : 200);
    EXPECT_EQ(response.body_len, (size_t)3);
    if (response.body) EXPECT_EQ(memcmp(response.body, "yes", 3), 0);
    EXPECT_EQ(p.bad_read, 0);
    EXPECT_EQ(p.delivered, 1);
    if (stream) EXPECT_EQ(p.callbacks, early ? 0 : 2);
    if (early) {
        const char *end = strstr(p.request, "\r\n\r\n");
        EXPECT_TRUE(end != NULL && (size_t)(end + 4 - p.request) == p.request_len);
    }
    if (pool) {
        EXPECT_EQ(kl_http_client_pool_idle_count(&cpool), early || extra ? 0 : 1);
        if (extra) EXPECT_EQ(p.extra_read, 1);
        if (pool > 1 && rc == 0) {
            KlHttpClientPoolConn conn;
            int acquired = kl_internal_http_client_pool_acquire_sp(&cpool, &sockets, "127.0.0.1", 443,
                                                                      &tls, NULL, 0, &conn);
            EXPECT_EQ(acquired, 0);
            if (acquired == 0) {
                if (pool == 2) {
                    p.session->response_off = 0; /* complete buffered input, pending() still reports zero */
                    int before_recv = p.recv_calls, before_send = p.send_calls;
                    EXPECT_TRUE(conn.tls->pending(conn.tls) > 0);
                    EXPECT_EQ(p.recv_calls, before_recv);
                    EXPECT_EQ(p.send_calls, before_send);
                    char prefix[5];
                    EXPECT_EQ(conn.tls->read(conn.tls, conn.fd, prefix, sizeof prefix), (kl_ssize_t)5);
                    EXPECT_EQ(memcmp(prefix, "HTTP/", 5), 0);
                    EXPECT_EQ(p.recv_calls, before_recv);
                    EXPECT_TRUE(conn.tls->pending(conn.tls) > 0);
                    EXPECT_EQ(conn.tls->feed_input(conn.tls, NULL, 0), -1);
                } else if (pool == 3) {
                    p.retry = 1;
                    EXPECT_EQ(conn.tls->write(conn.tls, conn.fd, "abc", 3), (kl_ssize_t)0);
                    EXPECT_EQ(conn.tls->write(conn.tls, conn.fd, "abcDEF", 6), (kl_ssize_t)3);
                    EXPECT_EQ(p.retried_len, (size_t)3);
                    EXPECT_EQ(memcmp(p.request + p.request_len - 3, "abc", 3), 0);
                } else if (pool == 4) {
                    conn.tls->reset(conn.tls);
                    int unchanged = p.handshake_calls;
                    EXPECT_EQ(conn.tls->pending(conn.tls), (size_t)0);
                    EXPECT_EQ(p.handshake_calls, unchanged);
                    p.restart_handshake = 1;
                    int before = p.handshake_calls;
                    EXPECT_EQ(conn.tls->handshake(conn.tls, conn.fd), KL_TLS_OK);
                    EXPECT_EQ(p.handshake_calls, before + 2);
                    EXPECT_EQ(p.session->memory, 1);
                    EXPECT_EQ(p.session->handshake_input, 1);
                } else if (pool == 6) {
                    EXPECT_EQ(conn.tls->feed_input(conn.tls, NULL, 0), 0);
                    p.abandon_at = p.session->operations + 1;
                    EXPECT_EQ(kl_internal_http_client_pool_release_sp(&cpool, &sockets, &conn,
                                      "127.0.0.1", 443, &tls, NULL, 0), 0);
                    kl_http_client_response_free(&response);
                    memset(&response, 0, sizeof response);
                    EXPECT_EQ(kl_http_client_request_pooled(&cpool, &alloc, &cfg, "POST",
                                      "https://127.0.0.1/", NULL, 0, "hello!", 6, &response), 0);
                    EXPECT_EQ(response.status, 200);
                    EXPECT_EQ(p.sockets, 2);
                    EXPECT_EQ(p.destroyed, 1);
                    EXPECT_EQ(p.shutdowns, 0); /* external provider was abandoned, never advanced */
                    EXPECT_EQ(p.abandon_advances, 0);
                    EXPECT_EQ(p.delivered, 2);
                    EXPECT_EQ(kl_http_client_pool_idle_count(&cpool), 1);
                    conn.fd = KL_INVALID_SOCKET;
                    conn.tls = NULL;
                } else {
                    int before_recv = p.recv_calls, before_send = p.send_calls;
                    EXPECT_EQ(conn.tls->feed_input(conn.tls, NULL, 0), 0);
                    EXPECT_EQ(conn.tls->write(conn.tls, conn.fd, "abc", 3), (kl_ssize_t)3);
                    char cipher[16];
                    EXPECT_EQ(conn.tls->drain_output(conn.tls, cipher, sizeof cipher), (kl_ssize_t)3);
                    EXPECT_EQ(memcmp(cipher, "abc", 3), 0);
                    EXPECT_EQ(p.recv_calls, before_recv);
                    EXPECT_EQ(p.send_calls, before_send);
                    EXPECT_EQ(conn.tls->shutdown(conn.tls, conn.fd), KL_TLS_OK);
                    EXPECT_EQ(conn.tls->drain_output(conn.tls, cipher, sizeof cipher), (kl_ssize_t)1);
                    EXPECT_EQ(dp_send(&p, conn.fd, cipher, 1), (kl_ssize_t)1);
                    conn.tls->destroy(conn.tls);
                    conn.tls = NULL;
                }
                kl_internal_http_client_pool_discard_sp(&sockets, &conn);
            }
        }
        kl_http_client_pool_free(&cpool);
    }
    kl_http_client_response_free(&response);
    EXPECT_EQ(p.destroyed, pool == 6 ? 2 : 1);
    EXPECT_EQ(p.closes, pool == 6 ? 2 : 1);
    EXPECT_EQ(p.shutdowns, 1);
    /* The external buffer owner, not the synchronous driver, owns the first
     * session's close-notify transport after handoff. */
    EXPECT_EQ(p.close_records, 1);
}

UTEST(http_client_duplex, blocked_output_services_incoming_ciphertext) { exercise_duplex(utest_result, 0, 0, 0, 0, 0); }
UTEST(http_client_duplex, provider_write_retry_precedes_read) { exercise_duplex(utest_result, 0, 1, 0, 0, 0); }
UTEST(http_client_duplex, informational_then_early_final_stops_body) { exercise_duplex(utest_result, 1, 0, 0, 0, 0); }
UTEST(http_client_duplex, streaming_upload_stops_before_body_callback) { exercise_duplex(utest_result, 1, 0, 1, 0, 0); }
UTEST(http_client_duplex, streaming_upload_preserves_chunks) { exercise_duplex(utest_result, 0, 0, 1, 0, 0); }
UTEST(http_client_duplex, pool_free_transmits_close_notify) { exercise_duplex(utest_result, 0, 0, 0, 1, 0); }
UTEST(http_client_duplex, early_final_connection_is_not_pooled) { exercise_duplex(utest_result, 1, 0, 0, 1, 0); }
UTEST(http_client_duplex, unchanged_transport_waits_until_original_deadline) {
    DuplexPeer p = { .pair = {-1, -1}, .retry = 1, .stall = 1 };
    KlSocketProvider sockets = { .ops = &dp_ops, .context = &p, .capabilities = KL_SOCK_CAP_NATIVE_FD };
    KlTlsConfig tls = { .ctx = (KlTlsCtx *)&p, .factory = dt_factory };
    KlHttpClientConfig cfg = { .tls = &tls, .sockets = &sockets, .timeout_ms = 20 };
    KlAllocator alloc = kl_allocator_default();
    KlHttpClientResponse response = {0};
    EXPECT_EQ(kl_http_client_request(&alloc, &cfg, "POST", "https://127.0.0.1/",
                                       NULL, 0, "hello!", 6, &response), -1);
    EXPECT_EQ(response.error, KL_ERR_TIMEOUT);
    EXPECT_EQ(p.write_calls, 1);
    EXPECT_EQ(p.released_pending, 1);
    EXPECT_TRUE(p.pending_checksum > 0);
    EXPECT_EQ(p.bad_read, 0);
    EXPECT_EQ(p.shutdowns, 0); /* the provider's blocked write cannot be replaced by shutdown */
    EXPECT_EQ(p.close_records, 0);
    EXPECT_EQ(p.destroyed, 1);
    EXPECT_EQ(p.closes, 1);
    kl_http_client_response_free(&response);
}
UTEST(http_client_duplex, pending_preserves_complete_buffered_plaintext_without_socket_io) {
    exercise_duplex(utest_result, 0, 0, 0, 2, 0);
}
UTEST(http_client_duplex, larger_retry_keeps_original_provider_attempt_length) {
    exercise_duplex(utest_result, 0, 0, 0, 3, 0);
}
UTEST(http_client_duplex, output_flush_checks_new_input_before_pool_reuse) {
    exercise_duplex(utest_result, 0, 0, 0, 1, 1);
}
UTEST(http_client_duplex, reset_preserves_transport_and_retries_fed_handshake_input) {
    exercise_duplex(utest_result, 0, 0, 0, 4, 0);
}
UTEST(http_client_duplex, quiescent_session_hands_transport_to_explicit_buffer_caller) {
    exercise_duplex(utest_result, 0, 0, 0, 5, 0);
}
UTEST_MAIN();

UTEST(http_client_duplex, explicit_buffer_handoff_is_not_reclaimed_from_pool) { exercise_duplex(utest_result, 0, 0, 0, 6, 0); }

/* A reusable session need not originate in the synchronous client. Simulate an
 * authenticated async/external owner, returning its readiness-mode provider
 * session through the public keyed pool API. */
typedef struct { KlAllocator base; int fail_next, live; } RawPoolAllocator;
static void *raw_pool_malloc(void *ctx, size_t n) {
    RawPoolAllocator *a = ctx;
    if (a->fail_next) { a->fail_next = 0; return NULL; }
    void *p = kl_malloc(&a->base, n);
    if (p) ++a->live;
    return p;
}
static void *raw_pool_realloc(void *ctx, void *p, size_t old, size_t n) {
    RawPoolAllocator *a = ctx;
    if (a->fail_next) { a->fail_next = 0; return NULL; }
    void *q = kl_realloc(&a->base, p, old, n);
    if (!p && q) ++a->live;
    return q;
}
static void raw_pool_free(void *ctx, void *p, size_t n) {
    RawPoolAllocator *a = ctx;
    if (p) --a->live;
    kl_free(&a->base, p, n);
}
static void exercise_raw_pool(int *utest_result, int early, int fail_wrap) {
    DuplexPeer p = { .pair = {-1, -1}, .early = early, .ticket = early, .partial = 3, .raw_signals = 1 };
    KlSocketProvider sockets = { .ops = &dp_ops, .context = &p, .capabilities = KL_SOCK_CAP_NATIVE_FD };
    RawPoolAllocator accounting = { .base = kl_allocator_default() };
    KlAllocator alloc = { raw_pool_malloc, raw_pool_realloc, raw_pool_free, &accounting };
    KlTlsConfig tls = { .ctx = (KlTlsCtx *)&p, .factory = dt_factory };
    KlHttpClientConfig cfg = { .tls = &tls, .sockets = &sockets, .timeout_ms = 25 };
    KlEventCtx ev;
    int initialized = kl_event_ctx_init(&ev, &alloc) == 0;
    EXPECT_TRUE(initialized);
    if (!initialized) return;
    ev.sockets = &sockets; /* public pool API uses its context's provider identity */
    KlHttpClientPool pool;
    int pooled = kl_http_client_pool_init(&pool, NULL, &alloc, &ev) == 0;
    EXPECT_TRUE(pooled);
    if (!pooled) { kl_event_ctx_free(&ev); return; }
    KlHttpClientPoolConn conn = { .fd = dp_socket(&p, 0, 0, 0) };
    conn.tls = dt_factory(tls.ctx, &alloc);
    EXPECT_TRUE(kl_handle_valid(conn.fd) && conn.tls);
    if (kl_handle_valid(conn.fd) && conn.tls) {
        conn.tls->set_socket_provider(conn.tls, &sockets);
        EXPECT_EQ(conn.tls->set_hostname(conn.tls, "127.0.0.1"), 0);
        EXPECT_EQ(conn.tls->handshake(conn.tls, conn.fd), KL_TLS_OK);
        EXPECT_EQ(p.session->memory, 0);
        EXPECT_EQ(kl_http_client_pool_release_tls(&pool, &conn, "127.0.0.1", 443, &tls, NULL, 0), 0);
        KlHttpClientResponse response = {0};
        accounting.fail_next = fail_wrap;
        int result = kl_http_client_request_pooled(&pool, &alloc, &cfg, "POST",
                                    "https://127.0.0.1/", NULL, 0, "hello!", 6, &response);
        if (fail_wrap) {
            EXPECT_EQ(result, -1);
            EXPECT_EQ(response.error, KL_ERR_TLS_HANDSHAKE);
            EXPECT_EQ(accounting.fail_next, 0);
            EXPECT_EQ(p.shutdowns, 0);
            EXPECT_EQ(p.request_len, (size_t)0);
            EXPECT_EQ(kl_http_client_pool_idle_count(&pool), 0);
        } else {
        EXPECT_EQ(result, 0);
        EXPECT_EQ(response.status, early ? 417 : 200);
        EXPECT_EQ(response.body_len, (size_t)3);
        if (response.body) EXPECT_EQ(memcmp(response.body, "yes", 3), 0);
        EXPECT_EQ(p.sockets, 1); /* preserve the actual pooled connection */
        EXPECT_EQ(p.delivered, 1);
        EXPECT_EQ(p.bad_read, 0);
        if (early) {
            char *end = strstr(p.request, "\r\n\r\n");
            EXPECT_TRUE(end && p.request_len == (size_t)(end + 4 - p.request));
            EXPECT_EQ(kl_http_client_pool_idle_count(&pool), 0);
        } else EXPECT_EQ(kl_http_client_pool_idle_count(&pool), 1);
        }
        kl_http_client_response_free(&response);
    }
    kl_internal_http_client_pool_discard_sp(&sockets, &conn);
    kl_http_client_pool_free(&pool);
    kl_event_ctx_free(&ev);
    EXPECT_EQ(p.destroyed, 1);
    EXPECT_EQ(p.closes, 1);
    EXPECT_EQ(accounting.live, 0);
}
UTEST(http_client_duplex, raw_pooled_session_services_input_during_upload) { exercise_raw_pool(utest_result, 0, 0); }
UTEST(http_client_duplex, raw_pooled_session_observes_early_final_before_body) { exercise_raw_pool(utest_result, 1, 0); }
UTEST(http_client_duplex, raw_pooled_session_wrap_allocation_failure_retires_once) { exercise_raw_pool(utest_result, 0, 1); }

/* A buffered provider can expose one small record at a time. Transport input
 * must not grow merely because each successful read returned few plaintext bytes. */
typedef struct {
    int pair[2], ready, destroyed, closes, overflows, bad;
    size_t sent, peak, request_len;
    char request[1024], response[32768 + 128];
    size_t response_len;
} InputCreditPeer;
typedef struct {
    KlTls base;
    KlAllocator alloc;
    InputCreditPeer *peer;
    const KlSocketProvider *sockets;
    unsigned char input[8192], output[1024];
    size_t input_off, input_len, output_len;
    int memory;
} InputCreditTls;
static KlSocketHandle credit_socket(void *ctx, int domain, int type, int protocol) {
    InputCreditPeer *p = ctx;
    (void)domain; (void)type; (void)protocol;
    return kl_test_socketpair(p->pair) == 0 ? p->pair[0] : KL_INVALID_SOCKET;
}
static int credit_close(void *ctx, KlSocketHandle fd) {
    InputCreditPeer *p = ctx;
    int result = kl_test_closesock(fd);
    p->pair[0] = -1;
    if (p->pair[1] >= 0) { kl_test_closesock(p->pair[1]); p->pair[1] = -1; }
    ++p->closes;
    return result;
}
static kl_ssize_t credit_send(void *ctx, KlSocketHandle fd, const void *buf, size_t len) {
    InputCreditPeer *p = ctx;
    (void)fd;
    if (len >= sizeof(p->request) - p->request_len) return -1;
    memcpy(p->request + p->request_len, buf, len);
    p->request_len += len; p->request[p->request_len] = 0;
    if (!p->ready && strstr(p->request, "\r\n\r\n")) {
        p->ready = 1;
        if (kl_sockdef_send(p->pair[1], "N", 1) != 1) return -1;
    }
    return (kl_ssize_t)len;
}
static kl_ssize_t credit_recv(void *ctx, KlSocketHandle fd, void *buf, size_t cap) {
    InputCreditPeer *p = ctx;
    if (!p->ready || p->sent == p->response_len) return -1;
    size_t n = p->response_len - p->sent;
    if (n > cap) n = cap;
    memcpy(buf, p->response + p->sent, n); p->sent += n;
    if (p->sent == p->response_len) {
        char notification;
        if (kl_sockdef_recv(fd, &notification, 1) != 1) p->bad = 1;
    }
    return (kl_ssize_t)n;
}
static const KlSocketOps credit_ops = {
    .set_nonblocking = dp_nonblock, .socket = credit_socket, .connect = dp_connect,
    .close = credit_close, .send = credit_send, .recv = credit_recv,
    .recv_peek = dp_peek, .io_status = dp_status
};
static KlTlsResult credit_handshake(KlTls *self, KlSocketHandle fd) {
    (void)self; (void)fd; return KL_TLS_OK;
}
static kl_ssize_t credit_write(KlTls *self, KlSocketHandle fd, const void *buf, size_t len) {
    InputCreditTls *t = (InputCreditTls *)self;
    if (!t->memory) return kl_sock_send(t->sockets, fd, buf, len);
    if (len > sizeof(t->output) - t->output_len) return 0;
    memcpy(t->output + t->output_len, buf, len); t->output_len += len;
    return (kl_ssize_t)len;
}
static kl_ssize_t credit_read(KlTls *self, KlSocketHandle fd, void *buf, size_t cap) {
    InputCreditTls *t = (InputCreditTls *)self;
    if (!cap) return 0;
    if (!t->memory) {
        kl_ssize_t n = kl_sock_recv(t->sockets, fd, buf, 1);
        return n < 0 ? 0 : n;
    }
    if (t->input_off == t->input_len) return 0;
    *(unsigned char *)buf = t->input[t->input_off++];
    return 1;
}
static int credit_feed(KlTls *self, const void *buf, size_t len) {
    InputCreditTls *t = (InputCreditTls *)self;
    t->memory = 1;
    if (t->input_off) {
        memmove(t->input, t->input + t->input_off, t->input_len - t->input_off);
        t->input_len -= t->input_off; t->input_off = 0;
    }
    if (len > sizeof(t->input) - t->input_len) { ++t->peer->overflows; return -1; }
    if (len) memcpy(t->input + t->input_len, buf, len);
    t->input_len += len;
    if (t->input_len > t->peer->peak) t->peer->peak = t->input_len;
    return 0;
}
static kl_ssize_t credit_drain(KlTls *self, void *buf, size_t cap) {
    InputCreditTls *t = (InputCreditTls *)self;
    size_t n = t->output_len < cap ? t->output_len : cap;
    if (n) memcpy(buf, t->output, n);
    memmove(t->output, t->output + n, t->output_len - n); t->output_len -= n;
    return (kl_ssize_t)n;
}
static void credit_reset(KlTls *self) { (void)self; }
static KlTlsResult credit_shutdown(KlTls *self, KlSocketHandle fd) {
    (void)self; (void)fd; return KL_TLS_OK;
}
static void credit_destroy(KlTls *self) {
    InputCreditTls *t = (InputCreditTls *)self;
    ++t->peer->destroyed; kl_free(&t->alloc, t, sizeof(*t));
}
static void credit_sockets(KlTls *self, const KlSocketProvider *sp) {
    ((InputCreditTls *)self)->sockets = sp;
}
static KlTls *credit_factory(KlTlsCtx *ctx, KlAllocator *a) {
    InputCreditTls *t = kl_malloc(a, sizeof(*t));
    if (!t) return NULL;
    memset(t, 0, sizeof(*t)); t->alloc = *a; t->peer = (InputCreditPeer *)ctx;
    t->base = (KlTls){ .handshake = credit_handshake, .read = credit_read, .write = credit_write,
        .shutdown = credit_shutdown, .pending = dt_pending, .reset = credit_reset,
        .destroy = credit_destroy, .feed_input = credit_feed, .drain_output = credit_drain,
        .set_socket_provider = credit_sockets, .set_hostname = dt_hostname };
    return &t->base;
}
UTEST(http_client_duplex, small_plaintext_records_do_not_overfill_provider_input) {
    InputCreditPeer p = { .pair = {-1, -1} };
    const char *header = "HTTP/1.1 200 OK\r\nContent-Length: 32768\r\nConnection: close\r\n\r\n";
    size_t head = strlen(header);
    memcpy(p.response, header, head); memset(p.response + head, 'B', 32768);
    p.response_len = head + 32768;
    KlSocketProvider sp = { .ops = &credit_ops, .context = &p, .capabilities = KL_SOCK_CAP_NATIVE_FD };
    KlTlsConfig tls = { .ctx = (KlTlsCtx *)&p, .factory = credit_factory };
    KlHttpClientConfig cfg = { .sockets = &sp, .tls = &tls, .timeout_ms = 1000 };
    KlAllocator a = kl_allocator_default(); KlHttpClientResponse response = {0};
    int result = kl_http_client_request(&a, &cfg, "GET", "https://127.0.0.1/", NULL, 0, NULL, 0, &response);
    fprintf(stderr, "input credit: result=%d error=%d peak=%zu overflows=%d bytes=%zu\n",
            result, response.error, p.peak, p.overflows, response.body_len);
    EXPECT_EQ(result, 0); EXPECT_EQ(response.status, 200);
    EXPECT_EQ(response.body_len, (size_t)32768);
    int bad = 0;
    if (response.body) {
        for (size_t i = 0; i < response.body_len; ++i) if (response.body[i] != 'B') bad = 1;
    } else bad = 1;
    EXPECT_EQ(bad, 0); EXPECT_EQ(p.overflows, 0); EXPECT_LE(p.peak, (size_t)8192);
    kl_http_client_response_free(&response);
    EXPECT_EQ(p.destroyed, 1); EXPECT_EQ(p.closes, 1); EXPECT_EQ(p.bad, 0);
}
