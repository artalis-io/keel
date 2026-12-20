/*
 * test_http_dispatch_carry.c: the server loop's dispatch of input a connection already holds
 * (docs/architecture/dispatch_carry.md).
 *
 * A drive of a connection dispatches at most one request head; what it leaves held where no socket
 * readiness and no posted receive will report it is marked and driven by the carry pass before the
 * next wait, which does not block while a drivable connection is marked. kl_async_complete and
 * kl_http_request_resume_body never run the connection's further work inside the call: request
 * dispatch and the body input awaiting the resumed request run from the server loop in a subsequent
 * iteration. The same suite runs on every event loop (readiness and completion); each test states the
 * contract property it pins:
 *
 *   progress  held input is served without a further readiness notification or a timeout;
 *   order     per-connection order, kept body bytes first;
 *   authority no handler or body callback runs inside a resume call;
 *   bound     at most one event head and one carried head per connection per loop iteration;
 *   fairness  connections holding input are served in the same iterations, none is closed for it;
 *   deferral  a connection resumed during the carry pass waits for the next pass;
 *   storage   the marks and their count never outlive a connection (close, cancel, slot reuse, free);
 *   no spin   a marked connection that cannot be driven never keeps the loop from blocking.
 *
 * The TLS engine is a test double (identity "crypto"): in read-ahead mode it takes everything the
 * socket has into its buffer and returns one record per read (pending() counts every byte it holds),
 * so requests a client sent together are held by the engine and no readiness event reports them; in
 * direct mode it reads at most one record from the socket per call, as an engine without read-ahead.
 */
#include "utest.h"
#include <keel/keel.h>
#include <keel/tls.h>
#include <keel/async.h>
#include <keel/timer.h>
#include <keel/thread_pool.h>
#include "net_compat.h"
#include "mock_tls.h"
#include "platform_thread.h"
#include "../../../src/kl_atomic.h"
#include "../../../src/protocols/http/http_internal.h"   /* white-box: the marks and the count */
#include "event_caps.h"          /* kl_internal_event_caps: which loops report a reset on a paused body */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#if !defined(_WIN32)
#include <sys/resource.h>
#endif

/* ── The record engine ───────────────────────────────────────────────────────────────────────── */

static int g_readahead;     /* socket mode: take everything the socket has into the engine */
static int g_rec_max;       /* the most one read returns (0: no limit) */
static int g_cut_heads;     /* a record ends at the end of a request head ("\r\n\r\n") */
static int g_pend_zero;     /* completion mode: pending() reports 0 (whole records held as ciphertext) */

static size_t rec_len(const unsigned char *p, size_t avail, size_t len) {
    size_t n = avail < len ? avail : len;
    const size_t mx = (size_t)kl_atomic_load_int(&g_rec_max);
    if (mx && n > mx) n = mx;
    if (kl_atomic_load_int(&g_cut_heads)) {
        for (size_t i = 0; i + 3 < n; i++)
            if (p[i] == '\r' && p[i + 1] == '\n' && p[i + 2] == '\r' && p[i + 3] == '\n') {
                n = i + 4;
                break;
            }
    }
    return n;
}

static kl_ssize_t rec_serve(MockTls *m, void *buf, size_t len) {
    size_t avail = m->in_len - m->in_pos;
    size_t n = rec_len(m->in + m->in_pos, avail, len);
    memcpy(buf, m->in + m->in_pos, n);
    m->in_pos += n;
    if (m->in_pos == m->in_len) m->in_pos = m->in_len = 0;
    return (kl_ssize_t)n;
}

static kl_ssize_t rec_read(KlTls *self, KlSocketHandle fd, void *buf, size_t len) {
    MockTls *m = (MockTls *)self;
    if (m->comp_mode) {
        if (m->in_len == m->in_pos) return 0;                 /* WANT_READ */
        return rec_serve(m, buf, len);
    }
    if (m->in_len == m->in_pos && kl_atomic_load_int(&g_readahead)) {
        for (;;) {                                            /* read ahead: all the socket has */
            if (mock_tls_grow(m->alloc, &m->in, &m->in_cap, m->in_len + 4096) < 0) return -1;
            kl_ssize_t r = kl_sockdef_recv(fd, m->in + m->in_len, m->in_cap - m->in_len);
            if (r > 0) { m->in_len += (size_t)r; continue; }
            if (r == 0) m->eof = 1;
            else if (kl_sockdef_io_status() != KL_IO_WOULD_BLOCK && m->in_len == 0) return -1;
            break;
        }
    }
    if (m->in_len > m->in_pos) return rec_serve(m, buf, len);
    if (m->eof) return -1;
    size_t want = len;
    const size_t mx = (size_t)kl_atomic_load_int(&g_rec_max);
    if (mx && want > mx) want = mx;
    kl_ssize_t r = kl_sockdef_recv(fd, buf, want);          /* direct: at most one record */
    if (r > 0) return r;
    if (r == 0) { m->eof = 1; return -1; }
    return kl_sockdef_io_status() == KL_IO_WOULD_BLOCK ? 0 : -1;
}

static size_t rec_pending(KlTls *self) {
    MockTls *m = (MockTls *)self;
    if (m->comp_mode && kl_atomic_load_int(&g_pend_zero)) return 0;
    return m->in_len - m->in_pos;
}

static KlTls *rec_create(KlTlsCtx *ctx, KlAllocator *alloc) {
    KlTls *t = mock_tls_create(ctx, alloc);
    if (!t) return NULL;
    t->read = rec_read;
    t->pending = rec_pending;
    return t;
}

static void engine(int readahead, int rec_max, int cut_heads, int pend_zero) {
    kl_atomic_store_int(&g_readahead, readahead);
    kl_atomic_store_int(&g_rec_max, rec_max);
    kl_atomic_store_int(&g_cut_heads, cut_heads);
    kl_atomic_store_int(&g_pend_zero, pend_zero);
}

/* ── Server, loop iterations, log ────────────────────────────────────────────────────────────── */

static KlHttpServer srv;
static KlPlatThread srv_tid;
static KlTlsConfig tls_cfg = { .ctx = NULL, .factory = rec_create };

/* Loop iterations, counted by a 0 ms timer that re-adds itself: kl_timer_fire runs once per
 * iteration and fires a timer added from its own callback in the next call, never the same one. */
static int g_iter;          /* loop thread only */
static int g_tick_on;
static void tick(void *ud) {
    (void)ud;
    g_iter++;
    if (kl_atomic_load_int(&g_tick_on)) (void)kl_timer_add(kl_http_server_event_ctx(&srv), 0, tick, NULL);
}

static char g_log[8192];    /* the loop thread's callback order; read once the run has returned */
static size_t g_log_len;
static void logs(const char *s) {
    size_t n = strlen(s);
    if (g_log_len + n + 2 >= sizeof g_log) return;
    memcpy(g_log + g_log_len, s, n);
    g_log_len += n;
    g_log[g_log_len++] = ',';
    g_log[g_log_len] = '\0';
}

static void srv_thread(void *arg) { (void)arg; (void)kl_http_server_run(&srv); }

static int srv_init(int tls, int max_conns, int read_timeout_ms, int body_timeout_ms, int drain_ms) {
    KlHttpServerConfig cfg = {
        .port = 0,
        .max_connections = max_conns,
        .read_timeout_ms = read_timeout_ms,
        .body_timeout_ms = body_timeout_ms,
        .drain_timeout_ms = drain_ms,
        .tls = tls ? &tls_cfg : NULL,
    };
    g_iter = 0;
    g_log_len = 0;
    g_log[0] = '\0';
    return kl_http_server_init(&srv, &cfg);
}

static int srv_run(int count_iterations) {
    kl_atomic_store_int(&g_tick_on, count_iterations);
    if (count_iterations) (void)kl_timer_add(kl_http_server_event_ctx(&srv), 0, tick, NULL);
    kl_internal_plat_thread_create(&srv_tid, srv_thread, NULL);
    for (int i = 0; i < 300 && kl_http_server_bound_port(&srv) == 0; i++) kl_test_sleep_ms(10);
    return kl_http_server_bound_port(&srv);
}

static void srv_join(void) {
    kl_atomic_store_int(&g_tick_on, 0);
    kl_http_server_stop(&srv);
    kl_internal_plat_thread_join(&srv_tid);
}

/* ── Client helpers ──────────────────────────────────────────────────────────────────────────── */

static KlSocketHandle cli_connect(int port) {
    KlSocketHandle fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0) { kl_test_closesock(fd); return KL_INVALID_SOCKET; }
    return fd;
}

static void cli_write(KlSocketHandle fd, const char *p, size_t n) {
    while (n > 0) {
        long w = kl_test_sockwrite(fd, p, n);
        if (w <= 0) {
            if (kl_test_poll1(fd, 1, 1000) <= 0) return;
            continue;
        }
        p += w;
        n -= (size_t)w;
    }
}

static int count_of(const char *hay, const char *needle) {
    int n = 0;
    for (const char *p = strstr(hay, needle); p; p = strstr(p + 1, needle)) n++;
    return n;
}

/* Read until `want` responses ("HTTP/1.1 " lines) are complete, the peer closes, or `ms` pass.
 * Returns the bytes read; *closed on EOF. */
static size_t cli_read(KlSocketHandle fd, char *buf, size_t cap, int want, int ms, int *closed) {
    size_t have = 0;
    *closed = 0;
    buf[0] = '\0';
    uint64_t start = kl_monotonic_ms();
    while (kl_monotonic_ms() - start < (uint64_t)ms && have + 1 < cap) {
        if (want > 0 && count_of(buf, "HTTP/1.1 ") >= want) {
            /* the last response's body: every response here ends with "]" */
            const char *last = buf;
            for (const char *p = strstr(buf, "HTTP/1.1 "); p; p = strstr(p + 1, "HTTP/1.1 ")) last = p;
            const char *hdr_end = strstr(last, "\r\n\r\n");
            const char *cl = strstr(last, "Content-Length: ");
            if (hdr_end && cl && (size_t)(buf + have - (hdr_end + 4)) >= (size_t)atoi(cl + 16)) break;
        }
        if (kl_test_poll1(fd, 0, 20) <= 0) continue;
        long n = kl_test_sockread(fd, buf + have, cap - 1 - have);
        if (n <= 0) { *closed = 1; break; }
        have += (size_t)n;
        buf[have] = '\0';
    }
    return have;
}

/* A 200 that carries `text` in an X-R header, flushed before the callback returns. On a readiness
 * loop kl_http_response_send is a direct flush (over TLS one segment per call), so the answer is out
 * by the time the frame that built it goes on, and that frame reaches its connection's next request
 * while it still runs: where a drive could read on to it. A completion loop refuses the call (the
 * server sends the answer itself). */
static void answer(KlHttpResponse *res, const char *text, size_t n) {
    char v[96];
    if (n >= sizeof v) n = sizeof v - 1;
    memcpy(v, text, n);
    v[n] = '\0';
    kl_http_response_status(res, 200);
    (void)kl_http_response_header(res, "X-R", v);
    for (int i = 0; i < 16 && kl_http_response_send(res) > 0; i++) {}
}

/* Answer "[<path>]". */
static void handle_echo_path(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    char out[64];
    int n = snprintf(out, sizeof out, "[%.*s]", (int)req->path_len, req->path);
    answer(res, out, (size_t)n);
}

/* ═══ progress, order, fairness: requests held together are all answered, in order ═══════════════
 * A client sends 300 requests in one write and then nothing (more than the 256 reads one drive's
 * bound allows). The engine takes them all with the first read, so after the first request no
 * readiness event reports the rest. Each must be answered, in order, on the same connection, long
 * before the read timeout. */
UTEST(dispatch_carry, held_requests_are_all_answered_in_order_without_a_new_event) {
    engine(1, 0, 1, 0);
    ASSERT_EQ(0, srv_init(1, 4, 8000, 0, 0));
    kl_http_server_route(&srv, "GET", "/r/:i", handle_echo_path, NULL, NULL);
    int port = srv_run(0);
    ASSERT_TRUE(port > 0);

    enum { N = 300 };
    static char reqs[N * 48];
    size_t rl = 0;
    for (int i = 0; i < N; i++) rl += (size_t)snprintf(reqs + rl, sizeof reqs - rl, "GET /r/%d HTTP/1.1\r\nHost: x\r\n\r\n", i);
    KlSocketHandle fd = cli_connect(port);
    ASSERT_TRUE(kl_handle_valid(fd));
    uint64_t t0 = kl_monotonic_ms();
    cli_write(fd, reqs, rl);
    static char buf[N * 640];
    int closed = 0;
    cli_read(fd, buf, sizeof buf, N, 6000, &closed);
    uint64_t took = kl_monotonic_ms() - t0;
    int answered = count_of(buf, "HTTP/1.1 200");
    int in_order = 1;
    const char *p = buf;
    for (int i = 0; i < N && in_order; i++) {
        char want[24];
        snprintf(want, sizeof want, "[/r/%d]", i);
        const char *q = strstr(p, want);
        if (!q) in_order = 0; else p = q + strlen(want);
    }
    /* The connection is kept: one more request on it is answered. */
    cli_write(fd, "GET /r/x HTTP/1.1\r\nHost: x\r\n\r\n", 30);
    static char more[512];
    int closed2 = 0;
    cli_read(fd, more, sizeof more, 1, 3000, &closed2);
    kl_test_closesock(fd);
    srv_join();
    kl_http_server_free(&srv);
    EXPECT_EQ(answered, N);
    EXPECT_TRUE(in_order);
    EXPECT_FALSE(closed);
    EXPECT_TRUE(took < 5000);                     /* long before the read timeout */
    EXPECT_TRUE(strstr(more, "[/r/x]") != NULL);
}

