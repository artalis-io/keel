/* A request body cut by its deadline (body_timeout_ms / read_timeout_ms): the client gets the 408
 * (or, on a completion loop whose body read was paused, the close it always got), and the body
 * reader gets exactly one on_error and one destroy, never on_complete. on_error is a notification
 * only: it runs after the connection is committed to that outcome, so nothing it calls (answering,
 * awaiting or resuming the body, suspending) changes it, and body bytes the client sends after the
 * deadline never reach the reader. Every loop: readiness and completion, plain and (mock) TLS. */
#include "utest.h"
#include <keel/keel.h>
#include <keel/async.h>
#include <keel/tls.h>
#include "net_compat.h"
#include "mock_tls.h"
#include "platform_thread.h"
#include "server_stats_probe.h"   /* kl_http_server_stats of a running server, from this thread */
#include "../../../src/event_caps.h"
#include <string.h>
#include <stdio.h>
#if !defined(_WIN32)
#include <signal.h>
#endif

#define BT_TIMEOUT_MS 300

static KlHttpServer g_srv;
static KlPlatThread g_tid;
static KlTestStatsProbe g_probe;

/* What the reader saw. Written on the server thread, read after it was joined. */
static int g_datas, g_errors, g_destroys, g_completes, g_after_error, g_handled;
/* What on_error tried. */
static int g_mode;                 /* 0 notify only, 1 try everything, 2 resume a paused body,
                                    * 3 ask for more body (await + resume), 4 send a response of
                                    * its own, 5 stream one */
static int g_suspend_rc;
static int g_writer_rc;            /* OR of the writers' returns (send_response, await_body): -1 if
                                    * every call was refused, as the cut requires */
static KlHttpResponseWriteFn g_dwfn;   /* the full-duplex answer's stream writer */
static void *g_dwctx;
static int g_late_rc, g_end_rc;
static const KlHttpRequest *g_req;
static KlHttpResponse *g_res;
static KlAsyncOp g_op;
static KlAsyncToken g_tok;
static int g_pause;                /* on_data pauses the body read */

typedef struct { KlHttpBodyReader base; } BtReader;
static BtReader g_reader;

static void bt_op_resume(KlAsyncOp *op, void *ud) { (void)op; (void)ud; }
static void bt_op_cancel(KlAsyncOp *op, void *ud) { (void)op; (void)ud; }

static int bt_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    (void)self; (void)d; (void)n;
    g_datas++;
    if (g_errors) g_after_error++;
    if (g_pause) kl_http_request_pause_body(g_req);
    return 0;
}
static void bt_on_complete(KlHttpBodyReader *self) { (void)self; g_completes++; }
static void bt_on_error(KlHttpBodyReader *self) {
    (void)self;
    g_errors++;
    if (g_mode == 1) {
        /* Everything a streaming handler resumed from here could try. None of it may change the
         * outcome the deadline committed to. */
        if (g_res) {
            kl_http_response_json(g_res, 503, "{\"late\":1}", 10);
            g_writer_rc |= kl_http_request_send_response(g_req);
        }
        g_writer_rc |= kl_http_request_await_body(g_req);
        kl_http_request_resume_body(g_req);
        memset(&g_op, 0, sizeof g_op);
        g_op.on_resume = bt_op_resume;
        g_op.on_cancel = bt_op_cancel;
        g_suspend_rc = kl_async_suspend(&g_srv, kl_http_request_conn(g_req), &g_op, &g_tok);
        g_writer_rc |= kl_http_request_await_body(g_req);
    } else if (g_mode == 2) {
        kl_http_request_resume_body(g_req);
    } else if (g_mode == 4) {
        KlHttpResponse *r = kl_http_conn_response(kl_http_request_conn(g_req));
        kl_http_response_json(r, 503, "{\"late\":1}", 10);
        g_suspend_rc = kl_http_response_send(r);
    } else if (g_mode == 5) {
        KlHttpResponse *r = kl_http_conn_response(kl_http_request_conn(g_req));
        KlHttpResponseWriteFn wfn;
        void *wctx;
        g_suspend_rc = kl_http_response_begin_stream(r, 503, &wfn, &wctx);
        if (g_suspend_rc == 0) {
            (void)wfn(wctx, "late503", 7);
            (void)kl_http_response_end_stream(r);
        }
    } else if (g_mode == 3) {
        /* A handler resumed from here that wants the rest of the body: the client does send more,
         * and none of it may reach this reader. */
        g_writer_rc |= kl_http_request_await_body(g_req);
        kl_http_request_resume_body(g_req);
    } else if (g_mode == 7) {
        /* The full-duplex answer's head went out before the deadline (SENDING): the connection is
         * finishing that answer, which request_handling_conn alone would still let the writers act
         * on. The cut refuses them; the answer itself may still be finished from here. */
        g_writer_rc |= kl_http_request_send_response(g_req);
        g_writer_rc |= kl_http_request_await_body(g_req);
        kl_http_request_resume_body(g_req);
        g_late_rc = g_dwfn ? g_dwfn(g_dwctx, "late", 4) : 99;
        g_end_rc = kl_http_response_end_stream(kl_http_conn_response(kl_http_request_conn(g_req)));
    }
}
static void bt_destroy(KlHttpBodyReader *self) { (void)self; g_destroys++; }

