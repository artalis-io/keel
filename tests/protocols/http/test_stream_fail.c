/*
 * test_stream_fail.c: kl_http_response_stream_fail on a live HTTP/1.1 server, every loop (readiness
 * here, completion on the pollcomp / io_uring / IOCP lanes), plaintext and TLS.
 *
 * A failed stream is not an abandoned one. Abandoning an unended stream already gets no terminating
 * chunk and no reuse, so every case here is built so that a call that did nothing would show:
 *   - the end refused after the failure (a no-op lets the end write its terminator, and the
 *     connection is reused);
 *   - output backed up at the handover (a failed stream closes at once on a readiness loop; an
 *     abandoned one is sent out first);
 *   - a body rejected after the failure (a failed stream is not finished; an abandoned one is);
 *   - an ended stream refused (the terminator still goes out and the connection is reused);
 *   - the writable edge disarmed and never fired, the suspension still the producer's, and nothing
 *     run from inside the call;
 *   - a suspension cancelled after the failure (the client goes away; the server is freed) ends
 *     once, through on_cancel.
 *
 * Every authority the stream writes have is covered: the handler, on_resume, a timer reaching the
 * response through kl_async_conn(token) while suspended, and the response's on_drain after the
 * handover. No callback of any kind (writable edge, on_drain, on_resume / on_cancel, the request
 * body reader) runs from inside the call: each one counts itself if it does.
 */
#include "utest.h"
#include <keel/keel.h>
#include <keel/http_compress.h>
#include <keel/tls.h>
#include "net_compat.h"
#include "mock_tls.h"
#include "http_conn_internal.h"   /* white-box: the server-side socket, to shrink its send buffer */
#include "http_response_internal.h"   /* kl_internal_http_response_stream_writev, KL_HTTP_STREAM_IOV_MAX */
#include "platform_thread.h"
#include "event_caps.h"
#include "kl_atomic.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

static KlHttpServer g_srv;
static KlPlatThread g_tid;
static void server_thread_fn(void *arg) { kl_http_server_run((KlHttpServer *)arg); }

static void handle_hello(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_json(res, 200, "{\"ok\":true}", 11);
}

static int connect_rcvbuf(int port, int rcvbuf) {
    int fd = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    if (rcvbuf > 0)
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, (const char *)&rcvbuf, sizeof rcvbuf);
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        kl_test_closesock(fd);
        return -1;
    }
    return fd;
}

static void shrink_sndbuf(KlSocketHandle h) {
    int sb = 4096;
#if defined(_WIN32)
    (void)setsockopt((SOCKET)h, SOL_SOCKET, SO_SNDBUF, (const char *)&sb, sizeof sb);
#else
    (void)setsockopt((int)h, SOL_SOCKET, SO_SNDBUF, (const char *)&sb, sizeof sb);
#endif
}

static const char *find(const char *buf, size_t n, const char *pat) {
    size_t m = strlen(pat);
    for (size_t i = 0; i + m <= n; i++)
        if (memcmp(buf + i, pat, m) == 0) return buf + i;
    return NULL;
}

/* ── The wire as a client reads it ───────────────────────────────────────────────────────────── */

#define WIRE_CAP (16u * 1024u * 1024u)

typedef struct {
    char  *wire;
    size_t len;
    int    closed;      /* an orderly FIN */
    int    reset;       /* a read failed */
} Wire;

/* Read until the peer closes or nothing arrives for `idle_ms`. */
static void read_all(int fd, Wire *w, int idle_ms) {
    while (!w->closed && !w->reset && w->len < WIRE_CAP) {
        if (kl_test_poll1(fd, 0, idle_ms) <= 0) break;
        kl_ssize_t n = kl_test_sockread(fd, w->wire + w->len, WIRE_CAP - w->len);
        if (n == 0) { w->closed = 1; break; }
        if (n < 0) { w->reset = 1; break; }
        w->len += (size_t)n;
    }
}

/* The first response: its head length, and its chunked body decoded as far as it goes. *terminated:
 * the terminating chunk is there; *next: the offset just past it (0 if not terminated); *bad: not a
 * well-formed prefix. Every decoded byte must be `fill`. */
typedef struct { size_t head, body, next; int terminated, bad, has_head; } Decoded;
static Decoded decode_first(const Wire *w, char fill) {
    Decoded d = {0};
    const char *e = find(w->wire, w->len, "\r\n\r\n");
    if (!e) return d;
    d.has_head = 1;
    d.head = (size_t)(e - w->wire) + 4;
    size_t pos = d.head;
    for (;;) {
        const char *le = find(w->wire + pos, w->len - pos, "\r\n");
        if (!le) {                                           /* inside a size line, or the end */
            size_t tail = w->len - pos;
            for (size_t i = 0; i < tail; i++) {
                char c = w->wire[pos + i];
                if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
                    d.bad = 1;
            }
            return d;
        }
        size_t sz = 0;
        for (const char *q = w->wire + pos; q < le; q++) {
            int v;
            if (*q >= '0' && *q <= '9') v = *q - '0';
            else if (*q >= 'a' && *q <= 'f') v = *q - 'a' + 10;
            else if (*q >= 'A' && *q <= 'F') v = *q - 'A' + 10;
            else { d.bad = 1; return d; }
            sz = sz * 16 + (size_t)v;
        }
        pos = (size_t)(le - w->wire) + 2;
        if (sz == 0) {
            if (w->len - pos >= 2 && memcmp(w->wire + pos, "\r\n", 2) == 0) {
                d.terminated = 1;
                d.next = pos + 2;
            }
            return d;
        }
        size_t have = w->len - pos < sz ? w->len - pos : sz;      /* cut inside a chunk: a prefix */
        for (size_t i = 0; i < have; i++)
            if (w->wire[pos + i] != fill) { d.bad = 1; return d; }
        d.body += have;
        if (have < sz) return d;
        pos += sz;
        if (w->len - pos < 2) return d;
        if (memcmp(w->wire + pos, "\r\n", 2) != 0) { d.bad = 1; return d; }
        pos += 2;
    }
}

/* ── The producer ────────────────────────────────────────────────────────────────────────────── */

enum {
    P_INFRAME,      /* begin, write, fail, (end), return: all inside the handler */
    P_ENDED,        /* begin, write, end, then fail: refused */
    P_SUSPENDED,    /* begin, suspend; from a timer: write until it blocks, arm the edge, fail,
                     * complete the op */
    P_REJECT,       /* POST: begin, write until it blocks, fail, then await a body the reader refuses */
    P_CANCEL,       /* begin, suspend; from a timer: fail and leave the op pending (the client goes
                     * away, or the server is freed) */
    P_RESUME,       /* begin, write, suspend; a timer completes the op; on_resume fails, returns */
    P_ON_DRAIN,     /* begin, suspend; from a timer: write 2 MiB, install on_drain, complete the op;
                     * on_drain (after the handover) fails, then tries to end */
    P_BEGIN_OOF,    /* suspend without a stream; a timer begins it through the token (a header, the
                     * begin, a chunk); a second timer fails it through the token, completes the op */
};

#define CHUNK (16 * 1024)
static char g_fill[CHUNK];

typedef struct {
    int mode;
    KlAsyncOp op;
    KlAsyncToken tok;
    KlHttpResponse *res;
    KlHttpResponseWriteFn w;
    void *wc;
    int fail_rc, fail_rc2;
    int end_rc;
    KlHttpStreamStatus late;
    int armed_before, armed_after;
    int edges_during, edges;   /* writable-edge calls: during the fail call, ever */
    int suspended_after;       /* the suspension was still the producer's after the call */
    size_t accepted;           /* body bytes Keel accepted before the failure */
    int resumed, cancelled;
    int drains_during;         /* on_drain calls from inside the fail call */
    int drain_pending;         /* output was still buffered at the handover (P_ON_DRAIN premise) */
    int moved_before_fail;     /* P_BEGIN_OOF: nothing pending when it failed (the watch moved it) */
    int oof_ticks;
    int held_after_begin;      /* P_BEGIN_OOF premise: output waited in Keel's buffer */
    int failed;
} Prod;
static Prod g_p;

/* Set only while the call runs: any callback that sees it ran from inside the call. */
static int g_in_fail, g_cb_during;
static void cb_mark(void) { if (g_in_fail) g_cb_during++; }

