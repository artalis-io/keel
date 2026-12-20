/*
 * test_http_access_log.c: the access log's outcome, by ending path, on whichever loop the library was
 * built for (readiness: epoll / kqueue / poll / Windows select(); completion: pollcomp / io_uring /
 * IOCP).
 *
 * The contract (include/keel/http_server.h, KlHttpAccessLogFn; docs/contracts/streaming.md): every
 * HTTP/1.x response whose head was committed is logged exactly once, with its committed status and
 * KL_HTTP_ACCESS_COMPLETED (the transport accepted all of it) or KL_HTTP_ACCESS_FAILED (committed,
 * not completed). A response never committed, the server's raw rejections and upgrades are not
 * logged. body_bytes is the declared body size. Each case asserts the exact number of entries, and
 * for each entry its status, outcome and body_bytes; the callback reads the request (method, path, a
 * header) and checks its user data, so an ASan build proves those are valid when it runs, on the
 * send path, at release and from kl_http_server_free.
 */
#include "utest.h"
#include <keel/keel.h>
#include <keel/async.h>
#include <keel/clock.h>
#include <keel/timer.h>
#include <keel/http_compress.h>
#include <keel/websocket_server.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "net_compat.h"
#include "platform_thread.h"
#include "kl_atomic.h"
#include "atomic_flags.h"
#include "event_caps.h"

#if defined(_WIN32)
#include <io.h>
#include <fcntl.h>
#define AL_OPEN(p) _open((p), _O_RDONLY | _O_BINARY)
#else
#include <fcntl.h>
#include <unistd.h>
#define AL_OPEN(p) open((p), O_RDONLY | O_CLOEXEC)
#endif

/* ── The log: every entry the server writes, as the callback saw it ───────────────────────────── */
#define AL_MAX 32
typedef struct {
    int status, outcome;
    size_t bytes;
    char method[8], path[40], tag[24];
} AlEntry;
static AlEntry g_al[AL_MAX];
static int g_al_n, g_al_bad_ud;
static int g_al_ud;   /* the access log's user data: its address */

static void al_copy(char *dst, size_t cap, const char *src, size_t len) {
    size_t n = len < cap - 1 ? len : cap - 1;
    if (src && n) memcpy(dst, src, n);   /* reads the request's bytes: ASan checks they are live */
    dst[src ? n : 0] = '\0';
}

static void al_log(const KlHttpRequest *req, int status, KlHttpAccessOutcome outcome,
                   size_t bytes, double ms, void *ud) {
    (void)ms;
    if (ud != &g_al_ud) T_STORE(g_al_bad_ud, 1);
    int i = T_LOAD(g_al_n);
    if (i < AL_MAX) {
        AlEntry *e = &g_al[i];
        e->status = status;
        e->outcome = (int)outcome;
        e->bytes = bytes;
        al_copy(e->method, sizeof e->method, req->method, req->method_len);
        al_copy(e->path, sizeof e->path, req->path, req->path_len);
        const char *t = kl_http_request_header(req, "X-Tag");
        al_copy(e->tag, sizeof e->tag, t, t ? strlen(t) : 0);
    }
    T_INC(g_al_n);
}

static int al_count(void) { return T_LOAD(g_al_n); }
static int al_wait(int n, int ms) {
    for (int i = 0; i < ms / 10 && al_count() < n; i++) kl_test_sleep_ms(10);
    return al_count();
}

/* ── Bodies and a file ────────────────────────────────────────────────────────────────────────── */
#define AL_BODY "hello world"                       /* 11 bytes */
#define AL_FILE_BODY "FILE-BODY-0123456789"         /* 20 bytes */
#define AL_BIG (32u << 20)                          /* more than loopback buffers hold */
static char *g_big;
static char g_file[64], g_bigfile[64], g_shortfile[64];

/* A file of n bytes of 'f' (path into `name`). */
static int al_make_file(char *name, size_t cap, const char *tag, size_t n) {
    snprintf(name, cap, "keel_al_%s_%u.tmp", tag, (unsigned)rand());
    FILE *f = fopen(name, "wb");
    if (!f) return -1;
    static char chunk[65536];
    memset(chunk, 'f', sizeof chunk);
    int ok = 1;
    for (size_t off = 0; ok && off < n; off += sizeof chunk) {
        size_t k = n - off < sizeof chunk ? n - off : sizeof chunk;
        ok = fwrite(chunk, 1, k, f) == k;
    }
    return fclose(f) == 0 && ok ? 0 : -1;
}
static void al_remove(char *name) {
    if (name[0]) (void)remove(name);
    name[0] = '\0';
}

static int al_file(void) {
    if (g_file[0]) return 0;
    snprintf(g_file, sizeof g_file, "keel_al_file_%u.tmp", (unsigned)rand());
    FILE *f = fopen(g_file, "wb");
    if (!f) return -1;
    int ok = fwrite(AL_FILE_BODY, 1, sizeof AL_FILE_BODY - 1, f) == sizeof AL_FILE_BODY - 1;
    return fclose(f) == 0 && ok ? 0 : -1;
}

/* A codec that halves its input (the test of body_bytes under compression). */
static int al_half(KlCompress *c, const char *in, size_t n, char **out, size_t *ol, KlAllocator *a) {
    (void)c;
    size_t h = n / 2 ? n / 2 : 1;
    *out = kl_malloc(a, h);
    if (!*out) return -1;
    memcpy(*out, in, h);
    *ol = h;
    return 0;
}
static int al_feed(KlCompress *c, const char *d, size_t n, int fl,
                   int (*emit)(void *, const char *, size_t), void *ec) {
    (void)c; (void)fl;
    return n ? emit(ec, d, n) : 0;
}
static const char *al_enc(KlCompress *c) { (void)c; return "x-al"; }
static void al_destroy(KlCompress *c) { (void)c; }
static KlCompress g_codec = { al_half, al_feed, al_enc, NULL, al_destroy, NULL };
static KlCompress *al_factory(KlCompressCtx *ctx, KlAllocator *a) { (void)ctx; (void)a; return &g_codec; }
static KlCompressConfig g_ccfg = { NULL, al_factory, NULL };
static const char g_gz_body[100] = { 'z' };        /* 100 bytes in, 50 out */

/* ── Server ───────────────────────────────────────────────────────────────────────────────────── */
static KlHttpServer g_s;
static KlPlatThread g_t;
static int g_running, g_handled, g_sb_fail;

static KlAllocator g_alloc;   /* the outbound buffers' allocator: it outlives the handler */

static void srv_thread(void *arg) { kl_http_server_run((KlHttpServer *)arg); }

static int completion_loop(void) {
    return (kl_internal_event_caps(&kl_http_server_event_ctx(&g_s)->loop) & KL_EVENT_CAP_COMPLETION) != 0;
}

