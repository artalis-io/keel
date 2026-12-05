/*
 * test_http_body_error.c: a request body the server refuses as it reads it ends its reader with
 * exactly one on_error, and nothing called from that on_error (or resumed after it) reads the body
 * again (http_body_reader.h; docs/contracts/streaming.md, "Termination").
 *
 * Each case drives one way a body is refused while it is read: a chunked framing error and a body
 * the reader's on_data refuses (in the read of the head, and in a later read), a copy of the head
 * that cannot be allocated (streaming-async and streaming routes), and a 100 Continue that cannot be
 * written. The reader's on_error suspends (kl_async_suspend), as an application that answers later
 * does; the resume answers and also asks for the rest of the body. The client then sends more input.
 * The contract: one on_error, one destroy, nothing delivered to the reader after it; where the
 * request is being handled the suspension is accepted and its answer reaches the client (body
 * processing ended, the request did not). Before any handler runs (the 100 Continue, the copy of the
 * head on a streaming-async route) the suspension is refused (3.6.2) and the server answers or closes.
 *
 * Every case runs with a counting reader, the built-in KlHttpBufReader and the multipart reader (the
 * built-in ones wrapped so the same on_error behaviour is added on top of their own).
 * Every case runs the server to its end and frees it before it asserts anything.
 */
#include "utest.h"
#include <keel/keel.h>
#include <keel/async.h>
#include <keel/timer.h>
#include "net_compat.h"
#include "platform_thread.h"
#include "mock_tls.h"
#include "event_caps.h"
#include "http_conn_internal.h"   /* KlHttpConn.await_refused: cleared for the next request */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

static KlHttpServer g_srv;
static KlPlatThread g_tid;
static void server_thread_fn(void *arg) { kl_http_server_run((KlHttpServer *)arg); }

enum { RD_COUNT, RD_BUF, RD_MP };
enum { RT_ASYNC, RT_STREAMING };
enum { ERR_SUSPEND, ERR_ANSWER, ERR_NOTHING };        /* what the reader's on_error does */
enum { DATA_ACCEPT, DATA_REFUSE, DATA_SUSPEND, DATA_ANSWER_REFUSE, DATA_SUSPEND_THEN_REFUSE };  /* ... and its on_data */
enum { ARM_NONE, ARM_HEAD_COPY, ARM_CONTINUE };       /* a failure set up once the reader exists */

typedef struct {
    int route, on_err, on_data, arm, tls;
    size_t cap;             /* the built-in readers' cap (0: none) */
    int async_error;        /* the resume answers 422 and does not ask for the body */
    int await_only;         /* the resume: 1 only asks for the body, 2 only selects status 200,
                             * 3 does nothing, 4 asks for the body then suspends again (cancelled), 5 asks then
                             * suspends again, and that second resume selects only status 200 */
    int one_slot;           /* a server with a single connection slot */
    const char *head;       /* the request head */
    const char *with_head;  /* sent in the same write as the head (NULL: none) */
    const char *later;      /* sent on its own once the reader exists (NULL: none) */
    const char *after;      /* sent once the error and any resume have run */
} Case;

#define CHUNKED_HEAD "POST /b HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n" \
                     "Content-Type: multipart/form-data; boundary=XyZ\r\n\r\n"
#define CL_HEAD      "POST /b HTTP/1.1\r\nHost: x\r\nContent-Length: 64\r\n" \
                     "Content-Type: multipart/form-data; boundary=XyZ\r\n\r\n"
#define GOOD_CHUNK   "10\r\n0123456789abcdef\r\n"
#define BAD_CHUNK    "zz\r\n"
#define MORE_BAD     "yy\r\n10\r\nzzzzzzzzzzzzzzzz\r\n"
#define REST_OK      GOOD_CHUNK "0\r\n\r\n"
#define CL_PART      "0123456789abcdef"

static int g_reader;
static Case g_case;

/* Loop-thread counters, read by the test thread after the server thread is joined. */
static int g_created, g_datas, g_completes, g_errors, g_destroys;
static int g_data_after_error, g_complete_after_error, g_any_after_destroy;
static int g_suspend_rc, g_on_resume, g_on_cancel;
static int g_resumes_at_error = -1;    /* on_resume calls made when the first on_error came */
static int g_arm_failed;               /* the armed allocation was failed */
static int g_completion;               /* the server runs a completion loop */
static char g_resp[1024];

static const KlHttpRequest *g_req;
static KlAsyncOp g_op;

/* The failure an armed case sets up once its reader exists: the next allocation fails (it is the copy
 * of the request head), or every write of the (mock) TLS engine does (the 100 Continue). */