static KlHttpBodyReader *bt_factory(KlAllocator *a, const KlHttpRequest *req, void *ud) {
    (void)a; (void)ud;
    g_req = req;
    g_reader.base = (KlHttpBodyReader){ .on_data = bt_on_data, .on_complete = bt_on_complete,
                                        .on_error = bt_on_error, .destroy = bt_destroy };
    return &g_reader.base;
}

static void h_plain(KlHttpRequest *q, KlHttpResponse *r, void *c) {
    (void)q; (void)c;
    g_handled++;
    kl_http_response_json(r, 200, "{}", 2);
}
static void h_await(KlHttpRequest *q, KlHttpResponse *r, void *c) {
    (void)c;
    g_handled++;
    g_res = r;
    kl_http_request_await_body(q);
}

/* Begins a streamed answer (its head and a first chunk go out now), then reads the body on. */
static void h_duplex(KlHttpRequest *q, KlHttpResponse *r, void *c) {
    (void)c;
    g_handled++;
    g_res = r;
    if (kl_http_response_begin_stream(r, 200, &g_dwfn, &g_dwctx) == 0) (void)g_dwfn(g_dwctx, "part", 4);
    (void)kl_http_request_await_body(q);
}

static void server_thread_fn(void *arg) { kl_http_server_run((KlHttpServer *)arg); }

static int bt_start(int tls) {
    g_datas = g_errors = g_destroys = g_completes = g_after_error = g_handled = 0;
    g_suspend_rc = 99;
    g_writer_rc = 0;
    g_dwfn = NULL;
    g_dwctx = NULL;
    g_late_rc = g_end_rc = 99;
    g_req = NULL;
    g_res = NULL;
    static KlTlsConfig tls_cfg = { .ctx = NULL, .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4,
                               .read_timeout_ms = BT_TIMEOUT_MS, .body_timeout_ms = BT_TIMEOUT_MS,
                               .tls = tls ? &tls_cfg : NULL };
    if (kl_http_server_init(&g_srv, &cfg) < 0) return -1;
    kl_http_server_route(&g_srv, "POST", "/plain", h_plain, NULL, bt_factory);
    kl_http_server_route_streaming_async(&g_srv, "POST", "/await", h_await, NULL, bt_factory);
    kl_http_server_route_streaming_async(&g_srv, "POST", "/duplex", h_duplex, NULL, bt_factory);
    if (kl_test_stats_probe_init(&g_probe, &g_srv) != 0) return -1;
    kl_plat_thread_create(&g_tid, server_thread_fn, &g_srv);
    for (int i = 0; i < 300 && kl_http_server_bound_port(&g_srv) == 0; i++) kl_test_sleep_ms(10);
    return kl_http_server_bound_port(&g_srv);
}

static void bt_stop(void) {
    kl_http_server_stop(&g_srv);
    kl_plat_thread_join(&g_tid);
    kl_test_stats_probe_free(&g_probe);
    kl_http_server_free(&g_srv);
}

static int bt_completion(void) {
    return (kl_event_caps(&kl_http_server_event_ctx(&g_srv)->loop) & KL_EVENT_CAP_COMPLETION) != 0;
}

