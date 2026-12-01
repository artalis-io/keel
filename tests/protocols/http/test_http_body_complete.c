/*
 * test_http_body_complete.c: once a request's body is complete, nothing more of the connection's
 * input is that request's.
 *
 * A streaming route's reader gets on_complete without answering, and the connection waits in the
 * body phase for the application's answer. Input that comes next (a pipelined request, held by the
 * TLS engine or still on the socket, or the client's end of input) must not be read into the
 * finished request: the reader gets nothing after on_complete but its destroy. The input stays where
 * it is until the answer is out, and then a kept-alive connection serves it.
 * Bytes read in the same read as the body's end are taken off the connection already: that request
 * is not served, the answer says Connection: close (docs/contracts/streaming.md).
 *
 * TLS is the mock (mock_tls.h), which returns at most UNIT bytes per read: the head, the body and
 * the next request are laid out on UNIT boundaries, so a read ends exactly where a case needs it to.
 * Every case runs the server to its end and frees it before it asserts anything.
 */
#include "utest.h"
#include <keel/keel.h>
#include <keel/async.h>
#include <keel/timer.h>
#include "net_compat.h"
#include "atomic_flags.h"
#include "platform_thread.h"
#include "mock_tls.h"
#include "event_caps.h"
#include <string.h>
#include <stdio.h>
#include <time.h>

#define UNIT 256
#define ANSWER_MS 200
#define STALL_TIMEOUT_MS 800

enum { F_CL, F_CHUNKED };
enum { N_NONE, N_GET, N_CRLF, N_FIN, N_RESET };
enum { W_WITH_HEAD, W_LATER };                 /* the body ends in the read of the head / a later read */
enum { G_TOGETHER, G_AFTER, G_SAME_READ };     /* the next input: sent with the body / once it is
                                                * complete / with it, in the body's own last read */
enum { A_TIMER, A_SUSPEND, A_INLINE, A_NEVER, A_RESUME_THEN_TIMER, A_AWAIT_AGAIN,
       A_RESUME_INSIDE };
enum { R_ASYNC, R_STREAMING };
typedef struct {
    int tls, framing, next, where, when, answer, route, pause, close, http10;
} Case;

typedef struct {
    int datas, completes, errors, destroys, after_complete;
    size_t bytes;
    int handler, next_handler;                 /* runs of the two routes */
    int suspend_rc, complete_rc;
    int ok200, r1, r2, n408, close_hdr, eof;
    int cpu_ms;
    int released;                              /* the slot was released soon after the client left */
    int setup;
} Result;

static KlHttpServer g_srv;
static KlAsyncOp g_op;
static KlAsyncToken g_tok;
static const Case *g_c;
static Result g_r;
static const KlHttpRequest *g_req;
static KlHttpConn *g_conn;
static int g_complete;                         /* atomic: on_complete ran */
static int g_answered;                         /* atomic: the answering callback ran */
static int g_destroyed;                        /* atomic: the reader was destroyed */
static KlHttpBodyReader g_reader;

static void server_thread(void *arg) { (void)arg; (void)kl_http_server_run(&g_srv); }

static void build_answer(KlHttpConn *c) {
    kl_http_response_json(kl_http_conn_response(c), 200, "{\"r\":1}", 7);
}
static void answer_timer(void *ud);
static int g_awaited;
static void op_resume(KlAsyncOp *op, void *ud) {
    (void)ud;
    if (g_c->answer == A_AWAIT_AGAIN && !g_awaited) {   /* asks for more of a body that is complete */
        g_awaited = 1;
        (void)kl_http_request_await_body(g_req);
        (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), ANSWER_MS, answer_timer, NULL);
        return;
    }
    build_answer(op->conn);
}
static void resume_timer(void *ud) {
    (void)ud;
    if (g_r.destroys == 0) kl_http_request_resume_body(g_req);
}
static void suspend_now(void) {
    memset(&g_op, 0, sizeof g_op);
    g_op.on_resume = op_resume;
    g_r.suspend_rc = kl_async_suspend(&g_srv, g_conn, &g_op, &g_tok);
}
static void answer_timer(void *ud) {
    (void)ud;
    if (g_r.destroys == 0) {                   /* not if the connection already ended */
        if (g_c->answer != A_SUSPEND && !(g_c->answer == A_AWAIT_AGAIN && !g_awaited)) suspend_now();
        const int again = g_c->answer == A_AWAIT_AGAIN && !g_awaited;
        g_r.complete_rc = kl_async_complete(&g_srv, g_tok);
        if (again) return;
    }
    T_STORE(g_answered, 1);
}

