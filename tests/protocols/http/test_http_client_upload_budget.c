/* Finite uploads must yield to other ready work. Every identity-TLS positive write
 * below delegates to the socket first; no readiness record is hidden in a mock queue. */
#include "utest.h"
#include <keel/keel.h>
#include <keel/wakeup.h>
#include "net_compat.h"
#include "platform_thread.h"
#include "platform_socket.h"
#include "socket.h"
#include <string.h>
#include <stdio.h>

#define UP_CHUNKS 256u
#define UP_CAPTURE 8192u

typedef struct UploadProbe UploadProbe;
typedef struct {
    KlTls base;
    KlAllocator alloc;
    UploadProbe *probe;
    const KlSocketProvider *sockets;
    int fatal;
} UploadTls;
KL_STATIC_ASSERT_ALLOC_ALIGN(UploadTls);

struct UploadProbe {
    KlAllocator inner, alloc;
    KlTlsConfig tls_cfg;
    KlEventCtx ev;
    KlHttpClient *client;
    KlPlatThread thread;
    KlSocketHandle listener;
    KlWakeup fair;
    int port, started, initialized, stream, cancel, oom, free_done, early;
    int callbacks, error, status, cancelled, timer_calls, fair_calls, peer_bad, loop_bad;
    int destroys, fail_realloc, failed_realloc, live, zero_once, zeros;
    size_t step, zero_step, blocked_len;
    unsigned char blocked[UP_CAPTURE];
    size_t bytes, cap_write, pulls, writes, accepted, timer_at, fair_at;
    size_t got, head_len;
    int64_t probe_timer;
    unsigned char capture[UP_CAPTURE];
    char body[1024];
};

