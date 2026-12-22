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
#include "http_conn_internal.h"   /* white box: the undriven and the stale-report cases */
#include <keel/wakeup.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>
#include <time.h>

#define UNIT 256
#define ANSWER_MS 200
#define STALL_TIMEOUT_MS 800

enum { F_CL, F_CHUNKED, F_NONE };              /* F_NONE: no body, so no reader */
enum { N_NONE, N_GET, N_CRLF, N_FIN, N_RESET };
enum { W_WITH_HEAD, W_LATER };                 /* the body ends in the read of the head / a later read */
enum { G_TOGETHER, G_AFTER, G_SAME_READ };     /* the next input: sent with the body / once it is
                                                * complete / with it, in the body's own last read */
enum { A_TIMER, A_SUSPEND, A_INLINE, A_NEVER, A_RESUME_THEN_TIMER, A_AWAIT_AGAIN,
       A_RESUME_INSIDE, A_UNDRIVEN };
enum { D_PLAIN, D_RESUME, D_SUSPEND, D_ABORT,  /* on_data also: pauses and resumes / and then
                                                * suspends; or refuses the body */
       D_SUSPEND_ANSWER,                       /* suspends, and the resume answers without awaiting
                                                * the rest of the body */
       D_SUSPEND_PAUSED };                     /* suspends paused; the resume awaits, then resumes */
enum { R_ASYNC, R_STREAMING };
typedef struct {
    int tls, framing, next, where, when, answer, route, pause, close, http10;
    int on_data, long_idle, big_head;
    int read_first;                            /* D_SUSPEND_ANSWER: the client reads the answer
                                                * before it sends the rest of the body */
} Case;

typedef struct {
    int datas, completes, errors, destroys, after_complete;
    size_t bytes;
    int handler, next_handler;                 /* runs of the two routes */
    int suspend_rc, complete_rc;
    int ok200, r1, r2, n408, close_hdr, eof;
    int head_copied;                           /* the request no longer points into the read buffer */
    int request_ok;                            /* the request still reads as it was sent */
    int cpu_ms;
    int kept;                                  /* body bytes kept across the suspension */
    int recv_before;                           /* completion: a receive was posted as it was answered */
    int ops_after, cap_after;                  /* completion: posted ops, read_cap, once answered */
    int complete_at_error;                     /* the body counted as complete in on_error */
    int released;                              /* the slot was released soon after the client left */
    int st_after;                              /* the connection's state once the answer is out */
    int n400;
    int got;                                   /* bytes the client received */
    int whole;                                 /* exactly one complete 200 answer, nothing else */
    int term, term_err;                        /* how the client saw the connection end, and the error */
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
static int g_suspended;                        /* atomic: on_data suspended the connection */
static int g_destroyed;                        /* atomic: the reader was destroyed */
static KlHttpBodyReader g_reader;

static void server_thread(void *arg) { (void)arg; (void)kl_http_server_run(&g_srv); }

static void build_answer(KlHttpConn *c) {
    kl_http_response_json(kl_http_conn_response(c), 200, "{\"r\":1}", 7);
}
static void answer_timer(void *ud);
static int g_awaited;
static int g_in_resume, g_nested;              /* a body callback ran inside on_resume */
static void after_answer(void *ud) {           /* what the connection does once the answer is out */
    (void)ud;
    g_r.st_after = (int)g_conn->state;
    T_STORE(g_answered, 1);
}
static void op_resume(KlAsyncOp *op, void *ud) {
    (void)ud;
    if (op->conn->body_kept) g_r.kept = 1;
    if (g_c->answer == A_AWAIT_AGAIN && !g_awaited) {   /* asks for more of a body that is complete */
        g_awaited = 1;
        (void)kl_http_request_await_body(g_req);
        (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), ANSWER_MS, answer_timer, NULL);
        return;
    }
    if (g_c->on_data == D_SUSPEND_PAUSED && !g_r.completes) {   /* the documented order */
        g_in_resume = 1;
        (void)kl_http_request_await_body(g_req);
        kl_http_request_resume_body(g_req);
        g_in_resume = 0;
        return;
    }
    if (g_c->on_data == D_SUSPEND_ANSWER) {    /* answered with the rest of the body unread */
        build_answer(op->conn);
        (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 150, after_answer, NULL);
        return;
    }
    if (g_c->on_data == D_SUSPEND && !g_r.completes) {   /* the rest of the body is still to come */
        (void)kl_http_request_await_body(g_req);
        return;
    }
    build_answer(op->conn);
}
static void body_timer(void *ud) {
    (void)ud;
    if (g_r.destroys == 0) (void)kl_async_complete(&g_srv, g_tok);
}
static void after_timer(void *ud) {
    (void)ud;
    g_r.ops_after = (int)g_conn->comp_ops;
    g_r.cap_after = (int)g_conn->stream.read_cap;
}
static void undriven_timer(void *ud) {         /* sending, with nothing that drives the answer */
    (void)ud;
    if (g_r.destroys == 0) g_conn->state = KL_HTTP_CONN_SENDING;
}
static void resume_timer(void *ud) {
    (void)ud;
    if (g_r.destroys == 0) kl_http_request_resume_body(g_req);
}
static void suspend_now(void) {
    memset(&g_op, 0, sizeof g_op);
    g_op.on_resume = op_resume;
    KlHttpFrame outer = kl_http_conn_frame_enter(g_conn);   /* as from a frame of this connection */
    g_r.suspend_rc = kl_async_suspend(&g_srv, g_conn, &g_op, &g_tok);
    kl_http_conn_frame_leave(g_conn, outer);
}
static void answer_timer(void *ud) {
    (void)ud;
    g_r.request_ok = g_req->path_len == 3 && memcmp(g_req->path, "/up", 4) == 0 &&
                     kl_http_request_header(g_req, "Host") &&
                     strcmp(kl_http_request_header(g_req, "Host"), "x") == 0;
    g_r.head_copied = g_req->path < g_conn->stream.read_buf ||
                      g_req->path >= g_conn->stream.read_buf + g_conn->stream.read_cap;
    g_r.recv_before = g_conn->comp_recv_posted;
    if (g_r.destroys == 0) {                   /* not if the connection already ended */
        if (g_c->answer != A_SUSPEND && !(g_c->answer == A_AWAIT_AGAIN && !g_awaited)) suspend_now();
        const int again = g_c->answer == A_AWAIT_AGAIN && !g_awaited;
        g_r.complete_rc = kl_async_complete(&g_srv, g_tok);
        if (again) return;
    }
    (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 100, after_timer, NULL);
    T_STORE(g_answered, 1);
}

