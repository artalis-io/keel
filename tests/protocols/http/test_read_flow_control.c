/*
 * test_read_flow_control.c: read-side body flow control (kl_http_request_pause_body /
 * kl_http_request_resume_body).
 *
 * A custom body reader pauses after the first chunk and schedules an async resume on a timer.
 * The client sends the body in two halves with a gap, so the server MUST stop reading after the
 * first half (pause), then continue after the timer resumes (READ re-armed / recv re-posted).
 * Verifies: no data lost, on_complete fires, and the pause actually took effect (reading stopped
 * until the timer resumed it). Model-independent: the same test runs over readiness here and
 * over the completion backends via the parity fixture.
 */
#include "utest.h"
#include "../../../src/protocols/http/http_conn_internal.h"
#include <keel/keel.h>
#include "net_compat.h"
#include "atomic_flags.h"    /* reader state set on the loop, checked by the test thread */
#include "platform_thread.h"   /* Keel PAL threads: portable to MSVC */
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <keel/clock.h>
#include "event_builtin.h"   /* the built-in backend, wrapped below to count reported events */
#include "event_caps.h"

#define RFC_PORT 18466
#define RFC_HALF 4096                 /* each half > one TCP segment, forces multi-read */
#define RFC_TOTAL (RFC_HALF * 2)

static void rfc_nap(int ms) {
    kl_test_sleep_ms((unsigned)ms);
}

/* Results recorded by the reader (survive its destroy). */
/* Set by the reader on the loop thread and checked by the test thread while the server runs:
 * accessed through atomic_flags.h. g_calls is loop-thread only. */
static int    g_total;
static int    g_calls;
static int    g_calls_at_pause;       /* on_data call count when the pause was issued */
static int    g_resumed;
static int    g_completed;

typedef struct {
    KlHttpBodyReader base;
    KlAllocator *alloc;
    KlHttpRequest   *req;
    int          paused;
    char         first[16];   /* the first body bytes, read back from on_error */
} PauseReader;

static void rfc_resume(void *ud) {
    PauseReader *r = ud;
    T_STORE(g_resumed, 1);
    kl_http_request_resume_body(r->req);
}

static int rfc_on_data(KlHttpBodyReader *self, const char *data, size_t len) {
    (void)data;
    PauseReader *r = (PauseReader *)self;
    kl_test_atomic_add(&g_total, (int)len);
    g_calls++;
    if (!r->paused) {                 /* pause on the first chunk, resume ~30ms later */
        r->paused = 1;
        T_STORE(g_calls_at_pause, g_calls);
        KlHttpConn *c = kl_http_request_conn(r->req);
        kl_http_request_pause_body(r->req);
        kl_timer_add(c->stream.ctx, 30, rfc_resume, r);
    }
    return 0;
}
static void rfc_on_complete(KlHttpBodyReader *self) { (void)self; T_STORE(g_completed, 1); }
static void rfc_on_error(KlHttpBodyReader *self) { (void)self; }
static void rfc_destroy(KlHttpBodyReader *self) {
    PauseReader *r = (PauseReader *)self;
    kl_free(r->alloc, r, sizeof(*r));
}

static KlHttpBodyReader *rfc_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    (void)ud;
    PauseReader *r = kl_malloc(alloc, sizeof(*r));
    if (!r) return NULL;
    memset(r, 0, sizeof(*r));
    r->alloc = alloc;
    r->req = (KlHttpRequest *)req;   /* factory param is const; req is mutable for pause/resume */
    r->base.on_data = rfc_on_data;
    r->base.on_complete = rfc_on_complete;
    r->base.on_error = rfc_on_error;
    r->base.destroy = rfc_destroy;
    return &r->base;
}

static void rfc_handler(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_json(res, 200, "{\"ok\":true}", 11);
}

static KlHttpServer g_srv;
static void rfc_srv_thread(void *a) { (void)a; kl_http_server_run(&g_srv); return; }

static int rfc_connect(int port) {
    int fd = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) { kl_test_closesock(fd); return -1; }
    return fd;
}