static int stream_fail(KlHttpResponse *res) {
    g_in_fail = 1;
    int rc = kl_http_response_stream_fail(res);
    g_in_fail = 0;
    return rc;
}

static void on_edge(void *ctx) { (void)ctx; cb_mark(); g_p.edges++; }

/* Write until the stream's capacity refuses, then arm the edge. */
static void write_until_blocked(void) {
    for (int i = 0; i < 4096; i++) {
        KlHttpStreamStatus st = kl_http_response_stream_try_write(g_p.res, g_fill, CHUNK);
        if (st == KL_HTTP_STREAM_WOULD_BLOCK) break;
        if (st != KL_HTTP_STREAM_ACCEPTED) { g_p.failed = 1; return; }
        g_p.accepted += CHUNK;
    }
    (void)kl_http_response_stream_on_writable(g_p.res, on_edge, NULL);
    g_p.armed_before = g_p.res->stream_writable_armed;
}

static void fail_now(void) {
    int e0 = g_p.edges;
    g_p.fail_rc = stream_fail(g_p.res);
    g_p.edges_during = g_p.edges - e0;
    g_p.armed_after = g_p.res->stream_writable_armed;
    g_p.fail_rc2 = stream_fail(g_p.res);
    g_p.end_rc = kl_http_response_end_stream(g_p.res);
    g_p.late = kl_http_response_stream_try_write(g_p.res, "late", 4);
}

static int g_cancel_ready;                   /* the timer failed the stream (cancel cases) */
static int g_drains;                         /* on_drain calls */
static void on_drain_fail(void *ctx) {
    (void)ctx;
    cb_mark();
    if (g_drains++ || g_p.mode != P_ON_DRAIN) return;   /* once, and only where it is the test */
    fail_now();
}
static void on_resume(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    cb_mark();
    g_p.resumed++;
    if (g_p.mode == P_RESUME) {
        KlHttpConn *c = kl_async_conn(&g_srv, g_p.tok);
        g_p.suspended_after = c == NULL;     /* resumed: the suspension is over */
        fail_now();                          /* the response is used in the resume's own frame */
    }
}
static void on_cancel(KlAsyncOp *op, void *ud) { (void)op; (void)ud; cb_mark(); g_p.cancelled++; }

static void timer_fire(void *ud);
static void timer_fire_oof_fail(void *ud) {
    (void)ud;
    KlHttpConn *c = kl_async_conn(&g_srv, g_p.tok);
    if (!c) { g_p.failed = 1; return; }
    g_p.res = kl_http_conn_response(c);      /* fetched again through the pending suspension */
    /* Wait (bounded) until the suspended connection moved everything accepted out of frame. */
    if (kl_http_response_stream_pending(g_p.res) > 0 && ++g_p.oof_ticks < 500) {
        (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 10, timer_fire_oof_fail, NULL);
        return;
    }
    g_p.moved_before_fail = kl_http_response_stream_pending(g_p.res) == 0;
    fail_now();
    g_p.suspended_after = kl_async_conn(&g_srv, g_p.tok) == c;
    kl_async_complete(&g_srv, g_p.tok);
}

static void timer_fire(void *ud) {
    (void)ud;
    KlHttpConn *c = kl_async_conn(&g_srv, g_p.tok);
    if (!c) { g_p.failed = 1; return; }
    g_p.res = &c->res;                       /* fetched through the pending suspension */
    if (g_p.mode == P_BEGIN_OOF) {           /* begun out of frame, through the token */
        KlHttpResponse *r = kl_http_conn_response(c);
        if (kl_http_response_header(r, "X-Begun", "timer") < 0 ||
            kl_http_response_begin_stream(r, 200, &g_p.w, &g_p.wc) < 0) { g_p.failed = 1; return; }
        /* Up to one capacity's worth, past the shrunk socket buffer: the rest waits in Keel's. */
        for (int i = 0; i < 16; i++) {
            KlHttpStreamStatus st = kl_http_response_stream_try_write(r, g_fill, CHUNK);
            if (st == KL_HTTP_STREAM_WOULD_BLOCK) break;
            if (st != KL_HTTP_STREAM_ACCEPTED) { g_p.failed = 1; return; }
            g_p.accepted += CHUNK;
        }
        g_p.held_after_begin = kl_http_response_stream_pending(r) > 0;
        /* the head and the body go out through the suspended stream's write watch meanwhile */
        (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 20, timer_fire_oof_fail, NULL);
        return;
    }
    if (g_p.mode == P_SUSPENDED) {
        write_until_blocked();
        kl_drain_on_drain(&g_p.res->drain, on_drain_fail, NULL);   /* must not run from the call */
        g_drains = 0;
        fail_now();
        g_p.drains_during = g_drains;
        g_p.suspended_after = kl_async_conn(&g_srv, g_p.tok) == c;
        kl_async_complete(&g_srv, g_p.tok);
    } else if (g_p.mode == P_RESUME) {
        kl_async_complete(&g_srv, g_p.tok);
    } else if (g_p.mode == P_ON_DRAIN) {
        /* 2 MiB through the writer: past any socket buffer and past a completion queue's bound, so
         * the outbound buffer still holds output at the handover on every loop. */
        for (int i = 0; i < 128; i++) {
            if (g_p.w(g_p.wc, g_fill, CHUNK) < 0) { g_p.failed = 1; break; }
            g_p.accepted += CHUNK;
        }
        g_p.drain_pending = kl_drain_pending(&g_p.res->drain);
        kl_drain_on_drain(&g_p.res->drain, on_drain_fail, NULL);
        kl_async_complete(&g_srv, g_p.tok);  /* the handover: on_drain runs after it */
    } else {                                 /* P_CANCEL */
        g_p.fail_rc = stream_fail(g_p.res);
        g_p.suspended_after = kl_async_conn(&g_srv, g_p.tok) == c;
        kl_atomic_store_int(&g_cancel_ready, 1);
    }
}

static void handle_s(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    shrink_sndbuf(kl_http_request_conn(req)->stream.fd);
    g_p.res = res;
    if (g_p.mode != P_BEGIN_OOF &&
        kl_http_response_begin_stream(res, 200, &g_p.w, &g_p.wc) < 0) { g_p.failed = 1; return; }
    switch (g_p.mode) {
    case P_INFRAME:
        if (kl_http_response_stream_try_write(res, g_fill, CHUNK) != KL_HTTP_STREAM_ACCEPTED)
            g_p.failed = 1;
        g_p.accepted = CHUNK;
        fail_now();
        break;
    case P_ENDED:
        if (kl_http_response_stream_try_write(res, g_fill, CHUNK) != KL_HTTP_STREAM_ACCEPTED)
            g_p.failed = 1;
        g_p.accepted = CHUNK;
        g_p.end_rc = kl_http_response_end_stream(res);
        g_p.fail_rc = stream_fail(res);
        break;
    case P_RESUME:
        if (kl_http_response_stream_try_write(res, g_fill, CHUNK) != KL_HTTP_STREAM_ACCEPTED)
            g_p.failed = 1;
        g_p.accepted = CHUNK;
        /* fall through */
    case P_SUSPENDED:
    case P_CANCEL:
    case P_ON_DRAIN:
    case P_BEGIN_OOF:
        g_p.op = (KlAsyncOp){ .on_resume = on_resume, .on_cancel = on_cancel };
        if (kl_async_suspend(&g_srv, kl_http_request_conn(req), &g_p.op, &g_p.tok) < 0) {
            g_p.failed = 1;
            return;
        }
        (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 20, timer_fire, NULL);
        break;
    default:
        break;
    }
}

/* The request body reader of /reject: refuses past 8 bytes; each callback checks it did not run
 * from inside the fail call. */
typedef struct { KlHttpBodyReader base; size_t got; } CapReader;
static CapReader g_reader;
static int cap_on_data(KlHttpBodyReader *self, const char *data, size_t len) {
    (void)data; cb_mark();
    CapReader *r = (CapReader *)self;
    r->got += len;
    return r->got > 8 ? -1 : 0;
}
static void cap_on_complete(KlHttpBodyReader *self) { (void)self; cb_mark(); }
static void cap_on_error(KlHttpBodyReader *self) { (void)self; cb_mark(); }
static void cap_destroy(KlHttpBodyReader *self) { (void)self; cb_mark(); }
static KlHttpBodyReader *cap_reader(KlAllocator *a, const KlHttpRequest *req, void *ud) {
    (void)a; (void)req; (void)ud;
    memset(&g_reader, 0, sizeof g_reader);
    g_reader.base.on_data = cap_on_data;
    g_reader.base.on_complete = cap_on_complete;
    g_reader.base.on_error = cap_on_error;
    g_reader.base.destroy = cap_destroy;
    return &g_reader.base;
}

