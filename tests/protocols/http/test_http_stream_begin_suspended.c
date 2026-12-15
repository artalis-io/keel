/*
 * test_http_stream_begin_suspended.c: an HTTP/1.x stream begun out of frame, through the token,
 * while its connection is suspended.
 *
 * The handler suspends and returns without beginning anything. Later, from a timer (no frame drives
 * the connection), the producer fetches the connection with kl_async_conn(token), takes its response
 * with kl_http_conn_response, sets a header and begins the stream, then writes it from further ticks
 * and ends it. Beginning is in the same eligibility class as the body writes and end_stream: it needs
 * the pending suspension's token and the loop's execution context, never a frame.
 *
 * Covered:
 *   - the head (with the header set out of frame) reaches the client before any body byte; on a
 *     readiness loop every send inside the begin is refused (plaintext: a wrapping socket provider;
 *     TLS: the mock's WANT_WRITE knob), so the whole head is held and can only go out through the
 *     suspended connection's write watch;
 *   - later writes (try_write / try_writev) arrive in order, the chunked body is terminated, and the
 *     response and the connection's reuse are byte-for-byte those of a stream begun in frame, ended
 *     from on_resume or through the token before completing, HTTP/1.1 and HTTP/1.0;
 *   - a large body paced by WOULD_BLOCK and the writable edge;
 *   - a begin refused out of frame exactly as in frame (already begun, already ended), a body setter
 *     refused after the begin, and a HEAD request, with "nothing changed" checked on every refusal;
 *     a body set before the begin refuses it out of frame as in frame, and the buffered response is
 *     what is sent;
 *   - every body setter (borrowed, empty, copied, JSON, error, compressed, file) against every begin
 *     (kl_http_response_begin_stream, kl_http_sse_begin, kl_http_compress_stream_begin), in frame and
 *     through the token, GET and HEAD: the begin is refused, the response (status, header bytes,
 *     body) and the out parameters are unchanged, the buffered response is what reaches the client,
 *     and a file body's descriptor is closed exactly once;
 *   - a file body replaced by any other body: the replaced descriptor is closed at the
 *     replacement, once, none left open after the server's free; the same descriptor set twice is
 *     kept; a file offered after a begin is refused and stays the caller's;
 *   - after the suspension ends, kl_async_conn returns NULL and no terminal call is accepted;
 *   - a client that hangs up after the begin: on_cancel once, the slot released.
 * Plaintext on every loop; the begin and comparison cases also over the identity TLS mock.
 */
#include "utest.h"
#include <keel/keel.h>
#include <keel/async.h>
#include <keel/clock.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "net_compat.h"
#include "platform_thread.h"
#include "kl_atomic.h"
#include "atomic_flags.h"
#include "server_stats_probe.h"
#include "mock_tls.h"            /* identity TLS (no crypto), readiness and completion */
#include "socket.h"              /* kl_sock_send / kl_sockdef_io_status: the refusing provider */

/* ── A provider that refuses sends while asked to (readiness loops only) ───────────────────────
 * Installed as KlHttpServerConfig.sockets. A completion loop finds it incompatible (no overlapped
 * capability) and adopts its native provider instead, so the refusal is in effect only on a
 * readiness loop: there it makes every send inside the begin would-block, so the whole head is held
 * in the response's outbound buffer and nothing but the suspended connection's write watch can move
 * it. Loop thread only. */
static KlSocketOps g_rf_ops;
static KlSocketProvider g_rf;
static const KlSocketProvider *g_rf_base;
static int g_rf_refuse, g_rf_refused_last, g_rf_refusals;

static kl_ssize_t rf_send(void *ctx, KlSocketHandle fd, const void *buf, size_t len) {
    (void)ctx;
    if (g_rf_refuse) { g_rf_refused_last = 1; g_rf_refusals++; return -1; }
    g_rf_refused_last = 0;
    return kl_sock_send(g_rf_base, fd, buf, len);
}
static kl_ssize_t rf_writev(void *ctx, KlSocketHandle fd, const KlIoVec *iov, int iovcnt) {
    (void)ctx;
    if (g_rf_refuse) { g_rf_refused_last = 1; g_rf_refusals++; return -1; }
    g_rf_refused_last = 0;
    return g_rf_base->ops->writev(g_rf_base->context, fd, iov, iovcnt);
}
static KlIoStatus rf_io_status(void *ctx) {
    (void)ctx;
    if (g_rf_refused_last) return KL_IO_WOULD_BLOCK;
    if (g_rf_base->ops->io_status) return g_rf_base->ops->io_status(g_rf_base->context);
    return kl_sockdef_io_status();
}
static const KlSocketProvider *rf_provider(void) {
    g_rf_base = (const KlSocketProvider *)kl_test_builtin_provider();
    g_rf_ops = *g_rf_base->ops;
    g_rf_ops.send = rf_send;
    if (g_rf_ops.writev) g_rf_ops.writev = rf_writev;
    g_rf_ops.io_status = rf_io_status;
    g_rf = *g_rf_base;
    g_rf.ops = &g_rf_ops;
    g_rf_refuse = g_rf_refused_last = g_rf_refusals = 0;
    return &g_rf;
}

/* ── Server lifecycle ───────────────────────────────────────────────────────────────────────── */
static KlHttpServer g_srv;
static KlPlatThread g_tid;
static KlTestStatsProbe g_probe;
static int g_forced;          /* the refusing provider is in effect (a readiness loop) */
static int g_tls;             /* the server runs the identity TLS mock */

static void server_thread_fn(void *arg) { kl_http_server_run((KlHttpServer *)arg); }

static void handle_hello(KlHttpRequest *req, KlHttpResponse *res, void *ud);

static int srv_start(int tls, size_t cap, void (*routes)(KlHttpServer *)) {
    static KlTlsConfig tls_cfg;
    tls_cfg.ctx = NULL;
    tls_cfg.factory = mock_tls_create;
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4, .stream_capacity = cap,
                               .tls = tls ? &tls_cfg : NULL, .sockets = rf_provider() };
    if (kl_http_server_init(&g_srv, &cfg) < 0) return -1;
    g_forced = kl_http_server_event_ctx(&g_srv)->sockets == &g_rf;
    g_tls = tls;
    kl_http_server_route(&g_srv, "GET", "/hello", handle_hello, NULL, NULL);
    routes(&g_srv);
    if (kl_test_stats_probe_init(&g_probe, &g_srv) < 0) return -1;
    kl_plat_thread_create(&g_tid, server_thread_fn, &g_srv);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&g_srv) == 0; i++) kl_test_sleep_ms(10);
    return kl_http_server_bound_port(&g_srv);
}

static void srv_stop(void) {
    kl_http_server_stop(&g_srv);
    kl_plat_thread_join(&g_tid);
    kl_test_stats_probe_free(&g_probe);
    kl_http_server_free(&g_srv);
}

/* ── Client helpers ─────────────────────────────────────────────────────────────────────────── */
static KlSocketHandle cl_connect(int port, int rcvbuf) {
    KlSocketHandle fd = (KlSocketHandle)socket(AF_INET, SOCK_STREAM, 0);
    if (fd == KL_INVALID_SOCKET) return KL_INVALID_SOCKET;
    if (rcvbuf > 0)
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, (const char *)&rcvbuf, sizeof rcvbuf);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
        kl_test_closesock(fd);
        return KL_INVALID_SOCKET;
    }
    return fd;
}

typedef struct { char *buf; size_t len, cap; int closed; } Wire;

static void wire_init(Wire *w, size_t cap) {
    w->buf = malloc(cap + 1);
    w->len = 0;
    w->cap = cap;
    w->closed = 0;
    if (w->buf) w->buf[0] = '\0';
}

/* Read into w until `done(w)` says so, the peer closes, or `timeout_ms` passes in all. */
static void wire_read_until(KlSocketHandle fd, Wire *w, int (*done)(const Wire *), int timeout_ms) {
    uint64_t start = kl_monotonic_ms();
    while (!done(w) && w->len < w->cap && kl_monotonic_ms() - start < (uint64_t)timeout_ms) {
        if (kl_test_poll1(fd, 0, 50) <= 0) continue;
        long n = kl_test_sockread(fd, w->buf + w->len, w->cap - w->len);
        if (n <= 0) { w->closed = 1; break; }
        w->len += (size_t)n;
        w->buf[w->len] = '\0';
    }
}

static const char *head_end(const Wire *w) {
    const char *p = strstr(w->buf, "\r\n\r\n");
    return p ? p + 4 : NULL;
}
static int done_head(const Wire *w) { return head_end(w) != NULL; }
static int done_chunked(const Wire *w) {
    const char *b = head_end(w);
    return b && w->len >= 5 && (size_t)(w->buf + w->len - b) >= 5 &&
           memcmp(w->buf + w->len - 5, "0\r\n\r\n", 5) == 0;
}
static int done_hello(const Wire *w) { return strstr(w->buf, "{\"ok\":true}") != NULL; }

/* De-chunk the body after the head into out; payload length, or -1 on a framing error. *ended = 1
 * when the terminating chunk was seen and nothing follows it. */
static long dechunk(const char *raw, size_t n, unsigned char *out, size_t cap, int *ended) {
    const char *end = raw + n, *p = NULL;
    *ended = 0;
    for (const char *q = raw; q + 3 < end; q++)
        if (q[0] == '\r' && q[1] == '\n' && q[2] == '\r' && q[3] == '\n') { p = q + 4; break; }
    if (!p) return -1;
    size_t got = 0;
    while (p < end) {
        size_t sz = 0;
        int digits = 0;
        while (p < end && *p != '\r') {
            char ch = *p++;
            int v = ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 :
                    ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
            if (v < 0 || digits >= 15) return -1;
            sz = sz * 16 + (size_t)v;
            digits++;
        }
        if (!digits || end - p < 2 || p[1] != '\n') return -1;
        p += 2;
        if (sz == 0) {
            if (end - p != 2 || p[0] != '\r' || p[1] != '\n') return -1;
            *ended = 1;
            return (long)got;
        }
        if ((size_t)(end - p) < sz + 2 || got + sz > cap) return -1;
        memcpy(out + got, p, sz);
        got += sz;
        p += sz;
        if (p[0] != '\r' || p[1] != '\n') return -1;
        p += 2;
    }
    return (long)got;
}

/* ── The producer: one suspension, driven by timer ticks ─────────────────────────────────────── */
#define BODY_EXPECTED "alphabravo-charlie+deltaecho"