/* A pause in on_data holds back the rest of the read, the terminal chunk included, until the read is
 * resumed: a reader that pauses resumes it shortly after, unless the body completed meanwhile. */
static int g_unpause_armed;
static void unpause_timer(void *ud) {
    (void)ud;
    g_unpause_armed = 0;
    if (g_r.completes == 0 && g_r.destroys == 0) kl_http_request_resume_body(g_req);
}
static int rd_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    (void)self; (void)d;
    if (g_in_resume) g_nested++;
    if (g_r.completes) g_r.after_complete++;
    g_r.datas++;
    g_r.bytes += n;
    if (g_c->pause) {
        kl_http_request_pause_body(g_req);
        if (!g_unpause_armed) {
            g_unpause_armed = 1;
            (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), ANSWER_MS / 8, unpause_timer, NULL);
        }
    }
    if (g_c->on_data == D_ABORT) return -1;
    if (g_c->on_data == D_SUSPEND_PAUSED) {
        if (g_r.datas == 1) {                  /* paused, and suspended with the rest to come */
            kl_http_request_pause_body(g_req);
            suspend_now();
            (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), ANSWER_MS, body_timer, NULL);
            T_STORE(g_suspended, 1);
        }
        return 0;
    }
    if (g_c->on_data != D_PLAIN && g_r.datas == 1) {
        kl_http_request_pause_body(g_req);
        kl_http_request_resume_body(g_req);
        if (g_c->on_data == D_SUSPEND || g_c->on_data == D_SUSPEND_ANSWER) {
            suspend_now();
            (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), ANSWER_MS, body_timer, NULL);
            T_STORE(g_suspended, 1);
        }
    }
    return 0;
}
static void rd_on_complete(KlHttpBodyReader *self) {
    (void)self;
    if (g_in_resume) g_nested++;
    if (g_r.completes) g_r.after_complete++;
    if (g_r.completes++) return;
    if (g_c->pause) kl_http_request_pause_body(g_req);   /* complete with the read paused */
    if (g_c->answer == A_INLINE) {
        build_answer(g_conn);
        (void)kl_http_request_send_response(g_req);
    } else if (g_c->answer == A_UNDRIVEN) {
        (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), ANSWER_MS / 4, undriven_timer, NULL);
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
    g_r.complete_at_error = g_conn->request_body_complete;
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
    if (!req->body_reader) {
        g_req = req;
        g_conn = kl_http_request_conn(req);
        (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), ANSWER_MS, answer_timer, NULL);
        T_STORE(g_complete, 1);
    }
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
    if (c->framing == F_NONE) {
        static const char g[] = "GET /up HTTP/1.1\r\nHost: x\r\n\r\n";
        memcpy(m, g, sizeof g - 1);
        return sizeof g - 1;
    }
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

/* How the client saw the connection end. */
enum { TERM_NONE, TERM_EOF, TERM_RESET, TERM_ERROR };   /* none (quiet, timeout) / clean end / reset
                                                         * or abort / another error */
#ifdef _WIN32
#define T_RESET_ERR WSAECONNRESET
#define T_ABORT_ERR WSAECONNABORTED
#else
#define T_RESET_ERR ECONNRESET
#define T_ABORT_ERR ECONNABORTED
#endif
static int sock_error(void) {
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}
static int classify_end(long n, int err) {
    if (n == 0) return TERM_EOF;
    return err == T_RESET_ERR || err == T_ABORT_ERR ? TERM_RESET : TERM_ERROR;
}
static const char *term_name(int t) {
    return t == TERM_EOF ? "eof" : t == TERM_RESET ? "reset" : t == TERM_ERROR ? "error" : "none";
}
/* Exactly one complete, correct answer: the 200 status line, its headers, the whole body, nothing
 * after it. */