/* POST: the stream is failed with output backed up, then the handler awaits a body its reader
 * refuses (an 8-byte cap): the rejection must not finish a failed stream. */
static void handle_reject(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    shrink_sndbuf(kl_http_request_conn(req)->stream.fd);
    g_p.res = res;
    if (kl_http_response_begin_stream(res, 200, &g_p.w, &g_p.wc) < 0) { g_p.failed = 1; return; }
    write_until_blocked();
    fail_now();
    kl_http_request_await_body(req);
}

static void handle_cs(KlHttpRequest *req, KlHttpResponse *res, void *ctx);
static void handle_lw(KlHttpRequest *req, KlHttpResponse *res, void *ctx);

static int server_start(size_t capacity, int tls) {
    static KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4, .stream_capacity = capacity,
                               .tls = tls ? &tls_cfg : NULL };
    if (kl_http_server_init(&g_srv, &cfg) < 0) return -1;
    kl_http_server_route(&g_srv, "GET", "/s", handle_s, NULL, NULL);
    kl_http_server_route(&g_srv, "HEAD", "/s", handle_s, NULL, NULL);
    kl_http_server_route(&g_srv, "GET", "/hello", handle_hello, NULL, NULL);
    kl_http_server_route(&g_srv, "GET", "/cs", handle_cs, NULL, NULL);
    kl_http_server_route(&g_srv, "GET", "/lw", handle_lw, NULL, NULL);
    kl_http_server_route(&g_srv, "HEAD", "/lw", handle_lw, NULL, NULL);
    kl_http_server_route_streaming_async(&g_srv, "POST", "/reject", handle_reject, NULL,
                                         cap_reader);
    kl_internal_plat_thread_create(&g_tid, server_thread_fn, &g_srv);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&g_srv) == 0; i++) kl_test_sleep_ms(10);
    return kl_http_server_bound_port(&g_srv);
}
static void server_stop(void) {
    kl_http_server_stop(&g_srv);
    kl_internal_plat_thread_join(&g_tid);
    kl_http_server_free(&g_srv);
}

static void prod_reset(int mode) {
    memset(&g_p, 0, sizeof g_p);
    g_in_fail = 0;
    g_cb_during = 0;
    g_drains = 0;
    kl_atomic_store_int(&g_cancel_ready, 0);
    g_p.mode = mode;
    memset(g_fill, 'F', sizeof g_fill);
}

/* One request on a keep-alive connection, `stall_ms` without reading, then read to the close (or
 * idle); then, if the connection is still open, GET /hello on it. *second: that answer arrived. */
static void exchange(int port, const char *rq, size_t rqlen, const char *body, int stall_ms,
                     Wire *w, int *second) {
    memset(w, 0, sizeof *w);
    *second = 0;
    w->wire = malloc(WIRE_CAP);
    int fd = connect_rcvbuf(port, 8192);
    if (fd < 0 || !w->wire) return;
    (void)kl_test_sockwrite(fd, rq, rqlen);
    if (body) { kl_test_sleep_ms(100); (void)kl_test_sockwrite(fd, body, strlen(body)); }
    if (stall_ms) kl_test_sleep_ms(stall_ms);
    read_all(fd, w, 1500);
    if (!w->closed && !w->reset) {
        size_t before = w->len;
        const char *rq2 = "GET /hello HTTP/1.1\r\nHost: x\r\n\r\n";
        (void)kl_test_sockwrite(fd, rq2, strlen(rq2));
        read_all(fd, w, 1500);
        *second = find(w->wire + before, w->len - before, "{\"ok\":true}") != NULL;
    }
    kl_test_closesock(fd);
}

static int completion_loop(void) {
    return (kl_internal_event_caps(&g_srv.ev.loop) & KL_EVENT_CAP_COMPLETION) != 0;
}

/* ── Cases ───────────────────────────────────────────────────────────────────────────────────── */

/* Failed inside the handler: the end is refused, so no terminator, and the connection is not reused
 * (with the call a no-op the end succeeds, the terminator goes out and the connection is reused). */
static void inframe_case(int *utest_result, int tls) {
    prod_reset(P_INFRAME);
    int port = server_start(256u * 1024u, tls);
    ASSERT_GT(port, 0);
    Wire w;
    int second;
    const char *rq = "GET /s HTTP/1.1\r\nHost: x\r\n\r\n";
    exchange(port, rq, strlen(rq), NULL, 0, &w, &second);
    server_stop();
    Decoded d = decode_first(&w, 'F');
    printf("  wire %zu, body %zu, terminated %d, closed %d, reset %d, second %d\n", w.len, d.body,
           d.terminated, w.closed, w.reset, second);
    EXPECT_FALSE(g_p.failed);
    EXPECT_FALSE(d.bad);
    EXPECT_TRUE(d.body <= g_p.accepted);                 /* a prefix of what was accepted */
    EXPECT_EQ(g_p.fail_rc, 0);
    EXPECT_EQ(g_p.fail_rc2, 0);                          /* idempotent */
    EXPECT_EQ(g_p.end_rc, -1);                           /* it can never complete */
    EXPECT_EQ(g_p.late, KL_HTTP_STREAM_ERROR);
    EXPECT_FALSE(d.terminated);
    EXPECT_TRUE(w.closed || w.reset);
    EXPECT_FALSE(second);                                /* never reused */
    EXPECT_EQ(g_cb_during, 0);
    free(w.wire);
}
UTEST(stream_fail, failed_in_the_handler_never_completes) { inframe_case(utest_result, 0); }
UTEST(stream_fail, failed_in_the_handler_never_completes_tls) { inframe_case(utest_result, 1); }

/* An ended stream is refused: the response and the connection are untouched. */
static void ended_case(int *utest_result, int tls) {
    prod_reset(P_ENDED);
    int port = server_start(256u * 1024u, tls);
    ASSERT_GT(port, 0);
    Wire w;
    int second;
    const char *rq = "GET /s HTTP/1.1\r\nHost: x\r\n\r\n";
    exchange(port, rq, strlen(rq), NULL, 0, &w, &second);
    server_stop();
    Decoded d = decode_first(&w, 'F');
    EXPECT_FALSE(g_p.failed);
    EXPECT_EQ(g_p.end_rc, 0);
    EXPECT_EQ(g_p.fail_rc, -1);
    EXPECT_TRUE(d.terminated);
    EXPECT_EQ(d.body, (size_t)CHUNK);
    EXPECT_TRUE(second);                                 /* reused, the next answer right after */
    free(w.wire);
}
UTEST(stream_fail, an_ended_stream_is_refused_and_kept) { ended_case(utest_result, 0); }
UTEST(stream_fail, an_ended_stream_is_refused_and_kept_tls) { ended_case(utest_result, 1); }

/* Suspended, output backed up, the edge armed: the call runs nothing, disarms the edge, leaves the
 * suspension the producer's; then the completion ends the connection. A readiness loop closes at the
 * handover without sending what is buffered (control: an abandoned stream is sent out first); a
 * completion loop delivers what it queued. Either way: a prefix, no terminator, no reuse, the edge
 * never fired, on_resume once. */