static void *up_alloc(void *v, size_t n) {
    UploadProbe *p = v;
    void *m = kl_malloc(&p->inner, n);
    if (m) { p->live++; p->bytes += n; }
    return m;
}
static void *up_realloc(void *v, void *m, size_t old, size_t n) {
    UploadProbe *p = v;
    if (p->fail_realloc) {
        p->fail_realloc = 0;
        p->failed_realloc++;
        return NULL;
    }
    void *q = kl_realloc(&p->inner, m, old, n);
    if (q) {
        if (!m) p->live++;
        p->bytes = p->bytes - old + n;
    }
    return q;
}
static void up_free(void *v, void *m, size_t n) {
    UploadProbe *p = v;
    if (m) { p->live--; p->bytes -= n; }
    kl_free(&p->inner, m, n);
}
static void up_unused(void *v) { (void)v; }
static void up_timer(void *v) {
    UploadProbe *p = v;
    p->probe_timer = -1;
    p->timer_calls++;
    p->timer_at = p->stream ? p->pulls : p->writes;
    if (p->cancel) {
        kl_http_client_cancel(p->client);
        p->cancelled = 1;
    }
}
static void up_fair(KlSocketHandle fd, KlEventMask ready, void *v) {
    UploadProbe *p = v;
    if (!(ready & KL_EVENT_READ) || fd != p->fair.rd) {
        p->loop_bad = 20;
        return;
    }
    kl_wakeup_drain(&p->fair);
    p->fair_calls++;
    p->fair_at = p->stream ? p->pulls : p->writes;
    kl_watcher_del(&p->ev, fd);
}
static int up_prime(UploadProbe *p) {
    if (p->probe_timer >= 0 || p->timer_calls) return 0;
    p->probe_timer = kl_timer_add(&p->ev, 0, up_timer, p);
    if (p->probe_timer < 0) return -1;
    kl_wakeup_signal(&p->fair);
    if (p->oom) {
        /* Fill the existing heap, then fail only its next growth. No new timer may
         * remove the upload bound by retrying inline when allocation fails. */
        while (p->ev.timer_count < p->ev.timer_cap)
            if (kl_timer_add(&p->ev, 60000, up_unused, p) < 0) return -1;
        p->fail_realloc = 1;
    }
    return 0;
}
static kl_ssize_t up_produce(char *b, size_t n, void *v) {
    UploadProbe *p = v;
    p->pulls++;
    if (p->pulls == 1 && up_prime(p) < 0) return -1;
    if (p->pulls > UP_CHUNKS) return 0;
    if (!n) return -1;
    b[0] = 'U';
    return 1;
}
static KlTlsResult up_handshake(KlTls *s, KlSocketHandle fd) {
    (void)s; (void)fd;
    return KL_TLS_OK;
}
static void up_bind(KlTls *s, const KlSocketProvider *sp) { ((UploadTls *)s)->sockets = sp; }
static int up_host(KlTls *s, const char *h) { (void)s; return strcmp(h, "127.0.0.1") ? -1 : 0; }
static kl_ssize_t up_write(KlTls *s, KlSocketHandle fd, const void *b, size_t n) {
    UploadTls *t = (UploadTls *)s;
    UploadProbe *p = t->probe;
    if (t->fatal) return -1;
    if (p->zero_once && !p->zeros) {
        if (n > sizeof(p->blocked)) { t->fatal = 1; return -1; }
        memcpy(p->blocked, b, n);
        p->blocked_len = n;
        p->zero_step = p->step;
        p->zeros++;
        return 0;   /* one finite protocol preparation step, no accepted bytes */
    }
    if (p->blocked_len) {
        if (p->step == p->zero_step || n < p->blocked_len || memcmp(b, p->blocked, p->blocked_len)) {
            p->loop_bad = 21;
            t->fatal = 1;
            return -1;
        }
    }
    if (n > p->cap_write) n = p->cap_write;
    kl_ssize_t r = kl_sock_send(t->sockets, fd, b, n);
    if (r > 0) {
        p->blocked_len = 0;
        p->writes++;
        p->accepted += (size_t)r;
        if (!p->stream && p->writes == 1 && up_prime(p) < 0) { t->fatal = 1; return -1; }
    } else if (r < 0 && kl_sock_io_status(t->sockets) == KL_IO_WOULD_BLOCK) return 0;
    if (r <= 0) { t->fatal = 1; return -1; }
    return r;
}
static kl_ssize_t up_read(KlTls *s, KlSocketHandle fd, void *b, size_t n) {
    UploadTls *t = (UploadTls *)s;
    if (t->fatal) return -1;
    kl_ssize_t r = kl_sock_recv(t->sockets, fd, b, n);
    if (r < 0 && kl_sock_io_status(t->sockets) == KL_IO_WOULD_BLOCK) return 0;
    if (r <= 0) t->fatal = 1;
    return r > 0 ? r : -1;
}
static size_t up_pending(KlTls *s) { (void)s; return 0; }
static KlTlsResult up_shutdown(KlTls *s, KlSocketHandle fd) { (void)fd; return ((UploadTls *)s)->fatal ? KL_TLS_ERROR : KL_TLS_OK; }
static void up_reset(KlTls *s) { ((UploadTls *)s)->fatal = 0; }
static void up_destroy(KlTls *s) {
    UploadTls *t = (UploadTls *)s;
    t->probe->destroys++;
    KlAllocator a = t->alloc;
    kl_free(&a, t, sizeof(*t));
}
static KlTls *up_factory(KlTlsCtx *ctx, KlAllocator *a) {
    UploadTls *t = kl_malloc(a, sizeof(*t));
    if (!t) return NULL;
    memset(t, 0, sizeof(*t));
    t->alloc = *a;
    t->probe = (UploadProbe *)ctx;
    t->base = (KlTls){ .handshake = up_handshake, .read = up_read, .write = up_write,
        .pending = up_pending, .shutdown = up_shutdown, .reset = up_reset,
        .destroy = up_destroy, .set_hostname = up_host, .set_socket_provider = up_bind };
    return &t->base;
}
static int up_reply(KlSocketHandle fd, int early) {
    const char *s = early
        ? "HTTP/1.1 103 Early Hints\r\n\r\nHTTP/1.1 413 Content Too Large\r\nContent-Length: 3\r\nConnection: close\r\n\r\nno!"
        : "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
    size_t left = strlen(s);
    while (left) {
        long n = kl_test_sockwrite(fd, s, left);
        if (n <= 0) return -1;
        s += n;
        left -= (size_t)n;
    }
    return 0;
}
static void up_peer(void *v) {
    UploadProbe *p = v;
    if (kl_test_poll1(p->listener, 0, 5000) <= 0) { p->peer_bad = 1; return; }
    KlSocketHandle fd = kl_sockdef_accept(p->listener, NULL);
    if (!kl_handle_valid(fd)) { p->peer_bad = 2; return; }
    kl_sockdef_set_nosigpipe(fd);
    int replied = 0, complete = 0;
    while (p->got < sizeof(p->capture) && kl_test_poll1(fd, 0, 5000) > 0) {
        long n = kl_test_sockread(fd, p->capture + p->got, sizeof(p->capture) - p->got);
        if (n <= 0) break;
        if ((size_t)n > sizeof(p->capture) - p->got) { p->peer_bad = 4; break; }
        p->got += (size_t)n;
        if (!p->head_len) {
            for (size_t i = 3; i < p->got; i++)
                if (!memcmp(p->capture + i - 3, "\r\n\r\n", 4)) { p->head_len = i + 1; break; }
        }
        if (p->head_len && p->early && !replied) { (void)up_reply(fd, 1); replied = 1; }
        size_t body = p->head_len ? p->got - p->head_len : 0;
        if (p->head_len && ((!p->stream && body == sizeof(p->body)) ||
            (p->stream && body >= 5 && !memcmp(p->capture + p->got - 5, "0\r\n\r\n", 5)))) {
            complete = 1;
            if (!replied) (void)up_reply(fd, 0);
            break;
        }
    }
    if (!complete && !p->cancel && !p->oom) p->peer_bad = 3;
    kl_test_closesock(fd);
}
static void up_done(KlHttpClient *c, void *v) {
    UploadProbe *p = v;
    p->callbacks++;
    p->error = kl_http_client_last_error(c);
    const KlHttpClientResponse *r = kl_http_client_response(c);
    p->status = r ? r->status : 0;
    if (p->free_done) { kl_http_client_free(c); p->client = NULL; }
}
static int up_run(UploadProbe *p) {
    p->listener = KL_INVALID_SOCKET;
    p->fair = (KlWakeup){ KL_INVALID_SOCKET, KL_INVALID_SOCKET };
    p->probe_timer = -1;
    p->inner = kl_allocator_default();
    memset(p->body, 'B', sizeof(p->body));
    if (kl_internal_plat_socket_runtime_init() != 0) return -1;
    p->listener = kl_sockdef_socket(AF_INET, SOCK_STREAM, 0);
    if (!kl_handle_valid(p->listener)) return -1;
    const uint8_t ip[4] = {127,0,0,1};
    KlSockAddr address;
    if (kl_sockaddr_from_ipv4(&address, ip, 0) < 0 || kl_sockdef_bind(p->listener, &address) < 0 ||
        kl_sockdef_listen(p->listener, 1) < 0 || kl_sockdef_get_local_addr(p->listener, &address) < 0)
        return -1;
    p->port = kl_sockaddr_port(&address);
    p->alloc = (KlAllocator){ up_alloc, up_realloc, up_free, p };
    if (kl_event_ctx_init(&p->ev, &p->alloc) < 0) return -1;
    p->initialized = 1;
    if (kl_wakeup_open(&p->fair) < 0 ||
        kl_watcher_add(&p->ev, p->fair.rd, KL_EVENT_READ, up_fair, p) < 0) return -1;
    if (kl_internal_plat_thread_create(&p->thread, up_peer, p) < 0) return -1;
    p->started = 1;
    p->tls_cfg = (KlTlsConfig){ .ctx = (KlTlsCtx *)p, .factory = up_factory };
    KlHttpClientConfig cfg = { .tls = &p->tls_cfg, .timeout_ms = 3000 };
    KlHttpClientStreamCfg stream = { .body_read = up_produce, .user_data = p };
    char url[96];
    int n = snprintf(url, sizeof(url), "https://127.0.0.1:%d/", p->port);
    if (n < 0 || (size_t)n >= sizeof(url)) return -1;
    p->client = kl_http_client_start_s(&p->ev, &p->alloc, &cfg, "POST", url, NULL, 0,
        p->stream ? NULL : p->body, p->stream ? 0 : sizeof(p->body),
        p->stream ? &stream : NULL, up_done, p);
    if (!p->client) return -1;
    uint64_t start = kl_monotonic_ms();
    while (!p->callbacks && !p->cancelled && kl_monotonic_ms() - start < 5000) {
        p->step++;
        if (kl_event_ctx_run(&p->ev, 16, 10) < 0) return -1;
    }
    if (p->client) { kl_http_client_free(p->client); p->client = NULL; }
    if (p->probe_timer >= 0) kl_timer_cancel(&p->ev, p->probe_timer);
    for (int i = 0; i < 3; i++) (void)kl_event_ctx_run(&p->ev, 16, 0);
    return p->loop_bad ? -1 : 0;
}
static void up_finish(UploadProbe *p) {
    if (p->client) { kl_http_client_cancel(p->client); kl_http_client_free(p->client); }
    if (p->initialized) {
        if (kl_handle_valid(p->fair.rd)) kl_watcher_del(&p->ev, p->fair.rd);
        kl_event_ctx_free(&p->ev);
    }
    if (p->started) kl_internal_plat_thread_join(&p->thread);
    if (kl_handle_valid(p->listener)) kl_test_closesock(p->listener);
    kl_wakeup_close(&p->fair);
}
static int up_body_valid(const UploadProbe *p) {
    if (!p->head_len || p->got < p->head_len) return 0;
    const unsigned char *b = p->capture + p->head_len;
    size_t n = p->got - p->head_len;
    if (!p->stream) return n == sizeof(p->body) && !memcmp(b, p->body, n);
    if (n != UP_CHUNKS * 6u + 5u) return 0;
    for (size_t i = 0; i < UP_CHUNKS; i++) if (memcmp(b + i * 6u, "1\r\nU\r\n", 6)) return 0;
    return !memcmp(b + UP_CHUNKS * 6u, "0\r\n\r\n", 5);
}

