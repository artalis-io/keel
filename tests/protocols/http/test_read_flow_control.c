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
#include <keel/wakeup.h>
#include "socket.h"          /* kl_sock_recv_peek: body bytes still waiting on the socket */
#include "atomic_flags.h"    /* reader state set on the loop, checked by the test thread */
#include "platform_thread.h"   /* Keel PAL threads: portable to MSVC */
#include <stdlib.h>
#include <string.h>
#include <time.h>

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

/* A pause from an earlier event in the same batch. The loop is held busy (a watcher sleeps) while a
 * second watcher's wakeup and the rest of the body both become ready, so the next wait captures the
 * two together, the watcher first: it was ready first (epoll, kqueue) and registered before the
 * connection (poll, Windows select()). The watcher pauses the body; the connection's READ, captured
 * before the pause, is dispatched after it. On a readiness loop that READ must read nothing: the
 * pause dropped READ interest, and the resume re-arms it, so the bytes are read then. On a completion
 * loop a receive already completed may deliver its chunk (http_request.h, pause semantics); there the
 * body must only arrive whole. Mode 1 resumes at once, in the same callback: the captured READ reads. */
static KlWakeup       g_sb_block, g_sb_pause;
static KlHttpRequest *g_sb_req;
static int            g_sb_mode;        /* 0 = stay paused until a timer resumes, 1 = resume at once */
static int            g_sb_blocking, g_sb_fired, g_sb_order_ok, g_sb_completion;

static int sb_on_data(KlHttpBodyReader *self, const char *data, size_t len) {
    (void)self; (void)data;
    kl_test_atomic_add(&g_total, (int)len);
    return 0;
}
static KlHttpBodyReader *sb_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    KlHttpBodyReader *r = rfc_factory(alloc, req, ud);
    if (r) r->on_data = sb_on_data;
    g_sb_req = (KlHttpRequest *)req;
    return r;
}
static void sb_resume(void *ud) {
    (void)ud;
    T_STORE(g_resumed, 1);
    kl_http_request_resume_body(g_sb_req);
}
static void sb_block_watch(KlSocketHandle fd, KlEventMask ready, void *ud) {
    (void)fd; (void)ready; (void)ud;
    kl_wakeup_drain(&g_sb_block);
    T_STORE(g_sb_blocking, 1);
    rfc_nap(300);   /* the loop is busy: the pause wakeup and the body bytes both become ready */
}
static void sb_pause_watch(KlSocketHandle fd, KlEventMask ready, void *ud) {
    (void)fd; (void)ready; (void)ud;
    kl_wakeup_drain(&g_sb_pause);
    KlHttpConn *c = kl_http_request_conn(g_sb_req);
    T_STORE(g_sb_completion, c->comp_driven);
    if (!c->comp_driven) {
        /* The precondition: the body is being read, not paused, and its bytes are waiting unread. */
        uint8_t b;
        int waiting = kl_sock_recv_peek(g_srv.ev.sockets, c->stream.fd, &b, 1) > 0;
        T_STORE(g_sb_order_ok, c->state == KL_HTTP_CONN_READING_BODY && !c->stream.read_paused &&
                               waiting && kl_test_atomic_add(&g_total, 0) == RFC_HALF);
    }
    kl_http_request_pause_body(g_sb_req);
    if (g_sb_mode == 1) kl_http_request_resume_body(g_sb_req);
    else                kl_timer_add(c->stream.ctx, 300, sb_resume, NULL);
    T_STORE(g_sb_fired, 1);
}

static int rfc_wait_flag(int *flag, int ms) {
    for (int i = 0; i < ms / 5 && !T_LOAD(*flag); i++) rfc_nap(5);
    return T_LOAD(*flag);
}

static int rfc_read_200(int fd) {
    char buf[512]; size_t got = 0;
    buf[0] = 0;
    while (got < sizeof(buf) - 1) {
        if (kl_test_poll1(fd, 0, 2000) <= 0) break;
        long n = kl_test_sockread(fd, buf + got, sizeof(buf) - 1 - got);
        if (n <= 0) break;
        got += (size_t)n; buf[got] = 0;
        if (strstr(buf, "200 OK")) return 1;
    }
    return 0;
}

typedef struct {
    int setup, order_ok, completion, while_paused, completed_while_paused, ok, total, completed, resumed;
} SbResult;