UTEST(read_flow_control, pause_midbody_then_resume) {
    g_total = g_calls = g_calls_at_pause = g_resumed = g_completed = 0;   /* before the server thread */

    KlHttpServerConfig cfg = { .port = RFC_PORT, .bind_addr = "127.0.0.1" };
    ASSERT_EQ(0, kl_http_server_init(&g_srv, &cfg));
    kl_http_server_route(&g_srv, "POST", "/p", rfc_handler, NULL, rfc_factory);

    KlPlatThread tid;
    ASSERT_EQ(0, kl_plat_thread_create(&tid, rfc_srv_thread, NULL));
    for (int i = 0; i < 200 && kl_http_server_bound_port(&g_srv) == 0; i++) rfc_nap(5);
    ASSERT_TRUE(kl_http_server_bound_port(&g_srv) > 0);

    int fd = rfc_connect(kl_http_server_bound_port(&g_srv));
    ASSERT_TRUE(fd >= 0);

    char hdr[128];
    int hn = snprintf(hdr, sizeof(hdr),
                      "POST /p HTTP/1.1\r\nHost: x\r\nContent-Length: %d\r\n"
                      "Connection: close\r\n\r\n", RFC_TOTAL);
    ASSERT_EQ((long)hn, kl_test_sockwrite(fd, hdr, (size_t)hn));

    static char half[RFC_HALF];
    memset(half, 'A', sizeof(half));
    ASSERT_EQ((long)RFC_HALF, kl_test_sockwrite(fd, half, RFC_HALF));  /* first half → on_data → pause */

    /* Window: server reads the first half, pauses, then the 30ms timer resumes it. We haven't
     * sent the second half, so a correct pause means reading is stopped meanwhile. */
    rfc_nap(120);   /* > 30ms resume timer */
    ASSERT_TRUE(T_LOAD(g_calls_at_pause) >= 1);   /* paused after the first chunk(s) arrived */
    ASSERT_EQ(1, T_LOAD(g_resumed));              /* timer resumed reading */
    ASSERT_EQ(0, T_LOAD(g_completed));            /* body not finished: second half not sent yet */

    memset(half, 'B', sizeof(half));
    ASSERT_EQ((long)RFC_HALF, kl_test_sockwrite(fd, half, RFC_HALF));  /* second half → completes */

    /* Read the response (server closes after Connection: close). */
    char buf[512]; size_t got = 0;
    while (got < sizeof(buf) - 1) {
        if (kl_test_poll1(fd, 0, 2000) <= 0) break;
        long n = kl_test_sockread(fd, buf + got, sizeof(buf) - 1 - got);
        if (n <= 0) break;
        got += (size_t)n; buf[got] = 0;
        if (strstr(buf, "200 OK")) break;
    }
    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);

    ASSERT_EQ(RFC_TOTAL, T_LOAD(g_total));   /* no bytes lost across pause/resume */
    ASSERT_EQ(1, T_LOAD(g_completed));       /* orderly finish after resume */

    kl_test_closesock(fd);
    kl_http_server_stop(&g_srv);
    kl_plat_thread_join(&tid);
    kl_http_server_free(&g_srv);
}

/* A body reader that pauses on the first chunk and NEVER resumes. */
static int rfc_pause_forever_on_data(KlHttpBodyReader *self, const char *data, size_t len) {
    (void)data;
    PauseReader *r = (PauseReader *)self;
    kl_test_atomic_add(&g_total, (int)len); g_calls++;
    if (!r->paused) { r->paused = 1; T_STORE(g_calls_at_pause, g_calls); kl_http_request_pause_body(r->req); }
    return 0;
}
static KlHttpBodyReader *rfc_pause_forever_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    (void)ud;
    PauseReader *r = kl_malloc(alloc, sizeof(*r));
    if (!r) return NULL;
    memset(r, 0, sizeof(*r));
    r->alloc = alloc; r->req = (KlHttpRequest *)req;
    r->base.on_data = rfc_pause_forever_on_data;
    r->base.on_complete = rfc_on_complete;
    r->base.on_error = rfc_on_error;
    r->base.destroy = rfc_destroy;
    return &r->base;
}

/* Shutdown-while-paused: a conn parked in read-paused (no outstanding op on completion / READ
 * interest off on readiness) must tear down cleanly on kl_http_server_stop: no hang, no leak, no
 * UAF (the ASan run is the oracle for the last two; join returning is the oracle for no-hang). */
UTEST(read_flow_control, shutdown_while_paused) {
    g_total = g_calls = g_calls_at_pause = g_resumed = g_completed = 0;   /* before the server thread */

    KlHttpServerConfig cfg = { .port = RFC_PORT + 1, .bind_addr = "127.0.0.1" };
    ASSERT_EQ(0, kl_http_server_init(&g_srv, &cfg));
    kl_http_server_route(&g_srv, "POST", "/p", rfc_handler, NULL, rfc_pause_forever_factory);

    KlPlatThread tid;
    ASSERT_EQ(0, kl_plat_thread_create(&tid, rfc_srv_thread, NULL));
    for (int i = 0; i < 200 && kl_http_server_bound_port(&g_srv) == 0; i++) rfc_nap(5);
    ASSERT_TRUE(kl_http_server_bound_port(&g_srv) > 0);

    int fd = rfc_connect(kl_http_server_bound_port(&g_srv));
    ASSERT_TRUE(fd >= 0);
    char hdr[128];
    int hn = snprintf(hdr, sizeof(hdr),
                      "POST /p HTTP/1.1\r\nHost: x\r\nContent-Length: %d\r\n\r\n", RFC_TOTAL);
    ASSERT_EQ((long)hn, kl_test_sockwrite(fd, hdr, (size_t)hn));
    static char half[RFC_HALF];
    memset(half, 'A', sizeof(half));
    ASSERT_EQ((long)RFC_HALF, kl_test_sockwrite(fd, half, RFC_HALF));  /* first half → pause, no resume */

    rfc_nap(80);
    ASSERT_TRUE(T_LOAD(g_calls_at_pause) >= 1);   /* it did pause */
    ASSERT_EQ(0, T_LOAD(g_completed));            /* and never completed (no resume, no more reads) */

    /* Tear down with the conn still paused mid-body. join must return (no hang). */
    kl_test_closesock(fd);
    kl_http_server_stop(&g_srv);
    kl_plat_thread_join(&tid);
    kl_http_server_free(&g_srv);
}