static void suspended_case(int *utest_result, int tls) {
    prod_reset(P_SUSPENDED);
    int port = server_start(256u * 1024u, tls);
    ASSERT_GT(port, 0);
    int completion = completion_loop();
    Wire w;
    int second;
    const char *rq = "GET /s HTTP/1.1\r\nHost: x\r\n\r\n";
    exchange(port, rq, strlen(rq), NULL, 400, &w, &second);
    server_stop();
    Decoded d = decode_first(&w, 'F');
    printf("  %s: accepted %zu, delivered %zu, terminated %d, closed %d, reset %d, edges %d\n",
           completion ? "completion" : "readiness", g_p.accepted, d.body, d.terminated, w.closed,
           w.reset, g_p.edges);
    EXPECT_FALSE(g_p.failed);
    EXPECT_GT(g_p.accepted, (size_t)0);
    EXPECT_EQ(g_p.armed_before, 1);
    EXPECT_EQ(g_p.fail_rc, 0);
    EXPECT_EQ(g_p.edges_during, 0);                      /* nothing ran inside the call */
    EXPECT_EQ(g_p.armed_after, 0);                       /* disarmed */
    EXPECT_EQ(g_p.fail_rc2, 0);
    EXPECT_EQ(g_p.end_rc, -1);
    EXPECT_EQ(g_p.late, KL_HTTP_STREAM_ERROR);
    EXPECT_TRUE(g_p.suspended_after);                    /* still the producer's */
    EXPECT_EQ(g_p.resumed, 1);
    EXPECT_EQ(g_p.cancelled, 0);
    EXPECT_EQ(g_p.edges, 0);                             /* never fired */
    EXPECT_EQ(g_p.drains_during, 0);                     /* on_drain did not run from the call */
    EXPECT_EQ(g_cb_during, 0);
    EXPECT_FALSE(d.bad);
    EXPECT_FALSE(d.terminated);
    EXPECT_TRUE(d.body <= g_p.accepted);
    EXPECT_TRUE(w.closed || w.reset);
    EXPECT_FALSE(second);
    if (!completion) EXPECT_TRUE(d.body < g_p.accepted);   /* the buffered rest was not sent */
    free(w.wire);
}
UTEST(stream_fail, suspended_with_output_backed_up) { suspended_case(utest_result, 0); }
UTEST(stream_fail, suspended_with_output_backed_up_tls) { suspended_case(utest_result, 1); }

/* A body rejected after the failure does not finish the failed stream (control: an abandoned stream
 * is finished first on a readiness loop). */
static void reject_case(int *utest_result, int tls) {
    prod_reset(P_REJECT);
    int port = server_start(256u * 1024u, tls);
    ASSERT_GT(port, 0);
    int completion = completion_loop();
    Wire w;
    int second;
    const char *rq = "POST /reject HTTP/1.1\r\nHost: x\r\nContent-Length: 64\r\n\r\n";
    exchange(port, rq, strlen(rq),
             "0123456789012345678901234567890123456789012345678901234567890123", 400, &w, &second);
    server_stop();
    Decoded d = decode_first(&w, 'F');
    printf("  %s: accepted %zu, delivered %zu, terminated %d, closed %d, reset %d\n",
           completion ? "completion" : "readiness", g_p.accepted, d.body, d.terminated, w.closed,
           w.reset);
    EXPECT_FALSE(g_p.failed);
    EXPECT_EQ(g_p.fail_rc, 0);
    EXPECT_FALSE(d.bad);
    EXPECT_FALSE(d.terminated);
    EXPECT_TRUE(d.body <= g_p.accepted);
    EXPECT_TRUE(w.closed || w.reset);
    EXPECT_FALSE(second);
    EXPECT_TRUE(find(w.wire, w.len, " 413 ") == NULL);  /* no rejection inside the body */
    EXPECT_EQ(g_cb_during, 0);                           /* the reader included */
    if (!completion) EXPECT_TRUE(d.body < g_p.accepted);
    free(w.wire);
}
UTEST(stream_fail, a_body_rejected_after_the_failure_does_not_finish_it) { reject_case(utest_result, 0); }
UTEST(stream_fail, a_body_rejected_after_the_failure_does_not_finish_it_tls) { reject_case(utest_result, 1); }

/* Failed from on_resume (the resumed op's own frame): as in the handler. The suspension is over
 * (kl_async_conn answers NULL), the end is refused, no terminator, no reuse. */
static void resume_case(int *utest_result, int tls) {
    prod_reset(P_RESUME);
    int port = server_start(256u * 1024u, tls);
    ASSERT_GT(port, 0);
    Wire w;
    int second;
    const char *rq = "GET /s HTTP/1.1\r\nHost: x\r\n\r\n";
    exchange(port, rq, strlen(rq), NULL, 0, &w, &second);
    server_stop();
    Decoded d = decode_first(&w, 'F');
    printf("  wire %zu, body %zu, terminated %d, closed %d, reset %d, second %d\n", w.len, d.body,
           d.terminated, w.closed, w.reset, second);
    EXPECT_FALSE(g_p.failed);
    EXPECT_EQ(g_p.resumed, 1);
    EXPECT_EQ(g_p.cancelled, 0);
    EXPECT_TRUE(g_p.suspended_after);
    EXPECT_EQ(g_p.fail_rc, 0);
    EXPECT_EQ(g_p.fail_rc2, 0);
    EXPECT_EQ(g_p.end_rc, -1);
    EXPECT_EQ(g_p.late, KL_HTTP_STREAM_ERROR);
    EXPECT_FALSE(d.bad);
    EXPECT_TRUE(d.body <= g_p.accepted);
    EXPECT_FALSE(d.terminated);
    EXPECT_TRUE(w.closed || w.reset);
    EXPECT_FALSE(second);
    EXPECT_EQ(g_cb_during, 0);
    free(w.wire);
}
UTEST(stream_fail, failed_from_on_resume_never_completes) { resume_case(utest_result, 0); }
UTEST(stream_fail, failed_from_on_resume_never_completes_tls) { resume_case(utest_result, 1); }

/* Failed from the response's on_drain after the handover (the op completed with output still
 * buffered; on_drain may still write this response): the end it then tries is refused, so no
 * terminator and no reuse (with the call a no-op that end succeeds and the connection is reused). */
static void on_drain_case(int *utest_result, int tls) {
    prod_reset(P_ON_DRAIN);
    int port = server_start(8u * 1024u * 1024u, tls);   /* the writer is fatal at its buffer's cap */
    ASSERT_GT(port, 0);
    int completion = completion_loop();
    Wire w;
    int second;
    const char *rq = "GET /s HTTP/1.1\r\nHost: x\r\n\r\n";
    exchange(port, rq, strlen(rq), NULL, 400, &w, &second);
    server_stop();
    Decoded d = decode_first(&w, 'F');
    printf("  %s: accepted %zu, delivered %zu, pending at handover %d, drains %d, terminated %d, "
           "closed %d, reset %d, second %d\n", completion ? "completion" : "readiness",
           g_p.accepted, d.body, g_p.drain_pending, g_drains, d.terminated, w.closed, w.reset,
           second);
    EXPECT_FALSE(g_p.failed);
    EXPECT_TRUE(g_p.drain_pending);                      /* premise: on_drain follows the handover */
    EXPECT_GE(g_drains, 1);
    EXPECT_EQ(g_p.fail_rc, 0);
    EXPECT_EQ(g_p.fail_rc2, 0);
    EXPECT_EQ(g_p.end_rc, -1);
    EXPECT_EQ(g_p.late, KL_HTTP_STREAM_ERROR);
    EXPECT_FALSE(d.bad);
    EXPECT_TRUE(d.body <= g_p.accepted);
    EXPECT_FALSE(d.terminated);
    EXPECT_TRUE(w.closed || w.reset);
    EXPECT_FALSE(second);
    EXPECT_EQ(g_cb_during, 0);
    free(w.wire);
}
UTEST(stream_fail, failed_from_on_drain_after_the_handover) { on_drain_case(utest_result, 0); }
UTEST(stream_fail, failed_from_on_drain_after_the_handover_tls) { on_drain_case(utest_result, 1); }

/* A stream begun out of frame (a timer, through the token, while suspended: a header, the begin on
 * kl_http_conn_response and writes past the socket's room), its output moved by the suspended
 * connection, then failed through the token from a later timer once nothing is pending: exactly as a
 * stream begun in the handler. Everything accepted before the failure arrives, then the connection
 * closes: no terminating chunk, no reuse; later writes answer ERROR and the end is refused. */
