/* Real default-backend transport; scripted buffered TLS, not cryptographic interoperability. */
#include "utest.h"
#include <keel/keel.h>
#include <keel/wakeup.h>
#include "net_compat.h"
#include "platform_thread.h"
#include "platform_socket.h"
#include "socket.h"
#include "event_caps.h"
#include "kl_atomic.h"
#include <stdio.h>
#include <string.h>

#ifndef KEEL_NO_COMPLETION
#include "http_conn_internal.h" /* read-only snapshots, never synthetic completions */

enum { NB_FLIGHTS, NB_RECV_TIMEOUT, NB_SEND_TIMEOUT, NB_PROXY_TIMEOUT };
#define NB_FLIGHT ((size_t)65537)
#define NB_HELD_FLIGHT ((size_t)2 * 1024 * 1024)

typedef struct NbProbe NbProbe;
typedef struct {
    KlTls base;
    KlAllocator alloc;
    NbProbe *probe;
    const KlSocketProvider *sockets;
    int id, active, memory, hello, permission, stage, authenticated;
    size_t cipher_left, input_len, output_len, output_off;
    unsigned char input[4096], output[4096];
} NbTls;
KL_STATIC_ASSERT_ALLOC_ALIGN(NbTls);
struct NbProbe {
    KlHttpServer server;
    KlAllocator raw, alloc;
    KlTlsConfig tls;
    KlWakeup start, terminal;
    KlPlatThread peer;
    int peer_done;
    KlSocketHandle client;
    int mode, initialized, thread_started, bad, peer_bad, watchdog, run_rc;
    int created, destroyed, live, active_id, active_destroyed, resets, shutdowns;
    int handler_calls, handshake_calls, handshake_success, handshake_inputs;
    int protocol_after_terminal, read_before_auth, raw_drain_after_terminal;
    int saw_active, saw_recv, saw_send, saw_closing, saw_handshake, saw_proxy, max_ops, reset_ops;
    int server_sndbuf, client_rcvbuf, peer_eof, flight_stage;
    unsigned event_caps, previous_generation;
    uint64_t socket_caps;
    int reset_snapshot_valid;
    const char *provider_name;
    uint64_t start_ms, deadline_ms, reset_ms, previous_sent, confirmed;
    size_t bytes, generated, drained, app_accepted, app_drained, peer_bytes;
    size_t previous_post, short_intervals, peak_queue, abandoned;
    int previous_inflight;
    unsigned char response[512];
    size_t response_len;
};