/* Handlers. */
static void h_buf(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    kl_http_response_body_borrow(res, AL_BODY, sizeof AL_BODY - 1);
    T_INC(g_handled);
}
static void h_big(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    kl_http_response_body_borrow(res, g_big, AL_BIG);
    T_INC(g_handled);
}
static void h_file(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    int fd = AL_OPEN(g_file);
    if (fd >= 0) kl_http_response_file(res, fd, sizeof AL_FILE_BODY - 1);
    T_INC(g_handled);
}
static void h_bigfile(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    int fd = AL_OPEN(g_bigfile);
    if (fd >= 0) kl_http_response_file(res, fd, AL_BIG);
    T_INC(g_handled);
}
#if !defined(_WIN32)
/* A file sized at 20 bytes that is cut to 5 before it is sent: it ends short. */
static void h_shortfile(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    int fd = AL_OPEN(g_shortfile);
    if (fd >= 0) {
        kl_http_response_file(res, fd, 20);
        if (truncate(g_shortfile, 5) != 0) T_INC(g_sb_fail);
    }
    T_INC(g_handled);
}
#endif
static void h_gz(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    (void)kl_http_response_body_compress(res, &g_ccfg, g_gz_body, sizeof g_gz_body);
    T_INC(g_handled);
}
static void h_stream(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    if (kl_http_response_begin_stream(res, 200, &w, &wc) == 0) {
        (void)w(wc, "abc", 3);
        (void)kl_http_response_end_stream(res);
    }
    T_INC(g_handled);
}
static void h_stream_fail(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    if (kl_http_response_begin_stream(res, 201, &w, &wc) == 0) {
        (void)w(wc, "abc", 3);
        (void)kl_http_response_stream_fail(res);
    }
    T_INC(g_handled);
}
static void h_stream_giveup(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    (void)kl_http_response_enable_drain(res, &g_alloc, 0);
    if (kl_http_response_begin_stream(res, 202, &w, &wc) == 0)
        (void)w(wc, "abc", 3);                        /* returns without the end */
    T_INC(g_handled);
}
/* A stream the driver is left to send: 32 MiB in the outbound buffer, ended. */
static void h_stream_big(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    (void)kl_http_response_enable_drain(res, &g_alloc, 0);   /* unbounded: the whole body is buffered */
    if (kl_http_response_begin_stream(res, 203, &w, &wc) == 0) {
        for (size_t off = 0; off < AL_BIG; off += 1u << 20)
            if (w(wc, g_big + off, 1u << 20) < 0) T_INC(g_sb_fail);
        if (kl_http_response_end_stream(res) < 0) T_INC(g_sb_fail);
    }
    T_INC(g_handled);
}

/* Async: a suspension and the timer that ends it, on the loop thread. */
static KlAsyncOp g_op;
static KlAsyncToken g_tok;
static int g_cancelled, g_resumed;
static void op_cancel(KlAsyncOp *op, void *ud) { (void)op; (void)ud; T_INC(g_cancelled); }
static void op_resume_fail(KlAsyncOp *op, void *ud) {
    (void)ud;
    T_INC(g_resumed);
    (void)kl_http_response_stream_fail(kl_http_conn_response(op->conn));
}
static void op_timer(void *ud) { (void)ud; (void)kl_async_complete(&g_s, g_tok); }

/* Suspended with nothing committed; the client hangs up (suspended_hangup CANCEL, the default). */
static void h_susp(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    memset(&g_op, 0, sizeof g_op);
    g_op.on_cancel = op_cancel;
    (void)kl_async_suspend(&g_s, kl_http_request_conn(req), &g_op, &g_tok);
    T_INC(g_handled);
}
/* A begun stream, suspended with a deadline and no on_deadline: the sweep cancels it. */
static void h_susp_stream(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    if (kl_http_response_begin_stream(res, 204, &w, &wc) == 0) (void)w(wc, "abc", 3);
    memset(&g_op, 0, sizeof g_op);
    g_op.on_cancel = op_cancel;
    g_op.deadline_ms = kl_monotonic_ms() + 100;
    (void)kl_async_suspend(&g_s, kl_http_request_conn(req), &g_op, &g_tok);
    T_INC(g_handled);
}
/* A begun stream, suspended; a timer resumes it and the resume fails the stream. */
static void h_susp_fail(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    if (kl_http_response_begin_stream(res, 205, &w, &wc) == 0) (void)w(wc, "abc", 3);
    memset(&g_op, 0, sizeof g_op);
    g_op.on_cancel = op_cancel;
    g_op.on_resume = op_resume_fail;
    if (kl_async_suspend(&g_s, kl_http_request_conn(req), &g_op, &g_tok) == 0)
        (void)kl_timer_add(kl_http_server_event_ctx(&g_s), 30, op_timer, NULL);
    T_INC(g_handled);
}

/* The handler sends its buffered response itself (readiness: all of it goes out here; a completion
 * loop refuses the direct send, so nothing is committed), then suspends; the client reads the answer
 * and hangs up, which cancels the suspension and ends the connection before the driver finished. */
static int g_direct_rc = -9;
static void h_sent_susp(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    kl_http_response_body_borrow(res, AL_BODY, sizeof AL_BODY - 1);
    g_direct_rc = kl_http_response_send(res);
    memset(&g_op, 0, sizeof g_op);
    g_op.on_cancel = op_cancel;
    (void)kl_async_suspend(&g_s, kl_http_request_conn(req), &g_op, &g_tok);
    T_INC(g_handled);
}

/* Pre-body middleware ahead of CORS (the response header limit's refusals). fill_64_mw fills the
 * response to KL_HTTP_RESPONSE_MAX_HEADERS, so CORS cannot add its fields and answers 500.
 * cc_begin_mw commits the response (a begun stream) and continues, so CORS can neither add its
 * fields nor answer 500 and fails the stream. Neither lets the handler run. */
static int fill_64_mw(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    for (int i = 0; i < KL_HTTP_RESPONSE_MAX_HEADERS; i++) {
        char name[32];
        snprintf(name, sizeof name, "X-Mw-%02d", i);
        (void)kl_http_response_header(res, name, "v");
    }
    return 0;
}
static KlHttpResponseWriteFn g_cc_w;
static void *g_cc_ctx;
static int cc_begin_mw(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    if (kl_http_response_begin_stream(res, 206, &g_cc_w, &g_cc_ctx) < 0) return 1;
    (void)g_cc_w(g_cc_ctx, "early;", 6);
    return 0;
}
static KlHttpCorsConfig g_cors;