/* ═══ bound, fairness: one event head and one carried head per connection per iteration ═════════
 * Two connections hold 40 requests each. Every head dispatch is recorded with the loop iteration it
 * ran in: no connection gets more than two in one iteration, whatever it holds, and the two are
 * served in the same iterations, neither waiting for the other to finish. */
enum { B_MAX = 200 };
static struct { int iter; const void *conn; } g_b[B_MAX];
static int g_nb;
static void handle_bound(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    if (g_nb < B_MAX) { g_b[g_nb].iter = g_iter; g_b[g_nb].conn = kl_http_request_conn(req); g_nb++; }
    handle_echo_path(req, res, ud);
}

UTEST(dispatch_carry, at_most_one_event_and_one_carried_head_per_connection_per_iteration) {
    engine(1, 0, 1, 0);
    g_nb = 0;
    ASSERT_EQ(0, srv_init(1, 4, 8000, 0, 0));
    kl_http_server_route(&srv, "GET", "/r/:i", handle_bound, NULL, NULL);
    int port = srv_run(1);
    ASSERT_TRUE(port > 0);

    enum { N = 40 };
    static char reqs[N * 48];
    size_t rl = 0;
    for (int i = 0; i < N; i++) rl += (size_t)snprintf(reqs + rl, sizeof reqs - rl, "GET /r/%d HTTP/1.1\r\nHost: x\r\n\r\n", i);
    KlSocketHandle a = cli_connect(port), b = cli_connect(port);
    ASSERT_TRUE(kl_handle_valid(a) && kl_handle_valid(b));
    kl_test_sleep_ms(50);
    cli_write(a, reqs, rl);
    cli_write(b, reqs, rl);
    static char ba[N * 640], bb[N * 640];
    int ca = 0, cb = 0;
    cli_read(a, ba, sizeof ba, N, 6000, &ca);
    cli_read(b, bb, sizeof bb, N, 6000, &cb);
    kl_test_closesock(a);
    kl_test_closesock(b);
    srv_join();
    kl_http_server_free(&srv);

    EXPECT_EQ(count_of(ba, "HTTP/1.1 200"), N);
    EXPECT_EQ(count_of(bb, "HTTP/1.1 200"), N);
    EXPECT_EQ(g_nb, 2 * N);
    int worst = 0;
    for (int i = 0; i < g_nb; i++) {
        int k = 0;
        for (int j = 0; j < g_nb; j++)
            if (g_b[j].iter == g_b[i].iter && g_b[j].conn == g_b[i].conn) k++;
        if (k > worst) worst = k;
    }
    EXPECT_LE(worst, 2);
    /* Fairness: each connection's dispatches span the other's (neither runs to its end first). */
    const void *c0 = g_nb > 0 ? g_b[0].conn : NULL;
    int first[2] = { -1, -1 }, last[2] = { -1, -1 };
    for (int i = 0; i < g_nb; i++) {
        int w = g_b[i].conn == c0 ? 0 : 1;
        if (first[w] < 0) first[w] = g_b[i].iter;
        last[w] = g_b[i].iter;
    }
    EXPECT_TRUE(first[1] >= 0 && first[1] < last[0]);
    EXPECT_TRUE(first[0] < last[1]);
}

/* ═══ authority, order, equivalence: the same callback order on every loop ══════════════════════
 * One scripted connection: a request whose handler suspends, completed from a timer, with the next
 * request already held behind it; then a request body paused by on_data and resumed from a timer.
 * Neither kl_async_complete nor kl_http_request_resume_body runs any handler or body callback of
 * the connection inside the call: the next handler ("N") follows "C>", every "D" after the first
 * follows "P>". The recorded order is the same string on every event loop. */
static KlAsyncOp g_e_op;
static KlAsyncToken g_e_tok;
static KlHttpRequest *g_e_body_req;
static int g_e_paused;
static void e_resume(KlAsyncOp *op, void *ud) {
    (void)ud;
    logs("R");
    answer(kl_http_conn_response(op->conn), "[s]", 3);
}
static void e_complete(void *ud) {
    (void)ud;
    logs("C<");
    (void)kl_async_complete(&srv, g_e_tok);
    logs("C>");
}
static void e_handle_s(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    logs("S");
    memset(&g_e_op, 0, sizeof g_e_op);
    g_e_op.on_resume = e_resume;
    if (kl_async_suspend(&srv, kl_http_request_conn(req), &g_e_op, &g_e_tok) == 0)
        (void)kl_timer_add(kl_http_server_event_ctx(&srv), 20, e_complete, NULL);
}
static void e_handle_n(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    logs("N");
    answer(res, "[n]", 3);
}
static void e_unpause(void *ud) {
    (void)ud;
    logs("P<");
    kl_http_request_resume_body(g_e_body_req);
    logs("P>");
}
typedef struct { KlHttpBodyReader base; KlAllocator *alloc; char buf[64]; size_t len; } LogReader;
static int e_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    LogReader *r = (LogReader *)self;
    logs("D");
    if (r->len + n > sizeof r->buf) return -1;
    memcpy(r->buf + r->len, d, n);
    r->len += n;
    if (!g_e_paused) {
        g_e_paused = 1;
        kl_http_request_pause_body(g_e_body_req);
        (void)kl_timer_add(kl_http_server_event_ctx(&srv), 30, e_unpause, NULL);
    }
    return 0;
}
static void e_on_complete(KlHttpBodyReader *self) { (void)self; logs("E"); }
static void e_noop(KlHttpBodyReader *self) { (void)self; }
static void e_destroy(KlHttpBodyReader *self) { LogReader *r = (LogReader *)self; kl_free(r->alloc, r, sizeof *r); }
static KlHttpBodyReader *e_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    (void)ud;
    LogReader *r = kl_malloc(alloc, sizeof *r);
    if (!r) return NULL;
    memset(r, 0, sizeof *r);
    r->alloc = alloc;
    r->base.on_data = e_on_data;
    r->base.on_complete = e_on_complete;
    r->base.on_error = e_noop;
    r->base.destroy = e_destroy;
    g_e_body_req = (KlHttpRequest *)req;
    return &r->base;
}
static void e_handle_b(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    LogReader *r = (LogReader *)req->body_reader;
    char out[80];
    int n = snprintf(out, sizeof out, "[%.*s]", (int)r->len, r->buf);
    logs("H");
    answer(res, out, (size_t)n);
}

UTEST(dispatch_carry, execution_order_is_the_same_on_every_loop) {
    engine(1, 0, 1, 0);
    g_e_paused = 0;
    ASSERT_EQ(0, srv_init(1, 4, 8000, 0, 0));
    kl_http_server_route(&srv, "GET", "/s", e_handle_s, NULL, NULL);
    kl_http_server_route(&srv, "GET", "/n", e_handle_n, NULL, NULL);
    kl_http_server_route(&srv, "POST", "/b", e_handle_b, NULL, e_factory);
    int port = srv_run(0);
    ASSERT_TRUE(port > 0);
    KlSocketHandle fd = cli_connect(port);
    ASSERT_TRUE(kl_handle_valid(fd));
    const char *two = "GET /s HTTP/1.1\r\nHost: x\r\n\r\nGET /n HTTP/1.1\r\nHost: x\r\n\r\n";
    cli_write(fd, two, strlen(two));
    static char buf[4096];
    int closed = 0;
    cli_read(fd, buf, sizeof buf, 2, 3000, &closed);
    int first_two = count_of(buf, "HTTP/1.1 200") == 2 && strstr(buf, "[s]") && strstr(buf, "[n]") &&
                    strstr(buf, "[s]") < strstr(buf, "[n]");
    /* The body: four-byte records read one per call, straight from the socket. */
    engine(0, 4, 0, 0);
    const char *head = "POST /b HTTP/1.1\r\nHost: x\r\nContent-Length: 20\r\n\r\n";
    cli_write(fd, head, strlen(head));
    kl_test_sleep_ms(50);
    cli_write(fd, "0123456789abcdefghij", 20);
    cli_read(fd, buf, sizeof buf, 1, 3000, &closed);
    int body_ok = strstr(buf, "[0123456789abcdefghij]") != NULL;
    kl_test_closesock(fd);
    srv_join();
    kl_http_server_free(&srv);
    EXPECT_TRUE(first_two);
    EXPECT_TRUE(body_ok);
    EXPECT_STREQ("S,C<,R,C>,N,D,P<,P>,D,D,D,D,E,H,", g_log);
}

/* ═══ deferral, order: a resume made during the carry pass, and kept body bytes ════════════════════
 * Two requests on a streaming route each suspend before their body, with bytes of it read with the
 * head (kept). The first is resumed from a timer; the carry pass feeds its kept bytes, and its
 * on_complete, run by that pass, completes the second's suspension. The second connection's slot
 * comes later in the pool, yet it is not carried in that pass: its body callbacks run in a later
 * iteration. With `rest`, the second's client sends the rest of its body while it is suspended, so
 * the batch after the pass's wait has a read event for it: that event is left to the next
 * iteration too, and there the kept bytes come first. */
typedef struct { KlHttpBodyReader base; KlAllocator *alloc; int id; } KReader;
static KlHttpRequest *g_k_req[3];
static KlAsyncOp g_k_op[3];
static KlAsyncToken g_k_tok[3];
static char g_k_body[3][32];
static size_t g_k_len[3];
static int g_k_suspended[3];
static int g_k_first_data_iter[3];
static int g_k_resume2_iter;
static int g_k_err, g_k_destroy, g_k_cancel;   /* terminal callbacks of the k readers and ops */
static uint64_t g_k_err_ms, g_k_resume2_ms;
static int g_k_sleep_ms;    /* the second handler takes this long before it suspends */
static int g_k_pause1_ms;  /* >0: the first's on_resume pauses its body, resumed this much later */
static int g_k_mode;       /* 0: the first's on_complete completes the second's suspension;
                            * 1: the second is resumed early into a paused body, and the first's
                            *    on_complete resumes that body (kl_http_request_resume_body);
                            * 2: as 0, and the second's resume pauses its body */
static int k_id(const KlHttpRequest *req) {
    const char *v = kl_http_request_header(req, "X-Id");
    return (v && v[0] == '2') ? 2 : 1;
}
static void k_unpause1(void *ud) { (void)ud; kl_http_request_resume_body(g_k_req[1]); }
static void k_resume(KlAsyncOp *op, void *ud) {
    (void)op;
    int id = (int)(intptr_t)ud;
    (void)kl_http_request_await_body(g_k_req[id]);
    if (id == 2 && (g_k_mode == 1 || g_k_mode == 2)) kl_http_request_pause_body(g_k_req[id]);
    if (id == 1 && g_k_pause1_ms) {
        kl_http_request_pause_body(g_k_req[id]);
        (void)kl_timer_add(kl_http_server_event_ctx(&srv), (uint64_t)g_k_pause1_ms, k_unpause1, NULL);
    }
}
static void k_cancel(KlAsyncOp *op, void *ud) { (void)op; (void)ud; g_k_cancel++; }
static void k_complete1(void *ud) { (void)ud; (void)kl_async_complete(&srv, g_k_tok[1]); }
static void k_complete2(void *ud) { (void)ud; (void)kl_async_complete(&srv, g_k_tok[2]); }
static void k_handle(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    int id = k_id(req);
    g_k_req[id] = req;
    if (id == 2 && g_k_sleep_ms) kl_test_sleep_ms((unsigned)g_k_sleep_ms);
    memset(&g_k_op[id], 0, sizeof g_k_op[id]);
    g_k_op[id].on_resume = k_resume;
    g_k_op[id].on_cancel = k_cancel;
    g_k_op[id].user_data = (void *)(intptr_t)id;
    if (kl_async_suspend(&srv, kl_http_request_conn(req), &g_k_op[id], &g_k_tok[id]) == 0) {
        kl_atomic_store_int(&g_k_suspended[id], 1);
        if (id == 1) (void)kl_timer_add(kl_http_server_event_ctx(&srv), 400, k_complete1, NULL);
        if (id == 2 && g_k_mode == 1) (void)kl_timer_add(kl_http_server_event_ctx(&srv), 150, k_complete2, NULL);
    }
}
static int k_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    KReader *r = (KReader *)self;
    if (g_k_first_data_iter[r->id] < 0) g_k_first_data_iter[r->id] = g_iter;
    if (g_k_len[r->id] + n >= sizeof g_k_body[0]) return -1;
    memcpy(g_k_body[r->id] + g_k_len[r->id], d, n);
    g_k_len[r->id] += n;
    return 0;
}
static void k_answer(int id) {
    char out[48];
    int n = snprintf(out, sizeof out, "[%.*s]", (int)g_k_len[id], g_k_body[id]);
    KlHttpResponse *res = kl_http_conn_response(kl_http_request_conn(g_k_req[id]));
    kl_http_response_status(res, 200);
    (void)kl_http_response_body_copy(res, out, (size_t)n);
    (void)kl_http_request_send_response(g_k_req[id]);
}
static void k_on_complete(KlHttpBodyReader *self) {
    KReader *r = (KReader *)self;
    if (r->id == 1 && kl_atomic_load_int(&g_k_suspended[2])) {
        g_k_resume2_iter = g_iter;
        g_k_resume2_ms = kl_monotonic_ms();
        if (g_k_mode == 1) kl_http_request_resume_body(g_k_req[2]);   /* a paused, marked body */
        else (void)kl_async_complete(&srv, g_k_tok[2]);   /* another connection, from the carry pass */
    }
    k_answer(r->id);
}
static void k_noop(KlHttpBodyReader *self) { (void)self; g_k_err++; g_k_err_ms = kl_monotonic_ms(); }
static void k_destroy(KlHttpBodyReader *self) { KReader *r = (KReader *)self; g_k_destroy++; kl_free(r->alloc, r, sizeof *r); }
static KlHttpBodyReader *k_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    (void)ud;
    KReader *r = kl_malloc(alloc, sizeof *r);
    if (!r) return NULL;
    memset(r, 0, sizeof *r);
    r->alloc = alloc;
    r->id = k_id(req);
    r->base.on_data = k_on_data;
    r->base.on_complete = k_on_complete;
    r->base.on_error = k_noop;
    r->base.destroy = k_destroy;
    return &r->base;
}