static void begin_oof_case(int *utest_result, int tls) {
    prod_reset(P_BEGIN_OOF);
    int port = server_start(256u * 1024u, tls);
    ASSERT_GT(port, 0);
    int completion = completion_loop();
    Wire w;
    int second;
    const char *rq = "GET /s HTTP/1.1\r\nHost: x\r\n\r\n";
    /* The client reads nothing for 400 ms: the timer's writes fill the socket and the rest is held
     * in Keel's buffer, whatever the loopback's speed. */
    exchange(port, rq, strlen(rq), NULL, 400, &w, &second);
    server_stop();
    Decoded d = decode_first(&w, 'F');
    printf("  %s: head %d (X-Begun %d), accepted %zu, body %zu, moved %d (%d ticks), terminated %d, "
           "closed %d, reset %d, second %d\n", completion ? "completion" : "readiness", d.has_head,
           find(w.wire, w.len, "X-Begun: timer") != NULL, g_p.accepted, d.body, g_p.moved_before_fail,
           g_p.oof_ticks, d.terminated, w.closed, w.reset, second);
    EXPECT_FALSE(g_p.failed);
    EXPECT_TRUE(d.has_head);                             /* the begin reached the wire */
    EXPECT_TRUE(find(w.wire, w.len, "X-Begun: timer") != NULL);
    EXPECT_TRUE(g_p.held_after_begin);                   /* premise: held for the watch to move */
    EXPECT_TRUE(g_p.moved_before_fail);                  /* moved while suspended */
    EXPECT_EQ(d.body, g_p.accepted);                     /* all of it delivered before the close */
    EXPECT_EQ(g_p.fail_rc, 0);
    EXPECT_EQ(g_p.fail_rc2, 0);
    EXPECT_EQ(g_p.end_rc, -1);
    EXPECT_EQ(g_p.late, KL_HTTP_STREAM_ERROR);
    EXPECT_EQ(g_p.edges_during, 0);
    EXPECT_TRUE(g_p.suspended_after);
    EXPECT_EQ(g_p.resumed, 1);
    EXPECT_EQ(g_p.cancelled, 0);
    EXPECT_FALSE(d.bad);
    EXPECT_TRUE(d.body <= g_p.accepted);
    EXPECT_FALSE(d.terminated);
    EXPECT_TRUE(w.closed || w.reset);
    EXPECT_FALSE(second);
    EXPECT_EQ(g_cb_during, 0);
    free(w.wire);
}
UTEST(stream_fail, begun_out_of_frame_through_the_token_then_failed) { begin_oof_case(utest_result, 0); }
UTEST(stream_fail, begun_out_of_frame_through_the_token_then_failed_tls) { begin_oof_case(utest_result, 1); }

/* HEAD: a stream with no body is not failed (Keel's own failures cannot reach it): refused, nothing
 * changed - its end still succeeds and the connection is reused. */
UTEST(stream_fail, a_head_stream_is_refused) {
    prod_reset(P_INFRAME);
    int port = server_start(256u * 1024u, 0);
    ASSERT_GT(port, 0);
    Wire w;
    int second;
    const char *rq = "HEAD /s HTTP/1.1\r\nHost: x\r\n\r\n";
    exchange(port, rq, strlen(rq), NULL, 0, &w, &second);
    server_stop();
    EXPECT_EQ(g_p.fail_rc, -1);
    EXPECT_EQ(g_p.fail_rc2, -1);
    EXPECT_EQ(g_p.end_rc, 0);
    EXPECT_TRUE(second);
    free(w.wire);
}

/* A failed stream's suspension still ends exactly once when the client goes away or the server is
 * freed: on_cancel, never on_resume. */
static void cancel_case(int *utest_result, int client_leaves) {
    prod_reset(P_CANCEL);
    int port = server_start(256u * 1024u, 0);
    ASSERT_GT(port, 0);
    int fd = connect_rcvbuf(port, 8192);
    ASSERT_TRUE(fd >= 0);
    const char *rq = "GET /s HTTP/1.1\r\nHost: x\r\n\r\n";
    (void)kl_test_sockwrite(fd, rq, strlen(rq));
    for (int i = 0; i < 500 && !kl_atomic_load_int(&g_cancel_ready); i++)
        kl_test_sleep_ms(10);                            /* begun, suspended, failed */
    ASSERT_TRUE(kl_atomic_load_int(&g_cancel_ready));
    if (client_leaves) {
        kl_test_closesock(fd);
        kl_test_sleep_ms(300);
    }
    server_stop();
    if (!client_leaves) kl_test_closesock(fd);
    EXPECT_FALSE(g_p.failed);
    EXPECT_EQ(g_p.fail_rc, 0);
    EXPECT_TRUE(g_p.suspended_after);
    EXPECT_EQ(g_p.resumed, 0);
    EXPECT_EQ(g_p.cancelled, 1);
    EXPECT_EQ(g_cb_during, 0);
}
UTEST(stream_fail, the_client_leaving_after_the_failure_cancels_once) { cancel_case(utest_result, 1); }
UTEST(stream_fail, freeing_the_server_after_the_failure_cancels_once) { cancel_case(utest_result, 0); }

/* ── The legacy compressed writer: a codec failure is a failed stream ────────────────────────────
 * kl_http_compress_stream_write or kl_http_compress_stream_end whose codec fails fails the
 * response's stream as well, so HTTP/1.x hands it over as any failed stream: no terminating chunk,
 * never kept alive, from the handler, from on_resume, and from on_drain after the handover. Each
 * case then tries what a no-op failure would let through, the response's own end: refused, so the
 * client reads a truncated chunked body and a closed connection, never a cleanly ended body holding a
 * truncated codec member. A producer that just abandons the stream after the failure (the usual
 * shape) gets the same truncated body and close. The codec copies its input, so the body is the
 * fill bytes. */
typedef struct { KlCompress base; int fail_write, fail_end, destroys, feeds, bounded; } CsCodec;
static CsCodec g_csc;
static int csc_compress(KlCompress *self, const char *in, size_t n, char **out, size_t *ol,
                        KlAllocator *a) {
    (void)self; (void)in; (void)n; (void)out; (void)ol; (void)a;
    return -1;
}
static int csc_feed(KlCompress *self, const char *data, size_t len, int flush,
                    int (*emit)(void *ctx, const char *data, size_t len), void *ectx) {
    CsCodec *k = (CsCodec *)self;
    k->feeds++;
    if (flush == 1 ? k->fail_end : k->fail_write) return -1;
    return len ? emit(ectx, data, len) : 0;
}
static const char *csc_encoding(KlCompress *self) { (void)self; return "x-test"; }
static void csc_destroy(KlCompress *self) { ((CsCodec *)self)->destroys++; }
static size_t csc_bound(KlCompress *self, size_t len, int final) {
    (void)self; (void)final;
    return len + 16;
}
static KlCompress *csc_factory(KlCompressCtx *ctx, KlAllocator *a) {
    (void)ctx; (void)a;
    g_csc.base.compress = csc_compress;
    g_csc.base.feed = csc_feed;
    g_csc.base.encoding = csc_encoding;
    g_csc.base.reset = NULL;
    g_csc.base.destroy = csc_destroy;
    g_csc.base.flush_bound = g_csc.bounded ? csc_bound : NULL;
    return &g_csc.base;
}

/* The failing call. The codec has no flush_bound, so the bounded calls are refused on it; the
 * raw invalid write is a failure source of the response's own, for comparison. */
enum { CS_WRITE, CS_END, CS_TRY_WRITE, CS_TRY_END, CS_RAW_INVALID, CS_RAW_IOVCNT, CS_NONE,
       CS_HEAD_LEGACY,   /* HEAD: legacy write and end with a codec that fails if fed */
       CS_HEAD_BOUNDED,  /* HEAD: try_write and try_end on a bounded codec, for comparison */
       CS_LEGACY_NULL,   /* legacy write with NULL data and a length: fails the stream */
       CS_TRY_NULL };    /* bounded write with NULL data and a length, for comparison */
/* The sites after which the stream completes and the connection is kept. */
static int cs_completes(int site) {
    return site == CS_NONE || site == CS_HEAD_LEGACY || site == CS_HEAD_BOUNDED;
}
enum {
    CSM_INFRAME,    /* begin, write, fail, then try the response's end: all inside the handler */
    CSM_RESUME,     /* begin, write, suspend; a timer completes the op; on_resume fails, tries the end */
    CSM_ON_DRAIN,   /* begin, suspend; a timer writes 2 MiB, installs on_drain, completes the op;
                     * on_drain (after the handover) fails, then tries the end */
    CSM_ABANDON,    /* begin, write, fail the write, kl_http_compress_stream_end, return */
    CSM_BACKED,     /* as CSM_INFRAME, after 1 MiB the client does not read yet: output is held at
                     * the handover, which a readiness loop drops (an unfailed stream sends it) */
};

typedef struct {
    int mode, site;
    KlAsyncOp op;
    KlAsyncToken tok;
    KlHttpResponse *res;
    KlHttpCompressStream cs;
    int fail_rc, end_rc, late_rc, cs_end_rc;
    int stream_error;          /* the response's stream failed with the call */
    int released_by_call;      /* the codec's destroys right after the call */
    int head;                  /* the request is a HEAD */
    size_t accepted;
    int resumed, cancelled, failed, drain_pending, drains;
} CsProd;
static CsProd g_cs;