typedef struct {
    KlAsyncOp op;
    KlAsyncToken tok;
    int out_of_frame;     /* the begin happens in tick 0 (1) or in the handler (0) */
    int end_in_resume;    /* end_stream from on_resume (1) or through the token, then complete (0) */
    int wait_go;          /* after the begin, wait for the test thread's go before writing */
    int step;
    /* records (loop thread; read by the test thread after the server thread is joined) */
    int suspend_rc, begin_rc, header_rc, end_rc, complete_rc;
    size_t pending_after_begin;
    int write_status[4];
    int conn_null_after_complete, second_complete_rc, cancel_after_rc;
    int ticks_after_end;
} Prod;
static Prod g_p;
static int g_go;              /* test thread -> loop: write the body now */
static int g_begun;           /* loop -> test thread */
static int g_resumed, g_cancelled;
static int g_hello_prev_null; /* the /hello handler found the previous token dead (1) */
static int g_hello_seen;
static int g_done;            /* loop -> test thread: the producer's last tick ran; nothing follows */

static void prod_tick(void *ud);

static void prod_resume(KlAsyncOp *op, void *ud) {
    (void)ud;
    T_INC(g_resumed);
    if (g_p.end_in_resume)
        g_p.end_rc = kl_http_response_end_stream(kl_http_conn_response(op->conn));
}
static void prod_cancel(KlAsyncOp *op, void *ud) { (void)op; (void)ud; T_INC(g_cancelled); }

static void prod_schedule(uint64_t ms) {
    (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), ms, prod_tick, NULL);
}

/* The begin, out of frame: header, then begin, with a readiness loop's sends refused meanwhile. */
static int begin_through(KlHttpResponse *res, int refuse) {
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    g_p.header_rc = kl_http_response_header(res, "X-Begun", "later");
    /* A readiness loop: refuse every send inside the begin. Plaintext sends go through the provider;
     * the TLS mock writes to the socket itself, so its WANT_WRITE knob refuses them there. */
    enum { TLS_WANTS = 1000000 };
    const int force = refuse && g_forced;
    if (force && g_tls) T_STORE(mock_tls_write_want, TLS_WANTS);
    else if (force) g_rf_refuse = 1;
    int rc = kl_http_response_begin_stream(res, 200, &w, &wc);
    if (force && g_tls) {
        g_rf_refusals += TLS_WANTS - T_LOAD(mock_tls_write_want);
        T_STORE(mock_tls_write_want, 0);
    }
    g_rf_refuse = 0;
    g_rf_refused_last = 0;
    g_p.pending_after_begin = kl_http_response_stream_pending(res);
    return rc;
}

static void prod_tick(void *ud) {
    (void)ud;
    if (g_p.step < 0) {              /* the tick after the end: the last; nothing is scheduled after it */
        g_p.ticks_after_end++;
        T_STORE(g_done, 1);
        return;
    }
    KlHttpConn *c = kl_async_conn(&g_srv, g_p.tok);   /* fetched again on every tick */
    if (!c) { g_p.step = -1; return; }
    KlHttpResponse *res = kl_http_conn_response(c);
    if (g_p.step == 0) {
        if (g_p.out_of_frame) {
            g_p.begin_rc = begin_through(res, 1);
            T_STORE(g_begun, 1);
        }
        g_p.step = 1;
    }
    if (g_p.wait_go && !T_LOAD(g_go)) { prod_schedule(5); return; }
    switch (g_p.step) {
    case 1: g_p.write_status[0] = (int)kl_http_response_stream_try_write(res, "alpha", 5); break;
    case 2: g_p.write_status[1] = (int)kl_http_response_stream_try_write(res, "bravo-", 6); break;
    case 3: {
        KlIoVec iov[2] = { { .base = (void *)"charlie", .len = 7 }, { .base = (void *)"+delta", .len = 6 } };
        g_p.write_status[2] = (int)kl_http_response_stream_try_writev(res, iov, 2);
        break;
    }
    case 4: g_p.write_status[3] = (int)kl_http_response_stream_try_write(res, "echo", 4); break;
    default: {
        if (!g_p.end_in_resume) g_p.end_rc = kl_http_response_end_stream(res);
        KlAsyncToken t = g_p.tok;
        g_p.complete_rc = kl_async_complete(&g_srv, t);
        /* The suspension is over: no access path remains, and no terminal call is accepted. */
        g_p.conn_null_after_complete = kl_async_conn(&g_srv, t) == NULL;
        g_p.second_complete_rc = kl_async_complete(&g_srv, t);
        g_p.cancel_after_rc = kl_async_cancel(&g_srv, t);
        g_p.step = -1;
        prod_schedule(1);            /* one more tick: it must find the suspension gone */
        return;
    }
    }
    g_p.step++;
    prod_schedule(1);
}

static void prod_suspend(KlHttpRequest *req) {
    g_p.op.on_resume = prod_resume;
    g_p.op.on_cancel = prod_cancel;
    g_p.suspend_rc = kl_async_suspend(&g_srv, kl_http_request_conn(req), &g_p.op, &g_p.tok);
    if (g_p.suspend_rc == 0) prod_schedule(0);
}

static void handle_oof(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    prod_suspend(req);               /* nothing begun in the frame */
}
static void handle_inf(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    g_p.begin_rc = begin_through(res, 0);
    prod_suspend(req);
}

/* On a kept-alive connection this runs on the slot the stream's suspension used: its token must name
 * nothing any more. */
static void handle_hello(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    T_STORE(g_hello_prev_null, kl_async_conn(&g_srv, g_p.tok) == NULL);
    T_INC(g_hello_seen);
    kl_http_response_json(res, 200, "{\"ok\":true}", 11);
}

static void routes_stream(KlHttpServer *s) {
    kl_http_server_route(s, "GET", "/oof", handle_oof, NULL, NULL);
    kl_http_server_route(s, "GET", "/inf", handle_inf, NULL, NULL);
}

static void prod_reset(int out_of_frame, int end_in_resume, int wait_go) {
    memset(&g_p, 0, sizeof g_p);
    g_p.out_of_frame = out_of_frame;
    g_p.end_in_resume = end_in_resume;
    g_p.wait_go = wait_go;
    for (int i = 0; i < 4; i++) g_p.write_status[i] = -1;
    g_p.begin_rc = g_p.end_rc = g_p.complete_rc = -2;
    T_STORE(g_go, 0);
    T_STORE(g_begun, 0);
    T_STORE(g_resumed, 0);
    T_STORE(g_cancelled, 0);
    T_STORE(g_hello_prev_null, 0);
    T_STORE(g_hello_seen, 0);
    T_STORE(g_done, 0);
}

/* One exchange on one connection: the streamed request, then (HTTP/1.1) /hello on the same
 * connection. Returns the streamed response's wire bytes in *resp. */
typedef struct {
    Wire resp;
    int head_before_go;      /* the head arrived, alone, before the go */
    size_t bytes_after_head_before_go;
    int closed_after;        /* the server closed after the streamed response */
    int hello_on_same_conn;  /* the connection was reused */
} Exchange;

static void exchange(int port, const char *path, int http10, int wait_go, Exchange *x) {
    memset(x, 0, sizeof *x);
    wire_init(&x->resp, 65536);
    KlSocketHandle fd = cl_connect(port, 0);
    if (fd == KL_INVALID_SOCKET || !x->resp.buf) return;
    char rq[128];
    snprintf(rq, sizeof rq, "GET %s HTTP/1.%d\r\nHost: x\r\n\r\n", path, http10 ? 0 : 1);
    (void)kl_test_sockwrite(fd, rq, strlen(rq));
    if (wait_go) {
        wire_read_until(fd, &x->resp, done_head, 3000);
        x->head_before_go = done_head(&x->resp);
        kl_test_sleep_ms(100);       /* nothing more may come before the go */
        if (kl_test_poll1(fd, 0, 0) > 0) {
            long n = kl_test_sockread(fd, x->resp.buf + x->resp.len, x->resp.cap - x->resp.len);
            if (n > 0) { x->resp.len += (size_t)n; x->resp.buf[x->resp.len] = '\0'; }
        }
        const char *b = head_end(&x->resp);
        x->bytes_after_head_before_go = b ? (size_t)(x->resp.buf + x->resp.len - b) : 0;
        T_STORE(g_go, 1);
    }
    wire_read_until(fd, &x->resp, done_chunked, 5000);
    if (http10) {
        Wire tail;
        wire_init(&tail, 256);
        if (tail.buf) {
            wire_read_until(fd, &tail, done_hello, 2000);   /* nothing comes; wait for the close */
            x->closed_after = tail.closed && tail.len == 0;
            free(tail.buf);
        }
    } else {
        const char *h = "GET /hello HTTP/1.1\r\nHost: x\r\n\r\n";
        Wire hello;
        wire_init(&hello, 4096);
        if (hello.buf) {
            (void)kl_test_sockwrite(fd, h, strlen(h));
            wire_read_until(fd, &hello, done_hello, 3000);
            x->hello_on_same_conn = done_hello(&hello) && strstr(hello.buf, "200 OK") != NULL;
            free(hello.buf);
        }
    }
    kl_test_closesock(fd);
}

/* Wait (bounded) for the producer's last tick. It publishes g_done after everything it records,
 * and schedules nothing after it, so the producer's state may be read (and reset) once it is set. */
static int wait_done(void) {
    for (int i = 0; i < 500 && T_LOAD(g_done) == 0; i++) kl_test_sleep_ms(10);
    return T_LOAD(g_done);
}

/* ── a: the head goes out after a begin out of frame ─────────────────────────────────────────── */
static void begin_head_case(int *utest_result, int tls) {
    prod_reset(1, 1, 1);
    int port = srv_start(tls, 0, routes_stream);
    ASSERT_GT(port, 0);
    int forced = g_forced;
    Exchange x;
    exchange(port, "/oof", 0, 1, &x);
    int done = wait_done();
    srv_stop();
    unsigned char body[256];
    int ended = 0;
    long got = dechunk(x.resp.buf, x.resp.len, body, sizeof body, &ended);
    printf("  begin out of frame (%s, %s): begin %d, held after begin %zu, refusals %d, "
           "head before go %d (+%zu), body %ld, ended %d\n", tls ? "tls" : "plain",
           forced ? "head via the write watch" : "completion", g_p.begin_rc,
           g_p.pending_after_begin, g_rf_refusals, x.head_before_go, x.bytes_after_head_before_go,
           got, ended);
    ASSERT_TRUE(done);
    ASSERT_EQ(0, g_p.suspend_rc);
    ASSERT_EQ(0, g_p.header_rc);
    ASSERT_EQ(0, g_p.begin_rc);
    if (forced) {
        const char *he = head_end(&x.resp);
        ASSERT_TRUE(he != NULL);
        ASSERT_GT(g_rf_refusals, 0);                 /* the inline sends were refused ...  */
        /* ... so the whole head, exactly what the client then received as the head, was held */
        ASSERT_EQ((size_t)(he - x.resp.buf), g_p.pending_after_begin);
    }
    ASSERT_TRUE(x.head_before_go);                   /* the head reached the client ... */
    ASSERT_EQ((size_t)0, x.bytes_after_head_before_go);   /* ... before any body byte */
    ASSERT_TRUE(strncmp(x.resp.buf, "HTTP/1.1 200 ", 13) == 0);
    ASSERT_TRUE(strstr(x.resp.buf, "\r\nX-Begun: later\r\n") != NULL);
    ASSERT_TRUE(strstr(x.resp.buf, "\r\nTransfer-Encoding: chunked\r\n") != NULL);
    ASSERT_EQ((long)strlen(BODY_EXPECTED), got);
    ASSERT_TRUE(memcmp(body, BODY_EXPECTED, strlen(BODY_EXPECTED)) == 0);
    ASSERT_TRUE(ended);
    ASSERT_EQ(0, g_p.end_rc);
    ASSERT_EQ(1, T_LOAD(g_resumed));
    ASSERT_EQ(0, T_LOAD(g_cancelled));
    ASSERT_TRUE(x.hello_on_same_conn);
    free(x.resp.buf);
}
UTEST(stream_begin_suspended, a_begin_through_the_token_puts_the_head_on_the_wire) {
    begin_head_case(utest_result, 0);
}
UTEST(stream_begin_suspended, a_tls_begin_through_the_token_puts_the_head_on_the_wire) {
    begin_head_case(utest_result, 1);
}