static int whole_answer(const char *in, size_t got) {
    static const char body1[] = "{\"r\":1}";
    const char *end = strstr(in, "\r\n\r\n");
    if (got == 0 || !end) return 0;
    size_t hl = (size_t)(end - in) + 4;
    const char *cl = strstr(in, "\r\nContent-Length: 7\r\n");
    const char *ct = strstr(in, "\r\nContent-Type: application/json\r\n");
    return strncmp(in, "HTTP/1.1 200 ", 13) == 0 && count_of(in, "HTTP/1.") == 1 &&
           cl && cl < end && ct && ct < end &&
           got - hl == sizeof body1 - 1 && memcmp(in + hl, body1, sizeof body1 - 1) == 0;
}
/* The documented drain residual (docs/contracts/early_rejection_drain.md, "The residual: a peer that
 * resumes sending after an empty queue") is the only accepted way not to get the answer: the
 * connection reset or aborted with nothing received. Anything that did arrive is the whole answer. */
static int residual_ok(int got, int whole, int term) {
    return got > 0 ? whole : term == TERM_RESET;
}

static Result run_case(Case c) {
    char msg[4 * UNIT], in[8192];
    size_t got = 0;
    in[0] = 0;
    memset(&g_r, 0, sizeof g_r);
    g_r.suspend_rc = g_r.complete_rc = -99;
    g_c = &c;
    g_req = NULL;
    g_conn = NULL;
    T_STORE(g_complete, 0);
    T_STORE(g_answered, 0);
    T_STORE(g_destroyed, 0);
    T_STORE(g_suspended, 0);
    g_awaited = 0;
    g_unpause_armed = 0;
    g_in_resume = g_nested = 0;
    memset(&g_tok, 0, sizeof g_tok);

    size_t first = make_first(&c, msg);
    size_t nnext = make_next(c.next, msg + first);
    size_t together = c.when == G_AFTER ? first : first + nnext;
    KlTlsConfig tc = { .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4,
                               .tls = c.tls ? &tc : NULL };
    cfg.read_timeout_ms = cfg.body_timeout_ms = (c.answer == A_NEVER || c.answer == A_UNDRIVEN) ? STALL_TIMEOUT_MS : 20000;
    if (c.big_head) cfg.max_header_size = 65536;
    if (c.long_idle) cfg.read_timeout_ms = 20000;   /* only the body deadline can end it */
    cfg.reject_drain_timeout_ms = 20000;       /* a drain ends by what the client does, not by time */
    /* Plaintext reads what is there; TLS at most this much at a time. */
    size_t unit = c.when == G_SAME_READ ? 4 * UNIT : c.where == W_WITH_HEAD ? 2 * UNIT : UNIT;
    if (c.when == G_SAME_READ && c.where == W_LATER) unit = UNIT + UNIT / 2;   /* head+half, half+next */
    mock_tls_read_max = mock_tls_sock_serve_max = unit;
    T_STORE(mock_tls_split_record,
            c.tls && c.on_data != D_SUSPEND_ANSWER && c.on_data != D_SUSPEND_PAUSED ? (int)together : 0);
    if (c.on_data == D_SUSPEND_PAUSED) mock_tls_read_max = 64;   /* records left in the engine */

    if (kl_http_server_init(&g_srv, &cfg) != 0) return g_r;
    int routes = c.route == R_ASYNC
        ? kl_http_server_route_streaming_async(&g_srv, "POST", "/up", up_handler, NULL, rd_factory)
        : kl_http_server_route_streaming(&g_srv, "POST", "/up", up_handler, NULL, rd_factory);
    routes |= kl_http_server_route_streaming_async(&g_srv, "GET", "/up", up_handler, NULL, rd_factory);
    routes |= kl_http_server_route(&g_srv, "GET", "/next", next_handler, NULL, NULL);
    KlPlatThread tid;
    if (routes != 0 || kl_internal_plat_thread_create(&tid, server_thread, NULL) != 0) {
        kl_http_server_free(&g_srv);
        return g_r;
    }
    for (int i = 0; i < 400 && kl_http_server_bound_port(&g_srv) <= 0; i++) kl_test_sleep_ms(5);
    KlSocketHandle fd = dial(kl_http_server_bound_port(&g_srv));
    if (kl_handle_valid(fd)) {
        g_r.setup = 1;
        if (c.big_head) {                      /* a head past the read buffer's initial size */
            static char pad[9000];
            memset(pad, 'p', sizeof pad);
            const size_t at = UNIT - 4;
            (void)kl_test_sockwrite(fd, msg, at);
            (void)kl_test_sockwrite(fd, pad, sizeof pad);
            (void)kl_test_sockwrite(fd, msg + at, together - at);
        } else if (c.on_data == D_SUSPEND_ANSWER) {   /* half the body; the rest once answered */
            size_t cut = first - UNIT / 2;
            (void)kl_test_sockwrite(fd, msg, cut);
            (void)wait_flag(&g_answered, 2000);
            while (c.read_first && !strstr(in, "{\"r\":1}") && got < sizeof in - 1) {
                if (kl_test_poll1(fd, 0, 2000) <= 0) break;   /* the answer, read whole */
                long n = kl_test_sockread(fd, in + got, sizeof in - 1 - got);
                if (n <= 0) {
                    g_r.term_err = n < 0 ? sock_error() : 0;
                    g_r.term = classify_end(n, g_r.term_err);
                    break;
                }
                got += (size_t)n;
                in[got] = 0;
            }
            (void)kl_test_sockwrite(fd, msg + cut, first - cut);
            if (nnext) (void)kl_test_sockwrite(fd, msg + first, nnext);
        } else if (c.on_data == D_SUSPEND || c.on_data == D_SUSPEND_PAUSED) {
            /* half the body, then the rest while suspended */
            size_t cut = first - UNIT / 2;
            (void)kl_test_sockwrite(fd, msg, cut);
            (void)wait_flag(&g_suspended, 2000);
            kl_test_sleep_ms(30);
            (void)kl_test_sockwrite(fd, msg + cut, first - cut);
        } else if (!c.tls && c.where == W_LATER && c.framing != F_NONE) {    /* the head alone, then the rest */
            size_t cut = c.when == G_SAME_READ ? UNIT + UNIT / 2 : UNIT;
            (void)kl_test_sockwrite(fd, msg, cut);
            kl_test_sleep_ms(60);
            (void)kl_test_sockwrite(fd, msg + cut, together - cut);
        } else {
            (void)kl_test_sockwrite(fd, msg, together);
        }
        if (c.on_data != D_SUSPEND_ANSWER) (void)wait_flag(&g_complete, 2000);
        if (c.when == G_AFTER && nnext && c.on_data != D_SUSPEND_ANSWER) (void)kl_test_sockwrite(fd, msg + first, nnext);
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
        if (c.answer != A_INLINE && c.answer != A_NEVER && c.answer != A_UNDRIVEN)
            (void)wait_flag(&g_answered, 2000);
        /* The answers: until the connection ends, or (kept alive) nothing comes for a while. */
        while (kl_handle_valid(fd) && got < sizeof in - 1) {
            int quiet = (c.answer == A_NEVER || c.answer == A_UNDRIVEN) ? 3000 : 600;
            if (kl_test_poll1(fd, 0, quiet) <= 0) break;
            long n = kl_test_sockread(fd, in + got, sizeof in - 1 - got);
            if (n <= 0) {
                g_r.eof = 1;
                g_r.term_err = n < 0 ? sock_error() : 0;
                g_r.term = classify_end(n, g_r.term_err);
                break;
            }
            got += (size_t)n;
        }
        if (kl_handle_valid(fd)) kl_test_closesock(fd);
        g_r.released = wait_flag(&g_destroyed, 1500);
    }
    in[got] = 0;
    kl_http_server_stop(&g_srv);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&g_srv);
    mock_tls_read_max = mock_tls_sock_serve_max = 0;
    T_STORE(mock_tls_split_record, 0);
    g_r.ok200 = count_of(in, "HTTP/1.1 200");
    g_r.r1 = count_of(in, "{\"r\":1}");
    g_r.r2 = count_of(in, "{\"r\":2}");
    g_r.n408 = count_of(in, " 408 ");
    g_r.close_hdr = count_of(in, "Connection: close");
    g_r.n400 = count_of(in, " 400 ");
    g_r.got = (int)got;
    g_r.whole = whole_answer(in, got);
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
            for (int framing = F_CL; framing <= F_CHUNKED; framing++) {
                Case c = { .tls = tls, .framing = framing, .next = N_GET, .where = where,
                           .when = G_AFTER, .pause = 1, .answer = A_RESUME_INSIDE };
                Result r = run_case(c);
                CHECK_READER(r, c);
                EXPECT_EQ(0, r.complete_rc);
                EXPECT_EQ(1, r.r1);
                EXPECT_EQ(1, r.r2);
                EXPECT_EQ(0, r.close_hdr);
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

/* A request without a body whose streaming handler awaits one waits the same way. */
UTEST(http_body_complete, no_body) {
    for (int tls = 0; tls < 2; tls++) {
        Case c = { .tls = tls, .framing = F_NONE, .next = N_GET, .when = G_AFTER };
        Result r = run_case(c);
        ASSERT_EQ(1, r.setup);
        EXPECT_EQ(1, r.handler);
        EXPECT_EQ(0, r.complete_rc);
        EXPECT_EQ(1, r.request_ok);
        EXPECT_EQ(1, r.r1);
        EXPECT_EQ(1, r.r2);
        EXPECT_EQ(1, r.next_handler);
        EXPECT_EQ(0, r.close_hdr);
        EXPECT_LT(r.cpu_ms, 90);
    }
}

/* The request stays valid until it is answered, also when its whole body came with the head of a
 * plain streaming route; and a body deadline ends it like any other. */
UTEST(http_body_complete, request_valid_until_answered) {
    for (int framing = F_CL; framing <= F_CHUNKED; framing++)
        for (int route = R_ASYNC; route <= R_STREAMING; route++)
            for (int od = D_PLAIN; od <= D_RESUME; od++) {
                Case c = { .framing = framing, .where = W_WITH_HEAD, .route = route, .on_data = od,
                           .next = N_GET, .when = G_AFTER };
                Result r = run_case(c);
                CHECK_READER(r, c);
                EXPECT_EQ(1, r.request_ok);
                EXPECT_EQ(1, r.head_copied);
                EXPECT_EQ(1, r.r1);
            }
}
UTEST(http_body_complete, body_deadline) {
    for (int framing = F_CL; framing <= F_CHUNKED; framing++)
        for (int route = R_ASYNC; route <= R_STREAMING; route++) {
            Case c = { .framing = framing, .where = W_WITH_HEAD, .route = route, .answer = A_NEVER,
                       .long_idle = 1 };
            Result r = run_case(c);
            CHECK_READER(r, c);
            EXPECT_EQ(1, r.n408);
            EXPECT_EQ(1, r.released);
        }
}

/* A body reader that pauses and resumes in on_data (a completion loop may post a receive there, before
 * the body's end is reached): the next request is served, or the answer says the connection closes. */
UTEST(http_body_complete, resume_in_on_data) {
    for (int tls = 0; tls < 2; tls++) {
        Case c = { .tls = tls, .framing = F_CHUNKED, .next = N_GET, .where = W_WITH_HEAD,
                   .when = G_AFTER, .on_data = D_RESUME };
        Result r = run_case(c);
        CHECK_READER(r, c);
        EXPECT_EQ(0, r.complete_rc);
        EXPECT_EQ(1, r.r1);
        EXPECT_TRUE((r.r2 == 1 && r.close_hdr == 0) || (r.r2 == 0 && r.close_hdr == 1 && r.eof));
    }
}
/* The same, never answered: 408, and the client's end of input then releases the slot. */
UTEST(http_body_complete, resume_in_on_data_never_answered) {
    Case c = { .framing = F_CHUNKED, .next = N_GET, .where = W_WITH_HEAD, .when = G_AFTER,
               .answer = A_NEVER, .on_data = D_RESUME };
    Result r = run_case(c);
    CHECK_READER(r, c);
    EXPECT_EQ(0, r.next_handler);
    EXPECT_EQ(1, r.released);
}
/* Suspended in on_data with the rest of the body still to come: what arrives meanwhile is the body's,
 * whole and in order, once the resume awaits it. */
UTEST(http_body_complete, body_arriving_while_suspended) {
    for (int framing = F_CL; framing <= F_CHUNKED; framing++) {
        Case c = { .framing = framing, .where = W_WITH_HEAD, .answer = A_INLINE, .on_data = D_SUSPEND };
        Result r = run_case(c);
        CHECK_READER(r, c);
        EXPECT_EQ(1, r.r1);
        EXPECT_EQ(1, r.ok200);
        if (r.kept) EXPECT_EQ(1, r.close_hdr);     /* taken outside the body phase: no keep-alive */
    }
}
/* Suspended part way through its body and answered without awaiting the rest: the answer is sent
 * whole, and the connection does not carry another request (the rest of the body and the request
 * after it are not parsed as a request); it ends through the drain. On every loop and with TLS. */
UTEST(http_body_complete, answered_before_the_body_ended) {
    for (int i = 0; i < 4; i++) {
        Case c = { .tls = i & 1, .framing = (i & 2) ? F_CHUNKED : F_CL, .next = N_GET, .where = W_LATER,
                   .when = G_AFTER, .answer = A_INLINE, .on_data = D_SUSPEND_ANSWER };
        Result r = run_case(c);
        ASSERT_EQ(1, r.setup);
        EXPECT_EQ(0, r.suspend_rc);
        EXPECT_EQ(0, r.completes);
        EXPECT_EQ(0, r.after_complete);
        EXPECT_EQ(1, r.destroys);
        printf("answered_before_the_body_ended case %d: received %d bytes, whole %d, end %s (%d)\n", i,
               r.got, r.whole, term_name(r.term), r.term_err);
#ifdef _WIN32
        /* docs/contracts/early_rejection_drain.md, "The residual: a peer that resumes sending after an
         * empty queue": the drain may end once the body's framing is complete and the queue is empty,
         * before the pipelined request arrives, and Windows may then reset the connection, discarding
         * the answer the client had not read yet. Only that reset or abort may stand in for the answer
         * (never a clean end with nothing, a timeout or a hang); what does arrive is the whole answer. */
        EXPECT_EQ(1, residual_ok(r.got, r.whole, r.term));
        if (r.got > 0) {
            EXPECT_EQ(1, r.r1);
            EXPECT_EQ(1, r.ok200);
        }
#else
        EXPECT_EQ(1, r.r1);
        EXPECT_EQ(1, r.ok200);
        EXPECT_EQ(1, r.whole);
#endif
        EXPECT_EQ(0, r.n400);
        EXPECT_EQ(0, r.r2);
        EXPECT_EQ(0, r.next_handler);
        EXPECT_NE((int)KL_HTTP_CONN_READING, r.st_after);   /* not kept for another request */
        EXPECT_TRUE(r.st_after == (int)KL_HTTP_CONN_DRAINING || r.st_after == (int)KL_HTTP_CONN_CLOSED);
        EXPECT_EQ(1, r.eof);                    /* the server ended the connection */
    }
}
/* The Windows allowance above accepts a missing answer only on a reset or an abort, and a received
 * answer only when it is whole. */
UTEST(http_body_complete, residual_allowance_needs_a_reset) {
    EXPECT_EQ(TERM_EOF, classify_end(0, 0));
    EXPECT_EQ(TERM_RESET, classify_end(-1, T_RESET_ERR));
    EXPECT_EQ(TERM_RESET, classify_end(-1, T_ABORT_ERR));
    EXPECT_EQ(TERM_ERROR, classify_end(-1, 0));
    EXPECT_EQ(0, residual_ok(0, 0, TERM_EOF));     /* a clean end with nothing received */
    EXPECT_EQ(0, residual_ok(0, 0, TERM_NONE));    /* a timeout or a hang */
    EXPECT_EQ(0, residual_ok(0, 0, TERM_ERROR));
    EXPECT_EQ(1, residual_ok(0, 0, TERM_RESET));
    EXPECT_EQ(0, residual_ok(40, 0, TERM_EOF));    /* part of the answer, then the end */
    EXPECT_EQ(0, residual_ok(40, 0, TERM_RESET));
    EXPECT_EQ(1, residual_ok(101, 1, TERM_EOF));
    static const char ok[] = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 7\r\n\r\n{\"r\":1}";
    char buf[256];
    EXPECT_EQ(1, whole_answer(ok, sizeof ok - 1));
    memcpy(buf, ok, sizeof ok - 2);            /* the body one byte short */
    buf[sizeof ok - 2] = 0;
    EXPECT_EQ(0, whole_answer(buf, sizeof ok - 2));
    snprintf(buf, sizeof buf, "%sHTTP/1.1 400 Bad Request\r\n\r\n", ok);   /* something after it */
    EXPECT_EQ(0, whole_answer(buf, strlen(buf)));
}
/* The same, with the client reading the answer before it sends the rest of the body, and sending
 * nothing after it: the answer arrives whole on every loop, and the server then ends the connection
 * once the rest of the body has come (its framing complete), not parsing it as a request. */
UTEST(http_body_complete, answered_before_the_body_ended_read_first) {
    for (int i = 0; i < 4; i++) {
        Case c = { .tls = i & 1, .framing = (i & 2) ? F_CHUNKED : F_CL, .next = N_NONE, .where = W_LATER,
                   .when = G_AFTER, .answer = A_INLINE, .on_data = D_SUSPEND_ANSWER, .read_first = 1 };
        Result r = run_case(c);
        ASSERT_EQ(1, r.setup);
        EXPECT_EQ(0, r.suspend_rc);
        EXPECT_EQ(0, r.completes);
        EXPECT_EQ(0, r.after_complete);
        EXPECT_EQ(1, r.destroys);
        EXPECT_EQ(1, r.r1);
        EXPECT_EQ(1, r.ok200);
        EXPECT_EQ(1, r.whole);
        EXPECT_EQ(0, r.n400);
        EXPECT_EQ(0, r.next_handler);
        EXPECT_NE((int)KL_HTTP_CONN_READING, r.st_after);   /* not kept for another request */
        EXPECT_TRUE(r.st_after == (int)KL_HTTP_CONN_DRAINING || r.st_after == (int)KL_HTTP_CONN_CLOSED);
        EXPECT_EQ(1, r.eof);                    /* the server ended the connection */
    }
}
/* Suspended with its body read paused part way; the resume awaits the body and then resumes the read
 * (the documented order). No body callback runs inside on_resume: the body is read once on_resume has
 * returned, the reader answers from on_complete, and that answer is sent exactly once. TLS (records
 * left in the engine) and plaintext, both framings. */
UTEST(http_body_complete, resume_awaits_then_resumes) {
    for (int i = 0; i < 4; i++) {
        Case c = { .tls = i & 1, .framing = (i & 2) ? F_CHUNKED : F_CL, .next = N_GET, .where = W_LATER,
                   .when = G_AFTER, .answer = A_INLINE, .on_data = D_SUSPEND_PAUSED };
        Result r = run_case(c);
        const int nested = g_nested;
        CHECK_READER(r, c);
        EXPECT_EQ(0, r.suspend_rc);
        EXPECT_EQ(0, nested);
        EXPECT_EQ(1, r.r1);
        EXPECT_EQ(2, r.ok200);
        EXPECT_EQ(1, r.r2);
    }
}
/* A plain route's handler suspends; its resume answers and then awaits a body. Nothing is awaited
 * there (the call is refused): the answer goes out at once and the connection serves the next request.
 * A bodyless GET, a POST whose body a reader took, and a POST with no reader; plaintext and TLS. The
 * check is the answer itself, within a window far shorter than the idle deadline. */
enum { PA_GET, PA_POST_READER, PA_POST_NOREADER };
static KlAsyncOp g_pa_op;
static KlAsyncToken g_pa_tok;
static const KlHttpRequest *g_pa_req;
static int g_pa_rc, g_pa_state, g_pa_resumes;
static void pa_resume(KlAsyncOp *op, void *ud) {
    (void)ud;
    g_pa_resumes++;
    kl_http_response_json(kl_http_conn_response(op->conn), 200, "{\"p\":1}", 7);
    g_pa_rc = kl_http_request_await_body(g_pa_req);
    g_pa_state = (int)op->conn->state;
}
static void pa_complete(void *ud) { (void)ud; (void)kl_async_complete(&g_srv, g_pa_tok); }
static void pa_handler(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    g_pa_req = req;
    memset(&g_pa_op, 0, sizeof g_pa_op);
    g_pa_op.on_resume = pa_resume;
    if (kl_async_suspend(&g_srv, kl_http_request_conn(req), &g_pa_op, &g_pa_tok) == 0)
        (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 20, pa_complete, NULL);
}
static int pa_read_answer(KlSocketHandle fd, char *in, size_t cap, size_t *got) {
    for (int i = 0; i < 60; i++) {                     /* at most ~1.2 s: the idle deadline is 20 s */
        if (strstr(in, "{\"p\":1}")) return 1;
        if (kl_test_poll1(fd, 0, 20) <= 0) continue;
        long n = kl_test_sockread(fd, in + *got, cap - 1 - *got);
        if (n <= 0) return 0;
        *got += (size_t)n;
        in[*got] = 0;
    }
    return strstr(in, "{\"p\":1}") != NULL;
}
UTEST(http_body_complete, plain_route_await_is_answered) {
    static const char *const reqs[] = {
        "GET /pa HTTP/1.1\r\nHost: x\r\n\r\n",
        "POST /pa-reader HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\nhello",
        "POST /pa-plain HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\nhello",
    };
    for (int tls = 0; tls < 2; tls++)
        for (int kind = PA_GET; kind <= PA_POST_NOREADER; kind++) {
            KlTlsConfig tc = { .factory = mock_tls_create };
            KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4,
                                       .read_timeout_ms = 20000, .body_timeout_ms = 20000,
                                       .tls = tls ? &tc : NULL };
            g_pa_rc = -9; g_pa_state = -1; g_pa_resumes = 0;
            mock_tls_read_max = mock_tls_sock_serve_max = 0;
            ASSERT_EQ(0, kl_http_server_init(&g_srv, &cfg));
            int routes = kl_http_server_route(&g_srv, "GET", "/pa", pa_handler, NULL, NULL);
            routes |= kl_http_server_route(&g_srv, "POST", "/pa-reader", pa_handler, NULL,
                                           kl_http_body_reader_buffer);
            routes |= kl_http_server_route(&g_srv, "POST", "/pa-plain", pa_handler, NULL, NULL);
            KlPlatThread tid;
            ASSERT_EQ(0, routes);
            ASSERT_EQ(0, kl_internal_plat_thread_create(&tid, server_thread, NULL));
            for (int i = 0; i < 400 && kl_http_server_bound_port(&g_srv) <= 0; i++) kl_test_sleep_ms(5);
            KlSocketHandle fd = dial(kl_http_server_bound_port(&g_srv));
            int first = 0, second = 0;
            char in[4096] = { 0 };
            size_t got = 0;
            if (kl_handle_valid(fd)) {
                (void)kl_test_sockwrite(fd, reqs[kind], strlen(reqs[kind]));
                first = pa_read_answer(fd, in, sizeof in, &got);
                if (first) {                           /* the same connection serves the next one */
                    got = 0; in[0] = 0;
                    (void)kl_test_sockwrite(fd, reqs[kind], strlen(reqs[kind]));
                    second = pa_read_answer(fd, in, sizeof in, &got);
                }
                kl_test_closesock(fd);
            }
            kl_http_server_stop(&g_srv);
            kl_internal_plat_thread_join(&tid);
            kl_http_server_free(&g_srv);
            EXPECT_EQ(1, first);
            EXPECT_EQ(1, second);
            EXPECT_EQ(2, g_pa_resumes);
            EXPECT_EQ(-1, g_pa_rc);                    /* nothing to await on a plain route */
            EXPECT_NE((int)KL_HTTP_CONN_READING_BODY, g_pa_state);
        }
}

/* A receive posted before the body was over is the next request's when nothing came: it is not posted
 * twice, and the read buffer it was posted into stays where it is. */
UTEST(http_body_complete, one_receive_after_the_answer) {
    Case c = { .framing = F_CHUNKED, .where = W_WITH_HEAD, .on_data = D_RESUME, .big_head = 1 };
    Result r = run_case(c);
    CHECK_READER(r, c);
    EXPECT_EQ(1, r.r1);
    EXPECT_LE(r.ops_after, 1);
    if (r.ops_after == 1 && r.recv_before) EXPECT_GT(r.cap_after, KL_HTTP_CONN_READ_BUF_SIZE);
}
/* A refused body did not complete, also when its last bytes are the ones refused. */
UTEST(http_body_complete, refused_body_is_not_complete) {
    for (int tls = 0; tls < 2; tls++) {
        Case c = { .tls = tls, .where = W_WITH_HEAD, .on_data = D_ABORT, .answer = A_NEVER };
        Result r = run_case(c);
        ASSERT_EQ(1, r.setup);
        EXPECT_EQ(1, r.errors);
        EXPECT_EQ(0, r.completes);
        EXPECT_EQ(0, r.complete_at_error);
        EXPECT_EQ(1, r.eof);
    }
}
/* Suspended in on_complete: what arrives meanwhile waits for the answer, or ends keep-alive. */
UTEST(http_body_complete, next_arriving_while_suspended) {
    Case c = { .framing = F_CHUNKED, .next = N_GET, .where = W_WITH_HEAD, .when = G_AFTER,
               .answer = A_SUSPEND, .on_data = D_RESUME };
    Result r = run_case(c);
    CHECK_READER(r, c);
    EXPECT_EQ(0, r.complete_rc);
    EXPECT_EQ(1, r.request_ok);
    EXPECT_EQ(1, r.r1);
    EXPECT_EQ(1 + r.r2, r.ok200);
    EXPECT_EQ(r.r2, r.next_handler);
}
/* A connection left sending with nothing that drives it (no op posted) is reclaimed at the deadline. */
UTEST(http_body_complete, undriven_slot_is_reclaimed) {
    for (int tls = 0; tls < 2; tls++) {
        Case c = { .tls = tls, .framing = F_CHUNKED, .where = W_LATER, .answer = A_UNDRIVEN };
        Result r = run_case(c);
        ASSERT_EQ(1, r.setup);
        EXPECT_EQ(1, r.completes);
        EXPECT_EQ(0, r.errors);
        EXPECT_EQ(1, r.eof);
        EXPECT_EQ(1, r.released);
    }
}

/* Readiness: a READ report captured before the body was over is stale, not a hang-up. The loop is held
 * in a timer while the watcher's and the connection's reports gather for one wait; the watcher, reported
 * first, ends the body (white box). The connection is then still there to be answered.
 * The hold lasts until the wakeup and the client's bytes are both pending, not a fixed time: bytes that
 * came only after that wait would be reported in a later one, to a connection that already waits for
 * its answer with READ still registered (only the white box leaves it so), and that report is rightly
 * taken as a hang-up. The watcher's report comes first: on epoll and kqueue because the client
 * signals before it sends; on poll and Windows select() because the watcher holds the older fairness
 * lap and the earlier slot. Whether the case ran as described is counted, not assumed. */
static KlWakeup g_wk;
static int g_hold;
static int g_gathered;                         /* the held wait had both reports pending */
static int g_ended;                            /* the watcher ended the body */
static void stale_answer(void *ud) { answer_timer(ud); }
static void stale_watcher(KlSocketHandle fd, KlEventMask m, void *ud) {
    (void)fd; (void)m; (void)ud;
    kl_wakeup_drain(&g_wk);
    if (g_conn && g_conn->state == KL_HTTP_CONN_READING_BODY && g_r.datas == 0) {
        g_conn->request_body_complete = 1;
        g_ended++;
    }
}
static void hold_timer(void *ud) {
    (void)ud;
    T_STORE(g_hold, 1);
    g_gathered = g_conn && kl_test_poll1(g_wk.rd, 0, 2000) > 0 &&
                 kl_test_poll1(g_conn->stream.fd, 0, 2000) > 0;
    (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 250, stale_answer, NULL);   /* after that wait */
}
static int stale_on_data(KlHttpBodyReader *self, const char *d, size_t n) {
    (void)self; (void)d; (void)n;
    g_r.datas++;
    return 0;
}
static KlHttpBodyReader *stale_factory(KlAllocator *a, const KlHttpRequest *req, void *ud) {
    KlHttpBodyReader *rd = rd_factory(a, req, ud);
    rd->on_data = stale_on_data;
    T_STORE(g_complete, 1);
    (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 100, hold_timer, NULL);
    return rd;
}
UTEST(http_body_complete, stale_report_is_not_a_hangup) {
    char in[1024];
    size_t got = 0;
    Case c = { .answer = A_TIMER };
    memset(&g_r, 0, sizeof g_r);
    g_c = &c;
    g_conn = NULL;
    T_STORE(g_complete, 0);
    T_STORE(g_hold, 0);
    g_gathered = g_ended = 0;
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4 };
    ASSERT_EQ(0, kl_http_server_init(&g_srv, &cfg));
    const int completion = (kl_internal_event_caps(&g_srv.ev.loop) & KL_EVENT_CAP_COMPLETION) != 0;
    kl_http_server_route_streaming_async(&g_srv, "POST", "/up", up_handler, NULL, stale_factory);
    KlPlatThread tid;
    if (completion || kl_wakeup_open(&g_wk) != 0) {
        kl_http_server_free(&g_srv);
        if (completion) UTEST_SKIP("readiness only");
        ASSERT_TRUE(0);
    }
    (void)kl_watcher_add(kl_http_server_event_ctx(&g_srv), g_wk.rd, KL_EVENT_READ, stale_watcher, NULL);
    if (kl_internal_plat_thread_create(&tid, server_thread, NULL) != 0) {
        kl_http_server_free(&g_srv);
        ASSERT_TRUE(0);
    }
    for (int i = 0; i < 400 && kl_http_server_bound_port(&g_srv) <= 0; i++) kl_test_sleep_ms(5);
    KlSocketHandle fd = dial(kl_http_server_bound_port(&g_srv));
    if (kl_handle_valid(fd)) {
        static const char h[] = "POST /up HTTP/1.1\r\nHost: x\r\nContent-Length: 64\r\n\r\n";
        (void)kl_test_sockwrite(fd, h, sizeof h - 1);
        (void)wait_flag(&g_hold, 2000);
        (void)kl_wakeup_signal(&g_wk);
        kl_test_sleep_ms(20);
        (void)kl_test_sockwrite(fd, "bbbb", 4);
        while (kl_test_poll1(fd, 0, 1500) > 0 && got < sizeof in - 1) {
            long n = kl_test_sockread(fd, in + got, sizeof in - 1 - got);
            if (n <= 0) break;
            got += (size_t)n;
            in[got] = 0;
            if (strstr(in, "{\"r\":1}")) break;
        }
        kl_test_closesock(fd);
    }
    in[got] = 0;
    kl_http_server_stop(&g_srv);
    kl_internal_plat_thread_join(&tid);
    kl_watcher_del(kl_http_server_event_ctx(&g_srv), g_wk.rd);
    kl_wakeup_close(&g_wk);
    kl_http_server_free(&g_srv);
    ASSERT_EQ(1, g_gathered);                          /* both reports were there for one wait */
    ASSERT_EQ(1, g_ended);                             /* the watcher came first and ended the body */
    EXPECT_EQ(0, g_r.datas);                           /* the connection's report read nothing */
    EXPECT_EQ(0, g_r.errors);
    EXPECT_EQ(1, count_of(in, "{\"r\":1}"));
    /* Only the answer's head is looked at: the client's 4 bytes, past the body the watcher ended,
     * are then read as a next request head and refused (400, Connection: close). */
    char *answer_end = strstr(in, "{\"r\":1}");
    if (answer_end) *answer_end = '\0';
    EXPECT_EQ(0, count_of(in, "Connection: close"));   /* what it reported was not taken */
}

UTEST_MAIN();