static int st_rc(KlHttpStreamStatus st) { return st == KL_HTTP_STREAM_ERROR ? -1 : (int)st; }
static void cs_fail_now(void) {
    switch (g_cs.site) {
    case CS_WRITE:
        g_csc.fail_write = 1;
        g_cs.fail_rc = kl_http_compress_stream_write(&g_cs.cs, g_fill, CHUNK);
        break;
    case CS_END:
        g_csc.fail_end = 1;
        g_cs.fail_rc = kl_http_compress_stream_end(&g_cs.cs);
        break;
    case CS_TRY_WRITE:
        g_cs.fail_rc = st_rc(kl_http_compress_stream_try_write(&g_cs.cs, g_fill, CHUNK));
        break;
    case CS_TRY_END:
        g_cs.fail_rc = st_rc(kl_http_compress_stream_try_end(&g_cs.cs));
        break;
    case CS_RAW_INVALID:
        g_cs.fail_rc = st_rc(kl_http_response_stream_try_write(g_cs.res, NULL, 3));
        break;
    case CS_RAW_IOVCNT: {
        KlIoVec v = { .base = g_fill, .len = 1 };
        g_cs.fail_rc = st_rc(kl_http_response_stream_try_writev(g_cs.res, &v, -1));
        break;
    }
    case CS_HEAD_LEGACY:                             /* would fail at once if the codec were fed */
        g_csc.fail_write = g_csc.fail_end = 1;
        g_cs.fail_rc = kl_http_compress_stream_write(&g_cs.cs, g_fill, CHUNK);
        g_cs.end_rc = kl_http_compress_stream_end(&g_cs.cs);
        g_cs.stream_error = g_cs.res->stream_error;
        g_cs.released_by_call = g_csc.destroys;
        return;
    case CS_HEAD_BOUNDED:
        g_cs.fail_rc = st_rc(kl_http_compress_stream_try_write(&g_cs.cs, g_fill, CHUNK));
        g_cs.end_rc = st_rc(kl_http_compress_stream_try_end(&g_cs.cs));
        g_cs.stream_error = g_cs.res->stream_error;
        g_cs.released_by_call = g_csc.destroys;
        return;
    case CS_LEGACY_NULL:
        g_cs.fail_rc = kl_http_compress_stream_write(&g_cs.cs, NULL, 3);
        break;
    case CS_TRY_NULL:
        g_cs.fail_rc = st_rc(kl_http_compress_stream_try_write(&g_cs.cs, NULL, 3));
        break;
    default:                                         /* no failure: the stream ends cleanly */
        g_cs.fail_rc = kl_http_compress_stream_end(&g_cs.cs);
        g_cs.end_rc = 0;
        g_cs.stream_error = g_cs.res->stream_error;
        g_cs.released_by_call = g_csc.destroys;
        return;
    }
    g_cs.released_by_call = g_csc.destroys;
    g_cs.stream_error = g_cs.res->stream_error;
    g_cs.late_rc = kl_http_compress_stream_write(&g_cs.cs, g_fill, CHUNK);
    if (g_cs.mode == CSM_ABANDON) {
        g_cs.cs_end_rc = kl_http_compress_stream_end(&g_cs.cs);
        return;
    }
    g_cs.end_rc = kl_http_response_end_stream(g_cs.res);      /* what a no-op would let through */
}

static int cs_write_fill(void) {
    if (kl_http_compress_stream_write(&g_cs.cs, g_fill, CHUNK) < 0) return -1;
    g_cs.accepted += CHUNK;
    return 0;
}

static void cs_on_drain(void *ctx) {
    (void)ctx;
    if (g_cs.drains++) return;
    cs_fail_now();
}
static void cs_on_resume(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    g_cs.resumed++;
    if (g_cs.mode == CSM_RESUME) cs_fail_now();
}
static void cs_on_cancel(KlAsyncOp *op, void *ud) { (void)op; (void)ud; g_cs.cancelled++; }

static void cs_timer(void *ud) {
    (void)ud;
    KlHttpConn *c = kl_async_conn(&g_srv, g_cs.tok);
    if (!c) { g_cs.failed = 1; return; }
    if (g_cs.mode == CSM_ON_DRAIN) {
        /* 2 MiB: past any socket buffer and a completion queue's bound, so output is still held at
         * the handover on every loop and on_drain follows it. */
        for (int i = 0; i < 128; i++)
            if (cs_write_fill() < 0) { g_cs.failed = 1; break; }
        g_cs.drain_pending = kl_drain_pending(&g_cs.res->drain);
        kl_drain_on_drain(&g_cs.res->drain, cs_on_drain, NULL);
    }
    kl_async_complete(&g_srv, g_cs.tok);
}

static void handle_cs(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    shrink_sndbuf(kl_http_request_conn(req)->stream.fd);
    g_cs.res = res;
    KlCompressConfig cc = { .factory = csc_factory };
    if (kl_http_compress_stream_begin(res, &cc, 200, &g_cs.cs) < 0) { g_cs.failed = 1; return; }
    if (g_cs.mode != CSM_ON_DRAIN && cs_write_fill() < 0) { g_cs.failed = 1; return; }
    for (int i = 1; g_cs.mode == CSM_BACKED && i < 64; i++)
        if (cs_write_fill() < 0) { g_cs.failed = 1; return; }
    if (g_cs.mode == CSM_INFRAME || g_cs.mode == CSM_ABANDON || g_cs.mode == CSM_BACKED) {
        cs_fail_now();
        return;
    }
    g_cs.op = (KlAsyncOp){ .on_resume = cs_on_resume, .on_cancel = cs_on_cancel };
    if (kl_async_suspend(&g_srv, kl_http_request_conn(req), &g_cs.op, &g_cs.tok) < 0) {
        g_cs.failed = 1;
        return;
    }
    (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 20, cs_timer, NULL);
}

static void cs_case_m(int *utest_result, int mode, int site, int tls, int head) {
    prod_reset(P_INFRAME);
    memset(&g_cs, 0, sizeof g_cs);
    memset(&g_csc, 0, sizeof g_csc);
    g_cs.mode = mode;
    g_cs.site = site;
    g_cs.head = head;
    g_csc.bounded = site == CS_HEAD_BOUNDED || site == CS_TRY_NULL;
    g_cs.end_rc = g_cs.cs_end_rc = 99;
    int port = server_start(8u * 1024u * 1024u, tls);   /* the legacy writer is fatal at its cap */
    ASSERT_GT(port, 0);
    int completion = completion_loop();
    Wire w;
    int second;
    const char *rq = head ? "HEAD /cs HTTP/1.1\r\nHost: x\r\n\r\n"
                          : "GET /cs HTTP/1.1\r\nHost: x\r\n\r\n";
    exchange(port, rq, strlen(rq), NULL, mode == CSM_ON_DRAIN || mode == CSM_BACKED ? 400 : 0, &w,
             &second);
    server_stop();
    kl_http_compress_stream_release(&g_cs.cs);
    EXPECT_EQ(g_csc.destroys, 1);                        /* released once, whoever released it */
    /* The finishing calls release the codec themselves, failed or not. */
    if (site == CS_END || site == CS_TRY_END || cs_completes(site))
        EXPECT_EQ(g_cs.released_by_call, 1);
    if (head) EXPECT_EQ(g_csc.feeds, 0);                 /* no codec runs for a HEAD response */
    if (site == CS_LEGACY_NULL || site == CS_TRY_NULL)   /* fed only by the valid writes */
        EXPECT_EQ((size_t)g_csc.feeds, head ? (size_t)0 : g_cs.accepted / CHUNK);
    Decoded d = decode_first(&w, 'F');
    printf("  %s: fail_rc %d, stream_error %d, end_rc %d, late %d, accepted %zu, body %zu, "
           "terminated %d, closed %d, reset %d, second %d\n", completion ? "completion" : "readiness",
           g_cs.fail_rc, g_cs.stream_error, g_cs.end_rc, g_cs.late_rc, g_cs.accepted, d.body,
           d.terminated, w.closed, w.reset, second);
    EXPECT_FALSE(g_cs.failed);
    if (cs_completes(site)) {                            /* a whole response, kept alive */
        EXPECT_EQ(g_cs.fail_rc, 0);
        EXPECT_EQ(g_cs.end_rc, 0);
        EXPECT_EQ(g_cs.stream_error, 0);
        EXPECT_TRUE(d.has_head);
        EXPECT_FALSE(w.closed || w.reset);
        EXPECT_TRUE(second);
        free(w.wire);
        return;
    }
    EXPECT_EQ(g_cs.fail_rc, -1);
    EXPECT_EQ(g_cs.stream_error, 1);                     /* the response's stream failed with it */
    EXPECT_EQ(g_cs.late_rc, -1);
    if (mode == CSM_ABANDON) EXPECT_EQ(g_cs.cs_end_rc, -1);
    else EXPECT_EQ(g_cs.end_rc, -1);                     /* it can never be ended cleanly */
    if (mode == CSM_RESUME) {
        EXPECT_EQ(g_cs.resumed, 1);
        EXPECT_EQ(g_cs.cancelled, 0);
    }
    if (mode == CSM_ON_DRAIN) {
        EXPECT_TRUE(g_cs.drain_pending);                 /* premise: on_drain follows the handover */
        EXPECT_GE(g_cs.drains, 1);
    }
    if (mode == CSM_BACKED && !completion)
        EXPECT_TRUE(d.body < g_cs.accepted);             /* closed at the handover, rest not sent */
    EXPECT_TRUE(d.has_head);
    EXPECT_TRUE(find(w.wire, w.len, "Content-Encoding: x-test") != NULL);
    if (head) EXPECT_EQ(d.body, (size_t)0);              /* a HEAD response carries no body */
    EXPECT_FALSE(d.bad);
    EXPECT_TRUE(d.body <= g_cs.accepted);                /* a prefix of what was accepted */
    EXPECT_FALSE(d.terminated);                          /* a truncated chunked body ... */
    EXPECT_TRUE(w.closed || w.reset);                    /* ... and a closed connection */
    EXPECT_FALSE(second);                                /* never reused */
    free(w.wire);
}
static void cs_case(int *utest_result, int mode, int site, int tls) {
    cs_case_m(utest_result, mode, site, tls, 0);
}