static void routes(KlHttpServer *s) {
    kl_http_server_route(s, "GET", "/buf", h_buf, NULL, NULL);
    kl_http_server_route(s, "HEAD", "/buf", h_buf, NULL, NULL);
    kl_http_server_route(s, "POST", "/buf", h_buf, NULL, NULL);
    kl_http_server_route(s, "GET", "/big", h_big, NULL, NULL);
    kl_http_server_route(s, "GET", "/file", h_file, NULL, NULL);
    kl_http_server_route(s, "HEAD", "/file", h_file, NULL, NULL);
    kl_http_server_route(s, "GET", "/bigfile", h_bigfile, NULL, NULL);
#if !defined(_WIN32)
    kl_http_server_route(s, "GET", "/shortfile", h_shortfile, NULL, NULL);
#endif
    kl_http_server_route(s, "GET", "/gz", h_gz, NULL, NULL);
    kl_http_server_route(s, "HEAD", "/gz", h_gz, NULL, NULL);
    kl_http_server_route(s, "GET", "/stream", h_stream, NULL, NULL);
    kl_http_server_route(s, "GET", "/stream-fail", h_stream_fail, NULL, NULL);
    kl_http_server_route(s, "GET", "/stream-giveup", h_stream_giveup, NULL, NULL);
    kl_http_server_route(s, "GET", "/stream-big", h_stream_big, NULL, NULL);
    kl_http_server_route(s, "GET", "/susp", h_susp, NULL, NULL);
    kl_http_server_route(s, "GET", "/susp-stream", h_susp_stream, NULL, NULL);
    kl_http_server_route(s, "GET", "/susp-fail", h_susp_fail, NULL, NULL);
    kl_http_server_route(s, "GET", "/sent-susp", h_sent_susp, NULL, NULL);
    kl_http_cors_init(&g_cors);
    kl_http_server_route(s, "GET", "/cors-full", h_buf, NULL, NULL);
    kl_http_server_use(s, "*", "/cors-full", fill_64_mw, NULL);
    kl_http_server_use(s, "*", "/cors-full", kl_http_cors_middleware, &g_cors);
    kl_http_server_route(s, "GET", "/cors-commit", h_stream, NULL, NULL);
    kl_http_server_use(s, "*", "/cors-commit", cc_begin_mw, NULL);
    kl_http_server_use(s, "*", "/cors-commit", kl_http_cors_middleware, &g_cors);
}

static KlWsServerConfig g_ws;

/* Start a server with the given limits (0 = the default). */
static void al_stop(void);
static int al_start(int read_timeout_ms, int drain_timeout_ms, size_t max_body, size_t max_header) {
    al_stop();   /* a failed ASSERT of the previous case returned without stopping its server */
    memset(g_al, 0, sizeof g_al);
    T_STORE(g_al_n, 0);
    T_STORE(g_al_bad_ud, 0);
    T_STORE(g_handled, 0);
    T_STORE(g_cancelled, 0);
    T_STORE(g_resumed, 0);
    T_STORE(g_sb_fail, 0);
    g_alloc = kl_allocator_default();
    if (!g_big) {
        g_big = malloc(AL_BIG);
        if (!g_big) return -1;
        memset(g_big, 'b', AL_BIG);
    }
    if (al_file() < 0) return -1;
    KlHttpServerConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.port = 0;
    cfg.bind_addr = "127.0.0.1";
    cfg.max_connections = 8;
    cfg.access_log = al_log;
    cfg.access_log_data = &g_al_ud;
    cfg.read_timeout_ms = read_timeout_ms;
    cfg.drain_timeout_ms = drain_timeout_ms;
    cfg.max_body_size = max_body;
    cfg.max_header_size = max_header;
    if (kl_http_server_init(&g_s, &cfg) < 0) return -1;
    routes(&g_s);
    kl_ws_server_config_init(&g_ws);
    (void)kl_http_server_ws_upgrade(&g_s, "/ws", &g_ws);
    if (kl_internal_plat_thread_create(&g_t, srv_thread, &g_s) != 0) return -1;
    T_STORE(g_running, 1);
    for (int i = 0; i < 300 && kl_http_server_bound_port(&g_s) == 0; i++) kl_test_sleep_ms(10);
    return kl_http_server_bound_port(&g_s);
}
static void al_join(void) {
    if (!T_LOAD(g_running)) return;
    kl_http_server_stop(&g_s);
    kl_internal_plat_thread_join(&g_t);
}
static void al_free(void) {
    if (!T_LOAD(g_running)) return;
    kl_http_server_free(&g_s);
    T_STORE(g_running, 0);
    al_remove(g_file);                                 /* no response reads them any more */
    al_remove(g_bigfile);
    al_remove(g_shortfile);
}
static void al_stop(void) { al_join(); al_free(); }

/* ── Client ───────────────────────────────────────────────────────────────────────────────────── */
static KlSocketHandle cl_connect(int port, int small_rcvbuf) {
    KlSocketHandle fd = (KlSocketHandle)socket(AF_INET, SOCK_STREAM, 0);
    if (fd == KL_INVALID_SOCKET) return KL_INVALID_SOCKET;
    if (small_rcvbuf) {
        int sz = 4096;
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, (const char *)&sz, sizeof sz);
    }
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
static void cl_send(KlSocketHandle fd, const char *s) { (void)kl_test_sockwrite(fd, s, strlen(s)); }
/* Read until `ms` pass with nothing new, the server closes, or `cap` is full. */
static size_t cl_read(KlSocketHandle fd, char *out, size_t cap, int ms) {
    size_t len = 0;
    out[0] = '\0';
    uint64_t last = kl_monotonic_ms();
    while (len + 1 < cap && kl_monotonic_ms() - last < (uint64_t)ms) {
        if (kl_test_poll1(fd, 0, 20) <= 0) continue;
        long n = kl_test_sockread(fd, out + len, cap - 1 - len);
        if (n <= 0) break;
        len += (size_t)n;
        out[len] = '\0';
        last = kl_monotonic_ms();
    }
    return len;
}
static void cl_reset(KlSocketHandle fd) {   /* close with a reset (SO_LINGER 0) */
    struct linger lg;
    lg.l_onoff = 1;
    lg.l_linger = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_LINGER, (const char *)&lg, sizeof lg);
    kl_test_closesock(fd);
}
static void wait_handled(int n) {
    for (int i = 0; i < 300 && T_LOAD(g_handled) < n; i++) kl_test_sleep_ms(10);
}
/* One request on its own connection; the client reads the whole answer and closes. */
static size_t one(int port, const char *rq, char *out, size_t cap) {
    KlSocketHandle fd = cl_connect(port, 0);
    if (fd == KL_INVALID_SOCKET) return 0;
    cl_send(fd, rq);
    size_t n = cl_read(fd, out, cap, 300);
    kl_test_closesock(fd);
    return n;
}