/* ── b, e: later writes, the end, reuse; the same wire as a stream begun in frame ──────────────── */
typedef struct {
    Exchange x;
    Prod p;
    int resumed, cancelled, hello_prev_null, done;
} Run;

static void stream_run(int port, const char *path, int oof, int end_in_resume, int http10, Run *r) {
    prod_reset(oof, end_in_resume, 0);
    exchange(port, path, http10, 0, &r->x);
    r->done = wait_done();
    r->p = g_p;                      /* read only once the last tick published g_done */
    r->resumed = T_LOAD(g_resumed);
    r->cancelled = T_LOAD(g_cancelled);
    r->hello_prev_null = T_LOAD(g_hello_prev_null);
}

static void compare_case(int *utest_result, int tls, int end_in_resume, int http10) {
    int port = srv_start(tls, 0, routes_stream);
    ASSERT_GT(port, 0);
    Run oof, inf;
    memset(&oof, 0, sizeof oof);
    memset(&inf, 0, sizeof inf);
    stream_run(port, "/oof", 1, end_in_resume, http10, &oof);
    stream_run(port, "/inf", 0, end_in_resume, http10, &inf);
    srv_stop();
    printf("  %s, end %s, HTTP/1.%d: out of frame %zu bytes, in frame %zu bytes, %s\n",
           tls ? "tls" : "plain", end_in_resume ? "in on_resume" : "through the token",
           http10 ? 0 : 1, oof.x.resp.len, inf.x.resp.len,
           oof.x.resp.len == inf.x.resp.len &&
           memcmp(oof.x.resp.buf, inf.x.resp.buf, oof.x.resp.len) == 0 ? "identical" : "DIFFERENT");
    Run *rs[2] = { &oof, &inf };
    for (int k = 0; k < 2; k++) {
        Run *r = rs[k];
        ASSERT_TRUE(r->done);
        ASSERT_EQ(0, r->p.suspend_rc);
        ASSERT_EQ(0, r->p.begin_rc);
        for (int i = 0; i < 4; i++) ASSERT_EQ((int)KL_HTTP_STREAM_ACCEPTED, r->p.write_status[i]);
        ASSERT_EQ(0, r->p.end_rc);
        ASSERT_EQ(0, r->p.complete_rc);
        ASSERT_EQ(1, r->resumed);
        ASSERT_EQ(0, r->cancelled);
        /* e: after the suspension ended no access path remains */
        ASSERT_TRUE(r->p.conn_null_after_complete);
        ASSERT_EQ(-1, r->p.second_complete_rc);
        ASSERT_EQ(-1, r->p.cancel_after_rc);
        ASSERT_EQ(1, r->p.ticks_after_end);
        unsigned char body[256];
        int ended = 0;
        long got = dechunk(r->x.resp.buf, r->x.resp.len, body, sizeof body, &ended);
        ASSERT_EQ((long)strlen(BODY_EXPECTED), got);
        ASSERT_TRUE(memcmp(body, BODY_EXPECTED, strlen(BODY_EXPECTED)) == 0);
        ASSERT_TRUE(ended);
        if (http10) {
            ASSERT_TRUE(r->x.closed_after);          /* a stream to HTTP/1.0 always closes */
        } else {
            ASSERT_TRUE(r->x.hello_on_same_conn);    /* kept alive, as in frame */
            ASSERT_TRUE(r->hello_prev_null);
        }
    }
    /* byte for byte the wire of a stream begun in frame */
    ASSERT_EQ(inf.x.resp.len, oof.x.resp.len);
    ASSERT_TRUE(memcmp(oof.x.resp.buf, inf.x.resp.buf, oof.x.resp.len) == 0);
    ASSERT_EQ(inf.x.closed_after, oof.x.closed_after);
    ASSERT_EQ(inf.x.hello_on_same_conn, oof.x.hello_on_same_conn);
    free(oof.x.resp.buf);
    free(inf.x.resp.buf);
}
UTEST(stream_begin_suspended, later_writes_ended_in_on_resume_match_a_stream_begun_in_frame) {
    compare_case(utest_result, 0, 1, 0);
}
UTEST(stream_begin_suspended, later_writes_ended_through_the_token_match_a_stream_begun_in_frame) {
    compare_case(utest_result, 0, 0, 0);
}
UTEST(stream_begin_suspended, an_http10_stream_begun_out_of_frame_closes_as_in_frame) {
    compare_case(utest_result, 0, 1, 1);
}
UTEST(stream_begin_suspended, a_tls_stream_begun_out_of_frame_matches_one_begun_in_frame) {
    compare_case(utest_result, 1, 1, 0);
}
UTEST(stream_begin_suspended, a_tls_stream_ended_through_the_token_matches_one_begun_in_frame) {
    compare_case(utest_result, 1, 0, 0);
}

/* ── c: a large body paced by WOULD_BLOCK and the writable edge, begun out of frame ──────────── */
#define BG_TOTAL (4u * 1024u * 1024u)
#define BG_CHUNK (16u * 1024u)
#define BG_CAP   (64u * 1024u)
static unsigned char bg_byte(size_t k) { return (unsigned char)((k * 131u) ^ (k >> 10)); }
typedef struct {
    KlAsyncOp op;
    KlAsyncToken tok;
    int begin_rc, would_blocks, edges, edges_after_end, ended, end_rc, complete_rc, failed;
    size_t sent, max_pending, cap;
} Big;
static Big g_bg;

static void bg_pump(void);
static void bg_on_writable(void *ud) {
    (void)ud;
    g_bg.edges++;
    if (g_bg.ended) { g_bg.edges_after_end++; return; }
    bg_pump();
}
static void bg_pump(void) {
    static unsigned char chunk[BG_CHUNK];
    KlHttpConn *c = kl_async_conn(&g_srv, g_bg.tok);    /* fetched again at every progress point */
    if (!c) return;
    KlHttpResponse *res = kl_http_conn_response(c);
    while (g_bg.sent < BG_TOTAL) {
        size_t n = BG_TOTAL - g_bg.sent < BG_CHUNK ? BG_TOTAL - g_bg.sent : BG_CHUNK;
        for (size_t i = 0; i < n; i++) chunk[i] = bg_byte(g_bg.sent + i);
        KlHttpStreamStatus st = kl_http_response_stream_try_write(res, chunk, n);
        if (st == KL_HTTP_STREAM_WOULD_BLOCK) { g_bg.would_blocks++; return; }   /* the edge */
        if (st != KL_HTTP_STREAM_ACCEPTED) {
            g_bg.failed = (int)st;
            (void)kl_async_cancel(&g_srv, g_bg.tok);
            return;
        }
        g_bg.sent += n;
        size_t p = kl_http_response_stream_pending(res);
        if (p > g_bg.max_pending) g_bg.max_pending = p;
    }
    g_bg.ended = 1;
    g_bg.end_rc = kl_http_response_end_stream(res);
    g_bg.complete_rc = kl_async_complete(&g_srv, g_bg.tok);
}
static void bg_start(void *ud) {
    (void)ud;
    KlHttpConn *c = kl_async_conn(&g_srv, g_bg.tok);
    if (!c) return;
    KlHttpResponse *res = kl_http_conn_response(c);
    /* A small send buffer on the server's side, so the client's pause makes sends would-block. */
    int sb = 4096;
#if defined(_WIN32)
    (void)setsockopt((SOCKET)res->conn_fd, SOL_SOCKET, SO_SNDBUF, (const char *)&sb, sizeof sb);
#else
    (void)setsockopt((int)res->conn_fd, SOL_SOCKET, SO_SNDBUF, (const char *)&sb, sizeof sb);
#endif
    (void)kl_http_response_header(res, "X-Begun", "later");
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    g_bg.begin_rc = kl_http_response_begin_stream(res, 200, &w, &wc);
    if (g_bg.begin_rc < 0) return;
    g_bg.cap = kl_http_response_stream_capacity(res);
    (void)kl_http_response_stream_on_writable(res, bg_on_writable, NULL);
    bg_pump();
}
static void bg_resume(KlAsyncOp *op, void *ud) { (void)op; (void)ud; T_INC(g_resumed); }
static void handle_big(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    g_bg.op.on_resume = bg_resume;
    g_bg.op.on_cancel = prod_cancel;
    if (kl_async_suspend(&g_srv, kl_http_request_conn(req), &g_bg.op, &g_bg.tok) == 0)
        (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 0, bg_start, NULL);
}
static void routes_big(KlHttpServer *s) { kl_http_server_route(s, "GET", "/big", handle_big, NULL, NULL); }