UTEST(compressed_stream_fail, codec_fails_a_legacy_write_in_the_handler) {
    cs_case(utest_result, CSM_INFRAME, CS_WRITE, 0);
}
UTEST(compressed_stream_fail, codec_fails_a_legacy_write_in_the_handler_tls) {
    cs_case(utest_result, CSM_INFRAME, CS_WRITE, 1);
}
UTEST(compressed_stream_fail, codec_fails_the_legacy_end_in_the_handler) {
    cs_case(utest_result, CSM_INFRAME, CS_END, 0);
}
UTEST(compressed_stream_fail, codec_fails_the_legacy_end_in_the_handler_tls) {
    cs_case(utest_result, CSM_INFRAME, CS_END, 1);
}
UTEST(compressed_stream_fail, codec_fails_a_legacy_write_from_on_resume) {
    cs_case(utest_result, CSM_RESUME, CS_WRITE, 0);
}
UTEST(compressed_stream_fail, codec_fails_the_legacy_end_from_on_resume) {
    cs_case(utest_result, CSM_RESUME, CS_END, 0);
}
UTEST(compressed_stream_fail, codec_fails_a_legacy_write_from_on_drain_after_the_handover) {
    cs_case(utest_result, CSM_ON_DRAIN, CS_WRITE, 0);
}
UTEST(compressed_stream_fail, codec_fails_a_legacy_write_from_on_drain_after_the_handover_tls) {
    cs_case(utest_result, CSM_ON_DRAIN, CS_WRITE, 1);
}
UTEST(compressed_stream_fail, codec_fails_the_legacy_end_from_on_drain_after_the_handover) {
    cs_case(utest_result, CSM_ON_DRAIN, CS_END, 0);
}
UTEST(compressed_stream_fail, abandoned_after_a_failed_legacy_write) {
    cs_case(utest_result, CSM_ABANDON, CS_WRITE, 0);
}
UTEST(compressed_stream_fail, codec_fails_a_legacy_write_with_output_backed_up) {
    cs_case(utest_result, CSM_BACKED, CS_WRITE, 0);
}
UTEST(compressed_stream_fail, codec_fails_a_legacy_write_with_output_backed_up_tls) {
    cs_case(utest_result, CSM_BACKED, CS_WRITE, 1);
}

/* The legacy write with NULL data and a length fails the open stream before the codec is fed, as the
 * bounded write does: the connection closes with no terminating chunk and is never reused. */
UTEST(compressed_stream_fail, legacy_null_write_in_the_handler) {
    cs_case(utest_result, CSM_INFRAME, CS_LEGACY_NULL, 0);
}
UTEST(compressed_stream_fail, legacy_null_write_in_the_handler_tls) {
    cs_case(utest_result, CSM_INFRAME, CS_LEGACY_NULL, 1);
}
UTEST(compressed_stream_fail, legacy_null_write_from_on_resume) {
    cs_case(utest_result, CSM_RESUME, CS_LEGACY_NULL, 0);
}
UTEST(compressed_stream_fail, legacy_null_write_from_on_drain_after_the_handover) {
    cs_case(utest_result, CSM_ON_DRAIN, CS_LEGACY_NULL, 0);
}
UTEST(compressed_stream_fail, abandoned_after_a_legacy_null_write) {
    cs_case(utest_result, CSM_ABANDON, CS_LEGACY_NULL, 0);
}
UTEST(compressed_stream_fail, bounded_null_write_in_the_handler) {
    cs_case(utest_result, CSM_INFRAME, CS_TRY_NULL, 0);
}

/* A codec without flush_bound, after legacy output (the handler's write): the first bounded call,
 * try_write or try_end, fails the response's stream too, so the stream ends as any failed one. */
UTEST(compressed_stream_fail, unbounded_codec_try_write_in_the_handler) {
    cs_case(utest_result, CSM_INFRAME, CS_TRY_WRITE, 0);
}
UTEST(compressed_stream_fail, unbounded_codec_try_write_in_the_handler_tls) {
    cs_case(utest_result, CSM_INFRAME, CS_TRY_WRITE, 1);
}
UTEST(compressed_stream_fail, unbounded_codec_try_end_in_the_handler) {
    cs_case(utest_result, CSM_INFRAME, CS_TRY_END, 0);
}
UTEST(compressed_stream_fail, unbounded_codec_try_end_in_the_handler_tls) {
    cs_case(utest_result, CSM_INFRAME, CS_TRY_END, 1);
}
UTEST(compressed_stream_fail, unbounded_codec_try_write_from_on_resume) {
    cs_case(utest_result, CSM_RESUME, CS_TRY_WRITE, 0);
}
UTEST(compressed_stream_fail, unbounded_codec_try_end_from_on_resume) {
    cs_case(utest_result, CSM_RESUME, CS_TRY_END, 0);
}
UTEST(compressed_stream_fail, unbounded_codec_try_write_from_on_drain_after_the_handover) {
    cs_case(utest_result, CSM_ON_DRAIN, CS_TRY_WRITE, 0);
}
UTEST(compressed_stream_fail, unbounded_codec_try_end_from_on_drain_after_the_handover) {
    cs_case(utest_result, CSM_ON_DRAIN, CS_TRY_END, 0);
}
UTEST(compressed_stream_fail, unbounded_codec_try_write_with_output_backed_up) {
    cs_case(utest_result, CSM_BACKED, CS_TRY_WRITE, 0);
}

/* HEAD: no body leaves the response, so neither compressed writer runs the codec. A valid legacy
 * write and end on HEAD (with a codec that fails if it is fed) and the bounded try_write and
 * try_end complete the same way: the head only, the codec never fed and released, the connection
 * kept and a second request answered on it. Argument checks come first: NULL data with a length,
 * through the legacy write as through the bounded one, a bounded call on a codec without
 * flush_bound and the response layer's invalid writes fail the HEAD stream, which closes the
 * connection at the handover as for any failed stream; a clean HEAD is the control. */