static void al_print(const char *what) {
    int n = al_count();
    printf("  %s (%s loop): %d entr%s", what, completion_loop() ? "completion" : "readiness", n,
           n == 1 ? "y" : "ies");
    for (int i = 0; i < n && i < AL_MAX; i++)
        printf("%s %s %s %d %s %zu tag=%s", i ? ";" : ":", g_al[i].method, g_al[i].path,
               g_al[i].status, g_al[i].outcome == KL_HTTP_ACCESS_COMPLETED ? "COMPLETED"
               : g_al[i].outcome == KL_HTTP_ACCESS_FAILED ? "FAILED" : "?", g_al[i].bytes,
               g_al[i].tag);
    printf("\n");
}

#define EXPECT_ENTRY(i, st, oc, nbytes) do {                                                    \
        EXPECT_EQ((st), g_al[(i)].status);                                                       \
        EXPECT_EQ((int)(oc), g_al[(i)].outcome);                                                 \
        EXPECT_EQ((size_t)(nbytes), g_al[(i)].bytes);                                            \
    } while (0)

static char g_wire[1 << 16];

/* A response that stays in flight while the client does not read, run as a buffered body ("/big")
 * and as a file ("/bigfile"), so the release's view of each (conn_committed_unsent: a buffered send
 * short of its wire length, a file short of its size) is exercised. Winsock's send accepts a whole
 * 32 MiB buffered body at once (the transport accepted it all: COMPLETED, correctly), so on Windows
 * the buffered variants are skipped and the file, which goes out chunk by chunk under the socket's
 * flow control, carries the cases. */
static int al_inflight_prepare(const char *path) {
    if (strcmp(path, "/bigfile") == 0) return al_make_file(g_bigfile, sizeof g_bigfile, "big", AL_BIG);
    return 0;
}
#if defined(_WIN32)
#define AL_SKIP_BUFFERED_INFLIGHT() UTEST_SKIP("Winsock accepts the whole buffered body at once")
#else
#define AL_SKIP_BUFFERED_INFLIGHT() do { } while (0)
#endif
static void al_rq(char *rq, size_t cap, const char *path, const char *tag) {
    snprintf(rq, cap, "GET %s HTTP/1.1\r\nHost: x\r\nX-Tag: %s\r\n\r\n", path, tag);
}

/* ── Completed responses ──────────────────────────────────────────────────────────────────────── */

UTEST(access_log, buffered_route_miss_and_head_complete_once_each) {
    int port = al_start(0, 0, 0, 0);
    ASSERT_GT(port, 0);
    one(port, "GET /buf HTTP/1.1\r\nHost: x\r\nX-Tag: t-buf\r\n\r\n", g_wire, sizeof g_wire);
    ASSERT_EQ(1, al_wait(1, 2000));
    one(port, "GET /nowhere HTTP/1.1\r\nHost: x\r\n\r\n", g_wire, sizeof g_wire);
    ASSERT_EQ(2, al_wait(2, 2000));
    one(port, "HEAD /buf HTTP/1.1\r\nHost: x\r\n\r\n", g_wire, sizeof g_wire);
    ASSERT_EQ(3, al_wait(3, 2000));
    al_stop();
    al_print("buffered, route miss, HEAD");
    ASSERT_EQ(3, al_count());
    EXPECT_ENTRY(0, 200, KL_HTTP_ACCESS_COMPLETED, sizeof AL_BODY - 1);
    EXPECT_STREQ("GET", g_al[0].method);
    EXPECT_STREQ("/buf", g_al[0].path);
    EXPECT_STREQ("t-buf", g_al[0].tag);
    EXPECT_EQ(404, g_al[1].status);
    EXPECT_EQ((int)KL_HTTP_ACCESS_COMPLETED, g_al[1].outcome);
    EXPECT_STREQ("/nowhere", g_al[1].path);
    /* HEAD: the size the body would have had, though none was sent (3.x meaning kept). */
    EXPECT_ENTRY(2, 200, KL_HTTP_ACCESS_COMPLETED, sizeof AL_BODY - 1);
    EXPECT_STREQ("HEAD", g_al[2].method);
    EXPECT_EQ(0, T_LOAD(g_al_bad_ud));
}

UTEST(access_log, file_and_compressed_bodies_report_their_declared_size) {
    int port = al_start(0, 0, 0, 0);
    ASSERT_GT(port, 0);
    size_t n = one(port, "GET /file HTTP/1.1\r\nHost: x\r\n\r\n", g_wire, sizeof g_wire);
    EXPECT_TRUE(n > 0 && strstr(g_wire, AL_FILE_BODY) != NULL);
    ASSERT_EQ(1, al_wait(1, 2000));
    one(port, "HEAD /file HTTP/1.1\r\nHost: x\r\n\r\n", g_wire, sizeof g_wire);
    ASSERT_EQ(2, al_wait(2, 2000));
    one(port, "GET /gz HTTP/1.1\r\nHost: x\r\n\r\n", g_wire, sizeof g_wire);
    EXPECT_TRUE(strstr(g_wire, "Content-Length: 50\r\n") != NULL);
    ASSERT_EQ(3, al_wait(3, 2000));
    one(port, "HEAD /gz HTTP/1.1\r\nHost: x\r\n\r\n", g_wire, sizeof g_wire);
    ASSERT_EQ(4, al_wait(4, 2000));
    al_stop();
    al_print("file, HEAD file, compressed, HEAD compressed");
    ASSERT_EQ(4, al_count());
    EXPECT_ENTRY(0, 200, KL_HTTP_ACCESS_COMPLETED, sizeof AL_FILE_BODY - 1);
    EXPECT_ENTRY(1, 200, KL_HTTP_ACCESS_COMPLETED, sizeof AL_FILE_BODY - 1);
    EXPECT_ENTRY(2, 200, KL_HTTP_ACCESS_COMPLETED, 50);   /* the encoded length, its Content-Length */
    EXPECT_ENTRY(3, 200, KL_HTTP_ACCESS_COMPLETED, 50);
}

UTEST(access_log, an_ended_stream_completes_with_no_declared_size) {
    int port = al_start(0, 0, 0, 0);
    ASSERT_GT(port, 0);
    one(port, "GET /stream HTTP/1.1\r\nHost: x\r\n\r\n", g_wire, sizeof g_wire);
    ASSERT_EQ(1, al_wait(1, 2000));
    al_stop();
    al_print("ended stream");
    ASSERT_EQ(1, al_count());
    EXPECT_ENTRY(0, 200, KL_HTTP_ACCESS_COMPLETED, 0);
}