UTEST(stream_begin_suspended, a_large_body_begun_out_of_frame_is_paced_by_the_writable_edge) {
    memset(&g_bg, 0, sizeof g_bg);
    g_bg.begin_rc = g_bg.end_rc = g_bg.complete_rc = -2;
    T_STORE(g_resumed, 0);
    T_STORE(g_cancelled, 0);
    int port = srv_start(0, BG_CAP, routes_big);
    ASSERT_GT(port, 0);
    size_t raw_cap = BG_TOTAL + BG_TOTAL / 8 + 65536;
    Wire raw;
    wire_init(&raw, raw_cap);
    unsigned char *body = malloc(BG_TOTAL);
    ASSERT_TRUE(raw.buf && body);
    KlSocketHandle fd = cl_connect(port, 8192);
    if (fd != KL_INVALID_SOCKET) {
        const char *rq = "GET /big HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        kl_test_sleep_ms(300);       /* not reading at first: the producer meets its bound */
        wire_read_until(fd, &raw, done_chunked, 30000);
        kl_test_closesock(fd);
    }
    for (int i = 0; i < 300 && T_LOAD(g_resumed) == 0; i++) kl_test_sleep_ms(10);
    srv_stop();                      /* g_bg is read only after the join */
    int ended = 0;
    long got = dechunk(raw.buf, raw.len, body, BG_TOTAL, &ended);
    size_t mismatch = (size_t)-1;
    for (long i = 0; got > 0 && i < got; i++)
        if (body[i] != bg_byte((size_t)i)) { mismatch = (size_t)i; break; }
    printf("  large body: %ld bytes, ended %d, %d would-blocks, %d edges, max pending %zu of %zu\n",
           got, ended, g_bg.would_blocks, g_bg.edges, g_bg.max_pending, g_bg.cap);
    ASSERT_EQ(0, g_bg.begin_rc);
    ASSERT_TRUE(strstr(raw.buf, "\r\nX-Begun: later\r\n") != NULL);
    ASSERT_EQ(0, g_bg.failed);
    ASSERT_EQ(0, T_LOAD(g_cancelled));
    ASSERT_EQ(1, T_LOAD(g_resumed));
    ASSERT_EQ(0, g_bg.end_rc);
    ASSERT_EQ(0, g_bg.complete_rc);
    ASSERT_EQ((long)BG_TOTAL, got);
    ASSERT_EQ((size_t)-1, mismatch);
    ASSERT_TRUE(ended);
    ASSERT_EQ((size_t)BG_CAP, g_bg.cap);
    ASSERT_GT(g_bg.would_blocks, 0);                 /* the bound was met ... */
    ASSERT_GE(g_bg.edges, g_bg.would_blocks);        /* ... and every WOULD_BLOCK got its edge */
    ASSERT_LE(g_bg.max_pending, (size_t)BG_CAP);
    ASSERT_EQ(0, g_bg.edges_after_end);
    free(raw.buf);
    free(body);
}

/* ── d: refusals, out of frame exactly as in frame ───────────────────────────────────────────── */
enum { R_TWICE, R_ENDED, R_BODY_AFTER, R_BODY_BEFORE, R_HEAD };

typedef struct {        /* what a response looks like from outside: nothing may change on a refusal */
    int status, headers_sent, body_mode, stream_ended, stream_error;
    size_t hdr_len, body_len, pending;
    const char *body;
} Snap;
static Snap snap(const KlHttpResponse *r) {
    Snap s;
    memset(&s, 0, sizeof s);
    s.status = r->status;
    s.headers_sent = r->headers_sent;
    s.body_mode = (int)r->body_mode;
    s.stream_ended = r->stream_ended;
    s.stream_error = r->stream_error;
    s.hdr_len = r->hdr_len;
    s.body_len = r->body_len;
    s.body = r->body;
    s.pending = kl_http_response_stream_pending(r);
    return s;
}
static int snap_eq(const Snap *a, const Snap *b) {
    return a->status == b->status && a->headers_sent == b->headers_sent &&
           a->body_mode == b->body_mode && a->stream_ended == b->stream_ended &&
           a->stream_error == b->stream_error && a->hdr_len == b->hdr_len &&
           a->body_len == b->body_len && a->body == b->body && a->pending == b->pending;
}

typedef struct {
    int rc[6];
    int unchanged[3];     /* the refusals changed nothing (snapshot + out parameters) */
} RefRec;

static int g_ref_mode;
static RefRec g_ref;
static KlAsyncOp g_ref_op;
static KlAsyncToken g_ref_tok;
#define SENTINEL_CTX ((void *)&g_ref)

static int sentinel_write(void *ctx, const char *d, size_t n) { (void)ctx; (void)d; (void)n; return -7; }

/* A begin that must be refused: returns its rc; *unchanged = nothing moved. */
static int refused_begin(KlHttpResponse *res, int *unchanged) {
    Snap before = snap(res);
    KlHttpResponseWriteFn w = sentinel_write;
    void *wc = SENTINEL_CTX;
    int rc = kl_http_response_begin_stream(res, 201, &w, &wc);
    Snap after = snap(res);
    *unchanged = snap_eq(&before, &after) && w == sentinel_write && wc == SENTINEL_CTX;
    return rc;
}

static void ref_script(KlHttpResponse *res) {
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    memset(&g_ref, 0, sizeof g_ref);
    (void)kl_http_response_header(res, "X-Begun", "later");
    switch (g_ref_mode) {
    case R_TWICE:
        g_ref.rc[0] = kl_http_response_begin_stream(res, 200, &w, &wc);
        g_ref.rc[1] = refused_begin(res, &g_ref.unchanged[0]);
        g_ref.rc[2] = w ? w(wc, "x", 1) : -9;
        g_ref.rc[3] = kl_http_response_end_stream(res);
        break;
    case R_ENDED:
        g_ref.rc[0] = kl_http_response_begin_stream(res, 200, &w, &wc);
        g_ref.rc[1] = kl_http_response_end_stream(res);
        g_ref.rc[2] = refused_begin(res, &g_ref.unchanged[0]);
        g_ref.rc[3] = (int)kl_http_response_stream_try_write(res, "y", 1);
        g_ref.rc[4] = kl_http_response_end_stream(res);
        break;
    case R_BODY_AFTER: {
        g_ref.rc[0] = kl_http_response_begin_stream(res, 200, &w, &wc);
        Snap before = snap(res);
        g_ref.rc[1] = kl_http_response_body_copy(res, "nope", 4);
        g_ref.rc[2] = kl_http_response_json(res, 500, "{}", 2);
        g_ref.rc[3] = kl_http_response_error(res, 500, "nope");
        kl_http_response_body_borrow(res, "nope", 4);
        Snap after = snap(res);
        g_ref.unchanged[0] = snap_eq(&before, &after);
        g_ref.rc[4] = (int)kl_http_response_stream_try_write(res, "z", 1);
        g_ref.rc[5] = kl_http_response_end_stream(res);
        break;
    }
    case R_BODY_BEFORE:          /* the begin is refused and the buffered answer stands */
        g_ref.rc[0] = kl_http_response_body_copy(res, "buffered", 8);
        g_ref.rc[1] = refused_begin(res, &g_ref.unchanged[0]);
        g_ref.rc[2] = (int)kl_http_response_stream_try_write(res, "w", 1);
        g_ref.rc[3] = kl_http_response_end_stream(res);
        break;
    case R_HEAD: {
        g_ref.rc[0] = kl_http_response_begin_stream(res, 200, &w, &wc);
        Snap before = snap(res);
        g_ref.rc[1] = (int)kl_http_response_stream_try_write(res, "hidden", 6);
        g_ref.rc[2] = w ? w(wc, "hidden", 6) : -9;
        Snap after = snap(res);
        g_ref.unchanged[0] = snap_eq(&before, &after);   /* a HEAD body write moves nothing */
        g_ref.rc[3] = kl_http_response_end_stream(res);
        g_ref.rc[4] = (int)kl_http_response_stream_try_write(res, "late", 4);
        break;
    }
    default: break;
    }
}

static int g_ref_oof, g_ref_complete_rc;
static void ref_tick(void *ud) {
    (void)ud;
    KlHttpConn *c = kl_async_conn(&g_srv, g_ref_tok);
    if (c) {
        ref_script(kl_http_conn_response(c));
        g_ref_complete_rc = kl_async_complete(&g_srv, g_ref_tok);
    }
    T_STORE(g_done, 1);              /* after everything recorded; nothing is scheduled after it */
}
static void ref_resume(KlAsyncOp *op, void *ud) { (void)op; (void)ud; T_INC(g_resumed); }
static void handle_ref(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    if (!g_ref_oof) {                /* in frame: the handler does it all */
        ref_script(res);
        T_STORE(g_done, 1);
        return;
    }
    memset(&g_ref_op, 0, sizeof g_ref_op);
    g_ref_op.on_resume = ref_resume;
    g_ref_op.on_cancel = prod_cancel;
    if (kl_async_suspend(&g_srv, kl_http_request_conn(req), &g_ref_op, &g_ref_tok) == 0)
        (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 0, ref_tick, NULL);
}
static void routes_ref(KlHttpServer *s) {
    kl_http_server_route(s, "GET", "/ref", handle_ref, NULL, NULL);
    kl_http_server_route(s, "HEAD", "/ref", handle_ref, NULL, NULL);
}

#define R_BODY_BEFORE_WIRE \
    "HTTP/1.1 200 OK\r\nX-Begun: later\r\nContent-Length: 8\r\nConnection: keep-alive\r\n\r\nbuffered"

static int done_any_response(const Wire *w) {
    /* a chunked response ends with its terminator; a HEAD answer is its head; the buffered answer
     * of a refused begin is its whole Content-Length body */
    if (g_ref_mode == R_BODY_BEFORE) return w->len >= sizeof R_BODY_BEFORE_WIRE - 1;
    return g_ref_mode == R_HEAD ? done_head(w) : done_chunked(w);
}

/* One /ref exchange plus /hello on the same connection. */
static void ref_exchange(int port, int oof, RefRec *rec, int *complete_rc, Exchange *x) {
    g_ref_oof = oof;
    g_ref_complete_rc = -2;
    T_STORE(g_done, 0);
    T_STORE(g_resumed, 0);
    T_STORE(g_cancelled, 0);
    memset(x, 0, sizeof *x);
    wire_init(&x->resp, 65536);
    KlSocketHandle fd = cl_connect(port, 0);
    if (fd == KL_INVALID_SOCKET || !x->resp.buf) return;
    const char *rq = g_ref_mode == R_HEAD ? "HEAD /ref HTTP/1.1\r\nHost: x\r\n\r\n"
                                          : "GET /ref HTTP/1.1\r\nHost: x\r\n\r\n";
    (void)kl_test_sockwrite(fd, rq, strlen(rq));
    wire_read_until(fd, &x->resp, done_any_response, 3000);
    kl_test_sleep_ms(100);           /* anything trailing would show here */
    if (kl_test_poll1(fd, 0, 0) > 0) {
        long n = kl_test_sockread(fd, x->resp.buf + x->resp.len, x->resp.cap - x->resp.len);
        if (n > 0) { x->resp.len += (size_t)n; x->resp.buf[x->resp.len] = '\0'; }
        else x->resp.closed = 1;
    }
    const char *h = "GET /hello HTTP/1.1\r\nHost: x\r\n\r\n";
    Wire hello;
    wire_init(&hello, 4096);
    if (hello.buf && !x->resp.closed) {
        (void)kl_test_sockwrite(fd, h, strlen(h));
        wire_read_until(fd, &hello, done_hello, 3000);
        x->hello_on_same_conn = done_hello(&hello);
    }
    free(hello.buf);
    kl_test_closesock(fd);
    if (!wait_done()) return;        /* *rec stays zeroed: the comparison fails */
    *rec = g_ref;                    /* read only once the script published g_done */
    *complete_rc = g_ref_complete_rc;
}

