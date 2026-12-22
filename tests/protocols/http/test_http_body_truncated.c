/*
 * test_http_body_truncated.c: a request body that never fully arrives ends its reader the same way
 * on every loop.
 *
 * A body reader's contract (http_body_reader.h): a body cut short by the client (its end of input,
 * or a reset) delivers exactly one on_error, then exactly one destroy, and never on_complete;
 * nothing reaches the reader after on_error but its destroy. A body cut by a deadline
 * (read_timeout_ms / body_timeout_ms) is answered 408 and its reader only destroyed, with no
 * on_error, on every loop today: the timeout cases pin that, so changing it is a deliberate act.
 *
 * The loops learn of an end of input differently: a readiness loop reads zero bytes (or fails the
 * read on a reset), and a completion loop's posted receive completes with success and no bytes for
 * the end of input, and as a failure for a reset (completion.h, KL_COMP_READ). Each must still end
 * the reader with on_error before its destroy.
 *
 * Scenarios, each with a reader that counts its callbacks:
 *   - fin:          Content-Length body, part sent, then the client half-closes (FIN);
 *   - fin_chunked:  chunked body, one chunk sent, then FIN;
 *   - fin_await:    a streaming-async handler parked on its body (kl_http_request_await_body), FIN;
 *   - fin_resume_in_on_error: as fin, with a reader whose on_error pauses and resumes the body
 *                   (kl_http_request_pause_body / _resume_body): a resume from inside on_error
 *                   reads no more of a cut body, and on_error is not delivered again;
 *   - reset:        Content-Length body, part sent, then an abortive close (RST);
 *   - fin/reset_suspend_in_on_error: a streaming-async handler's on_error tries to suspend: refused
 *                   (-1), and no on_cancel follows, since nothing was suspended;
 *   - fin/reset_await_in_on_error: a streaming-async handler's on_error answers, then awaits and
 *                   resumes the body: the connection stays committed (one on_error, no re-read of
 *                   the end of input, the slot released);
 *   - fin_send/stream_in_on_error: on_error sends, or begins streaming, a response of its own on
 *                   the request: refused (-1) on every loop, and nothing reaches the client;
 *   - framing_error_suspend_then_await_in_on_error: a chunked framing error's on_error suspends to
 *                   prepare its answer (accepted: body processing ended, the request did not), and
 *                   its on_resume asks for the body again (refused) and answers: exactly one
 *                   on_error, one on_resume, and the asynchronous answer reaches the client;
 *   - refused_body_mark_is_per_request: a refused body on the server's only slot, then a second
 *                   connection in that slot awaits its body and reads it whole.
 * Every on_error also reads the request (method, path, a header) and the reader's copy of the body
 * bytes it was fed: the connection is committed to closing, but none of that storage is reclaimed
 * before on_error returns (an ASan build checks it).
 *   - timeout:      Content-Length body, part sent, the client stalls past body_timeout_ms: 408,
 *                   destroy only (no on_error);
 *   - timeout_paused: as timeout, with the body paused by the reader (kl_http_request_pause_body).
 */
#include "utest.h"
#include <keel/keel.h>
#include <keel/async.h>
#include "net_compat.h"
#include "server_stats_probe.h"   /* kl_http_server_stats of a running server, from this thread */
#include "platform_thread.h"
#include "event_caps.h"
#include "http_conn_internal.h"   /* KlHttpConn.await_refused: cleared for the next request */
#include "atomic_flags.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#if !defined(_WIN32)
#include <signal.h>
#endif

#define TIMEOUT_MS 400            /* read and body deadline of the server */

static KlHttpServer g_srv;
static KlPlatThread g_tid;
static KlTestStatsProbe g_probe;

static void server_thread_fn(void *arg) { kl_http_server_run((KlHttpServer *)arg); }

/* The reader. Written on the loop thread only; read by the test thread after the server thread
 * was joined. */
typedef struct {
    KlHttpBodyReader base;
    int created, datas, completes, errors, destroys;
    int after_error;      /* on_data or on_complete after on_error */
    int after_destroy;    /* any callback after destroy */
    char *copy;           /* the body bytes fed so far, kept by the reader */
    size_t copy_len;
    int storage_ok;       /* on_error read the request and the copy, and they were intact */
} CountReader;
static CountReader g_r;