UTEST(access_log, keep_alive_logs_each_response_once) {
    int port = al_start(0, 0, 0, 0);
    ASSERT_GT(port, 0);
    KlSocketHandle fd = cl_connect(port, 0);
    ASSERT_TRUE(fd != KL_INVALID_SOCKET);
    for (int i = 0; i < 3; i++) {
        cl_send(fd, i == 1 ? "GET /stream HTTP/1.1\r\nHost: x\r\n\r\n"
                           : "GET /buf HTTP/1.1\r\nHost: x\r\n\r\n");
        cl_read(fd, g_wire, sizeof g_wire, 200);
        EXPECT_EQ(i + 1, al_wait(i + 1, 2000));
    }
    kl_test_closesock(fd);
    kl_test_sleep_ms(100);
    al_stop();
    al_print("keep-alive, three requests");
    ASSERT_EQ(3, al_count());
    EXPECT_ENTRY(0, 200, KL_HTTP_ACCESS_COMPLETED, sizeof AL_BODY - 1);
    EXPECT_ENTRY(1, 200, KL_HTTP_ACCESS_COMPLETED, 0);
    EXPECT_ENTRY(2, 200, KL_HTTP_ACCESS_COMPLETED, sizeof AL_BODY - 1);
}

/* Keel does not pipeline: the first response is the connection's last and the second request is
 * never answered, so there is exactly one entry. */
UTEST(access_log, a_pipelined_pair_logs_the_one_response_once) {
    int port = al_start(0, 0, 0, 0);
    ASSERT_GT(port, 0);
    one(port, "GET /buf HTTP/1.1\r\nHost: x\r\nX-Tag: first\r\n\r\n"
              "GET /buf HTTP/1.1\r\nHost: x\r\nX-Tag: second\r\n\r\n", g_wire, sizeof g_wire);
    al_wait(1, 2000);
    kl_test_sleep_ms(100);
    al_stop();
    al_print("pipelined pair");
    ASSERT_EQ(1, al_count());
    EXPECT_ENTRY(0, 200, KL_HTTP_ACCESS_COMPLETED, sizeof AL_BODY - 1);
    EXPECT_STREQ("first", g_al[0].tag);
}

/* ── Failed responses ─────────────────────────────────────────────────────────────────────────── */

UTEST(access_log, failed_and_given_up_streams_are_failed) {
    int port = al_start(0, 0, 0, 0);
    ASSERT_GT(port, 0);
    one(port, "GET /stream-fail HTTP/1.1\r\nHost: x\r\n\r\n", g_wire, sizeof g_wire);
    ASSERT_EQ(1, al_wait(1, 2000));
    one(port, "GET /stream-giveup HTTP/1.1\r\nHost: x\r\n\r\n", g_wire, sizeof g_wire);
    ASSERT_EQ(2, al_wait(2, 2000));
    kl_test_sleep_ms(50);
    al_stop();
    al_print("failed stream, given-up stream");
    ASSERT_EQ(2, al_count());
    EXPECT_ENTRY(0, 201, KL_HTTP_ACCESS_FAILED, 0);
    EXPECT_ENTRY(1, 202, KL_HTTP_ACCESS_FAILED, 0);   /* 3.x: logged as sent */
}

/* The client reads part of a large buffered body, then resets: the send fails. body_bytes stays the
 * declared size, not what went out. */
UTEST(access_log, a_client_reset_during_a_buffered_send_is_failed_once) {
    int port = al_start(0, 0, 0, 0);
    ASSERT_GT(port, 0);
    KlSocketHandle fd = cl_connect(port, 1);
    ASSERT_TRUE(fd != KL_INVALID_SOCKET);
    cl_send(fd, "GET /big HTTP/1.1\r\nHost: x\r\nX-Tag: big\r\n\r\n");
    wait_handled(1);
    char part[4096];
    (void)cl_read(fd, part, sizeof part, 200);         /* the head and some of the body */
    cl_reset(fd);
    al_wait(1, 3000);
    kl_test_sleep_ms(100);
    al_stop();
    al_print("reset during a buffered send");
    ASSERT_EQ(1, al_count());
#if defined(_WIN32)
    /* Winsock may accept the whole body before the reset: then it completed (once). */
    if (g_al[0].outcome == KL_HTTP_ACCESS_COMPLETED) {
        printf("  (the transport accepted the whole body before the reset)\n");
        EXPECT_ENTRY(0, 200, KL_HTTP_ACCESS_COMPLETED, AL_BIG);
        return;
    }
#endif
    EXPECT_ENTRY(0, 200, KL_HTTP_ACCESS_FAILED, AL_BIG);
    EXPECT_STREQ("big", g_al[0].tag);
}

/* A large file response the client resets part way: FAILED, its declared size. */
UTEST(access_log, a_client_reset_during_a_file_send_is_failed_once) {
    int port = al_start(0, 0, 0, 0);
    ASSERT_GT(port, 0);
    ASSERT_EQ(0, al_make_file(g_bigfile, sizeof g_bigfile, "big", AL_BIG));
    KlSocketHandle fd = cl_connect(port, 1);
    ASSERT_TRUE(fd != KL_INVALID_SOCKET);
    cl_send(fd, "GET /bigfile HTTP/1.1\r\nHost: x\r\n\r\n");
    wait_handled(1);
    char part[4096];
    (void)cl_read(fd, part, sizeof part, 200);
    cl_reset(fd);
    al_wait(1, 3000);
    kl_test_sleep_ms(100);
    al_stop();
    al_print("reset during a file send");
    ASSERT_EQ(1, al_count());
    EXPECT_ENTRY(0, 200, KL_HTTP_ACCESS_FAILED, AL_BIG);
}

/* A file that ends short of the size it was sent with: FAILED (the declared size is reported). */
UTEST(access_log, a_file_that_ends_short_is_failed_once) {
#if defined(_WIN32)
    UTEST_SKIP("truncating an open file is not portable to Windows");
#else
    int port = al_start(0, 0, 0, 0);
    ASSERT_GT(port, 0);
    ASSERT_EQ(0, al_make_file(g_shortfile, sizeof g_shortfile, "short", 20));
    one(port, "GET /shortfile HTTP/1.1\r\nHost: x\r\n\r\n", g_wire, sizeof g_wire);
    al_wait(1, 3000);
    kl_test_sleep_ms(50);
    al_stop();
    al_print("file ending short");
    EXPECT_EQ(0, T_LOAD(g_sb_fail));
    ASSERT_EQ(1, al_count());
    EXPECT_ENTRY(0, 200, KL_HTTP_ACCESS_FAILED, 20);
#endif
}

/* The same through the outbound buffer: the stream ended in the handler, the driver sends it, the
 * client resets (3.x: not logged). */