static void refusal_case(int *utest_result, int mode) {
    g_ref_mode = mode;
    int port = srv_start(0, 0, routes_ref);
    ASSERT_GT(port, 0);
    RefRec in_rec, oof_rec;
    memset(&in_rec, 0, sizeof in_rec);
    memset(&oof_rec, 0, sizeof oof_rec);
    Exchange in_x, oof_x;
    int in_complete_rc = -2, oof_complete_rc = -2;
    ref_exchange(port, 0, &in_rec, &in_complete_rc, &in_x);
    ref_exchange(port, 1, &oof_rec, &oof_complete_rc, &oof_x);
    srv_stop();
    int oof_resumed = T_LOAD(g_resumed), oof_cancelled = T_LOAD(g_cancelled);
    printf("  mode %d: rc in frame [%d %d %d %d %d] out [%d %d %d %d %d], unchanged %d/%d, "
           "wire %zu/%zu, reused %d/%d\n", mode, in_rec.rc[0], in_rec.rc[1], in_rec.rc[2],
           in_rec.rc[3], in_rec.rc[4], oof_rec.rc[0], oof_rec.rc[1], oof_rec.rc[2], oof_rec.rc[3],
           oof_rec.rc[4], in_rec.unchanged[0], oof_rec.unchanged[0], in_x.resp.len, oof_x.resp.len,
           in_x.hello_on_same_conn, oof_x.hello_on_same_conn);
    ASSERT_EQ(0, oof_complete_rc);
    ASSERT_EQ(1, oof_resumed);
    ASSERT_EQ(0, oof_cancelled);
    /* exactly as in frame: the same results and the same bytes on the wire */
    for (int i = 0; i < 6; i++) ASSERT_EQ(in_rec.rc[i], oof_rec.rc[i]);
    ASSERT_EQ(in_rec.unchanged[0], oof_rec.unchanged[0]);
    ASSERT_EQ(in_x.resp.len, oof_x.resp.len);
    ASSERT_TRUE(memcmp(in_x.resp.buf, oof_x.resp.buf, in_x.resp.len) == 0);
    ASSERT_EQ(in_x.hello_on_same_conn, oof_x.hello_on_same_conn);
    /* and as documented */
    const RefRec *r = &oof_rec;
    unsigned char body[64];
    int ended = 0;
    long got = mode == R_HEAD ? 0 : dechunk(oof_x.resp.buf, oof_x.resp.len, body, sizeof body, &ended);
    switch (mode) {
    case R_TWICE:          /* one stream per response: a second begin is refused, nothing changes */
        ASSERT_EQ(0, r->rc[0]);
        ASSERT_EQ(-1, r->rc[1]);
        ASSERT_TRUE(r->unchanged[0]);
        ASSERT_EQ(0, r->rc[2]);
        ASSERT_EQ(0, r->rc[3]);
        ASSERT_EQ(1L, got);
        ASSERT_TRUE(ended && body[0] == 'x');
        ASSERT_TRUE(strncmp(oof_x.resp.buf, "HTTP/1.1 200 ", 13) == 0);
        ASSERT_TRUE(oof_x.hello_on_same_conn);
        break;
    case R_ENDED:          /* a begin after the end is refused; writes CLOSED; end again 0 */
        ASSERT_EQ(0, r->rc[0]);
        ASSERT_EQ(0, r->rc[1]);
        ASSERT_EQ(-1, r->rc[2]);
        ASSERT_TRUE(r->unchanged[0]);
        ASSERT_EQ((int)KL_HTTP_STREAM_CLOSED, r->rc[3]);
        ASSERT_EQ(0, r->rc[4]);
        ASSERT_EQ(0L, got);
        ASSERT_TRUE(ended);
        ASSERT_TRUE(oof_x.hello_on_same_conn);
        break;
    case R_BODY_AFTER:     /* the body setters refuse a begun stream and change nothing */
        ASSERT_EQ(0, r->rc[0]);
        ASSERT_EQ(-1, r->rc[1]);
        ASSERT_EQ(-1, r->rc[2]);
        ASSERT_EQ(-1, r->rc[3]);
        ASSERT_TRUE(r->unchanged[0]);
        ASSERT_EQ((int)KL_HTTP_STREAM_ACCEPTED, r->rc[4]);
        ASSERT_EQ(0, r->rc[5]);
        ASSERT_EQ(1L, got);
        ASSERT_TRUE(ended && body[0] == 'z');
        ASSERT_TRUE(strstr(oof_x.resp.buf, "nope") == NULL);
        ASSERT_TRUE(oof_x.hello_on_same_conn);
        break;
    case R_BODY_BEFORE:    /* a body set first refuses the begin; the buffered response is sent */
        ASSERT_EQ(0, r->rc[0]);
        ASSERT_EQ(-1, r->rc[1]);
        ASSERT_TRUE(r->unchanged[0]);
        ASSERT_EQ((int)KL_HTTP_STREAM_CLOSED, r->rc[2]);
        ASSERT_EQ(-1, r->rc[3]);
        ASSERT_EQ(sizeof R_BODY_BEFORE_WIRE - 1, oof_x.resp.len);
        ASSERT_TRUE(memcmp(oof_x.resp.buf, R_BODY_BEFORE_WIRE, oof_x.resp.len) == 0);
        ASSERT_TRUE(oof_x.hello_on_same_conn);
        break;
    case R_HEAD:           /* the head only: body writes accepted and dropped, end without framing */
        ASSERT_EQ(0, r->rc[0]);
        ASSERT_EQ((int)KL_HTTP_STREAM_ACCEPTED, r->rc[1]);
        ASSERT_EQ(0, r->rc[2]);
        ASSERT_TRUE(r->unchanged[0]);
        ASSERT_EQ(0, r->rc[3]);
        ASSERT_EQ((int)KL_HTTP_STREAM_CLOSED, r->rc[4]);
        ASSERT_TRUE(head_end(&oof_x.resp) == oof_x.resp.buf + oof_x.resp.len);   /* nothing after */
        ASSERT_TRUE(strstr(oof_x.resp.buf, "\r\nX-Begun: later\r\n") != NULL);
        ASSERT_TRUE(oof_x.hello_on_same_conn);
        break;
    default: break;
    }
    free(in_x.resp.buf);
    free(oof_x.resp.buf);
}
UTEST(stream_begin_suspended, a_second_begin_is_refused_as_in_frame) { refusal_case(utest_result, R_TWICE); }
UTEST(stream_begin_suspended, a_begin_after_the_end_is_refused_as_in_frame) { refusal_case(utest_result, R_ENDED); }
UTEST(stream_begin_suspended, a_body_after_the_begin_is_refused_as_in_frame) { refusal_case(utest_result, R_BODY_AFTER); }
UTEST(stream_begin_suspended, a_body_set_before_the_begin_behaves_as_in_frame) { refusal_case(utest_result, R_BODY_BEFORE); }
UTEST(stream_begin_suspended, a_head_request_begun_out_of_frame_behaves_as_in_frame) { refusal_case(utest_result, R_HEAD); }

/* ── e: a body set before the begin: every setter against every begin ───────────────────────── */
/* A response has one body. Once a setter set one (an empty one included), every begin is refused
 * before it changes anything (no header added, no codec made, the out parameters untouched), in
 * frame and through the token, and the buffered response is what the client gets, the head alone
 * for HEAD. A file body's descriptor stays the response's and is closed exactly once, at the reset. */
enum { K_BORROW, K_EMPTY, K_COPY, K_JSON, K_ERROR, K_COMPRESS, K_FILE, K_COUNT };
enum { P_BEGIN, P_SSE, P_CBEGIN, P_COUNT };

static const char BB_BODY[] = "BUFFERED-BODY-0123456789";
static const char BB_FILE_BODY[] = "FILEBODY!";
static const char BB_SENTINEL_BODY[] = "A-SENTINEL-OF-ANOTHER-SIZE";

/* A fake codec: the single-shot output is the first half of the input (smaller, so it is used, with
 * its headers); the stream form is the identity. Counts the sessions it makes (loop thread). */
static int g_fc_made;
static int fc_compress(KlCompress *c, const char *in, size_t n, char **out, size_t *ol, KlAllocator *a) {
    (void)c;
    size_t h = n / 2 ? n / 2 : 1;
    *out = kl_malloc(a, h);
    if (!*out) return -1;
    memcpy(*out, in, h);
    *ol = h;
    return 0;
}
static int fc_feed(KlCompress *c, const char *d, size_t n, int fl,
                   int (*emit)(void *, const char *, size_t), void *ec) {
    (void)c; (void)fl;
    return n ? emit(ec, d, n) : 0;
}
static const char *fc_encoding(KlCompress *c) { (void)c; return "x-fake"; }
static void fc_destroy(KlCompress *c) { free(c); }
static KlCompress *fc_factory(KlCompressCtx *ctx, KlAllocator *a) {
    (void)ctx; (void)a;
    KlCompress *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->compress = fc_compress;
    c->feed = fc_feed;
    c->encoding = fc_encoding;
    c->destroy = fc_destroy;
    g_fc_made++;
    return c;
}
static KlCompressConfig g_fc_cfg = { NULL, fc_factory, NULL };

/* Files for the file body (binary mode on Windows), and the descriptor checks. */
#if defined(_WIN32)
#include <io.h>
#include <fcntl.h>
#include <sys/stat.h>
#define BB_OPEN_RD(p) _open((p), _O_RDONLY | _O_BINARY)
#define BB_CLOSE(fd) _close(fd)
#define BB_DUP2(a, b) _dup2((a), (b))
typedef struct _stat BbStat;
#define BB_FSTAT(fd, st) _fstat((fd), (st))
#else
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#define BB_OPEN_RD(p) open((p), O_RDONLY | O_CLOEXEC)
#define BB_CLOSE(fd) close(fd)
#define BB_DUP2(a, b) dup2((a), (b))
typedef struct stat BbStat;
#define BB_FSTAT(fd, st) fstat((fd), (st))
#endif
static char g_bb_file[96], g_bb_sentinel_file[96];
static int bb_write_file(const char *path, const char *data) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    size_t n = strlen(data);
    int ok = fwrite(data, 1, n, f) == n;
    return fclose(f) == 0 && ok ? 0 : -1;
}
/* 1 while fd is open on a file of exactly `size` bytes. */
static int bb_fd_is(int fd, size_t size) {
    BbStat st;
    return fd >= 0 && BB_FSTAT(fd, &st) == 0 && (size_t)st.st_size == size;
}

typedef struct {        /* the whole response as a begin could change it */
    int status, body_mode, headers_sent, stream_ended, stream_error, file_fd;
    uint64_t file_size;
    size_t hdr_len, body_len, pending;
    const char *body;
    char hdr[1024];
} BbSnap;
static void bb_snap(const KlHttpResponse *r, BbSnap *s) {
    memset(s, 0, sizeof *s);
    s->status = r->status;
    s->body_mode = (int)r->body_mode;
    s->headers_sent = r->headers_sent;
    s->stream_ended = r->stream_ended;
    s->stream_error = r->stream_error;
    s->file_fd = r->file_fd;
    s->file_size = r->file_size;
    s->hdr_len = r->hdr_len;
    s->body_len = r->body_len;
    s->body = r->body;
    s->pending = kl_http_response_stream_pending(r);
    if (r->hdr_len <= sizeof s->hdr) memcpy(s->hdr, r->hdr_buf, r->hdr_len);
}