/* Pause/resume after an early answer. The documented flow: on_data pauses the upload, the handler
 * answers before the body ends, a timer later resumes (or pauses again). Outside READING_BODY
 * the calls only set the flag, so the answer keeps its write interest and is delivered whole even
 * when the client reads nothing for a while (the answer backs up into the socket). */
#define RFC_BIG (8u << 20)
static char         *g_big;
static KlHttpRequest *g_ea_req;
static int           g_ea_mode;     /* 1 = resume from the timer, 2 = pause from the timer */
static int           g_ea_fired;

static void rfc_ea_timer(void *ud) {
    (void)ud;
    if (g_ea_mode == 1) kl_http_request_resume_body(g_ea_req);
    else                kl_http_request_pause_body(g_ea_req);
    g_ea_fired = 1;
}

static int rfc_ea_on_data(KlHttpBodyReader *self, const char *data, size_t len) {
    (void)data; (void)len;
    PauseReader *r = (PauseReader *)self;
    if (r->paused) return 0;
    r->paused = 1;
    if (g_ea_mode == 1) kl_http_request_pause_body(r->req);   /* sink full: stop the upload */
    KlHttpConn *c = kl_http_request_conn(r->req);
    KlHttpResponse *res = kl_http_conn_response(c);
    kl_http_response_status(res, 200);
    kl_http_response_body_borrow(res, g_big, RFC_BIG);        /* answer before the upload ends */
    kl_http_request_send_response(r->req);
    kl_timer_add(c->stream.ctx, 50, rfc_ea_timer, NULL);
    return 0;
}
static KlHttpBodyReader *rfc_ea_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    (void)ud;
    PauseReader *r = kl_malloc(alloc, sizeof(*r));
    if (!r) return NULL;
    memset(r, 0, sizeof(*r));
    r->alloc = alloc; r->req = (KlHttpRequest *)req;
    r->base.on_data = rfc_ea_on_data;
    r->base.on_complete = rfc_on_complete;
    r->base.on_error = rfc_on_error;
    r->base.destroy = rfc_destroy;
    return &r->base;
}
static void rfc_ea_handler(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    g_ea_req = req;
    kl_http_request_await_body(req);
}

/* Returns the number of answer body bytes the client received. */
static size_t rfc_early_answer_run(int mode, int port) {
    g_ea_mode = mode; g_ea_fired = 0;
    if (!g_big) { g_big = malloc(RFC_BIG); if (!g_big) return 0; memset(g_big, 'a', RFC_BIG); }
    KlHttpServerConfig cfg = { .port = port, .bind_addr = "127.0.0.1",
                               .read_timeout_ms = 1000, .body_timeout_ms = 60000,
                               .header_timeout_ms = -1 };
    if (kl_http_server_init(&g_srv, &cfg) != 0) return 0;
    kl_http_server_route_streaming_async(&g_srv, "POST", "/up", rfc_ea_handler, NULL, rfc_ea_factory);
    KlPlatThread tid;
    if (kl_plat_thread_create(&tid, rfc_srv_thread, NULL) != 0) { kl_http_server_free(&g_srv); return 0; }
    for (int i = 0; i < 200 && g_srv.bound_port == 0; i++) rfc_nap(5);
    size_t body = 0;
    int fd = rfc_connect(g_srv.bound_port);
    if (fd >= 0) {
        const char *hdr = "POST /up HTTP/1.1\r\nHost: x\r\nContent-Length: 1000000\r\n\r\n";
        (void)kl_test_sockwrite(fd, hdr, strlen(hdr));
        rfc_nap(20);
        static char part[100];
        memset(part, 'b', sizeof(part));
        (void)kl_test_sockwrite(fd, part, sizeof(part));   /* first upload bytes, then wait */
        rfc_nap(300);                                        /* read nothing: the answer backs up */
        static char buf[1 << 16];
        static char head[4096];
        size_t hlen = 0; int in_body = 0;
        while (body < RFC_BIG) {
            if (kl_test_poll1(fd, 0, 2500) <= 0) break;
            long n = kl_test_sockread(fd, buf, sizeof(buf));
            if (n <= 0) break;
            size_t off = 0;
            if (!in_body) {
                while (off < (size_t)n && hlen < sizeof(head) - 1) {
                    head[hlen++] = buf[off++];
                    head[hlen] = 0;
                    if (hlen >= 4 && memcmp(head + hlen - 4, "\r\n\r\n", 4) == 0) { in_body = 1; break; }
                }
            }
            if (in_body) body += (size_t)n - off;
        }
        kl_test_closesock(fd);
    }
    kl_http_server_stop(&g_srv);
    kl_plat_thread_join(&tid);
    kl_http_server_free(&g_srv);
    free(g_big);
    g_big = NULL;
    return body;
}

UTEST(read_flow_control, resume_after_early_answer_keeps_sending) {
    ASSERT_EQ((size_t)RFC_BIG, rfc_early_answer_run(1, RFC_PORT + 2));
    ASSERT_EQ(1, g_ea_fired);
}