UTEST(access_log, a_stream_that_fails_under_the_driver_is_failed_once) {
    int port = al_start(0, 0, 0, 0);
    ASSERT_GT(port, 0);
    KlSocketHandle fd = cl_connect(port, 1);
    ASSERT_TRUE(fd != KL_INVALID_SOCKET);
    cl_send(fd, "GET /stream-big HTTP/1.1\r\nHost: x\r\n\r\n");
    wait_handled(1);
    char part[4096];
    (void)cl_read(fd, part, sizeof part, 200);
    cl_reset(fd);
    al_wait(1, 3000);
    kl_test_sleep_ms(100);
    al_stop();
    al_print("reset during the driver's stream send");
    EXPECT_EQ(0, T_LOAD(g_sb_fail));                   /* the handler wrote and ended it whole */
    ASSERT_EQ(1, al_count());
    EXPECT_ENTRY(0, 203, KL_HTTP_ACCESS_FAILED, 0);
}

/* A client that stops reading: the idle timeout ends the send. */
static void idle_case(int *utest_result, const char *path) {
    int port = al_start(300, 0, 0, 0);
    ASSERT_GT(port, 0);
    ASSERT_EQ(0, al_inflight_prepare(path));
    KlSocketHandle fd = cl_connect(port, 1);
    ASSERT_TRUE(fd != KL_INVALID_SOCKET);
    char rq[128];
    al_rq(rq, sizeof rq, path, "idle");
    cl_send(fd, rq);
    wait_handled(1);
    al_wait(1, 4000);
    kl_test_sleep_ms(100);
    kl_test_closesock(fd);
    al_stop();
    al_print(path[4] ? "idle timeout during a file send" : "idle timeout during a buffered send");
    ASSERT_EQ(1, al_count());
    EXPECT_ENTRY(0, 200, KL_HTTP_ACCESS_FAILED, AL_BIG);
}
UTEST(access_log, an_idle_timeout_during_a_buffered_send_is_failed_once) {
    AL_SKIP_BUFFERED_INFLIGHT();
    idle_case(utest_result, "/big");
}
UTEST(access_log, an_idle_timeout_during_a_file_send_is_failed_once) {
    idle_case(utest_result, "/bigfile");
}

/* A begun stream suspended past its deadline: the sweep cancels the op (on_cancel) and the
 * connection ends under the committed response. */
UTEST(access_log, a_cancelled_suspension_of_a_committed_stream_is_failed_once) {
    int port = al_start(0, 0, 0, 0);
    ASSERT_GT(port, 0);
    KlSocketHandle fd = cl_connect(port, 0);
    ASSERT_TRUE(fd != KL_INVALID_SOCKET);
    cl_send(fd, "GET /susp-stream HTTP/1.1\r\nHost: x\r\n\r\n");
    al_wait(1, 4000);
    cl_read(fd, g_wire, sizeof g_wire, 100);
    kl_test_closesock(fd);
    kl_test_sleep_ms(100);
    al_stop();
    al_print("deadline-cancelled suspension of a begun stream");
    EXPECT_EQ(1, T_LOAD(g_cancelled));
    ASSERT_EQ(1, al_count());
    EXPECT_ENTRY(0, 204, KL_HTTP_ACCESS_FAILED, 0);
}

/* A begun stream resumed by kl_async_complete, whose resume fails it (3.x: not logged). */
UTEST(access_log, an_async_resumed_failed_stream_is_failed_once) {
    int port = al_start(0, 0, 0, 0);
    ASSERT_GT(port, 0);
    one(port, "GET /susp-fail HTTP/1.1\r\nHost: x\r\n\r\n", g_wire, sizeof g_wire);
    al_wait(1, 3000);
    kl_test_sleep_ms(50);
    al_stop();
    al_print("async-resumed failed stream");
    EXPECT_EQ(1, T_LOAD(g_resumed));
    ASSERT_EQ(1, al_count());
    EXPECT_ENTRY(0, 205, KL_HTTP_ACCESS_FAILED, 0);
}

/* A graceful stop: the response in flight is force-closed at the drain timeout. */
static void forced_case(int *utest_result, const char *path) {
    int port = al_start(0, 200, 0, 0);
    ASSERT_GT(port, 0);
    ASSERT_EQ(0, al_inflight_prepare(path));
    KlSocketHandle fd = cl_connect(port, 1);
    ASSERT_TRUE(fd != KL_INVALID_SOCKET);
    char rq[128];
    al_rq(rq, sizeof rq, path, "forced");
    cl_send(fd, rq);
    wait_handled(1);
    kl_test_sleep_ms(50);
    al_join();                                         /* the drain ends by its timeout */
    int at_join = al_count();
    al_free();
    kl_test_closesock(fd);
    al_print(path[4] ? "graceful stop, forced close of a file" : "graceful stop, forced close of a buffer");
    printf("  entries when the run returned: %d\n", at_join);
    ASSERT_EQ(1, al_count());
    EXPECT_ENTRY(0, 200, KL_HTTP_ACCESS_FAILED, AL_BIG);
}
UTEST(access_log, a_graceful_stop_that_force_closes_a_buffered_send_is_failed_once) {
    AL_SKIP_BUFFERED_INFLIGHT();
    forced_case(utest_result, "/big");
}
UTEST(access_log, a_graceful_stop_that_force_closes_a_file_send_is_failed_once) {
    forced_case(utest_result, "/bigfile");
}

/* A graceful stop with a response that finishes in time: COMPLETED, once. */
UTEST(access_log, a_graceful_stop_that_lets_a_send_finish_completes_once) {
    int port = al_start(0, 2000, 0, 0);
    ASSERT_GT(port, 0);
    KlSocketHandle fd = cl_connect(port, 0);
    ASSERT_TRUE(fd != KL_INVALID_SOCKET);
    cl_send(fd, "GET /buf HTTP/1.1\r\nHost: x\r\n\r\n");
    wait_handled(1);
    kl_http_server_stop(&g_s);                        /* the drain starts; the response finishes */
    cl_read(fd, g_wire, sizeof g_wire, 300);
    kl_test_closesock(fd);
    al_stop();
    al_print("graceful stop, finished");
    ASSERT_EQ(1, al_count());
    EXPECT_ENTRY(0, 200, KL_HTTP_ACCESS_COMPLETED, sizeof AL_BODY - 1);
}

/* kl_http_server_free with a committed response still in flight: FAILED, from the free (before it
 * returns), with the request still readable (method, path, a header: an ASan build checks them). */