/* How the reader behaves, per scenario. */
enum { R_PLAIN, R_RESUME_ON_ERROR, R_PAUSE_ON_DATA, R_SUSPEND_ON_ERROR, R_SEND_ON_ERROR,
       R_STREAM_ON_ERROR, R_AWAIT_ON_ERROR, R_SUSPEND_AWAIT_ON_ERROR,
       /* on_error suspends; its on_resume: asks for the body only / selects only status 200 / does
        * nothing / asks for the body and selects only status 200 */
       R_RESUME_AWAIT_ONLY, R_RESUME_BARE_200, R_RESUME_NOTHING, R_RESUME_AWAIT_BARE_200,
       R_RESUME_AWAIT_RESUSPEND,
       R_RESUME_AWAIT_THEN_BARE_200,       /* asks for the body, suspends again; that resume selects 200 */
       R_HEAD_COPY };                     /* the copy of the head fails; on_error tries to act */   /* asks for the body, then waits on more work (cancelled) */
#define SUSPENDS_IN_ON_ERROR(m) ((m) == R_SUSPEND_AWAIT_ON_ERROR || ((m) >= R_RESUME_AWAIT_ONLY && (m) <= R_RESUME_AWAIT_THEN_BARE_200))
static KlAsyncOp g_op;
static KlAsyncToken g_tok;
static int g_suspend_rc, g_send_rc, g_on_cancel, g_on_resume;
static int g_send_resp_rc, g_await_rc;   /* kl_http_request_send_response / _await_body from on_error */
static int g_resumed;                  /* atomic: the resume that answers the request ran (read by
                                        * the client thread); a resume that suspends again is not it */
static void op_cancel(KlAsyncOp *op, void *ud) { (void)op; (void)ud; g_on_cancel++; }
static int g_mode;
static const KlHttpRequest *g_req;     /* the request the reader belongs to */
/* An allocator whose next allocation can be made to fail (the copy of the request head). */
static int g_fail_next;
static void *fa_malloc(void *u, size_t n) { (void)u; if (g_fail_next) { g_fail_next = 0; return NULL; } return malloc(n); }
static void *fa_realloc(void *u, void *p, size_t o, size_t n) { (void)u; (void)o; return realloc(p, n); }
static void fa_free(void *u, void *p, size_t n) { (void)u; (void)n; free(p); }
static KlAllocator g_falloc = { .malloc = fa_malloc, .realloc = fa_realloc, .free = fa_free };
static KlAsyncOp g_op2;
static KlAsyncToken g_tok2;
static int g_flag_at_create = -1;      /* the slot's await_refused when a reader is made */
static void op2_cancel_timer(void *ud) { (void)ud; (void)kl_async_cancel(&g_srv, g_tok2); }
static void op2_complete_timer(void *ud) { (void)ud; (void)kl_async_complete(&g_srv, g_tok2); }
static void op2_resume_bare_200(KlAsyncOp *op, void *ud) {
    (void)ud; g_on_resume++;
    kl_http_response_status(kl_http_conn_response(op->conn), 200);
    T_STORE(g_resumed, 1);
}
static void op_resume(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    g_on_resume++;
    int chained = 0;   /* suspended again: that suspension's resume answers, not this one */
    if (g_mode == R_SUSPEND_AWAIT_ON_ERROR) {   /* ask for the body again: it must not be read */
        g_await_rc = kl_http_request_await_body(g_req);
        kl_http_request_resume_body(g_req);
        /* The asynchronous answer to the refused body: kl_async_complete sends it. */
        kl_http_response_json(kl_http_conn_response(op->conn), 422, "{\"e\":1}", 7);
    }
    if (g_mode == R_RESUME_AWAIT_ONLY || g_mode == R_RESUME_AWAIT_BARE_200 ||
        g_mode == R_RESUME_AWAIT_RESUSPEND || g_mode == R_RESUME_AWAIT_THEN_BARE_200)
        g_await_rc = kl_http_request_await_body(g_req);
    if (g_mode == R_RESUME_AWAIT_RESUSPEND || g_mode == R_RESUME_AWAIT_THEN_BARE_200) {
        memset(&g_op2, 0, sizeof g_op2);
        g_op2.on_cancel = op_cancel;
        g_op2.on_resume = op2_resume_bare_200;
        if (kl_async_suspend(&g_srv, op->conn, &g_op2, &g_tok2) == 0) {
            chained = 1;
            (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 20,
                               g_mode == R_RESUME_AWAIT_RESUSPEND ? op2_cancel_timer : op2_complete_timer, NULL);
        }
    }
    if (g_mode == R_RESUME_BARE_200 || g_mode == R_RESUME_AWAIT_BARE_200)
        kl_http_response_status(kl_http_conn_response(op->conn), 200);
    if (!chained) T_STORE(g_resumed, 1);
}
static void op_complete_timer(void *ud) { (void)ud; (void)kl_async_complete(&g_srv, g_tok); }