UTEST(read_flow_control, pause_after_early_answer_keeps_sending) {
    ASSERT_EQ((size_t)RFC_BIG, rfc_early_answer_run(2, RFC_PORT + 3));
    ASSERT_EQ(1, g_ea_fired);
}

/* ── A client hang-up while the body is paused ──
 * A paused body registers no READ interest. On a readiness loop with KL_EVENT_CAP_HANGUP it watches
 * for the hang-up instead: a reset ends the body with on_error at once (nothing more read); a FIN
 * does not end it (the rest of the body, and the EOF, are read once it resumes); unread data in the
 * socket does not make the loop spin. Elsewhere a paused body ends at its deadline. */

static int      g_hp_errors, g_hp_destroyed, g_hp_resume_ms;
static uint64_t g_hp_error_ms, g_hp_destroy_ms;
static KlHttpRequest *g_hp_req;
static int      g_hp_events;   /* events the loop reported (counting provider) */

static long hp_events(void) { return (long)kl_test_atomic_add(&g_hp_events, 0); }
static int hp_wait(KlEventLoop *l, KlEvent *ev, int max, int timeout_ms) {
    int n = kl_event_wait_builtin(l, ev, max, timeout_ms);
    if (n > 0) kl_test_atomic_add(&g_hp_events, n);
    return n;
}
static const KlEventOps hp_ops = {
    kl_event_init_builtin, kl_event_add_builtin, kl_event_mod_builtin, kl_event_del_builtin,
    hp_wait, kl_event_close_builtin, kl_event_caps_builtin, kl_event_native_provider_builtin, NULL,
};
static const KlEventProvider hp_provider = { &hp_ops, "builtin-counting" };

static void hp_resume(void *ud) { (void)ud; kl_http_request_resume_body(g_hp_req); }
static void (*g_sb_arm_fn)(KlHttpRequest *req);   /* run once, at the first pause */

static int hp_on_data(KlHttpBodyReader *self, const char *data, size_t len) {
    PauseReader *r = (PauseReader *)self;
    kl_test_atomic_add(&g_total, (int)len);
    if (!r->paused) {
        r->paused = 1;
        memcpy(r->first, data, len < sizeof r->first ? len : sizeof r->first);
        g_hp_req = r->req;
        T_STORE(g_calls_at_pause, 1);
        kl_http_request_pause_body(r->req);
        if (g_sb_arm_fn) g_sb_arm_fn(r->req);
        int ms = T_LOAD(g_hp_resume_ms);
        if (ms > 0) kl_timer_add(kl_http_request_conn(r->req)->stream.ctx, (uint64_t)ms, hp_resume, NULL);
    }
    return 0;
}
/* What on_error observed (the contract probe): the committed state, each refusal, and that the
 * request and the reader's data were still readable. */
static int g_hp_probe, g_hp_seen_closed, g_hp_suspend_refused, g_hp_await_refused,
           g_hp_send_refused, g_hp_rawsend_refused, g_hp_req_readable, g_hp_reader_readable;
static void hp_on_error(KlHttpBodyReader *self) {
    PauseReader *r = (PauseReader *)self;
    if (g_hp_probe) {
        KlHttpConn *c = kl_http_request_conn(r->req);
        T_STORE(g_hp_seen_closed, c->state == KL_HTTP_CONN_CLOSED);
        static KlAsyncOp op;
        KlAsyncToken tok;
        memset(&op, 0, sizeof op);
        T_STORE(g_hp_suspend_refused, kl_async_suspend(&g_srv, c, &op, &tok) < 0);
        T_STORE(g_hp_await_refused,
                kl_http_request_await_body(r->req) == -1 && c->state == KL_HTTP_CONN_CLOSED);
        T_STORE(g_hp_send_refused,
                kl_http_request_send_response(r->req) == -1 && c->state == KL_HTTP_CONN_CLOSED);
        KlHttpResponse *res = kl_http_conn_response(c);
        kl_http_response_status(res, 200);
        T_STORE(g_hp_rawsend_refused, kl_http_response_send(res) == -1);
        const char *host = kl_http_request_header(r->req, "Host");
        T_STORE(g_hp_req_readable, host && strcmp(host, "x") == 0);
        T_STORE(g_hp_reader_readable, memcmp(r->first, "AAAAAAAAAAAAAAAA", 16) == 0);
    }
    g_hp_error_ms = kl_monotonic_ms();
    kl_test_atomic_add(&g_hp_errors, 1);
}
static void hp_destroy(KlHttpBodyReader *self) {
    g_hp_destroy_ms = kl_monotonic_ms();
    kl_test_atomic_add(&g_hp_destroyed, 1);
    rfc_destroy(self);
}
static KlHttpBodyReader *hp_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    (void)ud;
    PauseReader *r = kl_malloc(alloc, sizeof(*r));
    if (!r) return NULL;
    memset(r, 0, sizeof(*r));
    r->alloc = alloc; r->req = (KlHttpRequest *)req;
    r->base.on_data = hp_on_data;
    r->base.on_complete = rfc_on_complete;
    r->base.on_error = hp_on_error;
    r->base.destroy = hp_destroy;
    return &r->base;
}

