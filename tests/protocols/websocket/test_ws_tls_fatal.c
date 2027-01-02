/* Public TCP regression: a failed WS send must not advance failed TLS again.
 * The seven-operation identity provider is not cryptography. Raw output
 * extraction remains legal after failure; protocol read/write/shutdown do not. */
#include "event_caps.h"
#include "net_compat.h"
#include "platform_socket.h"
#include "platform_thread.h"
#include "socket.h"
#include "utest.h"
#include <keel/keel.h>
#include <keel/websocket_server.h>
#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

typedef struct Probe Probe;
typedef struct {
    KlTls base;
    Probe *probe;
    KlAllocator alloc;
    unsigned char input[4096], output[4096];
    size_t input_len, output_len;
    int failed;
} IdentityTls;
struct Probe {
    KlHttpServer server;
    KlPlatThread thread;
    KlAllocator inner;
    size_t live, bytes;
    int inject, opened, messages, closed, send_rc, run_rc;
    int made, destroyed, resets, failures;
    int after_read, after_write, after_shutdown, raw_after_failure;
};
static void *meter_malloc(void *ctx, size_t n) {
    Probe *p = ctx;
    void *m = kl_malloc(&p->inner, n);
    if (m) { ++p->live; p->bytes += n; }
    return m;
}
static void *meter_realloc(void *ctx, void *old, size_t old_n, size_t n) {
    Probe *p = ctx;
    void *m = kl_realloc(&p->inner, old, old_n, n);
    if (m) {
        if (!old) ++p->live;
        assert(p->bytes >= old_n);
        p->bytes = p->bytes - old_n + n;
    }
    return m;
}
static void meter_free(void *ctx, void *m, size_t n) {
    Probe *p = ctx;
    if (m) { assert(p->live && p->bytes >= n); --p->live; p->bytes -= n; }
    kl_free(&p->inner, m, n);
}
static KlTlsResult identity_handshake(KlTls *self, KlSocketHandle fd) {
    (void)self; (void)fd;
    return KL_TLS_OK;
}
static kl_ssize_t identity_read(KlTls *self, KlSocketHandle fd, void *buf, size_t cap) {
    (void)fd;
    IdentityTls *t = (IdentityTls *)self;
    if (t->failed) { ++t->probe->after_read; return -1; }
    size_t n = t->input_len < cap ? t->input_len : cap;
    memcpy(buf, t->input, n);
    memmove(t->input, t->input + n, t->input_len - n);
    t->input_len -= n;
    return (kl_ssize_t)n;
}
static kl_ssize_t identity_write(KlTls *self, KlSocketHandle fd, const void *buf, size_t n) {
    (void)fd;
    IdentityTls *t = (IdentityTls *)self;
    Probe *p = t->probe;
    if (t->failed) { ++p->after_write; return -1; }
    if (p->inject && p->opened) {
        t->failed = 1;
        ++p->failures;
        return -1;
    }
    if (n > sizeof t->output - t->output_len) return 0;
    memcpy(t->output + t->output_len, buf, n);
    t->output_len += n;
    return (kl_ssize_t)n;
}
static size_t identity_pending(KlTls *self) {
    const IdentityTls *t = (const IdentityTls *)self;
    return t->failed ? 0 : t->input_len;
}
static KlTlsResult identity_shutdown(KlTls *self, KlSocketHandle fd) {
    (void)fd;
    IdentityTls *t = (IdentityTls *)self;
    if (t->failed) { ++t->probe->after_shutdown; return KL_TLS_ERROR; }
    return KL_TLS_OK;
}
static void identity_reset(KlTls *self) {
    IdentityTls *t = (IdentityTls *)self;
    ++t->probe->resets;
    t->failed = 0;
    t->input_len = t->output_len = 0;
}
static void identity_destroy(KlTls *self) {
    IdentityTls *t = (IdentityTls *)self;
    ++t->probe->destroyed;
    kl_free(&t->alloc, t, sizeof *t);
}
static int identity_feed(KlTls *self, const void *buf, size_t n) {
    IdentityTls *t = (IdentityTls *)self;
    if ((n && !buf) || n > sizeof t->input - t->input_len) return -1;
    if (n) memcpy(t->input + t->input_len, buf, n);
    t->input_len += n;
    return 0;
}
static kl_ssize_t identity_drain(KlTls *self, void *buf, size_t cap) {
    IdentityTls *t = (IdentityTls *)self;
    /* Like maintained adapters, this only extracts already-produced output.
     * Empty raw extraction after fatal is permitted and is not protocol I/O. */
    if (t->failed) ++t->probe->raw_after_failure;
    size_t n = t->output_len < cap ? t->output_len : cap;
    memcpy(buf, t->output, n);
    memmove(t->output, t->output + n, t->output_len - n);
    t->output_len -= n;
    return (kl_ssize_t)n;
}
static KlTls *identity_factory(KlTlsCtx *ctx, KlAllocator *a) {
    Probe *p = (Probe *)ctx;
    IdentityTls *t = kl_malloc(a, sizeof *t);
    if (!t) return NULL;
    memset(t, 0, sizeof *t);
    t->probe = p; t->alloc = *a;
    t->base = (KlTls){.handshake = identity_handshake, .read = identity_read,
        .write = identity_write, .pending = identity_pending, .shutdown = identity_shutdown,
        .reset = identity_reset, .destroy = identity_destroy,
        .feed_input = identity_feed, .drain_output = identity_drain};
    ++p->made;
    return &t->base;
}
static void ws_open(KlWsServerConn *ws, void *ctx) {
    Probe *p = ctx;
    ++p->opened;
    assert(!kl_ws_server_enable_drain(ws, 8192));
}
static void ws_message(KlWsServerConn *ws, const char *data, size_t n, int binary, void *ctx) {
    Probe *p = ctx;
    assert(binary && n == 1 && data[0] == 'Z');
    ++p->messages;
    /* Deliberately record and ignore the error: the provider remains failed,
     * independently of whether the application issues another close call. */
    p->send_rc = kl_ws_server_send_binary(ws, data, n);
}
static void ws_close(KlWsServerConn *ws, uint16_t code, const char *reason, size_t n, void *ctx) {
    (void)ws; (void)code; (void)reason; (void)n;
    ++((Probe *)ctx)->closed;
}
static void server_run(void *ctx) {
    Probe *p = ctx;
    p->run_rc = kl_http_server_run(&p->server);
    kl_http_server_free(&p->server);
}
static int completion_backend(void) {
    KlAllocator a = kl_allocator_default();
    KlEventLoop loop = {0};
    loop.alloc = &a;
    if (kl_event_init(&loop) < 0) return -1;
    int caps = (int)kl_internal_event_caps(&loop);
    kl_event_close(&loop);
    return caps;
}
static void exercise(int *utest_result, int inject) {
    ASSERT_EQ(0, kl_internal_plat_socket_runtime_init());
    int caps = completion_backend();
    ASSERT_GE(caps, 0);
    if (!(caps & KL_EVENT_CAP_COMPLETION)) UTEST_SKIP("completion TLS regression requires a completion backend");
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
#endif
    Probe p = {.inner = kl_allocator_default(), .inject = inject};
    KlAllocator alloc = {meter_malloc, meter_realloc, meter_free, &p};
    KlSocketHandle listener = (KlSocketHandle)socket(AF_INET, SOCK_STREAM, 0);
    assert(kl_handle_valid(listener));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET; addr.sin_addr.s_addr = htonl(0x7f000001u);
    assert(!bind(listener, (struct sockaddr *)&addr, sizeof addr) && !listen(listener, 4));
    socklen_t len = sizeof addr;
    assert(!getsockname(listener, (struct sockaddr *)&addr, &len));
    KlTlsConfig tls = {.ctx = (KlTlsCtx *)&p, .factory = identity_factory};
    KlHttpServerConfig cfg = {.listen_fd = listener, .tls = &tls, .alloc = &alloc,
        .max_connections = 1, .read_timeout_ms = 2500};
    assert(!kl_http_server_init(&p.server, &cfg));
    KlWsServerConfig ws;
    kl_ws_server_config_init(&ws);
    ws.user_data = &p;
    ws.callbacks = (KlWsServerCallbacks){.on_open = ws_open, .on_message = ws_message, .on_close = ws_close};
    assert(!kl_http_server_ws_upgrade(&p.server, "/ws", &ws));
    assert(!kl_internal_plat_thread_create(&p.thread, server_run, &p));
    KlSocketHandle peer = (KlSocketHandle)socket(AF_INET, SOCK_STREAM, 0);
    assert(kl_handle_valid(peer) && !connect(peer, (struct sockaddr *)&addr, sizeof addr));
    const char request[] = "GET /ws HTTP/1.1\r\nHost: test\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
    assert(kl_test_sockwrite(peer, request, sizeof request - 1) == (long)sizeof request - 1);
    char head[512]; size_t used = 0;
    do {
        assert(used + 1 < sizeof head && kl_test_poll1(peer, 0, 1000) > 0);
        assert(kl_test_sockread(peer, head + used, 1) == 1);
        head[++used] = 0;
    } while (!strstr(head, "\r\n\r\n"));
    assert(strstr(head, "101 Switching Protocols"));
    const unsigned char frame[] = {0x82, 0x81, 1, 2, 3, 4, 'Z' ^ 1};
    assert(kl_test_sockwrite(peer, frame, sizeof frame) == (long)sizeof frame);
    unsigned char reply[3]; size_t received = 0; int fin = 0;
    if (inject) {
        if (kl_test_poll1(peer, 0, 1000) > 0) fin = kl_test_sockread(peer, reply, sizeof reply) == 0;
    } else {
        while (received < sizeof reply && kl_test_poll1(peer, 0, 1000) > 0) {
            long n = kl_test_sockread(peer, reply + received, sizeof reply - received);
            if (n <= 0) break;
            received += (size_t)n;
        }
    }
    kl_test_closesock(peer);
    kl_http_server_stop(&p.server);
    kl_internal_plat_thread_join(&p.thread);
    printf("WS_FATAL inject=%d failures=%d after_read=%d after_write=%d after_shutdown=%d raw_drain=%d fin=%d bytes=%zu made=%d destroyed=%d reset=%d live=%zu heap=%zu\n",
        inject, p.failures, p.after_read, p.after_write, p.after_shutdown, p.raw_after_failure,
        fin, received, p.made, p.destroyed, p.resets, p.live, p.bytes);
    /* All regression verdicts follow complete teardown. */
    ASSERT_EQ(0, p.run_rc); ASSERT_EQ(1, p.opened); ASSERT_EQ(1, p.messages); ASSERT_EQ(1, p.closed);
    ASSERT_EQ(p.made, p.destroyed); ASSERT_GT(p.made, 0); ASSERT_EQ((size_t)0, p.live); ASSERT_EQ((size_t)0, p.bytes);
    ASSERT_EQ(0, p.after_read); ASSERT_EQ(0, p.after_write); ASSERT_EQ(0, p.after_shutdown);
    ASSERT_EQ(inject, p.failures); ASSERT_EQ(inject ? -1 : 0, p.send_rc);
    if (inject) { ASSERT_EQ(1, fin); ASSERT_EQ(1, p.resets); }
    else { const unsigned char want[] = {0x82, 1, 'Z'}; ASSERT_EQ(sizeof want, received); ASSERT_EQ(0, memcmp(want, reply, sizeof want)); }
}
UTEST(ws_tls_fatal, ignored_failed_send_does_not_read_failed_session) { exercise(utest_result, 1); }
UTEST(ws_tls_fatal, successful_echo_control) { exercise(utest_result, 0); }
UTEST_MAIN();
