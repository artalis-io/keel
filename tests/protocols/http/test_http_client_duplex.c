/* The peer withholds write capacity until the client services incoming control
 * traffic. A synthetic TLS provider retains exact retry state and exposes the
 * optional buffer transport. All requests use the public synchronous API. */
#include "utest.h"
#include <keel/keel.h>
#include "net_compat.h"
#include "tls_io_observer.h"
#include "event_ctx_internal.h"
#include "event_caps.h"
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
    int authenticated, binding_broken;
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
    int block_control, control_attempts, omit_setter;
    int hostname_calls, reject_hostname, hold_handshake;
    int strict_setter, late_bindings, factory_calls, factory_mode;
    int probe_destroy_spi, destroy_spi_checks;
    int read_output_gate, output_capacity, gate_stage, gate_reads, sent_k, sent_j;
    int gate_flight, gate_made, gate_quiet, gate_sync;
    void (*gate_hook)(void *); void *gate_hook_ctx;
    int postpump, post_stage, post_reads, post_feeds, post_recvs, post_sent;
    KlHttpClient *post_client;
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
/* These scripts synthesize recv semantics through synchronous socket ops.
 * Their real descriptors permit readiness watching, but do not implement the
 * completion backend's overlapped submission contract. Keep that distinction
 * explicit rather than silently selecting a different provider and pool key. */
static int dp_fixture_unsupported(KlEventCtx *ev, const KlSocketProvider *sp,
                                  const char *group) {
    unsigned caps = kl_internal_event_caps(&ev->loop);
    if (kl_internal_caps_compatible(caps, sp)) return 0;
    fprintf(stderr, "{\"qualification\":\"unsupported_fixture\",\"group\":\"%s\","
                    "\"reason\":\"synchronous_script_requires_readiness\","
                    "\"event_caps\":%u,\"socket_caps\":%llu}\n",
            group, caps, (unsigned long long)sp->capabilities);
    kl_event_ctx_free(ev);
    return 1;
}
static KlIoStatus dp_status(void *ctx) { (void)ctx; return KL_IO_WOULD_BLOCK; }
static kl_ssize_t dp_send(void *ctx, KlSocketHandle fd, const void *buf, size_t len) {
    DuplexPeer *p = ctx;
    (void)fd;
    ++p->send_calls;
    if (p->read_output_gate && p->gate_stage && len) {
        int flight = 1;
        for (size_t i = 0; i < len; ++i) if (((const char *)buf)[i] != 'K' && ((const char *)buf)[i] != 'J') flight = 0;
        if (flight) {
            for (size_t i = 0; i < len; ++i) {
                if (((const char *)buf)[i] == 'K') ++p->sent_k; else ++p->sent_j;
            }
            if (p->gate_hook) { void (*hook)(void *) = p->gate_hook; p->gate_hook = NULL; hook(p->gate_hook_ctx); }
            fprintf(stderr, "SPI control sent bytes=%zu K=%d J=%d stage=%d\n", len, p->sent_k, p->sent_j, p->gate_stage);
            return (kl_ssize_t)len;
        }
    }
    if (len == 1 && *(const char *)buf == 'K') { ++p->control_attempts; if (p->block_control) return -1; p->extra_wire = 1; return 1; }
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
    char *gate_end = strstr(p->request, "\r\n\r\n");
    int gate_ready = gate_end && (!p->gate_sync || !p->read_output_gate ||
                     p->request_len - (size_t)(gate_end + 4 - p->request) >= 6);
    if (p->postpump && !p->post_sent && gate_ready) {
        if (kl_sockdef_send(p->pair[1], "C", 1) != 1) return -1;
        p->post_sent = 1;
    }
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
    if (p->hold_handshake) return -1;
    if (p->postpump) {
        char marker; ++p->post_recvs;
        if (!p->gate_sync && (!p->post_client || p->post_client->state != KL_HTTP_CLIENT_RECEIVING)) return -1;
        if (p->postpump == 2 && !p->post_stage) return -1;
        if (kl_sockdef_recv(fd, &marker, 1) != 1) return -1;
        fprintf(stderr, "SPI recv marker=%c stage=%d\n", marker, p->post_stage);
        *(char *)buf = marker == 'C' && p->postpump != 1 ? 'R' : marker;
        return 1;
    }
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
    if (t->binding_broken) return KL_TLS_ERROR;
    if (t->peer->restart_handshake && !t->handshake_input) return KL_TLS_WANT_READ;
    t->authenticated = 1;
    return KL_TLS_OK;
}
static kl_ssize_t dt_write(KlTls *self, KlSocketHandle fd, const void *buf, size_t len) {
    DuplexTls *t = (DuplexTls *)self;
    ++t->operations;
    ++t->peer->write_calls;
    if (t->binding_broken) return -1;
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
    if (t->peer->output_capacity) {
        size_t room = (size_t)t->peer->output_capacity - t->output_len;
        if (!room) return 0;
        if (len > room) len = room;
    }
    if (len > sizeof t->output - t->output_len) return 0;
    memcpy(t->output + t->output_len, buf, len);
    t->output_len += len;
    return (kl_ssize_t)len;
}
static kl_ssize_t dt_read(KlTls *self, KlSocketHandle fd, void *buf, size_t cap) {
    DuplexTls *t = (DuplexTls *)self;
    ++t->operations;
    if (t->peer->read_output_gate) {
        ++t->peer->gate_reads;
        fprintf(stderr, "INNER read stage=%d response=%d out=%zu pending_write=%d\n", t->peer->gate_stage, t->response, t->output_len, t->pending_write);
    }
    if (t->peer->postpump) {
        ++t->peer->post_reads;
        fprintf(stderr, "TLS read stage=%d response=%d\n", t->peer->post_stage, t->response);
        if (!t->peer->post_stage) {
            t->peer->post_stage = 1;
            if (t->peer->postpump == 1) {
                if (kl_sockdef_send(t->peer->pair[1], "R", 1) != 1) return -1;
            }
            if (t->peer->postpump != 3) return 0;
        }
    }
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
    if (t->peer->read_output_gate && t->response_off == 0) {
        if (t->peer->gate_quiet) return 0;
        if (t->peer->gate_stage == 1) return 0;
        if (t->peer->gate_stage != 3) {
            size_t flight = t->peer->gate_flight ? (size_t)t->peer->gate_flight : 2;
            while ((size_t)t->peer->gate_made < flight && t->output_len < (size_t)t->peer->output_capacity) {
                t->output[t->output_len++] = (t->peer->gate_made++ & 1) ? 'J' : 'K';
            }
            t->peer->gate_stage = (size_t)t->peer->gate_made < flight ? 1 : 3;
            if (t->peer->gate_stage == 1) return 0;
        }
    }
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
    if (t->peer->postpump && len) {
        ++t->peer->post_feeds;
        fprintf(stderr, "TLS feed marker=%c stage=%d\n", *(const char *)buf, t->peer->post_stage);
    }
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
    if (t->peer->read_output_gate && t->peer->gate_stage == 1 && n && !t->output_len) {
        t->peer->gate_stage = 2;
        fprintf(stderr, "INNER drain freed control slot; continuation J requires next read\n");
    }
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
    if (t->peer->probe_destroy_spi) {
        /* A retaining adapter may still use the borrowed binding at destroy. */
        if (kl_sock_io_status(t->sockets) == KL_IO_WOULD_BLOCK) ++t->peer->destroy_spi_checks;
    }
    dt_release_pending(t);
    if (t->peer->abandon_at) {
        if (t->operations + 1 != t->peer->abandon_at) ++t->peer->abandon_advances;
        t->peer->abandon_at = 0;
    }
    ++t->peer->destroyed; t->peer->session = NULL;
    kl_free(&t->alloc, t, sizeof(*t));
}
static int dt_hostname(KlTls *self, const char *name) { DuplexPeer *p = ((DuplexTls *)self)->peer; ++p->hostname_calls; return p->reject_hostname ? -1 : strcmp(name, "127.0.0.1"); }
static void dt_sockets(KlTls *self, const KlSocketProvider *sockets) {
    DuplexTls *t = (DuplexTls *)self;
    if (t->peer->strict_setter && t->authenticated && t->sockets != sockets) {
        ++t->peer->late_bindings; t->binding_broken = 1; return;
    }
    t->sockets = sockets;
}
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
    if (p->omit_setter) t->base.set_socket_provider = NULL;
    return &t->base;
}