static KlPlatThread g_hp_tid;
static int          g_hp_watch;   /* 1: the loop watches a paused body for the hang-up */
static int          g_hp_completion;

/* Starts a server whose POST /p pauses on its first chunk (resuming after resume_ms, 0 = never);
 * returns a connected client that has sent the head and the first half, once the pause took hold. */
static int hp_start(int body_timeout_ms, int resume_ms) {
    g_total = g_calls = g_calls_at_pause = g_completed = 0;
    g_hp_errors = g_hp_destroyed = 0; g_hp_error_ms = g_hp_destroy_ms = 0; g_hp_events = 0;
    T_STORE(g_hp_resume_ms, resume_ms);
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1",
                               .read_timeout_ms = body_timeout_ms, .body_timeout_ms = body_timeout_ms };
    /* The counting wrapper is the built-in readiness backend; a completion build runs the stock one. */
    KlEventLoop l;
    memset(&l, 0, sizeof l);
    KlAllocator a = kl_allocator_default();
    l.alloc = &a;
    unsigned caps = 0;
    if (kl_event_init(&l) == 0) { caps = kl_event_caps(&l); kl_event_close(&l); }
    if (!(caps & KL_EVENT_CAP_COMPLETION)) cfg.event_provider = &hp_provider;
    g_hp_watch = (caps & KL_EVENT_CAP_HANGUP) && !(caps & KL_EVENT_CAP_COMPLETION);
    g_hp_completion = (caps & KL_EVENT_CAP_COMPLETION) != 0;
    if (kl_http_server_init(&g_srv, &cfg) != 0) return -1;
    kl_http_server_route(&g_srv, "POST", "/p", rfc_handler, NULL, hp_factory);
    if (kl_plat_thread_create(&g_hp_tid, rfc_srv_thread, NULL) != 0) return -1;
    for (int i = 0; i < 200 && kl_http_server_bound_port(&g_srv) == 0; i++) rfc_nap(5);
    int fd = rfc_connect(kl_http_server_bound_port(&g_srv));
    if (fd < 0) return -1;
    char hdr[128];
    int hn = snprintf(hdr, sizeof(hdr),
                      "POST /p HTTP/1.1\r\nHost: x\r\nContent-Length: %d\r\n\r\n", RFC_TOTAL);
    (void)kl_test_sockwrite(fd, hdr, (size_t)hn);
    static char half[RFC_HALF];
    memset(half, 'A', sizeof(half));
    (void)kl_test_sockwrite(fd, half, RFC_HALF);
    for (int i = 0; i < 200 && T_LOAD(g_calls_at_pause) == 0; i++) rfc_nap(5);
    rfc_nap(50);   /* the first half is in; the pause holds */
    return fd;
}
static void hp_stop(void) {
    kl_http_server_stop(&g_srv);
    kl_plat_thread_join(&g_hp_tid);
    kl_http_server_free(&g_srv);
}
static void hp_reset(int fd) {
    struct linger lg;
    lg.l_onoff = 1;
    lg.l_linger = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_LINGER, (const char *)&lg, sizeof lg);
    kl_test_closesock(fd);
}

/* A reset while paused: on_error at once where the loop watches; the body read nothing more. */
static long g_hp_destroy_after;
static int hp_wait_destroyed(int ms) {
    for (int i = 0; i < ms / 10 && kl_test_atomic_add(&g_hp_destroyed, 0) == 0; i++) rfc_nap(10);
    return kl_test_atomic_add(&g_hp_destroyed, 0);
}
static void hp_reset_case(int *ok_prompt, long *ms_out, int *read_after, int behind_unread) {
    int fd = hp_start(3000, 0);
    *ok_prompt = 0; *ms_out = -1; *read_after = -1;
    if (fd < 0) return;
    int before = kl_test_atomic_add(&g_total, 0);
    if (behind_unread) {   /* the rest of the body sits unread in the server's socket */
        static char half[RFC_HALF];
        memset(half, 'B', sizeof(half));
        (void)kl_test_sockwrite(fd, half, RFC_HALF - 1);
        rfc_nap(50);
    }
    uint64_t t0 = kl_monotonic_ms();
    hp_reset(fd);
    int d = hp_wait_destroyed(4500);   /* past the 3 s deadline */
    int n = kl_test_atomic_add(&g_hp_errors, 0);
    if (n) *ms_out = (long)(g_hp_error_ms - t0);
    g_hp_destroy_after = d ? (long)(g_hp_destroy_ms - t0) : -1;
    *read_after = kl_test_atomic_add(&g_total, 0) - before;
    *ok_prompt = n == 1 && *ms_out >= 0 && *ms_out < 1000;
    hp_stop();
}

UTEST(read_flow_control, reset_while_paused_ends_the_body) {
    int prompt; long ms; int read_after;
    hp_reset_case(&prompt, &ms, &read_after, 0);
    printf("  [paused reset] watch=%d on_error %d after %ld ms, destroy after %ld ms, read after pause %d\n",
           g_hp_watch, kl_test_atomic_add(&g_hp_errors, 0), ms, g_hp_destroy_after, read_after);
    ASSERT_EQ(1, kl_test_atomic_add(&g_hp_destroyed, 0));   /* ended exactly once, deadline at worst */
    if (g_hp_watch) {
        ASSERT_EQ(1, kl_test_atomic_add(&g_hp_errors, 0));
        ASSERT_TRUE(prompt);                  /* at once, not at the 3 s deadline */
        ASSERT_EQ(0, read_after);             /* nothing read into the paused body */
    }
}