typedef struct {
    int set_rc, begin_rc, unchanged, out_untouched, codec_made, try_rc, end_rc;
    int file_fd, file_kept;
} BbRec;
static int g_bb_kind, g_bb_path, g_bb_oof;
static BbRec g_bb;
static KlAsyncOp g_bb_op;
static KlAsyncToken g_bb_tok;
static int g_bb_complete_rc;

static int bb_set(KlHttpResponse *res, int kind) {
    switch (kind) {
    case K_BORROW: kl_http_response_body_borrow(res, BB_BODY, sizeof BB_BODY - 1); return 0;
    case K_EMPTY: kl_http_response_body_borrow(res, "", 0); return 0;
    case K_COPY: return kl_http_response_body_copy(res, BB_BODY, sizeof BB_BODY - 1);
    case K_JSON: return kl_http_response_json(res, 202, "{\"a\":1}", 7);
    case K_ERROR: return kl_http_response_error(res, 404, "Not Found Body");
    case K_COMPRESS: return kl_http_response_body_compress(res, &g_fc_cfg, BB_BODY, sizeof BB_BODY - 1);
    case K_FILE: {
        int fd = BB_OPEN_RD(g_bb_file);
        g_bb.file_fd = fd;
        if (fd < 0) return -1;
        kl_http_response_file(res, fd, sizeof BB_FILE_BODY - 1);
        return res->file_fd == fd ? 0 : -1;
    }
    default: return -1;
    }
}

static void bb_script(KlHttpResponse *res) {
    memset(&g_bb, 0, sizeof g_bb);
    g_bb.file_fd = -1;
    (void)kl_http_response_header(res, "X-Pre", "1");
    g_bb.set_rc = bb_set(res, g_bb_kind);
    BbSnap before, after;
    bb_snap(res, &before);
    int made = g_fc_made;
    switch (g_bb_path) {
    case P_BEGIN: {
        KlHttpResponseWriteFn w = sentinel_write;
        void *wc = SENTINEL_CTX;
        g_bb.begin_rc = kl_http_response_begin_stream(res, 201, &w, &wc);
        g_bb.out_untouched = w == sentinel_write && wc == SENTINEL_CTX;
        break;
    }
    case P_SSE: {
        KlHttpSse sse, copy;
        memset(&sse, 0xA5, sizeof sse);
        memcpy(&copy, &sse, sizeof sse);
        g_bb.begin_rc = kl_http_sse_begin(res, &sse);
        g_bb.out_untouched = memcmp(&sse, &copy, sizeof sse) == 0;
        break;
    }
    case P_CBEGIN: {
        KlHttpCompressStream cs, copy;
        memset(&cs, 0xA5, sizeof cs);
        memcpy(&copy, &cs, sizeof cs);
        g_bb.begin_rc = kl_http_compress_stream_begin(res, &g_fc_cfg, 201, &cs);
        g_bb.out_untouched = memcmp(&cs, &copy, sizeof cs) == 0;
        break;
    }
    default: break;
    }
    g_bb.codec_made = g_fc_made - made;
    bb_snap(res, &after);
    g_bb.unchanged = memcmp(&before, &after, sizeof before) == 0;
    /* No stream: its calls are refused, and change nothing either. */
    g_bb.try_rc = (int)kl_http_response_stream_try_write(res, "w", 1);
    g_bb.end_rc = kl_http_response_end_stream(res);
    bb_snap(res, &after);
    g_bb.unchanged = g_bb.unchanged && memcmp(&before, &after, sizeof before) == 0;
    g_bb.file_kept = g_bb.file_fd >= 0 && res->file_fd == g_bb.file_fd &&
                     bb_fd_is(g_bb.file_fd, sizeof BB_FILE_BODY - 1);
}

static void bb_tick(void *ud) {
    (void)ud;
    KlHttpConn *c = kl_async_conn(&g_srv, g_bb_tok);
    if (c) {
        bb_script(kl_http_conn_response(c));
        g_bb_complete_rc = kl_async_complete(&g_srv, g_bb_tok);
    }
    T_STORE(g_done, 1);
}
static void handle_bb(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    if (!g_bb_oof) {
        bb_script(res);
        g_bb_complete_rc = 0;
        T_STORE(g_done, 1);
        return;
    }
    memset(&g_bb_op, 0, sizeof g_bb_op);
    g_bb_op.on_resume = ref_resume;
    g_bb_op.on_cancel = prod_cancel;
    if (kl_async_suspend(&g_srv, kl_http_request_conn(req), &g_bb_op, &g_bb_tok) == 0)
        (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 0, bb_tick, NULL);
}
static void routes_bb(KlHttpServer *s) {
    kl_http_server_route(s, "GET", "/bb", handle_bb, NULL, NULL);
    kl_http_server_route(s, "HEAD", "/bb", handle_bb, NULL, NULL);
}

/* The buffered response, byte for byte, as the client must receive it. */
static size_t bb_expected(int kind, int head, char *out, size_t cap) {
    const char *line = "HTTP/1.1 200 OK", *hdrs = "", *body = BB_BODY;
    size_t blen = sizeof BB_BODY - 1;
    switch (kind) {
    case K_EMPTY: body = ""; blen = 0; break;
    case K_JSON: line = "HTTP/1.1 202 Accepted"; hdrs = "Content-Type: application/json\r\n";
                 body = "{\"a\":1}"; blen = 7; break;
    case K_ERROR: line = "HTTP/1.1 404 Not Found"; hdrs = "Content-Type: text/plain\r\n";
                  body = "Not Found Body"; blen = 14; break;
    case K_COMPRESS: hdrs = "Content-Encoding: x-fake\r\nVary: Accept-Encoding\r\n";
                     blen = (sizeof BB_BODY - 1) / 2; break;     /* the fake codec's output */
    case K_FILE: body = BB_FILE_BODY; blen = sizeof BB_FILE_BODY - 1; break;
    default: break;
    }
    int n = snprintf(out, cap, "%s\r\nX-Pre: 1\r\n%sContent-Length: %zu\r\nConnection: keep-alive\r\n\r\n%.*s",
                     line, hdrs, blen, head ? 0 : (int)blen, body);
    return n < 0 ? 0 : (size_t)n;
}

static size_t g_bb_want;
static char g_bb_want_buf[512];
/* Done once the whole expected response is in, or as soon as its head is in and is not the
 * expected head (a stream's head, say): no need to wait out the timeout to see a mismatch. */
static int done_bb(const Wire *w) {
    if (w->len >= g_bb_want) return 1;
    const char *he = head_end(w), *we = strstr(g_bb_want_buf, "\r\n\r\n");
    if (!he || !we) return 0;
    size_t hl = (size_t)(he - w->buf), wl = (size_t)(we + 4 - g_bb_want_buf);
    return hl != wl || memcmp(w->buf, g_bb_want_buf, hl) != 0;
}

typedef struct {
    BbRec rec;
    int complete_rc, resumed, cancelled, wire_ok, hello_ok, file_closed;
    size_t got_len;
    char got[512];
} BbOut;

/* One exchange: the request, its response read to the expected length, then /hello on the same
 * connection (its response must start the stream: nothing trails the buffered answer). */
static void bb_exchange(int port, int kind, int path, int oof, int head, BbOut *o) {
    memset(o, 0, sizeof *o);
    g_bb_kind = kind;
    g_bb_path = path;
    g_bb_oof = oof;
    g_bb_complete_rc = -2;
    T_STORE(g_done, 0);
    T_STORE(g_resumed, 0);
    T_STORE(g_cancelled, 0);
    const char *want = g_bb_want_buf;
    g_bb_want = bb_expected(kind, head, g_bb_want_buf, sizeof g_bb_want_buf);
    Wire resp, hello;
    wire_init(&resp, 4096);
    wire_init(&hello, 4096);
    KlSocketHandle fd = cl_connect(port, 0);
    if (fd != KL_INVALID_SOCKET && resp.buf && hello.buf) {
        const char *rq = head ? "HEAD /bb HTTP/1.1\r\nHost: x\r\n\r\n" : "GET /bb HTTP/1.1\r\nHost: x\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        /* Generous: a file response on macOS (kqueue, poll) is sometimes held about 5 s before its
         * body goes out, with or without a begin. */
        wire_read_until(fd, &resp, done_bb, 10000);
        const char *h = "GET /hello HTTP/1.1\r\nHost: x\r\n\r\n";
        if (!resp.closed && resp.len == g_bb_want) {
            (void)kl_test_sockwrite(fd, h, strlen(h));
            wire_read_until(fd, &hello, done_hello, 3000);
        }
        o->wire_ok = resp.len == g_bb_want && memcmp(resp.buf, want, g_bb_want) == 0;
        o->hello_ok = done_hello(&hello) && strncmp(hello.buf, "HTTP/1.1 200 OK\r\n", 17) == 0;
        o->got_len = resp.len < sizeof o->got - 1 ? resp.len : sizeof o->got - 1;
        memcpy(o->got, resp.buf, o->got_len);
    }
    if (fd != KL_INVALID_SOCKET) kl_test_closesock(fd);
    free(resp.buf);
    free(hello.buf);
    if (!wait_done()) return;
    o->rec = g_bb;
    o->complete_rc = g_bb_complete_rc;
    o->resumed = T_LOAD(g_resumed);
    o->cancelled = T_LOAD(g_cancelled);
}

