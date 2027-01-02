/* Public TCP contract tests. The seven-operation TLS engine is an identity
 * double, not cryptography. Regression verdicts are returned after teardown. */
#include "event_caps.h"
#include "http_conn_internal.h"
#include "kl_atomic.h"
#include "net_compat.h"
#include "platform_socket.h"
#include "platform_thread.h"
#include "utest.h"
#include "websocket_server_internal.h"
#include <assert.h>
#include <keel/keel.h>
#include <keel/websocket_server.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

#define RECORD_COUNT 64u
static const char request[] = "GET /ws HTTP/1.1\r\nHost: test\r\nUpgrade: websocket\r\nConnection: "
                              "Upgrade\r\nSec-WebSocket-Key: "
                              "dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
typedef struct Probe Probe;
typedef struct {
    KlTls base;
    Probe *p;
    KlAllocator alloc;
    unsigned char input[8192], output[4096];
    size_t input_len, output_len, control, served;
    int burst, failed, partial;
} Engine;
typedef struct {
    int type, records, messages, reads, drains, send, recv, ops, owner, closed;
    int state, fence, close_sent, close_received;
    size_t ws_held;
    size_t provider, queued, peak_queue;
} Message;
struct Probe {
    KlHttpServer server;
    KlWakeup wake;
    KlPlatThread thread;
    KlAllocator inner;
    KlHttpConn *conn;
    unsigned gen;
    int report[2], command;
    int close_mode, echo, terminal, made, destroyed, opened, closed;
    int records, messages, reads, drains, post_close_reads, shutdowns, wakes;
    int fatals, post_fatal_calls;
    size_t flight, generated, drained, acknowledged, max_queue, live, bytes, peak;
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
static void record_queue(Probe *p) {
    if (actual(p)) {
        size_t n = (size_t)(p->conn->comp_tlsq_appended - p->conn->comp_tlsq_sent);
        if (n > p->max_queue)
            p->max_queue = n;
    }
}
static void message(Probe *p, int type) {
    record_queue(p);
    Message m = {.type = type,
                 .records = p->records,
                 .messages = p->messages,
                 .reads = p->reads,
                 .drains = p->drains,
                 .peak_queue = p->max_queue,
                 .closed = p->closed};
    Engine *t = actual(p);
    if (t) {
        m.state = p->conn->state;
        m.fence = p->conn->comp_tlsq_then_close;
        if (p->conn->ws) {
            m.close_sent = p->conn->ws->close_sent;
            m.close_received = p->conn->ws->close_received;
            if (p->conn->ws->drain_enabled)
                m.ws_held = kl_drain_buffered(&p->conn->ws->drain);
        }
        m.provider = t->control + t->output_len;
        m.queued = (size_t)(p->conn->comp_tlsq_appended - p->conn->comp_tlsq_sent);
        m.send = p->conn->comp_tlsq_inflight;
        m.recv = p->conn->comp_recv_posted;
        m.ops = p->conn->comp_ops;
        m.owner = p->conn->comp_tls_control_pending;
    }
    assert(kl_test_sockwrite(p->report[1], &m, sizeof m) == (long)sizeof m);
}
static void diagnostic_deadline(void *ctx) {
    Probe *p = ctx;
    p->command = 5;
    kl_wakeup_signal(&p->wake);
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
    ++p->reads;
    if (t->failed) {
        ++p->post_fatal_calls;
        return -1;
    }
    if (p->closed)
        ++p->post_close_reads;
    record_queue(p);
    if (t->control || !t->input_len)
        return 0;
    size_t n = t->input_len;
    if (t->served >= sizeof(request) - 1) {
        size_t record = p->close_mode ? (p->records ? 7u : 8u) : 7u;
        if (!t->burst) {
            if (n < record * (p->close_mode ? 1u : RECORD_COUNT))
                return 0;
            t->burst = 1;
        }
        if (n > record)
            n = record;
        t->control = p->flight;
        p->generated += t->control;
        ++p->records;
        if (p->records == 1) {
            if ((p->terminal == 3 || p->terminal == 4))
                assert(kl_timer_add(&p->server.ev, 25, diagnostic_deadline, p) >= 0);
            message(p, 2);
        }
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
    if (t->failed) {
        ++t->p->post_fatal_calls;
        return -1;
    }
    if (t->p->terminal == 5 && t->p->opened) {
        if (t->partial) {
            t->failed = 1;
            ++t->p->fatals;
            return -1;
        }
        t->partial = 1;
        if (n > 1)
            n = 1;
    }
    if (n > sizeof(t->output) - t->output_len)
        return 0;
    memcpy(t->output + t->output_len, buf, n);
    t->output_len += n;
    t->p->acknowledged += n;
    return (kl_ssize_t)n;
}
static size_t pending(KlTls *self) {
    Engine *t = (Engine *)self;
    if (t->control)
        return 0;
    if (t->served >= sizeof(request) - 1 && !t->burst &&
        t->input_len < (t->p->close_mode ? 8u : RECORD_COUNT * 7u))
        return 0;
    return t->input_len;
}
static KlTlsResult shutdown_tls(KlTls *self, KlSocketHandle fd) {
    (void)fd;
    Engine *t = (Engine *)self;
    ++t->p->shutdowns;
    if (t->failed) {
        ++t->p->post_fatal_calls;
        return KL_TLS_ERROR;
    }
    return KL_TLS_OK;
}
static void reset(KlTls *self) {
    Engine *t = (Engine *)self;
    if (t->served && t->p->terminal && t->p->conn && t->p->conn->tls == self)
        message(t->p, 4);
    t->input_len = t->output_len = t->control = t->served = 0;
    t->burst = t->failed = t->partial = 0;
}
static void destroy(KlTls *self) {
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
    ++t->p->drains;
    if (t->failed) {
        ++t->p->post_fatal_calls;
        return -1;
    }
    record_queue(t->p);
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
static KlTls *factory(KlTlsCtx *ctx, KlAllocator *a) {
    Probe *p = (Probe *)ctx;
    Engine *t = kl_malloc(a, sizeof *t);
    if (!t)
        return NULL;
    memset(t, 0, sizeof *t);
    t->alloc = *a;
    t->p = p;
    t->base = (KlTls){.handshake = handshake,
                      .read = read_plain,
                      .write = write_plain,
                      .pending = pending,
                      .shutdown = shutdown_tls,
                      .reset = reset,
                      .destroy = destroy,
                      .feed_input = feed,
                      .drain_output = drain};
    assert(kl_tls_vtable_valid(&t->base));
    ++p->made;
    return &t->base;
}
static void opened(KlWsServerConn *ws, void *ctx) {
    Probe *p = ctx;
    ++p->opened;
    p->conn = ws->conn;
    p->gen = ws->conn->comp_gen;
    assert(ws->conn->tls && ws->conn->tls->read == read_plain && actual(p));
    if (p->echo || p->close_mode)
        assert(!kl_ws_server_enable_drain(ws, 8192));
}
static void received(KlWsServerConn *ws, const char *buf, size_t n, int binary, void *ctx) {
    Probe *p = ctx;
    assert(n == ((p->terminal == 4 || p->terminal == 5) ? 2u : 1u) && buf[0] == 'Z' && binary);
    ++p->messages;
    if (p->terminal == 4 || p->terminal == 5) {
        int rc = kl_ws_server_close(ws, 1000, NULL, 0);
        assert(rc == (p->terminal == 5 ? -1 : 0));
    }
    if (p->echo)
        assert(!kl_ws_server_send_binary(ws, buf, n));
}
static void closed(KlWsServerConn *ws, uint16_t code, const char *why, size_t n, void *ctx) {
    (void)ws;
    (void)code;
    (void)why;
    (void)n;
    ++((Probe *)ctx)->closed;
}
static void wake(KlSocketHandle fd, KlEventMask ready, void *ctx) {
    (void)fd;
    (void)ready;
    Probe *p = ctx;
    kl_wakeup_drain(&p->wake);
    ++p->wakes;
    int type = p->command == 5 ? 5 : 3;
    p->command = 0;
    message(p, type);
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
    printf("WS_CONTROL type=%d records=%d messages=%d reads=%d drains=%d "
           "queued=%zu provider=%zu send=%d recv=%d ops=%d owner=%d\n",
           m->type, m->records, m->messages, m->reads, m->drains, m->queued, m->provider, m->send,
           m->recv, m->ops, m->owner);
    printf("WS_FENCE_STATE state=%d fence=%d close_sent=%d close_received=%d held=%zu\n", m->state,
           m->fence, m->close_sent, m->close_received, m->ws_held);
    return 1;
}
static int recover(Probe *p, KlSocketHandle peer) {
    size_t controls = 0, frame_n = 0, frames = 0;
    size_t expected_control = p->flight * (p->close_mode ? 1u : RECORD_COUNT);
    size_t expected_frames = p->close_mode ? 1u : p->echo ? RECORD_COUNT : 0u;
    unsigned char frame[4], buf[4096];
    while (controls < expected_control || frames < expected_frames) {
        if (kl_test_poll1(peer, 0, 1000) <= 0)
            return 0;
        long n = kl_test_sockread(peer, buf, sizeof buf);
        if (n <= 0) {
            printf("WS_RECOVERY_EOF n=%ld control=%zu expected=%zu frames=%zu frame_bytes=%zu\n", n,
                   controls, expected_control, frames, frame_n);
            return 0;
        }
        for (long i = 0; i < n; ++i) {
            if (!frame_n && buf[i] == 'K') {
                ++controls;
                continue;
            }
            if (!expected_frames || frame_n >= sizeof frame)
                return 0;
            frame[frame_n++] = buf[i];
            size_t need = p->close_mode ? 4u : 3u;
            if (frame_n == need) {
                const unsigned char close_reply[4] = {0x88, 2, 3, p->terminal == 3 ? 0xea : 0xe8},
                                    echo_reply[3] = {0x82, 1, 'Z'};
                if (memcmp(frame, p->close_mode ? close_reply : echo_reply, need))
                    return 0;
                ++frames;
                frame_n = 0;
            }
        }
    }
    printf("WS_RECOVERY control=%zu expected=%zu frames=%zu\n", controls, expected_control, frames);
    return !frame_n && controls == expected_control && frames == expected_frames;
}
static int exercise(size_t flight, int echo, int close_mode, int terminal) {
#if !defined(_WIN32)
    signal(SIGPIPE, SIG_IGN);
#endif
    Probe p = {.inner = kl_allocator_default(),
               .flight = flight,
               .echo = echo,
               .close_mode = close_mode,
               .terminal = terminal};
    int failed = 0;
    assert(!kl_test_socketpair(p.report));
    KlAllocator alloc = {pmalloc, prealloc, pfree, &p};
    KlSocketHandle listener = (KlSocketHandle)socket(AF_INET, SOCK_STREAM, 0);
    assert(kl_handle_valid(listener));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(0x7f000001u);
    assert(!bind(listener, (struct sockaddr *)&addr, sizeof addr) && !listen(listener, 8));
    socklen_t len = sizeof addr;
    assert(!getsockname(listener, (struct sockaddr *)&addr, &len));
    KlTlsConfig tls = {.ctx = (KlTlsCtx *)&p, .factory = factory};
    KlHttpServerConfig cfg = {.listen_fd = listener,
                              .tls = &tls,
                              .alloc = &alloc,
                              .max_connections = 2,
                              .read_timeout_ms = terminal == 1                      ? 25
                                                 : (terminal == 3 || terminal == 4) ? 500
                                                                                    : 0};
    assert(!kl_http_server_init(&p.server, &cfg));
    if (!(kl_internal_event_caps(&p.server.ev.loop) & KL_EVENT_CAP_COMPLETION)) {
        kl_http_server_free(&p.server);
        kl_test_closesock(p.report[0]);
        kl_test_closesock(p.report[1]);
        return -1;
    }
    KlWsServerConfig ws;
    kl_ws_server_config_init(&ws);
    ws.user_data = &p;
    if (terminal == 3 || terminal == 4)
        ws.close_timeout_ms = 5;
    ws.callbacks =
        (KlWsServerCallbacks){.on_open = opened, .on_message = received, .on_close = closed};
    assert(!kl_http_server_ws_upgrade(&p.server, "/ws", &ws));
    assert(!kl_wakeup_open(&p.wake));
    assert(!kl_watcher_add(&p.server.ev, p.wake.rd, KL_EVENT_READ, wake, &p));
    assert(!kl_internal_plat_thread_create(&p.thread, run, &p));
    KlSocketHandle peer = (KlSocketHandle)socket(AF_INET, SOCK_STREAM, 0);
    assert(kl_handle_valid(peer) && !connect(peer, (struct sockaddr *)&addr, sizeof addr));
    assert(kl_test_sockwrite(peer, request, sizeof request - 1) == (long)sizeof request - 1);
    char reply[1024];
    size_t used = 0;
    do {
        assert(used + 1 < sizeof reply && kl_test_poll1(peer, 0, 1000) > 0);
        assert(kl_test_sockread(peer, reply + used, 1) == 1);
        reply[++used] = 0;
    } while (!strstr(reply, "\r\n\r\n"));
    assert(strstr(reply, "101"));
    unsigned char records[RECORD_COUNT * 7u + 8u];
    size_t size;
    if (close_mode) {
        const unsigned char close_record[8] = {0x88, 0x82, 1, 2, 3, 4, 3 ^ 1, 0xe8 ^ 2};
        memcpy(records, close_record, 8);
        if (terminal == 3)
            records[0] = 0x83;
        if (terminal == 4 || terminal == 5) {
            records[0] = 0x82;
            records[6] = 'Z' ^ 1;
            records[7] = 'Z' ^ 2;
        }
        size = 8;
        if (terminal && terminal != 4) {
            const unsigned char after[7] = {0x82, 0x81, 1, 2, 3, 4, 'Z' ^ 1};
            memcpy(records + size, after, 7);
            size += 7;
        }
    } else {
        for (size_t i = 0; i < RECORD_COUNT; ++i) {
            const unsigned char record[7] = {0x82, 0x81, 1, 2, 3, 4, 'Z' ^ 1};
            memcpy(records + i * 7u, record, 7);
        }
        size = RECORD_COUNT * 7u;
    }
    assert(kl_test_sockwrite(peer, records, size) == (long)size);
    Message m;
    int retired = 0;
    assert(take(&p, 2, 1000, &m));
    for (int i = 0; i < 3; ++i) {
        kl_wakeup_signal(&p.wake);
        assert(take(&p, (terminal == 1 || terminal == 3 || terminal == 4 || terminal == 5) ? 0 : 3,
                    1000, &m));
        if ((terminal == 1 || terminal == 5) && m.type == 4) {
            retired = 1;
            break;
        }
        if ((terminal == 3 || terminal == 4) && m.type == 5) {
            retired = 2;
            break;
        }
        assert(m.type == 3);
        if (m.queued > 1024u * 1024u || (m.send && m.ops < 1))
            failed = 1;
    }
    if (terminal == 1) {
        if (!retired && !take(&p, 4, 2500, &m))
            failed = 1;
    } else if (terminal == 2)
        kl_http_server_stop(&p.server);
    else if (terminal == 5) {
        unsigned char tail[16];
        size_t got = 0;
        for (;;) {
            assert(kl_test_poll1(peer, 0, 1000) > 0);
            long n = kl_test_sockread(peer, tail + got, sizeof tail - got);
            if (n <= 0)
                break;
            got += (size_t)n;
            assert(got < sizeof tail);
        }
        if (got != 1 || tail[0] != 0x88)
            failed = 1;
        printf("WS_FATAL_DISPOSITION wire_prefix=%zu\n", got);
    } else {
        if (terminal == 3 || terminal == 4) {
            if (retired != 2)
                assert(take(&p, 5, 1000, &m));
            printf("WS_AFTER_CLOSE_DEADLINE queued=%zu provider=%zu owner=%d\n", m.queued,
                   m.provider, m.owner);
        }
        if (!recover(&p, peer))
            failed = 1;
        if (!close_mode) {
            kl_wakeup_signal(&p.wake);
            assert(take(&p, 3, 1000, &m));
            if (m.records != (int)RECORD_COUNT || m.messages != (int)RECORD_COUNT || m.provider ||
                m.queued)
                failed = 1;
        }
    }
    kl_test_closesock(peer);
    kl_http_server_stop(&p.server);
    kl_internal_plat_thread_join(&p.thread);
    kl_watcher_del(&p.server.ev, p.wake.rd);
    kl_wakeup_close(&p.wake);
    kl_http_server_free(&p.server);
    kl_test_closesock(p.report[0]);
    kl_test_closesock(p.report[1]);
    printf("WS_RESULT flight=%zu close=%d terminal=%d records=%d messages=%d "
           "generated=%zu drained=%zu peak_queue=%zu heap=%zu live=%zu made=%d "
           "destroyed=%d post_close_reads=%d app_acked=%zu\n",
           flight, close_mode, terminal, p.records, p.messages, p.generated, p.drained, p.max_queue,
           p.bytes, p.live, p.made, p.destroyed, p.post_close_reads, p.acknowledged);
    assert(!p.live && !p.bytes && p.made == p.destroyed && p.made == 2 && p.opened == 1);
    if (p.max_queue > 1024u * 1024u || p.post_close_reads ||
        (close_mode && p.messages != ((terminal == 4 || terminal == 5) ? 1 : 0)) ||
        ((terminal == 1 || terminal == 2) && p.shutdowns))
        failed = 1;
    if ((terminal == 0 || terminal == 3 || terminal == 4) &&
        p.acknowledged != used + (close_mode ? 4u
                                  : echo     ? RECORD_COUNT * 3u
                                             : 0u))
        failed = 1;
    if (terminal == 5) {
        printf("WS_FATAL_RESULT fatals=%d post_fatal=%d app_acked=%zu\n", p.fatals,
               p.post_fatal_calls, p.acknowledged);
        if (p.fatals != 1 || p.post_fatal_calls || p.acknowledged != used + 1)
            failed = 1;
    }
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
#define RUN_WS_CONTROL(f, e, c, t)                                                                 \
    do {                                                                                           \
        ASSERT_EQ(0, kl_internal_plat_socket_runtime_init());                                      \
        int caps = completion_backend();                                                           \
        ASSERT_GE(caps, 0);                                                                        \
        if (!(caps & KL_EVENT_CAP_COMPLETION)) {                                                   \
            printf("{\"test\":\"ws_positive_control\",\"status\":\"skip\",\"reason\":"             \
                   "\"completion_backend_required\",\"event_caps\":%d}\n",                         \
                   caps);                                                                          \
            UTEST_SKIP("requires a completion event backend");                                     \
        }                                                                                          \
        int rc = exercise((f), (e), (c), (t));                                                     \
        ASSERT_EQ(0, rc);                                                                          \
    } while (0)
UTEST(ws_positive_control, no_control_classical_transport_control) { RUN_WS_CONTROL(0, 0, 0, 0); }
UTEST(ws_positive_control, finite_control_obeys_admission_and_recovers_all_records) {
    RUN_WS_CONTROL(65536, 0, 0, 0);
}
UTEST(ws_positive_control, held_echo_frames_recover_after_control) {
    RUN_WS_CONTROL(65536, 1, 0, 0);
}
UTEST(ws_positive_control, close_reply_follows_half_megabyte_control) {
    RUN_WS_CONTROL(512u * 1024u, 0, 1, 0);
}
UTEST(ws_positive_control, close_reply_follows_large_control) {
    RUN_WS_CONTROL(2u * 1024u * 1024u, 0, 1, 0);
}
UTEST(ws_positive_control, original_timeout_retires_close_fence_without_more_input) {
    RUN_WS_CONTROL(8u * 1024u * 1024u, 0, 1, 1);
}
UTEST(ws_positive_control, stop_free_retires_close_fence_without_more_input) {
    RUN_WS_CONTROL(8u * 1024u * 1024u, 0, 1, 2);
}
UTEST(ws_positive_control, malformed_frame_close_deadline_preserves_held_reply) {
    RUN_WS_CONTROL(8u * 1024u * 1024u, 0, 1, 3);
}
UTEST(ws_positive_control, local_close_deadline_preserves_held_reply) {
    RUN_WS_CONTROL(8u * 1024u * 1024u, 0, 1, 4);
}
UTEST(ws_positive_control, failed_tls_does_not_retain_or_advance_held_close) {
    RUN_WS_CONTROL(0, 0, 1, 5);
}
UTEST_MAIN();