UTEST(read_flow_control, reset_behind_unread_body_while_paused_ends_the_body) {
    int prompt; long ms; int read_after;
    hp_reset_case(&prompt, &ms, &read_after, 1);
    printf("  [paused reset behind unread] watch=%d on_error %d after %ld ms, destroy after %ld ms, "
           "read after pause %d\n", g_hp_watch, kl_test_atomic_add(&g_hp_errors, 0), ms,
           g_hp_destroy_after, read_after);
    ASSERT_EQ(1, kl_test_atomic_add(&g_hp_destroyed, 0));
    if (g_hp_watch) {
        ASSERT_EQ(1, kl_test_atomic_add(&g_hp_errors, 0));
        ASSERT_TRUE(prompt);
        ASSERT_EQ(0, read_after);
    }
}

/* on_error from a paused body's reset is a notification after the close is committed: inside it
 * the connection is already CLOSED, kl_async_suspend / kl_http_request_await_body /
 * kl_http_request_send_response return -1 and change nothing, kl_http_response_send returns -1, and the request and the reader's data are still
 * readable (ASan: no use after free). */
UTEST(read_flow_control, reset_while_paused_on_error_sees_a_committed_close) {
    g_hp_probe = 1;
    g_hp_seen_closed = g_hp_suspend_refused = g_hp_await_refused = g_hp_send_refused = 0;
    g_hp_rawsend_refused = 0;
    g_hp_req_readable = g_hp_reader_readable = 0;
    int fd = hp_start(3000, 0);
    ASSERT_TRUE(fd >= 0);
    hp_reset(fd);
    int d = hp_wait_destroyed(4500);
    g_hp_probe = 0;
    hp_stop();
    ASSERT_EQ(1, d);
    if (!g_hp_watch) return;   /* no watch: the deadline ends it, without on_error */
    ASSERT_EQ(1, kl_test_atomic_add(&g_hp_errors, 0));
    EXPECT_EQ(1, T_LOAD(g_hp_seen_closed));
    EXPECT_EQ(1, T_LOAD(g_hp_suspend_refused));
    EXPECT_EQ(1, T_LOAD(g_hp_await_refused));
    EXPECT_EQ(1, T_LOAD(g_hp_send_refused));
    EXPECT_EQ(1, T_LOAD(g_hp_rawsend_refused));   /* the response is unbound from the wire */
    EXPECT_EQ(1, T_LOAD(g_hp_req_readable));
    EXPECT_EQ(1, T_LOAD(g_hp_reader_readable));
    EXPECT_EQ(1, kl_test_atomic_add(&g_hp_destroyed, 0));   /* released once */
}

/* A FIN while paused (the whole body sent, then the client's half-close): the body is not ended
 * or failed; the resume reads the rest and completes it, and the client receives the answer. */
UTEST(read_flow_control, fin_while_paused_does_not_end_the_body) {
    int fd = hp_start(5000, 800);
    ASSERT_TRUE(fd >= 0);
    int before = kl_test_atomic_add(&g_total, 0);
    static char half[RFC_HALF];
    memset(half, 'B', sizeof(half));
    ASSERT_EQ((long)RFC_HALF, kl_test_sockwrite(fd, half, RFC_HALF));
    shutdown(fd, 1 /* SHUT_WR / SD_SEND */);
    rfc_nap(500);   /* well before the 800 ms resume */
    printf("  [paused FIN] watch=%d errors %d, completed %d, read while paused %d\n", g_hp_watch,
           kl_test_atomic_add(&g_hp_errors, 0), T_LOAD(g_completed),
           kl_test_atomic_add(&g_total, 0) - before);
    EXPECT_EQ(0, kl_test_atomic_add(&g_hp_errors, 0));       /* not failed by the FIN */
    EXPECT_EQ(0, T_LOAD(g_completed));                       /* and not read on */
    EXPECT_EQ(0, kl_test_atomic_add(&g_total, 0) - before);
    char buf[512]; size_t got = 0;
    buf[0] = 0;
    while (got < sizeof(buf) - 1) {
        if (kl_test_poll1(fd, 0, 3000) <= 0) break;
        long n = kl_test_sockread(fd, buf + got, sizeof(buf) - 1 - got);
        if (n <= 0) break;
        got += (size_t)n; buf[got] = 0;
        if (strstr(buf, "200 OK")) break;
    }
    EXPECT_TRUE(strstr(buf, "200 OK") != NULL);   /* the half-closed client still gets the answer */
    EXPECT_EQ(RFC_TOTAL, kl_test_atomic_add(&g_total, 0));
    EXPECT_EQ(1, T_LOAD(g_completed));
    EXPECT_EQ(0, kl_test_atomic_add(&g_hp_errors, 0));
    kl_test_closesock(fd);
    hp_stop();
}

