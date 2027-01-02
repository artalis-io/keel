/* Completion-driver contract test, not nghttp2 or cryptographic interoperability.
 * The independent session implements SETTINGS/PING/GOAWAY with bounded queues;
 * the seven-operation TLS engine is an identity transform with finite output. */
#include "event_caps.h"
#include "http2_internal.h"
#include "http_conn_internal.h"
#include "net_compat.h"
#include "platform_socket.h"
#include "platform_thread.h"
#include "utest.h"
#include <assert.h>
#include <keel/keel.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#define RECORDS 64u
static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
typedef struct Probe Probe;
typedef struct {
    KlTls base;
    Probe *p;
    KlAllocator alloc;
    unsigned char input[8192], output[4096];
    size_t input_len, output_len, control, served;
    int burst;
} Engine;
typedef struct {
    KlHttp2ServerSession base;
    Probe *p;
    KlAllocator alloc;
    KlHttp2ServerCallbacks callbacks;
    void *ud;
    unsigned char input[4096], output[4096];
    size_t input_len, output_len, offset, preface_seen;
    int stopped;
} Session;
typedef struct {
    int type, records, pings, send, recv, ops, owner;
    size_t queued, provider, max_queue;
} Message;
struct Probe {
    KlHttpServer server;
    KlWakeup wake;
    KlPlatThread thread;
    KlAllocator inner;
    int report[2];
    KlHttpConn *conn;
    unsigned gen;
    size_t flight, generated, drained, max_queue, live, bytes, peak, app_acked;
    int made, destroyed, sessions, session_destroyed, records, pings, settings, wakes;
    int short_mode, short_sends;
    int owned_goaway, codec_done, codec_after_done, reads_after_done, bad_reads_after_done,
        writes_after_done;
    int shutdown_calls, shutdown_want, shutdown_owned, retired, retired_abandoned, retired_sent,
        retired_ops, retired_owner;
    uint64_t retired_queue;
};
static void *pmalloc(void *ctx, size_t n) {
    Probe *p = ctx;
    void *m = kl_malloc(&p->inner, n);
    if (m) {
        ++p->live;
        p->bytes += n;
        if (p->bytes > p->peak)
            p->peak = p->bytes;
    }
    return m;
}
static void *prealloc(void *ctx, void *m, size_t old, size_t n) {
    Probe *p = ctx;
    void *q = kl_realloc(&p->inner, m, old, n);
    if (q) {
        if (!m)
            ++p->live;
        assert(p->bytes >= old);
        p->bytes = p->bytes - old + n;
        if (p->bytes > p->peak)
            p->peak = p->bytes;
    }
    return q;
}
static void pfree(void *ctx, void *m, size_t n) {
    Probe *p = ctx;
    if (m) {
        assert(p->live && p->bytes >= n);
        --p->live;
        p->bytes -= n;
    }
    kl_free(&p->inner, m, n);
}
static Engine *actual(Probe *p) {
    if (!p->conn || p->conn->comp_gen != p->gen || !kl_handle_valid(p->conn->stream.fd))
        return NULL;
    Engine *t = (Engine *)p->conn->tls;
    assert(t && t->p == p);
    return t;
}
static void queue_sample(Probe *p) {
    if (actual(p)) {
        size_t q = (size_t)(p->conn->comp_tlsq_appended - p->conn->comp_tlsq_sent);
        if (q > p->max_queue)
            p->max_queue = q;
    }
}
static void message(Probe *p, int type) {
    queue_sample(p);
    Message m = {.type = type, .records = p->records, .pings = p->pings, .max_queue = p->max_queue};
    Engine *t = actual(p);
    if (t) {
        m.queued = (size_t)(p->conn->comp_tlsq_appended - p->conn->comp_tlsq_sent);
        m.provider = t->control + t->output_len;
        m.send = p->conn->comp_tlsq_inflight;
        m.recv = p->conn->comp_recv_posted;
        m.ops = p->conn->comp_ops;
        m.owner = p->conn->comp_tls_control_pending;
    }
    assert(kl_test_sockwrite(p->report[1], &m, sizeof m) == (long)sizeof m);
}
static KlTlsResult handshake(KlTls *self, KlSocketHandle fd) {
    (void)self;
    (void)fd;
    return KL_TLS_OK;
}
static kl_ssize_t read_plain(KlTls *self, KlSocketHandle fd, void *buf, size_t cap) {
    (void)fd;
    Engine *t = (Engine *)self;
    Probe *p = t->p;
    queue_sample(p);
    if (p->codec_done) {
        ++p->reads_after_done;
        if (!p->conn || p->conn->state != KL_HTTP_CONN_DRAINING || t->input_len || t->control)
            ++p->bad_reads_after_done;
    }
    if (t->control || !t->input_len)
        return 0;
    size_t n = t->input_len;
    if (t->served >= 42) {
        if (!t->burst) {
            if (n < (p->owned_goaway ? 1u : RECORDS) * 17u)
                return 0;
            t->burst = 1;
        }
        if (n > 17)
            n = 17;
        t->control = p->flight;
        p->generated += p->flight;
        ++p->records;
        if (p->records == 1)
            message(p, 2);
    }
    if (n > cap)
        n = cap;
    memcpy(buf, t->input, n);
    memmove(t->input, t->input + n, t->input_len - n);
    t->input_len -= n;
    t->served += n;
    return (kl_ssize_t)n;
}
static kl_ssize_t write_plain(KlTls *self, KlSocketHandle fd, const void *buf, size_t n) {
    (void)fd;
    Engine *t = (Engine *)self;
    if (t->p->codec_done)
        ++t->p->writes_after_done;
    if (t->p->short_mode && n > 7)
        n = 7;
    if (n > sizeof(t->output) - t->output_len)
        return 0;
    memcpy(t->output + t->output_len, buf, n);
    t->output_len += n;
    t->p->app_acked += n;
    return (kl_ssize_t)n;
}
static size_t pending(KlTls *self) {
    Engine *t = (Engine *)self;
    if (t->control)
        return 0;
    if (t->served >= 42 && !t->burst && t->input_len < (t->p->owned_goaway ? 1u : RECORDS) * 17u)
        return 0;
    return t->input_len;
}
static KlTlsResult shutdown_tls(KlTls *self, KlSocketHandle fd) {
    (void)fd;
    Engine *t = (Engine *)self;
    ++t->p->shutdown_calls;
    if (t->p->owned_goaway && t->control) {
        ++t->p->shutdown_want;
        if (t->p->conn && t->p->conn->comp_tls_control_pending)
            ++t->p->shutdown_owned;
        return KL_TLS_WANT_WRITE;
    }
    return KL_TLS_OK;
}
static void reset(KlTls *self) {
    Engine *t = (Engine *)self;
    if (t->p->owned_goaway && t->p->codec_done && t->p->conn && t->p->conn->tls == self) {
        Probe *p = t->p;
        ++p->retired;
        p->retired_abandoned = p->conn->tls_shutdown_abandoned;
        p->retired_sent = p->conn->tls_shutdown_sent;
        p->retired_ops = p->conn->comp_ops;
        p->retired_owner = p->conn->comp_tls_control_pending;
        p->retired_queue = p->conn->comp_tlsq_appended - p->conn->comp_tlsq_sent;
        message(p, 4);
    }
    t->input_len = t->output_len = t->control = t->served = 0;
    t->burst = 0;
}
static void destroy_tls(KlTls *self) {
    Engine *t = (Engine *)self;
    ++t->p->destroyed;
    KlAllocator a = t->alloc;
    kl_free(&a, t, sizeof *t);
}
static int feed(KlTls *self, const void *buf, size_t n) {
    Engine *t = (Engine *)self;
    if ((!buf && n) || n > sizeof(t->input) - t->input_len)
        return -1;
    if (n)
        memcpy(t->input + t->input_len, buf, n);
    t->input_len += n;
    return 0;
}
static kl_ssize_t drain(KlTls *self, void *buf, size_t cap) {
    Engine *t = (Engine *)self;
    queue_sample(t->p);
    size_t n = t->control;
    if (n) {
        if (n > cap)
            n = cap;
        memset(buf, 'K', n);
        t->control -= n;
        t->p->drained += n;
        return (kl_ssize_t)n;
    }
    n = t->output_len;
    if (n > cap)
        n = cap;
    memcpy(buf, t->output, n);
    memmove(t->output, t->output + n, t->output_len - n);
    t->output_len -= n;
    return (kl_ssize_t)n;
}
static const char *alpn(KlTls *self) {
    (void)self;
    return "h2";
}
static KlTls *factory(KlTlsCtx *ctx, KlAllocator *a) {
    Probe *p = (Probe *)ctx;
    Engine *t = kl_malloc(a, sizeof *t);
    if (!t)
        return NULL;
    memset(t, 0, sizeof *t);
    t->p = p;
    t->alloc = *a;
    t->base = (KlTls){.handshake = handshake,
                      .read = read_plain,
                      .write = write_plain,
                      .pending = pending,
                      .shutdown = shutdown_tls,
                      .reset = reset,
                      .destroy = destroy_tls,
                      .feed_input = feed,
                      .drain_output = drain,
                      .alpn_protocol = alpn};
    assert(kl_tls_vtable_valid(&t->base));
    ++p->made;
    return &t->base;
}
static int append(Session *s, const void *buf, size_t n) {
    if (n > sizeof(s->output) - s->output_len)
        return -1;
    memcpy(s->output + s->output_len, buf, n);
    s->output_len += n;
    return 0;
}
static kl_ssize_t session_recv(KlHttp2ServerSession *self, const void *data, size_t len) {
    Session *s = (Session *)self;
    if (s->p->codec_done) {
        ++s->p->codec_after_done;
        return -1;
    }
    if (len > sizeof(s->input) - s->input_len)
        return -1;
    memcpy(s->input + s->input_len, data, len);
    s->input_len += len;
    while (s->preface_seen < (sizeof preface - 1) && s->input_len) {
        if (s->input[0] != preface[s->preface_seen++])
            return -1;
        memmove(s->input, s->input + 1, --s->input_len);
    }
    while (s->preface_seen == (sizeof preface - 1) && s->input_len >= 9) {
        unsigned char *h = s->input;
        size_t n = ((size_t)h[0] << 16) | ((size_t)h[1] << 8) | h[2];
        if (n > 8 || h[5] || h[6] || h[7] || h[8])
            return -1;
        if (s->input_len < 9 + n)
            break;
        if (h[3] == 4 && n == 0 && (h[4] == 0 || h[4] == 1)) {
            if (!h[4]) {
                const unsigned char ack[9] = {0, 0, 0, 4, 1, 0, 0, 0, 0};
                if (append(s, ack, 9) < 0)
                    return -1;
            } else {
                ++s->p->settings;
                message(s->p, 1);
            }
        } else if (h[3] == 6 && h[4] == 0 && n == 8) {
            unsigned char ack[17];
            memcpy(ack, h, 17);
            ack[4] = 1;
            if (append(s, ack, 17) < 0)
                return -1;
            ++s->p->pings;
        } else if (h[3] == 7 && h[4] == 0 && n == 8 && s->p->owned_goaway) {
            for (size_t i = 9; i < 17; ++i)
                if (h[i])
                    return -1;
            s->stopped = 1;
            s->p->codec_done = 1;
        } else
            return -1;
        memmove(s->input, s->input + 9 + n, s->input_len - 9 - n);
        s->input_len -= 9 + n;
    }
    return (kl_ssize_t)len;
}
static int submit_response(KlHttp2ServerSession *self, uint32_t id, int status, const char **names,
                           const char **values, int headers, const void *body, size_t n) {
    (void)self;
    (void)id;
    (void)status;
    (void)names;
    (void)values;
    (void)headers;
    (void)body;
    (void)n;
    return -1;
}
static int want_write(KlHttp2ServerSession *self) {
    Session *s = (Session *)self;
    return s->offset < s->output_len;
}
static int flush(KlHttp2ServerSession *self) {
    Session *s = (Session *)self;
    while (s->offset < s->output_len) {
        size_t n = s->output_len - s->offset;
        kl_ssize_t sent = s->callbacks.send(s->ud, s->output + s->offset, n);
        if (sent < 0 || (size_t)sent > n)
            return -1;
        if (!sent)
            return 0;
        if ((size_t)sent < n)
            ++s->p->short_sends;
        s->offset += (size_t)sent;
    }
    s->offset = s->output_len = 0;
    return 0;
}
static int shutdown_session(KlHttp2ServerSession *self) {
    Session *s = (Session *)self;
    if (s->stopped)
        return 0;
    s->stopped = 1;
    const unsigned char goaway[17] = {0, 0, 8, 7, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    return append(s, goaway, sizeof goaway);
}
static int want_read(KlHttp2ServerSession *self) { return !((Session *)self)->stopped; }
static void destroy_session(KlHttp2ServerSession *self) {
    Session *s = (Session *)self;
    ++s->p->session_destroyed;
    KlAllocator a = s->alloc;
    kl_free(&a, s, sizeof *s);
}
static KlHttp2ServerSession *session_factory(KlAllocator *a, KlHttp2ServerCallbacks *callbacks,
                                             void *ud) {
    Probe *p = a->ctx;
    Session *s = kl_malloc(a, sizeof *s);
    if (!s)
        return NULL;
    memset(s, 0, sizeof *s);
    s->alloc = *a;
    s->p = p;
    s->callbacks = *callbacks;
    s->ud = ud;
    s->base = (KlHttp2ServerSession){.recv = session_recv,
                                     .submit_response = submit_response,
                                     .want_write = want_write,
                                     .flush = flush,
                                     .shutdown = shutdown_session,
                                     .destroy = destroy_session,
                                     .want_read = want_read};
    KlHttp2ServerConn *h2 = ud;
    p->conn = h2->conn;
    p->gen = p->conn->comp_gen;
    assert(p->conn->tls && p->conn->tls->read == read_plain && actual(p));
    ++p->sessions;
    unsigned char settings[27] = {0, 0, 18, 4, 0, 0, 0, 0, 0, 0, 3, 0, 0, 0,
                                  0, 0, 4,  0, 0, 0, 0, 0, 6, 0, 0, 0, 0};
    uint32_t values[3] = {callbacks->max_concurrent_streams, callbacks->initial_window_size,
                          callbacks->max_header_list_size};
    for (size_t i = 0; i < 3; ++i) {
        size_t off = 11 + i * 6;
        settings[off] = (unsigned char)(values[i] >> 24);
        settings[off + 1] = (unsigned char)(values[i] >> 16);
        settings[off + 2] = (unsigned char)(values[i] >> 8);
        settings[off + 3] = (unsigned char)values[i];
    }
    assert(!append(s, settings, sizeof settings));
    return &s->base;
}
static void wake(KlSocketHandle fd, KlEventMask ready, void *ctx) {
    (void)fd;
    (void)ready;
    Probe *p = ctx;
    kl_wakeup_drain(&p->wake);
    ++p->wakes;
    message(p, 3);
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
        assert(now < end && kl_test_poll1(p->report[0], 0, (int)(end - now)) > 0);
        long n = kl_test_sockread(p->report[0], (char *)&m + off, sizeof m - off);
        assert(n > 0);
        off += (size_t)n;
    }
    assert(m.type == type);
    printf("H2_CONTROL type=%d records=%d pings=%d queued=%zu provider=%zu send=%d recv=%d ops=%d "
           "owner=%d\n",
           m.type, m.records, m.pings, m.queued, m.provider, m.send, m.recv, m.ops, m.owner);
    return m;
}
static void exact(KlSocketHandle fd, void *buf, size_t n) {
    size_t got = 0;
    while (got < n) {
        assert(kl_test_poll1(fd, 0, 1000) > 0);
        long r = kl_test_sockread(fd, (char *)buf + got, n - got);
        assert(r > 0);
        got += (size_t)r;
    }
}
static int exercise(size_t flight, int graceful) {
#if !defined(_WIN32)
    signal(SIGPIPE, SIG_IGN);
#endif
    Probe p = {.inner = kl_allocator_default(),
               .flight = flight,
               .owned_goaway = graceful == 2,
               .short_mode = flight > 0 && graceful == 0};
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
    KlHttp2ServerConfig h2 = {
        .factory = session_factory, .max_concurrent_streams = 1, .initial_window_size = 65535};
    KlHttpServerConfig cfg = {.listen_fd = listener,
                              .tls = &tls,
                              .h2 = &h2,
                              .alloc = &alloc,
                              .max_connections = 2,
                              .drain_timeout_ms = graceful == 1 ? 2000 : 0};
    assert(!kl_http_server_init(&p.server, &cfg));
    assert(kl_internal_event_caps(&p.server.ev.loop) & KL_EVENT_CAP_COMPLETION);
    assert(!kl_wakeup_open(&p.wake));
    assert(!kl_watcher_add(&p.server.ev, p.wake.rd, KL_EVENT_READ, wake, &p));
    assert(!kl_internal_plat_thread_create(&p.thread, run, &p));
    KlSocketHandle peer = (KlSocketHandle)socket(AF_INET, SOCK_STREAM, 0);
    assert(kl_handle_valid(peer) && !connect(peer, (struct sockaddr *)&addr, sizeof addr));
    unsigned char hello[33];
    memcpy(hello, preface, (sizeof preface - 1));
    const unsigned char settings[9] = {0, 0, 0, 4, 0, 0, 0, 0, 0};
    memcpy(hello + 24, settings, 9);
    assert(kl_test_sockwrite(peer, hello, sizeof hello) == sizeof hello);
    int got_settings = 0, got_ack = 0;
    while (!got_settings || !got_ack) {
        unsigned char header[9], payload[18];
        exact(peer, header, 9);
        assert(header[3] == 4 && !header[0] && !header[1] && !header[5] && !header[6] &&
               !header[7] && !header[8]);
        if (header[4] == 1) {
            assert(header[2] == 0);
            got_ack = 1;
        } else {
            assert(header[4] == 0 && header[2] == 18);
            exact(peer, payload, 18);
            const unsigned char expected[18] = {0, 3,   0,   0, 0, 1, 0, 4, 0,
                                                0, 255, 255, 0, 6, 0, 1, 0, 0};
            assert(!memcmp(payload, expected, 18));
            got_settings = 1;
        }
    }
    unsigned char ack_settings[9] = {0, 0, 0, 4, 1, 0, 0, 0, 0};
    assert(kl_test_sockwrite(peer, ack_settings, 9) == 9);
    (void)take(&p, 1);
    unsigned char frames[RECORDS * 17u];
    for (size_t i = 0; i < RECORDS; ++i) {
        unsigned char frame[17] = {0, 0, 8, 6, 0, 0, 0, 0, 0, 'p', 'i', 'n', 'g', 0, 0, 0, 0};
        frame[16] = (unsigned char)i;
        memcpy(frames + i * 17, frame, 17);
    }
    if (p.owned_goaway) {
        const unsigned char goaway[17] = {0, 0, 8, 7, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        memcpy(frames, goaway, 17);
    }
    size_t input_size = p.owned_goaway ? 17u : sizeof frames;
    assert(kl_test_sockwrite(peer, frames, input_size) == (long)input_size);
    (void)take(&p, 2);
    Message m;
    for (int i = 0; i < 3; ++i) {
        kl_wakeup_signal(&p.wake);
        m = take(&p, 3);
        if (m.queued > 1024u * 1024u || (m.send && m.ops < 1))
            failed = 1;
    }
    size_t controls = 0, frames_seen = 0, held = 0;
    unsigned char frame[17], wire[4096];
    size_t expected_records = p.owned_goaway ? 1u : RECORDS,
           expected_ACKs = p.owned_goaway ? 0u : RECORDS;
    size_t expected_control = flight * expected_records;
    while (controls < expected_control || frames_seen < expected_ACKs) {
        if (kl_test_poll1(peer, 0, 1000) <= 0) {
            failed = 1;
            break;
        }
        long n = kl_test_sockread(peer, wire, sizeof wire);
        if (n <= 0) {
            failed = 1;
            break;
        }
        for (long i = 0; i < n; ++i) {
            if (!held && wire[i] == 'K') {
                ++controls;
                continue;
            }
            if (held >= sizeof frame) {
                failed = 1;
                break;
            }
            frame[held++] = wire[i];
            if (held == 17) {
                unsigned char expected[17] = {0,   0,   8,   6,   1, 0, 0, 0, 0,
                                              'p', 'i', 'n', 'g', 0, 0, 0, 0};
                expected[16] = (unsigned char)frames_seen;
                if (memcmp(frame, expected, 17))
                    failed = 1;
                ++frames_seen;
                held = 0;
            }
        }
        if (failed)
            break;
    }
    kl_wakeup_signal(&p.wake);
    m = take(&p, 3);
    if (m.queued || m.provider || m.pings != (int)expected_ACKs ||
        m.records != (int)expected_records || held || controls != expected_control ||
        frames_seen != expected_ACKs)
        failed = 1;
    uint64_t drain_started = 0;
    if (graceful == 1) {
        drain_started = kl_monotonic_ms();
        kl_http_server_stop(&p.server);
        unsigned char goaway[17],
            expected[17] = {0, 0, 8, 7, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        exact(peer, goaway, 17);
        if (memcmp(goaway, expected, 17))
            failed = 1;
        assert(kl_test_poll1(peer, 0, 1000) > 0);
        unsigned char end;
        if (kl_test_sockread(peer, &end, 1) != 0)
            failed = 1;
        printf("H2_GRACEFUL goaway=1 fin=1 after_recovery=1\n");
    }
    if (p.owned_goaway) {
        assert(kl_test_poll1(peer, 0, 1000) > 0);
        unsigned char end;
        if (kl_test_sockread(peer, &end, 1) != 0)
            failed = 1;
        printf("H2_OWNED_FIN control_received=%zu expected=%zu clean_tls=0\n", controls,
               expected_control);
    }
    kl_test_closesock(peer);
    if (p.owned_goaway)
        (void)take(&p, 4);
    if (graceful != 1)
        kl_http_server_stop(&p.server);
    kl_internal_plat_thread_join(&p.thread);
    if (graceful == 1) {
        uint64_t elapsed = kl_monotonic_ms() - drain_started;
        printf("H2_DRAIN_RETURN elapsed_ms=%llu fallback_ms=2000\n", (unsigned long long)elapsed);
        if (elapsed >= 2000)
            failed = 1;
    }
    kl_watcher_del(&p.server.ev, p.wake.rd);
    kl_wakeup_close(&p.wake);
    kl_http_server_free(&p.server);
    kl_test_closesock(p.report[0]);
    kl_test_closesock(p.report[1]);
    printf("H2_RESULT records=%d pings=%d generated=%zu drained=%zu controls_received=%zu ACKs=%zu "
           "max_queue=%zu heap=%zu live=%zu TLS=%d/%d sessions=%d/%d\n",
           p.records, p.pings, p.generated, p.drained, controls, frames_seen, p.max_queue, p.bytes,
           p.live, p.made, p.destroyed, p.sessions, p.session_destroyed);
    assert(!p.bytes && !p.live && p.made == p.destroyed && p.made == 2 &&
           p.sessions == p.session_destroyed && p.sessions == 1);
    if (p.owned_goaway) {
        printf("H2_OWNED_RETIRE shutdown_calls=%d WANT_WRITE=%d owned_shutdown=%d abandoned=%d "
               "shutdown_attempt_latch=%d codec_after_done=%d drain_reads=%d bad_drain_reads=%d "
               "app_writes_after_done=%d retire=%d ops=%d owner=%d queue=%llu\n",
               p.shutdown_calls, p.shutdown_want, p.shutdown_owned, p.retired_abandoned,
               p.retired_sent, p.codec_after_done, p.reads_after_done, p.bad_reads_after_done,
               p.writes_after_done, p.retired, p.retired_ops, p.retired_owner,
               (unsigned long long)p.retired_queue);
        if (p.shutdown_calls != 1 || p.shutdown_want != 1 || p.shutdown_owned != 1 ||
            !p.retired_abandoned || !p.retired_sent || p.codec_after_done ||
            p.bad_reads_after_done || p.reads_after_done != 1 || p.writes_after_done ||
            p.retired != 1 || p.retired_ops || p.retired_owner || p.retired_queue)
            failed = 1;
    }
    printf("H2_SHORT_SEND enabled=%d positive_short_sends=%d\n", p.short_mode, p.short_sends);
    if (p.short_mode && !p.short_sends)
        failed = 1;
    if (p.max_queue > 1024u * 1024u || p.generated != expected_control ||
        p.drained != expected_control)
        failed = 1;
    return failed;
}
static int completion_backend(void) {
    KlAllocator alloc = kl_allocator_default();
    KlEventLoop loop = {0};
    loop.alloc = &alloc;
    if (kl_event_init(&loop) < 0)
        return -1;
    int caps = (int)kl_internal_event_caps(&loop);
    kl_event_close(&loop);
    return caps;
}
#define RUN_H2(f, g)                                                                               \
    do {                                                                                           \
        ASSERT_EQ(0, kl_internal_plat_socket_runtime_init());                                      \
        int caps = completion_backend();                                                           \
        ASSERT_GE(caps, 0);                                                                        \
        if (!(caps & KL_EVENT_CAP_COMPLETION)) {                                                   \
            printf("{\"test\":\"h2_positive_control\",\"status\":\"skip\",\"reason\":"             \
                   "\"completion_backend_required\",\"event_caps\":%d}\n",                         \
                   caps);                                                                          \
            UTEST_SKIP("requires completion feed/drain driver");                                   \
        }                                                                                          \
        ASSERT_EQ(0, exercise((f), (g)));                                                          \
    } while (0)
UTEST(h2_positive_control, no_control_settings_ping_control) { RUN_H2(0, 0); }
UTEST(h2_positive_control, finite_control_bounds_queue_and_recovers_all_ACKs) { RUN_H2(65536, 0); }
UTEST(h2_positive_control, graceful_GOAWAY_follows_recovered_control_and_ACKs) { RUN_H2(65536, 1); }
UTEST(h2_positive_control, peer_GOAWAY_preserves_owned_control_before_FIN) {
    RUN_H2(2u * 1024u * 1024u, 2);
}
UTEST_MAIN();