static int g_fail_next_malloc;
static void *f_malloc(void *u, size_t n) {
    (void)u;
    if (g_fail_next_malloc) { g_fail_next_malloc = 0; g_arm_failed++; return NULL; }
    return malloc(n);
}
static void *f_realloc(void *u, void *p, size_t o, size_t n) { (void)u; (void)o; return realloc(p, n); }
static void f_free(void *u, void *p, size_t n) { (void)u; (void)n; free(p); }
static KlAllocator g_alloc = { .malloc = f_malloc, .realloc = f_realloc, .free = f_free };

static void op_cancel(KlAsyncOp *op, void *ud) { (void)op; (void)ud; g_on_cancel++; }
static KlAsyncOp g_op2;
static int g_slot_flag_at_create = -1;   /* the slot's await_refused when the next reader is made */
static void cancel_op2_timer(void *ud) { (void)ud; kl_async_cancel(&g_srv, &g_op2); }
static void complete_op2_timer(void *ud) { (void)ud; kl_async_complete(&g_srv, &g_op2); }
static void op2_resume_bare_200(KlAsyncOp *op, void *ud) {
    (void)ud; g_on_resume++;
    kl_http_response_status(kl_http_conn_response(op->conn), 200);
}
/* A resume answers, and asks for the rest of the body (an application that reads on). */
static void op_resume(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    g_on_resume++;
    KlHttpResponse *res = kl_http_conn_response(kl_http_request_conn(g_req));
    if (g_case.await_only == 2) {             /* a deliberately selected 200, nothing else */
        if (res) kl_http_response_status(res, 200);
        return;
    }
    if (g_case.await_only == 3) return;       /* nothing at all */
    if (g_case.await_only) {
        kl_http_request_await_body(g_req);
        kl_http_request_resume_body(g_req);
        if (g_case.await_only >= 4) {         /* refused, then wait on more work */
            memset(&g_op2, 0, sizeof g_op2);
            g_op2.on_cancel = op_cancel;
            g_op2.on_resume = op2_resume_bare_200;
            if (kl_async_suspend(&g_srv, kl_http_request_conn(g_req), &g_op2) == 0)
                (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 20,
                                   g_case.await_only == 4 ? cancel_op2_timer : complete_op2_timer, NULL);
        }
        return;
    }
    if (g_case.async_error) {
        if (res) kl_http_response_json(res, 422, "\"async error answer\"", 20);
        return;
    }
    if (res) kl_http_response_json(res, 200, "\"resumed\"", 9);
    kl_http_request_await_body(g_req);
    kl_http_request_resume_body(g_req);
}
static void complete_timer(void *ud) { (void)ud; kl_async_complete(&g_srv, &g_op); }

static int try_suspend(void) {
    memset(&g_op, 0, sizeof g_op);
    g_op.on_cancel = op_cancel;
    g_op.on_resume = op_resume;
    int rc = kl_async_suspend(&g_srv, kl_http_request_conn(g_req), &g_op);
    if (rc == 0) (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 20, complete_timer, NULL);
    return rc;
}

static void answer(int status, const char *body) {
    KlHttpResponse *res = kl_http_conn_response(kl_http_request_conn(g_req));
    if (res) kl_http_response_json(res, status, body, strlen(body));
    kl_http_request_send_response(g_req);
}

/* What the application does in on_error: suspend to finish later, or answer itself. */
static void app_on_error(void) {
    if (g_destroys) g_any_after_destroy++;
    g_errors++;
    if (g_errors > 1) return;
    g_resumes_at_error = g_on_resume;
    if (g_case.on_err == ERR_SUSPEND) g_suspend_rc = try_suspend();
    else if (g_case.on_err == ERR_ANSWER) answer(400, "answered from on_error");
}

/* What it does in on_data, before (or instead of) the reader's own on_data. Returns -1 to refuse. */
static int app_on_data(void) {
    if (g_destroys) g_any_after_destroy++;
    if (g_errors) g_data_after_error++;
    g_datas++;
    if (g_case.on_data == DATA_REFUSE) return -1;
    if (g_case.on_data == DATA_ANSWER_REFUSE) { answer(413, "answered from on_data"); return -1; }
    if ((g_case.on_data == DATA_SUSPEND || g_case.on_data == DATA_SUSPEND_THEN_REFUSE) && g_datas == 1)
        g_suspend_rc = try_suspend();
    if (g_case.on_data == DATA_SUSPEND_THEN_REFUSE && g_datas > 1) return -1;
    return 0;
}
static void app_on_complete(void) {
    if (g_destroys) g_any_after_destroy++;
    if (g_errors) g_complete_after_error++;
    g_completes++;
}
static void app_destroy(void) {
    if (g_destroys) g_any_after_destroy++;
    g_destroys++;
}