UTEST(upload_budget, streamed_positive_writes_yield_to_ready_work) {
    UploadProbe p = { .stream = 1, .cap_write = 3 };
    int r = up_run(&p); up_finish(&p);
    ASSERT_EQ(r, 0); ASSERT_EQ(p.peer_bad, 0); ASSERT_EQ(p.callbacks, 1);
    ASSERT_EQ(p.error, 0); ASSERT_EQ(p.status, 200); ASSERT_EQ(p.destroys, 1);
    ASSERT_TRUE(up_body_valid(&p)); ASSERT_EQ(p.pulls, (size_t)UP_CHUNKS + 1);
    ASSERT_EQ(p.timer_calls, 1); ASSERT_LT(p.timer_at, (size_t)UP_CHUNKS);
    ASSERT_EQ(p.fair_calls, 1); ASSERT_LT(p.fair_at, (size_t)UP_CHUNKS);
    ASSERT_EQ(p.live, 0); ASSERT_EQ(p.bytes, (size_t)0);
}
UTEST(upload_budget, buffered_partial_positives_yield_without_losing_bytes) {
    UploadProbe p = { .cap_write = 1 };
    int r = up_run(&p); up_finish(&p);
    ASSERT_EQ(r, 0); ASSERT_EQ(p.peer_bad, 0); ASSERT_EQ(p.error, 0);
    ASSERT_EQ(p.status, 200); ASSERT_TRUE(up_body_valid(&p));
    ASSERT_EQ(p.timer_calls, 1); ASSERT_LT(p.timer_at, p.writes);
    ASSERT_EQ(p.fair_calls, 1); ASSERT_LT(p.fair_at, p.writes);
    ASSERT_EQ(p.live, 0); ASSERT_EQ(p.bytes, (size_t)0);
}
UTEST(upload_budget, cancellation_retires_owned_continuation) {
    UploadProbe p = { .stream = 1, .cap_write = 3, .cancel = 1 };
    int r = up_run(&p); up_finish(&p);
    ASSERT_EQ(r, 0); ASSERT_EQ(p.cancelled, 1); ASSERT_EQ(p.callbacks, 0);
    ASSERT_LT(p.pulls, (size_t)UP_CHUNKS); ASSERT_EQ(p.destroys, 1);
    ASSERT_EQ(p.live, 0); ASSERT_EQ(p.bytes, (size_t)0);
}
UTEST(upload_budget, continuation_allocation_failure_is_terminal) {
    UploadProbe p = { .stream = 1, .cap_write = 3, .oom = 1 };
    int r = up_run(&p); up_finish(&p);
    ASSERT_EQ(r, 0); ASSERT_EQ(p.failed_realloc, 1); ASSERT_EQ(p.callbacks, 1);
    ASSERT_EQ(p.error, (int)KL_ERR_ALLOC); ASSERT_EQ(p.status, 0);
    ASSERT_LT(p.pulls, (size_t)UP_CHUNKS); ASSERT_EQ(p.destroys, 1);
    ASSERT_EQ(p.live, 0); ASSERT_EQ(p.bytes, (size_t)0);
}
UTEST(upload_budget, informational_and_early_final_response_is_preserved) {
    UploadProbe p = { .stream = 1, .cap_write = 3, .early = 1, .free_done = 1 };
    int r = up_run(&p); up_finish(&p);
    ASSERT_EQ(r, 0); ASSERT_EQ(p.error, 0); ASSERT_EQ(p.status, 413);
    ASSERT_EQ(p.callbacks, 1); ASSERT_EQ(p.destroys, 1); ASSERT_TRUE(up_body_valid(&p));
    ASSERT_EQ(p.live, 0); ASSERT_EQ(p.bytes, (size_t)0);
}
UTEST(upload_budget, zero_write_waits_for_a_later_event_and_retries_exact_prefix) {
    UploadProbe p = { .stream = 1, .cap_write = 3, .zero_once = 1 };
    int r = up_run(&p); up_finish(&p);
    ASSERT_EQ(r, 0); ASSERT_EQ(p.zeros, 1); ASSERT_EQ(p.error, 0);
    ASSERT_EQ(p.status, 200); ASSERT_TRUE(up_body_valid(&p));
    ASSERT_EQ(p.destroys, 1); ASSERT_EQ(p.live, 0); ASSERT_EQ(p.bytes, (size_t)0);
}
UTEST(upload_budget, allocation_failure_callback_can_free_the_client) {
    UploadProbe p = { .stream = 1, .cap_write = 3, .oom = 1, .free_done = 1 };
    int r = up_run(&p); up_finish(&p);
    ASSERT_EQ(r, 0); ASSERT_EQ(p.failed_realloc, 1); ASSERT_EQ(p.callbacks, 1);
    ASSERT_EQ(p.error, (int)KL_ERR_ALLOC); ASSERT_EQ(p.destroys, 1);
    ASSERT_TRUE(p.client == NULL); ASSERT_EQ(p.live, 0); ASSERT_EQ(p.bytes, (size_t)0);
}
UTEST_MAIN();