static void bb_case(int *utest_result, int kind) {
    static const char *kinds[K_COUNT] = { "borrow", "empty", "copy", "json", "error", "compress", "file" };
    static const char *paths[P_COUNT] = { "begin_stream", "sse_begin", "compress_stream_begin" };
    snprintf(g_bb_file, sizeof g_bb_file, "keel_bb_file_%d_%u.tmp", kind, (unsigned)rand());
    snprintf(g_bb_sentinel_file, sizeof g_bb_sentinel_file, "keel_bb_sent_%d_%u.tmp", kind, (unsigned)rand());
    ASSERT_EQ(0, bb_write_file(g_bb_file, BB_FILE_BODY));
    ASSERT_EQ(0, bb_write_file(g_bb_sentinel_file, BB_SENTINEL_BODY));
    int port = srv_start(0, 0, routes_bb);
    ASSERT_GT(port, 0);
    enum { N = P_COUNT * 2 * 2 };
    BbOut out[N];
    int sentinels[N], reused = 0, ns = 0;
    int i = 0;
    for (int path = 0; path < P_COUNT; path++)
        for (int oof = 0; oof < 2; oof++)
            for (int head = 0; head < 2; head++, i++) {
                bb_exchange(port, kind, path, oof, head, &out[i]);
                if (kind == K_FILE && out[i].rec.file_fd >= 0) {
                    /* The response was reset for /hello: its descriptor is closed now. Put a file
                     * of another size on that very number, kept open past the server's free: a
                     * second close of the descriptor would close it. */
                    const int bfd = out[i].rec.file_fd;
                    out[i].file_closed = !bb_fd_is(bfd, sizeof BB_FILE_BODY - 1);
                    int s = BB_OPEN_RD(g_bb_sentinel_file);
                    if (s >= 0 && s != bfd && out[i].file_closed && BB_DUP2(s, bfd) == bfd) {
                        (void)BB_CLOSE(s);
                        s = bfd;
                    }
                    if (s >= 0) {
                        reused += s == bfd;
                        sentinels[ns++] = s;
                    }
                }
            }
    srv_stop();
    int sentinels_intact = 1;
    for (int k = 0; k < ns; k++) {
        sentinels_intact = sentinels_intact && bb_fd_is(sentinels[k], sizeof BB_SENTINEL_BODY - 1);
        (void)BB_CLOSE(sentinels[k]);
    }
    remove(g_bb_file);
    remove(g_bb_sentinel_file);
    i = 0;
    for (int path = 0; path < P_COUNT; path++)
        for (int oof = 0; oof < 2; oof++)
            for (int head = 0; head < 2; head++, i++) {
                const BbOut *o = &out[i];
                const BbRec *r = &o->rec;
                printf("  %s %s %s %s: set %d begin %d unchanged %d out %d codec %d try %d end %d "
                       "wire %d hello %d file %d/%d/%d\n", kinds[kind], paths[path],
                       oof ? "token" : "frame", head ? "HEAD" : "GET", r->set_rc, r->begin_rc,
                       r->unchanged, r->out_untouched, r->codec_made, r->try_rc, r->end_rc,
                       o->wire_ok, o->hello_ok, r->file_fd, r->file_kept, o->file_closed);
                if (!o->wire_ok) printf("    got %zu bytes: %.*s\n", o->got_len, (int)o->got_len, o->got);
                ASSERT_EQ(0, r->set_rc);
                ASSERT_EQ(-1, r->begin_rc);
                ASSERT_TRUE(r->unchanged);
                ASSERT_TRUE(r->out_untouched);
                ASSERT_EQ(0, r->codec_made);
                ASSERT_EQ((int)KL_HTTP_STREAM_CLOSED, r->try_rc);
                ASSERT_EQ(-1, r->end_rc);
                ASSERT_TRUE(o->wire_ok);
                ASSERT_TRUE(o->hello_ok);
                ASSERT_EQ(0, o->complete_rc);
                ASSERT_EQ(oof, o->resumed);
                ASSERT_EQ(0, o->cancelled);
                if (kind == K_FILE) {
                    ASSERT_TRUE(r->file_kept);      /* the refused begin left it the response's */
                    ASSERT_TRUE(o->file_closed);    /* closed at the reset ... */
                }
            }
    if (kind == K_FILE) {
        printf("  file: %d of %d sentinels hold a closed body descriptor's number\n", reused, ns);
        ASSERT_EQ(N, ns);
        ASSERT_EQ(N, reused);
        ASSERT_TRUE(sentinels_intact);              /* ... and never again */
    }
}
UTEST(stream_begin_suspended, a_borrowed_body_refuses_every_begin) { bb_case(utest_result, K_BORROW); }
UTEST(stream_begin_suspended, an_empty_body_refuses_every_begin) { bb_case(utest_result, K_EMPTY); }
UTEST(stream_begin_suspended, a_copied_body_refuses_every_begin) { bb_case(utest_result, K_COPY); }
UTEST(stream_begin_suspended, a_json_body_refuses_every_begin) { bb_case(utest_result, K_JSON); }
UTEST(stream_begin_suspended, an_error_body_refuses_every_begin) { bb_case(utest_result, K_ERROR); }
UTEST(stream_begin_suspended, a_compressed_body_refuses_every_begin) { bb_case(utest_result, K_COMPRESS); }
UTEST(stream_begin_suspended, a_file_body_refuses_every_begin) { bb_case(utest_result, K_FILE); }

/* Before commitment the setters replace one another: the last body set is sent, and the header lines
 * an earlier setter derived from its body go with it (docs/contracts/streaming.md, "Header
 * ownership"; they used to accumulate: Content-Encoding and Vary on the borrowed body, two
 * Content-Types). Nothing of this involves a begin, which none of them allows. */
enum { C_COMPRESS_THEN_BORROW, C_JSON_THEN_ERROR, C_FILE_THEN_COPY, C_COPY_THEN_EMPTY };
static int g_chain;
static int g_chain_rc[3];
static void handle_chain(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    memset(g_chain_rc, 0, sizeof g_chain_rc);
    switch (g_chain) {
    case C_COMPRESS_THEN_BORROW:
        g_chain_rc[0] = bb_set(res, K_COMPRESS);
        g_chain_rc[1] = bb_set(res, K_BORROW);
        break;
    case C_JSON_THEN_ERROR:
        g_chain_rc[0] = bb_set(res, K_JSON);
        g_chain_rc[1] = bb_set(res, K_ERROR);
        break;
    case C_FILE_THEN_COPY:
        g_chain_rc[0] = bb_set(res, K_FILE);
        g_chain_rc[1] = bb_set(res, K_COPY);
        break;
    case C_COPY_THEN_EMPTY:
        g_chain_rc[0] = bb_set(res, K_COPY);
        g_chain_rc[1] = bb_set(res, K_EMPTY);
        break;
    default: break;
    }
    KlHttpResponseWriteFn w = sentinel_write;
    void *wc = SENTINEL_CTX;
    g_chain_rc[2] = kl_http_response_begin_stream(res, 200, &w, &wc);   /* still one body */
    T_STORE(g_done, 1);
}
static void routes_chain(KlHttpServer *s) { kl_http_server_route(s, "GET", "/chain", handle_chain, NULL, NULL); }

UTEST(stream_begin_suspended, body_setters_replace_each_other_and_derived_headers_go_with_their_body) {
    static const char *want[] = {
        "HTTP/1.1 200 OK\r\nContent-Length: 24\r\n"
        "Connection: keep-alive\r\n\r\nBUFFERED-BODY-0123456789",
        "HTTP/1.1 404 Not Found\r\nContent-Type: text/plain\r\n"
        "Content-Length: 14\r\nConnection: keep-alive\r\n\r\nNot Found Body",
        "HTTP/1.1 200 OK\r\nContent-Length: 24\r\nConnection: keep-alive\r\n\r\nBUFFERED-BODY-0123456789",
        "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: keep-alive\r\n\r\n",
    };
    snprintf(g_bb_file, sizeof g_bb_file, "keel_bb_chain_%u.tmp", (unsigned)rand());
    ASSERT_EQ(0, bb_write_file(g_bb_file, BB_FILE_BODY));
    int port = srv_start(0, 0, routes_chain);
    ASSERT_GT(port, 0);
    int ok[4], rcs[4][3], fds[4];
    for (int c = 0; c < 4; c++) {
        g_chain = c;
        g_bb.file_fd = -1;
        T_STORE(g_done, 0);
        Wire w;
        wire_init(&w, 4096);
        g_bb_want = strlen(want[c]);
        snprintf(g_bb_want_buf, sizeof g_bb_want_buf, "%s", want[c]);
        KlSocketHandle fd = cl_connect(port, 0);
        ok[c] = 0;
        if (fd != KL_INVALID_SOCKET && w.buf) {
            const char *rq = "GET /chain HTTP/1.1\r\nHost: x\r\n\r\n";
            (void)kl_test_sockwrite(fd, rq, strlen(rq));
            wire_read_until(fd, &w, done_bb, 10000);
            ok[c] = w.len == g_bb_want && memcmp(w.buf, want[c], g_bb_want) == 0;
            if (!ok[c]) printf("  chain %d got: %s\n", c, w.buf);
        }
        if (fd != KL_INVALID_SOCKET) kl_test_closesock(fd);
        free(w.buf);
        (void)wait_done();
        memcpy(rcs[c], g_chain_rc, sizeof rcs[c]);
        fds[c] = g_bb.file_fd;
    }
    srv_stop();
    remove(g_bb_file);
    for (int c = 0; c < 4; c++) {
        ASSERT_EQ(0, rcs[c][0]);
        ASSERT_EQ(0, rcs[c][1]);
        ASSERT_EQ(-1, rcs[c][2]);
        ASSERT_TRUE(ok[c]);
    }
    /* The file body a copy replaced is closed (by the copy), not leaked. */
    ASSERT_FALSE(bb_fd_is(fds[C_FILE_THEN_COPY], sizeof BB_FILE_BODY - 1));
}

/* A file body replaced by another body (another file, borrowed, copied, JSON, error, compressed):
 * the replaced descriptor is closed at the replacement, once, and nothing is left open after the
 * server's free. The same descriptor set twice is kept (and sent). A file offered after a begin is
 * refused and stays the caller's. A sentinel goes on each number as soon as it is seen closed: a
 * second close of that number (the reset, the free) would close the sentinel. One server per case,
 * so no descriptor number is shared between cases. */
enum { FRC_SAME = K_COUNT, FRC_REFUSED, FRC_COUNT };
static const char FRC_FIRST_BODY[] = "FIRST-FILE-REPLACED";
static char g_fr_first[96];
typedef struct {
    int fd1, set_rc, taken, closed_at_replace, planted, kept, refused, callers, end_rc;
} FrRec;
static FrRec g_fr;
static int g_fr_case;
static int fr_plant(int fd) {
    int s = BB_OPEN_RD(g_bb_sentinel_file);
    if (s < 0) return 0;
    if (s == fd) return 1;
    int ok = BB_DUP2(s, fd) == fd;
    (void)BB_CLOSE(s);
    return ok;
}
#define FRC_IS_FIRST(fd) bb_fd_is((fd), sizeof FRC_FIRST_BODY - 1)
#define FRC_IS_SENTINEL(fd) bb_fd_is((fd), sizeof BB_SENTINEL_BODY - 1)
static void handle_fr(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    memset(&g_fr, 0, sizeof g_fr);
    memset(&g_bb, 0, sizeof g_bb);
    g_bb.file_fd = -1;
    (void)kl_http_response_header(res, "X-Pre", "1");
    if (g_fr_case == FRC_REFUSED) {
        KlHttpResponseWriteFn w = NULL;
        void *wc = NULL;
        g_fr.set_rc = kl_http_response_begin_stream(res, 200, &w, &wc);
        int fd = BB_OPEN_RD(g_fr_first);
        g_fr.fd1 = fd;
        kl_http_response_file(res, fd, sizeof FRC_FIRST_BODY - 1);
        g_fr.refused = fd >= 0 && res->file_fd != fd;
        g_fr.callers = FRC_IS_FIRST(fd);                     /* not closed: the caller's */
        if (fd >= 0) (void)BB_CLOSE(fd);
        g_fr.end_rc = kl_http_response_end_stream(res);
    } else if (g_fr_case == FRC_SAME) {
        g_fr.set_rc = bb_set(res, K_FILE);
        int fd = g_bb.file_fd;
        kl_http_response_file(res, fd, sizeof BB_FILE_BODY - 1);
        g_fr.kept = res->file_fd == fd && bb_fd_is(fd, sizeof BB_FILE_BODY - 1);
    } else {
        int fd1 = BB_OPEN_RD(g_fr_first);
        g_fr.fd1 = fd1;
        kl_http_response_file(res, fd1, sizeof FRC_FIRST_BODY - 1);
        g_fr.taken = fd1 >= 0 && res->file_fd == fd1;
        g_fr.set_rc = bb_set(res, g_fr_case);
        g_fr.closed_at_replace = !FRC_IS_FIRST(fd1);
        g_fr.planted = g_fr.closed_at_replace && fr_plant(fd1);
    }
    T_STORE(g_done, 1);
}
static void routes_fr(KlHttpServer *s) { kl_http_server_route(s, "GET", "/fr", handle_fr, NULL, NULL); }