/* ---- counting reader ---- */
static KlHttpBodyReader g_cr;
static int  cr_on_data(KlHttpBodyReader *s, const char *d, size_t n) { (void)s; (void)d; (void)n; return app_on_data(); }
static void cr_on_complete(KlHttpBodyReader *s) { (void)s; app_on_complete(); }
static void cr_on_error(KlHttpBodyReader *s) { (void)s; app_on_error(); }
static void cr_destroy(KlHttpBodyReader *s) { (void)s; app_destroy(); }

/* ---- the built-in readers, with the same behaviour on top ---- */
static int  (*g_in_on_data)(KlHttpBodyReader *, const char *, size_t);
static void (*g_in_on_complete)(KlHttpBodyReader *);
static void (*g_in_on_error)(KlHttpBodyReader *);
static void (*g_in_destroy)(KlHttpBodyReader *);
static int br_on_data(KlHttpBodyReader *s, const char *d, size_t n) {
    if (app_on_data() < 0) return -1;
    return g_in_on_data(s, d, n);
}
static void br_on_complete(KlHttpBodyReader *s) { app_on_complete(); g_in_on_complete(s); }
static void br_on_error(KlHttpBodyReader *s) {
    g_in_on_error(s);          /* the built-in reader's own on_error first */
    app_on_error();
}
static void br_destroy(KlHttpBodyReader *s) { app_destroy(); g_in_destroy(s); }

static KlHttpMultipartConfig g_mp_cfg;

static KlHttpBodyReader *make_reader(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    (void)ud;
    g_req = req;
    g_slot_flag_at_create = kl_http_request_conn(req)->await_refused;
    g_created++;
    KlHttpBodyReader *r;
    if (g_reader == RD_COUNT) {
        g_cr = (KlHttpBodyReader){ .on_data = cr_on_data, .on_complete = cr_on_complete,
                                   .on_error = cr_on_error, .destroy = cr_destroy };
        r = &g_cr;
    } else {
        g_mp_cfg.max_total_size = g_case.cap;
        r = (g_reader == RD_MP)
            ? kl_http_body_reader_multipart(alloc, req, &g_mp_cfg)
            : kl_http_body_reader_buffer(alloc, req, (void *)(g_case.cap ? g_case.cap : 4096));
        if (!r) return NULL;
        g_in_on_data = r->on_data;
        g_in_on_complete = r->on_complete;
        g_in_on_error = r->on_error;
        g_in_destroy = r->destroy;
        r->on_data = br_on_data;
        r->on_complete = br_on_complete;
        r->on_error = br_on_error;
        r->destroy = br_destroy;
    }
    if (g_case.arm == ARM_HEAD_COPY) g_fail_next_malloc = 1;
    if (g_case.arm == ARM_CONTINUE) { mock_tls_write_fail = 1; g_arm_failed++; }
    return r;
}

/* The handler parks on the body (both route kinds). */
static void handle_await(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)res; (void)ctx;
    kl_http_request_await_body(req);
}

static int server_start(void) {
    g_created = g_datas = g_completes = g_errors = g_destroys = 0;
    g_resumes_at_error = -1;
    g_data_after_error = g_complete_after_error = g_any_after_destroy = 0;
    g_suspend_rc = 99;
    g_on_resume = g_on_cancel = g_arm_failed = 0;
    g_fail_next_malloc = 0;
    mock_tls_write_fail = 0;
    memset(&g_mp_cfg, 0, sizeof g_mp_cfg);
    memset(g_resp, 0, sizeof g_resp);
    KlTlsConfig tc = { .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .max_connections = g_case.one_slot ? 1 : 4, .alloc = &g_alloc,
                               .tls = g_case.tls ? &tc : NULL,
                               .read_timeout_ms = 2000, .body_timeout_ms = 2000 };
    if (kl_http_server_init(&g_srv, &cfg) < 0) return -1;
    g_completion = (kl_event_caps(&g_srv.ev.loop) & KL_EVENT_CAP_COMPLETION) != 0;
    if (g_case.route == RT_ASYNC)
        kl_http_server_route_streaming_async(&g_srv, "POST", "/b", handle_await, NULL, make_reader);
    else
        kl_http_server_route_streaming(&g_srv, "POST", "/b", handle_await, NULL, make_reader);
    kl_plat_thread_create(&g_tid, server_thread_fn, &g_srv);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&g_srv) == 0; i++) kl_test_sleep_ms(10);
    return kl_http_server_bound_port(&g_srv);
}