static void k_reset(void) {
    for (int i = 0; i < 3; i++) {
        g_k_req[i] = NULL;
        g_k_len[i] = 0;
        g_k_body[i][0] = '\0';
        kl_atomic_store_int(&g_k_suspended[i], 0);
        g_k_first_data_iter[i] = -1;
    }
    g_k_resume2_iter = -1;
    g_k_err = g_k_destroy = g_k_cancel = 0;
    g_k_err_ms = g_k_resume2_ms = 0;
    g_k_sleep_ms = 0;
    g_k_pause1_ms = 0;
    g_k_mode = 0;
}

/* Run the two-connection script. `rest` 1: the second sends the last five body bytes while
 * suspended; 2: it sends its whole body then (nothing is kept). Fills the two responses. */
static int k_run(int tls, int rest, int body_timeout_ms, char *r1, char *r2, size_t cap) {
    engine(0, 0, 0, 0);
    if (srv_init(tls, 4, 8000, body_timeout_ms, 0) != 0) return -1;
    kl_http_server_route_streaming_async(&srv, "POST", "/k", k_handle, NULL, k_factory);
    int port = srv_run(1);
    if (port <= 0) return -1;
    KlSocketHandle c1 = cli_connect(port);
    kl_test_sleep_ms(30);
    KlSocketHandle c2 = cli_connect(port);   /* a later slot than c1's */
    const char *h1 = "POST /k HTTP/1.1\r\nHost: x\r\nX-Id: 1\r\nContent-Length: 10\r\n\r\nAAAAABBBBB";
    const char *h2 = rest == 2 ? "POST /k HTTP/1.1\r\nHost: x\r\nX-Id: 2\r\nContent-Length: 10\r\n\r\n"
                   : rest ? "POST /k HTTP/1.1\r\nHost: x\r\nX-Id: 2\r\nContent-Length: 10\r\n\r\nCCCCC"
                          : "POST /k HTTP/1.1\r\nHost: x\r\nX-Id: 2\r\nContent-Length: 10\r\n\r\nCCCCCDDDDD";
    cli_write(c1, h1, strlen(h1));
    for (int i = 0; i < 100 && !kl_atomic_load_int(&g_k_suspended[1]); i++) kl_test_sleep_ms(5);
    cli_write(c2, h2, strlen(h2));
    for (int i = 0; i < 200 && !kl_atomic_load_int(&g_k_suspended[2]); i++) kl_test_sleep_ms(5);
    if (rest == 2) { kl_test_sleep_ms(30); cli_write(c2, "CCCCCDDDDD", 10); }
    else if (rest) { kl_test_sleep_ms(30); cli_write(c2, "DDDDD", 5); }
    int cl1 = 0, cl2 = 0;
    cli_read(c1, r1, cap, 1, 3000, &cl1);
    cli_read(c2, r2, cap, 1, 3000, &cl2);
    kl_test_closesock(c1);
    kl_test_closesock(c2);
    srv_join();
    kl_http_server_free(&srv);
    return 0;
}

UTEST(dispatch_carry, a_body_resumed_during_the_carry_pass_waits_for_the_next_pass) {
    for (int tls = 0; tls <= 1; tls++) {
        k_reset();
        static char r1[1024], r2[1024];
        ASSERT_EQ(0, k_run(tls, 0, 0, r1, r2, sizeof r1));
        EXPECT_TRUE(strstr(r1, "[AAAAABBBBB]") != NULL);
        EXPECT_TRUE(strstr(r2, "[CCCCCDDDDD]") != NULL);
        EXPECT_TRUE(g_k_resume2_iter >= 0);
        EXPECT_GT(g_k_first_data_iter[2], g_k_resume2_iter);   /* not in the pass that resumed it */
    }
}

UTEST(dispatch_carry, a_body_resumed_by_the_pass_with_input_at_the_socket_waits_and_keeps_its_order) {
    /* rest 1: kept bytes, then the rest at the socket; rest 2: nothing kept, the whole body at the
     * socket (only the read event's rule defers it). */
    for (int v = 0; v < 4; v++) {
        const int tls = v & 1, rest = 1 + (v >> 1);
        k_reset();
        static char r1[1024], r2[1024];
        ASSERT_EQ(0, k_run(tls, rest, 0, r1, r2, sizeof r1));
        EXPECT_TRUE(strstr(r1, "[AAAAABBBBB]") != NULL);
        EXPECT_TRUE(strstr(r2, "[CCCCCDDDDD]") != NULL);       /* kept bytes, then the rest, once */
        /* The rest is at the socket when the carry pass resumes the body, so the batch after that
         * pass's wait has a read event for it: still, nothing of the body is processed before the
         * next iteration. */
        EXPECT_GT(g_k_first_data_iter[2], g_k_resume2_iter);
    }
}

/* ═══ deferral: a paused, marked body resumed (kl_http_request_resume_body) during the carry pass ═══
 * The second request is resumed early into its body and pauses it at once: it is marked (its kept
 * bytes) but cannot be driven. The first request's on_complete, run by the carry pass from an earlier
 * slot, resumes that body. It is not carried in the same pass. */
UTEST(dispatch_carry, a_paused_body_resumed_by_a_carried_handler_waits_for_the_next_pass) {
    for (int tls = 0; tls <= 1; tls++) {
        k_reset();
        g_k_mode = 1;
        static char r1[1024], r2[1024];
        ASSERT_EQ(0, k_run(tls, 0, 0, r1, r2, sizeof r1));
        EXPECT_TRUE(strstr(r1, "[AAAAABBBBB]") != NULL);
        EXPECT_TRUE(strstr(r2, "[CCCCCDDDDD]") != NULL);
        EXPECT_TRUE(g_k_resume2_iter >= 0);
        EXPECT_GT(g_k_first_data_iter[2], g_k_resume2_iter);
    }
}

/* ═══ deferral, progress: a resume from a stream producer's writable edge ═════════════════════════
 * A streamed answer (connection X) is refused with no writable callback installed; once its output
 * has gone the callback is installed, and the loop fires it (on a completion loop in the pre-wait
 * block, before the wait; on a readiness loop from the writable report). The callback ends the
 * suspension of a request (connection B) that awaits its body, whose bytes are already at the socket.
 * B's body is processed in a later iteration than the resume, and promptly: the loop does not wait
 * for its poll timeout first (nothing else is due then; X ends 1.5 s later). Iterations are counted
 * by the server's own iteration number, which forces no wake-up. Variants: B's body read with its
 * head (kept bytes) or sent while it is suspended; the suspended-connection hang-up watch on (the
 * default) or off (no watch registration that could wake the loop). */
#define XE_CHUNK 4096u
static KlHttpResponse *g_xe_res;
static KlAsyncOp g_xe_op;
static KlAsyncToken g_xe_tok;
static size_t g_xe_sent;
static int g_xe_refused, g_xe_installed, g_xe_fired;
static uint64_t g_xe_edge_iter, g_xe_edge_ms, g_xe_data_iter, g_xe_data_ms;
static int xe_cur_ms_set;
static KlAsyncToken *g_xe_target = &g_k_tok[2];   /* the suspension the edge completes */
static void xe_end(void *ud) {
    (void)ud;
    kl_http_response_end_stream(g_xe_res);
    (void)kl_async_complete(&srv, g_xe_tok);
}
static void xe_edge(void *ud) {
    (void)ud;
    g_xe_fired++;
    g_xe_edge_iter = srv.carry_iter;
    g_xe_edge_ms = kl_monotonic_ms();
    logs("E<");
    (void)kl_async_complete(&srv, *g_xe_target);
    logs("E>");
    (void)kl_timer_add(kl_http_server_event_ctx(&srv), 1500, xe_end, NULL);
}
static void xe_install(void *ud) {
    (void)ud;
    g_xe_installed = 1;
    (void)kl_http_response_stream_on_writable(g_xe_res, xe_edge, NULL);
}
static void xe_poll(void *ud) {
    (void)ud;
    if (kl_http_response_stream_pending(g_xe_res) > 0) {
        (void)kl_timer_add(kl_http_server_event_ctx(&srv), 5, xe_poll, NULL);
        return;
    }
    (void)kl_timer_add(kl_http_server_event_ctx(&srv), 0, xe_install, NULL);
}
static void xe_pump(void *ud) {
    (void)ud;
    static unsigned char chunk[XE_CHUNK];
    memset(chunk, 'x', sizeof chunk);
    while (g_xe_sent < 64u * 1024u * 1024u) {
        KlHttpStreamStatus st = kl_http_response_stream_try_write(g_xe_res, chunk, sizeof chunk);
        if (st == KL_HTTP_STREAM_WOULD_BLOCK) {
            g_xe_refused++;
            (void)kl_timer_add(kl_http_server_event_ctx(&srv), 5, xe_poll, NULL);
            return;
        }
        if (st != KL_HTTP_STREAM_ACCEPTED) return;
        g_xe_sent += sizeof chunk;
    }
}
static void xe_handle(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    KlHttpConn *c = kl_http_request_conn(req);
    int sb = 4096;
    (void)setsockopt((int)c->stream.fd, SOL_SOCKET, SO_SNDBUF, (const char *)&sb, sizeof sb);
    g_xe_res = res;
    KlHttpResponseWriteFn w;
    void *wc;
    if (kl_http_response_begin_stream(res, 200, &w, &wc) < 0) return;
    memset(&g_xe_op, 0, sizeof g_xe_op);
    if (kl_async_suspend(&srv, c, &g_xe_op, &g_xe_tok) < 0) return;
    (void)kl_timer_add(kl_http_server_event_ctx(&srv), 0, xe_pump, NULL);
}
static int xe_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    if (!xe_cur_ms_set) {
        xe_cur_ms_set = 1;
        g_xe_data_iter = srv.carry_iter;
        g_xe_data_ms = kl_monotonic_ms();
        logs("D");
    }
    return k_on_data(self, d, n);
}
static KlHttpBodyReader *xe_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    KlHttpBodyReader *r = k_factory(alloc, req, ud);
    if (r) r->on_data = xe_on_data;
    return r;
}