static int rd_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    (void)self; (void)d;
    if (g_r.completes) g_r.after_complete++;
    g_r.datas++;
    g_r.bytes += n;
    if (g_c->pause) kl_http_request_pause_body(g_req);
    return 0;
}
static void rd_on_complete(KlHttpBodyReader *self) {
    (void)self;
    if (g_r.completes) g_r.after_complete++;
    if (g_r.completes++) return;
    if (g_c->answer == A_INLINE) {
        build_answer(g_conn);
        (void)kl_http_request_send_response(g_req);
    } else if (g_c->answer != A_NEVER) {
        if (g_c->answer == A_SUSPEND || g_c->answer == A_AWAIT_AGAIN) suspend_now();
        if (g_c->answer == A_RESUME_INSIDE) kl_http_request_resume_body(g_req);
        if (g_c->answer == A_RESUME_THEN_TIMER)
            (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), ANSWER_MS / 4, resume_timer, NULL);
        (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), ANSWER_MS, answer_timer, NULL);
    }
    T_STORE(g_complete, 1);
}
static void rd_on_error(KlHttpBodyReader *self) {
    (void)self;
    if (g_r.completes) g_r.after_complete++;
    g_r.errors++;
}
static void rd_destroy(KlHttpBodyReader *self) {
    (void)self;
    g_r.destroys++;
    T_STORE(g_destroyed, 1);
}
static KlHttpBodyReader *rd_factory(KlAllocator *a, const KlHttpRequest *req, void *ud) {
    (void)a; (void)ud;
    g_req = req;
    g_conn = kl_http_request_conn(req);
    g_reader = (KlHttpBodyReader){ .on_data = rd_on_data, .on_complete = rd_on_complete,
                                   .on_error = rd_on_error, .destroy = rd_destroy };
    return &g_reader;
}
static void up_handler(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    g_r.handler++;
    (void)kl_http_request_await_body(req);
}

static void next_handler(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    g_r.next_handler++;
    kl_http_response_json(res, 200, "{\"r\":2}", 7);
}

static KlSocketHandle dial(int port) {
    KlSocketHandle fd = (KlSocketHandle)socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) {
        kl_test_closesock(fd);
        return KL_INVALID_SOCKET;
    }
    return fd;
}

/* The first request into `m`: a head of exactly UNIT bytes and a body of exactly UNIT wire bytes. */
static size_t make_first(const Case *c, char *m) {
    char h[UNIT + 1];
    int n = snprintf(h, sizeof h, "POST /up HTTP/1.%d\r\nHost: x\r\n%s%sX-Pad: ", c->http10 ? 0 : 1,
                     c->framing == F_CL ? "Content-Length: 256\r\n" : "Transfer-Encoding: chunked\r\n",
                     c->close ? "Connection: close\r\n" : c->http10 ? "Connection: keep-alive\r\n" : "");
    memcpy(m, h, (size_t)n);
    memset(m + n, 'p', (size_t)(UNIT - 4 - n));
    memcpy(m + UNIT - 4, "\r\n\r\n", 4);
    char *b = m + UNIT;
    if (c->framing == F_CL) {
        memset(b, 'b', UNIT);
    } else {                                   /* "f5\r\n" 245 bytes "\r\n0\r\n\r\n": 4 + 245 + 7 */
        memcpy(b, "f5\r\n", 4);
        memset(b + 4, 'b', 245);
        memcpy(b + 249, "\r\n0\r\n\r\n", 7);
    }
    return 2 * UNIT;
}
static size_t make_next(int kind, char *m) {
    switch (kind) {
    case N_GET: {
        static const char s[] = "GET /next HTTP/1.1\r\nHost: x\r\n\r\n";
        memcpy(m, s, sizeof s - 1);
        return sizeof s - 1;
    }
    case N_CRLF:
        memcpy(m, "\r\n", 2);
        return 2;
    default:
        return 0;
    }
}