static int send_all(KlSocketHandle fd, const char *p) {
    size_t n = strlen(p);
    while (n > 0) {
        long w = kl_test_sockwrite(fd, p, n);
        if (w <= 0) return -1;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static void read_to_close(KlSocketHandle fd, int ms) {
    size_t got = 0;
    kl_test_set_rcvtimeo(fd, 100);
    for (int waited = 0; waited < ms; waited += 100) {
        char buf[512];
        long r = kl_test_sockread(fd, buf, sizeof buf);
        if (r == 0) return;
        if (r > 0) {
            size_t take = (size_t)r;
            if (take > sizeof g_resp - 1 - got) take = sizeof g_resp - 1 - got;
            memcpy(g_resp + got, buf, take);
            got += take;
        }
    }
}

/* Runs one case to the server's end; the caller asserts on the counters. */
static int run_case(const Case *c, int reader) {
    g_case = *c;
    g_reader = reader;
    int port = server_start();
    if (port <= 0) return -1;
    KlSocketHandle fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) return -1;
    char first[512];
    snprintf(first, sizeof first, "%s%s", c->head, c->with_head ? c->with_head : "");
    (void)send_all(fd, first);
    kl_test_sleep_ms(50);
    if (c->later) {
        (void)send_all(fd, c->later);
        kl_test_sleep_ms(50);
    }
    kl_test_sleep_ms(100);   /* the on_error, its suspend, the 20 ms resume and its await */
    if (c->after) (void)send_all(fd, c->after);
    kl_test_sleep_ms(150);
#if defined(_WIN32)
    (void)shutdown(fd, SD_SEND);
#else
    (void)shutdown(fd, SHUT_WR);
#endif
    read_to_close(fd, 2000);
    kl_test_closesock(fd);
    kl_test_sleep_ms(100);
    kl_http_server_stop(&g_srv);
    kl_plat_thread_join(&g_tid);
    kl_http_server_free(&g_srv);
    mock_tls_write_fail = 0;
    printf("  [reader %d] data=%d complete=%d on_error=%d destroy=%d data_after_error=%d "
           "complete_after_error=%d after_destroy=%d suspend_rc=%d on_resume=%d on_cancel=%d "
           "armed=%d\n", reader, g_datas, g_completes, g_errors, g_destroys, g_data_after_error,
           g_complete_after_error, g_any_after_destroy, g_suspend_rc, g_on_resume, g_on_cancel,
           g_arm_failed);
    return 0;
}

/* The reader's terminal contract: one on_error, one destroy, nothing after either. */
#define EXPECT_ONE_ON_ERROR()                       \
    do {                                            \
        EXPECT_EQ(1, g_created);                    \
        EXPECT_EQ(1, g_errors);                     \
        EXPECT_EQ(0, g_completes);                  \
        EXPECT_EQ(1, g_destroys);                   \
        EXPECT_EQ(0, g_data_after_error);           \
        EXPECT_EQ(0, g_complete_after_error);       \
        EXPECT_EQ(0, g_any_after_destroy);          \
    } while (0)

/* ...and the suspension made from that on_error was accepted (3.6.0): one on_resume, and its answer
 * (built before its await, which reads nothing) reaches the client. */
#define EXPECT_SUSPEND_ANSWERED()                   \
    do {                                            \
        EXPECT_EQ(0, g_suspend_rc);                 \
        EXPECT_EQ(1, g_on_resume);                  \
        EXPECT_EQ(0, g_on_cancel);                  \
        EXPECT_TRUE(strstr(g_resp, " 200 ") != NULL);   \
        EXPECT_TRUE(strstr(g_resp, "resumed") != NULL); \
    } while (0)

static const char *reader_name(int r) { return r == RD_COUNT ? "count" : r == RD_BUF ? "buf" : "multipart"; }

/* A body the reader refuses: the counting reader returns -1, the built-in ones hit their cap. */
static void refuse_with_cap(int reader, Case *c) {
    if (reader == RD_COUNT) c->on_data = DATA_REFUSE;
    else c->cap = 8;
}

#define FOR_EACH_READER for (int rd = RD_COUNT; rd <= RD_MP; rd++)

/* A chunked framing error in a read after the head's (the body phase). */
UTEST(body_error, framing_error_in_body_read) {
    FOR_EACH_READER {
        printf(" %s\n", reader_name(rd));
        Case c = { .route = RT_ASYNC, .on_err = ERR_SUSPEND, .head = CHUNKED_HEAD,
                   .later = GOOD_CHUNK BAD_CHUNK, .after = MORE_BAD };
        ASSERT_EQ(0, run_case(&c, rd));
        EXPECT_ONE_ON_ERROR();
        EXPECT_SUSPEND_ANSWERED();
        EXPECT_EQ(1, g_datas);
    }
}

/* A chunked framing error in the bytes read with the head. */
UTEST(body_error, framing_error_with_head) {
    FOR_EACH_READER {
        printf(" %s\n", reader_name(rd));
        Case c = { .route = RT_ASYNC, .on_err = ERR_SUSPEND, .head = CHUNKED_HEAD,
                   .with_head = GOOD_CHUNK BAD_CHUNK, .after = MORE_BAD };
        ASSERT_EQ(0, run_case(&c, rd));
        EXPECT_ONE_ON_ERROR();
        EXPECT_SUSPEND_ANSWERED();
        EXPECT_EQ(1, g_datas);
    }
}

/* A Content-Length body the reader refuses (on_data -1), in a read after the head's. The built-in
 * readers refuse it at their cap: KlHttpBufReader's max_size, the multipart max_total_size. */
UTEST(body_error, refused_in_body_read) {
    FOR_EACH_READER {
        printf(" %s\n", reader_name(rd));
        Case c = { .route = RT_ASYNC, .on_err = ERR_SUSPEND, .head = CL_HEAD,
                   .later = CL_PART, .after = CL_PART };
        refuse_with_cap(rd, &c);
        ASSERT_EQ(0, run_case(&c, rd));
        EXPECT_ONE_ON_ERROR();
        EXPECT_SUSPEND_ANSWERED();
    }
}

/* The same, with the refused bytes read with the head. */
UTEST(body_error, refused_with_head) {
    FOR_EACH_READER {
        printf(" %s\n", reader_name(rd));
        Case c = { .route = RT_ASYNC, .on_err = ERR_SUSPEND, .head = CL_HEAD,
                   .with_head = CL_PART, .after = CL_PART };
        refuse_with_cap(rd, &c);
        ASSERT_EQ(0, run_case(&c, rd));
        EXPECT_ONE_ON_ERROR();
        EXPECT_SUSPEND_ANSWERED();
    }
}

/* The copy of the head (kept while the body reuses the read buffer) cannot be allocated: before a
 * streaming-async handler runs, and after a streaming handler parked. The body itself is good. */
UTEST(body_error, head_copy_failed_streaming_async) {
    FOR_EACH_READER {
        printf(" %s\n", reader_name(rd));
        Case c = { .route = RT_ASYNC, .on_err = ERR_SUSPEND, .arm = ARM_HEAD_COPY,
                   .head = CHUNKED_HEAD, .after = REST_OK };
        ASSERT_EQ(0, run_case(&c, rd));
        EXPECT_EQ(1, g_arm_failed);
        EXPECT_ONE_ON_ERROR();
        /* No handler has run: the request is not being handled yet, so on_error cannot suspend it
         * (kl_async_suspend, 3.6.2). It is refused, changes nothing, and the server answers 500. */
        EXPECT_EQ(-1, g_suspend_rc);
        EXPECT_EQ(0, g_on_resume);
        EXPECT_EQ(0, g_on_cancel);
        EXPECT_EQ(0, g_datas);
        EXPECT_TRUE(strstr(g_resp, " 500 ") != NULL);
    }
}

UTEST(body_error, head_copy_failed_streaming) {
    FOR_EACH_READER {
        printf(" %s\n", reader_name(rd));
        Case c = { .route = RT_STREAMING, .on_err = ERR_SUSPEND, .arm = ARM_HEAD_COPY,
                   .head = CHUNKED_HEAD, .after = REST_OK };
        ASSERT_EQ(0, run_case(&c, rd));
        EXPECT_EQ(1, g_arm_failed);
        EXPECT_ONE_ON_ERROR();
        EXPECT_SUSPEND_ANSWERED();
        EXPECT_EQ(0, g_datas);
        EXPECT_TRUE(strstr(g_resp, " 500 ") == NULL);   /* no 500 written under the answer */
    }
}

/* The 100 Continue cannot be written (the TLS engine's writes fail): the connection cannot carry an
 * answer any more, so a suspension made from on_error ends with on_cancel. Readiness loops write it in
 * the dispatch; a completion loop queues it, so there it does not fail and the case does not apply. */
UTEST(body_error, continue_failed) {
    FOR_EACH_READER {
        printf(" %s\n", reader_name(rd));
        Case c = { .route = RT_ASYNC, .on_err = ERR_SUSPEND, .arm = ARM_CONTINUE, .tls = 1,
                   .head = "POST /b HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n"
                           "Content-Type: multipart/form-data; boundary=XyZ\r\n"
                           "Expect: 100-continue\r\n\r\n",
                   .after = REST_OK };
        ASSERT_EQ(0, run_case(&c, rd));
        if (g_completion) {
            printf("  completion loop: the 100 Continue is queued, not written here; skipped\n");
            continue;
        }
        EXPECT_ONE_ON_ERROR();
        /* Before any handler runs the request is not being handled: the suspension is refused
         * (3.6.2), and the connection, which cannot carry a response any more, is closed. */
        EXPECT_EQ(-1, g_suspend_rc);
        EXPECT_EQ(0, g_on_resume);
        EXPECT_EQ(0, g_on_cancel);
        EXPECT_EQ(0, g_datas);
    }
}

/* on_data suspended the request, and a framing error follows in the same read. The rest of that
 * read is held while the request is suspended (no callback runs), so the error is found only when the
 * resume awaits the body and the held bytes are fed: on_error comes after on_resume. The resume
 * built a 200 but asked for more of the body, which then failed: the request is answered as any body
 * error found while reading is, 413 (on_error does not answer here), and the built 200 is not sent.
 * (Up to the 3.6.2 correction on_error came while the request was suspended, the await was refused
 * and the 200 was sent.) */
UTEST(body_error, suspended_by_on_data_then_framing_error) {
    FOR_EACH_READER {
        printf(" %s\n", reader_name(rd));
        Case c = { .route = RT_ASYNC, .on_err = ERR_NOTHING, .on_data = DATA_SUSPEND,
                   .head = CHUNKED_HEAD, .later = GOOD_CHUNK BAD_CHUNK, .after = MORE_BAD };
        ASSERT_EQ(0, run_case(&c, rd));
        EXPECT_ONE_ON_ERROR();
        EXPECT_EQ(0, g_suspend_rc);       /* on_data's suspension, before the error */
        EXPECT_EQ(1, g_on_resume);
        EXPECT_EQ(1, g_resumes_at_error); /* the error is found after the resume, not while suspended */
        EXPECT_EQ(0, g_on_cancel);
        EXPECT_TRUE(strstr(g_resp, " 413 ") != NULL);
        EXPECT_TRUE(strstr(g_resp, "resumed") == NULL);
    }
}

/* A parked handler resumed from that on_error may still answer (http_router.h, streaming-async
 * routes): its kl_http_request_send_response stands over the server's 413, and the body is still read
 * no further. */
UTEST(body_error, answer_from_on_error_stands) {
    FOR_EACH_READER {
        printf(" %s\n", reader_name(rd));
        Case c = { .route = RT_ASYNC, .on_err = ERR_ANSWER, .head = CHUNKED_HEAD,
                   .later = GOOD_CHUNK BAD_CHUNK, .after = MORE_BAD };
        ASSERT_EQ(0, run_case(&c, rd));
        EXPECT_ONE_ON_ERROR();
        EXPECT_TRUE(strstr(g_resp, " 400 ") != NULL);
        EXPECT_TRUE(strstr(g_resp, "answered from on_error") != NULL);
    }
}

/* An answer on_data selected before it refused the body still stands. */
UTEST(body_error, answer_from_on_data_stands) {
    for (int later = 0; later <= 1; later++) {
        Case c = { .route = RT_ASYNC, .on_err = ERR_NOTHING, .on_data = DATA_ANSWER_REFUSE,
                   .head = CL_HEAD, .with_head = later ? NULL : CL_PART,
                   .later = later ? CL_PART : NULL, .after = CL_PART };
        ASSERT_EQ(0, run_case(&c, RD_COUNT));
        EXPECT_ONE_ON_ERROR();
        EXPECT_TRUE(strstr(g_resp, " 413 ") != NULL);
        EXPECT_TRUE(strstr(g_resp, "answered from on_data") != NULL);
    }
}

/* An asynchronous error answer: on_error suspends, and the resume answers with an error status of
 * its own (and does not ask for the body). */
UTEST(body_error, async_error_answer) {
    FOR_EACH_READER {
        printf(" %s\n", reader_name(rd));
        Case c = { .route = RT_ASYNC, .on_err = ERR_SUSPEND, .async_error = 1, .head = CHUNKED_HEAD,
                   .later = GOOD_CHUNK BAD_CHUNK, .after = MORE_BAD };
        ASSERT_EQ(0, run_case(&c, rd));
        EXPECT_ONE_ON_ERROR();
        EXPECT_EQ(0, g_suspend_rc);
        EXPECT_EQ(1, g_on_resume);
        EXPECT_EQ(0, g_on_cancel);
        EXPECT_TRUE(strstr(g_resp, " 422 ") != NULL);
        EXPECT_TRUE(strstr(g_resp, "async error answer") != NULL);
        EXPECT_TRUE(strstr(g_resp, " 413 ") == NULL);
    }
}

/* on_data suspended on the first chunk; the rest of the same read breaks the framing, or the next
 * on_data refuses it. That rest is held while the request is suspended, so the refusal is found only
 * when the resume, which builds no answer and only asks for the body, has its await feed the held
 * bytes: on_error comes after on_resume, and the request is answered with the refusal's own status
 * (413) by the body read that found it, never with an empty 200. (Up to the 3.6.2 correction the
 * refusal came while the request was suspended, the await was refused, and the 413 came from the
 * resume's fallback for a refused body.) */
UTEST(body_error, refused_while_suspended_resume_without_answer_gets_413) {
    for (int refuse = 0; refuse <= 1; refuse++) {
        printf(" %s\n", refuse ? "on_data refuses" : "framing error");
        Case c = { .route = RT_ASYNC, .on_err = ERR_NOTHING,
                   .on_data = refuse ? DATA_SUSPEND_THEN_REFUSE : DATA_SUSPEND, .await_only = 1,
                   .head = CHUNKED_HEAD, .later = refuse ? GOOD_CHUNK GOOD_CHUNK : GOOD_CHUNK BAD_CHUNK,
                   .after = MORE_BAD };
        ASSERT_EQ(0, run_case(&c, RD_COUNT));
        EXPECT_ONE_ON_ERROR();
        EXPECT_EQ(0, g_suspend_rc);
        EXPECT_EQ(1, g_on_resume);
        EXPECT_EQ(1, g_resumes_at_error); /* found when the resume's await feeds the held bytes */
        EXPECT_EQ(0, g_on_cancel);
        EXPECT_TRUE(strstr(g_resp, " 413 ") != NULL);
        EXPECT_TRUE(strstr(g_resp, " 200 ") == NULL);
    }
}

/* The same where on_error suspends: a resume that builds no answer gets the refusal's status; one that
 * builds its own (async_error_answer, the 422) keeps it. */
UTEST(body_error, error_suspension_resume_without_answer_gets_413) {
    FOR_EACH_READER {
        printf(" %s\n", reader_name(rd));
        Case c = { .route = RT_ASYNC, .on_err = ERR_SUSPEND, .await_only = 1, .head = CHUNKED_HEAD,
                   .later = GOOD_CHUNK BAD_CHUNK, .after = MORE_BAD };
        ASSERT_EQ(0, run_case(&c, rd));
        EXPECT_ONE_ON_ERROR();
        EXPECT_EQ(0, g_suspend_rc);
        EXPECT_EQ(1, g_on_resume);
        EXPECT_TRUE(strstr(g_resp, " 413 ") != NULL);
        EXPECT_TRUE(strstr(g_resp, " 200 ") == NULL);
    }
}

static KlSocketHandle connect_port(int port) {
    KlSocketHandle fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) return (KlSocketHandle)-1;
    return fd;
}

