/* Public real-TCP regression for read-generated TLS control output. The engine is
 * an identity test double, not cryptography. Each successful positive read can
 * leave a finite control flight; application pause must not remove its transport
 * owner. All expected regression failures are reported after teardown. */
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
#include <keel/async.h>
#include <keel/keel.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char request[] =
    "POST /up HTTP/1.1\r\nHost: test\r\nContent-Length: 2\r\nConnection: close\r\n\r\n";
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
    int fd_valid;
} Message;
struct Probe {
    KlHttpServer server;
    KlWakeup wake;
    int report[2];
    KlPlatThread thread;
    int command, live;
    KlAllocator inner;
    int pause_mode, header_mode, inline_mode, response_mode, alloc_mode, terminal_mode, resumes,
        cancels, deadlines, terminal_reads, terminal_drains, terminal_owner;
    int fail_next, alloc_failures, failed_reads, failed_drains;
    size_t failed_size;
    KlHttpConn *conn;
    unsigned conn_gen;
    KlAsyncOp op;
    KlAsyncToken token;
    size_t flight, piece;
    int drain_before_control, initial_drain_calls;
    const KlHttpRequest *req;
    Engine *engine;
    int reader_live;
    int data_calls, complete_calls, error_calls, reader_destroyed, tls_created, tls_destroyed;
    int reads, drains, resets, shutdowns, control_generated;
    size_t control_drained, app_acked, response_wire;
    int app_write_calls;
    int peer_rcvbuf, server_sndbuf;
    char delivered[3];
    size_t delivered_len;
};
static int fail_allocation(Probe *p, size_t n) {
    if (!p->fail_next)
        return 0;
    p->fail_next = 0;
    ++p->alloc_failures;
    p->failed_size = n;
    p->failed_reads = p->reads;
    p->failed_drains = p->drains;
    return 1;
}
static void *pmalloc(void *ctx, size_t n) {
    Probe *p = ctx;
    if (fail_allocation(p, n))
        return NULL;
    void *q = kl_malloc(&p->inner, n);
    if (q)
        kl_atomic_store_int(&p->live, kl_atomic_load_int(&p->live) + 1);
    return q;
}
static void *prealloc(void *ctx, void *m, size_t o, size_t n) {
    Probe *p = ctx;
    if (fail_allocation(p, n))
        return NULL;
    void *q = kl_realloc(&p->inner, m, o, n);
    if (!m && q)
        kl_atomic_store_int(&p->live, kl_atomic_load_int(&p->live) + 1);
    return q;
}
static void pfree(void *ctx, void *m, size_t n) {
    Probe *p = ctx;
    if (m)
        kl_atomic_store_int(&p->live, kl_atomic_load_int(&p->live) - 1);
    kl_free(&p->inner, m, n);
}
static KlTlsResult hs(KlTls *self, KlSocketHandle fd) {
    Engine *t = (Engine *)self;
    Probe *p = t->p;
    if (p->terminal_mode == 2) {
        /* Preserve real backpressure through the original 25 ms deadline. */
        int requested = 4096;
        socklen_t z = sizeof p->server_sndbuf;
        assert(kl_handle_valid(fd));
        assert(!setsockopt(fd, SOL_SOCKET, SO_SNDBUF, (const char *)&requested, sizeof requested));
        assert(!getsockopt(fd, SOL_SOCKET, SO_SNDBUF, (char *)&p->server_sndbuf, &z));
        assert(z == sizeof p->server_sndbuf && p->server_sndbuf > 0 && p->peer_rcvbuf > 0);
        /* Fixture admission precondition, not a universal TCP memory bound.
         * The decisive owner-at-deadline assertion remains mandatory. */
        size_t capacity = (size_t)p->server_sndbuf + (size_t)p->peer_rcvbuf + 1024u * 1024u;
        assert(capacity < p->flight);
        printf("TERMINAL_CAPACITY requested=%d server_sndbuf=%d peer_rcvbuf=%d "
               "queue_cap=%u capacity=%zu flight=%zu original_deadline_ms=25\n",
               requested, p->server_sndbuf, p->peer_rcvbuf, 1024u * 1024u, capacity, p->flight);
    }
    return KL_TLS_OK;
}
static kl_ssize_t rd(KlTls *self, KlSocketHandle fd, void *buf, size_t len) {
    (void)fd;
    Engine *t = (Engine *)self;
    ++t->p->reads;
    if (t->failed)
        return -1;
    size_t n = t->in_len;
    if (n > len)
        n = len;
    if (!n)
        return 0;

    if (!t->generated &&
        ((t->p->header_mode && t->served == 0) || (n == 1 && t->input[0] == 'A'))) {
        t->control_left = t->p->flight;
        t->p->drain_before_control = t->p->drains;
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
    ++t->p->app_write_calls;
    if (t->failed)
        return -1;
    if (len > sizeof(t->output) - t->out_len)
        return 0;
    memcpy(t->output + t->out_len, buf, len);
    t->out_len += len;
    assert(len <= SIZE_MAX - t->p->app_acked);
    t->p->app_acked += len;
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
static void reset(KlTls *self) {
    Engine *t = (Engine *)self;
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
    if (t->failed)
        return -1;
    size_t n = t->control_left;
    if (n) {
        if (n > cap)
            n = cap;
        if (t->p->piece && n > t->p->piece)
            n = t->p->piece;
        memset(buf, 'K', n);
        t->control_left -= n;
        if (t->p->alloc_mode && !t->p->control_drained)
            t->p->fail_next = 1;
        t->p->control_drained += n;
        return (kl_ssize_t)n;
    }
    n = t->out_len;
    if (n > cap)
        n = cap;
    memcpy(buf, t->output, n);
    memmove(t->output, t->output + n, t->out_len - n);
    t->out_len -= n;
    return (kl_ssize_t)n;
}
static KlTls *factory(KlTlsCtx *ctx, KlAllocator *a) {
    Probe *p = (Probe *)ctx;
    Engine *t = kl_malloc(a, sizeof *t);
    if (!t)
        return NULL;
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
    KlHttpConn *c =
        p->conn && p->conn->comp_gen == p->conn_gen && kl_handle_valid(p->conn->stream.fd) ? p->conn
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
        m.provider_output = (int)(actual->control_left + actual->out_len);
        m.appended = c->comp_tlsq_appended;
        m.sent = c->comp_tlsq_sent;
        m.fd_valid = kl_handle_valid(c->stream.fd);
    }
    assert(kl_test_sockwrite(p->report[1], &m, sizeof m) == (long)sizeof m);
}
static void resumed(KlAsyncOp *op, void *ctx);
static void cancelled(KlAsyncOp *op, void *ctx);
static void expired(KlAsyncOp *op, void *ctx);
static int data(KlHttpBodyReader *self, const char *bytes, size_t len) {
    Reader *r = (Reader *)self;
    Probe *p = r->p;
    assert(p->delivered_len + len <= 2);
    memcpy(p->delivered + p->delivered_len, bytes, len);
    p->delivered_len += len;
    ++p->data_calls;
    if (p->data_calls == 1) {
        if (!p->header_mode)
            p->initial_drain_calls = p->drains - p->drain_before_control;
        if (p->inline_mode) {
            p->op = (KlAsyncOp){.on_resume = resumed, .on_cancel = cancelled, .user_data = p};
            assert(!kl_async_suspend(&p->server, kl_http_request_conn(p->req), &p->op, &p->token));
            kl_async_complete(&p->server, p->token);
        }
        if (p->response_mode) {
            KlHttpResponse *res = kl_http_conn_response(kl_http_request_conn(p->req));
            kl_http_response_status(res, 417);
            kl_http_response_body_borrow(res, "ok", 2);
            assert(!kl_http_request_send_response(p->req));
        } else if (p->pause_mode)
            kl_http_request_pause_body(p->req);
        message(p, 2);
    }
    return 0;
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
    if (p->alloc_mode || p->terminal_mode)
        message(p, 5);
}
static KlHttpBodyReader *reader(KlAllocator *a, const KlHttpRequest *req, void *ctx) {
    Probe *p = ctx;
    Reader *r = kl_malloc(a, sizeof *r);
    if (!r)
        return NULL;
    r->base = (KlHttpBodyReader){data, complete, error, free_reader};
    r->p = p;
    r->alloc = *a;
    p->req = req;
    p->conn = kl_http_request_conn(req);
    assert(p->conn);
    p->conn_gen = p->conn->comp_gen;
    p->reader_live = 1;
    return &r->base;
}
static void resumed(KlAsyncOp *op, void *ctx) {
    (void)op;
    Probe *p = ctx;
    ++p->resumes;
    assert(!kl_http_request_await_body(p->req));
}
static void mark_terminal(Probe *p) {
    p->terminal_reads = p->reads;
    p->terminal_drains = p->drains;
    p->terminal_owner = p->conn && p->conn->comp_tls_control_pending;
}
static void cancelled(KlAsyncOp *op, void *ctx) {
    (void)op;
    Probe *p = ctx;
    if (!p->deadlines)
        mark_terminal(p);
    ++p->cancels;
}
static void expired(KlAsyncOp *op, void *ctx) {
    (void)op;
    Probe *p = ctx;
    mark_terminal(p);
    ++p->deadlines;
}
static void handler(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)res;
    Probe *p = ctx;
    assert(req == p->req);
    if (p->header_mode) {
        p->initial_drain_calls = p->drains - p->drain_before_control;
        p->op = (KlAsyncOp){.deadline_ms = p->terminal_mode == 2 ? kl_monotonic_ms() + 25 : 0,
                            .on_deadline = p->terminal_mode == 2 ? expired : NULL,
                            .on_resume = resumed,
                            .on_cancel = cancelled,
                            .user_data = p};
        assert(!kl_async_suspend(&p->server, kl_http_request_conn(req), &p->op, &p->token));
    } else
        assert(!kl_http_request_await_body(req));
    message(p, 1);
}
static void command(KlSocketHandle fd, KlEventMask ready, void *ctx) {
    (void)fd;
    (void)ready;
    Probe *p = ctx;
    kl_wakeup_drain(&p->wake);
    int cmd = kl_atomic_load_int(&p->command);
    if (cmd == 3) {
        mark_terminal(p);
        assert(!kl_async_cancel(&p->server, p->token));
        return;
    }
    if (cmd == 2) {
        assert(p->reader_live && p->req);
        if (p->header_mode)
            kl_async_complete(&p->server, p->token);
        else
            kl_http_request_resume_body(p->req);
    }
    message(p, cmd == 2 ? 4 : 3);
}
static void run(void *ctx) {
    Probe *p = ctx;
    assert(!kl_http_server_run(&p->server));
}
static Message take(Probe *p, int type) {
    Message m;
    size_t off = 0;
    uint64_t end = kl_monotonic_ms() + 1000;
    while (off < sizeof m) {
        uint64_t now = kl_monotonic_ms();
        assert(now < end);
        assert(kl_test_poll1(p->report[0], 0, (int)(end - now)) > 0);
        long n = kl_test_sockread(p->report[0], (char *)&m + off, sizeof m - off);
        assert(n > 0);
        off += (size_t)n;
    }
    assert(!type || m.type == type);
    return m;
}
static void show(const Message *m) {
    printf("PAUSE_SNAPSHOT type=%d state=%d paused=%d data=%d complete=%d error=%d read_calls=%d "
           "drain_calls=%d recv=%d send=%d ops=%d control_owner=%d carry=%d drivable=%d "
           "provider_output=%d appended=%llu sent=%llu fd_valid=%d\n",
           m->type, m->state, m->paused, m->body_calls, m->completed, m->errors, m->read_calls,
           m->drain_calls, m->recv, m->send, m->ops, m->control_owner, m->carry, m->drivable,
           m->provider_output, m->appended, m->sent, m->fd_valid);
}
static int exercise(int pause_mode, size_t flight, size_t piece, int scenario) {
    int header_mode = scenario == 1 || scenario == 4 || scenario == 5;
#if !defined(_WIN32)
    signal(SIGPIPE, SIG_IGN);
#endif
    Probe p = {.inner = kl_allocator_default(),
               .pause_mode = pause_mode,
               .header_mode = header_mode,
               .inline_mode = scenario == 2,
               .response_mode = scenario == 3,
               .alloc_mode = scenario == 6,
               .terminal_mode = scenario == 4   ? 1
                                : scenario == 5 ? 2
                                                : 0,
               .flight = flight,
               .piece = piece};
    int missing_owner = 0, over_budget = 0, bad_progress = 0;
    assert(!kl_test_socketpair(p.report));
    KlAllocator a = {pmalloc, prealloc, pfree, &p};
    KlSocketHandle listener = (KlSocketHandle)socket(AF_INET, SOCK_STREAM, 0);
    assert(kl_handle_valid(listener));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(0x7f000001u);
    assert(!bind(listener, (struct sockaddr *)&addr, sizeof addr));
    assert(!listen(listener, 8));
    socklen_t z = sizeof addr;
    assert(!getsockname(listener, (struct sockaddr *)&addr, &z));
    KlTlsConfig tls = {.ctx = (KlTlsCtx *)&p, .factory = factory};
    KlHttpServerConfig cfg = {
        .listen_fd = listener, .tls = &tls, .alloc = &a, .max_connections = 2};
    assert(!kl_http_server_init(&p.server, &cfg));
    assert(kl_internal_event_caps(&p.server.ev.loop) & KL_EVENT_CAP_COMPLETION);
    assert(!kl_http_server_route_streaming_async(&p.server, "POST", "/up", handler, &p, reader));
    assert(!kl_wakeup_open(&p.wake));
    assert(!kl_watcher_add(&p.server.ev, p.wake.rd, KL_EVENT_READ, command, &p));
    KlSocketHandle peer = (KlSocketHandle)socket(AF_INET, SOCK_STREAM, 0);
    assert(kl_handle_valid(peer));
    if (p.terminal_mode == 2) {
        int requested = 4096;
        socklen_t peer_len = sizeof p.peer_rcvbuf;
        assert(!setsockopt(peer, SOL_SOCKET, SO_RCVBUF, (const char *)&requested, sizeof requested));
        assert(!getsockopt(peer, SOL_SOCKET, SO_RCVBUF, (char *)&p.peer_rcvbuf, &peer_len));
        assert(peer_len == sizeof p.peer_rcvbuf && p.peer_rcvbuf > 0);
    }
    /* Publish the configured peer capacity before the server thread starts. */
    assert(!kl_internal_plat_thread_create(&p.thread, run, &p));
    assert(!connect(peer, (struct sockaddr *)&addr, sizeof addr));
    assert(kl_test_sockwrite(peer, request, sizeof(request) - 1) == (long)sizeof(request) - 1);
    Message m = take(&p, 1);
    show(&m);
    if (!header_mode) {
        assert(kl_test_sockwrite(peer, "A", 1) == 1);
        if (p.alloc_mode) {
            m = take(&p, 0);
            show(&m);
            if (m.type != 5) {
                assert(m.type == 2);
                missing_owner = 1;
                kl_atomic_store_int(&p.command, 2);
                kl_wakeup_signal(&p.wake);
                m = take(&p, 4);
                show(&m);
                m = take(&p, 5);
                show(&m);
            }
            assert(kl_test_poll1(peer, 0, 1000) > 0);
            char end;
            assert(kl_test_sockread(peer, &end, 1) == 0);
            kl_test_closesock(peer);
            goto cleanup;
        }
        m = take(&p, 2);
        show(&m);
    }
    int reads_before_wait = m.read_calls;
    for (int i = 0; i < (p.terminal_mode == 2 ? 0 : 3); i++) {
        kl_atomic_store_int(&p.command, 1);
        kl_wakeup_signal(&p.wake);
        m = take(&p, 3);
        show(&m);
        if (!p.response_mode)
            assert(m.fd_valid && m.paused == p.pause_mode &&
                   m.body_calls == (header_mode ? 0 : 1) && m.completed == 0 && m.errors == 0);
        assert(m.appended >= m.sent);
        if (m.appended - m.sent > 1024u * 1024u)
            over_budget = 1;
        if ((m.provider_output > 0 || m.appended > m.sent) && !m.send &&
            !(m.carry && m.drivable && !m.control_owner))
            missing_owner = 1;
        if ((m.send && m.ops < 1) ||
            ((p.pause_mode || header_mode || m.control_owner) &&
             m.read_calls != reads_before_wait))
            bad_progress = 1;
        if (p.pause_mode) {
            assert(m.recv == 0);
            if (m.provider_output > 0 && !m.send && !m.control_owner)
                assert(kl_test_poll1(peer, 0, 0) == 0);
        }
    }
    if (p.terminal_mode) {
        if (p.terminal_mode == 1) {
            kl_atomic_store_int(&p.command, 3);
            kl_wakeup_signal(&p.wake);
        }
        m = take(&p, 5);
        show(&m);
        size_t observed = 0;
        for (;;) {
            char tail[8192];
            assert(kl_test_poll1(peer, 0, 1000) > 0);
            long got = kl_test_sockread(peer, tail, sizeof tail);
            if (got <= 0)
                break;
            for (long j = 0; j < got; j++)
                assert(tail[j] == 'K');
            observed += (size_t)got;
            assert(observed <= flight);
        }
        printf("TERMINAL_CONTROL observed_wire=%zu generated=%zu abandoned_or_unconfirmed=%zu\n",
               observed, flight, flight - observed);
        kl_test_closesock(peer);
        goto cleanup;
    }
    if (p.pause_mode || header_mode) {
        kl_atomic_store_int(&p.command, 2);
        kl_wakeup_signal(&p.wake);
        m = take(&p, 4);
        show(&m);
    }
    size_t control = 0;
    while (control < flight) {
        char chunk[8192];
        size_t want = flight - control;
        if (want > sizeof chunk)
            want = sizeof chunk;
        assert(kl_test_poll1(peer, 0, 1000) > 0);
        long got = kl_test_sockread(peer, chunk, want);
        assert(got > 0);
        for (long j = 0; j < got; j++)
            assert(chunk[j] == 'K');
        control += (size_t)got;
    }
    printf("CONTROL_RECEIVED pause=%d resumed_without_peer_input=%d byte=K\n", p.pause_mode,
           p.pause_mode || header_mode);
    if (header_mode) {
        assert(kl_test_sockwrite(peer, "A", 1) == 1);
        m = take(&p, 2);
        show(&m);
    }
    assert(kl_test_sockwrite(peer, "B", 1) == 1);
    char response[1024];
    size_t n = 0;
    for (;;) {
        assert(kl_test_poll1(peer, 0, 1000) > 0);
        long got = kl_test_sockread(peer, response + n, sizeof(response) - n - 1);
        if (!got)
            break;
        assert(got > 0);
        n += (size_t)got;
        assert(n + 1 < sizeof response);
    }
    response[n] = 0;
    p.response_wire = n;
    assert(strstr(response, p.response_mode ? "417" : "200 OK") && strstr(response, "\r\n\r\nok"));
    kl_test_closesock(peer);
cleanup:
    kl_http_server_stop(&p.server);
    kl_internal_plat_thread_join(&p.thread);
    kl_watcher_del(&p.server.ev, p.wake.rd);
    kl_wakeup_close(&p.wake);
    kl_http_server_free(&p.server);
    kl_test_closesock(p.report[0]);
    kl_test_closesock(p.report[1]);
    printf("PAUSE_RESULT data=%d complete=%d error=%d delivered=%zu bytes=%s made=%d drained=%zu "
           "reader_destroyed=%d tls_created=%d tls_destroyed=%d resets=%d shutdowns=%d live=%d\n",
           p.data_calls, p.complete_calls, p.error_calls, p.delivered_len, p.delivered,
           p.control_generated, p.control_drained, p.reader_destroyed, p.tls_created,
           p.tls_destroyed, p.resets, p.shutdowns, kl_atomic_load_int(&p.live));
    printf("TLS_RESPONSE_WRITE calls=%d acknowledged=%zu wire_bytes=%zu\n", p.app_write_calls,
           p.app_acked, p.response_wire);
    if (p.terminal_mode) {
        printf("POSITIVE_TERMINAL mode=%d cancels=%d deadlines=%d owner=%d terminal_reads=%d "
               "reads=%d terminal_drains=%d drains=%d shutdowns=%d\n",
               p.terminal_mode, p.cancels, p.deadlines, p.terminal_owner, p.terminal_reads, p.reads,
               p.terminal_drains, p.drains, p.shutdowns);
        assert(p.cancels == 1 && p.deadlines == (p.terminal_mode == 2) && p.resumes == 0 &&
               p.data_calls == 0 && p.complete_calls == 0 && p.error_calls == 0 &&
               p.reader_destroyed == 1 && p.tls_created == p.tls_destroyed &&
               p.control_generated == 1 && (!p.terminal_owner || p.shutdowns == 0) &&
               p.reads == p.terminal_reads && p.drains == p.terminal_drains && p.op._gen == 0 &&
               kl_atomic_load_int(&p.live) == 0);
        return !p.terminal_owner || p.app_write_calls != 0 || p.app_acked != 0;
    }
    if (p.alloc_mode) {
        printf("POSITIVE_ALLOC failures=%d failed_size=%zu reads=%d failed_reads=%d drains=%d "
               "failed_drains=%d shutdowns=%d\n",
               p.alloc_failures, p.failed_size, p.reads, p.failed_reads, p.drains, p.failed_drains,
               p.shutdowns);
        assert(p.alloc_failures == 1 && !p.fail_next && p.failed_size > 0 && p.data_calls <= 1 &&
               p.complete_calls == 0 && p.error_calls == 0 && p.reader_destroyed == 1 &&
               p.tls_created == p.tls_destroyed && p.control_generated == 1 &&
               p.control_drained > 0 && p.control_drained < flight && p.reads == p.failed_reads &&
               p.drains == p.failed_drains && kl_atomic_load_int(&p.live) == 0);
        return missing_owner || p.data_calls != 0 || p.shutdowns != 0 || p.app_write_calls != 0 ||
               p.app_acked != 0;
    }
    assert(p.data_calls == (p.response_mode ? 1 : 2) &&
           p.complete_calls == (p.response_mode ? 0 : 1) && p.error_calls == 0 &&
           p.delivered_len == (size_t)(p.response_mode ? 1 : 2) &&
           !memcmp(p.delivered, "AB", p.delivered_len) && p.control_generated == 1 &&
           p.control_drained == flight && p.reader_destroyed == 1 &&
           p.tls_created == p.tls_destroyed && kl_atomic_load_int(&p.live) == 0);
    printf("CONTROL_OWNER_REQUIREMENT flight=%zu piece=%zu missing_owner=%d over_budget=%d "
           "initial_drain_calls=%d\n",
           flight, piece, missing_owner, over_budget, p.initial_drain_calls);
    assert(p.initial_drain_calls <= 16 && p.resumes == header_mode + p.inline_mode &&
           p.cancels == 0);
    printf("CONTROL_PROGRESS_VIOLATION value=%d\n", bad_progress);
    return missing_owner || over_budget || bad_progress || p.app_write_calls == 0 ||
           p.app_acked != p.response_wire;
}