/* CPU time of the process (clock() is wall time on Windows). */
static int cpu_ms(void) {
#ifdef _WIN32
    FILETIME cr, ex, k, u;
    if (!GetProcessTimes(GetCurrentProcess(), &cr, &ex, &k, &u)) return 0;
    return (int)(((((unsigned long long)k.dwHighDateTime << 32) | k.dwLowDateTime) +
                  (((unsigned long long)u.dwHighDateTime << 32) | u.dwLowDateTime)) / 10000);
#else
    return (int)((double)clock() * 1000.0 / CLOCKS_PER_SEC);
#endif
}

static int wait_flag(int *f, int ms) {
    for (int i = 0; i < ms / 5; i++) {
        if (T_LOAD(*f)) return 1;
        kl_test_sleep_ms(5);
    }
    return 0;
}

static int count_of(const char *hay, const char *needle) {
    int n = 0;
    for (const char *p = hay; (p = strstr(p, needle)) != NULL; p += strlen(needle)) n++;
    return n;
}

static Result run_case(Case c) {
    char msg[4 * UNIT], in[8192];
    size_t got = 0;
    memset(&g_r, 0, sizeof g_r);
    g_r.suspend_rc = g_r.complete_rc = -99;
    g_c = &c;
    g_req = NULL;
    g_conn = NULL;
    T_STORE(g_complete, 0);
    T_STORE(g_answered, 0);
    T_STORE(g_destroyed, 0);
    g_awaited = 0;
    memset(&g_tok, 0, sizeof g_tok);

    size_t first = make_first(&c, msg);
    size_t nnext = make_next(c.next, msg + first);
    size_t together = c.when == G_AFTER ? first : first + nnext;
    KlTlsConfig tc = { .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4,
                               .tls = c.tls ? &tc : NULL };
    cfg.read_timeout_ms = cfg.body_timeout_ms = c.answer == A_NEVER ? STALL_TIMEOUT_MS : 20000;
    cfg.reject_drain_timeout_ms = 20000;       /* a drain ends by what the client does, not by time */
    /* Plaintext reads what is there; TLS at most this much at a time. */
    size_t unit = c.when == G_SAME_READ ? 4 * UNIT : c.where == W_WITH_HEAD ? 2 * UNIT : UNIT;
    if (c.when == G_SAME_READ && c.where == W_LATER) unit = UNIT + UNIT / 2;   /* head+half, half+next */
    mock_tls_read_max = mock_tls_sock_serve_max = unit;
    T_STORE(mock_tls_split_record, c.tls ? (int)together : 0);

    if (kl_http_server_init(&g_srv, &cfg) != 0) return g_r;
    int routes = c.route == R_ASYNC
        ? kl_http_server_route_streaming_async(&g_srv, "POST", "/up", up_handler, NULL, rd_factory)
        : kl_http_server_route_streaming(&g_srv, "POST", "/up", up_handler, NULL, rd_factory);
    routes |= kl_http_server_route(&g_srv, "GET", "/next", next_handler, NULL, NULL);
    KlPlatThread tid;
    if (routes != 0 || kl_plat_thread_create(&tid, server_thread, NULL) != 0) {
        kl_http_server_free(&g_srv);
        return g_r;
    }
    for (int i = 0; i < 400 && kl_http_server_bound_port(&g_srv) <= 0; i++) kl_test_sleep_ms(5);
    KlSocketHandle fd = dial(kl_http_server_bound_port(&g_srv));
    if (kl_handle_valid(fd)) {
        g_r.setup = 1;
        if (!c.tls && c.where == W_LATER) {    /* the head alone, then the rest */
            size_t cut = c.when == G_SAME_READ ? UNIT + UNIT / 2 : UNIT;
            (void)kl_test_sockwrite(fd, msg, cut);
            kl_test_sleep_ms(60);
            (void)kl_test_sockwrite(fd, msg + cut, together - cut);
        } else {
            (void)kl_test_sockwrite(fd, msg, together);
        }
        (void)wait_flag(&g_complete, 2000);
        if (c.when == G_AFTER && nnext) (void)kl_test_sockwrite(fd, msg + first, nnext);
        if (c.next == N_FIN) {
#ifdef _WIN32
            (void)shutdown(fd, SD_SEND);
#else
            (void)shutdown(fd, SHUT_WR);
#endif
        }
        if (c.next == N_RESET) {
            struct linger lg = { 1, 0 };
            (void)kl_test_sockwrite(fd, "GET", 3);
            kl_test_sleep_ms(30);
            (void)setsockopt(fd, SOL_SOCKET, SO_LINGER, (const void *)&lg, sizeof lg);
            kl_test_closesock(fd);
            fd = KL_INVALID_SOCKET;
        }
        kl_test_sleep_ms(20);
        int c0 = cpu_ms();
        kl_test_sleep_ms(c.answer == A_NEVER ? STALL_TIMEOUT_MS / 2 : ANSWER_MS / 2);
        g_r.cpu_ms = cpu_ms() - c0;
        if (c.answer != A_INLINE && c.answer != A_NEVER)
            (void)wait_flag(&g_answered, 2000);
        /* The answers: until the connection ends, or (kept alive) nothing comes for a while. */
        while (kl_handle_valid(fd) && got < sizeof in - 1) {
            int quiet = c.answer == A_NEVER ? 3000 : 600;
            if (kl_test_poll1(fd, 0, quiet) <= 0) break;
            long n = kl_test_sockread(fd, in + got, sizeof in - 1 - got);
            if (n <= 0) { g_r.eof = 1; break; }
            got += (size_t)n;
        }
        if (kl_handle_valid(fd)) kl_test_closesock(fd);
        g_r.released = wait_flag(&g_destroyed, 1500);
    }
    in[got] = 0;
    kl_http_server_stop(&g_srv);
    kl_plat_thread_join(&tid);
    kl_http_server_free(&g_srv);
    mock_tls_read_max = mock_tls_sock_serve_max = 0;
    T_STORE(mock_tls_split_record, 0);
    g_r.ok200 = count_of(in, "HTTP/1.1 200");
    g_r.r1 = count_of(in, "{\"r\":1}");
    g_r.r2 = count_of(in, "{\"r\":2}");
    g_r.n408 = count_of(in, " 408 ");
    g_r.close_hdr = count_of(in, "Connection: close");
    return g_r;
}