UTEST(dispatch_carry, a_resume_from_a_writable_edge_is_processed_next_iteration_without_a_wait) {
    for (int v = 0; v < 8; v++) {
        const int tls = v & 1, kept = (v >> 1) & 1, hang_off = (v >> 2) & 1;
        k_reset();
        g_xe_sent = 0;
        g_xe_refused = g_xe_installed = g_xe_fired = 0;
        g_xe_edge_iter = g_xe_data_iter = 0;
        g_xe_edge_ms = g_xe_data_ms = 0;
        xe_cur_ms_set = 0;
        engine(0, 0, 0, 0);
        KlHttpServerConfig cfg = { .port = 0, .max_connections = 4, .read_timeout_ms = 8000,
                                   .stream_capacity = 16384,
                                   .suspended_hangup = hang_off ? KL_HTTP_SUSPEND_HANGUP_OFF
                                                                : KL_HTTP_SUSPEND_HANGUP_CANCEL,
                                   .tls = tls ? &tls_cfg : NULL };
        g_iter = 0;
        g_log_len = 0;
        g_log[0] = '\0';
        ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
        kl_http_server_route(&srv, "GET", "/x", xe_handle, NULL, NULL);
        kl_http_server_route_streaming_async(&srv, "POST", "/k", k_handle, NULL, xe_factory);
        int port = srv_run(0);
        ASSERT_TRUE(port > 0);
        /* B: the head alone; it suspends before its body, which then arrives and waits. */
        KlSocketHandle b = cli_connect(port);
        const char *hb = kept ? "POST /k HTTP/1.1\r\nHost: x\r\nX-Id: 2\r\nContent-Length: 5\r\n\r\nBBBBB"
                              : "POST /k HTTP/1.1\r\nHost: x\r\nX-Id: 2\r\nContent-Length: 5\r\n\r\n";
        cli_write(b, hb, strlen(hb));
        for (int i = 0; i < 200 && !kl_atomic_load_int(&g_k_suspended[2]); i++) kl_test_sleep_ms(5);
        if (!kept) cli_write(b, "BBBBB", 5);
        /* X: a small receive window, not read at first, so the producer is refused. */
        KlSocketHandle x = socket(AF_INET, SOCK_STREAM, 0);
        int rb = 8192;
        (void)setsockopt(x, SOL_SOCKET, SO_RCVBUF, (const char *)&rb, sizeof rb);
        struct sockaddr_in a;
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_port = htons((uint16_t)port);
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        ASSERT_EQ(0, connect(x, (struct sockaddr *)&a, sizeof a));
        const char *hx = "GET /x HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        cli_write(x, hx, strlen(hx));
        kl_test_sleep_ms(300);
        static char sink[65536];
        uint64_t t0 = kl_monotonic_ms();
        while (kl_monotonic_ms() - t0 < 5000) {            /* drain X until its end or close */
            if (kl_test_poll1(x, 0, 50) <= 0) { if (g_xe_fired && kl_monotonic_ms() - t0 > 2500) break; continue; }
            long n = kl_test_sockread(x, sink, sizeof sink);
            if (n <= 0) break;
        }
        static char rbuf[1024];
        int closed = 0;
        cli_read(b, rbuf, sizeof rbuf, 1, 3000, &closed);
        kl_test_closesock(x);
        kl_test_closesock(b);
        srv_join();
        kl_http_server_free(&srv);
        EXPECT_TRUE(g_xe_refused >= 1);
        EXPECT_EQ(g_xe_fired, 1);
        EXPECT_TRUE(strstr(rbuf, "[BBBBB]") != NULL);
        EXPECT_GT(g_xe_data_iter, g_xe_edge_iter);           /* not in the resume's iteration */
        EXPECT_LT(g_xe_data_ms - g_xe_edge_ms, (uint64_t)500); /* and not after a poll timeout */
        EXPECT_STREQ("E<,E>,D,", g_log);
    }
}

/* ═══ storage: a marked connection that times out, then its slot's next connection ═══════════════
 * One slot. The first request is resumed into its body and pauses it, keeping the bytes read with
 * its head: marked, not drivable. Its body deadline answers it 408 and the connection ends, and the
 * released slot holds no mark; the next connection takes the same slot and is served its one
 * request, once, and once it too is released the server ends with no mark. */
static int g_r_count;
static int g_r_stale;   /* the slot's next connection found state of the previous one */
static void r_handle(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    g_r_count++;
    const KlHttpConn *c = kl_http_request_conn(req);
    if (c->carry_due || c->carry_resume_iter != 0 || c->carry_read || c->body_kept || c->carry_fired)
        g_r_stale++;
    handle_echo_path(req, res, ud);
}

/* The marks are counted only while no connection is live: a live connection may hold a mark of its
 * own. On a completion loop a kept-alive TLS connection is marked when its response's send
 * completes (the engine may hold a pipelined request), and a stop that lands before the next carry
 * pass ends the run with that mark set. The server's state may be read only on its loop while it
 * runs (kl_http_server_stats), so a 10 ms timer reads it there and publishes the marks it holds
 * while no connection is active (-1 while one is), with a sequence number. */
static int g_p_on, g_p_seq, g_p_free_marks;
static void probe(void *ud) {
    (void)ud;
    kl_atomic_store_int(&g_p_free_marks, srv.pool.active_count == 0 ? srv.carry_due_count : -1);
    kl_atomic_store_int(&g_p_seq, kl_atomic_load_int(&g_p_seq) + 1);
    if (kl_atomic_load_int(&g_p_on)) (void)kl_timer_add(kl_http_server_event_ctx(&srv), 10, probe, NULL);
}

/* Before srv_run. */
static void probe_start(void) {
    kl_atomic_store_int(&g_p_on, 1);
    kl_atomic_store_int(&g_p_free_marks, -1);
    (void)kl_timer_add(kl_http_server_event_ctx(&srv), 10, probe, NULL);
}

/* The marks the server holds once no connection is active, as a probe taken after this call saw
 * them; -1 if no probe within 3 s saw the connections released. */
static int marks_once_released(void) {
    const int seq = kl_atomic_load_int(&g_p_seq);
    for (int i = 0; i < 300; i++) {
        kl_test_sleep_ms(10);
        if (kl_atomic_load_int(&g_p_seq) == seq) continue;
        const int m = kl_atomic_load_int(&g_p_free_marks);
        if (m >= 0) return m;
    }
    return -1;
}

UTEST(dispatch_carry, a_timed_out_marked_connection_leaves_its_slot_clean_for_the_next) {
    for (int tls = 0; tls <= 1; tls++) {
        k_reset();
        g_k_pause1_ms = 100000;                     /* never resumed */
        g_r_count = 0;
        g_r_stale = 0;
        engine(0, 0, 0, 0);
        ASSERT_EQ(0, srv_init(tls, 1, 8000, 300, 0));
        kl_http_server_route_streaming_async(&srv, "POST", "/k", k_handle, NULL, k_factory);
        kl_http_server_route(&srv, "GET", "/r/:i", r_handle, NULL, NULL);
        probe_start();
        int port = srv_run(0);
        ASSERT_TRUE(port > 0);
        KlSocketHandle c1 = cli_connect(port);
        const char *h1 = "POST /k HTTP/1.1\r\nHost: x\r\nX-Id: 1\r\nContent-Length: 10\r\n\r\nAAAAA";
        cli_write(c1, h1, strlen(h1));
        static char r1[1024], r2[1024];
        int cl = 0;
        cli_read(c1, r1, sizeof r1, 1, 3000, &cl);      /* resumed at 400 ms, 408 at its deadline */
        kl_test_closesock(c1);
        const int marks1 = marks_once_released();      /* the first's slot, released */
        KlSocketHandle c2 = cli_connect(port);          /* the same slot */
        cli_write(c2, "GET /r/x HTTP/1.1\r\nHost: x\r\n\r\n", 30);
        cli_read(c2, r2, sizeof r2, 1, 3000, &cl);
        kl_test_closesock(c2);                          /* kept alive until its client closes */
        const int marks2 = marks_once_released();
        kl_atomic_store_int(&g_p_on, 0);
        srv_join();
        const int marks = srv.carry_due_count;
        kl_http_server_free(&srv);
        EXPECT_TRUE(strstr(r1, "408") != NULL);
        EXPECT_TRUE(strstr(r2, "[/r/x]") != NULL);
        EXPECT_EQ(g_r_count, 1);
        EXPECT_EQ(marks1, 0);
        EXPECT_EQ(marks2, 0);
        EXPECT_EQ(marks, 0);
        /* Each terminal callback once (a deadline, a timeout or an early answer owes the reader only
         * its destroy: http_body_reader.h), and nothing of the previous connection on the slot. */
        EXPECT_EQ(g_k_err, 0);
        EXPECT_EQ(g_k_destroy, 1);
        EXPECT_EQ(g_k_cancel, 0);
        EXPECT_EQ(g_r_stale, 0);
    }
}

/* ═══ authority, equivalence: the same order when a thread pool's done_fn completes the suspension ═ */
static KlThreadPool *g_pool;
static void tp_work(void *ud) { (void)ud; kl_test_sleep_ms(10); }
static void tp_done(void *ud) { (void)ud; e_complete(NULL); }
static void e_handle_s_pool(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    logs("S");
    memset(&g_e_op, 0, sizeof g_e_op);
    g_e_op.on_resume = e_resume;
    if (kl_async_suspend(&srv, kl_http_request_conn(req), &g_e_op, &g_e_tok) == 0) {
        KlWorkItem it = { .work_fn = tp_work, .done_fn = tp_done, .cancel_fn = NULL, .user_data = NULL };
        (void)kl_thread_pool_submit(g_pool, &it);
    }
}

UTEST(dispatch_carry, execution_order_is_the_same_when_a_done_fn_completes) {
    engine(1, 0, 1, 0);
    ASSERT_EQ(0, srv_init(1, 4, 8000, 0, 0));
    KlThreadPoolConfig pc = { .num_workers = 1, .queue_capacity = 4, .alloc = NULL };
    g_pool = kl_thread_pool_create(kl_http_server_event_ctx(&srv), &pc);
    ASSERT_TRUE(g_pool != NULL);
    kl_http_server_route(&srv, "GET", "/s", e_handle_s_pool, NULL, NULL);
    kl_http_server_route(&srv, "GET", "/n", e_handle_n, NULL, NULL);
    int port = srv_run(0);
    ASSERT_TRUE(port > 0);
    KlSocketHandle fd = cli_connect(port);
    const char *two = "GET /s HTTP/1.1\r\nHost: x\r\n\r\nGET /n HTTP/1.1\r\nHost: x\r\n\r\n";
    cli_write(fd, two, strlen(two));
    static char buf[4096];
    int closed = 0;
    cli_read(fd, buf, sizeof buf, 2, 3000, &closed);
    kl_test_closesock(fd);
    srv_join();
    kl_thread_pool_free(g_pool);
    kl_http_server_free(&srv);
    EXPECT_EQ(count_of(buf, "HTTP/1.1 200"), 2);
    EXPECT_STREQ("S,C<,R,C>,N,", g_log);
}

/* ═══ storage: a body resumed during the pass is still owed its 408 ═══════════════════════════════
 * As above, but the second handler takes longer than the body deadline before it suspends (time
 * suspended is not charged; time before is). It is resumed into its body during the carry pass, so
 * it is still marked, with nothing posted, when that iteration's sweep finds its deadline passed: it
 * gets its 408, it is not dropped silently. */
UTEST(dispatch_carry, a_marked_body_past_its_deadline_is_answered_408) {
    for (int tls = 0; tls <= 1; tls++) {
        k_reset();
        g_k_sleep_ms = 300;
        static char r1[1024], r2[1024];
        ASSERT_EQ(0, k_run(tls, 0, 200, r1, r2, sizeof r1));
        EXPECT_TRUE(strstr(r1, "[AAAAABBBBB]") != NULL);
        EXPECT_TRUE(strstr(r2, "408") != NULL);
    }
}

/* A paused TLS body whose engine still holds records, never resumed: at its deadline the client
 * gets the 408 (the pause marks the held records on a completion loop; it is not released
 * silently as a body read no completion can end). */
static int g_q_pause;
static KlHttpRequest *g_q_req;
static int q_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    (void)self; (void)d; (void)n;
    if (!g_q_pause) { g_q_pause = 1; kl_http_request_pause_body(g_q_req); }
    return 0;
}
static KlHttpBodyReader *q_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    (void)ud;
    LogReader *r = kl_malloc(alloc, sizeof *r);
    if (!r) return NULL;
    memset(r, 0, sizeof *r);
    r->alloc = alloc;
    r->base.on_data = q_on_data;
    r->base.on_complete = e_noop;
    r->base.on_error = e_noop;
    r->base.destroy = e_destroy;
    g_q_req = (KlHttpRequest *)req;
    return &r->base;
}
static void q_handle(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    kl_http_response_json(res, 200, "[q]", 3);
}

UTEST(dispatch_carry, a_paused_body_holding_records_is_answered_408_at_its_deadline) {
    engine(0, 4, 0, 1);
    g_q_pause = 0;
    ASSERT_EQ(0, srv_init(1, 4, 8000, 300, 0));
    kl_http_server_route(&srv, "POST", "/q", q_handle, NULL, q_factory);
    int port = srv_run(0);
    ASSERT_TRUE(port > 0);
    KlSocketHandle fd = cli_connect(port);
    const char *head = "POST /q HTTP/1.1\r\nHost: x\r\nContent-Length: 40\r\n\r\n";
    cli_write(fd, head, strlen(head));
    kl_test_sleep_ms(30);
    cli_write(fd, "0123456789012345678901234567890123456789", 40);
    static char buf[1024];
    int closed = 0;
    cli_read(fd, buf, sizeof buf, 1, 3000, &closed);
    kl_test_closesock(fd);
    srv_join();
    kl_http_server_free(&srv);
    EXPECT_TRUE(strstr(buf, "408") != NULL);
}

/* ═══ no spin: a marked body that is paused keeps the loop blocking; it completes once resumed ════
 * on_data pauses the body at its first record while more records are held (in the engine on a
 * completion loop, at the socket on a readiness loop). For 400 ms nothing runs: no further on_data
 * (a paused body is never fed), and the loop does not spin (the process uses little CPU). Then a
 * timer resumes it and the body completes, whole and in order. */