static int completion_backend(void) {
    KlAllocator a = kl_allocator_default();
    KlEventLoop loop = {0};
    loop.alloc = &a;
    if (kl_event_init(&loop) < 0)
        return -1;
    int comp = (kl_internal_event_caps(&loop) & KL_EVENT_CAP_COMPLETION) != 0;
    kl_event_close(&loop);
    return comp;
}
#define RUN_POSITIVE_CONTROL(pause, flight, piece, header)                                         \
    do {                                                                                           \
        ASSERT_EQ(kl_internal_plat_socket_runtime_init(), 0);                                      \
        int c = completion_backend();                                                              \
        ASSERT_GE(c, 0);                                                                           \
        if (!c)                                                                                    \
            UTEST_SKIP("requires completion TLS feed/drain driver");                               \
        int missing = exercise((pause), (flight), (piece), (header));                              \
        EXPECT_EQ(missing, 0);                                                                     \
    } while (0)
UTEST(positive_control, body_pause_retains_control_transport_owner) {
    RUN_POSITIVE_CONTROL(1, 1, 0, 0);
}
UTEST(positive_control, unpaused_body_drives_control_output) {
    RUN_POSITIVE_CONTROL(0, 1, 0, 0);
}
UTEST(positive_control, unpaused_large_control_flight_retains_send_owner) {
    RUN_POSITIVE_CONTROL(0, 2u * 1024u * 1024u, 0, 0);
}
UTEST(positive_control, tiny_control_fragments_yield_with_plaintext_preserved) {
    RUN_POSITIVE_CONTROL(1, 17, 1, 0);
}
UTEST(positive_control, large_control_flight_owns_bounded_send_while_body_paused) {
    RUN_POSITIVE_CONTROL(1, 2u * 1024u * 1024u, 0, 0);
}
UTEST(positive_control, headers_dispatch_suspension_retains_control_owner) {
    RUN_POSITIVE_CONTROL(0, 1, 0, 1);
}
UTEST(positive_control, inline_body_suspension_resume_preserves_plaintext) {
    RUN_POSITIVE_CONTROL(1, 17, 1, 2);
}
UTEST(positive_control, callback_response_follows_large_control_flight_once) {
    RUN_POSITIVE_CONTROL(0, 2u * 1024u * 1024u, 0, 3);
}
UTEST(positive_control, allocation_failure_abandons_positive_output_and_retires_once) {
    RUN_POSITIVE_CONTROL(1, 2u * 1024u * 1024u, 0, 6);
}
UTEST(positive_control, cancellation_retires_a_positive_control_owner_once) {
    RUN_POSITIVE_CONTROL(0, 2u * 1024u * 1024u, 0, 4);
}
UTEST(positive_control, original_async_deadline_retires_positive_control_owner_once) {
    RUN_POSITIVE_CONTROL(0, 2u * 1024u * 1024u, 0, 5);
}
UTEST_MAIN();