/* The finished request's reader was left alone, and destroyed once. */
#define CHECK_READER(r, c)                                                        \
    do {                                                                          \
        ASSERT_EQ(1, (r).setup);                                                  \
        EXPECT_EQ((size_t)((c).framing == F_CL ? 256 : 245), (r).bytes);          \
        EXPECT_EQ(1, (r).completes);                                              \
        EXPECT_EQ(0, (r).errors);                                                 \
        EXPECT_EQ(0, (r).after_complete);                                         \
        EXPECT_EQ(1, (r).destroys);                                               \
        EXPECT_EQ(1, (r).handler);                                                \
        EXPECT_LT((r).cpu_ms, 90);          /* waiting, not spinning */           \
    } while (0)
/* Answered once, and the next request (if any) then served on the same connection. */
#define CASE_SERVED(name, served_next, ...)                                       \
    UTEST(http_body_complete, name) {                                             \
        Case c = { __VA_ARGS__ };                                                 \
        Result r = run_case(c);                                                   \
        CHECK_READER(r, c);                                                       \
        EXPECT_EQ(0, r.complete_rc);                                              \
        EXPECT_EQ(1, r.r1);                                                       \
        EXPECT_EQ((served_next), r.r2);                                           \
        EXPECT_EQ((served_next), r.next_handler);                                 \
        EXPECT_EQ(1 + (served_next), r.ok200);                                    \
    }

/* For each case: TLS (the next input is in the engine, or comes later) and plaintext. */
#define T(...) .tls = 1, __VA_ARGS__
#define P(...) .tls = 0, __VA_ARGS__

/* TLS, the next request already in the engine when the body completes */
CASE_SERVED(tls_get,             1, T(.framing = F_CHUNKED, .next = N_GET, .where = W_LATER))
CASE_SERVED(tls_cl_crlf,            0, T(.next = N_CRLF, .where = W_LATER))
CASE_SERVED(tls_head_get,        1, T(.framing = F_CHUNKED, .next = N_GET, .where = W_WITH_HEAD))
CASE_SERVED(tls_paused_get,         1, T(.framing = F_CHUNKED, .next = N_GET, .where = W_LATER, .pause = 1))
CASE_SERVED(tls_resumed_get,        1, T(.framing = F_CHUNKED, .next = N_GET, .where = W_LATER, .pause = 1,
                                         .answer = A_RESUME_THEN_TIMER))