static void client_send_and_close(KlSocketHandle fd, const char *req) {
    (void)send_all(fd, req);
    kl_test_sleep_ms(150);
#if defined(_WIN32)
    (void)shutdown(fd, SD_SEND);
#else
    (void)shutdown(fd, SHUT_WR);
#endif
    read_to_close(fd, 2500);
    kl_test_closesock(fd);
    kl_test_sleep_ms(150);
}

/* A body refused on one connection says nothing about the next connection in the same slot (the server
 * has one): that request's handler awaits its body, and the reader gets the body whole. */
UTEST(body_error, next_connection_in_slot_reads_its_body) {
    Case c = { .route = RT_ASYNC, .on_err = ERR_NOTHING, .on_data = DATA_REFUSE, .one_slot = 1,
               .head = CL_HEAD };
    g_case = c;
    g_reader = RD_COUNT;
    int port = server_start();
    ASSERT_GT(port, 0);
    KlSocketHandle fd = connect_port(port);
    ASSERT_TRUE(fd != (KlSocketHandle)-1);
    client_send_and_close(fd, CL_HEAD CL_PART);
    int first_errors = g_errors, first_destroys = g_destroys;

    g_case.on_data = DATA_ACCEPT;
    g_created = g_datas = g_completes = g_errors = g_destroys = 0;
    g_resumes_at_error = -1;
    g_data_after_error = g_complete_after_error = g_any_after_destroy = 0;
    memset(g_resp, 0, sizeof g_resp);
    fd = connect_port(port);
    ASSERT_TRUE(fd != (KlSocketHandle)-1);
    client_send_and_close(fd, CL_HEAD CL_PART CL_PART CL_PART CL_PART);
    kl_http_server_stop(&g_srv);
    kl_plat_thread_join(&g_tid);
    kl_http_server_free(&g_srv);
    printf("  first: on_error=%d destroy=%d; next: created=%d data=%d complete=%d on_error=%d\n",
           first_errors, first_destroys, g_created, g_datas, g_completes, g_errors);
    EXPECT_EQ(1, first_errors);
    EXPECT_EQ(1, first_destroys);
    EXPECT_EQ(1, g_created);
    EXPECT_GE(g_datas, 1);
    EXPECT_EQ(1, g_completes);         /* the await worked: all 64 bytes reached the reader */
    EXPECT_EQ(0, g_errors);
}