static void *nb_malloc(void *v, size_t n) {
    NbProbe *p = v; void *m = kl_malloc(&p->raw, n);
    if (m) { p->live++; p->bytes += n; } return m;
}
static void *nb_realloc(void *v, void *m, size_t old, size_t n) {
    NbProbe *p = v; void *r = kl_realloc(&p->raw, m, old, n);
    if (r) { if (!m) p->live++; p->bytes = p->bytes - (m ? old : 0) + n; } return r;
}
static void nb_free(void *v, void *m, size_t n) {
    NbProbe *p = v; if (m) { p->live--; p->bytes -= n; } kl_free(&p->raw, m, n);
}
static const KlHttpConn *nb_connection(NbTls *t) {
    KlHttpConnPool *pool = &t->probe->server.pool;
    for (int i = 0; i < pool->capacity; i++)
        if (pool->conns[i].tls == &t->base)
            return &pool->conns[i];
    return NULL;
}
static void nb_activate(NbTls *t) {
    NbProbe *p = t->probe;
    const KlHttpConn *c = nb_connection(t);
    if (!c || !kl_handle_valid(c->stream.fd)) return;
    if (!p->deadline_ms && !c->hdr_start_ms) p->bad = 24;
    t->active = 1; p->active_id = t->id;
    if (!p->deadline_ms) p->deadline_ms = c->hdr_start_ms + (uint64_t)p->server.config.header_timeout_ms;
}
static void nb_operation(NbTls *t) {
    nb_activate(t);
    if (t->probe->saw_closing || (t->probe->resets && t->probe->mode != NB_FLIGHTS))
        t->probe->protocol_after_terminal++;
}
static int nb_buffers(KlSocketHandle handle, int option, int wanted, int *effective) {
#ifdef _WIN32
    SOCKET fd = (SOCKET)handle; int n = (int)sizeof(*effective);
    if (setsockopt(fd, SOL_SOCKET, option, (const char *)&wanted, sizeof wanted)) return -1;
    return getsockopt(fd, SOL_SOCKET, option, (char *)effective, &n);
#else
    int fd = (int)handle; socklen_t n = sizeof(*effective);
    if ((KlSocketHandle)fd != handle || setsockopt(fd, SOL_SOCKET, option, &wanted, sizeof wanted)) return -1;
    return getsockopt(fd, SOL_SOCKET, option, effective, &n);
#endif
}
static KlTlsResult nb_handshake(KlTls *self, KlSocketHandle fd) {
    NbTls *t = (NbTls *)self; NbProbe *p = t->probe; nb_operation(t); p->handshake_calls++;
    if (!t->memory) return KL_TLS_ERROR;
    if (!p->server_sndbuf && nb_buffers(fd, SO_SNDBUF, 2048, &p->server_sndbuf)) {
        p->bad = 20; return KL_TLS_ERROR;
    }
    if (!t->hello) return KL_TLS_WANT_READ;
    if (t->cipher_left) return KL_TLS_WANT_WRITE;
    if (p->mode == NB_FLIGHTS && t->stage < 2) {
        t->stage++; p->flight_stage = t->stage;
        t->cipher_left = NB_FLIGHT; p->generated += NB_FLIGHT;
        return KL_TLS_WANT_WRITE;
    }
    if (p->mode == NB_SEND_TIMEOUT) {
        if (!t->stage) {
            t->stage = 1; p->flight_stage = 1;
            t->cipher_left = NB_HELD_FLIGHT; p->generated += NB_HELD_FLIGHT;
            return KL_TLS_WANT_WRITE;
        }
        if (!t->permission) return KL_TLS_WANT_READ;
    }
    t->authenticated = 1; p->handshake_success++;
    return KL_TLS_OK;
}
static int nb_feed(KlTls *self, const void *buf, size_t n) {
    NbTls *t = (NbTls *)self;
    if (!buf && !n) { t->memory = 1; return 0; }
    if (!buf) return -1;
    nb_operation(t);
    const unsigned char *b = buf;
    if (!t->authenticated) t->probe->handshake_inputs++;
    /* A finite partial hello keeps an actual provider WANT_READ outstanding. */
    if (!t->hello && n && t->probe->mode == NB_RECV_TIMEOUT && *b == 'S') { b++; n--; }
    if (!t->hello && n) { if (*b != 'C') return -1; t->hello = 1; b++; n--; }
    if (t->probe->mode == NB_SEND_TIMEOUT && !t->authenticated && n && *b == 'D') {
        t->permission = 1; b++; n--;
    }
    if (n > sizeof(t->input) - t->input_len) return -1;
    if (n) memcpy(t->input + t->input_len, b, n);
    t->input_len += n; return 0;
}
static kl_ssize_t nb_drain(KlTls *self, void *out, size_t cap) {
    NbTls *t = (NbTls *)self; NbProbe *p = t->probe;
    if (p->saw_closing) p->raw_drain_after_terminal++;
    if (t->cipher_left) {
        size_t n = t->cipher_left < cap ? t->cipher_left : cap;
        if (n > 257) n = 257; /* provider fragments, not claimed native short completions */
        memset(out, t->stage == 1 ? 'A' : 'B', n);
        t->cipher_left -= n; p->drained += n; return (kl_ssize_t)n;
    }
    size_t n = t->output_len < cap ? t->output_len : cap;
    if (n) memcpy(out, t->output + t->output_off, n);
    t->output_len -= n; t->output_off += n;
    if (!t->output_len) t->output_off = 0;
    p->app_drained += n; return (kl_ssize_t)n;
}
static kl_ssize_t nb_read(KlTls *self, KlSocketHandle fd, void *out, size_t cap) {
    NbTls *t = (NbTls *)self; (void)fd; nb_operation(t);
    if (!t->authenticated) { t->probe->read_before_auth++; return 0; }
    size_t n = t->input_len < cap ? t->input_len : cap;
    if (n) memcpy(out, t->input, n);
    t->input_len -= n;
    if (t->input_len) memmove(t->input, t->input + n, t->input_len);
    return (kl_ssize_t)n;
}
static kl_ssize_t nb_write(KlTls *self, KlSocketHandle fd, const void *in, size_t n) {
    NbTls *t = (NbTls *)self; (void)fd; nb_operation(t);
    if (!t->authenticated) return -1;
    if (t->output_off && t->output_len) memmove(t->output, t->output + t->output_off, t->output_len);
    t->output_off = 0;
    size_t free_bytes = sizeof(t->output) - t->output_len;
    if (n > free_bytes) n = free_bytes;
    if (n) memcpy(t->output + t->output_len, in, n);
    t->output_len += n; t->probe->app_accepted += n; return (kl_ssize_t)n;
}
static size_t nb_pending(KlTls *self) { NbTls *t = (NbTls *)self; return t->authenticated ? t->input_len : 0; }
static KlTlsResult nb_shutdown(KlTls *self, KlSocketHandle fd) {
    NbTls *t = (NbTls *)self; (void)fd; nb_activate(t);
    if (t->active) t->probe->shutdowns++;
    return t->authenticated ? KL_TLS_OK : KL_TLS_ERROR;
}
static void nb_reset(KlTls *self) {
    NbTls *t = (NbTls *)self; NbProbe *p = t->probe; nb_activate(t);
    if (t->active) {
        const KlHttpConn *c = nb_connection(t);
        p->resets++; p->reset_ms = kl_monotonic_ms();
        p->abandoned += t->cipher_left + t->output_len;
        if (c) { p->reset_snapshot_valid = 1; p->reset_ops = c->comp_ops; p->confirmed = c->comp_tlsq_sent; }
        kl_wakeup_signal(&p->terminal);
    }
    t->active = t->memory = t->hello = t->permission = t->stage = t->authenticated = 0;
    t->cipher_left = t->input_len = t->output_len = t->output_off = 0;
}
static void nb_destroy(KlTls *self) {
    NbTls *t = (NbTls *)self; NbProbe *p = t->probe; KlAllocator a = t->alloc;
    if (t->id == p->active_id) p->active_destroyed++;
    p->destroyed++; kl_free(&a, t, sizeof(*t));
}
static void nb_bind(KlTls *self, const KlSocketProvider *sp) { ((NbTls *)self)->sockets = sp; }
static KlTls *nb_factory(KlTlsCtx *ctx, KlAllocator *a) {
    NbProbe *p = (NbProbe *)ctx; NbTls *t = kl_malloc(a, sizeof(*t));
    if (!t) return NULL;
    memset(t, 0, sizeof(*t)); t->probe = p; t->alloc = *a; t->id = ++p->created;
    t->base = (KlTls){ .handshake = nb_handshake, .read = nb_read, .write = nb_write,
        .pending = nb_pending, .shutdown = nb_shutdown, .reset = nb_reset, .destroy = nb_destroy,
        .feed_input = nb_feed, .drain_output = nb_drain, .set_socket_provider = nb_bind };
    return &t->base;
}
static void nb_handler(KlHttpRequest *req, KlHttpResponse *res, void *v) {
    NbProbe *p = v; (void)req; p->handler_calls++;
    if (kl_http_response_status(res, 200)) p->bad = 25;
    kl_http_response_body_borrow(res, "ok", 2);
}
static void nb_monitor(void *v) {
    NbProbe *p = v; KlEventCtx *ev = kl_http_server_event_ctx(&p->server);
    for (int i = 0; i < p->server.pool.capacity; i++) {
        const KlHttpConn *c = &p->server.pool.conns[i];
        if (!kl_handle_valid(c->stream.fd) || !c->tls) continue;
        NbTls *t = (NbTls *)c->tls; nb_activate(t); p->saw_active = 1;
        if (c->state == KL_HTTP_CONN_TLS_HANDSHAKE) p->saw_handshake = 1;
        if (c->state == KL_HTTP_CONN_PROXY_HEADER) p->saw_proxy = 1;
        if (c->comp_ops > p->max_ops) p->max_ops = c->comp_ops;
        if (c->comp_recv_posted) p->saw_recv = 1;
        if (c->comp_tlsq_inflight) p->saw_send = 1;
        if (p->mode != NB_FLIGHTS && c->comp_closing) p->saw_closing = 1;
        if (c->comp_tlsq_len - c->comp_tlsq_head > p->peak_queue)
            p->peak_queue = c->comp_tlsq_len - c->comp_tlsq_head;
        if (p->previous_inflight && p->previous_generation == c->comp_gen &&
            c->comp_tlsq_sent > p->previous_sent &&
            c->comp_tlsq_sent - p->previous_sent < p->previous_post) p->short_intervals++;
        p->previous_generation = c->comp_gen; p->previous_sent = c->comp_tlsq_sent;
        p->previous_inflight = c->comp_tlsq_inflight; p->previous_post = c->comp_tlsq_inflight_len;
    }
    if (kl_atomic_load_int(&p->peer_done)) { kl_http_server_stop(&p->server); return; }
    if (kl_monotonic_ms() - p->start_ms >= 5000) { p->watchdog = 1; kl_http_server_stop(&p->server); return; }
    if (kl_timer_add(ev, 1, nb_monitor, p) < 0) { p->bad = 30; kl_http_server_stop(&p->server); }
}
static void nb_start(void *v) {
    NbProbe *p = v; p->start_ms = kl_monotonic_ms(); kl_wakeup_signal(&p->start); nb_monitor(p);
}
static void nb_peer(void *v) {
    NbProbe *p = v;
    if (kl_test_poll1(p->start.rd, 0, 5000) <= 0) { p->peer_bad = 40; goto done; }
    kl_wakeup_drain(&p->start);
    int port = kl_http_server_bound_port(&p->server);
    if (port <= 0) { p->peer_bad = 41; goto done; }
    p->client = kl_sockdef_socket(AF_INET, SOCK_STREAM, 0);
    if (!kl_handle_valid(p->client)) { p->peer_bad = 42; goto done; }
    kl_sockdef_set_nosigpipe(p->client);
    if (nb_buffers(p->client, SO_RCVBUF, 4096, &p->client_rcvbuf)) { p->peer_bad = 43; goto done; }
    KlSockAddr addr; const uint8_t ip[4] = {127,0,0,1};
    if (kl_sockaddr_from_ipv4(&addr, ip, (uint16_t)port) || kl_sockdef_connect(p->client, &addr)) { p->peer_bad = 44; goto done; }
    if (p->mode == NB_FLIGHTS || p->mode == NB_SEND_TIMEOUT) {
        if (kl_test_sockwrite(p->client, "C", 1) != 1) { p->peer_bad = 45; goto done; }
    } else if (p->mode == NB_RECV_TIMEOUT) {
        if (kl_test_sockwrite(p->client, "S", 1) != 1) { p->peer_bad = 52; goto done; }
    } else if (p->mode == NB_PROXY_TIMEOUT) {
        if (kl_test_sockwrite(p->client, "PROX", 4) != 4) { p->peer_bad = 46; goto done; }
    }
    if (p->mode == NB_SEND_TIMEOUT) {
        if (kl_test_poll1(p->terminal.rd, 0, 5000) <= 0) { p->peer_bad = 47; goto done; }
        kl_wakeup_drain(&p->terminal); /* real retirement releases the intentionally held reader */
    }
    for (;;) {
        if (kl_test_poll1(p->client, 0, 5000) <= 0) { p->peer_bad = 48; break; }
        unsigned char buf[257]; size_t cap = sizeof buf;
        if (p->mode == NB_FLIGHTS && p->peer_bytes < 2 * NB_FLIGHT && cap > 2 * NB_FLIGHT - p->peer_bytes)
            cap = 2 * NB_FLIGHT - p->peer_bytes;
        long n = kl_test_sockread(p->client, buf, cap);
        if (n <= 0) { p->peer_eof = 1; break; }
        if (p->mode == NB_FLIGHTS && p->peer_bytes >= 2 * NB_FLIGHT) {
            if ((size_t)n > sizeof(p->response) - p->response_len) { p->peer_bad = 49; break; }
            memcpy(p->response + p->response_len, buf, (size_t)n); p->response_len += (size_t)n;
        } else {
            for (long i = 0; i < n; i++) {
                unsigned char wanted = p->mode == NB_FLIGHTS && p->peer_bytes + (size_t)i >= NB_FLIGHT ? 'B' : 'A';
                if (buf[i] != wanted) p->peer_bad = 50;
            }
        }
        p->peer_bytes += (size_t)n;
        if (p->mode == NB_FLIGHTS && p->peer_bytes == 2 * NB_FLIGHT) {
            static const char req[] = "GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
            if (kl_test_sockwrite(p->client, req, sizeof req - 1) != (long)(sizeof req - 1)) { p->peer_bad = 51; break; }
        }
    }
done:
    kl_atomic_store_int(&p->peer_done, 1);
}