CASE_SERVED(tls_streaming_get,      1, T(.framing = F_CHUNKED, .next = N_GET, .where = W_LATER, .route = R_STREAMING))
CASE_SERVED(tls_streaming_head_get, 1, T(.framing = F_CHUNKED, .next = N_GET, .where = W_WITH_HEAD, .route = R_STREAMING))
CASE_SERVED(tls_suspended_get,      1, T(.framing = F_CHUNKED, .next = N_GET, .where = W_LATER, .answer = A_SUSPEND))
CASE_SERVED(tls_none,               0, T(.where = W_LATER))
CASE_SERVED(tls_await_again_get,    1, T(.framing = F_CHUNKED, .next = N_GET, .where = W_LATER, .answer = A_AWAIT_AGAIN))
/* a connection that closes after its answer serves nothing more */
CASE_SERVED(tls_close_get,          0, T(.next = N_GET, .where = W_LATER, .close = 1))
CASE_SERVED(tls_http10_close_get,   0, T(.next = N_GET, .where = W_LATER, .http10 = 1, .close = 1))
/* the next input comes once the body is complete: TLS and plaintext */
CASE_SERVED(tls_after_get,          1, T(.framing = F_CHUNKED, .next = N_GET, .where = W_LATER, .when = G_AFTER))
CASE_SERVED(plain_after_get,        1, P(.framing = F_CHUNKED, .next = N_GET, .where = W_LATER, .when = G_AFTER))
CASE_SERVED(plain_after_head_get,   1, P(.framing = F_CHUNKED, .next = N_GET, .where = W_WITH_HEAD, .when = G_AFTER))
CASE_SERVED(plain_after_paused,     1, P(.framing = F_CHUNKED, .next = N_GET, .where = W_LATER, .when = G_AFTER, .pause = 1))
CASE_SERVED(plain_after_resumed,    1, P(.framing = F_CHUNKED, .next = N_GET, .where = W_LATER, .when = G_AFTER, .pause = 1,
                                         .answer = A_RESUME_THEN_TIMER))
CASE_SERVED(plain_after_streaming,  1, P(.framing = F_CHUNKED, .next = N_GET, .where = W_LATER, .when = G_AFTER, .route = R_STREAMING))
CASE_SERVED(plain_after_suspended,  1, P(.framing = F_CHUNKED, .next = N_GET, .where = W_LATER, .when = G_AFTER, .answer = A_SUSPEND))
CASE_SERVED(plain_after_await_again, 1, P(.framing = F_CHUNKED, .next = N_GET, .where = W_LATER, .when = G_AFTER, .answer = A_AWAIT_AGAIN))
/* the client finished sending: the answer still reaches it, and the reader is not told of an error */
CASE_SERVED(plain_fin,              0, P(.next = N_FIN, .where = W_LATER, .when = G_AFTER))
CASE_SERVED(tls_fin,                0, T(.next = N_FIN, .where = W_LATER, .when = G_AFTER))

/* The next request's first bytes came in the read that ended the body: the connection ends with this
 * answer, which says so; the next request is not served, and nothing of it reaches this one. */
#define CASE_CLOSES(name, ...)                                                    \
    UTEST(http_body_complete, name) {                                             \
        Case c = { __VA_ARGS__, .next = N_GET, .when = G_SAME_READ };             \
        Result r = run_case(c);                                                   \
        CHECK_READER(r, c);                                                       \
        EXPECT_EQ(0, r.complete_rc);                                              \
        EXPECT_EQ(1, r.r1);                                                       \
        EXPECT_EQ(0, r.r2);                                                       \
        EXPECT_EQ(0, r.next_handler);                                             \
        EXPECT_EQ(1, r.close_hdr);                                                \
        EXPECT_EQ(1, r.eof);                                                      \
    }
CASE_CLOSES(tls_same_read_head,     T(.where = W_WITH_HEAD))
CASE_CLOSES(tls_same_read,          T(.where = W_LATER))
CASE_CLOSES(tls_same_read_chunked,  T(.framing = F_CHUNKED, .where = W_LATER))
CASE_CLOSES(plain_same_read_head,   P(.where = W_WITH_HEAD))
CASE_CLOSES(plain_same_read,        P(.where = W_LATER))
CASE_CLOSES(plain_same_read_chunked, P(.framing = F_CHUNKED, .where = W_LATER))