static int g_j_data, g_j_data_paused;
static int g_j_resumed;
static KlHttpRequest *g_j_req;
static char g_j_buf[64];
static size_t g_j_len;
static void j_unpause(void *ud) { (void)ud; kl_atomic_store_int(&g_j_resumed, 1); kl_http_request_resume_body(g_j_req); }
static int j_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    (void)self;
    g_j_data++;
    if (g_j_data > 1 && !kl_atomic_load_int(&g_j_resumed)) g_j_data_paused++;
    if (g_j_len + n >= sizeof g_j_buf) return -1;
    memcpy(g_j_buf + g_j_len, d, n);
    g_j_len += n;
    if (g_j_data == 1) {
        kl_http_request_pause_body(g_j_req);
        (void)kl_timer_add(kl_http_server_event_ctx(&srv), 400, j_unpause, NULL);
    }
    return 0;
}
static KlHttpBodyReader *j_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    (void)ud;
    LogReader *r = kl_malloc(alloc, sizeof *r);
    if (!r) return NULL;
    memset(r, 0, sizeof *r);
    r->alloc = alloc;
    r->base.on_data = j_on_data;
    r->base.on_complete = e_noop;
    r->base.on_error = e_noop;
    r->base.destroy = e_destroy;
    g_j_req = (KlHttpRequest *)req;
    return &r->base;
}
static void j_handle(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    char out[80];
    int n = snprintf(out, sizeof out, "[%.*s]", (int)g_j_len, g_j_buf);
    answer(res, out, (size_t)n);
}
static double cpu_ms(void) {
#if !defined(_WIN32)
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    return (double)ru.ru_utime.tv_sec * 1000.0 + (double)ru.ru_utime.tv_usec / 1000.0 +
           (double)ru.ru_stime.tv_sec * 1000.0 + (double)ru.ru_stime.tv_usec / 1000.0;
#else
    return 0.0;   /* not measured on Windows */
#endif
}

UTEST(dispatch_carry, a_marked_paused_body_never_spins_the_loop_and_completes_on_resume) {
    engine(0, 4, 0, 0);
    g_j_data = g_j_data_paused = 0;
    g_j_len = 0;
    kl_atomic_store_int(&g_j_resumed, 0);
    ASSERT_EQ(0, srv_init(1, 4, 8000, 0, 0));
    kl_http_server_route(&srv, "POST", "/j", j_handle, NULL, j_factory);
    int port = srv_run(0);
    ASSERT_TRUE(port > 0);
    KlSocketHandle fd = cli_connect(port);
    const char *head = "POST /j HTTP/1.1\r\nHost: x\r\nContent-Length: 24\r\n\r\n";
    cli_write(fd, head, strlen(head));
    kl_test_sleep_ms(30);
    cli_write(fd, "abcdefghijklmnopqrstuvwx", 24);
    kl_test_sleep_ms(50);
    double c0 = cpu_ms();
    kl_test_sleep_ms(300);                        /* paused */
    double spent = cpu_ms() - c0;
    static char buf[1024];
    int closed = 0;
    cli_read(fd, buf, sizeof buf, 1, 3000, &closed);
    kl_test_closesock(fd);
    srv_join();
    kl_http_server_free(&srv);
    EXPECT_EQ(g_j_data_paused, 0);                /* never fed while paused */
    EXPECT_TRUE(strstr(buf, "[abcdefghijklmnopqrstuvwx]") != NULL);
    EXPECT_LT(spent, 150.0);                      /* a spinning loop takes ~300 ms of CPU here */
}

/* The same with body bytes kept across a suspension: the resume awaits the body and pauses it, so
 * the connection is marked (the kept bytes) but cannot be driven. For 300 ms nothing is fed and the
 * loop does not spin; once resumed, the kept bytes are fed and the request is answered. */
UTEST(dispatch_carry, a_marked_body_with_kept_bytes_that_is_paused_never_spins_the_loop) {
    double spent = 0;
    for (int tls = 0; tls <= 1; tls++) {
        k_reset();
        g_k_pause1_ms = 500;
        engine(0, 0, 0, 0);
        ASSERT_EQ(0, srv_init(tls, 4, 8000, 0, 0));
        kl_http_server_route_streaming_async(&srv, "POST", "/k", k_handle, NULL, k_factory);
        int port = srv_run(0);
        ASSERT_TRUE(port > 0);
        KlSocketHandle c1 = cli_connect(port);
        const char *h1 = "POST /k HTTP/1.1\r\nHost: x\r\nX-Id: 1\r\nContent-Length: 10\r\n\r\nAAAAABBBBB";
        cli_write(c1, h1, strlen(h1));
        for (int i = 0; i < 100 && !kl_atomic_load_int(&g_k_suspended[1]); i++) kl_test_sleep_ms(5);
        kl_test_sleep_ms(500);                    /* resumed at 400 ms, paused until 900 ms */
        double c0 = cpu_ms();
        kl_test_sleep_ms(300);
        spent = cpu_ms() - c0;
        static char r1[1024];
        int cl1 = 0;
        cli_read(c1, r1, sizeof r1, 1, 3000, &cl1);
        kl_test_closesock(c1);
        srv_join();
        kl_http_server_free(&srv);
        EXPECT_LT(spent, 150.0);                  /* a spinning loop takes ~300 ms of CPU here */
        EXPECT_TRUE(strstr(r1, "[AAAAABBBBB]") != NULL);
        EXPECT_EQ(g_k_first_data_iter[1] >= 0, 1);
    }
}

/* ═══ progress: a head and a body held over more records than one drive reads ════════════════════
 * One-byte records: the request head (and then a body) span far more records than one drive reads
 * (KL_TLS_DRAIN_MAX, 256). What a drive leaves at its cap is marked, not left for the timeout. */
static void cap_handle(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    size_t blen = 0;
    if (req->body_reader) {
        const KlHttpBufReader *br = (const KlHttpBufReader *)req->body_reader;
        blen = br->len;
    }
    char out[48];
    int n = snprintf(out, sizeof out, "[%zu]", blen);
    answer(res, out, (size_t)n);
}

UTEST(dispatch_carry, a_head_and_a_body_over_many_records_are_read_to_their_end) {
    engine(1, 1, 0, 0);
    ASSERT_EQ(0, srv_init(1, 4, 6000, 0, 0));
    kl_http_server_route(&srv, "POST", "/c", cap_handle, (void *)(size_t)4096, kl_http_body_reader_buffer);
    int port = srv_run(0);
    ASSERT_TRUE(port > 0);
    static char req[2048];
    static char pad[400];
    memset(pad, 'p', sizeof pad - 1);
    pad[sizeof pad - 1] = '\0';
    static char body[700];
    memset(body, 'b', sizeof body);
    int hl = snprintf(req, sizeof req, "POST /c HTTP/1.1\r\nHost: x\r\nX-Pad: %s\r\nContent-Length: %d\r\n\r\n",
                      pad, (int)sizeof body);
    memcpy(req + hl, body, sizeof body);
    KlSocketHandle fd = cli_connect(port);
    uint64_t t0 = kl_monotonic_ms();
    cli_write(fd, req, (size_t)hl + sizeof body);
    static char buf[1024];
    int closed = 0;
    cli_read(fd, buf, sizeof buf, 1, 4000, &closed);
    uint64_t took = kl_monotonic_ms() - t0;
    kl_test_closesock(fd);
    srv_join();
    kl_http_server_free(&srv);
    EXPECT_TRUE(strstr(buf, "[700]") != NULL);
    EXPECT_TRUE(took < 3000);                     /* long before the read timeout */
}

/* ═══ storage: graceful drain and stop with held requests ═════════════════════════════════════════
 * The first of five held requests arms a timer that starts a graceful drain. A response begun
 * before the drain still ends its connection; one begun during it says Connection: close. Either
 * way at most one further held request is answered, every answer after the first closes, nothing
 * else held is dispatched, the connection closes, and the drain ends with it, not at its deadline
 * (a marked connection is not left for the drain to wait on). */
static int g_d_count;
static void d_stop(void *ud) { (void)ud; kl_http_server_stop(&srv); }
static void d_handle(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    if (g_d_count++ == 0) {
        if (ud) (void)kl_timer_add(kl_http_server_event_ctx(&srv), 0, d_stop, NULL);
        else kl_http_server_stop(&srv);
    }
    handle_echo_path(req, res, ud);
}

UTEST(dispatch_carry, a_graceful_drain_with_held_requests_answers_at_most_one_more_and_closes) {
    engine(1, 0, 1, 1);
    g_d_count = 0;
    ASSERT_EQ(0, srv_init(1, 4, 8000, 0, 3000));
    kl_http_server_route(&srv, "GET", "/r/:i", d_handle, (void *)1, NULL);
    int port = srv_run(0);
    ASSERT_TRUE(port > 0);
    static char reqs[512];
    size_t rl = 0;
    for (int i = 0; i < 5; i++) rl += (size_t)snprintf(reqs + rl, sizeof reqs - rl, "GET /r/%d HTTP/1.1\r\nHost: x\r\n\r\n", i);
    KlSocketHandle fd = cli_connect(port);
    uint64_t t0 = kl_monotonic_ms();
    cli_write(fd, reqs, rl);
    static char buf[4096];
    int closed = 0;
    cli_read(fd, buf, sizeof buf, 0, 2500, &closed);
    kl_internal_plat_thread_join(&srv_tid);                /* the drain ends the run */
    uint64_t took = kl_monotonic_ms() - t0;
    kl_test_closesock(fd);
    const int count_after_run = srv.carry_due_count;
    kl_http_server_free(&srv);
    const int answered = count_of(buf, "HTTP/1.1 200");
    EXPECT_TRUE(g_d_count == 1 || g_d_count == 2);
    EXPECT_EQ(answered, g_d_count);
    EXPECT_TRUE(strstr(buf, "[/r/0]") != NULL);
    if (answered == 2) EXPECT_TRUE(strstr(strstr(buf, "[/r/0]"), "Connection: close") != NULL);
    EXPECT_TRUE(closed);
    EXPECT_TRUE(took < 2500);                     /* not held to the drain's deadline */
    EXPECT_EQ(count_after_run, 0);
}

/* An immediate stop from the first of five held requests: the run returns after that iteration; no
 * held request is dispatched after the stop, and the count is 0 once the server is freed. */
UTEST(dispatch_carry, a_stop_dispatches_nothing_more_and_cancels_a_suspended_request_once) {
    engine(1, 0, 1, 0);
    g_d_count = 0;
    k_reset();
    ASSERT_EQ(0, srv_init(1, 4, 8000, 0, 0));
    kl_http_server_route(&srv, "GET", "/r/:i", d_handle, NULL, NULL);   /* stops in the handler */
    kl_http_server_route_streaming_async(&srv, "POST", "/k", k_handle, NULL, k_factory);
    int port = srv_run(0);
    ASSERT_TRUE(port > 0);
    /* A second connection, suspended before its body (kept bytes) when the stop comes. */
    KlSocketHandle ks = cli_connect(port);
    const char *hk = "POST /k HTTP/1.1\r\nHost: x\r\nX-Id: 2\r\nContent-Length: 10\r\n\r\nAAAAA";
    cli_write(ks, hk, strlen(hk));
    for (int i = 0; i < 200 && !kl_atomic_load_int(&g_k_suspended[2]); i++) kl_test_sleep_ms(5);
    static char reqs[512];
    size_t rl = 0;
    for (int i = 0; i < 5; i++) rl += (size_t)snprintf(reqs + rl, sizeof reqs - rl, "GET /r/%d HTTP/1.1\r\nHost: x\r\n\r\n", i);
    KlSocketHandle fd = cli_connect(port);
    cli_write(fd, reqs, rl);
    kl_internal_plat_thread_join(&srv_tid);
    const int dispatched = g_d_count;
    kl_http_server_free(&srv);
    kl_test_closesock(fd);
    kl_test_closesock(ks);
    EXPECT_EQ(dispatched, 1);
    /* The suspended request: its op's on_cancel once, its reader's destroy once, no on_error. */
    EXPECT_EQ(g_k_cancel, 1);
    EXPECT_EQ(g_k_destroy, 1);
    EXPECT_EQ(g_k_err, 0);
}

/* ═══ storage: the marks, their count, close, cancel and slot reuse (white-box) ═══════════════════
 * Without a running loop: connections are acquired from the server's pool and marked directly. The
 * mark and the count stay in step; a release (direct, or through a cancelled suspension) clears the
 * mark; the slot's next connection starts unmarked and the pass never drives it; a connection that
 * is not drivable keeps its mark and is never driven, nor counted by the due check; the free returns
 * the count to 0. */
static int g_w_drives;
static KlHttpConn *g_w_last;
static void w_drive(KlHttpServer *s, KlHttpConn *c) { (void)s; g_w_drives++; g_w_last = c; }
static void w_resume(KlAsyncOp *op, void *ud) { (void)op; (void)ud; }