static int cr_on_data(KlHttpBodyReader *self, const char *data, size_t len) {
    (void)self; (void)data; (void)len;
    if (g_r.destroys) g_r.after_destroy++;
    if (g_r.errors) g_r.after_error++;
    g_r.datas++;
    char *grown = realloc(g_r.copy, g_r.copy_len + len);
    if (grown) {
        memcpy(grown + g_r.copy_len, data, len);
        g_r.copy = grown;
        g_r.copy_len += len;
    }
    if (g_mode == R_PAUSE_ON_DATA) kl_http_request_pause_body(g_req);   /* the sink is full */
    return 0;
}
static void cr_on_complete(KlHttpBodyReader *self) {
    (void)self;
    if (g_r.destroys) g_r.after_destroy++;
    if (g_r.errors) g_r.after_error++;
    g_r.completes++;
}
static void cr_on_error(KlHttpBodyReader *self) {
    (void)self;
    if (g_r.destroys) g_r.after_destroy++;
    g_r.errors++;
    /* The request and the reader's data are still there, whatever the connection is committed to. */
    const char *host = kl_http_request_header(g_req, "Host");
    g_r.storage_ok = host && strcmp(host, "x") == 0 && g_req->method_len == 4 &&
                     memcmp(g_req->method, "POST", 4) == 0 && g_req->path_len > 1 &&
                     g_r.copy_len >= 16 && memcmp(g_r.copy, "0123456789abcdef", 16) == 0;
    KlHttpResponse *res = kl_http_conn_response(kl_http_request_conn(g_req));
    if (g_mode == R_SUSPEND_ON_ERROR || SUSPENDS_IN_ON_ERROR(g_mode)) {
        memset(&g_op, 0, sizeof g_op);
        g_op.on_cancel = op_cancel;
        g_op.on_resume = op_resume;
        g_suspend_rc = kl_async_suspend(&g_srv, kl_http_request_conn(g_req), &g_op, &g_tok);
        if (g_suspend_rc == 0 && SUSPENDS_IN_ON_ERROR(g_mode))   /* resume it a little later */
            (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 20, op_complete_timer, NULL);
    } else if (g_mode == R_HEAD_COPY) {      /* no handler has run: neither may act */
        memset(&g_op, 0, sizeof g_op);
        g_op.on_cancel = op_cancel;
        g_suspend_rc = kl_async_suspend(&g_srv, kl_http_request_conn(g_req), &g_op, &g_tok);
        kl_http_response_json(res, 422, "{}", 2);
        g_send_resp_rc = kl_http_request_send_response(g_req);
    } else if (g_mode == R_SEND_ON_ERROR) {
        kl_http_response_json(res, 503, "{}", 2);
        g_send_rc = kl_http_response_send(res);
        g_send_resp_rc = kl_http_request_send_response(g_req);
    } else if (g_mode == R_AWAIT_ON_ERROR) {
        /* A streaming handler resumed from here that answers, then asks for more body: neither may
         * put the cut connection back to reading (it would read the same end of input again). */
        g_send_resp_rc = kl_http_request_send_response(g_req);
        g_await_rc = kl_http_request_await_body(g_req);
        kl_http_request_resume_body(g_req);
    } else if (g_mode == R_STREAM_ON_ERROR) {
        KlHttpResponseWriteFn wfn;
        void *wctx;
        g_send_rc = kl_http_response_begin_stream(res, 503, &wfn, &wctx);
        if (g_send_rc == 0) {
            (void)wfn(wctx, "late", 4);
            (void)kl_http_response_end_stream(res);
        }
    }
    /* A consumer that pauses and resumes from here: the resume must not read the cut body on. */
    if (g_mode == R_RESUME_ON_ERROR) {
        kl_http_request_pause_body(g_req);
        kl_http_request_resume_body(g_req);
    }
}
static void cr_destroy(KlHttpBodyReader *self) {
    (void)self;
    if (g_r.destroys) g_r.after_destroy++;
    g_r.destroys++;
    free(g_r.copy);
    g_r.copy = NULL;
    g_r.copy_len = 0;
}
static KlHttpBodyReader *count_reader(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    (void)alloc; (void)ud;
    g_flag_at_create = kl_http_request_conn(req)->await_refused;
    g_req = req;
    g_r.base = (KlHttpBodyReader){ .on_data = cr_on_data, .on_complete = cr_on_complete,
                                   .on_error = cr_on_error, .destroy = cr_destroy };
    g_r.created++;
    if (g_mode == R_HEAD_COPY) g_fail_next = 1;   /* the copy of the head, next */
    return &g_r.base;
}