static KlSocketHandle bt_connect(int port) {
    KlSocketHandle fd = (KlSocketHandle)socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0) { kl_test_closesock(fd); return KL_INVALID_SOCKET; }
    return fd;
}

static void bt_send(KlSocketHandle fd, const char *p, size_t n) {
    while (n) {
        long w = kl_test_sockwrite(fd, p, n);
        if (w <= 0) return;   /* the server may have closed: what was sent is what counts */
        p += w;
        n -= (size_t)w;
    }
}

/* Everything the server sends until it closes or goes quiet for `idle_ms`. */
static size_t bt_read_all(KlSocketHandle fd, char *buf, size_t cap, int idle_ms) {
    size_t got = 0;
    kl_test_set_rcvtimeo(fd, idle_ms);
    while (got + 1 < cap) {
        long n = kl_test_sockread(fd, buf + got, cap - 1 - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    buf[got] = '\0';
    return got;
}

/* A reset rather than a FIN when the socket closes. */
static void bt_reset(KlSocketHandle fd) {
    struct linger lg = { 1, 0 };
    (void)setsockopt(fd, SOL_SOCKET, SO_LINGER, (const char *)&lg, sizeof lg);
    kl_test_closesock(fd);
}

static const char g_more[] = "GET /plain HTTP/1.1\r\nHost: x\r\n\r\n"
                             "zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz";

/* The body starts, then stalls past the deadline: the 408, then more body the reader never sees. */
static void bt_deadline_case(int *utest_result, int tls, const char *path, int mode) {
    g_mode = mode;
    g_pause = 0;
    int port = bt_start(tls);
    ASSERT_GT(port, 0);
    KlSocketHandle fd = bt_connect(port);
    ASSERT_TRUE(kl_handle_valid(fd));
    char head[160];
    snprintf(head, sizeof head, "POST %s HTTP/1.1\r\nHost: x\r\nContent-Length: 100000\r\n\r\n", path);
    bt_send(fd, head, strlen(head));
    kl_test_sleep_ms(50);
    bt_send(fd, "0123456789", 10);
    /* The 408 arrives once the deadline has passed (the server's sweep). */
    char buf[4096];
    size_t got = 0;
    kl_test_set_rcvtimeo(fd, 100);
    for (int w = 0; w < 40 && got == 0; w++) {
        long n = kl_test_sockread(fd, buf, sizeof buf - 1);
        if (n > 0) got = (size_t)n;
        else if (n == 0) break;
    }
    buf[got] = '\0';
    /* More body after the deadline: the drain discards it; none of it reaches the reader. */
    for (int i = 0; i < 8; i++) bt_send(fd, g_more, sizeof g_more - 1);
    got += bt_read_all(fd, buf + got, sizeof buf - got, 300);
    kl_test_sleep_ms(2 * BT_TIMEOUT_MS);       /* several sweep ticks past the deadline */
    bt_reset(fd);                              /* and a reset: still no second on_error */
    kl_test_sleep_ms(100);
    int completion = bt_completion();
    bt_stop();
    printf("  [%s%s %s mode %d] got %zu \"%.20s\" datas=%d errors=%d destroys=%d completes=%d "
           "after_error=%d handled=%d suspend_rc=%d\n",
           completion ? "completion" : "readiness", tls ? " tls" : "", path, mode, got, buf,
           g_datas, g_errors, g_destroys, g_completes, g_after_error, g_handled, g_suspend_rc);
    EXPECT_EQ(0, strncmp(buf, "HTTP/1.1 408", 12));
    EXPECT_TRUE(strstr(buf, "503") == NULL);   /* on_error's answer never goes out */
    EXPECT_TRUE(strstr(buf + 12, "HTTP/1.1") == NULL);   /* the 408 alone */
    EXPECT_EQ(1, g_errors);
    EXPECT_EQ(1, g_destroys);
    EXPECT_EQ(0, g_completes);
    EXPECT_EQ(0, g_after_error);
    EXPECT_EQ(0, strcmp(path, "/await") == 0 ? g_handled - 1 : g_handled);
    if (mode == 1 || mode == 4 || mode == 5) EXPECT_EQ(-1, g_suspend_rc);   /* refused */
    if (mode == 1 || mode == 3) EXPECT_EQ(-1, g_writer_rc);   /* every writer call refused */
}

UTEST(body_timeout, plain_route) { bt_deadline_case(utest_result, 0, "/plain", 0); }
UTEST(body_timeout, streaming_async_route) { bt_deadline_case(utest_result, 0, "/await", 0); }
UTEST(body_timeout, on_error_cannot_answer_await_resume_or_suspend) {
    bt_deadline_case(utest_result, 0, "/await", 1);
}
UTEST(body_timeout, on_error_cannot_read_on) { bt_deadline_case(utest_result, 0, "/await", 3); }
/* on_error writes a response of its own on the connection: refused, the 408 alone goes out. */
UTEST(body_timeout, on_error_cannot_send_a_response) { bt_deadline_case(utest_result, 0, "/plain", 4); }
UTEST(body_timeout, on_error_cannot_stream_a_response) { bt_deadline_case(utest_result, 0, "/plain", 5); }
UTEST(body_timeout, tls_on_error_cannot_stream_a_response) { bt_deadline_case(utest_result, 1, "/plain", 5); }
UTEST(body_timeout, tls_plain_route) { bt_deadline_case(utest_result, 1, "/plain", 0); }
UTEST(body_timeout, tls_on_error_cannot_answer_await_resume_or_suspend) {
    bt_deadline_case(utest_result, 1, "/await", 1);
}
UTEST(body_timeout, tls_on_error_cannot_read_on) { bt_deadline_case(utest_result, 1, "/await", 3); }

/* The body read paused (on_data asked for it) when the deadline passes: one on_error, one destroy,
 * and the 408 on every loop (a completion loop has no receive posted then: the 408 is queued and
 * sent all the same, and the drain posts its own receive). on_error resuming the body changes
 * neither. */
static void bt_paused_case(int *utest_result, int tls) {
    g_mode = 2;
    g_pause = 1;
    int port = bt_start(tls);
    ASSERT_GT(port, 0);
    KlSocketHandle fd = bt_connect(port);
    ASSERT_TRUE(kl_handle_valid(fd));
    const char *head = "POST /plain HTTP/1.1\r\nHost: x\r\nContent-Length: 100000\r\n\r\n";
    bt_send(fd, head, strlen(head));
    kl_test_sleep_ms(50);
    bt_send(fd, "0123456789", 10);
    char buf[4096];
    kl_test_sleep_ms(3 * BT_TIMEOUT_MS);
    for (int i = 0; i < 4; i++) bt_send(fd, g_more, sizeof g_more - 1);
    size_t got = bt_read_all(fd, buf, sizeof buf, 300);
    kl_test_sleep_ms(BT_TIMEOUT_MS);
    kl_test_closesock(fd);
    kl_test_sleep_ms(100);
    int completion = bt_completion();
    bt_stop();
    g_pause = 0;
    printf("  [%s%s paused] got %zu \"%.20s\" datas=%d errors=%d destroys=%d completes=%d after_error=%d\n",
           completion ? "completion" : "readiness", tls ? " tls" : "", got, buf, g_datas, g_errors,
           g_destroys, g_completes, g_after_error);
    (void)completion;
    EXPECT_EQ(0, strncmp(buf, "HTTP/1.1 408", 12));
    EXPECT_TRUE(strstr(buf + 12, "HTTP/1.1") == NULL);
    EXPECT_EQ(1, g_errors);
    EXPECT_EQ(1, g_destroys);
    EXPECT_EQ(0, g_completes);
    EXPECT_EQ(0, g_after_error);
    EXPECT_EQ(1, g_datas);
    EXPECT_EQ(0, g_handled);
}

UTEST(body_timeout, paused_body) { bt_paused_case(utest_result, 0); }
UTEST(body_timeout, tls_paused_body) { bt_paused_case(utest_result, 1); }

/* The body read paused when the deadline passes, and the client then neither reads nor closes: the
 * connection is still ended within the drain's bound (the slot is released), the 408 having been
 * attempted. Read only afterwards: it was delivered (it fits the socket buffers). */
static void bt_paused_silent_case(int *utest_result, int tls) {
    g_mode = 0;
    g_pause = 1;
    int port = bt_start(tls);
    ASSERT_GT(port, 0);
    KlSocketHandle fd = bt_connect(port);
    ASSERT_TRUE(kl_handle_valid(fd));
    const char *head = "POST /plain HTTP/1.1\r\nHost: x\r\nContent-Length: 100000\r\n\r\n";
    bt_send(fd, head, strlen(head));
    kl_test_sleep_ms(50);
    bt_send(fd, "0123456789", 10);
    /* The deadline (BT_TIMEOUT_MS), then the drain's (reject_drain_timeout_ms, 500 by default) and
     * its linger (read_timeout_ms): well inside 3 s. */
    int released_ms = -1;
    KlHttpServerStats st;
    for (int waited = 0; waited < 6000; waited += 50) {
        if (kl_test_stats_probe_get(&g_probe, &st) == 0 && st.active_connections == 0) {
            released_ms = waited;
            break;
        }
        kl_test_sleep_ms(50);
    }
    char buf[4096];
    size_t got = bt_read_all(fd, buf, sizeof buf, 300);
    kl_test_closesock(fd);
    int completion = bt_completion();
    bt_stop();
    g_pause = 0;
    printf("  [%s%s paused, silent client] released after %d ms; got %zu \"%.20s\" errors=%d destroys=%d\n",
           completion ? "completion" : "readiness", tls ? " tls" : "", released_ms, got, buf,
           g_errors, g_destroys);
    EXPECT_GE(released_ms, BT_TIMEOUT_MS - 100);
    EXPECT_LT(released_ms, 3000);
    EXPECT_EQ(0, strncmp(buf, "HTTP/1.1 408", 12));
    EXPECT_EQ(1, g_errors);
    EXPECT_EQ(1, g_destroys);
}

UTEST(body_timeout, paused_body_client_never_reads) { bt_paused_silent_case(utest_result, 0); }
UTEST(body_timeout, tls_paused_body_client_never_reads) { bt_paused_silent_case(utest_result, 1); }

/* A full-duplex streaming answer whose head was out before the deadline (SENDING). No 408 can
 * follow it: the connection finishes that answer. From on_error the request writers are refused
 * (only the cut refuses them here: the connection is SENDING, which request_handling_conn
 * accepts), while the answer itself may still be finished: its chunk and terminator reach the
 * client. */
static void bt_duplex_case(int *utest_result, int tls) {
    g_mode = 7;
    g_pause = 0;
    int port = bt_start(tls);
    ASSERT_GT(port, 0);
    KlSocketHandle fd = bt_connect(port);
    ASSERT_TRUE(kl_handle_valid(fd));
    const char *head = "POST /duplex HTTP/1.1\r\nHost: x\r\nContent-Length: 100000\r\n\r\n";
    bt_send(fd, head, strlen(head));
    kl_test_sleep_ms(50);
    bt_send(fd, "0123456789", 10);
    char buf[4096];
    /* Wait well past the deadline and a sweep tick: the server ends the answer, then the drain. */
    size_t got = bt_read_all(fd, buf, sizeof buf, 2500);
    kl_test_closesock(fd);
    kl_test_sleep_ms(100);
    int completion = bt_completion();
    bt_stop();
    printf("  [%s%s duplex] got %zu errors=%d destroys=%d writers=%d late=%d end=%d\n",
           completion ? "completion" : "readiness", tls ? " tls" : "", got, g_errors, g_destroys,
           g_writer_rc, g_late_rc, g_end_rc);
    EXPECT_EQ(0, strncmp(buf, "HTTP/1.1 200", 12));
    EXPECT_TRUE(strstr(buf, "408") == NULL);     /* no 408 after an answer already begun */
    EXPECT_TRUE(strstr(buf, "late") != NULL);    /* on_error finished the answer it had begun */
    EXPECT_TRUE(strstr(buf, "\r\n0\r\n\r\n") != NULL);   /* ... with its terminating chunk */
    EXPECT_EQ(-1, g_writer_rc);                  /* send_response / await_body refused */
    EXPECT_EQ(0, g_end_rc);
    EXPECT_EQ(1, g_errors);
    EXPECT_EQ(1, g_destroys);
    EXPECT_EQ(0, g_after_error);
}

UTEST(body_timeout, sending_answer_finished_from_on_error) { bt_duplex_case(utest_result, 0); }
UTEST(body_timeout, tls_sending_answer_finished_from_on_error) { bt_duplex_case(utest_result, 1); }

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