/* A resume that only selects status 200 (kl_http_response_status) and does not ask for the body keeps
 * that 200: it is the application's answer. */
UTEST(body_error, error_suspension_resume_with_bare_200_keeps_it) {
    Case c = { .route = RT_ASYNC, .on_err = ERR_SUSPEND, .await_only = 2, .head = CHUNKED_HEAD,
               .later = GOOD_CHUNK BAD_CHUNK, .after = MORE_BAD };
    ASSERT_EQ(0, run_case(&c, RD_COUNT));
    EXPECT_ONE_ON_ERROR();
    EXPECT_EQ(1, g_on_resume);
    EXPECT_TRUE(strstr(g_resp, " 200 ") != NULL);
    EXPECT_TRUE(strstr(g_resp, " 413 ") == NULL);
}

/* The refused ask belongs to the resume that made it: a later resume of the same request that selects
 * only status 200 keeps it. */
UTEST(body_error, a_later_resume_with_bare_200_keeps_it) {
    Case c = { .route = RT_ASYNC, .on_err = ERR_SUSPEND, .await_only = 5, .head = CHUNKED_HEAD,
               .later = GOOD_CHUNK BAD_CHUNK, .after = MORE_BAD };
    ASSERT_EQ(0, run_case(&c, RD_COUNT));
    EXPECT_ONE_ON_ERROR();
    EXPECT_EQ(2, g_on_resume);
    EXPECT_TRUE(strstr(g_resp, " 200 ") != NULL);
    EXPECT_TRUE(strstr(g_resp, " 413 ") == NULL);
}