/* A paused body resumed from inside on_complete, with the next request still to come. A completion
 * loop may post a receive there, before the body is known to be complete: what it brings is not
 * the body's, so either the next request is served or the answer closes. */
UTEST(http_body_complete, resume_inside_on_complete) {
    for (int tls = 0; tls < 2; tls++) {
        for (int where = W_WITH_HEAD; where <= W_LATER; where++) {
            for (int framing = F_CHUNKED; framing <= F_CHUNKED; framing++) {
                Case c = { .tls = tls, .framing = framing, .next = N_GET, .where = where,
                           .when = G_AFTER, .pause = 1, .answer = A_RESUME_INSIDE };
                Result r = run_case(c);
                CHECK_READER(r, c);
                EXPECT_EQ(0, r.complete_rc);
                EXPECT_EQ(1, r.r1);
                EXPECT_TRUE((r.r2 == 1 && r.close_hdr == 0) || (r.r2 == 0 && r.close_hdr == 1 && r.eof));
            }
        }
    }
}

/* The connection ends (Connection: close, or the deadline's 408) with the next request unread on the
 * socket: closing over it resets the connection, which a Windows client answers by discarding what it
 * had not read yet (the drain covers only input the server has seen). So what the client receives is
 * not asserted here; that nothing of the next request was taken, and the connection ended, is. */
#define CASE_ENDS(name, ...)                                                      \
    UTEST(http_body_complete, name) {                                             \
        Case c = { P(.framing = F_CHUNKED, .next = N_GET, .where = W_LATER, .when = G_AFTER, __VA_ARGS__) }; \
        Result r = run_case(c);                                                   \
        CHECK_READER(r, c);                                                       \
        if (c.answer != A_NEVER)        EXPECT_LE(r.r1, c.answer != A_NEVER);                                     \
        EXPECT_EQ(0, r.r2);                                                       \
        EXPECT_EQ(0, r.next_handler);                                             \
        EXPECT_EQ(1, r.eof);                                                      \
        EXPECT_EQ(1, r.released);                                                 \
    }
CASE_ENDS(plain_after_close, .close = 1)
CASE_ENDS(plain_after_suspended_close, .close = 1, .answer = A_SUSPEND)
CASE_ENDS(plain_never_get, .answer = A_NEVER)

/* Never answered: the deadline ends it (408), the loop does not spin meanwhile, and the reader that
 * got on_complete gets nothing but its destroy. */
#define CASE_STALLS(name, ...)                                                    \
    UTEST(http_body_complete, name) {                                             \
        Case c = { __VA_ARGS__, .where = W_LATER, .answer = A_NEVER };            \
        Result r = run_case(c);                                                   \
        CHECK_READER(r, c);                                                       \
        EXPECT_EQ(0, r.next_handler);                                             \
        EXPECT_EQ(0, r.ok200);                                                    \
        EXPECT_EQ(1, r.n408);                                                     \
        EXPECT_EQ(1, r.released);                                                 \
        EXPECT_EQ(1, r.eof);                                                      \
    }
CASE_STALLS(tls_never_get,          T(.framing = F_CHUNKED, .next = N_GET))
CASE_STALLS(tls_never_none,         T(.next = N_NONE))
CASE_STALLS(plain_never_none,       P(.next = N_NONE))

/* The client resets with input unread: no spin, no on_error after on_complete, released once. */
#define CASE_RESET(name, ...)                                                     \
    UTEST(http_body_complete, name) {                                             \
        Case c = { __VA_ARGS__, .next = N_RESET, .where = W_LATER, .when = G_AFTER, .answer = A_NEVER }; \
        Result r = run_case(c);                                                   \
        CHECK_READER(r, c);                                                       \
    }
CASE_RESET(plain_reset,             P(.framing = F_CL))
CASE_RESET(tls_reset,               T(.framing = F_CL))

/* Answered from on_complete itself: the wait does not exist (control). */
UTEST(http_body_complete, inline_answer_serves_next) {
    for (int tls = 0; tls < 2; tls++) {
        Case c = { .tls = tls, .framing = F_CHUNKED, .next = N_GET, .where = W_LATER, .when = tls ? G_TOGETHER : G_AFTER,
                   .answer = A_INLINE };
        Result r = run_case(c);
        CHECK_READER(r, c);
        EXPECT_EQ(1, r.r1);
        EXPECT_EQ(1, r.r2);
    }
}

UTEST_MAIN();