static SbResult rfc_same_batch_run(int mode, int port) {
    SbResult r;
    memset(&r, 0, sizeof r);
    g_total = g_calls = g_calls_at_pause = g_resumed = g_completed = 0;   /* before the server thread */
    g_sb_mode = mode;
    g_sb_blocking = g_sb_fired = g_sb_order_ok = g_sb_completion = 0;
    g_sb_req = NULL;
    KlHttpServerConfig cfg = { .port = port, .bind_addr = "127.0.0.1" };
    if (kl_http_server_init(&g_srv, &cfg) != 0) return r;
    kl_http_server_route(&g_srv, "POST", "/p", rfc_handler, NULL, sb_factory);
    KlEventCtx *ev = kl_http_server_event_ctx(&g_srv);
    if (kl_wakeup_open(&g_sb_block) != 0) { kl_http_server_free(&g_srv); return r; }
    if (kl_wakeup_open(&g_sb_pause) != 0) {
        kl_wakeup_close(&g_sb_block); kl_http_server_free(&g_srv); return r;
    }
    /* Registered before the connection exists. */
    int wok = kl_watcher_add(ev, g_sb_block.rd, KL_EVENT_READ, sb_block_watch, NULL) == 0 &&
              kl_watcher_add(ev, g_sb_pause.rd, KL_EVENT_READ, sb_pause_watch, NULL) == 0;
    KlPlatThread tid;
    if (wok && kl_plat_thread_create(&tid, rfc_srv_thread, NULL) == 0) {
        for (int i = 0; i < 200 && kl_http_server_bound_port(&g_srv) == 0; i++) rfc_nap(5);
        int fd = rfc_connect(kl_http_server_bound_port(&g_srv));
        if (fd >= 0) {
            char hdr[128];
            int hn = snprintf(hdr, sizeof(hdr),
                              "POST /p HTTP/1.1\r\nHost: x\r\nContent-Length: %d\r\n"
                              "Connection: close\r\n\r\n", RFC_TOTAL);
            static char half[RFC_HALF];
            memset(half, 'A', sizeof(half));
            (void)kl_test_sockwrite(fd, hdr, (size_t)hn);
            (void)kl_test_sockwrite(fd, half, RFC_HALF);
            for (int i = 0; i < 400 && kl_test_atomic_add(&g_total, 0) < RFC_HALF; i++) rfc_nap(5);
            if (kl_test_atomic_add(&g_total, 0) == RFC_HALF) {
                kl_wakeup_signal(&g_sb_block);            /* hold the loop busy */
                if (rfc_wait_flag(&g_sb_blocking, 2000)) {
                    r.setup = 1;
                    kl_wakeup_signal(&g_sb_pause);        /* ready first */
                    memset(half, 'B', sizeof(half));
                    (void)kl_test_sockwrite(fd, half, RFC_HALF);   /* then the rest of the body */
                    if (rfc_wait_flag(&g_sb_fired, 3000)) {
                        rfc_nap(100);                     /* the timer resumes at 300 ms */
                        r.while_paused = kl_test_atomic_add(&g_total, 0);
                        r.completed_while_paused = T_LOAD(g_completed);
                    }
                }
            }
            r.ok = rfc_read_200(fd);
            kl_test_closesock(fd);
        }
        kl_http_server_stop(&g_srv);
        kl_plat_thread_join(&tid);
    }
    r.order_ok = T_LOAD(g_sb_order_ok);
    r.completion = T_LOAD(g_sb_completion);
    r.total = kl_test_atomic_add(&g_total, 0);
    r.completed = T_LOAD(g_completed);
    r.resumed = T_LOAD(g_resumed);
    kl_watcher_del(ev, g_sb_block.rd);
    kl_watcher_del(ev, g_sb_pause.rd);
    kl_http_server_free(&g_srv);
    kl_wakeup_close(&g_sb_block);
    kl_wakeup_close(&g_sb_pause);
    printf("  [same-batch pause mode %d] completion=%d order_ok=%d read while paused=%d "
           "completed while paused=%d total=%d completed=%d\n", mode, r.completion, r.order_ok,
           r.while_paused - RFC_HALF, r.completed_while_paused, r.total, r.completed);
    return r;
}

UTEST(read_flow_control, pause_from_earlier_event_in_batch_reads_nothing) {
    SbResult r = rfc_same_batch_run(0, RFC_PORT + 4);
    ASSERT_EQ(1, r.setup);
    if (!r.completion) {
        ASSERT_EQ(1, r.order_ok);                 /* the batch was [pausing watcher, connection READ] */
        EXPECT_EQ(RFC_HALF, r.while_paused);      /* nothing read while paused */
        EXPECT_EQ(0, r.completed_while_paused);
    }
    EXPECT_EQ(1, r.ok);
    EXPECT_EQ(RFC_TOTAL, r.total);                /* whole once resumed */
    EXPECT_EQ(1, r.completed);
}

UTEST(read_flow_control, pause_then_resume_in_batch_still_reads) {
    SbResult r = rfc_same_batch_run(1, RFC_PORT + 5);
    ASSERT_EQ(1, r.setup);
    if (!r.completion) ASSERT_EQ(1, r.order_ok);
    EXPECT_EQ(RFC_TOTAL, r.while_paused);         /* the captured READ read the rest at once */
    EXPECT_EQ(1, r.ok);
    EXPECT_EQ(RFC_TOTAL, r.total);
    EXPECT_EQ(1, r.completed);
    EXPECT_EQ(0, r.resumed);                      /* no timer: the resume was in the same callback */
}

UTEST_MAIN();