/* A FIN while paused with part of the body never sent: the resume reads to the EOF, and only then
 * does the body end, as an unpaused body would (readiness: on_error; a completion loop releases the
 * connection at the EOF with destroy alone). */
UTEST(read_flow_control, fin_while_paused_short_body_fails_after_resume) {
    int fd = hp_start(5000, 600);
    ASSERT_TRUE(fd >= 0);
    shutdown(fd, 1);
    rfc_nap(400);
    EXPECT_EQ(0, kl_test_atomic_add(&g_hp_errors, 0));      /* not before the resume */
    EXPECT_EQ(0, kl_test_atomic_add(&g_hp_destroyed, 0));
    EXPECT_EQ(1, hp_wait_destroyed(2000));                  /* the resume reads the EOF */
    printf("  [paused FIN short] completion=%d on_error %d, destroyed %d\n", g_hp_completion,
           kl_test_atomic_add(&g_hp_errors, 0), kl_test_atomic_add(&g_hp_destroyed, 0));
    if (!g_hp_completion) EXPECT_EQ(1, kl_test_atomic_add(&g_hp_errors, 0));
    kl_test_closesock(fd);
    hp_stop();
}

/* Unread body in the socket while paused, the client neither sending more nor closing (and then
 * half-closing behind the unread bytes): the loop does not spin. Counted as the events the loop
 * reports over 2 s each; a level-triggered READ or hang-up report would give thousands. */
UTEST(read_flow_control, unread_body_while_paused_does_not_spin) {
    int fd = hp_start(10000, 0);
    ASSERT_TRUE(fd >= 0);
    static char half[RFC_HALF];
    memset(half, 'B', sizeof(half));
    ASSERT_EQ((long)(RFC_HALF - 1), kl_test_sockwrite(fd, half, RFC_HALF - 1));
    rfc_nap(100);
    long e0 = hp_events();
    rfc_nap(2000);
    long e1 = hp_events();
    shutdown(fd, 1);   /* a FIN behind the unread bytes */
    rfc_nap(2000);
    long e2 = hp_events();
    printf("  [paused unread] watch=%d events over 2 s: %ld; after a FIN behind them: %ld\n",
           g_hp_watch, e1 - e0, e2 - e1);
    EXPECT_TRUE(e1 - e0 < 50);
    EXPECT_TRUE(e2 - e1 < 50);
    EXPECT_EQ(0, kl_test_atomic_add(&g_hp_errors, 0));
    EXPECT_EQ(0, T_LOAD(g_completed));
    kl_test_closesock(fd);
    hp_stop();
}

/* The interest rule itself: READ unless paused; paused, the hang-up alone where the loop can watch
 * it, until a FIN was seen; never READ while paused. */
UTEST(read_flow_control, body_interest_rule) {
    static KlHttpConn c;
    memset(&c, 0, sizeof c);
    for (int hup = 0; hup <= 1; hup++) {
        c.stream.read_paused = 0; c.body_peer_fin = 0;
        EXPECT_EQ((int)KL_EVENT_READ, (int)kl_http_conn_body_interest(&c, hup));
        c.body_peer_fin = 1;
        EXPECT_EQ((int)KL_EVENT_READ, (int)kl_http_conn_body_interest(&c, hup));
        c.stream.read_paused = 1; c.body_peer_fin = 0;
        EXPECT_EQ(hup ? (int)KL_EVENT_HANGUP : 0, (int)kl_http_conn_body_interest(&c, hup));
        c.body_peer_fin = 1;
        EXPECT_EQ(0, (int)kl_http_conn_body_interest(&c, hup));
    }
    /* The derived quiet condition: no interest at all after a FIN, on a loop that watches. */
    for (int hup = 0; hup <= 1; hup++)
        for (int st = 0; st <= 1; st++)
            for (int paused = 0; paused <= 1; paused++)
                for (int fin = 0; fin <= 1; fin++) {
                    c.state = st ? KL_HTTP_CONN_READING_BODY : KL_HTTP_CONN_SENDING;
                    c.stream.read_paused = paused; c.body_peer_fin = fin;
                    int want = hup && st && kl_http_conn_body_interest(&c, hup) == 0;
                    EXPECT_EQ(want, kl_http_conn_body_quiet(&c, hup));
                }
}

/* A FIN behind unread body bytes while paused, then a reset. After the FIN the body is registered
 * with no interest; epoll and poll still report the reset (HUP/ERR, mapped to READ). Nothing may be
 * read into the paused body: on those loops the reset ends it (on_error) without reading; where the
 * reset is not reported after a FIN (kqueue, the loops without the watch) it ends at its deadline. */