static void nb_case(int *utest_result, int mode) {
    NbProbe p = {0}; p.mode = mode; p.client = KL_INVALID_SOCKET;
    p.start = p.terminal = (KlWakeup){KL_INVALID_SOCKET, KL_INVALID_SOCKET};
    p.raw = kl_allocator_default(); p.alloc = (KlAllocator){nb_malloc, nb_realloc, nb_free, &p};
    p.tls = (KlTlsConfig){.ctx = (KlTlsCtx *)&p, .factory = nb_factory};
    KlHttpServerConfig cfg = {.bind_addr = "127.0.0.1", .port = 0, .max_connections = 2,
        .alloc = &p.alloc, .tls = &p.tls, .read_timeout_ms = 2000,
        .header_timeout_ms = mode == NB_FLIGHTS ? 1000 : 100,
        .proxy_trusted_cidrs = mode == NB_PROXY_TIMEOUT ? "127.0.0.1/32" : NULL};
    int initialized = kl_http_server_init(&p.server, &cfg);
    if (!initialized) {
        p.initialized = 1; KlEventCtx *ev = kl_http_server_event_ctx(&p.server);
        p.event_caps = kl_internal_event_caps(&ev->loop);
        const KlSocketProvider *sp = kl_internal_event_native_provider(&ev->loop);
        p.provider_name = sp && sp->ops ? sp->ops->name : "readiness-default"; p.socket_caps = sp ? sp->capabilities : 0;
        if (!(p.event_caps & KL_EVENT_CAP_COMPLETION)) {
            kl_http_server_free(&p.server);
            printf("TLS_BACKEND {\"mode\":%d,\"status\":\"skip\",\"reason\":\"requires_default_completion_backend\",\"event_caps\":%u,\"live\":%d}\n",mode,p.event_caps,p.live);
            ASSERT_EQ(p.live, 0); UTEST_SKIP("requires the compiled-in completion backend");
        }
        if (kl_wakeup_open(&p.start) || kl_wakeup_open(&p.terminal)) p.bad = 60;
        if (!p.bad && kl_http_server_route(&p.server, "GET", "/", nb_handler, &p, NULL)) p.bad = 61;
        if (!p.bad && kl_timer_add(ev, 0, nb_start, &p) < 0) p.bad = 62;
        if (!p.bad && kl_internal_plat_thread_create(&p.peer, nb_peer, &p)) p.bad = 63;
        else if (!p.bad) p.thread_started = 1;
        if (!p.bad) p.run_rc = kl_http_server_run(&p.server);
        kl_wakeup_signal(&p.start); kl_wakeup_signal(&p.terminal);
        kl_http_server_free(&p.server);
    }
    if (p.thread_started) kl_internal_plat_thread_join(&p.peer);
    if (kl_handle_valid(p.client)) kl_test_closesock(p.client);
    kl_wakeup_close(&p.start); kl_wakeup_close(&p.terminal);
    int response_ok = p.response_len >= 14 && !memcmp(p.response, "HTTP/1.1 200", 12) &&
        p.response[p.response_len - 2] == 'o' && p.response[p.response_len - 1] == 'k';
    printf("TLS_BACKEND {\"mode\":%d,\"scripted_tls\":true,\"real_tcp\":true,\"completion_override\":false,\"provider\":\"%s\",\"event_caps\":%u,\"socket_caps\":%llu,\"bad\":%d,\"peer_bad\":%d,\"watchdog\":%d,\"hs_calls\":%d,\"hs_ok\":%d,\"hs_input\":%d,\"handler\":%d,\"rx_observed\":%d,\"tx_observed\":%d,\"max_ops\":%d,\"reset_ops\":%d,\"closing_observed\":%d,\"handshake_state_observed\":%d,\"proxy_state_observed\":%d,\"protocol_after_terminal\":%d,\"raw_drain_after_terminal\":%d,\"generated\":%zu,\"drained\":%zu,\"app_accepted\":%zu,\"successful_completion_counter_at_reset\":%llu,\"peer_bytes\":%zu,\"short_completion_intervals\":%zu,\"server_sndbuf\":%d,\"client_rcvbuf\":%d,\"deadline\":%llu,\"reset_ms\":%llu,\"resets\":%d,\"shutdowns\":%d,\"created\":%d,\"destroyed\":%d,\"active_destroyed\":%d,\"live\":%d,\"bytes\":%zu}\n",
        mode,p.provider_name ? p.provider_name : "init-failed",p.event_caps,(unsigned long long)p.socket_caps,p.bad,p.peer_bad,p.watchdog,p.handshake_calls,p.handshake_success,p.handshake_inputs,p.handler_calls,p.saw_recv,p.saw_send,p.max_ops,p.reset_ops,p.saw_closing,p.saw_handshake,p.saw_proxy,p.protocol_after_terminal,p.raw_drain_after_terminal,p.generated,p.drained,p.app_accepted,(unsigned long long)p.confirmed,p.peer_bytes,p.short_intervals,p.server_sndbuf,p.client_rcvbuf,(unsigned long long)p.deadline_ms,(unsigned long long)p.reset_ms,p.resets,p.shutdowns,p.created,p.destroyed,p.active_destroyed,p.live,p.bytes);
    ASSERT_EQ(initialized, 0); ASSERT_EQ(p.bad, 0); ASSERT_EQ(p.run_rc, 0);
    ASSERT_EQ(p.peer_bad, 0); ASSERT_EQ(p.watchdog, 0); ASSERT_EQ(p.created, p.destroyed); ASSERT_TRUE(p.start_ms > 0);
    ASSERT_EQ(p.active_destroyed, 1); ASSERT_EQ(p.live, 0); ASSERT_EQ(p.bytes, (size_t)0);
    ASSERT_EQ(p.resets, 1); ASSERT_EQ(p.reset_snapshot_valid, 1); ASSERT_EQ(p.reset_ops, 0); ASSERT_EQ(p.protocol_after_terminal, 0); ASSERT_EQ(p.read_before_auth, 0);
    if (mode == NB_FLIGHTS) {
        ASSERT_EQ(p.handshake_success, 1); ASSERT_EQ(p.handler_calls, 1);
        ASSERT_EQ(p.handshake_inputs, 1); ASSERT_EQ(p.generated, 2 * NB_FLIGHT);
        ASSERT_EQ(p.drained, p.generated); ASSERT_TRUE(response_ok);
    } else {
        ASSERT_EQ(p.handshake_success, 0); ASSERT_EQ(p.handler_calls, 0);
        ASSERT_TRUE(p.deadline_ms > 0 && p.reset_ms >= p.deadline_ms);
        ASSERT_TRUE(p.reset_ms < p.deadline_ms + 1900);
        ASSERT_EQ(p.app_accepted, (size_t)0);
        ASSERT_TRUE(p.max_ops > 0); ASSERT_EQ(p.peer_eof, 1);
        if (mode == NB_RECV_TIMEOUT) { ASSERT_EQ(p.handshake_calls, 1); ASSERT_EQ(p.handshake_inputs, 1); }
        if (mode == NB_PROXY_TIMEOUT) { ASSERT_EQ(p.handshake_calls, 0); ASSERT_EQ(p.saw_proxy, 1); }
        else ASSERT_EQ(p.saw_handshake, 1);
        if (mode == NB_SEND_TIMEOUT && !p.saw_send)
            UTEST_SKIP("terminal outcome checked, but no real pending native SEND was observed");
    }
}
UTEST(tls_backend, drained_flights_retry_without_more_handshake_input) { nb_case(utest_result, NB_FLIGHTS); }
UTEST(tls_backend, expired_handshake_with_pending_receive_retires) { nb_case(utest_result, NB_RECV_TIMEOUT); }
UTEST(tls_backend, expired_handshake_with_pending_send_retires) { nb_case(utest_result, NB_SEND_TIMEOUT); }
UTEST(tls_backend, expired_optional_proxy_prelude_does_not_start_tls) { nb_case(utest_result, NB_PROXY_TIMEOUT); }
#else
UTEST(tls_backend, completion_is_unavailable) {
    printf("TLS_BACKEND {\"status\":\"skip\",\"reason\":\"KEEL_NO_COMPLETION\"}\n");
    UTEST_SKIP("KEEL_NO_COMPLETION");
}
#endif
UTEST_MAIN();