UTEST(dispatch_carry, marks_never_outlive_their_connection) {
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4 };
    KlHttpServer s;
    ASSERT_EQ(0, kl_http_server_init(&s, &cfg));
    /* Real (unconnected) sockets: the release closes them, a suspension watches its fd. */
    KlHttpConn *a = kl_internal_http_conn_acquire(&s.pool, socket(AF_INET, SOCK_STREAM, 0));
    KlHttpConn *b = kl_internal_http_conn_acquire(&s.pool, socket(AF_INET, SOCK_STREAM, 0));
    ASSERT_TRUE(a && b);
    kl_internal_http_conn_carry_mark(a);
    kl_internal_http_conn_carry_mark(a);
    EXPECT_EQ(s.carry_due_count, 1);              /* one mark per connection */
    kl_internal_http_conn_carry_mark(b);
    EXPECT_EQ(s.carry_due_count, 2);

    /* Close: the release clears the mark; the slot's next connection starts unmarked. */
    kl_internal_http_server_conn_release(&s, a);
    EXPECT_EQ(a->carry_due, 0);
    EXPECT_EQ(s.carry_due_count, 1);
    KlHttpConn *a2 = kl_internal_http_conn_acquire(&s.pool, socket(AF_INET, SOCK_STREAM, 0));
    EXPECT_TRUE(a2 == a);                         /* the same slot */
    EXPECT_EQ(a2->carry_due, 0);

    /* Not drivable (sending): kept, not driven, not due. */
    b->state = KL_HTTP_CONN_SENDING;
    g_w_drives = 0;
    kl_internal_http_server_carry(&s, w_drive);
    EXPECT_EQ(g_w_drives, 0);
    EXPECT_EQ(kl_internal_http_server_carry_due(&s), 0);
    EXPECT_EQ(b->carry_due, 1);
    /* Drivable: driven once, the mark cleared at the drive's start; the reused slot never. */
    b->state = KL_HTTP_CONN_READING;
    EXPECT_EQ(kl_internal_http_server_carry_due(&s), 1);
    kl_internal_http_server_carry(&s, w_drive);
    EXPECT_EQ(g_w_drives, 1);
    EXPECT_TRUE(g_w_last == b);
    EXPECT_EQ(s.carry_due_count, 0);
    EXPECT_EQ(kl_internal_http_server_carry_due(&s), 0);
    /* No mark: the pass does nothing at all. */
    kl_internal_http_server_carry(&s, w_drive);
    EXPECT_EQ(g_w_drives, 1);

    /* Cancel: a marked connection whose suspension is cancelled is released, and its mark goes. */
    KlAsyncOp op;
    memset(&op, 0, sizeof op);
    op.on_resume = w_resume;
    KlAsyncToken tok;
    b->state = KL_HTTP_CONN_PROCESSING;
    KlHttpFrame outer = kl_http_conn_frame_enter(b);   /* the handler's frame */
    ASSERT_EQ(0, kl_async_suspend(&s, b, &op, &tok));
    kl_http_conn_frame_leave(b, outer);
    kl_internal_http_conn_carry_mark(b);
    EXPECT_EQ(s.carry_due_count, 1);
    EXPECT_EQ(0, kl_async_cancel(&s, tok));
    EXPECT_EQ(b->carry_due, 0);
    EXPECT_EQ(s.carry_due_count, 0);

    /* A resume during the pass: its target is not eligible again in that pass. */
    kl_internal_http_conn_carry_mark(a2);
    s.carry_pass_running = 1;
    kl_internal_http_conn_carry_resumed(a2);
    s.carry_pass_running = 0;
    EXPECT_EQ(a2->carry_fired, 1);

    /* The free, with a connection still marked: the count returns to 0. */
    EXPECT_EQ(s.carry_due_count, 1);
    kl_http_server_free(&s);
    EXPECT_EQ(s.carry_due_count, 0);
}

/* ═══ authority, equivalence: the order when a pre-wait callback completes the suspension ═══════
 * As the timer and done_fn cases above, with the suspension completed by a stream producer's
 * writable edge (on a completion loop a pre-wait callback) and the next request held in the engine:
 * "N" follows "E>". */
static void e_handle_s_edge(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    logs("S");
    memset(&g_e_op, 0, sizeof g_e_op);
    g_e_op.on_resume = e_resume;
    if (kl_async_suspend(&srv, kl_http_request_conn(req), &g_e_op, &g_e_tok) == 0)
        kl_atomic_store_int(&g_k_suspended[2], 1);
}

UTEST(dispatch_carry, execution_order_is_the_same_when_a_writable_edge_completes) {
    for (int hang_off = 0; hang_off <= 1; hang_off++) {
        k_reset();
        g_xe_target = &g_e_tok;
        g_xe_sent = 0;
        g_xe_refused = g_xe_installed = g_xe_fired = 0;
        engine(1, 0, 1, 0);
        KlHttpServerConfig cfg = { .port = 0, .max_connections = 4, .read_timeout_ms = 8000,
                                   .stream_capacity = 16384,
                                   .suspended_hangup = hang_off ? KL_HTTP_SUSPEND_HANGUP_OFF
                                                                : KL_HTTP_SUSPEND_HANGUP_CANCEL,
                                   .tls = &tls_cfg };
        g_iter = 0;
        g_log_len = 0;
        g_log[0] = '\0';
        ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
        kl_http_server_route(&srv, "GET", "/x", xe_handle, NULL, NULL);
        kl_http_server_route(&srv, "GET", "/s", e_handle_s_edge, NULL, NULL);
        kl_http_server_route(&srv, "GET", "/n", e_handle_n, NULL, NULL);
        int port = srv_run(0);
        ASSERT_TRUE(port > 0);
        KlSocketHandle b = cli_connect(port);
        const char *two = "GET /s HTTP/1.1\r\nHost: x\r\n\r\nGET /n HTTP/1.1\r\nHost: x\r\n\r\n";
        cli_write(b, two, strlen(two));
        for (int i = 0; i < 200 && !kl_atomic_load_int(&g_k_suspended[2]); i++) kl_test_sleep_ms(5);
        KlSocketHandle x = socket(AF_INET, SOCK_STREAM, 0);
        int rb = 8192;
        (void)setsockopt(x, SOL_SOCKET, SO_RCVBUF, (const char *)&rb, sizeof rb);
        struct sockaddr_in a;
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_port = htons((uint16_t)port);
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        ASSERT_EQ(0, connect(x, (struct sockaddr *)&a, sizeof a));
        /* X is plain text to the engine double too: it reads the head the same way. */
        const char *hx = "GET /x HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        cli_write(x, hx, strlen(hx));
        kl_test_sleep_ms(300);
        static char sink[65536];
        uint64_t t0 = kl_monotonic_ms();
        while (kl_monotonic_ms() - t0 < 5000) {
            if (kl_test_poll1(x, 0, 50) <= 0) { if (g_xe_fired && kl_monotonic_ms() - t0 > 2500) break; continue; }
            long n = kl_test_sockread(x, sink, sizeof sink);
            if (n <= 0) break;
        }
        static char rbuf[2048];
        int closed = 0;
        cli_read(b, rbuf, sizeof rbuf, 2, 3000, &closed);
        kl_test_closesock(x);
        kl_test_closesock(b);
        srv_join();
        kl_http_server_free(&srv);
        g_xe_target = &g_k_tok[2];
        EXPECT_EQ(g_xe_fired, 1);
        EXPECT_EQ(count_of(rbuf, "HTTP/1.1 200"), 2);
        EXPECT_STREQ("S,E<,R,E>,N,", g_log);
    }
}

/* ═══ deferral: a suspension completed inside its own connection's frame ═════════════════════════
 * kl_async_complete defers further work of the connection whatever its caller, also inside a frame
 * of the connection itself. A streaming route's handler suspends and completes the suspension at
 * once, in its own frame, and the resume awaits the body, whose bytes came with the head: on_data
 * runs in a later iteration than the handler. Variants: plain, TLS with the body in the head's
 * record, TLS with the body in a record of its own (held by the engine). */
static KlAsyncOp g_pf_op;
static KlAsyncToken g_pf_tok;
static KlHttpRequest *g_pf_req;
static uint64_t g_pf_handler_iter, g_pf_data_iter;
static int g_pf_data_seen;
static void pf_resume(KlAsyncOp *op, void *ud) { (void)op; (void)ud; (void)kl_http_request_await_body(g_pf_req); }
static void pf_handle(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    g_pf_req = req;
    memset(&g_pf_op, 0, sizeof g_pf_op);
    g_pf_op.on_resume = pf_resume;
    if (kl_async_suspend(&srv, kl_http_request_conn(req), &g_pf_op, &g_pf_tok) != 0) return;
    g_pf_handler_iter = srv.carry_iter;
    (void)kl_async_complete(&srv, g_pf_tok);   /* in its own frame */
}
static int pf_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    if (!g_pf_data_seen) { g_pf_data_seen = 1; g_pf_data_iter = srv.carry_iter; }
    KReader *r = (KReader *)self;
    r->id = 1;
    return k_on_data(self, d, n);
}
static void pf_on_complete(KlHttpBodyReader *self) {
    (void)self;
    g_k_req[1] = g_pf_req;
    k_answer(1);
}
static KlHttpBodyReader *pf_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    KlHttpBodyReader *r = k_factory(alloc, req, ud);
    if (r) { r->on_data = pf_on_data; r->on_complete = pf_on_complete; }
    return r;
}

UTEST(dispatch_carry, a_suspension_completed_in_its_handler_frame_defers_the_body) {
    for (int v = 0; v < 3; v++) {
        k_reset();
        g_pf_data_seen = 0;
        g_pf_handler_iter = g_pf_data_iter = 0;
        if (v == 2) engine(1, 0, 1, 0); else engine(0, 0, 0, 0);
        ASSERT_EQ(0, srv_init(v > 0, 4, 8000, 0, 0));
        kl_http_server_route_streaming_async(&srv, "POST", "/k", pf_handle, NULL, pf_factory);
        int port = srv_run(0);
        ASSERT_TRUE(port > 0);
        KlSocketHandle c1 = cli_connect(port);
        const char *h1 = "POST /k HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\nAAAAA";
        cli_write(c1, h1, strlen(h1));
        static char r1[1024];
        int cl = 0;
        cli_read(c1, r1, sizeof r1, 1, 3000, &cl);
        kl_test_closesock(c1);
        srv_join();
        kl_http_server_free(&srv);
        EXPECT_TRUE(strstr(r1, "[AAAAA]") != NULL);
        EXPECT_TRUE(g_pf_handler_iter > 0);
        EXPECT_GT(g_pf_data_iter, g_pf_handler_iter);
    }
}

/* The same from inside on_data: the handler parks on its body; the first on_data suspends and
 * completes at once, and the resume awaits the rest of the body, which the server already has. That
 * rest, and the body's on_complete, run in a later iteration than the resume. Variants:
 *   - Content-Length, plain: the whole body comes in the head's read (one on_data; its on_complete,
 *     owed, waits);
 *   - Content-Length, TLS: the head and each five body bytes are records of their own, all held by
 *     the engine (the second on_data waits);
 *   - chunked, plain and TLS: two chunks and the terminator in the head's read (the decoder stops
 *     after the first chunk's on_data; the second chunk and on_complete wait).
 * `noop`: instead of suspending, the first on_data calls kl_http_request_resume_body on its body,
 * which is not paused: a no-op, which defers nothing (everything runs in the same iteration). */
static KlAsyncOp g_od_op;
static KlAsyncToken g_od_tok;
static KlHttpRequest *g_od_req;
static int g_od_calls, g_od_noop;
static uint64_t g_od_resume_iter, g_od_first_iter, g_od_next_iter, g_od_complete_iter;
static void od_resume(KlAsyncOp *op, void *ud) { (void)op; (void)ud; (void)kl_http_request_await_body(g_od_req); }
static void od_handle(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    g_od_req = req;
    (void)kl_http_request_await_body(req);   /* parks on the body */
}
static int od_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    KReader *r = (KReader *)self;
    r->id = 1;
    if (++g_od_calls == 1) {
        g_od_first_iter = srv.carry_iter;
        if (g_od_noop) {
            kl_http_request_resume_body(g_od_req);   /* not paused: a no-op */
        } else {
            memset(&g_od_op, 0, sizeof g_od_op);
            g_od_op.on_resume = od_resume;
            if (kl_async_suspend(&srv, kl_http_request_conn(g_od_req), &g_od_op, &g_od_tok) == 0) {
                g_od_resume_iter = srv.carry_iter;
                (void)kl_async_complete(&srv, g_od_tok);   /* in on_data's own frame */
            }
        }
    } else if (g_od_calls == 2) {
        g_od_next_iter = srv.carry_iter;
    }
    return k_on_data(self, d, n);
}
static void od_on_complete(KlHttpBodyReader *self) {
    (void)self;
    g_od_complete_iter = srv.carry_iter;
    g_k_req[1] = g_od_req;
    k_answer(1);
}
static KlHttpBodyReader *od_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    KlHttpBodyReader *r = k_factory(alloc, req, ud);
    if (r) { r->on_data = od_on_data; r->on_complete = od_on_complete; }
    return r;
}