UTEST(read_flow_control, fin_then_reset_while_paused_reads_nothing) {
    int fd = hp_start(3000, 0);
    ASSERT_TRUE(fd >= 0);
    int before = kl_test_atomic_add(&g_total, 0);
    static char half[RFC_HALF];
    memset(half, 'B', sizeof(half));
    ASSERT_EQ((long)(RFC_HALF - 1), kl_test_sockwrite(fd, half, RFC_HALF - 1));
    rfc_nap(100);
    shutdown(fd, 1);
    rfc_nap(300);
    int read_fin = kl_test_atomic_add(&g_total, 0) - before;
    uint64_t t0 = kl_monotonic_ms();
    hp_reset(fd);
    int d = hp_wait_destroyed(4500);
    int read_rst = kl_test_atomic_add(&g_total, 0) - before;
    int errs = kl_test_atomic_add(&g_hp_errors, 0);
    long ms = d ? (long)(g_hp_destroy_ms - t0) : -1L;
    printf("  [paused FIN then reset] watch=%d read after FIN %d, after reset %d, on_error %d, "
           "destroy after %ld ms\n", g_hp_watch, read_fin, read_rst, errs, ms);
    hp_stop();
    EXPECT_EQ(0, read_fin);
    EXPECT_EQ(0, read_rst);        /* nothing read into the paused body */
    EXPECT_EQ(1, d);               /* ended once, by the deadline at the latest */
    EXPECT_TRUE(errs <= 1);
#if defined(__linux__)
    if (g_hp_watch) {              /* epoll, Linux poll: the forced HUP/ERR ends it at once */
        EXPECT_EQ(1, errs);
        EXPECT_TRUE(ms >= 0 && ms < 1000);
    }
#endif
}

/* A same-batch stale READ after a FIN (epoll and Linux poll, where the batch order below is what the
 * loop reports). A paused body sees its FIN (no interest registered). A timer signals a watcher's
 * wakeup, then resumes the body (READ registered; the body's data and EOF are readable), so the next
 * wait reports the watcher and then the connection. The watcher pauses the body again (no interest
 * again) before the connection's READ, genuine data, is dispatched: that READ must not be taken for a
 * reset (the quiet condition is snapshotted at the wait, when the body was not paused). Elsewhere the
 * order differs or the hang-up is not watched, and the case is not run. */
#if defined(__linux__)
#include <keel/wakeup.h>
static KlWakeup g_sb_wk;
static int g_sb_watcher_fired, g_sb_order_ok, g_sb_fin_seen;
static void sb_watch(KlSocketHandle fd, KlEventMask ready, void *ud) {
    (void)fd; (void)ready; (void)ud;
    kl_wakeup_drain(&g_sb_wk);
    kl_test_atomic_add(&g_sb_watcher_fired, 1);
    if (kl_test_atomic_add(&g_hp_destroyed, 0)) return;   /* the request is gone: touch nothing */
    KlHttpConn *c = kl_http_request_conn(g_hp_req);
    kl_watcher_del(c->stream.ctx, g_sb_wk.rd);
    /* The connection was resumed (READ registered) and is about to be dispatched in this batch. */
    T_STORE(g_sb_order_ok, c->state == KL_HTTP_CONN_READING_BODY && !c->stream.read_paused);
    if (T_LOAD(g_sb_order_ok)) kl_http_request_pause_body(g_hp_req);
}
static void sb_timer(void *ud) {
    (void)ud;
    if (kl_test_atomic_add(&g_hp_destroyed, 0)) return;
    T_STORE(g_sb_fin_seen, kl_http_request_conn(g_hp_req)->body_peer_fin);
    kl_wakeup_signal(&g_sb_wk);
    kl_http_request_resume_body(g_hp_req);
}
static void sb_arm(KlHttpRequest *req) {
    KlEventCtx *ctx = kl_http_request_conn(req)->stream.ctx;
    (void)kl_watcher_add(ctx, g_sb_wk.rd, KL_EVENT_READ, sb_watch, NULL);
    kl_timer_add(ctx, 600, sb_timer, NULL);
}
UTEST(read_flow_control, same_batch_repause_after_fin_is_not_a_reset) {
    g_sb_watcher_fired = g_sb_order_ok = g_sb_fin_seen = 0;
    ASSERT_EQ(0, kl_wakeup_open(&g_sb_wk));
    g_sb_arm_fn = sb_arm;
    int fd = hp_start(5000, 0);
    g_sb_arm_fn = NULL;
    ASSERT_TRUE(fd >= 0);
    static char half[RFC_HALF];
    memset(half, 'B', sizeof(half));
    ASSERT_EQ((long)RFC_HALF, kl_test_sockwrite(fd, half, RFC_HALF));
    shutdown(fd, 1);
    rfc_nap(1100);   /* the FIN is noted; at 600 ms the timer resumes, the watcher re-pauses */
    int errs = kl_test_atomic_add(&g_hp_errors, 0);
    printf("  [same-batch re-pause] watch=%d fin_seen=%d watcher=%d order_ok=%d on_error %d\n",
           g_hp_watch, T_LOAD(g_sb_fin_seen), kl_test_atomic_add(&g_sb_watcher_fired, 0),
           T_LOAD(g_sb_order_ok), errs);
    kl_test_closesock(fd);
    hp_stop();
    kl_wakeup_close(&g_sb_wk);
    if (!g_hp_watch) return;
    EXPECT_EQ(1, T_LOAD(g_sb_fin_seen));
    EXPECT_EQ(1, T_LOAD(g_sb_order_ok));   /* the case was exercised: watcher first, then the READ */
    EXPECT_EQ(0, errs);                    /* the genuine READ was not taken for a reset */
}
#endif

UTEST_MAIN();
