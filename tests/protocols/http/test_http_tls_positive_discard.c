/* Public rejected-upload control-output tests. TLS is a seven-operation identity
 * double. Genuine completion ordering is varied without fake capabilities. */
#include "completion.h"
#include "event_builtin.h"
#include "event_caps.h"
#include "event_ctx_internal.h"
#include "http_conn_internal.h"
#include "http_internal.h"
#include "kl_atomic.h"
#include "net_compat.h"
#include "platform_socket.h"
#include "platform_thread.h"
#include "socket.h"
#include "utest.h"
#include <assert.h>
#include <keel/keel.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#if !defined(KEEL_NO_COMPLETION)
static const char request[] =
    "POST /up HTTP/1.1\r\nHost: test\r\nContent-Length: 4\r\nConnection: close\r\n\r\n";
typedef struct Probe Probe;
typedef struct {
    KlTls base;
    Probe *p;
    KlAllocator alloc;
    unsigned char input[4096], output[4096];
    size_t in_len, out_len, served, control_left;
    int generated, failed;
} Engine;
typedef struct {
    KlHttpBodyReader base;
    Probe *p;
    KlAllocator alloc;
} Reader;
typedef struct {
    int type, state, paused, body_calls, completed, errors, read_calls, drain_calls;
    int recv, send, ops, control_owner, carry, drivable, provider_output;
    unsigned long long appended, sent;
    int fd_valid, terminal_stopped;
    uint64_t terminal_deadline, terminal_now;
} Message;
struct Probe {
    KlEventOps event_ops;
    KlCompletionOps completion_ops;
    KlEventProvider provider;
    int (*base_drain)(KlEventCtx *, KlCompletionEvent *, int, int);
    KlCompletionEvent held_event;
    int held, released;
    KlHttpConn *conn;
    unsigned gen;
    size_t max_queued, flight;
    uint64_t terminal_deadline, terminal_now;
    int terminal_stopped;
    KlHttpServer server;
    KlWakeup wake;
    int report[2];
    KlPlatThread thread;
    int command, live, drain_mode, drain_notified;
    void (*dispatch)(KlEventCtx *, const void *);
    KlAllocator inner;
    int pause_mode;
    const KlHttpRequest *req;
    Engine *engine;
    int reader_live;
    int data_calls, complete_calls, error_calls, reader_destroyed, tls_created, tls_destroyed;
    int reads, drains, resets, shutdowns, control_generated, control_drained, extra_reads;
    char delivered[3];
    size_t delivered_len;
};
static void *pmalloc(void *ctx, size_t n) {
    Probe *p = ctx;
    void *q = kl_malloc(&p->inner, n);
    if (q)
        ++p->live;
    return q;
}
static void *prealloc(void *ctx, void *m, size_t o, size_t n) {
    Probe *p = ctx;
    void *q = kl_realloc(&p->inner, m, o, n);
    if (!m && q)
        ++p->live;
    return q;
}
static void pfree(void *ctx, void *m, size_t n) {
    Probe *p = ctx;
    if (m)
        --p->live;
    kl_free(&p->inner, m, n);
}
static KlTlsResult hs(KlTls *self, KlSocketHandle fd) {
    (void)self;
    (void)fd;
    return KL_TLS_OK;
}
static kl_ssize_t rd(KlTls *self, KlSocketHandle fd, void *buf, size_t len) {
    (void)fd;
    Engine *t = (Engine *)self;
    ++t->p->reads;
    if (t->generated)
        ++t->p->extra_reads;
    if (t->failed)
        return -1;
    size_t n = t->in_len;
    if (n > len)
        n = len;
    if (n > 1 && t->input[0] == 'B')
        n = 1;
    if (!n)
        return 0;
    fprintf(stderr, "PROVIDER_READ bytes=%zu first=%u served=%zu resets=%d\n", n, t->input[0],
            t->served, t->p->resets);
    if (n == 1 && t->input[0] == 'B' && !t->generated) {
        t->control_left = t->p->flight;
        t->generated = 1;
        ++t->p->control_generated;
    }
    memcpy(buf, t->input, n);
    memmove(t->input, t->input + n, t->in_len - n);
    t->in_len -= n;
    t->served += n;
    return (kl_ssize_t)n;
}
static kl_ssize_t wr(KlTls *self, KlSocketHandle fd, const void *buf, size_t len) {
    (void)fd;
    Engine *t = (Engine *)self;
    if (t->failed)
        return -1;
    if (len > sizeof(t->output) - t->out_len)
        return 0;
    memcpy(t->output + t->out_len, buf, len);
    t->out_len += len;
    return (kl_ssize_t)len;
}
static KlTlsResult shut(KlTls *self, KlSocketHandle fd) {
    (void)fd;
    Engine *t = (Engine *)self;
    ++t->p->shutdowns;
    return t->failed ? KL_TLS_ERROR : KL_TLS_OK;
}
static size_t pending(KlTls *self) {
    Engine *t = (Engine *)self;
    return t->failed ? 0 : t->in_len;
}
static void message(Probe *p, int type);
static void reset(KlTls *self) {
    Engine *t = (Engine *)self;
    if (t->served && t->p->drain_mode && t->p->conn && t->p->conn->tls == self) {
        t->p->terminal_deadline = t->p->conn->drain_deadline_ms;
        t->p->terminal_now = kl_monotonic_ms();
        t->p->terminal_stopped = t->p->conn->answer_linger_stopped;
        message(t->p, 6);
    }
    ++t->p->resets;
    t->in_len = t->out_len = t->served = t->control_left = 0;
    t->generated = t->failed = 0;
}
static void destroy(KlTls *self) {
    Engine *t = (Engine *)self;
    ++t->p->tls_destroyed;
    if (t->p->engine == t)
        t->p->engine = NULL;
    KlAllocator a = t->alloc;
    kl_free(&a, t, sizeof *t);
}
static int feed(KlTls *self, const void *data, size_t len) {
    Engine *t = (Engine *)self;
    if (t->failed || (!data && len) || len > sizeof(t->input) - t->in_len)
        return -1;
    if (len)
        memcpy(t->input + t->in_len, data, len);
    t->in_len += len;
    return 0;
}
static kl_ssize_t drain(KlTls *self, void *buf, size_t cap) {
    Engine *t = (Engine *)self;
    ++t->p->drains;
    Probe *p = t->p;
    if (p->conn && p->conn->comp_gen == p->gen && kl_handle_valid(p->conn->stream.fd)) {
        size_t q = (size_t)(p->conn->comp_tlsq_appended - p->conn->comp_tlsq_sent);
        if (q > p->max_queued)
            p->max_queued = q;
    }
    if (t->failed)
        return -1;
    if (t->control_left) {
        size_t n = t->control_left;
        if (n > cap)
            n = cap;
        memset(buf, 'K', n);
        t->control_left -= n;
        t->p->control_drained += (int)n;
        return (kl_ssize_t)n;
    }
    size_t n = t->out_len;
    if (n > cap)
        n = cap;
    if (n && t->output[0] == 'K')
        ++t->p->control_drained;
    memcpy(buf, t->output, n);
    memmove(t->output, t->output + n, t->out_len - n);
    t->out_len -= n;
    return (kl_ssize_t)n;
}
static KlTls *factory(KlTlsCtx *ctx, KlAllocator *a) {
    Probe *p = (Probe *)ctx;
    Engine *t = kl_malloc(a, sizeof *t);
    assert(t);
    memset(t, 0, sizeof *t);
    t->alloc = *a;
    t->p = p;
    t->base = (KlTls){.handshake = hs,
                      .read = rd,
                      .write = wr,
                      .shutdown = shut,
                      .pending = pending,
                      .reset = reset,
                      .destroy = destroy,
                      .feed_input = feed,
                      .drain_output = drain};
    assert(kl_tls_vtable_valid(&t->base));
    ++p->tls_created;
    p->engine = t;
    return &t->base;
}
static void message(Probe *p, int type) {
    Message m = {.type = type,
                 .body_calls = p->data_calls,
                 .completed = p->complete_calls,
                 .errors = p->error_calls,
                 .read_calls = p->reads,
                 .drain_calls = p->drains};
    m.terminal_deadline = p->terminal_deadline;
    m.terminal_now = p->terminal_now;
    m.terminal_stopped = p->terminal_stopped;
    KlHttpConn *c = p->conn && p->conn->comp_gen == p->gen && kl_handle_valid(p->conn->stream.fd)
                        ? p->conn
                        : NULL;
    if (c) {
        m.state = c->state;
        m.paused = c->stream.read_paused;
        m.recv = c->comp_recv_posted;
        m.send = c->comp_tlsq_inflight;
        m.ops = c->comp_ops;
        m.control_owner = c->comp_tls_control_pending;
        m.carry = c->carry_due;
        m.drivable = kl_internal_http_conn_carry_drivable(c);
        Engine *actual = (Engine *)c->tls;
        assert(actual && actual->p == p);
        m.provider_output = (int)(actual->out_len + actual->control_left);
        m.appended = c->comp_tlsq_appended;
        m.sent = c->comp_tlsq_sent;
        m.fd_valid = kl_handle_valid(c->stream.fd);
        size_t queued = (size_t)(m.appended - m.sent);
        if (queued > p->max_queued)
            p->max_queued = queued;
    }
    assert(kl_test_sockwrite(p->report[1], &m, sizeof m) == (long)sizeof m);
}
static int data(KlHttpBodyReader *self, const char *bytes, size_t len) {
    Reader *r = (Reader *)self;
    Probe *p = r->p;
    assert(len == 1 && bytes[0] == 'A' && !p->data_calls);
    p->data_calls++;
    KlHttpResponse *res = kl_http_conn_response(kl_http_request_conn(p->req));
    KlHttpResponseWriteFn write_fn;
    void *write_ctx;
    assert(!kl_http_response_begin_stream(res, 200, &write_fn, &write_ctx));
    assert(write_fn(write_ctx, "ok", 2) == 0);
    assert(!kl_http_response_end_stream(res));
    message(p, 2);
    return -1;
}
static void complete(KlHttpBodyReader *self) {
    Reader *r = (Reader *)self;
    Probe *p = r->p;
    ++p->complete_calls;
    KlHttpConn *c = kl_http_request_conn(p->req);
    assert(c);
    kl_http_response_status(kl_http_conn_response(c), 200);
    kl_http_response_body_borrow(kl_http_conn_response(c), "ok", 2);
    assert(!kl_http_request_send_response(p->req));
}
static void error(KlHttpBodyReader *self) {
    Reader *r = (Reader *)self;
    ++r->p->error_calls;
}
static void free_reader(KlHttpBodyReader *self) {
    Reader *r = (Reader *)self;
    Probe *p = r->p;
    p->reader_live = 0;
    p->req = NULL;
    ++p->reader_destroyed;
    KlAllocator a = r->alloc;
    kl_free(&a, r, sizeof *r);
}
static KlHttpBodyReader *reader(KlAllocator *a, const KlHttpRequest *req, void *ctx) {
    Probe *p = ctx;
    Reader *r = kl_malloc(a, sizeof *r);
    assert(r);
    r->base = (KlHttpBodyReader){data, complete, error, free_reader};
    r->p = p;
    r->alloc = *a;
    p->req = req;
    p->conn = kl_http_request_conn(req);
    assert(p->conn);
    p->gen = p->conn->comp_gen;
    p->reader_live = 1;
    return &r->base;
}
static void handler(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)res;
    Probe *p = ctx;
    assert(req == p->req);
    assert(!kl_http_request_await_body(req));
    message(p, 1);
}
static void command(KlSocketHandle fd, KlEventMask ready, void *ctx) {
    (void)fd;
    (void)ready;
    Probe *p = ctx;
    kl_wakeup_drain(&p->wake);
    int cmd = kl_atomic_load_int(&p->command);
    if (cmd == 2) {
        assert(p->reader_live && p->req);
        kl_http_request_resume_body(p->req);
    }
    message(p, cmd == 2 ? 4 : 3);
}
static void run(void *ctx) {
    Probe *p = ctx;
    assert(!kl_http_server_run(&p->server));
}
static int take(Probe *p, int type, int timeout, Message *m) {
    size_t off = 0;
    uint64_t end = kl_monotonic_ms() + (uint64_t)timeout;
    while (off < sizeof *m) {
        uint64_t now = kl_monotonic_ms();
        if (now >= end || kl_test_poll1(p->report[0], 0, (int)(end - now)) <= 0)
            return 0;
        long n = kl_test_sockread(p->report[0], (char *)m + off, sizeof *m - off);
        assert(n > 0);
        off += (size_t)n;
    }
    assert(!type || m->type == type);
    return 1;
}
static void show(const Message *m) {
    printf("PAUSE_SNAPSHOT type=%d state=%d paused=%d data=%d complete=%d error=%d read_calls=%d "
           "drain_calls=%d recv=%d send=%d ops=%d control_owner=%d carry=%d drivable=%d "
           "provider_output=%d appended=%llu sent=%llu fd_valid=%d\n",
           m->type, m->state, m->paused, m->body_calls, m->completed, m->errors, m->read_calls,
           m->drain_calls, m->recv, m->send, m->ops, m->control_owner, m->carry, m->drivable,
           m->provider_output, m->appended, m->sent, m->fd_valid);
}
static void after_dispatch(KlEventCtx *ctx, const void *event) {
    KlHttpServer *server = (KlHttpServer *)((char *)ctx - offsetof(KlHttpServer, ev));
    Probe *p = (Probe *)((char *)server - offsetof(Probe, server));
    p->dispatch(ctx, event);
    if (!p->drain_notified && p->conn && p->conn->comp_gen == p->gen &&
        p->conn->state == KL_HTTP_CONN_DRAINING) {
        p->drain_notified = 1;
        message(p, 5);
    }
}
static int delayed_drain(KlEventCtx *ctx, KlCompletionEvent *out, int max, int timeout) {
    KlHttpServer *server = (KlHttpServer *)((char *)ctx - offsetof(KlHttpServer, ev));
    Probe *p = (Probe *)((char *)server - offsetof(Probe, server));
    assert(max > 0);
    if (p->drain_mode) {
        if (ctx->comp_conn_dispatch != after_dispatch) {
            p->dispatch = ctx->comp_conn_dispatch;
            assert(p->dispatch);
            ctx->comp_conn_dispatch = after_dispatch;
        }
        return p->base_drain(ctx, out, max, timeout);
    }
    if (p->held && p->control_generated) {
        out[0] = p->held_event;
        p->held = 0;
        ++p->released;
        printf("RELEASE_GENUINE_WRITE bytes=%zu\n", out[0].bytes);
        return 1;
    }
    int n = p->base_drain(ctx, out, max, timeout);
    if (n <= 0)
        return n;
    int kept = 0;
    for (int i = 0; i < n; ++i) {
        if (out[i].kind == KL_COMP_WRITE && p->data_calls && !p->control_generated) {
            assert(!p->held);
            p->held_event = out[i];
            p->held = 1;
            printf("HOLD_GENUINE_WRITE bytes=%zu\n", out[i].bytes);
        } else
            out[kept++] = out[i];
    }
    return kept;
}
static int exercise(size_t flight, int drain_mode) {
#if !defined(_WIN32)
    signal(SIGPIPE, SIG_IGN);
#endif
    Probe p = {.inner = kl_allocator_default(), .flight = flight, .drain_mode = drain_mode};
    int failed = 0;
    assert(!kl_test_socketpair(p.report));
    KlAllocator alloc = {pmalloc, prealloc, pfree, &p};
    KlSocketHandle listener = (KlSocketHandle)socket(AF_INET, SOCK_STREAM, 0);
    assert(kl_handle_valid(listener));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(0x7f000001u);
    assert(!bind(listener, (struct sockaddr *)&addr, sizeof addr) && !listen(listener, 8));
    socklen_t z = sizeof addr;
    assert(!getsockname(listener, (struct sockaddr *)&addr, &z));
    KlTlsConfig tls = {.ctx = (KlTlsCtx *)&p, .factory = factory};
    p.completion_ops = *kl_comp_ops_builtin();
    p.base_drain = p.completion_ops.drain;
    assert(p.base_drain);
    p.completion_ops.drain = delayed_drain;
    p.event_ops = (KlEventOps){kl_event_init_builtin, kl_event_add_builtin,
                               kl_event_mod_builtin,  kl_event_del_builtin,
                               kl_event_wait_builtin, kl_event_close_builtin,
                               kl_event_caps_builtin, kl_event_native_provider_builtin,
                               &p.completion_ops};
    p.provider = (KlEventProvider){&p.event_ops, "ordered-native-completion"};
    KlHttpServerConfig cfg = {.read_timeout_ms = drain_mode ? 500 : 0,
                              .listen_fd = listener,
                              .tls = &tls,
                              .alloc = &alloc,
                              .max_connections = 2,
                              .reject_drain_max_bytes = 1,
                              .event_provider = &p.provider};
    assert(!kl_http_server_init(&p.server, &cfg));
    assert(kl_internal_event_caps(&p.server.ev.loop) & KL_EVENT_CAP_COMPLETION);
    assert(!kl_http_server_route_streaming_async(&p.server, "POST", "/up", handler, &p, reader));
    assert(!kl_wakeup_open(&p.wake));
    assert(!kl_watcher_add(&p.server.ev, p.wake.rd, KL_EVENT_READ, command, &p));
    assert(!kl_internal_plat_thread_create(&p.thread, run, &p));
    KlSocketHandle peer = (KlSocketHandle)socket(AF_INET, SOCK_STREAM, 0);
    assert(kl_handle_valid(peer) && !connect(peer, (struct sockaddr *)&addr, sizeof addr));
    assert(kl_test_sockwrite(peer, request, sizeof request - 1) == (long)sizeof request - 1);
    Message m;
    assert(take(&p, 1, 1000, &m));
    show(&m);
    assert(kl_test_sockwrite(peer, "A", 1) == 1);
    assert(take(&p, 2, 1000, &m));
    show(&m);
    if (drain_mode) {
        assert(take(&p, 5, 1000, &m));
        show(&m);
        assert(m.state == KL_HTTP_CONN_DRAINING);
        size_t expected = (size_t)m.appended, received = 0;
        unsigned char wire[4096];
        for (;;) {
            assert(kl_test_poll1(peer, 0, 1000) > 0);
            long n = kl_test_sockread(peer, wire, sizeof wire);
            assert(n >= 0);
            if (!n)
                break;
            received += (size_t)n;
        }
        assert(received == expected);
        printf("DRAIN_LOCAL_FIN before_input=1 response_bytes=%zu\n", received);
        assert(kl_test_sockwrite(peer, "B", 1) == 1);
        /* Wait for the actual terminal report without consuming it: this
         * deterministically puts expiry before the first diagnostic wake. */
        if (drain_mode == 2)
            assert(kl_test_poll1(p.report[0], 0, 2500) > 0);
        int retired = 0;
        for (int i = 0; i < 3; ++i) {
            kl_atomic_store_int(&p.command, 1);
            kl_wakeup_signal(&p.wake);
            assert(take(&p, 0, 1000, &m));
            if (m.type == 6) {
                printf("DRAIN_TERMINAL_FIRST wake_index=%d\n", i);
                retired = 1;
                break;
            }
            assert(m.type == 3);
            show(&m);
        }
        if (!retired)
            retired = take(&p, 6, 2500, &m);
        if (!retired || !m.terminal_deadline || m.terminal_now < m.terminal_deadline ||
            !m.terminal_stopped)
            failed = 1;
        printf("DRAIN_RETIRE retired=%d deadline=%llu now=%llu cap_stopped=%d\n", retired,
               (unsigned long long)m.terminal_deadline, (unsigned long long)m.terminal_now,
               m.terminal_stopped);
    } else {
        kl_atomic_store_int(&p.command, 1);
        kl_wakeup_signal(&p.wake);
        assert(take(&p, 3, 1000, &m));
        show(&m);
        assert(m.state == KL_HTTP_CONN_SENDING);
        size_t app_wire = (size_t)m.appended;
        assert(kl_test_sockwrite(peer, "BC", 2) == 2);
        for (int i = 0; i < 3; ++i) {
            kl_wakeup_signal(&p.wake);
            assert(take(&p, 3, 1000, &m));
            show(&m);
        }
        size_t expected = flight + app_wire, got = 0;
        unsigned char wire[4096];
        while (got < expected) {
            assert(kl_test_poll1(peer, 0, 1000) > 0);
            size_t cap = expected - got;
            if (cap > sizeof wire)
                cap = sizeof wire;
            long n = kl_test_sockread(peer, wire, cap);
            assert(n > 0);
            got += (size_t)n;
        }
        kl_wakeup_signal(&p.wake);
        assert(take(&p, 3, 1000, &m));
        show(&m);
        printf("REJECT_RECOVERY wire=%zu expected=%zu\n", got, expected);
    }
    kl_test_closesock(peer);
    kl_http_server_stop(&p.server);
    kl_internal_plat_thread_join(&p.thread);
    kl_watcher_del(&p.server.ev, p.wake.rd);
    kl_wakeup_close(&p.wake);
    kl_http_server_free(&p.server);
    kl_test_closesock(p.report[0]);
    kl_test_closesock(p.report[1]);
    printf("DISCARD_RESULT drain=%d generated=%zu drained=%d max_queue=%zu cap=%u held=%d "
           "released=%d data=%d error=%d reader_destroyed=%d tls_made=%d tls_destroyed=%d "
           "extra_reads=%d live=%d\n",
           drain_mode, flight, p.control_drained, p.max_queued, 1024u * 1024u, p.held, p.released,
           p.data_calls, p.error_calls, p.reader_destroyed, p.tls_created, p.tls_destroyed,
           p.extra_reads, p.live);
    assert(!p.live && p.tls_created == p.tls_destroyed && p.tls_created == 2 && p.data_calls == 1 &&
           p.error_calls == 1 && p.reader_destroyed == 1);
    if (p.held || p.released != (drain_mode ? 0 : 1) || p.control_generated != 1 ||
        p.max_queued > 1024u * 1024u || p.extra_reads)
        failed = 1;
    if (drain_mode) {
        if (p.control_drained)
            failed = 1;
        printf("TERMINAL_ABANDONMENT provider_tail=%zu no_delivery_claim=1\n", flight);
    } else if ((size_t)p.control_drained != flight)
        failed = 1;
    return failed;
}
static int completion_backend(void) {
    KlAllocator a = kl_allocator_default();
    KlEventLoop loop = {0};
    loop.alloc = &a;
    if (kl_event_init(&loop) < 0)
        return -1;
    int caps = (int)kl_internal_event_caps(&loop);
    kl_event_close(&loop);
    return caps;
}
#define RUN_DISCARD(f, d)                                                                          \
    do {                                                                                           \
        ASSERT_EQ(0, kl_internal_plat_socket_runtime_init());                                      \
        int caps = completion_backend();                                                           \
        ASSERT_GE(caps, 0);                                                                        \
        if (!(caps & KL_EVENT_CAP_COMPLETION)) {                                                   \
            printf("{\"test\":\"tls_positive_discard\",\"status\":\"skip\",\"reason\":"            \
                   "\"completion_backend_required\",\"event_caps\":%d}\n",                         \
                   caps);                                                                          \
            UTEST_SKIP("requires completion feed/drain driver");                                   \
        }                                                                                          \
        ASSERT_EQ(0, exercise((f), (d)));                                                          \
    } while (0)
#else
#define RUN_DISCARD(f, d) \
    do { \
        printf("{\"test\":\"tls_positive_discard\",\"status\":\"skip\",\"reason\":" \
               "\"completion_axis_compiled_out\"}\n"); \
        UTEST_SKIP("completion axis compiled out"); \
    } while (0)
#endif
UTEST(tls_positive_discard, no_control_control) { RUN_DISCARD(0, 0); }
UTEST(tls_positive_discard, small_flight_preserves_bytes_and_cap) { RUN_DISCARD(65536, 0); }
UTEST(tls_positive_discard, large_flight_stays_bounded_and_stops_at_cap) {
    RUN_DISCARD(2u * 1024u * 1024u, 0);
}
UTEST(tls_positive_discard, post_fin_no_control_retires_at_linger_bound) { RUN_DISCARD(0, 1); }
UTEST(tls_positive_discard, post_fin_control_is_abandoned_at_linger_bound) {
    RUN_DISCARD(2u * 1024u * 1024u, 1);
}
UTEST(tls_positive_discard, terminal_notification_before_wake_preserves_all_checks) {
    RUN_DISCARD(2u * 1024u * 1024u, 2);
}
UTEST_MAIN();