static void free_case(int *utest_result, const char *path) {
    int port = al_start(0, 0, 0, 0);
    ASSERT_GT(port, 0);
    ASSERT_EQ(0, al_inflight_prepare(path));
    KlSocketHandle fd = cl_connect(port, 1);
    ASSERT_TRUE(fd != KL_INVALID_SOCKET);
    char rq[128];
    al_rq(rq, sizeof rq, path, "in-flight");
    cl_send(fd, rq);
    wait_handled(1);
    kl_test_sleep_ms(100);
    al_join();
    int at_join = al_count();
    al_free();
    int after_free = al_count();
    kl_test_closesock(fd);
    al_print(path[4] ? "server free with a file send in flight" : "server free with a buffered send in flight");
    printf("  entries when the run returned: %d, after the free: %d\n", at_join, after_free);
    EXPECT_EQ(0, at_join);                             /* the free wrote it, not the run */
    ASSERT_EQ(1, after_free);
    EXPECT_ENTRY(0, 200, KL_HTTP_ACCESS_FAILED, AL_BIG);
    EXPECT_STREQ("GET", g_al[0].method);
    EXPECT_STREQ(path, g_al[0].path);
    EXPECT_STREQ("in-flight", g_al[0].tag);
    EXPECT_EQ(0, T_LOAD(g_al_bad_ud));
}
UTEST(access_log, server_free_logs_a_buffered_response_in_flight_once) {
    AL_SKIP_BUFFERED_INFLIGHT();
    free_case(utest_result, "/big");
}
UTEST(access_log, server_free_logs_a_file_response_in_flight_once) {
    free_case(utest_result, "/bigfile");
}

/* kl_http_server_free with a begun stream suspended (the free's cancel pass runs on_cancel, then
 * the session pass logs it). */
UTEST(access_log, server_free_logs_a_suspended_committed_stream_once) {
    int port = al_start(0, 0, 0, 0);
    ASSERT_GT(port, 0);
    KlSocketHandle fd = cl_connect(port, 0);
    ASSERT_TRUE(fd != KL_INVALID_SOCKET);
    cl_send(fd, "GET /susp-fail HTTP/1.1\r\nHost: x\r\nX-Tag: suspended\r\n\r\n");
    wait_handled(1);
    al_join();                                         /* before the 30 ms timer can resume it */
    int at_join = al_count();
    al_free();
    kl_test_closesock(fd);
    al_print("server free with a suspended begun stream");
    if (at_join == 1 && T_LOAD(g_resumed) == 1) {      /* the timer won the race: resumed, failed */
        EXPECT_ENTRY(0, 205, KL_HTTP_ACCESS_FAILED, 0);
        return;
    }
    EXPECT_EQ(0, at_join);
    EXPECT_EQ(1, T_LOAD(g_cancelled));
    ASSERT_EQ(1, al_count());
    EXPECT_ENTRY(0, 205, KL_HTTP_ACCESS_FAILED, 0);
    EXPECT_STREQ("suspended", g_al[0].tag);
}

/* A response a readiness handler sent whole itself, whose connection then ends before the driver
 * finished it (the client hangs up on the suspension): the transport accepted all of it, so the
 * release logs it COMPLETED, once. On a completion loop the direct send is refused (one output
 * driver per response) and nothing is committed: no entry. */
UTEST(access_log, a_response_sent_whole_before_the_connection_ends_is_completed) {
    int port = al_start(0, 0, 0, 0);
    ASSERT_GT(port, 0);
    g_direct_rc = -9;
    KlSocketHandle fd = cl_connect(port, 0);
    ASSERT_TRUE(fd != KL_INVALID_SOCKET);
    cl_send(fd, "GET /sent-susp HTTP/1.1\r\nHost: x\r\n\r\n");
    wait_handled(1);
    cl_read(fd, g_wire, sizeof g_wire, 200);
    kl_test_closesock(fd);
    for (int i = 0; i < 300 && T_LOAD(g_cancelled) == 0; i++) kl_test_sleep_ms(10);
    kl_test_sleep_ms(50);
    int comp = completion_loop();
    al_stop();
    al_print("direct send whole, then a hang-up on the suspension");
    printf("  direct send: %d\n", g_direct_rc);
    EXPECT_EQ(1, T_LOAD(g_cancelled));
    if (comp) {
        EXPECT_EQ(-1, g_direct_rc);
        EXPECT_EQ(0, al_count());
        return;
    }
    EXPECT_EQ(0, g_direct_rc);
    EXPECT_TRUE(strstr(g_wire, AL_BODY) != NULL);
    ASSERT_EQ(1, al_count());
    EXPECT_ENTRY(0, 200, KL_HTTP_ACCESS_COMPLETED, sizeof AL_BODY - 1);
}

/* ── Never logged ─────────────────────────────────────────────────────────────────────────────── */

UTEST(access_log, an_uncommitted_suspension_the_client_abandons_is_not_logged) {
    int port = al_start(0, 0, 0, 0);
    ASSERT_GT(port, 0);
    KlSocketHandle fd = cl_connect(port, 0);
    ASSERT_TRUE(fd != KL_INVALID_SOCKET);
    cl_send(fd, "GET /susp HTTP/1.1\r\nHost: x\r\n\r\n");
    wait_handled(1);
    kl_test_closesock(fd);
    for (int i = 0; i < 300 && T_LOAD(g_cancelled) == 0; i++) kl_test_sleep_ms(10);
    kl_test_sleep_ms(50);
    al_stop();
    al_print("uncommitted suspension, client hang-up");
    EXPECT_EQ(1, T_LOAD(g_cancelled));
    EXPECT_EQ(0, al_count());
}

UTEST(access_log, raw_rejections_and_idle_connections_are_not_logged) {
    int port = al_start(300, 0, 16, 1024);
    ASSERT_GT(port, 0);
    /* 413: a declared body past max_body_size. */
    one(port, "POST /buf HTTP/1.1\r\nHost: x\r\nContent-Length: 100\r\n\r\n", g_wire, sizeof g_wire);
    EXPECT_TRUE(strncmp(g_wire, "HTTP/1.1 413", 12) == 0);
    /* 431: an incomplete head that reaches max_header_size. */
    static char big_rq[4096];
    snprintf(big_rq, sizeof big_rq, "GET /buf HTTP/1.1\r\nHost: x\r\nX-Pad: %03000d", 0);
    one(port, big_rq, g_wire, sizeof g_wire);
    EXPECT_TRUE(strncmp(g_wire, "HTTP/1.1 431", 12) == 0);
    /* A malformed head: the connection closes with no response at all. */
    one(port, "GET / HTTP/1.1\r\nHost x\r\nBad Header\r\n\r\n", g_wire, sizeof g_wire);
    EXPECT_EQ('\0', g_wire[0]);
    /* 408: a head that never completes. */
    KlSocketHandle fd = cl_connect(port, 0);
    ASSERT_TRUE(fd != KL_INVALID_SOCKET);
    cl_send(fd, "GET /buf HTTP/1.1\r\n");
    cl_read(fd, g_wire, sizeof g_wire, 2000);
    kl_test_closesock(fd);
    EXPECT_TRUE(strncmp(g_wire, "HTTP/1.1 408", 12) == 0);
    /* A connection that sends nothing, then hangs up. */
    fd = cl_connect(port, 0);
    ASSERT_TRUE(fd != KL_INVALID_SOCKET);
    kl_test_sleep_ms(50);
    kl_test_closesock(fd);
    kl_test_sleep_ms(100);
    al_stop();
    al_print("413, 431, malformed head, 408, idle");
    EXPECT_EQ(0, al_count());
}