/* One request on the od route: chunked, or Content-Length 10; TLS or plain. Fills r1. */
static int od_run(int tls, int chunked, int noop, char *r1, size_t cap) {
    k_reset();
    g_od_calls = 0;
    g_od_noop = noop;
    g_od_resume_iter = g_od_first_iter = g_od_next_iter = g_od_complete_iter = 0;
    if (tls && !chunked) engine(1, 5, 1, 0); else engine(0, 0, 0, 0);
    if (srv_init(tls, 4, 8000, 0, 0) != 0) return -1;
    kl_http_server_route_streaming_async(&srv, "POST", "/k", od_handle, NULL, od_factory);
    int port = srv_run(0);
    if (port <= 0) return -1;
    KlSocketHandle c1 = cli_connect(port);
    const char *h1 = chunked
        ? "POST /k HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nAAAAA\r\n5\r\nBBBBB\r\n0\r\n\r\n"
        : "POST /k HTTP/1.1\r\nHost: x\r\nContent-Length: 10\r\n\r\nAAAAABBBBB";
    cli_write(c1, h1, strlen(h1));
    int cl = 0;
    cli_read(c1, r1, cap, 1, 3000, &cl);
    kl_test_closesock(c1);
    srv_join();
    kl_http_server_free(&srv);
    return 0;
}

UTEST(dispatch_carry, a_suspension_completed_in_on_data_defers_the_rest_of_the_body) {
    for (int tls = 0; tls <= 1; tls++) {
        static char r1[1024];
        ASSERT_EQ(0, od_run(tls, 0, 0, r1, sizeof r1));
        EXPECT_TRUE(strstr(r1, "[AAAAABBBBB]") != NULL);
        EXPECT_TRUE(g_od_resume_iter > 0);
        EXPECT_GT(g_od_complete_iter, g_od_resume_iter);    /* on_complete: a later iteration */
        if (tls) {
            EXPECT_EQ(g_od_calls, 2);
            EXPECT_GT(g_od_next_iter, g_od_resume_iter);    /* the second record: a later iteration */
        } else {
            EXPECT_EQ(g_od_calls, 1);                       /* the whole body in one on_data */
        }
    }
}

UTEST(dispatch_carry, a_suspension_completed_in_on_data_stops_a_chunked_feed) {
    for (int tls = 0; tls <= 1; tls++) {
        static char r1[1024];
        ASSERT_EQ(0, od_run(tls, 1, 0, r1, sizeof r1));
        EXPECT_TRUE(strstr(r1, "[AAAAABBBBB]") != NULL);
        EXPECT_EQ(g_od_calls, 2);
        EXPECT_TRUE(g_od_resume_iter > 0);
        EXPECT_GT(g_od_next_iter, g_od_resume_iter);        /* the second chunk: a later iteration */
        EXPECT_GT(g_od_complete_iter, g_od_resume_iter);
    }
}

UTEST(dispatch_carry, a_no_op_body_resume_defers_nothing) {
    for (int tls = 0; tls <= 1; tls++) {
        for (int chunked = 0; chunked <= 1; chunked++) {
            static char r1[1024];
            ASSERT_EQ(0, od_run(tls, chunked, 1, r1, sizeof r1));
            EXPECT_TRUE(strstr(r1, "[AAAAABBBBB]") != NULL);
            EXPECT_TRUE(g_od_first_iter > 0);
            EXPECT_EQ(g_od_complete_iter, g_od_first_iter);   /* the same iteration */
            if (g_od_calls == 2) EXPECT_EQ(g_od_next_iter, g_od_first_iter);
        }
    }
}

/* The body in reads after the head's: the handler parks, and the first on_data (of the first later
 * read) suspends and completes in its own frame. The rest of the body (in that read, or a read after
 * it) and on_complete still come, in a later iteration; nothing waits for the read timeout. `split`:
 * the body arrives in two later reads instead of one. */
static int od2_run(int tls, int chunked, int split, char *r1, size_t cap) {
    k_reset();
    g_od_calls = 0;
    g_od_noop = 0;
    g_od_resume_iter = g_od_first_iter = g_od_next_iter = g_od_complete_iter = 0;
    engine(0, 0, 1, 0);
    if (srv_init(tls, 4, 3000, 0, 0) != 0) return -1;
    kl_http_server_route_streaming_async(&srv, "POST", "/k", od_handle, NULL, od_factory);
    int port = srv_run(0);
    if (port <= 0) return -1;
    KlSocketHandle c1 = cli_connect(port);
    const char *h = chunked ? "POST /k HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n"
                            : "POST /k HTTP/1.1\r\nHost: x\r\nContent-Length: 10\r\n\r\n";
    const char *b1 = chunked ? "5\r\nAAAAA\r\n" : "AAAAA";
    const char *b2 = chunked ? "5\r\nBBBBB\r\n0\r\n\r\n" : "BBBBB";
    cli_write(c1, h, strlen(h));
    kl_test_sleep_ms(100);
    if (split) {
        cli_write(c1, b1, strlen(b1));
        kl_test_sleep_ms(100);
        cli_write(c1, b2, strlen(b2));
    } else {
        static char b[64];
        int n = snprintf(b, sizeof b, "%s%s", b1, b2);
        cli_write(c1, b, (size_t)n);
    }
    int cl = 0;
    cli_read(c1, r1, cap, 1, 6000, &cl);
    kl_test_closesock(c1);
    srv_join();
    kl_http_server_free(&srv);
    return 0;
}

UTEST(dispatch_carry, a_suspension_completed_in_on_data_with_the_body_in_later_reads) {
    for (int v = 0; v < 8; v++) {
        const int tls = v & 1, chunked = (v >> 1) & 1, split = (v >> 2) & 1;
        static char r1[1024];
        uint64_t t0 = kl_monotonic_ms();
        ASSERT_EQ(0, od2_run(tls, chunked, split, r1, sizeof r1));
        EXPECT_TRUE(strstr(r1, "[AAAAABBBBB]") != NULL);
        EXPECT_TRUE(g_od_resume_iter > 0);
        EXPECT_GT(g_od_complete_iter, g_od_resume_iter);
        EXPECT_LT(kl_monotonic_ms() - t0, (uint64_t)2500);   /* not the read timeout */
    }
}

/* The same case, Content-Length and chunked, plain and TLS, the body in one later read. */
UTEST(dispatch_carry, own_frame_completion_body_in_a_later_read) {
    for (int tls = 0; tls <= 1; tls++)
        for (int chunked = 0; chunked <= 1; chunked++) {
            static char r1[1024];
            ASSERT_EQ(0, od2_run(tls, chunked, 0, r1, sizeof r1));
            EXPECT_TRUE(strstr(r1, "[AAAAABBBBB]") != NULL);
            EXPECT_GT(g_od_complete_iter, g_od_resume_iter);
        }
}

/* ═══ bound, deferral: a kept-alive answer resumed by the carry pass, its next request held ══════
 * The first connection's body is carried; its on_complete completes a suspension of the second
 * connection (a later slot), whose answer is kept alive with its next request held in the engine.
 * That next request is dispatched in a later iteration than the resume, on every loop. */
static KlAsyncOp g_m_op;
static uint64_t g_m_resume_iter, g_m_n_iter;
static int g_m_n_seen;
static void m_resume(KlAsyncOp *op, void *ud) { (void)ud; answer(kl_http_conn_response(op->conn), "[s]", 3); }
static void m_handle_s(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    memset(&g_m_op, 0, sizeof g_m_op);
    g_m_op.on_resume = m_resume;
    if (kl_async_suspend(&srv, kl_http_request_conn(req), &g_m_op, &g_k_tok[2]) == 0)
        kl_atomic_store_int(&g_k_suspended[2], 1);
}
static void m_handle_n(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    if (!g_m_n_seen) { g_m_n_seen = 1; g_m_n_iter = srv.carry_iter; }
    answer(res, "[n]", 3);
}
static void m_on_complete(KlHttpBodyReader *self) {
    if (kl_atomic_load_int(&g_k_suspended[2])) g_m_resume_iter = srv.carry_iter;
    k_on_complete(self);
}
static KlHttpBodyReader *m_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    KlHttpBodyReader *r = k_factory(alloc, req, ud);
    if (r) r->on_complete = m_on_complete;
    return r;
}

UTEST(dispatch_carry, a_keepalive_answer_resumed_in_the_pass_leaves_the_next_head_to_a_later_iteration) {
    k_reset();
    g_m_n_seen = 0;
    g_m_resume_iter = g_m_n_iter = 0;
    engine(1, 0, 1, 0);
    ASSERT_EQ(0, srv_init(1, 4, 8000, 0, 0));
    kl_http_server_route_streaming_async(&srv, "POST", "/k", k_handle, NULL, m_factory);
    kl_http_server_route(&srv, "GET", "/s", m_handle_s, NULL, NULL);
    kl_http_server_route(&srv, "GET", "/n", m_handle_n, NULL, NULL);
    int port = srv_run(0);
    ASSERT_TRUE(port > 0);
    KlSocketHandle c1 = cli_connect(port);
    kl_test_sleep_ms(30);
    KlSocketHandle c2 = cli_connect(port);
    const char *h1 = "POST /k HTTP/1.1\r\nHost: x\r\nX-Id: 1\r\nContent-Length: 10\r\n\r\nAAAAABBBBB";
    cli_write(c1, h1, strlen(h1));
    for (int i = 0; i < 100 && !kl_atomic_load_int(&g_k_suspended[1]); i++) kl_test_sleep_ms(5);
    const char *two = "GET /s HTTP/1.1\r\nHost: x\r\n\r\nGET /n HTTP/1.1\r\nHost: x\r\n\r\n";
    cli_write(c2, two, strlen(two));
    static char r1[1024], r2[2048];
    int cl = 0;
    cli_read(c1, r1, sizeof r1, 1, 3000, &cl);
    cli_read(c2, r2, sizeof r2, 2, 3000, &cl);
    kl_test_closesock(c1);
    kl_test_closesock(c2);
    srv_join();
    kl_http_server_free(&srv);
    EXPECT_TRUE(strstr(r2, "[s]") != NULL && strstr(r2, "[n]") != NULL);
    EXPECT_TRUE(g_m_resume_iter > 0);
    EXPECT_GT(g_m_n_iter, g_m_resume_iter);
}

/* ═══ storage: a marked connection reset by its client, then its slot's next connection ══════════
 * One slot. The request is resumed into its body and pauses it with bytes kept: marked, not
 * drivable (no read interest, so the reset is seen by the idle timeout). Its client resets the
 * connection; once it is released the next connection takes the same slot and is served once, with
 * no mark left. */
UTEST(dispatch_carry, a_marked_connection_reset_by_its_client_leaves_its_slot_clean) {
    for (int tls = 0; tls <= 1; tls++) {
        k_reset();
        g_k_pause1_ms = 100000;
        g_r_count = 0;
        g_r_stale = 0;
        engine(0, 0, 0, 0);
        ASSERT_EQ(0, srv_init(tls, 1, 1000, 0, 0));
        kl_http_server_route_streaming_async(&srv, "POST", "/k", k_handle, NULL, k_factory);
        kl_http_server_route(&srv, "GET", "/r/:i", r_handle, NULL, NULL);
        probe_start();
        int port = srv_run(0);
        ASSERT_TRUE(port > 0);
        KlSocketHandle c1 = cli_connect(port);
        const char *h1 = "POST /k HTTP/1.1\r\nHost: x\r\nX-Id: 1\r\nContent-Length: 10\r\n\r\nAAAAA";
        cli_write(c1, h1, strlen(h1));
        kl_test_sleep_ms(600);                          /* resumed at 400 ms, paused, marked */
        const int marked = srv.carry_due_count;         /* a word read; the loop is idle */
        struct linger lg = { 1, 0 };
        (void)setsockopt(c1, SOL_SOCKET, SO_LINGER, (const char *)&lg, sizeof lg);
        kl_test_closesock(c1);                          /* a reset */
        kl_test_sleep_ms(2000);                         /* past the idle timeout */
        static char r2[1024];
        int cl = 0;
        KlSocketHandle c2 = cli_connect(port);          /* the same slot */
        cli_write(c2, "GET /r/x HTTP/1.1\r\nHost: x\r\n\r\n", 30);
        cli_read(c2, r2, sizeof r2, 1, 3000, &cl);
        kl_test_closesock(c2);                          /* kept alive until its client closes */
        const int marks2 = marks_once_released();
        kl_atomic_store_int(&g_p_on, 0);
        srv_join();
        const int marks = srv.carry_due_count;
        kl_http_server_free(&srv);
        EXPECT_EQ(marks2, 0);
        EXPECT_EQ(marked, 1);
        EXPECT_TRUE(strstr(r2, "[/r/x]") != NULL);
        EXPECT_EQ(g_r_count, 1);
        EXPECT_EQ(marks, 0);
        /* Each terminal callback once (a deadline, a timeout or an early answer owes the reader only
         * its destroy: http_body_reader.h), and nothing of the previous connection on the slot. */
        EXPECT_TRUE(g_k_err <= 1);   /* one on_error if the loop saw the reset, none if the idle timeout ended it */
        EXPECT_EQ(g_k_destroy, 1);
        EXPECT_EQ(g_k_cancel, 0);
        EXPECT_EQ(g_r_stale, 0);
    }
}