static int g_handled;   /* a plain route's handler ran (it must not: its body never completed) */

static void handle_plain(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    g_handled++;
    kl_http_response_json(res, 200, "{}", 2);
}

/* Parks on the body without answering: the reader is fed as bytes arrive. */
static int g_await_first_rc[2];   /* the handler's first kl_http_request_await_body, per request */
static int g_await_first_seen[2];

static void handle_await(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)res; (void)ctx;
    int rc = kl_http_request_await_body(req);
    int k = g_r.created - 1;                    /* the reader is created before the handler runs */
    if (k >= 0 && k < 2 && !g_await_first_seen[k]) {
        g_await_first_seen[k] = 1;
        g_await_first_rc[k] = rc;
    }
}

static int g_max_conns = 4;

static int server_start(void) {
    free(g_r.copy);
    memset(&g_r, 0, sizeof g_r);
    g_suspend_rc = g_send_rc = g_send_resp_rc = g_await_rc = 99;
    g_on_cancel = g_on_resume = 0;
    T_STORE(g_resumed, 0);
    g_handled = 0;
    g_req = NULL;
    memset(g_await_first_rc, 0, sizeof g_await_first_rc);
    memset(g_await_first_seen, 0, sizeof g_await_first_seen);
    KlHttpServerConfig cfg = { .port = 0, .max_connections = g_max_conns,
                               .read_timeout_ms = TIMEOUT_MS, .body_timeout_ms = TIMEOUT_MS,
                               .alloc = &g_falloc };
    if (kl_http_server_init(&g_srv, &cfg) < 0) return -1;
    kl_http_server_route(&g_srv, "POST", "/plain", handle_plain, NULL, count_reader);
    kl_http_server_route_streaming_async(&g_srv, "POST", "/await", handle_await, NULL,
                                         count_reader);
    if (kl_test_stats_probe_init(&g_probe, &g_srv) != 0) return -1;
    kl_internal_plat_thread_create(&g_tid, server_thread_fn, &g_srv);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&g_srv) == 0; i++) kl_test_sleep_ms(10);
    return kl_http_server_bound_port(&g_srv);
}

static void server_stop(void) {
    kl_http_server_stop(&g_srv);
    kl_internal_plat_thread_join(&g_tid);
    kl_test_stats_probe_free(&g_probe);
    kl_http_server_free(&g_srv);
}

static const char *loop_kind(void) {
    unsigned caps = kl_internal_event_caps(&g_srv.ev.loop);
    return (caps & KL_EVENT_CAP_COMPLETION) ? "completion" : "readiness";
}

static int connect_to(int port) {
    int fd = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        kl_test_closesock(fd);
        return -1;
    }
    return fd;
}