UTEST(access_log, a_websocket_upgrade_is_not_logged) {
    int port = al_start(0, 0, 0, 0);
    ASSERT_GT(port, 0);
    KlSocketHandle fd = cl_connect(port, 0);
    ASSERT_TRUE(fd != KL_INVALID_SOCKET);
    cl_send(fd, "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n");
    cl_read(fd, g_wire, sizeof g_wire, 200);
    kl_test_closesock(fd);
    kl_test_sleep_ms(100);
    al_stop();
    al_print("WebSocket upgrade");
    EXPECT_TRUE(strncmp(g_wire, "HTTP/1.1 101", 12) == 0);
    EXPECT_EQ(0, al_count());
}

/* ── Where the corrections meet ───────────────────────────────────────────────────────────────── */

/* Read until the server closes (EOF or a reset) or `ms` pass; *closed tells which. */
static size_t cl_until_close(KlSocketHandle fd, char *out, size_t cap, int ms, int *closed) {
    size_t len = 0;
    uint64_t start = kl_monotonic_ms();
    out[0] = '\0';
    *closed = 0;
    while (len + 1 < cap && kl_monotonic_ms() - start < (uint64_t)ms) {
        if (kl_test_poll1(fd, 0, 20) <= 0) continue;
        long n = kl_test_sockread(fd, out + len, cap - 1 - len);
        if (n <= 0) { *closed = 1; break; }
        len += (size_t)n;
        out[len] = '\0';
    }
    return len;
}

/* The idle close meets the access log: a kept-alive connection's read timeout closes it quietly (no
 * 408, no bytes). The response it served is logged once, COMPLETED, when it was sent; the idle close
 * logs nothing (the keep-alive reset left no committed response), and neither does the idle close of
 * a connection that never sent a request. */
UTEST(access_log, an_idle_close_after_a_keep_alive_response_logs_only_that_response) {
    int port = al_start(300, 0, 0, 0);
    ASSERT_GT(port, 0);
    KlSocketHandle quiet = cl_connect(port, 0);       /* never sends a request */
    ASSERT_TRUE(quiet != KL_INVALID_SOCKET);
    KlSocketHandle fd = cl_connect(port, 0);
    ASSERT_TRUE(fd != KL_INVALID_SOCKET);
    cl_send(fd, "GET /buf HTTP/1.1\r\nHost: x\r\nX-Tag: kept\r\n\r\n");
    cl_read(fd, g_wire, sizeof g_wire, 200);
    EXPECT_TRUE(strncmp(g_wire, "HTTP/1.1 200", 12) == 0);
    EXPECT_EQ(1, al_wait(1, 2000));
    int closed = 0, quiet_closed = 0;
    size_t after = cl_until_close(fd, g_wire, sizeof g_wire, 4000, &closed);
    size_t quiet_after = cl_until_close(quiet, g_wire, sizeof g_wire, 4000, &quiet_closed);
    kl_test_closesock(fd);
    kl_test_closesock(quiet);
    kl_test_sleep_ms(100);
    al_stop();
    al_print("idle close after a kept-alive response, and of a connection with no request");
    printf("  after the response: closed=%d bytes=%zu; no request: closed=%d bytes=%zu\n", closed,
           after, quiet_closed, quiet_after);
    EXPECT_TRUE(closed);
    EXPECT_EQ((size_t)0, after);                       /* no 408 */
    EXPECT_TRUE(quiet_closed);
    EXPECT_EQ((size_t)0, quiet_after);
    ASSERT_EQ(1, al_count());
    EXPECT_ENTRY(0, 200, KL_HTTP_ACCESS_COMPLETED, sizeof AL_BODY - 1);
    EXPECT_STREQ("kept", g_al[0].tag);
}

/* CORS on a response an earlier middleware committed fails the stream (the response header limit's
 * CORS change): the committed response did not complete, so it is logged once, FAILED, with the
 * begun stream's status, whether the driver or the release writes the entry. */
UTEST(access_log, cors_that_fails_a_committed_stream_is_failed_once) {
    int port = al_start(0, 0, 0, 0);
    ASSERT_GT(port, 0);
    KlSocketHandle fd = cl_connect(port, 0);
    ASSERT_TRUE(fd != KL_INVALID_SOCKET);
    cl_send(fd, "GET /cors-commit HTTP/1.1\r\nHost: x\r\nOrigin: https://a.example\r\n"
                "X-Tag: cors-commit\r\n\r\n");
    int closed = 0;
    cl_until_close(fd, g_wire, sizeof g_wire, 5000, &closed);
    kl_test_closesock(fd);
    al_wait(1, 2000);
    kl_test_sleep_ms(100);
    al_stop();
    al_print("CORS fails a stream an earlier middleware began");
    EXPECT_TRUE(closed);
    EXPECT_EQ(0, T_LOAD(g_handled));                   /* the producer never ran */
    EXPECT_TRUE(strstr(g_wire, "Access-Control-") == NULL);
    ASSERT_EQ(1, al_count());
    EXPECT_ENTRY(0, 206, KL_HTTP_ACCESS_FAILED, 0);
    EXPECT_STREQ("cors-commit", g_al[0].tag);
}

/* CORS with no room left under the field limit answers 500 (a response of the application's request,
 * not a raw rejection): logged once, COMPLETED, status 500, its declared body size. */
UTEST(access_log, a_cors_500_at_the_field_limit_is_completed_once) {
    int port = al_start(0, 0, 0, 0);
    ASSERT_GT(port, 0);
    one(port, "GET /cors-full HTTP/1.1\r\nHost: x\r\nOrigin: https://a.example\r\n"
              "X-Tag: cors-full\r\n\r\n", g_wire, sizeof g_wire);
    EXPECT_TRUE(strncmp(g_wire, "HTTP/1.1 500", 12) == 0);
    EXPECT_TRUE(strstr(g_wire, "Access-Control-") == NULL);
    const char *cl = strstr(g_wire, "Content-Length: ");
    size_t declared = cl ? (size_t)strtoul(cl + 16, NULL, 10) : 0;
    al_wait(1, 2000);
    kl_test_sleep_ms(50);
    al_stop();
    al_print("CORS 500 at the field limit");
    EXPECT_EQ(0, T_LOAD(g_handled));                   /* short-circuited before the handler */
    EXPECT_GT(declared, (size_t)0);
    ASSERT_EQ(1, al_count());
    EXPECT_ENTRY(0, 500, KL_HTTP_ACCESS_COMPLETED, declared);
    EXPECT_STREQ("cors-full", g_al[0].tag);
}

UTEST_MAIN();