UTEST(stream_begin_suspended, a_replaced_file_body_is_closed_once_at_replacement) {
    static const char *names[FRC_COUNT] = { "borrow", "empty", "copy", "json", "error", "compress",
                                           "file", "same fd twice", "file after a begin" };
    unsigned r = (unsigned)rand();
    snprintf(g_bb_file, sizeof g_bb_file, "keel_fr_file_%u.tmp", r);
    snprintf(g_fr_first, sizeof g_fr_first, "keel_fr_first_%u.tmp", r);
    snprintf(g_bb_sentinel_file, sizeof g_bb_sentinel_file, "keel_fr_sent_%u.tmp", r);
    ASSERT_EQ(0, bb_write_file(g_bb_file, BB_FILE_BODY));
    ASSERT_EQ(0, bb_write_file(g_fr_first, FRC_FIRST_BODY));
    ASSERT_EQ(0, bb_write_file(g_bb_sentinel_file, BB_SENTINEL_BODY));
    int fails = 0;
    for (int c = 0; c < FRC_COUNT; c++) {
        g_fr_case = c;
        int port = srv_start(0, 0, routes_fr);
        ASSERT_GT(port, 0);
        T_STORE(g_done, 0);
        int refused_case = c == FRC_REFUSED;
        g_bb_want = bb_expected(c == FRC_SAME ? K_FILE : c, 0, g_bb_want_buf, sizeof g_bb_want_buf);
        Wire w, hello;
        wire_init(&w, 4096);
        wire_init(&hello, 4096);
        int wire_ok = 0, hello_ok = 0;
        KlSocketHandle fd = cl_connect(port, 0);
        if (fd != KL_INVALID_SOCKET && w.buf && hello.buf) {
            const char *rq = "GET /fr HTTP/1.1\r\nHost: x\r\n\r\n";
            (void)kl_test_sockwrite(fd, rq, strlen(rq));
            wire_read_until(fd, &w, refused_case ? done_chunked : done_bb, 10000);
            wire_ok = refused_case ? done_chunked(&w) && strncmp(w.buf, "HTTP/1.1 200 OK\r\n", 17) == 0
                                   : w.len == g_bb_want && memcmp(w.buf, g_bb_want_buf, g_bb_want) == 0;
            if (!wire_ok) printf("    got %zu bytes: %s\n", w.len, w.buf);
            /* The next request resets the response: a kept file body is closed there. */
            const char *h = "GET /hello HTTP/1.1\r\nHost: x\r\n\r\n";
            (void)kl_test_sockwrite(fd, h, strlen(h));
            wire_read_until(fd, &hello, done_hello, 3000);
            hello_ok = done_hello(&hello);
        }
        if (fd != KL_INVALID_SOCKET) kl_test_closesock(fd);
        free(w.buf);
        free(hello.buf);
        int done = wait_done();
        FrRec rec = g_fr;
        int kept_fd = (c == K_FILE || c == FRC_SAME) ? g_bb.file_fd : -1;
        int kept_closed = kept_fd < 0 || !bb_fd_is(kept_fd, sizeof BB_FILE_BODY - 1);
        int kept_planted = kept_fd >= 0 && kept_closed && fr_plant(kept_fd);
        srv_stop();
        /* After the server's free: the replaced file is not open, and no number was closed twice. */
        int leaked = rec.fd1 >= 0 && !refused_case && FRC_IS_FIRST(rec.fd1);
        int intact = (!rec.planted || FRC_IS_SENTINEL(rec.fd1)) &&
                     (!kept_planted || FRC_IS_SENTINEL(kept_fd));
        if (rec.planted || leaked) (void)BB_CLOSE(rec.fd1);
        if (kept_planted) (void)BB_CLOSE(kept_fd);
        else if (kept_fd >= 0 && !kept_closed) (void)BB_CLOSE(kept_fd);
        printf("  %-18s: set %d wire %d hello %d | closed at replacement %d, leaked after free %d, "
               "kept closed at reset %d, closed once %d%s\n", names[c], rec.set_rc, wire_ok, hello_ok,
               rec.closed_at_replace, leaked, kept_closed, intact,
               refused_case ? (rec.refused && rec.callers ? ", refused file stays the caller's"
                                                          : ", REFUSED FILE TAKEN OR CLOSED") : "");
        int ok = done && rec.set_rc == 0 && wire_ok && hello_ok && intact && !leaked && kept_closed;
        if (c == FRC_REFUSED) ok = ok && rec.refused && rec.callers && rec.end_rc == 0;
        else if (c == FRC_SAME) ok = ok && rec.kept && kept_planted;
        else ok = ok && rec.taken && rec.closed_at_replace && rec.planted &&
                  (c != K_FILE || kept_planted);
        fails += !ok;
    }
    remove(g_bb_file);
    remove(g_fr_first);
    remove(g_bb_sentinel_file);
    ASSERT_EQ(fails, 0);
}

/* ── f: the client hangs up after a begin out of frame ───────────────────────────────────────── */
static int g_hup_producing;   /* the producer keeps writing (and cancels on a failed write) */
static int g_hup_null_seen;
static void hup_tick(void *ud) {
    (void)ud;
    KlHttpConn *c = kl_async_conn(&g_srv, g_p.tok);
    if (!c) { T_STORE(g_hup_null_seen, 1); return; }   /* gone: stop, touch nothing */
    KlHttpResponse *res = kl_http_conn_response(c);
    if (g_p.step == 0) {
        g_p.begin_rc = begin_through(res, 1);
        T_STORE(g_begun, 1);
        g_p.step = 1;
    } else if (g_hup_producing) {
        KlHttpStreamStatus st = kl_http_response_stream_try_write(res, "tick", 4);
        if (st == KL_HTTP_STREAM_ERROR || st == KL_HTTP_STREAM_CLOSED) {
            (void)kl_async_cancel(&g_srv, g_p.tok);   /* as an application would */
            T_STORE(g_hup_null_seen, kl_async_conn(&g_srv, g_p.tok) == NULL);
            return;
        }
    }
    (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 5, hup_tick, NULL);
}
static void handle_hup(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    g_p.op.on_resume = prod_resume;
    g_p.op.on_cancel = prod_cancel;
    g_p.suspend_rc = kl_async_suspend(&g_srv, kl_http_request_conn(req), &g_p.op, &g_p.tok);
    if (g_p.suspend_rc == 0) (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 0, hup_tick, NULL);
}
static void routes_hup(KlHttpServer *s) { kl_http_server_route(s, "GET", "/hup", handle_hup, NULL, NULL); }

static void hangup_case(int *utest_result, int producing) {
    prod_reset(1, 1, 0);
    g_hup_producing = producing;
    T_STORE(g_hup_null_seen, 0);
    int port = srv_start(0, 0, routes_hup);
    ASSERT_GT(port, 0);
    Wire w;
    wire_init(&w, 65536);
    ASSERT_TRUE(w.buf != NULL);
    KlSocketHandle fd = cl_connect(port, 0);
    int head = 0;
    if (fd != KL_INVALID_SOCKET) {
        const char *rq = "GET /hup HTTP/1.1\r\nHost: x\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq, strlen(rq));
        wire_read_until(fd, &w, done_head, 3000);
        head = done_head(&w) && strstr(w.buf, "\r\nX-Begun: later\r\n") != NULL;
        kl_test_closesock(fd);       /* the client hangs up after the head */
    }
    /* prompt with KL_EVENT_CAP_HANGUP, within the 1 s peek sweep elsewhere */
    for (int i = 0; i < 600 && (T_LOAD(g_cancelled) == 0 || T_LOAD(g_hup_null_seen) == 0); i++)
        kl_test_sleep_ms(10);
    kl_test_sleep_ms(300);           /* a second terminal would show here */
    KlHttpServerStats st;
    memset(&st, 0, sizeof st);
    kl_test_stats_probe_get(&g_probe, &st);
    int answered = 0;
    KlSocketHandle b = cl_connect(port, 0);
    if (b != KL_INVALID_SOCKET) {
        Wire hw;
        wire_init(&hw, 4096);
        const char *h = "GET /hello HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(b, h, strlen(h));
        if (hw.buf) wire_read_until(b, &hw, done_hello, 3000);
        answered = hw.buf && done_hello(&hw);
        free(hw.buf);
        kl_test_closesock(b);
    }
    srv_stop();
    printf("  hang-up (%s): head %d, cancelled %d, resumed %d, token dead %d, active %d, "
           "suspended %d\n", producing ? "producing" : "idle", head, T_LOAD(g_cancelled),
           T_LOAD(g_resumed), T_LOAD(g_hup_null_seen), st.active_connections, st.async_suspended);
    ASSERT_EQ(0, g_p.begin_rc);
    ASSERT_TRUE(head);
    ASSERT_EQ(1, T_LOAD(g_cancelled));               /* once */
    ASSERT_EQ(0, T_LOAD(g_resumed));
    ASSERT_TRUE(T_LOAD(g_hup_null_seen));            /* kl_async_conn NULL after it */
    ASSERT_EQ(0, st.async_suspended);
    ASSERT_EQ(0, st.active_connections);             /* the slot was released */
    ASSERT_TRUE(answered);
    free(w.buf);
}
UTEST(stream_begin_suspended, a_client_that_hangs_up_after_the_begin_is_cancelled_once) {
    hangup_case(utest_result, 0);
}
UTEST(stream_begin_suspended, a_producing_stream_whose_client_hangs_up_is_cancelled_once) {
    hangup_case(utest_result, 1);
}

UTEST_MAIN();