/* ═══ storage: a reset reported in the iteration of a resume into a paused body ═══════════════════
 * The second request (bytes kept) is suspended with the hang-up watch off; its client resets the
 * connection. The carry pass resumes it (the first's on_complete) into its body, which it pauses at
 * once. A Linux readiness loop reports the reset in that iteration (as READ: a hang-up or error on a
 * registration with no interest); the report becomes a mark like any other of a connection resumed
 * in that iteration, the re-armed registration reports it again, and the next iteration acts on it
 * (the reader's one on_error), not a later resume or the idle timeout. A
 * loop that does not report a reset on a paused registration (kqueue disables the filter; a
 * completion loop has nothing posted) ends it by the idle timeout: there only the terminal callbacks
 * are checked. */
UTEST(dispatch_carry, a_reset_reported_in_the_iteration_of_a_resume_into_a_paused_body_is_seen) {
    k_reset();
    g_k_mode = 2;
    engine(0, 0, 0, 0);
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4, .read_timeout_ms = 6000,
                               .suspended_hangup = KL_HTTP_SUSPEND_HANGUP_OFF };
    g_iter = 0;
    g_log_len = 0;
    g_log[0] = '\0';
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route_streaming_async(&srv, "POST", "/k", k_handle, NULL, k_factory);
    int port = srv_run(1);
    ASSERT_TRUE(port > 0);
    KlSocketHandle c1 = cli_connect(port);
    kl_test_sleep_ms(30);
    KlSocketHandle c2 = cli_connect(port);
    const char *h1 = "POST /k HTTP/1.1\r\nHost: x\r\nX-Id: 1\r\nContent-Length: 10\r\n\r\nAAAAABBBBB";
    const char *h2 = "POST /k HTTP/1.1\r\nHost: x\r\nX-Id: 2\r\nContent-Length: 10\r\n\r\nCCCCC";
    cli_write(c1, h1, strlen(h1));
    for (int i = 0; i < 100 && !kl_atomic_load_int(&g_k_suspended[1]); i++) kl_test_sleep_ms(5);
    cli_write(c2, h2, strlen(h2));
    for (int i = 0; i < 200 && !kl_atomic_load_int(&g_k_suspended[2]); i++) kl_test_sleep_ms(5);
    struct linger lg = { 1, 0 };
    (void)setsockopt(c2, SOL_SOCKET, SO_LINGER, (const char *)&lg, sizeof lg);
    kl_test_closesock(c2);                          /* a reset, while suspended (no watch) */
    static char r1[1024];
    int cl = 0;
    cli_read(c1, r1, sizeof r1, 1, 3000, &cl);      /* the first is resumed at 400 ms */
    for (int i = 0; i < 400 && g_k_err == 0; i++) kl_test_sleep_ms(5);
    kl_test_closesock(c1);
    srv_join();
    const int completion = (kl_internal_event_caps(&srv.ev.loop) & KL_EVENT_CAP_COMPLETION) != 0;
    kl_http_server_free(&srv);
    EXPECT_TRUE(strstr(r1, "[AAAAABBBBB]") != NULL);
    EXPECT_TRUE(g_k_resume2_ms > 0);
    EXPECT_TRUE(g_k_err <= 1);
    EXPECT_EQ(g_k_destroy, 2);
#if defined(__linux__)
    if (!completion) {
        EXPECT_EQ(g_k_err, 1);                      /* the reset cut the body: one on_error */
        if (g_k_err == 1) EXPECT_LT(g_k_err_ms - g_k_resume2_ms, (uint64_t)1500);   /* not the idle timeout */
    }
#else
    (void)completion;
#endif
}

/* ═══ storage: a marked connection answered and drained, then its slot's next connection ═════════
 * One slot. The request is resumed into its body and pauses it with bytes kept: marked, not
 * drivable. Resumed later, the carry pass feeds the kept bytes and on_data answers with the rest of
 * the body unread, so the connection drains and ends; the next connection takes the same slot and is
 * served once, with no mark left. */
static int dr_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    int rc = k_on_data(self, d, n);
    k_answer(1);
    return rc;
}
static KlHttpBodyReader *dr_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    KlHttpBodyReader *r = k_factory(alloc, req, ud);
    if (r) r->on_data = dr_on_data;
    return r;
}
UTEST(dispatch_carry, a_marked_connection_answered_and_drained_leaves_its_slot_clean) {
    for (int tls = 0; tls <= 1; tls++) {
        k_reset();
        g_k_pause1_ms = 200;
        g_r_count = 0;
        g_r_stale = 0;
        engine(0, 0, 0, 0);
        ASSERT_EQ(0, srv_init(tls, 1, 8000, 0, 500));
        kl_http_server_route_streaming_async(&srv, "POST", "/k", k_handle, NULL, dr_factory);
        kl_http_server_route(&srv, "GET", "/r/:i", r_handle, NULL, NULL);
        probe_start();
        int port = srv_run(0);
        ASSERT_TRUE(port > 0);
        KlSocketHandle c1 = cli_connect(port);
        const char *h1 = "POST /k HTTP/1.1\r\nHost: x\r\nX-Id: 1\r\nContent-Length: 10\r\n\r\nAAAAA";
        cli_write(c1, h1, strlen(h1));
        static char r1[1024], r2[1024];
        int cl = 0;
        cli_read(c1, r1, sizeof r1, 1, 3000, &cl);      /* answered by on_data, body unread */
        kl_test_closesock(c1);
        kl_test_sleep_ms(200);
        KlSocketHandle c2 = cli_connect(port);          /* the same slot */
        cli_write(c2, "GET /r/x HTTP/1.1\r\nHost: x\r\n\r\n", 30);
        cli_read(c2, r2, sizeof r2, 1, 3000, &cl);
        kl_test_closesock(c2);                          /* kept alive until its client closes */
        const int marks2 = marks_once_released();
        kl_atomic_store_int(&g_p_on, 0);
        srv_join();
        const int marks = srv.carry_due_count;
        kl_http_server_free(&srv);
        EXPECT_EQ(marks2, 0);
        EXPECT_TRUE(strstr(r1, "[AAAAA]") != NULL);
        EXPECT_TRUE(strstr(r2, "[/r/x]") != NULL);
        EXPECT_EQ(g_r_count, 1);
        EXPECT_EQ(marks, 0);
        /* Each terminal callback once (a deadline, a timeout or an early answer owes the reader only
         * its destroy: http_body_reader.h), and nothing of the previous connection on the slot. */
        EXPECT_EQ(g_k_err, 0);
        EXPECT_EQ(g_k_destroy, 1);
        EXPECT_EQ(g_k_cancel, 0);
        EXPECT_EQ(g_r_stale, 0);
    }
}

/* ═══ deferral, order: a body resumed from another connection's frame on top of its own ═══════════
 * Connection B's handler suspends and keeps its token. Connection A sends a chunked body of three
 * data chunks in one write. A's first on_data pauses A's body and completes B's suspension, so B's
 * on_resume runs inside A's on_data. B's on_resume resumes A's body through the request pointer it
 * kept (directly, or from a thread it hands its execution context to with transfer_in). That call is
 * made from a frame of another connection, even though it runs on top of a frame of A: it is outside
 * A's own callbacks, so the rest of A's body is not fed when on_data returns but in a later loop
 * iteration (the carry pass), whole and in order. */
static KlHttpRequest *g_nr_a_req;
static KlAsyncOp g_nr_op;
static KlAsyncToken g_nr_tok;
static int g_nr_b_suspended, g_nr_handoff, g_nr_datas, g_nr_completes, g_nr_thread_failed;
static uint64_t g_nr_iter[8];
static char g_nr_body[64];
static size_t g_nr_len;
static void nr_resume_a(void *ud) {
    (void)ud;
    KlHttpServerExecOwner prev = kl_http_server_exec_transfer_in(&srv);
    kl_http_request_resume_body(g_nr_a_req);   /* the request pointer B kept */
    kl_http_server_exec_transfer_out(&srv, prev);
}
static void nr_b_resume(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    if (g_nr_handoff) {
        KlPlatThread t;               /* a hand-off: this frame blocks until the thread is done */
        if (kl_internal_plat_thread_create(&t, nr_resume_a, NULL) == 0)
            kl_internal_plat_thread_join(&t);
        else
            g_nr_thread_failed = 1;   /* the body is never resumed; the test reports this first */
    } else {
        kl_http_request_resume_body(g_nr_a_req);
    }
}
static void nr_b_handle(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    kl_http_response_status(res, 200);
    (void)kl_http_response_body_copy(res, "[b]", 3);
    memset(&g_nr_op, 0, sizeof g_nr_op);
    g_nr_op.on_resume = nr_b_resume;
    if (kl_async_suspend(&srv, kl_http_request_conn(req), &g_nr_op, &g_nr_tok) == 0)
        kl_atomic_store_int(&g_nr_b_suspended, 1);
}
static int nr_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    (void)self;
    if (g_nr_datas < 8) g_nr_iter[g_nr_datas] = srv.carry_iter;
    if (g_nr_len + n >= sizeof g_nr_body) return -1;
    memcpy(g_nr_body + g_nr_len, d, n);
    g_nr_len += n;
    if (g_nr_datas++ == 0) {
        kl_http_request_pause_body(g_nr_a_req);
        (void)kl_async_complete(&srv, g_nr_tok);   /* B's on_resume runs here, on top of A's frame */
    }
    return 0;
}
static void nr_on_complete(KlHttpBodyReader *self) {
    (void)self;
    g_nr_completes++;
    char out[80];
    int n = snprintf(out, sizeof out, "[%.*s]", (int)g_nr_len, g_nr_body);
    KlHttpResponse *res = kl_http_conn_response(kl_http_request_conn(g_nr_a_req));
    kl_http_response_status(res, 200);
    (void)kl_http_response_body_copy(res, out, (size_t)n);
    (void)kl_http_request_send_response(g_nr_a_req);
}
static void nr_noop(KlHttpBodyReader *self) { (void)self; }
static KlHttpBodyReader g_nr_reader = { .on_data = nr_on_data, .on_complete = nr_on_complete,
                                        .on_error = nr_noop, .destroy = nr_noop };
static KlHttpBodyReader *nr_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    (void)alloc; (void)ud;
    g_nr_a_req = (KlHttpRequest *)req;
    return &g_nr_reader;
}
static void nr_a_handle(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    (void)kl_http_request_await_body(req);
}

static void nr_run(int tls, int handoff, char *ra, char *rb, size_t cap) {
    g_nr_a_req = NULL;
    kl_atomic_store_int(&g_nr_b_suspended, 0);
    g_nr_handoff = handoff;
    g_nr_datas = g_nr_completes = g_nr_thread_failed = 0;
    g_nr_len = 0;
    memset(g_nr_iter, 0, sizeof g_nr_iter);
    engine(0, 0, 0, 0);
    ra[0] = rb[0] = '\0';
    if (srv_init(tls, 4, 8000, 0, 0) != 0) return;
    kl_http_server_route(&srv, "GET", "/b", nr_b_handle, NULL, NULL);
    kl_http_server_route_streaming_async(&srv, "POST", "/a", nr_a_handle, NULL, nr_factory);
    int port = srv_run(0);
    if (port <= 0) return;
    KlSocketHandle cb = cli_connect(port);
    const char *hb = "GET /b HTTP/1.1\r\nHost: x\r\n\r\n";
    cli_write(cb, hb, strlen(hb));
    for (int i = 0; i < 200 && !kl_atomic_load_int(&g_nr_b_suspended); i++) kl_test_sleep_ms(5);
    KlSocketHandle ca = cli_connect(port);
    const char *ha = "POST /a HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n"
                     "5\r\nAAAAA\r\n5\r\nBBBBB\r\n5\r\nCCCCC\r\n0\r\n\r\n";
    cli_write(ca, ha, strlen(ha));
    int cl = 0;
    cli_read(ca, ra, cap, 1, 3000, &cl);
    cli_read(cb, rb, cap, 1, 3000, &cl);
    kl_test_closesock(ca);
    kl_test_closesock(cb);
    srv_join();
    kl_http_server_free(&srv);
}

UTEST(dispatch_carry, a_body_resumed_from_another_connections_frame_on_top_of_its_own_waits) {
    static char ra[1024], rb[1024];
    for (int tls = 0; tls <= 1; tls++) {
        for (int handoff = 0; handoff <= 1; handoff++) {
            nr_run(tls, handoff, ra, rb, sizeof ra);
            printf(" tls=%d handoff=%d datas=%d iters=%llu,%llu\n", tls, handoff, g_nr_datas,
                   (unsigned long long)g_nr_iter[0], (unsigned long long)g_nr_iter[1]);
            ASSERT_EQ(g_nr_thread_failed, 0);                           /* the hand-off thread started */
            EXPECT_TRUE(strstr(rb, "[b]") != NULL);                     /* B's answer, sent after its resume */
            EXPECT_TRUE(strstr(ra, "[AAAAABBBBBCCCCC]") != NULL);       /* whole, in order */
            EXPECT_EQ(g_nr_completes, 1);
            ASSERT_GE(g_nr_datas, 2);
            EXPECT_GT(g_nr_iter[1], g_nr_iter[0]);                      /* the rest: a later iteration */
        }
    }
}

UTEST_MAIN();