static int send_all(int fd, const char *p, size_t n) {
    while (n > 0) {
        long w = kl_test_sockwrite(fd, p, n);
        if (w <= 0) return -1;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static void half_close(int fd) {
#if defined(_WIN32)
    (void)shutdown((SOCKET)fd, SD_SEND);
#else
    (void)shutdown(fd, SHUT_WR);
#endif
}

static void reset_close(int fd) {
    struct linger lg;
    lg.l_onoff = 1;
    lg.l_linger = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_LINGER, (const char *)&lg, sizeof lg);
    kl_test_closesock(fd);
}

/* What the client received (the start of it), for the scenarios that expect an answer. */
static char g_got[256];
static size_t g_got_len;

/* Read until the server closes, or ~ms passes, keeping the start of what arrives. */
static void read_to_close(int fd, int ms) {
    char buf[1024];
    g_got_len = 0;
    g_got[0] = '\0';
    kl_test_set_rcvtimeo(fd, 100);
    for (int waited = 0; waited < ms; waited += 100) {
        long n = kl_test_sockread(fd, buf, sizeof buf);
        if (n < 0 && kl_test_poll1(fd, 0, 0) != 0) {
            /* The receive timed out, yet the socket is readable: bytes that arrived since (kept
             * like any other read), the close (0), or a reset (< 0, over). */
            n = kl_test_sockread(fd, buf, sizeof buf);
            if (n < 0) return;
        }
        if (n == 0) return;
        if (n > 0 && g_got_len < sizeof g_got - 1) {
            size_t room = sizeof g_got - 1 - g_got_len;
            size_t k = (size_t)n < room ? (size_t)n : room;
            memcpy(g_got + g_got_len, buf, k);
            g_got_len += k;
            g_got[g_got_len] = '\0';
        }
    }
}

/* The server's view: no active connection (the slot was released, the reader destroyed). */
static int wait_idle(int ms) {
    KlHttpServerStats st;
    for (int waited = 0; waited < ms; waited += 20) {
        if (kl_test_stats_probe_get(&g_probe, &st) == 0 && st.active_connections == 0) return 1;
        kl_test_sleep_ms(20);
    }
    return 0;
}

/* Wait until the reader was created (the head was dispatched and the body phase began). */
static void wait_created(int ms) {
    KlHttpServerStats st;
    for (int waited = 0; waited < ms; waited += 10) {
        /* The probe's round trip orders the loop's write of g_r.created before this read. */
        if (kl_test_stats_probe_get(&g_probe, &st) == 0 && g_r.created) return;
        kl_test_sleep_ms(10);
    }
}

enum { END_FIN, END_RESET, END_STALL };

static void run_case(int *utest_result, const char *name, const char *head, const char *part,
                     int how, int mode, int expect_errors, const char *expect_status) {
    g_mode = mode;
    g_got_len = 0;
    g_got[0] = '\0';
    int port = server_start();
    ASSERT_GT(port, 0);
    int fd = connect_to(port);
    ASSERT_GE(fd, 0);
    ASSERT_EQ(0, send_all(fd, head, strlen(head)));
    wait_created(2000);
    ASSERT_EQ(0, send_all(fd, part, strlen(part)));
    kl_test_sleep_ms(50);   /* the part is read into the body before the end arrives */
    if (SUSPENDS_IN_ON_ERROR(mode)) {
        /* The suspension is answered from its on_resume: end the input only after that ran, or a
         * hang-up seen first would cancel it (suspended_hangup) on a slow host. Where the resume
         * suspends again, the answer is that second suspension's resume: under the default CANCEL
         * policy a FIN while it is pending cancels it too, so wait for the last one. Bounded: 5 s. */
        int resumed = 0;
        for (int waited = 0; waited < 5000 && !(resumed = T_LOAD(g_resumed)); waited += 5)
            kl_test_sleep_ms(5);
        if (!resumed) fprintf(stderr, "  [%s] %s: on_resume did not run within 5 s\n", loop_kind(), name);
        EXPECT_TRUE(resumed);
    }
    if (how == END_FIN) {
        half_close(fd);
        read_to_close(fd, 3000);
        kl_test_closesock(fd);
    } else if (how == END_RESET) {
        reset_close(fd);
    } else {
        read_to_close(fd, TIMEOUT_MS * 10);   /* the deadline answers 408 and ends the connection */
        kl_test_closesock(fd);
    }
    int idle = wait_idle(5000);
    server_stop();
    printf("  [%s] %s: created=%d data=%d complete=%d error=%d destroy=%d after_error=%d "
           "after_destroy=%d handled=%d\n", loop_kind(), name, g_r.created, g_r.datas,
           g_r.completes, g_r.errors, g_r.destroys, g_r.after_error, g_r.after_destroy,
           g_handled);
    EXPECT_TRUE(idle);
    EXPECT_EQ(1, g_r.created);
    EXPECT_EQ(expect_errors, g_r.errors);
    EXPECT_EQ(1, g_r.destroys);
    EXPECT_EQ(0, g_r.completes);
    EXPECT_EQ(0, g_r.after_error);
    EXPECT_EQ(0, g_r.after_destroy);
    EXPECT_EQ(0, g_handled);
    if (expect_errors) EXPECT_EQ(1, g_r.storage_ok);
    if (mode == R_SUSPEND_ON_ERROR) {
        EXPECT_EQ(-1, g_suspend_rc);   /* refused: the connection is committed to closing */
        EXPECT_EQ(0, g_on_cancel);     /* nothing was suspended, so nothing is cancelled */
        EXPECT_EQ(0, g_on_resume);
    }
    if (SUSPENDS_IN_ON_ERROR(mode)) {
        EXPECT_EQ(0, g_suspend_rc);    /* a refused body's request is still handled */
        EXPECT_EQ(0, g_on_cancel);
        EXPECT_EQ(mode == R_RESUME_AWAIT_THEN_BARE_200 ? 2 : 1, g_on_resume);   /* answered from there */
        if (mode != R_RESUME_BARE_200 && mode != R_RESUME_NOTHING)
            EXPECT_EQ(-1, g_await_rc); /* the body is not read again */
    }
    if (mode == R_SEND_ON_ERROR || mode == R_AWAIT_ON_ERROR)
        EXPECT_EQ(-1, g_send_resp_rc);   /* refused: the cut connection is committed to its end */
    if (mode == R_AWAIT_ON_ERROR) EXPECT_EQ(-1, g_await_rc);
    if (mode == R_SEND_ON_ERROR || mode == R_STREAM_ON_ERROR) {
        EXPECT_EQ(-1, g_send_rc);      /* refused on every loop */
        EXPECT_EQ((size_t)0, g_got_len);   /* nothing of it reached the client */
    }
    if (expect_status) {
        printf("  [%s] %s: received \"%.12s\"\n", loop_kind(), name, g_got);
        EXPECT_EQ(0, strncmp(g_got, expect_status, strlen(expect_status)));
    }
}

#define CL_HEAD(path) "POST " path " HTTP/1.1\r\nHost: x\r\nContent-Length: 1000\r\n\r\n"
#define CH_HEAD(path) "POST " path " HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n"

UTEST(body_truncated, fin) {
    run_case(utest_result, "fin", CL_HEAD("/plain"), "0123456789abcdef",
             END_FIN, R_PLAIN, 1, NULL);
}

UTEST(body_truncated, fin_chunked) {
    run_case(utest_result, "fin_chunked", CH_HEAD("/plain"), "10\r\n0123456789abcdef\r\n",
             END_FIN, R_PLAIN, 1, NULL);
}

UTEST(body_truncated, fin_await) {
    run_case(utest_result, "fin_await", CL_HEAD("/await"), "0123456789abcdef",
             END_FIN, R_PLAIN, 1, NULL);
}

UTEST(body_truncated, reset) {
    run_case(utest_result, "reset", CL_HEAD("/plain"), "0123456789abcdef",
             END_RESET, R_PLAIN, 1, NULL);
}

UTEST(body_truncated, fin_resume_in_on_error) {
    run_case(utest_result, "fin_resume", CL_HEAD("/plain"), "0123456789abcdef",
             END_FIN, R_RESUME_ON_ERROR, 1, NULL);
}

UTEST(body_truncated, fin_suspend_in_on_error) {
    run_case(utest_result, "fin_suspend", CL_HEAD("/await"), "0123456789abcdef",
             END_FIN, R_SUSPEND_ON_ERROR, 1, NULL);
}

UTEST(body_truncated, reset_suspend_in_on_error) {
    run_case(utest_result, "reset_suspend", CL_HEAD("/await"), "0123456789abcdef",
             END_RESET, R_SUSPEND_ON_ERROR, 1, NULL);
}

UTEST(body_truncated, fin_await_in_on_error) {
    run_case(utest_result, "fin_await_on_error", CL_HEAD("/await"), "0123456789abcdef",
             END_FIN, R_AWAIT_ON_ERROR, 1, NULL);
}

UTEST(body_truncated, reset_await_in_on_error) {
    run_case(utest_result, "reset_await_on_error", CL_HEAD("/await"), "0123456789abcdef",
             END_RESET, R_AWAIT_ON_ERROR, 1, NULL);
}

UTEST(body_truncated, fin_send_in_on_error) {
    run_case(utest_result, "fin_send", CL_HEAD("/await"), "0123456789abcdef",
             END_FIN, R_SEND_ON_ERROR, 1, NULL);
}

UTEST(body_truncated, fin_stream_in_on_error) {
    run_case(utest_result, "fin_stream", CL_HEAD("/plain"), "0123456789abcdef",
             END_FIN, R_STREAM_ON_ERROR, 1, NULL);
}

/* A body the server refuses as it reads it (a chunked framing error here) ends with one on_error.
 * Body processing ends there, the request does not: the on_error suspends to prepare its answer,
 * and the op's on_resume asks for the body again (refused: nothing reads the rest into a second
 * on_error; more bad framing follows the first error, so a re-read would find it) and answers 422,
 * which reaches the client. */
UTEST(body_truncated, framing_error_suspend_then_await_in_on_error) {
    run_case(utest_result, "framing_error_suspend_then_await_in_on_error", CH_HEAD("/await"),
             "10\r\n0123456789abcdef\r\nzz\r\n10\r\nzzzzzzzzzzzzzzzz\r\nyy\r\n",
             END_FIN, R_SUSPEND_AWAIT_ON_ERROR, 1, "HTTP/1.1 422");
}

/* The same refused body, answered by nothing but the resume's own choices. A resume that only asks
 * for the body (refused) gets the refusal's status (413), not an empty 200; one that selects only
 * status 200 keeps it; one that does nothing is sent as initialised (200); one that asks for the body
 * and selects only a bare 200 gets the refusal's status. */
/* Nothing follows the framing error: whatever answers the request is the resume's (or its fallback's),
 * on every loop, not an answer to input that arrived after it. */
#define REFUSED_PART "10\r\n0123456789abcdef\r\nzz\r\n"
UTEST(body_truncated, refused_body_resume_that_only_awaits_gets_413) {
    run_case(utest_result, "resume_await_only", CH_HEAD("/await"), REFUSED_PART, END_FIN,
             R_RESUME_AWAIT_ONLY, 1, "HTTP/1.1 413");
}
UTEST(body_truncated, refused_body_resume_with_bare_200_keeps_it) {
    run_case(utest_result, "resume_bare_200", CH_HEAD("/await"), REFUSED_PART, END_FIN,
             R_RESUME_BARE_200, 1, "HTTP/1.1 200");
}
UTEST(body_truncated, refused_body_resume_doing_nothing_as_before) {
    run_case(utest_result, "resume_nothing", CH_HEAD("/await"), REFUSED_PART, END_FIN,
             R_RESUME_NOTHING, 1, "HTTP/1.1 200");
}
/* The refused ask belongs to the resume that made it: a later resume of the same request that selects
 * only status 200 keeps it. */
UTEST(body_truncated, refused_body_later_resume_with_bare_200_keeps_it) {
    run_case(utest_result, "resume_await_then_bare_200", CH_HEAD("/await"), REFUSED_PART, END_FIN,
             R_RESUME_AWAIT_THEN_BARE_200, 1, "HTTP/1.1 200");
}
UTEST(body_truncated, refused_body_resume_that_awaits_and_selects_200_gets_413) {
    run_case(utest_result, "resume_await_bare_200", CH_HEAD("/await"), REFUSED_PART, END_FIN,
             R_RESUME_AWAIT_BARE_200, 1, "HTTP/1.1 413");
}

/* The refused ask belongs to its resume and its request: a resume that is refused and then waits on
 * more work that is cancelled leaves its connection closed, and the next connection in the slot starts
 * with no refused ask. */
UTEST(body_truncated, refused_ask_is_cleared_by_cancellation_and_slot_reuse) {
    g_mode = R_RESUME_AWAIT_RESUSPEND;
    g_max_conns = 1;
    int port = server_start();
    g_max_conns = 4;
    ASSERT_GT(port, 0);
    int a = connect_to(port);
    ASSERT_GE(a, 0);
    const char *ha = CH_HEAD("/await");
    ASSERT_EQ(0, send_all(a, ha, strlen(ha)));
    wait_created(2000);
    ASSERT_EQ(0, send_all(a, REFUSED_PART, strlen(REFUSED_PART)));
    read_to_close(a, 3000);              /* the second op is cancelled: the connection closes */
    kl_test_closesock(a);
    EXPECT_TRUE(wait_idle(5000));
    const int cancels = g_on_cancel, resumes = g_on_resume, await_rc = g_await_rc;
    g_mode = R_PLAIN;
    g_flag_at_create = -1;
    int b = connect_to(port);
    ASSERT_GE(b, 0);
    const char *hb = "POST /await HTTP/1.1\r\nHost: x\r\nContent-Length: 16\r\n\r\n0123456789abcdef";
    ASSERT_EQ(0, send_all(b, hb, strlen(hb)));
    kl_test_sleep_ms(100);
    half_close(b);
    read_to_close(b, 3000);
    kl_test_closesock(b);
    server_stop();
    EXPECT_EQ(1, resumes);
    EXPECT_EQ(-1, await_rc);
    EXPECT_EQ(1, cancels);               /* the second op was cancelled */
    EXPECT_EQ(0, g_flag_at_create);      /* the next request starts with no refused ask */
}

/* The copy of the request head fails on a streaming-async route, before its handler runs: the reader
 * gets its one on_error, from which neither a suspension nor an answer is accepted (the request is not
 * being handled yet), and the server answers 500. */
UTEST(body_truncated, head_copy_failed_before_the_handler_is_answered_500) {
    g_mode = R_HEAD_COPY;
    g_got_len = 0;
    g_got[0] = '\0';
    int port = server_start();
    ASSERT_GT(port, 0);
    int fd = connect_to(port);
    ASSERT_GE(fd, 0);
    const char *m = "POST /await HTTP/1.1\r\nHost: x\r\nContent-Length: 16\r\n\r\n01234567";
    ASSERT_EQ(0, send_all(fd, m, strlen(m)));
    kl_test_sleep_ms(100);
    half_close(fd);
    read_to_close(fd, 3000);
    kl_test_closesock(fd);
    EXPECT_TRUE(wait_idle(5000));
    server_stop();
    g_fail_next = 0;
    EXPECT_EQ(1, g_r.created);
    EXPECT_EQ(1, g_r.errors);
    EXPECT_EQ(1, g_r.destroys);
    EXPECT_EQ(0, g_r.completes);
    EXPECT_EQ(-1, g_suspend_rc);
    EXPECT_EQ(-1, g_send_resp_rc);
    EXPECT_EQ(0, g_on_cancel);
    EXPECT_EQ(0, strncmp(g_got, "HTTP/1.1 500", 12));
}

/* The mark that a body ended in an error belongs to its request. The server has one slot: the first
 * connection's body is refused (a chunked framing error, the default 413), and the second
 * connection, in the same slot, must still be able to await its body and read it whole. */
UTEST(body_truncated, refused_body_mark_is_per_request) {
    g_mode = R_PLAIN;
    g_max_conns = 1;
    int port = server_start();
    g_max_conns = 4;
    ASSERT_GT(port, 0);
    int a = connect_to(port);
    ASSERT_GE(a, 0);
    const char *ha = CH_HEAD("/await");
    ASSERT_EQ(0, send_all(a, ha, strlen(ha)));
    wait_created(2000);
    const char *pa = "10\r\n0123456789abcdef\r\nzz\r\n";
    ASSERT_EQ(0, send_all(a, pa, strlen(pa)));
    kl_test_sleep_ms(50);
    half_close(a);
    read_to_close(a, 3000);
    kl_test_closesock(a);
    const int a_answer = strncmp(g_got, "HTTP/1.1 413", 12) == 0;
    EXPECT_TRUE(wait_idle(5000));
    int b = connect_to(port);
    ASSERT_GE(b, 0);
    const char *hb = "POST /await HTTP/1.1\r\nHost: x\r\nContent-Length: 16\r\n\r\n0123456789abcdef";
    ASSERT_EQ(0, send_all(b, hb, strlen(hb)));
    kl_test_sleep_ms(100);               /* the body is read whole before the client leaves */
    half_close(b);
    read_to_close(b, 3000);
    kl_test_closesock(b);
    int idle = wait_idle(5000);
    server_stop();
    printf("  [%s] refused_body_mark_is_per_request: created=%d data=%d complete=%d error=%d "
           "destroy=%d await=%d/%d\n", loop_kind(), g_r.created, g_r.datas, g_r.completes,
           g_r.errors, g_r.destroys, g_await_first_rc[0], g_await_first_rc[1]);
    EXPECT_TRUE(a_answer);               /* the first body was refused: 413 */
    EXPECT_TRUE(idle);
    EXPECT_EQ(2, g_r.created);
    EXPECT_EQ(1, g_await_first_seen[1]);
    EXPECT_EQ(0, g_await_first_rc[1]);   /* the second request awaits its body */
    EXPECT_EQ(1, g_r.errors);            /* the first body's only */
    EXPECT_EQ(1, g_r.completes);         /* the second body, read whole */
    EXPECT_EQ(2, g_r.destroys);
}

/* A deadline: 408, the reader destroyed without on_error (current behaviour, every loop). */
UTEST(body_truncated, timeout) {
    run_case(utest_result, "timeout", CL_HEAD("/plain"), "0123456789abcdef", END_STALL, R_PLAIN,
             0, "HTTP/1.1 408");
}

/* The deadline passes while the reader has paused the body (kl_http_request_pause_body): on a
 * completion loop nothing is posted then. */
UTEST(body_truncated, timeout_paused) {
    run_case(utest_result, "timeout_paused", CL_HEAD("/plain"), "0123456789abcdef", END_STALL,
             R_PAUSE_ON_DATA, 0, NULL);
}

UTEST_STATE();

int main(int argc, const char *const argv[]) {
#if defined(_WIN32)
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#else
    signal(SIGPIPE, SIG_IGN);
#endif
    return utest_main(argc, argv);
}