static kl_ssize_t dp_body(char *buf, size_t cap, void *data) {
    DuplexPeer *p = data;
    if (p->callbacks++) return 0;
    if (cap < 6) return -1;
    memcpy(buf, "hello!", 6); return 6;
}

static kl_ssize_t external_block_send(void *ctx, KlSocketHandle fd, const void *buf, size_t n) {
    (void)ctx; (void)fd; (void)buf; (void)n; return -1;
}
static kl_ssize_t external_block_recv(void *ctx, KlSocketHandle fd, void *buf, size_t n) {
    (void)ctx; (void)fd; (void)buf; (void)n; return -1;
}
static void exercise_duplex(int *utest_result, int early, int retry, int stream, int pool, int extra) {
    DuplexPeer p = { .pair = {-1, -1}, .early = early, .retry = retry, .partial = 3, .control_on_empty = extra, .omit_setter = pool == 9 };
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
                } else if (pool == 7 || pool == 9) {
                    if (pool == 9) EXPECT_TRUE(p.session->base.set_socket_provider == NULL);
                    EXPECT_TRUE(kl_internal_tls_observer_is(conn.tls));
                    p.control_on_empty = 1;
                    int before = p.session->operations;
                    int before_send = p.send_calls, before_recv = p.recv_calls;
                    EXPECT_EQ(conn.tls->pending(conn.tls), (size_t)0);
                    EXPECT_EQ(p.session->operations, before + 1);
                    EXPECT_EQ(p.generated_control, 1);
                    EXPECT_TRUE(kl_internal_tls_observer_want(conn.tls) & KL_EVENT_WRITE);
                    EXPECT_EQ(p.send_calls, before_send);
                    EXPECT_EQ(p.recv_calls, before_recv);
                    char extra_bytes[8];
                    EXPECT_EQ(conn.tls->read(conn.tls, conn.fd, extra_bytes, sizeof extra_bytes), (kl_ssize_t)5);
                    EXPECT_EQ(memcmp(extra_bytes, "extra", 5), 0);
                    EXPECT_FALSE(kl_internal_tls_observer_want(conn.tls) & KL_EVENT_WRITE);
                } else if (pool == 10) {
                    unsigned char *context = malloc(1);
                    EXPECT_TRUE(context != NULL);
                    if (context) {
                        *context = 73;
                        const KlSocketProvider *facade = kl_internal_tls_observer_provider(conn.tls);
                        KlSocketOps copied_ops = { .name = facade->ops->name,
                            .send = external_block_send, .recv = external_block_recv, .io_status = dp_status };
                        KlSocketProvider copied = { .ops = &copied_ops, .context = context };
                        conn.tls->set_socket_provider(conn.tls, &copied);
                        p.control_on_empty = 1;
                        EXPECT_EQ(conn.tls->pending(conn.tls), (size_t)0);
                        EXPECT_EQ(*context, 73);
                        EXPECT_FALSE(kl_internal_tls_observer_reusable(conn.tls, &sockets));
                        conn.tls->set_socket_provider(conn.tls, &sockets);
                        EXPECT_FALSE(kl_internal_tls_observer_reusable(conn.tls, &sockets));
                        /* Every borrowed binding stays alive through retirement. */
                        kl_internal_http_client_pool_discard_sp(&sockets, &conn);
                        free(context);
                    }
                } else if (pool == 6 || pool == 11) {
                    const KlSocketProvider alias = { .ops = &dp_ops, .context = &p, .capabilities = KL_SOCK_CAP_NATIVE_FD };
                    if (pool == 6) EXPECT_EQ(conn.tls->feed_input(conn.tls, NULL, 0), 0);
                    else {
                        conn.tls->set_socket_provider(conn.tls, &alias);
                        conn.tls->set_socket_provider(conn.tls, &sockets);
                        EXPECT_FALSE(kl_internal_tls_observer_reusable(conn.tls, &sockets));
                    }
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
    EXPECT_EQ(p.destroyed, pool == 6 || pool == 11 ? 2 : 1);
    EXPECT_EQ(p.closes, pool == 6 || pool == 11 ? 2 : 1);
    EXPECT_EQ(p.shutdowns, 1);
    /* The external buffer owner, not the synchronous driver, owns the first
     * session's close-notify transport after handoff. */
    EXPECT_EQ(p.close_records, pool == 10 ? 0 : 1); /* K + close is one staged two-byte batch in mode 10. */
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
typedef struct { KlAllocator base; int fail_next, live, fail_nth, attempts, failures; size_t failed_size; } RawPoolAllocator;
static void *raw_pool_malloc(void *ctx, size_t n) {
    RawPoolAllocator *a = ctx;
    if (a->fail_nth) {
        ++a->attempts;
        if (--a->fail_nth == 0) { ++a->failures; a->failed_size = n; return NULL; }
    }
    if (a->fail_next) { a->fail_next = 0; return NULL; }
    void *p = kl_malloc(&a->base, n);
    if (p) ++a->live;
    return p;
}
static void *raw_pool_realloc(void *ctx, void *p, size_t old, size_t n) {
    RawPoolAllocator *a = ctx;
    if (a->fail_nth) {
        ++a->attempts;
        if (--a->fail_nth == 0) { ++a->failures; a->failed_size = n; return NULL; }
    }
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
        p.probe_destroy_spi = fail_wrap != 0;
        if (fail_wrap == 3) {
            conn.tls = kl_internal_tls_observer_wrap(conn.tls, &sockets, &alloc);
            EXPECT_TRUE(conn.tls && kl_internal_tls_observer_is(conn.tls));
            EXPECT_TRUE(p.session->sockets == kl_internal_tls_observer_provider(conn.tls));
        }
        EXPECT_EQ(kl_http_client_pool_release_tls(&pool, &conn, "127.0.0.1", 443, &tls, NULL, 0), 0);
        KlHttpClientResponse response = {0};
        accounting.fail_next = fail_wrap == 1;
        accounting.fail_nth = fail_wrap == 2 ? 2 : fail_wrap == 3 ? 1 : 0;
        int result = kl_http_client_request_pooled(&pool, &alloc, &cfg, "POST",
                                    "https://127.0.0.1/", NULL, 0, "hello!", 6, &response);
        if (fail_wrap) {
            EXPECT_EQ(result, -1);
            EXPECT_EQ(response.error, KL_ERR_TLS_HANDSHAKE);
            EXPECT_EQ(accounting.fail_next, 0);
            EXPECT_EQ(accounting.fail_nth, 0);
            if (fail_wrap > 1) {
                EXPECT_EQ(accounting.failures, 1);
                EXPECT_EQ(accounting.attempts, fail_wrap == 2 ? 2 : 1);
            }
            EXPECT_EQ(p.destroy_spi_checks, 1);
            fprintf(stderr, "ALLOCATION_GATE mode=%d attempts=%d failures=%d failed_size=%zu destroys=%d closes=%d spi_destroy_checks=%d\n", fail_wrap, accounting.attempts, accounting.failures, accounting.failed_size, p.destroyed, p.closes, p.destroy_spi_checks);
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
    if (fail_wrap) fprintf(stderr, "ALLOCATION_FINAL mode=%d live=%d destroys=%d closes=%d spi_destroy_checks=%d\n", fail_wrap, accounting.live, p.destroyed, p.closes, p.destroy_spi_checks);
}
UTEST(http_client_duplex, raw_pooled_session_services_input_during_upload) { exercise_raw_pool(utest_result, 0, 0); }
UTEST(http_client_duplex, raw_pooled_session_observes_early_final_before_body) { exercise_raw_pool(utest_result, 1, 0); }
UTEST(http_client_duplex, raw_pooled_session_wrap_allocation_failure_retires_once) { exercise_raw_pool(utest_result, 0, 1); }

#include "tls_io_observer.h"
#include <errno.h>
typedef struct {
    KlTls base;
    const KlSocketProvider *installed, *original;
    int action, sends, receives, statuses, bindings, reads, retired;
} ObservedTls;
static kl_ssize_t observed_send(void *ctx, KlSocketHandle fd, const void *buf, size_t len) {
    ObservedTls *t = ctx; (void)fd; (void)buf; ++t->sends;
    if (t->action == 2) return (kl_ssize_t)len;
    if (t->action == 3) return (kl_ssize_t)(len - 1);
    errno = EAGAIN;
    return -1;
}
static kl_ssize_t observed_recv(void *ctx, KlSocketHandle fd, void *buf, size_t len) {
    ObservedTls *t = ctx; (void)fd; ++t->receives;
    if (t->action == 1) { if (len) *(char *)buf = 'x'; return len ? 1 : 0; }
    errno = EAGAIN;
    return -1;
}
static KlIoStatus observed_status(void *ctx) { ++((ObservedTls *)ctx)->statuses; return KL_IO_WOULD_BLOCK; }
static kl_ssize_t observed_peek(void *ctx, KlSocketHandle fd, void *buf, size_t len) {
    ObservedTls *t = ctx; (void)fd; (void)buf; (void)len; ++t->receives;
    errno = EAGAIN; return -1;
}
static kl_ssize_t observed_writev(void *ctx, KlSocketHandle fd, const KlIoVec *iov, int count) {
    ObservedTls *t = ctx; (void)fd; (void)iov; (void)count; ++t->sends;
    if (t->action == 9) return 2;
    errno = EAGAIN; return -1;
}
static kl_ssize_t observed_sendfile(void *ctx, KlSocketHandle fd, int input, uint64_t *offset, size_t n) {
    ObservedTls *t = ctx; (void)fd; (void)input; (void)offset; (void)n; ++t->sends;
    if (t->action == 10) return 0;
    errno = EAGAIN; return -1;
}
static void observed_provider(KlTls *self, const KlSocketProvider *sp) {
    ObservedTls *t = (ObservedTls *)self; t->installed = sp; ++t->bindings;
}
static kl_ssize_t observed_read(KlTls *self, KlSocketHandle fd, void *buf, size_t len) {
    ObservedTls *t = (ObservedTls *)self; ++t->reads;
    if (t->action == 6 || t->action == 9) {
        const KlIoVec parts[] = {{"ab", 2}, {"cd", 2}};
        if (kl_sock_writev(t->installed, fd, parts, 2) < 0) (void)kl_sock_io_status(t->installed);
        return 0;
    }
    if (t->action == 7 || t->action == 10) {
        uint64_t offset = 0;
        if (kl_sock_sendfile(t->installed, fd, 42, &offset, 4) < 0) (void)kl_sock_io_status(t->installed);
        return 0;
    }
    if (t->action == 8 || t->action == 11) {
        if (t->action == 8 && kl_sock_send(t->installed, fd, "ctrl", 4) < 0) (void)kl_sock_io_status(t->installed);
        if (kl_sock_recv_peek(t->installed, fd, buf, len) < 0) (void)kl_sock_io_status(t->installed);
        return 0;
    }
    if (t->action != 3 && t->action != 4) {
        if (kl_sock_recv(t->installed, fd, buf, len) < 0)
            (void)kl_sock_io_status(t->installed);
    }
    if (t->action != 0 && t->action != 4) {
        if (kl_sock_send(t->installed, fd, "ctrl", 4) < 0)
            (void)kl_sock_io_status(t->installed);
    }
    return 0;
}
static void observed_retire(KlTls *self) { ++((ObservedTls *)self)->retired; }
static void exercise_observation(int *utest_result, int action, KlEventMask expected) {
    const KlSocketOps ops = { .send = observed_send, .recv = observed_recv, .io_status = observed_status,
        .recv_peek = observed_peek, .writev = observed_writev, .sendfile = observed_sendfile };
    ObservedTls t = { .action = action };
    const KlSocketProvider provider = { .ops = &ops, .context = &t, .capabilities = KL_SOCK_CAP_NATIVE_FD };
    t.installed = t.original = &provider;
    t.base.read = observed_read; t.base.set_socket_provider = observed_provider;
    t.base.destroy = observed_retire;
    KlAllocator alloc = kl_allocator_default();
    KlTls *owned = kl_internal_tls_observer_wrap(&t.base, &provider, &alloc);
    EXPECT_TRUE(owned && owned != &t.base);
    if (!owned || owned == &t.base) return;
    const KlSocketProvider *binding = t.installed;
    KlEventMask want = 0;
    char byte;
    EXPECT_EQ(kl_internal_tls_observed_read(owned, &provider, KL_INVALID_SOCKET, &byte, 1, &want), (kl_ssize_t)0);
    EXPECT_EQ(want, expected);
    EXPECT_TRUE(t.installed == binding && binding != t.original);
    EXPECT_EQ(t.bindings, 1);
    EXPECT_EQ(t.reads, 1);
    EXPECT_EQ(t.sends, action == 0 || action == 4 || action == 11 ? 0 : 1);
    EXPECT_EQ(t.receives, action == 3 || action == 4 || action == 6 || action == 7 || action == 9 || action == 10 ? 0 : 1);
    if (action == 11) EXPECT_EQ(kl_internal_tls_observer_want(owned), KL_EVENT_READ);
    owned->destroy(owned);
    EXPECT_EQ(t.retired, 1);
}
UTEST(tls_io_observer, positive_input_then_blocked_output_requires_write) { exercise_observation(utest_result, 1, KL_EVENT_WRITE); }
UTEST(tls_io_observer, completed_output_then_blocked_input_requires_read) { exercise_observation(utest_result, 2, KL_EVENT_READ); }
UTEST(tls_io_observer, short_output_retains_real_remaining_output) { exercise_observation(utest_result, 3, KL_EVENT_WRITE); }
UTEST(tls_io_observer, opaque_zero_is_explicit_legacy_fallback) { exercise_observation(utest_result, 4, KL_EVENT_READ); }
UTEST(tls_io_observer, independent_blocked_directions_are_not_last_call_wins) { exercise_observation(utest_result, 5, KL_EVENT_READ | KL_EVENT_WRITE); }
UTEST(tls_io_observer, repeated_blocked_reads_do_not_retain_stale_write_interest) {
    const KlSocketOps ops = { .send = observed_send, .recv = observed_recv, .io_status = observed_status };
    ObservedTls t = { .action = 1 };
    const KlSocketProvider provider = { .ops = &ops, .context = &t, .capabilities = KL_SOCK_CAP_NATIVE_FD };
    t.installed = t.original = &provider;
    t.base.read = observed_read; t.base.set_socket_provider = observed_provider;
    t.base.destroy = observed_retire;
    KlAllocator alloc = kl_allocator_default();
    KlTls *owned = kl_internal_tls_observer_wrap(&t.base, &provider, &alloc);
    EXPECT_TRUE(owned && owned != &t.base);
    if (!owned || owned == &t.base) return;
    const KlSocketProvider *binding = t.installed;
    char byte; KlEventMask want;
    EXPECT_EQ(kl_internal_tls_observed_read(owned, &provider, KL_INVALID_SOCKET, &byte, 1, &want), (kl_ssize_t)0);
    EXPECT_EQ(want, KL_EVENT_WRITE);
    t.action = 0;
    for (int i = 0; i < 100; i++) {
        EXPECT_EQ(kl_internal_tls_observed_read(owned, &provider, KL_INVALID_SOCKET, &byte, 1, &want), (kl_ssize_t)0);
        EXPECT_EQ(want, KL_EVENT_READ);
        EXPECT_EQ(errno, EAGAIN);
        EXPECT_TRUE(t.installed == binding);
    }
    EXPECT_EQ(t.reads, 101);
    EXPECT_EQ(t.receives, 101);
    EXPECT_EQ(t.sends, 1);
    EXPECT_EQ(t.statuses, 101);
    EXPECT_EQ(t.bindings, 1);
    owned->destroy(owned);
    EXPECT_EQ(t.retired, 1);
}

UTEST(tls_io_observer, pending_lookahead_prepares_owned_output_without_extra_engine_read) { exercise_duplex(utest_result, 0, 0, 0, 7, 0); }

/* Public synchronous establishment followed by public async pool reuse. In mode
 * 1, incoming C is a control record with no plaintext; the peer's final record
 * arrives during that TLS read. Mode 2 is a scripted first-pump WOULD_BLOCK:
 * the existing notification is consumed only by the second pump. */
typedef struct {
    int done, status, error, deadline_fired;
    KlTimerFn original_deadline; void *original_deadline_ud;
} PostPumpDone;
static void postpump_deadline(void *ud) {
    PostPumpDone *d = ud; ++d->deadline_fired;
    fprintf(stderr, "REQUEST_DEADLINE_FIRED count=%d\n", d->deadline_fired);
    d->original_deadline(d->original_deadline_ud);
}
static void postpump_done(KlHttpClient *client, void *ud) {
    PostPumpDone *d = ud; const KlHttpClientResponse *r = kl_http_client_response(client);
    d->done++; d->error = kl_http_client_last_error(client); d->status = r ? r->status : 0;
}
static void exercise_postpump(int *utest_result, int mode, int kick) {
    DuplexPeer p = { .pair = {-1, -1}, .partial = 3 };
    KlSocketProvider sockets = { .ops = &dp_ops, .context = &p, .capabilities = KL_SOCK_CAP_NATIVE_FD };
    KlTlsConfig tls = { .ctx = (KlTlsCtx *)&p, .factory = dt_factory };
    KlHttpClientConfig cfg = { .tls = &tls, .sockets = &sockets, .timeout_ms = 80 };
    KlAllocator alloc = kl_allocator_default(); KlEventCtx ev;
    ASSERT_EQ(kl_event_ctx_init(&ev, &alloc), 0);
    if (dp_fixture_unsupported(&ev, &sockets, "postpump_contract"))
        UTEST_SKIP("synchronous scripted SPI does not implement completion submission");
    ev.sockets = &sockets;
    KlHttpClientPool pool; ASSERT_EQ(kl_http_client_pool_init(&pool, NULL, &alloc, &ev), 0);
    KlHttpClientResponse response = {0};
    ASSERT_EQ(kl_http_client_request_pooled(&pool, &alloc, &cfg, "POST", "https://127.0.0.1/", NULL, 0, "hello!", 6, &response), 0);
    ASSERT_EQ(kl_http_client_pool_idle_count(&pool), 1);
    kl_http_client_response_free(&response);
    p.request_len = 0; p.request[0] = 0; p.session->response = 0; p.session->response_off = 0;
    p.postpump = mode;
    PostPumpDone d = {0};
    KlHttpClient *client = kl_http_client_start_pooled(&pool, &ev, &alloc, &cfg, "POST", "https://127.0.0.1/", NULL, 0, "hello!", 6, postpump_done, &d);
    ASSERT_TRUE(client != NULL);
    p.post_client = client;
    fprintf(stderr, "CONSTANTS IO=%d TIMEOUT=%d RECEIVING=%d DONE=%d\n", KL_ERR_IO, KL_ERR_TIMEOUT, KL_HTTP_CLIENT_RECEIVING, KL_HTTP_CLIENT_DONE);
    for (int i = 0; i < ev.timer_count; ++i) if (ev.timers[i].id == client->deadline_timer) {
        d.original_deadline = ev.timers[i].cb; d.original_deadline_ud = ev.timers[i].user_data;
        ev.timers[i].cb = postpump_deadline; ev.timers[i].user_data = &d;
    }
    ASSERT_TRUE(d.original_deadline != NULL);
    int kicked = 0, snapshot = 0;
    for (int i = 0; i < 100 && !d.done; ++i) {
        kl_event_ctx_run(&ev, 16, 5);
        if (!d.done && !snapshot && p.post_stage && p.session->response) {
            KlWatcher *watch = ev.watchers;
            while (watch && watch->fd != client->fd) watch = watch->next;
            char byte; kl_ssize_t remaining = kl_sockdef_recv_peek(client->fd, &byte, 1);
            fprintf(stderr, "STRANDED state=%d mask=%d deadline_timer=%lld recv_timer=%lld resume_timer=%lld remaining=%lld reads=%d feeds=%d\n", client->state, watch ? watch->mask : 0, (long long)client->deadline_timer, (long long)client->recv_timer, (long long)client->resume_timer, (long long)remaining, p.post_reads, p.post_feeds);
            EXPECT_TRUE(client->deadline_timer >= 0);
            EXPECT_EQ(client->recv_timer, (int64_t)-1);
            EXPECT_TRUE(watch != NULL && watch->mask == KL_EVENT_READ);
            EXPECT_EQ(remaining, (kl_ssize_t)-1);
            snapshot = 1;
        }
        if (kick && !d.done && !kicked && p.post_stage && p.session->response && p.post_reads == 1) {
            EXPECT_EQ(kl_sockdef_send(p.pair[1], "X", 1), (kl_ssize_t)1);
            kicked = 1;
        }
    }
    fprintf(stderr, "RESULT mode=%d kick=%d done=%d status=%d error=%d reads=%d feeds=%d recvs=%d delivered=%d state=%d recv_timer=%lld deadline_fired=%d\n", mode, kick, d.done, d.status, d.error, p.post_reads, p.post_feeds, p.post_recvs, p.delivered, client->state, (long long)client->recv_timer, d.deadline_fired);
    EXPECT_EQ(d.done, 1);
    if (d.error != KL_ERR_NONE) { EXPECT_EQ(d.error, KL_ERR_TIMEOUT); EXPECT_EQ(d.deadline_fired, 1); }
    else EXPECT_EQ(d.deadline_fired, 0);
    EXPECT_EQ(d.error, KL_ERR_NONE);
    EXPECT_EQ(d.status, 200);
    EXPECT_EQ(p.delivered, 2);
    EXPECT_EQ(p.sockets, 1);
    p.post_client = NULL;
    kl_http_client_free(client); kl_http_client_pool_free(&pool); kl_event_ctx_free(&ev);
    EXPECT_EQ(p.destroyed, 1); EXPECT_EQ(p.closes, 1); EXPECT_EQ(p.bad_read, 0);
}
UTEST(postpump_contract, control_then_post_read_record_needs_local_progress) { exercise_postpump(utest_result, 1, 0); }
UTEST(postpump_contract, first_pump_would_block_then_post_read_record_needs_local_progress) { exercise_postpump(utest_result, 2, 0); }
UTEST(postpump_contract, additional_ciphertext_notification_unstrands_buffered_response) { exercise_postpump(utest_result, 1, 1); }

UTEST(postpump_contract, pre_read_record_completes_without_later_notification) { exercise_postpump(utest_result, 3, 0); }

UTEST(tls_io_observer, blocked_writev_requires_write) { exercise_observation(utest_result, 6, KL_EVENT_WRITE); }
UTEST(tls_io_observer, blocked_sendfile_requires_write) { exercise_observation(utest_result, 7, KL_EVENT_WRITE); }
UTEST(tls_io_observer, peek_and_write_preserve_both_dependencies) { exercise_observation(utest_result, 8, KL_EVENT_READ | KL_EVENT_WRITE); }
UTEST(tls_io_observer, short_writev_retains_output) { exercise_observation(utest_result, 9, KL_EVENT_WRITE); }
UTEST(tls_io_observer, zero_sendfile_does_not_invent_write_progress) { exercise_observation(utest_result, 10, KL_EVENT_READ); }
UTEST(tls_io_observer, blocked_peek_is_observed_instead_of_legacy_fallback) { exercise_observation(utest_result, 11, KL_EVENT_READ); }

/* A complete response is followed by a bounded TLS lookahead which produces
 * control output. No future application request or peer notification is owed. */
static void exercise_completion_fence(int *utest_result, int blocked) {
    DuplexPeer p = { .pair = {-1, -1}, .partial = 3 };
    KlSocketProvider sockets = { .ops = &dp_ops, .context = &p, .capabilities = KL_SOCK_CAP_NATIVE_FD };
    KlTlsConfig tls = { .ctx = (KlTlsCtx *)&p, .factory = dt_factory };
    KlHttpClientConfig cfg = { .tls = &tls, .sockets = &sockets, .timeout_ms = 80 };
    KlAllocator alloc = kl_allocator_default(); KlEventCtx ev;
    ASSERT_EQ(kl_event_ctx_init(&ev, &alloc), 0); if (dp_fixture_unsupported(&ev, &sockets, "completion_fence"))
        UTEST_SKIP("synchronous scripted SPI does not implement completion submission");
    ev.sockets = &sockets;
    KlHttpClientPool pool; ASSERT_EQ(kl_http_client_pool_init(&pool, NULL, &alloc, &ev), 0);
    KlHttpClientResponse response = {0};
    ASSERT_EQ(kl_http_client_request_pooled(&pool, &alloc, &cfg, "POST", "https://127.0.0.1/", NULL, 0, "hello!", 6, &response), 0);
    kl_http_client_response_free(&response);
    p.request_len = 0; p.request[0] = 0; p.session->response = 0; p.session->response_off = 0;
    p.postpump = 3; p.control_on_empty = 1; p.partial = 0; p.block_control = blocked;
    PostPumpDone done = {0};
    KlHttpClient *client = kl_http_client_start_pooled(&pool, &ev, &alloc, &cfg, "POST", "https://127.0.0.1/", NULL, 0, "hello!", 6, postpump_done, &done);
    ASSERT_TRUE(client != NULL);
    p.post_client = client;
    for (int i = 0; i < 10000 && !done.done; ++i) kl_event_ctx_run(&ev, 16, 5);
    fprintf(stderr, "COMPLETION_FENCE done=%d status=%d error=%d generated=%d transmitted=%d idle=%d watchers=%d blocked=%d control_attempts=%d destroyed=%d shutdowns=%d\n", done.done, done.status, done.error, p.generated_control, p.extra_wire, kl_http_client_pool_idle_count(&pool), ev.watchers != NULL, blocked, p.control_attempts, p.destroyed, p.shutdowns);
    EXPECT_EQ(done.done, 1); EXPECT_EQ(done.status, 200); EXPECT_EQ(done.error, KL_ERR_NONE);
    EXPECT_EQ(p.generated_control, 1);
    if (blocked) EXPECT_EQ(p.extra_wire, 0);
    /* Disposition can be a bounded flush or explicit nonreusability. */
    EXPECT_TRUE(p.extra_wire || kl_http_client_pool_idle_count(&pool) == 0);
    p.post_client = NULL;
    kl_http_client_free(client); kl_http_client_pool_free(&pool); kl_event_ctx_free(&ev);
    EXPECT_EQ(p.destroyed, 1); EXPECT_EQ(p.closes, 1);
}

UTEST(completion_fence, known_control_output_is_not_silently_pooled) { exercise_completion_fence(utest_result, 0); }
UTEST(completion_fence, blocked_control_output_is_retired_without_claiming_transmission) { exercise_completion_fence(utest_result, 1); }

UTEST(tls_io_observer, managed_transport_observes_owned_output_without_inner_socket_hook) { exercise_duplex(utest_result, 0, 0, 0, 9, 0); }

static KlIoStatus copied_name_status(void *ctx) { (void)ctx; return KL_IO_WOULD_BLOCK; }
UTEST(tls_io_observer, copied_descriptive_name_is_not_private_context_identity) {
    /* A legitimate external decorator may copy a descriptive name. Its context
     * is not a KlTlsIoObservation, and must never be treated as one. */
    unsigned char *context = malloc(1);
    ASSERT_TRUE(context != NULL); *context = 73;
    const KlSocketOps ops = { .name = kl_internal_tls_observer_identity, .io_status = copied_name_status };
    const KlSocketProvider provider = { .ops = &ops, .context = context };
    kl_internal_tls_observer_pending_output(&provider);
    EXPECT_EQ(*context, 73); free(context);
}

UTEST(tls_io_observer, public_rebinding_copied_name_keeps_external_context_opaque) { exercise_duplex(utest_result, 0, 0, 0, 10, 0); }

UTEST(tls_io_observer, legitimate_external_rebinding_retires_before_framework_reconnect) { exercise_duplex(utest_result, 0, 0, 0, 11, 0); }

typedef struct { DuplexPeer *peer; int sends, receives; } ReboundRoute;
static kl_ssize_t rebound_send(void *ctx, KlSocketHandle fd, const void *buf, size_t n) {
    ReboundRoute *r = ctx; ++r->sends; return dp_send(r->peer, fd, buf, n);
}
static kl_ssize_t rebound_recv(void *ctx, KlSocketHandle fd, void *buf, size_t n) {
    ReboundRoute *r = ctx; ++r->receives; return dp_recv(r->peer, fd, buf, n);
}
static void exercise_rebound_gate(int *utest_result, int mode) {
    DuplexPeer p = { .pair = {-1, -1}, .partial = 3 };
    KlSocketProvider sockets = { .ops = &dp_ops, .context = &p, .capabilities = KL_SOCK_CAP_NATIVE_FD };
    ReboundRoute route = { .peer = &p };
    KlSocketOps rebound_ops = { .send = rebound_send, .recv = rebound_recv, .io_status = dp_status };
    /* Only send/recv are reached while this external binding is selected. */
    const KlSocketProvider rebound = { .ops = &rebound_ops, .context = &route, .capabilities = KL_SOCK_CAP_NATIVE_FD };
    KlTlsConfig tls = { .ctx = (KlTlsCtx *)&p, .factory = dt_factory };
    KlHttpClientConfig cfg = { .tls = &tls, .sockets = &sockets, .timeout_ms = 25 };
    KlAllocator alloc = kl_allocator_default(); KlHttpClientPool pool;
    ASSERT_EQ(kl_http_client_pool_init(&pool, NULL, &alloc, NULL), 0);
    KlHttpClientResponse response = {0};
    ASSERT_EQ(kl_http_client_request_pooled(&pool, &alloc, &cfg, "POST", "https://127.0.0.1/", NULL, 0, "hello!", 6, &response), 0);
    kl_http_client_response_free(&response);
    KlHttpClientPoolConn conn;
    ASSERT_EQ(kl_internal_http_client_pool_acquire_sp(&pool, &sockets, "127.0.0.1", 443, &tls, NULL, 0, &conn), 0);
    conn.tls->set_socket_provider(conn.tls, &rebound);
    char byte;
    EXPECT_EQ(conn.tls->read(conn.tls, conn.fd, &byte, 1), (kl_ssize_t)0);
    EXPECT_EQ(route.receives, 1);
    conn.tls->set_socket_provider(conn.tls, &sockets);
    EXPECT_FALSE(kl_internal_tls_observer_reusable(conn.tls, &sockets));
    p.abandon_at = p.session->operations + 1;
    if (mode == 3) {
        /* Mismatched metadata is a distinct lookup miss, not proof of failed
         * progress or of the legitimate original-key rebind retirement. */
        EXPECT_EQ(kl_internal_http_client_pool_release_sp(&pool, &rebound, &conn, "127.0.0.1", 443, &tls, NULL, 0), 0);
        KlHttpClientPoolConn miss;
        EXPECT_EQ(kl_internal_http_client_pool_acquire_sp(&pool, &sockets, "127.0.0.1", 443, &tls, NULL, 0, &miss), 1);
        EXPECT_EQ(kl_internal_http_client_pool_acquire_sp(&pool, &rebound, "127.0.0.1", 443, &tls, NULL, 0, &conn), 0);
        conn.tls->destroy(conn.tls); conn.tls = NULL;
        kl_internal_http_client_pool_discard_sp(&sockets, &conn);
    } else {
        EXPECT_EQ(kl_internal_http_client_pool_release_sp(&pool, &sockets, &conn, "127.0.0.1", 443, &tls, NULL, 0), 0);
        int before_writes = p.write_calls, before_handshakes = p.handshake_calls;
        p.reject_hostname = mode == 1;
        p.restart_handshake = p.hold_handshake = mode == 2;
        uint64_t before = kl_monotonic_ms();
        int result = kl_http_client_request_pooled(&pool, &alloc, &cfg, "POST", "https://127.0.0.1/", NULL, 0, "hello!", 6, &response);
        uint64_t elapsed = kl_monotonic_ms() - before;
        EXPECT_EQ(p.hostname_calls, 2);
        EXPECT_EQ(p.sockets, 2);
        EXPECT_EQ(p.abandon_advances, 0); /* no provider operation on retired session */
        if (mode) {
            EXPECT_EQ(result, -1); EXPECT_EQ(p.write_calls, before_writes);
            EXPECT_EQ(response.error, mode == 2 ? KL_ERR_TIMEOUT : KL_ERR_TLS_HANDSHAKE);
            EXPECT_EQ(p.destroyed, 2); EXPECT_EQ(p.closes, 2);
            if (mode == 2) { EXPECT_TRUE(elapsed >= 20 && elapsed < 250); EXPECT_TRUE(p.handshake_calls > before_handshakes); }
        } else {
            EXPECT_EQ(result, 0); EXPECT_EQ(response.status, 200);
            EXPECT_EQ(p.destroyed, 1); EXPECT_EQ(p.closes, 1);
            EXPECT_TRUE(p.handshake_calls > before_handshakes);
        }
        fprintf(stderr, "REBIND_GATE mode=%d result=%d error=%d elapsed_ms=%llu hostname_checks=%d sockets=%d retired_advances=%d\n", mode, result, response.error, (unsigned long long)elapsed, p.hostname_calls, p.sockets, p.abandon_advances);
        kl_http_client_response_free(&response);
    }
    kl_http_client_pool_free(&pool);
    EXPECT_EQ(p.destroyed, mode == 3 ? 1 : 2);
    EXPECT_EQ(p.closes, mode == 3 ? 1 : 2);
}
UTEST(rebind_contract, correct_metadata_retires_and_reconnects) { exercise_rebound_gate(utest_result, 0); }
UTEST(rebind_contract, fresh_hostname_check_failure_sends_no_request_bytes) { exercise_rebound_gate(utest_result, 1); }
UTEST(rebind_contract, fresh_handshake_obeys_request_deadline) { exercise_rebound_gate(utest_result, 2); }
UTEST(rebind_contract, mismatched_metadata_is_a_separate_provider_key_miss) { exercise_rebound_gate(utest_result, 3); }

/* A one-byte output BIO blocks a two-byte control flight at the second byte.
 * No write is pending, no read buffer is borrowed, and read retry is valid once
 * drain_output frees the BIO. The application record was fed by real SPI input. */
static void exercise_read_output_gate(int *utest_result, int capacity, int kick, int query_pending) {
    DuplexPeer p = { .pair = {-1,-1}, .output_capacity = capacity };
    KlSocketProvider sockets = { .ops = &dp_ops, .context = &p, .capabilities = KL_SOCK_CAP_NATIVE_FD };
    KlTlsConfig tls = { .ctx = (KlTlsCtx *)&p, .factory = dt_factory };
    KlHttpClientConfig cfg = { .tls = &tls, .sockets = &sockets, .timeout_ms = 80 };
    KlAllocator alloc = kl_allocator_default(); KlEventCtx ev;
    ASSERT_EQ(kl_event_ctx_init(&ev, &alloc), 0); if (dp_fixture_unsupported(&ev, &sockets, "read_output_gate"))
        UTEST_SKIP("synchronous scripted SPI does not implement completion submission");
    ev.sockets = &sockets;
    KlHttpClientPool pool; ASSERT_EQ(kl_http_client_pool_init(&pool, NULL, &alloc, &ev), 0);
    KlHttpClientResponse warm = {0};
    ASSERT_EQ(kl_http_client_request_pooled(&pool, &alloc, &cfg, "POST", "https://127.0.0.1/", NULL, 0, "hello?", 6, &warm), 0);
    ASSERT_EQ(warm.status, 200); ASSERT_EQ(kl_http_client_pool_idle_count(&pool), 1);
    kl_http_client_response_free(&warm);
    p.request_len = 0; p.request[0] = 0; p.session->response = 0; p.session->response_off = 0;
    p.read_output_gate = 1; p.postpump = 3; p.partial = 0;
    PostPumpDone d = {0};
    KlHttpClient *client = kl_http_client_start_pooled(&pool, &ev, &alloc, &cfg, "POST", "https://127.0.0.1/", NULL, 0, "hello?", 6, postpump_done, &d);
    ASSERT_TRUE(client != NULL); p.post_client = client;
    for (int i=0; i<ev.timer_count; ++i) if (ev.timers[i].id==client->deadline_timer) {
        d.original_deadline=ev.timers[i].cb; d.original_deadline_ud=ev.timers[i].user_data;
        ev.timers[i].cb=postpump_deadline; ev.timers[i].user_data=&d;
    }
    ASSERT_TRUE(d.original_deadline != NULL);
    int snapshot=0, queried=0;
    for (int i=0; i<100 && !d.done; ++i) {
        kl_event_ctx_run(&ev,16,5);
        if (!d.done && p.gate_stage==2 && !snapshot) {
            KlWatcher *watch=ev.watchers; while(watch && watch->fd!=client->fd) watch=watch->next;
            char byte; kl_ssize_t remaining=kl_sockdef_recv_peek(client->fd,&byte,1);
            fprintf(stderr, "STRANDED cap=%d stage=%d K=%d J=%d inner_reads=%d mask=%d recv_timer=%lld deadline_timer=%lld OSremaining=%lld NONE=%d IO=%d TIMEOUT=%d\n", capacity,p.gate_stage,p.sent_k,p.sent_j,p.gate_reads,watch?watch->mask:0,(long long)client->recv_timer,(long long)client->deadline_timer,(long long)remaining,KL_ERR_NONE,KL_ERR_IO,KL_ERR_TIMEOUT);
            EXPECT_EQ(p.sent_k,1); EXPECT_EQ(p.sent_j,0); EXPECT_EQ(p.session->pending_write,0);
            EXPECT_TRUE(watch && watch->mask==KL_EVENT_READ); EXPECT_EQ(remaining,(kl_ssize_t)-1);
            EXPECT_EQ(client->recv_timer,(int64_t)-1); EXPECT_TRUE(client->deadline_timer>=0);
            if (query_pending) {
                size_t ready=client->tls->pending(client->tls); queried=1;
                fprintf(stderr,"DIAGNOSTIC outer pending=%zu after final control drained\n",ready);
                EXPECT_TRUE(ready>0);
            }
            if (kick) EXPECT_EQ(kl_sockdef_send(p.pair[1],"X",1),(kl_ssize_t)1);
            snapshot=1;
        }
    }
    fprintf(stderr,"RESULT cap=%d kick=%d query=%d done=%d error=%d status=%d deadline_fired=%d K=%d J=%d reads=%d delivered=%d\n",capacity,kick,queried,d.done,d.error,d.status,d.deadline_fired,p.sent_k,p.sent_j,p.gate_reads,p.delivered);
    EXPECT_EQ(d.done,1); if(d.error!=KL_ERR_NONE) {EXPECT_EQ(d.error,KL_ERR_TIMEOUT); EXPECT_EQ(d.deadline_fired,1);}
    EXPECT_EQ(d.error,KL_ERR_NONE); EXPECT_EQ(d.status,200); EXPECT_EQ(p.delivered,2);
    EXPECT_EQ(p.bad_read,0); EXPECT_EQ(p.sockets,1);
    p.post_client=NULL; kl_http_client_free(client); kl_http_client_pool_free(&pool); kl_event_ctx_free(&ev);
    EXPECT_EQ(p.destroyed,1); EXPECT_EQ(p.closes,1);
}
UTEST(read_output_gate, fully_drained_small_flight_retains_read_continuation) { exercise_read_output_gate(utest_result,1,0,0); }
UTEST(read_output_gate, extra_input_notification_unstrands_read_continuation) { exercise_read_output_gate(utest_result,1,1,0); }
UTEST(read_output_gate, fitting_control_flight_completes_in_one_provider_read) { exercise_read_output_gate(utest_result,2,0,0); }
UTEST(read_output_gate, pending_exposes_ready_plaintext_but_no_continuation_owns_it) { exercise_read_output_gate(utest_result,1,0,1); }

typedef struct {
    DuplexPeer *peer; KlEventCtx *ev; RawPoolAllocator *accounting; KlHttpClient *client;
    int cancelled, saw_pending_continuation, fault_requested, bad, fair_calls, fair_before_response, fair_last_output, fair_max_output;
    int fair_pair[2];
} ReadOutputLifecycle;
static void gate_noop(void *ctx) { (void)ctx; }
static void gate_timer_fault(void *ctx) {
    ReadOutputLifecycle *f = ctx;
    while (f->ev->timer_count < f->ev->timer_cap)
        if (kl_timer_add(f->ev, 60000, gate_noop, NULL) < 0) { f->bad = 1; return; }
    f->accounting->fail_next = 1; f->fault_requested = 1;
}
static void gate_cancel(void *ctx) {
    ReadOutputLifecycle *f = ctx; f->cancelled = 1;
    f->saw_pending_continuation = f->client->recv_timer >= 0;
    kl_http_client_cancel(f->client);
}
static void gate_arm_cancel(void *ctx) {
    ReadOutputLifecycle *f = ctx;
    if (kl_timer_add(f->ev, 0, gate_cancel, f) < 0) f->bad = 1;
}
static void gate_fair(KlSocketHandle fd, KlEventMask ready, void *ctx) {
    ReadOutputLifecycle *f = ctx; char byte; (void)ready;
    if (kl_sockdef_recv(fd, &byte, 1) != 1) { f->bad = 1; return; }
    ++f->fair_calls;
    if (f->peer->delivered == 1) ++f->fair_before_response;
    int output = f->peer->sent_k + f->peer->sent_j;
    int delta = output - f->fair_last_output;
    if (delta > f->fair_max_output) f->fair_max_output = delta;
    f->fair_last_output = output;
    if (f->fair_calls < 8 && kl_sockdef_send(f->fair_pair[1], "F", 1) != 1) f->bad = 1;
}
static void exercise_read_output_lifecycle(int *utest_result, int mode) {
    DuplexPeer p = { .pair = {-1,-1}, .output_capacity = 1 };
    KlSocketProvider sockets = { .ops = &dp_ops, .context = &p, .capabilities = KL_SOCK_CAP_NATIVE_FD };
    KlTlsConfig tls = { .ctx = (KlTlsCtx *)&p, .factory = dt_factory };
    KlHttpClientConfig cfg = { .tls = &tls, .sockets = &sockets, .timeout_ms = 80 };
    RawPoolAllocator accounting = { .base = kl_allocator_default() };
    KlAllocator alloc = { raw_pool_malloc, raw_pool_realloc, raw_pool_free, &accounting };
    KlEventCtx ev; ASSERT_EQ(kl_event_ctx_init(&ev, &alloc), 0); if (dp_fixture_unsupported(&ev, &sockets, "read_output_lifecycle"))
        UTEST_SKIP("synchronous scripted SPI does not implement completion submission");
    ev.sockets = &sockets;
    KlHttpClientPool pool; ASSERT_EQ(kl_http_client_pool_init(&pool, NULL, &alloc, &ev), 0);
    KlHttpClientResponse warm = {0};
    ASSERT_EQ(kl_http_client_request_pooled(&pool, &alloc, &cfg, "POST", "https://127.0.0.1/", NULL, 0, "hello?", 6, &warm), 0);
    ASSERT_EQ(warm.status, 200); ASSERT_EQ(kl_http_client_pool_idle_count(&pool), 1);
    kl_http_client_response_free(&warm);
    p.request_len = 0; p.request[0] = 0; p.session->response = 0; p.session->response_off = 0;
    p.read_output_gate = 1; p.postpump = 3; p.gate_quiet = mode == 1; p.gate_flight = mode == 0 ? 64 : 2;
    ReadOutputLifecycle f = { .peer = &p, .ev = &ev, .accounting = &accounting, .fair_pair = {-1,-1} };
    if (mode == 0) {
        ASSERT_EQ(kl_test_socketpair(f.fair_pair), 0);
        ASSERT_EQ(kl_test_set_nonblock(f.fair_pair[0]), 0);
        ASSERT_EQ(kl_watcher_add(&ev, f.fair_pair[0], KL_EVENT_READ, gate_fair, &f), 0);
        ASSERT_EQ(kl_sockdef_send(f.fair_pair[1], "F", 1), (kl_ssize_t)1);
    }
    if (mode == 2 || mode == 3) { p.gate_hook = mode == 2 ? gate_arm_cancel : gate_timer_fault; p.gate_hook_ctx = &f; }
    PostPumpDone d = {0};
    KlHttpClient *client = kl_http_client_start_pooled(&pool, &ev, &alloc, &cfg, "POST", "https://127.0.0.1/", NULL, 0, "hello?", 6, postpump_done, &d);
    ASSERT_TRUE(client != NULL); p.post_client = client; f.client = client;
    for (int i=0; i<ev.timer_count; ++i) if(ev.timers[i].id==client->deadline_timer) {
        d.original_deadline=ev.timers[i].cb; d.original_deadline_ud=ev.timers[i].user_data;
        ev.timers[i].cb=postpump_deadline; ev.timers[i].user_data=&d;
    }
    ASSERT_TRUE(d.original_deadline != NULL);
    for (int i=0; i<200 && !d.done && !f.cancelled; ++i) kl_event_ctx_run(&ev,16,5);
    int reads = p.gate_reads;
    if (mode == 0) {
        EXPECT_EQ(d.done,1); EXPECT_EQ(d.error,KL_ERR_NONE); EXPECT_EQ(d.status,200);
        EXPECT_EQ(p.sent_k+p.sent_j,64); EXPECT_EQ(f.fair_calls,8); EXPECT_EQ(f.fair_before_response,8);
        EXPECT_EQ(d.deadline_fired,0);
    } else if (mode == 1) {
        EXPECT_EQ(d.done,1); EXPECT_EQ(d.error,KL_ERR_TIMEOUT); EXPECT_EQ(d.deadline_fired,1);
        EXPECT_EQ(p.gate_reads,2); EXPECT_EQ(p.sent_k+p.sent_j,0);
    } else if (mode == 2) {
        EXPECT_EQ(f.cancelled,1); EXPECT_EQ(f.saw_pending_continuation,1);
        EXPECT_EQ(kl_http_client_last_error(client),KL_ERR_IO);
        EXPECT_EQ(d.done,0); EXPECT_EQ(d.deadline_fired,0);
        EXPECT_EQ(client->recv_timer,(int64_t)-1); EXPECT_EQ(p.gate_reads,2);
    } else {
        EXPECT_EQ(f.fault_requested,1); EXPECT_EQ(accounting.fail_next,0);
        EXPECT_EQ(d.done,1); EXPECT_EQ(d.error,KL_ERR_ALLOC); EXPECT_EQ(d.deadline_fired,0);
        EXPECT_EQ(client->recv_timer,(int64_t)-1); EXPECT_EQ(p.gate_reads,2);
    }
    EXPECT_EQ(f.bad,0); EXPECT_EQ(p.bad_read,0);
    fprintf(stderr,"LIFECYCLE mode=%d done=%d error=%d fired=%d cancelled=%d pending_at_cancel=%d fault=%d reads=%d K=%d J=%d fair=%d before_response=%d max_output_between_fair=%d\n", mode,d.done,d.error,d.deadline_fired,f.cancelled,f.saw_pending_continuation,f.fault_requested,reads,p.sent_k,p.sent_j,f.fair_calls,f.fair_before_response,f.fair_max_output);
    if (f.fair_pair[0]>=0) { kl_watcher_del(&ev,f.fair_pair[0]); kl_test_closesock(f.fair_pair[0]); kl_test_closesock(f.fair_pair[1]); }
    p.post_client=NULL; kl_http_client_free(client); kl_http_client_pool_free(&pool);
    for (int i=0;i<2;++i) kl_event_ctx_run(&ev,16,0); /* cancelled continuation cannot reach freed client */
    EXPECT_EQ(p.gate_reads,reads); kl_event_ctx_free(&ev);
    EXPECT_EQ(p.destroyed,1); EXPECT_EQ(p.closes,1); EXPECT_EQ(accounting.live,0);
}
UTEST(read_output_lifecycle, finite_control_flights_yield_to_an_unrelated_ready_watcher) { exercise_read_output_lifecycle(utest_result,0); }
UTEST(read_output_lifecycle, no_output_zero_waits_quietly_for_original_deadline) { exercise_read_output_lifecycle(utest_result,1); }
UTEST(read_output_lifecycle, cancellation_retires_the_scheduled_read_continuation) { exercise_read_output_lifecycle(utest_result,2); }
UTEST(read_output_lifecycle, continuation_timer_allocation_failure_is_terminal) { exercise_read_output_lifecycle(utest_result,3); }
UTEST(read_output_lifecycle, synchronous_exchange_already_owns_output_progress) {
    DuplexPeer p = { .pair = {-1,-1}, .output_capacity = 1 };
    KlSocketProvider sockets = { .ops = &dp_ops, .context = &p, .capabilities = KL_SOCK_CAP_NATIVE_FD };
    KlTlsConfig tls = { .ctx = (KlTlsCtx *)&p, .factory = dt_factory };
    KlHttpClientConfig cfg = { .tls = &tls, .sockets = &sockets, .timeout_ms = 80 };
    KlAllocator alloc=kl_allocator_default(); KlHttpClientPool pool;
    ASSERT_EQ(kl_http_client_pool_init(&pool,NULL,&alloc,NULL),0);
    KlHttpClientResponse response={0};
    ASSERT_EQ(kl_http_client_request_pooled(&pool,&alloc,&cfg,"POST","https://127.0.0.1/",NULL,0,"hello?",6,&response),0);
    kl_http_client_response_free(&response);
    p.request_len=0; p.request[0]=0; p.session->response=0; p.session->response_off=0;
    p.read_output_gate=1; p.postpump=3; p.gate_sync=1;
    EXPECT_EQ(kl_http_client_request_pooled(&pool,&alloc,&cfg,"POST","https://127.0.0.1/",NULL,0,"hello?",6,&response),0);
    EXPECT_EQ(response.status,200); EXPECT_EQ(p.sent_k,1); EXPECT_EQ(p.sent_j,1); EXPECT_EQ(p.delivered,2);
    fprintf(stderr,"SYNC gate status=%d error=%d reads=%d K=%d J=%d\n",response.status,response.error,p.gate_reads,p.sent_k,p.sent_j);
    kl_http_client_response_free(&response); kl_http_client_pool_free(&pool);
    EXPECT_EQ(p.destroyed,1); EXPECT_EQ(p.closes,1); EXPECT_EQ(p.bad_read,0);
}

UTEST(observer_allocation, second_allocation_after_raw_sync_adoption_retires_once) { exercise_raw_pool(utest_result, 0, 2); }

UTEST(observer_allocation, sync_allocation_failure_during_observer_rehome_keeps_facade_alive) { exercise_raw_pool(utest_result, 0, 3); }

/* A third-party transport can configure its borrowed route before handshake
 * while treating a different post-authentication route as an error. Repeating
 * the same route remains idempotent. Public raw pool admission must not add a
 * new requirement that such a session can be rebound after authentication. */
static KlTls *strict_pool_factory(KlTlsCtx *ctx, KlAllocator *alloc) {
    DuplexPeer *p = (DuplexPeer *)ctx;
    ++p->factory_calls;
    p->ticket = 1; /* This control does not request opposite-direction write retries. */
    if (p->factory_mode == 3) return NULL;
    KlTls *tls = dt_factory(ctx, alloc);
    if (tls && p->factory_mode == 4)
        ((RawPoolAllocator *)alloc->ctx)->fail_next = 1;
    return tls;
}
static void exercise_raw_async_policy(int *utest_result, int mode) {
    DuplexPeer p = { .pair = {-1,-1}, .partial = 3, .raw_signals = 1, .strict_setter = 1, .ticket = 1 };
    KlSocketProvider sockets = { .ops = &dp_ops, .context = &p, .capabilities = KL_SOCK_CAP_NATIVE_FD };
    RawPoolAllocator accounting = { .base = kl_allocator_default() };
    KlAllocator alloc = { raw_pool_malloc, raw_pool_realloc, raw_pool_free, &accounting };
    KlTlsConfig tls = { .ctx = (KlTlsCtx *)&p, .factory = strict_pool_factory };
    KlHttpClientConfig cfg = { .tls = &tls, .sockets = &sockets, .timeout_ms = 25 };
    KlEventCtx ev; ASSERT_EQ(kl_event_ctx_init(&ev,&alloc),0); if (dp_fixture_unsupported(&ev, &sockets, "raw_async_policy"))
        UTEST_SKIP("synchronous scripted SPI does not implement completion submission");
    ev.sockets=&sockets;
    KlHttpClientPool pool; ASSERT_EQ(kl_http_client_pool_init(&pool,NULL,&alloc,&ev),0);
    KlHttpClientPoolConn conn = { .fd = dp_socket(&p,0,0,0), .tls = dt_factory(tls.ctx,&alloc) };
    ASSERT_TRUE(kl_handle_valid(conn.fd) && conn.tls);
    conn.tls->set_socket_provider(conn.tls,&sockets);
    ASSERT_EQ(conn.tls->handshake(conn.tls,conn.fd),KL_TLS_OK);
    conn.tls->set_socket_provider(conn.tls,&sockets); /* same-pointer idempotence */
    ASSERT_EQ(p.late_bindings,0);
    if (mode == 5) conn.tls->set_socket_provider = NULL;
    p.probe_destroy_spi=1;
    if (mode != 5) p.abandon_at=p.session->operations+1;
    ASSERT_EQ(kl_http_client_pool_release_tls(&pool,&conn,"127.0.0.1",443,&tls,NULL,0),0);
    p.factory_mode=mode;
    p.reject_hostname=mode == 1;
    p.restart_handshake=p.hold_handshake=mode == 2;
    PostPumpDone done={0};
    uint64_t before=kl_monotonic_ms();
    KlHttpClient *client=kl_http_client_start_pooled(&pool,&ev,&alloc,&cfg,"POST","https://127.0.0.1/",NULL,0,"hello?",6,postpump_done,&done);
    ASSERT_TRUE(client != NULL);
    EXPECT_GE(p.destroyed,mode == 5 ? 0 : 1);
    EXPECT_EQ(p.shutdowns,0); /* unknown raw retry state: destroy, never shutdown */
    int64_t deadline=client->deadline_timer;
    if(client->state != KL_HTTP_CLIENT_DONE && client->done_timer < 0) EXPECT_TRUE(deadline >= 0);
    else EXPECT_TRUE(client->done_timer >= 0 || done.done);
    for(int i=0;i<100 && !done.done;i++) {
        if(client->state != KL_HTTP_CLIENT_DONE && client->done_timer < 0) EXPECT_EQ(client->deadline_timer,deadline);
        kl_event_ctx_run(&ev,16,5);
    }
    EXPECT_EQ(done.done,1);
    EXPECT_EQ(p.late_bindings,0);
    EXPECT_EQ(p.abandon_advances,0);
    EXPECT_EQ(p.factory_calls,mode == 5 ? 0 : 1);
    EXPECT_EQ(p.sockets,mode == 5 ? 1 : 2);
    if (mode == 0 || mode == 5) {
        EXPECT_EQ(done.status,200); EXPECT_EQ(done.error,KL_ERR_NONE); EXPECT_EQ(p.delivered,1);
    } else {
        EXPECT_EQ(done.status,0);
        EXPECT_EQ(done.error,mode == 2 ? KL_ERR_TIMEOUT : KL_ERR_TLS_INIT);
        EXPECT_EQ(p.request_len,(size_t)0);
        EXPECT_EQ(kl_http_client_pool_idle_count(&pool),0);
    }
    if(mode == 2) { EXPECT_GE(kl_monotonic_ms()-before,(uint64_t)25); EXPECT_LT(kl_monotonic_ms()-before,(uint64_t)500); }
    if(mode == 4) EXPECT_EQ(accounting.fail_next,0);
    fprintf(stderr,"RAW_ASYNC_POLICY mode=%d status=%d error=%d factories=%d sockets=%d late=%d old_advanced=%d handshakes=%d deadline=%lld elapsed=%llu\n",mode,done.status,done.error,p.factory_calls,p.sockets,p.late_bindings,p.abandon_advances,p.handshake_calls,(long long)deadline,(unsigned long long)(kl_monotonic_ms()-before));
    kl_http_client_free(client);kl_http_client_pool_free(&pool);kl_event_ctx_free(&ev);
    EXPECT_EQ(p.destroyed,mode == 3 ? 1 : mode == 5 ? 1 : 2);
    EXPECT_EQ(p.closes,mode == 5 ? 1 : 2);
    EXPECT_EQ(p.destroy_spi_checks,mode == 4 ? 1 : p.destroyed);
    EXPECT_EQ(accounting.live,0);
}
UTEST(raw_async_policy, strict_raw_setter_reconnects_before_new_handshake) { exercise_raw_async_policy(utest_result,0); }
UTEST(raw_async_policy, fresh_hostname_failure_does_not_promote_old_session) { exercise_raw_async_policy(utest_result,1); }
UTEST(raw_async_policy, fresh_handshake_keeps_original_request_deadline) { exercise_raw_async_policy(utest_result,2); }
UTEST(raw_async_policy, fresh_factory_failure_retires_old_session_once) { exercise_raw_async_policy(utest_result,3); }
UTEST(raw_async_policy, fresh_observer_allocation_failure_keeps_spi_alive) { exercise_raw_async_policy(utest_result,4); }
UTEST(raw_async_policy, raw_provider_without_setter_preserves_legacy_reuse) { exercise_raw_async_policy(utest_result,5); }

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
static int credit_hostname(KlTls *self, const char *name) {
    (void)self;
    return strcmp(name, "127.0.0.1");
}
static KlTls *credit_factory(KlTlsCtx *ctx, KlAllocator *a) {
    InputCreditTls *t = kl_malloc(a, sizeof(*t));
    if (!t) return NULL;
    memset(t, 0, sizeof(*t)); t->alloc = *a; t->peer = (InputCreditPeer *)ctx;
    t->base = (KlTls){ .handshake = credit_handshake, .read = credit_read, .write = credit_write,
        .shutdown = credit_shutdown, .pending = dt_pending, .reset = credit_reset,
        .destroy = credit_destroy, .feed_input = credit_feed, .drain_output = credit_drain,
        .set_socket_provider = credit_sockets, .set_hostname = credit_hostname };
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