/* A resume that does nothing at all is sent as on 3.6.1: the response as initialised (200). */
UTEST(body_error, error_suspension_resume_doing_nothing_as_before) {
    Case c = { .route = RT_ASYNC, .on_err = ERR_SUSPEND, .await_only = 3, .head = CHUNKED_HEAD,
               .later = GOOD_CHUNK BAD_CHUNK, .after = MORE_BAD };
    ASSERT_EQ(0, run_case(&c, RD_COUNT));
    EXPECT_ONE_ON_ERROR();
    EXPECT_EQ(1, g_on_resume);
    EXPECT_TRUE(strstr(g_resp, " 200 ") != NULL);
    EXPECT_TRUE(strstr(g_resp, " 413 ") == NULL);
}

/* The copy of the head failed on a streaming route (after its handler parked): a resume that only
 * asks for the body gets the server's own 500. */
UTEST(body_error, head_copy_failed_resume_without_answer_gets_500) {
    Case c = { .route = RT_STREAMING, .on_err = ERR_SUSPEND, .await_only = 1, .arm = ARM_HEAD_COPY,
               .head = CHUNKED_HEAD, .with_head = GOOD_CHUNK, .after = REST_OK };
    ASSERT_EQ(0, run_case(&c, RD_COUNT));
    EXPECT_EQ(1, g_arm_failed);
    EXPECT_ONE_ON_ERROR();
    EXPECT_EQ(0, g_suspend_rc);
    EXPECT_EQ(1, g_on_resume);
    EXPECT_TRUE(strstr(g_resp, " 500 ") != NULL);
    EXPECT_TRUE(strstr(g_resp, " 200 ") == NULL);
}