UTEST(compressed_stream_fail, head_legacy_write_and_end_complete_without_the_codec) {
    cs_case_m(utest_result, CSM_INFRAME, CS_HEAD_LEGACY, 0, 1);
}
UTEST(compressed_stream_fail, head_legacy_write_and_end_complete_without_the_codec_tls) {
    cs_case_m(utest_result, CSM_INFRAME, CS_HEAD_LEGACY, 1, 1);
}
UTEST(compressed_stream_fail, head_legacy_write_and_end_from_on_resume_complete) {
    cs_case_m(utest_result, CSM_RESUME, CS_HEAD_LEGACY, 0, 1);
}
UTEST(compressed_stream_fail, head_bounded_write_and_end_complete_the_same_way) {
    cs_case_m(utest_result, CSM_INFRAME, CS_HEAD_BOUNDED, 0, 1);
}
UTEST(compressed_stream_fail, head_legacy_null_write_closes) {
    cs_case_m(utest_result, CSM_INFRAME, CS_LEGACY_NULL, 0, 1);
}
UTEST(compressed_stream_fail, head_bounded_null_write_closes_the_same_way) {
    cs_case_m(utest_result, CSM_INFRAME, CS_TRY_NULL, 0, 1);
}
UTEST(compressed_stream_fail, head_unbounded_codec_try_write_closes) {
    cs_case_m(utest_result, CSM_INFRAME, CS_TRY_WRITE, 0, 1);
}
UTEST(compressed_stream_fail, head_invalid_write_closes_as_before) {
    cs_case_m(utest_result, CSM_INFRAME, CS_RAW_INVALID, 0, 1);
}
UTEST(compressed_stream_fail, head_negative_iovcnt_closes_as_before) {
    cs_case_m(utest_result, CSM_INFRAME, CS_RAW_IOVCNT, 0, 1);
}
UTEST(compressed_stream_fail, head_ended_cleanly_is_kept_alive) {
    cs_case_m(utest_result, CSM_INFRAME, CS_NONE, 0, 1);
}

/* ── The legacy writers' invalid input, live ──────────────────────────────────────────────────────
 * The writer from begin_stream (kl_internal_http_response_stream_write) and kl_internal_http_response_stream_writev
 * refuse an invalid write on an open stream as the bounded writer does: -1 and the stream failed,
 * so the end is refused, the connection closes with no terminating chunk and is never reused. A
 * HEAD stream too: the arguments are checked first. The valid empty write is the control (the
 * stream ends, the connection is reused). */
enum { LWL_NULL_DATA, LWL_V_NULL_BASE, LWL_V_NULL_IOV, LWL_V_IOVCNT_NEG, LWL_V_IOVCNT_OVER,
       LWL_EMPTY };
static struct { int site, rc, end_rc, late_rc, stream_error, failed; } g_lw;

static void handle_lw(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    KlHttpResponseWriteFn w;
    void *wc;
    if (kl_http_response_begin_stream(res, 200, &w, &wc) < 0) { g_lw.failed = 1; return; }
    if (w(wc, g_fill, CHUNK) < 0) g_lw.failed = 1;
    KlIoVec iov[KL_HTTP_STREAM_IOV_MAX + 1];
    for (int i = 0; i <= KL_HTTP_STREAM_IOV_MAX; i++) iov[i] = (KlIoVec){ .base = g_fill, .len = 1 };
    switch (g_lw.site) {
    case LWL_NULL_DATA:     g_lw.rc = w(wc, NULL, 5); break;
    case LWL_V_NULL_BASE:   iov[1] = (KlIoVec){ .base = NULL, .len = 5 };
                            g_lw.rc = kl_internal_http_response_stream_writev(res, iov, 2); break;
    case LWL_V_NULL_IOV:    g_lw.rc = kl_internal_http_response_stream_writev(res, NULL, 1); break;
    case LWL_V_IOVCNT_NEG:  g_lw.rc = kl_internal_http_response_stream_writev(res, iov, -1); break;
    case LWL_V_IOVCNT_OVER: g_lw.rc = kl_internal_http_response_stream_writev(res, iov,
                                                                     KL_HTTP_STREAM_IOV_MAX + 1);
                            break;
    default:                g_lw.rc = w(wc, NULL, 0);
                            if (kl_internal_http_response_stream_writev(res, NULL, 0) != 0) g_lw.failed = 1;
                            break;
    }
    g_lw.stream_error = res->stream_error;
    g_lw.end_rc = kl_http_response_end_stream(res);
    g_lw.late_rc = w(wc, "late", 4);
}

static void lw_case(int *utest_result, int site, int tls, int head) {
    prod_reset(P_INFRAME);
    memset(&g_lw, 0, sizeof g_lw);
    g_lw.site = site;
    int port = server_start(256u * 1024u, tls);
    ASSERT_GT(port, 0);
    Wire w;
    int second;
    const char *rq = head ? "HEAD /lw HTTP/1.1\r\nHost: x\r\n\r\n" : "GET /lw HTTP/1.1\r\nHost: x\r\n\r\n";
    exchange(port, rq, strlen(rq), NULL, 0, &w, &second);
    server_stop();
    Decoded d = decode_first(&w, 'F');
    printf("  site %d%s: rc %d, wire %zu, body %zu, terminated %d, closed %d, reset %d, second %d\n",
           site, head ? " HEAD" : "", g_lw.rc, w.len, d.body, d.terminated, w.closed, w.reset,
           second);
    EXPECT_FALSE(g_lw.failed);
    EXPECT_TRUE(d.has_head);
    if (site == LWL_EMPTY) {
        EXPECT_EQ(g_lw.rc, 0);
        EXPECT_EQ(g_lw.stream_error, 0);
        EXPECT_EQ(g_lw.end_rc, 0);
        EXPECT_TRUE(second);                             /* kept alive, the next answer on it */
        if (!head) {
            EXPECT_TRUE(d.terminated);
            EXPECT_EQ(d.body, (size_t)CHUNK);
        }
    } else {
        EXPECT_EQ(g_lw.rc, -1);
        EXPECT_EQ(g_lw.stream_error, 1);
        EXPECT_EQ(g_lw.end_rc, -1);                      /* it can never complete */
        EXPECT_EQ(g_lw.late_rc, -1);                     /* sticky */
        EXPECT_FALSE(d.terminated);
        EXPECT_FALSE(d.bad);
        EXPECT_TRUE(d.body <= (size_t)CHUNK);            /* a prefix of the valid chunk only */
        EXPECT_TRUE(w.closed || w.reset);
        EXPECT_FALSE(second);                            /* never reused */
    }
    free(w.wire);
}
UTEST(stream_legacy_invalid, null_data_write_closes_without_a_terminator) {
    lw_case(utest_result, LWL_NULL_DATA, 0, 0);
}
UTEST(stream_legacy_invalid, null_data_write_closes_without_a_terminator_tls) {
    lw_case(utest_result, LWL_NULL_DATA, 1, 0);
}
UTEST(stream_legacy_invalid, writev_null_base_closes_without_a_terminator) {
    lw_case(utest_result, LWL_V_NULL_BASE, 0, 0);
}
UTEST(stream_legacy_invalid, writev_null_base_closes_without_a_terminator_tls) {
    lw_case(utest_result, LWL_V_NULL_BASE, 1, 0);
}
UTEST(stream_legacy_invalid, writev_null_iov_closes_without_a_terminator) {
    lw_case(utest_result, LWL_V_NULL_IOV, 0, 0);
}
UTEST(stream_legacy_invalid, writev_negative_iovcnt_closes_without_a_terminator) {
    lw_case(utest_result, LWL_V_IOVCNT_NEG, 0, 0);
}
UTEST(stream_legacy_invalid, writev_too_many_iovecs_closes_without_a_terminator) {
    lw_case(utest_result, LWL_V_IOVCNT_OVER, 0, 0);
}
UTEST(stream_legacy_invalid, empty_writes_complete_and_keep_the_connection) {
    lw_case(utest_result, LWL_EMPTY, 0, 0);
}
UTEST(stream_legacy_invalid, empty_writes_complete_and_keep_the_connection_tls) {
    lw_case(utest_result, LWL_EMPTY, 1, 0);
}
UTEST(stream_legacy_invalid, head_null_data_write_closes) {
    lw_case(utest_result, LWL_NULL_DATA, 0, 1);
}
UTEST(stream_legacy_invalid, head_writev_null_base_closes) {
    lw_case(utest_result, LWL_V_NULL_BASE, 0, 1);
}
UTEST(stream_legacy_invalid, head_valid_writes_are_kept_alive) {
    lw_case(utest_result, LWL_EMPTY, 0, 1);
}

UTEST_MAIN();