/* The mark a refused ask leaves is the request's: a resume that is refused and then waits on more work
 * that is cancelled leaves it set on a closed connection, and the next connection in the slot starts
 * clear. */
UTEST(body_error, refused_ask_is_cleared_by_cancellation_and_slot_reuse) {
    Case c = { .route = RT_ASYNC, .on_err = ERR_SUSPEND, .await_only = 4, .one_slot = 1,
               .head = CHUNKED_HEAD };
    g_case = c;
    g_reader = RD_COUNT;
    int port = server_start();
    ASSERT_GT(port, 0);
    KlSocketHandle fd = connect_port(port);
    ASSERT_TRUE(fd != (KlSocketHandle)-1);
    (void)send_all(fd, CHUNKED_HEAD);
    kl_test_sleep_ms(50);
    (void)send_all(fd, GOOD_CHUNK BAD_CHUNK);
    kl_test_sleep_ms(200);                    /* the error, its suspension, the resume, the cancel */
    read_to_close(fd, 1500);
    kl_test_closesock(fd);
    kl_test_sleep_ms(100);
    int first_resumes = g_on_resume, first_cancels = g_on_cancel;

    g_case.on_err = ERR_NOTHING;
    g_case.await_only = 0;
    g_slot_flag_at_create = -1;
    fd = connect_port(port);
    ASSERT_TRUE(fd != (KlSocketHandle)-1);
    client_send_and_close(fd, CL_HEAD CL_PART CL_PART CL_PART CL_PART);
    kl_http_server_stop(&g_srv);
    kl_plat_thread_join(&g_tid);
    kl_http_server_free(&g_srv);
    EXPECT_EQ(1, first_resumes);
    EXPECT_EQ(1, first_cancels);              /* the second op was cancelled */
    EXPECT_EQ(0, g_slot_flag_at_create);      /* the slot's next request starts with no refused ask */
}

UTEST_MAIN()
