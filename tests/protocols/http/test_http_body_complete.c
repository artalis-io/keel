/*
 * test_http_body_complete.c: the contract of a streaming request whose body is complete and whose
 * answer comes later (docs/contracts/streaming.md, "complete").
 *
 * The reader gets on_complete once and then only its destroy. The connection reads nothing more until
 * the answer is out; then a kept-alive connection serves the next request whole. Input read together
 * with the body's end ends keep-alive: the answer says Connection: close. A request never answered
 * gets a 408 at its deadline, and the slot is released promptly once the client leaves.
 *
 * TLS is the mock (mock_tls.h), which returns at most UNIT bytes per read: the head, the body and
 * the next request are laid out on UNIT boundaries, so a read ends exactly where a case needs it to.
 * The same for a streaming request that declares no body (its reader is never made).
 * Every case runs the server to its end and frees it before it asserts anything.
 */
#include "utest.h"
#include <keel/keel.h>
#include <keel/async.h>
#include <keel/timer.h>
#include "net_compat.h"
#include "kl_atomic.h"
#include "platform_thread.h"
#include "mock_tls.h"
#include "event_caps.h"
#include "http_conn_internal.h"   /* KlHttpConn.state: after the answer; a refused writer leaves it */
#include <keel/thread_pool.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define T_LOAD(x)     kl_atomic_load_int(&(x))
#define T_STORE(x, v) kl_atomic_store_int(&(x), (v))

#define UNIT 256
#define ANSWER_MS 200
#define STALL_TIMEOUT_MS 800

enum { F_CL, F_CHUNKED, F_NONE };                /* F_NONE: no body declared */
enum { N_NONE, N_GET, N_CRLF, N_FIN, N_RESET, N_FLOOD };
enum { W_WITH_HEAD, W_LATER };                 /* the body ends in the read of the head / a later read */
enum { G_TOGETHER, G_AFTER, G_SAME_READ };     /* the next input: sent with the body / once it is
                                                * complete / with it, in the body's own last read */
enum { A_TIMER, A_SUSPEND, A_INLINE, A_NEVER, A_RESUME_THEN_TIMER, A_AWAIT_AGAIN,
       A_RESUME_INSIDE, A_RESUME_INSIDE_SUSPEND, A_SUSPEND_MID, A_SEND_OUTSIDE, A_SUSPEND_MID_ANSWER,
       A_REFUSE_TIMER, A_REFUSE_DONE_FN, A_REFUSE_SENDING, A_REFUSE_STALE, A_REFUSE_SUSPENDED,
       A_WITHDRAWN, A_WITHDRAWN_MID };
enum { S_END, S_NOW, S_DRAIN };                /* stop: at the end / while waiting / with a drain */
enum { R_ASYNC, R_STREAMING };
typedef struct {
    int tls, framing, next, where, when, answer, route, pause, close, http10, stop;
} Case;

typedef struct {
    int datas, completes, errors, destroys, after_complete;
    size_t bytes;
    int handler, next_handler;                 /* runs of the two routes */
    int suspend_rc, resumed;
    int ok200, r1, r2, n408, close_hdr, eof;
    int cpu_ms;
    int released;                              /* the slot was released soon after the client left */
    int release_ms;                            /* ... this long after the client closed */
    int setup;
    int grew, flooded;                         /* server memory taken, and bytes sent, by a flood */
    int stop_ms;                               /* how long the stop took to end the run */
    int st_after;                              /* the connection's state once the answer is out, or */
    int st_before, refused;                    /* ... around refused writer calls */
    int got;                                   /* bytes the client received */
    int slot_changed;                          /* the refused writers changed the slot (KlHttpConn) */
    int slot_state;                            /* the slot's state when they ran */
    int completion;                            /* the loop is a completion loop */
    int body_intact;                           /* the large answer's body arrived byte for byte */
    int withdrawn_tries, withdrawn_rc;         /* kl_async_suspend from a timer (withdrawn in 3.6.2) */
    int withdrawn_changed, withdrawn_state;    /* ... changed the slot; the slot's state then */
} Result;

static KlHttpServer g_srv;
static KlAsyncOp g_op;
static const Case *g_c;
static Result g_r;
static const KlHttpRequest *g_req;
static KlHttpConn *g_conn;
static int g_complete;                         /* atomic: on_complete ran */
static int g_answered;                         /* atomic: the answering callback ran */
static int g_destroyed;                        /* atomic: the reader was destroyed */
static KlHttpBodyReader g_reader;
static int g_port;                             /* atomic: the loop runs, on this port */
static int g_started;                          /* atomic: the run returned */

/* What the server holds (read by the test thread while the loop waits). */
static int g_mem;                              /* atomic */
static void *m_malloc(void *u, size_t n) {
    (void)u; T_STORE(g_mem, T_LOAD(g_mem) + (int)n); return malloc(n);
}
static void *m_realloc(void *u, void *p, size_t o, size_t n) {
    (void)u; T_STORE(g_mem, T_LOAD(g_mem) + (int)n - (int)o); return realloc(p, n);
}
static void m_free(void *u, void *p, size_t n) {
    (void)u;
    if (p) { T_STORE(g_mem, T_LOAD(g_mem) - (int)n); free(p); }
}
static KlAllocator g_alloc = { .malloc = m_malloc, .realloc = m_realloc, .free = m_free };

/* Runs on the loop once it serves: publishes the port to the test thread. */
static void port_timer(void *ud) { (void)ud; T_STORE(g_port, kl_http_server_bound_port(&g_srv)); }

static void server_thread(void *arg) {
    (void)arg;
    (void)kl_http_server_run(&g_srv);
    T_STORE(g_started, 1);
}

static void build_answer(KlHttpConn *c) {
    kl_http_response_json(kl_http_conn_response(c), 200, "{\"r\":1}", 7);
}
static void answer_timer(void *ud);
static void suspend_now(void);
static int g_awaited;
static int g_defer_to_handler;                 /* on_complete could not suspend: the handler does */
static void op_resume(KlAsyncOp *op, void *ud) {
    (void)ud;
    if (g_c->answer == A_SUSPEND_MID) {        /* suspended with the body still coming: read on */
        g_r.resumed++;
        if (g_c->pause) kl_http_request_resume_body(g_req);   /* from the resume's own frame */
        kl_http_request_await_body(g_req);
        return;
    }
    if (g_c->answer == A_AWAIT_AGAIN && !g_awaited) {   /* asks for more of a body that is complete */
        g_awaited = 1;
        kl_http_request_await_body(g_req);
        suspend_now();                         /* and answers later: suspended from this frame */
        (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), ANSWER_MS, answer_timer, NULL);
        return;
    }
    g_r.resumed++;
    build_answer(op->conn);
}
static void op_cancel(KlAsyncOp *op, void *ud) { (void)op; (void)ud; }
static void resume_timer(void *ud) {
    (void)ud;
    if (g_r.destroys == 0) kl_http_request_resume_body(g_req);
}
static void suspend_now(void) {
    memset(&g_op, 0, sizeof g_op);
    g_op.on_resume = op_resume;
    g_op.on_cancel = op_cancel;
    g_r.suspend_rc = kl_async_suspend(&g_srv, g_conn, &g_op);
}
/* What 3.6.1 described for code outside a frame, withdrawn in 3.6.2: suspend the request from a timer
 * (and complete that op). The suspension is refused and changes nothing; the complete of an op that
 * never became pending does nothing either. */
static KlAsyncOp g_wop;
static KlHttpConn g_wslot;
static void withdrawn_try(void *ud) {
    (void)ud;
    if (g_r.destroys) return;
    memcpy(&g_wslot, g_conn, sizeof g_wslot);
    g_r.withdrawn_state = (int)g_conn->state;
    memset(&g_wop, 0, sizeof g_wop);
    g_wop.on_resume = op_resume;
    g_r.withdrawn_rc = kl_async_suspend(&g_srv, g_conn, &g_wop);
    if (g_r.withdrawn_rc == 0) kl_async_complete(&g_srv, &g_wop);
    g_r.withdrawn_changed = memcmp(&g_wslot, g_conn, sizeof g_wslot) != 0;
    g_r.withdrawn_tries++;
    if (g_c->answer == A_WITHDRAWN) T_STORE(g_answered, 1);
}
/* The answer: the op the request was suspended with, from inside a frame (on_complete, the handler, a
 * resume, on_data), is completed from this timer. */
static void answer_timer(void *ud) {
    (void)ud;
    if (g_r.destroys == 0) {                   /* not if the connection already ended */
        const int again = g_c->answer == A_AWAIT_AGAIN && !g_awaited;
        kl_async_complete(&g_srv, &g_op);
        if (again) return;
    }
    T_STORE(g_answered, 1);
}

static void after_answer(void *ud) {       /* what the connection does once the answer is out */
    (void)ud;
    KlHttpConn *c = kl_http_request_conn(g_req);
    g_r.st_after = c ? (int)c->state : -1;
    T_STORE(g_answered, 1);
}
static void mid_resume(void *ud) {
    (void)ud;
    kl_async_complete(&g_srv, &g_op);
    if (g_c->answer == A_SUSPEND_MID_ANSWER)
        (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 150, after_answer, NULL);
    else
        T_STORE(g_answered, 1);
}
static void mid_suspend(void) {             /* from on_data: a frame of the request */
    suspend_now();
    (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 290, mid_resume, NULL);
}
/* Not a frame that drives the connection: the answer may not be sent, but the wait still ends. */
static void send_outside(void *ud) {
    (void)ud;
    if (g_r.destroys) return;
    build_answer(g_conn);
    kl_http_request_send_response(g_req);
}

/* The request writers called where no frame drives the request: they must change nothing. */
static KlHttpConn g_slot_before;
static void try_writers(void) {
    KlHttpConn *c = kl_http_request_conn(g_req);
    g_r.st_before = c ? (int)c->state : -1;
    memcpy(&g_slot_before, g_conn, sizeof g_slot_before);   /* the slot, whether or not still named */
    g_r.slot_state = (int)g_conn->state;
    kl_http_request_send_response(g_req);
    kl_http_request_await_body(g_req);
    g_r.slot_changed = memcmp(&g_slot_before, g_conn, sizeof g_slot_before) != 0;
    g_r.st_after = c ? (int)c->state : -1;
    g_r.refused++;
    T_STORE(g_answered, 1);
}
static void refuse_timer(void *ud) { (void)ud; if (!g_r.refused) try_writers(); }
static KlThreadPool *g_pool;
static void pool_work(void *ud) { (void)ud; }
static void pool_done(void *ud) {             /* on the loop thread, after the op's work */
    (void)ud;
    kl_async_complete(&g_srv, &g_op);
    try_writers();
    T_STORE(g_answered, 1);
}
#define BIG_BODY (4u << 20)
static char *g_big;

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
    if (g_r.completes) g_r.after_complete++;
    g_r.datas++;
    g_r.bytes += n;
    if ((g_c->answer == A_SUSPEND_MID || g_c->answer == A_SUSPEND_MID_ANSWER) && g_r.datas == 1)
        mid_suspend();
    if (g_c->answer == A_WITHDRAWN_MID && g_r.datas == 1)   /* half the body read, the rest coming */
        (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 40, withdrawn_try, NULL);
    if (g_c->pause) {
        kl_http_request_pause_body(g_req);
        if (!g_unpause_armed) {
            g_unpause_armed = 1;
            (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), ANSWER_MS / 8, unpause_timer, NULL);
        }
    }
    return 0;
}
static void rd_on_complete(KlHttpBodyReader *self) {
    (void)self;
    if (g_r.completes) g_r.after_complete++;
    if (g_r.completes++) return;
    if (g_c->pause) kl_http_request_pause_body(g_req);   /* complete with the read paused */
    if (g_c->answer == A_REFUSE_TIMER) {       /* refused at 60 ms; no frame answers it: the deadline */
        (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 60, refuse_timer, NULL);
    } else if (g_c->answer == A_WITHDRAWN) {   /* the withdrawn answer from a timer; then the deadline */
        (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 60, withdrawn_try, NULL);
    } else if (g_c->answer == A_REFUSE_SUSPENDED) {   /* in a frame, but the request waits on its op */
        suspend_now();
        try_writers();
        (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), ANSWER_MS, answer_timer, NULL);
    } else if (g_c->answer == A_REFUSE_DONE_FN) {
        suspend_now();
        KlWorkItem w = { .work_fn = pool_work, .done_fn = pool_done, .user_data = NULL };
        (void)kl_thread_pool_submit(g_pool, &w);
    } else if (g_c->answer == A_REFUSE_SENDING) {   /* a large answer; the writers while it goes out */
        KlHttpResponse *res = kl_http_conn_response(g_conn);
        kl_http_response_status(res, 200);
        (void)kl_http_response_body_borrow(res, g_big, BIG_BODY);
        kl_http_request_send_response(g_req);
        (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 30, refuse_timer, NULL);
    } else if (g_c->answer == A_REFUSE_STALE) {     /* answered now; the writers once it is released */
        build_answer(g_conn);
        kl_http_request_send_response(g_req);
        (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 300, refuse_timer, NULL);
    } else if (g_c->answer == A_SEND_OUTSIDE) {
        (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 60, send_outside, NULL);
    } else if (g_c->answer == A_INLINE || g_c->answer == A_SUSPEND_MID || g_c->answer == A_WITHDRAWN_MID) {
        build_answer(g_conn);
        kl_http_request_send_response(g_req);
    } else if (g_c->answer != A_NEVER) {
        /* Answered later: suspended here, while on_complete still handles the request (3.6.2: a
         * timer can no longer suspend it), and completed from answer_timer. */
        if (g_c->answer == A_RESUME_INSIDE || g_c->answer == A_RESUME_INSIDE_SUSPEND) kl_http_request_resume_body(g_req);
        suspend_now();
        if (g_r.suspend_rc != 0) {             /* a streaming route's body read with its head ends */
            g_defer_to_handler = 1;            /* before its handler runs: that frame suspends */
            T_STORE(g_complete, 1);
            return;
        }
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
    kl_http_request_await_body(req);
    if (g_defer_to_handler) {                  /* the body ended before this handler ran */
        g_defer_to_handler = 0;
        suspend_now();
        (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), ANSWER_MS, answer_timer, NULL);
        return;
    }
    if (g_c->framing == F_NONE) {              /* no reader: the handler plays its part */
        g_req = req;
        g_conn = kl_http_request_conn(req);
        if (g_c->answer == A_WITHDRAWN) {
            (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 60, withdrawn_try, NULL);
        } else if (g_c->answer != A_NEVER) {
            suspend_now();                     /* from the handler's frame */
            (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), ANSWER_MS, answer_timer, NULL);
        }
        T_STORE(g_complete, 1);
    }
}

/* The plain route's handler suspends; the resume answers and awaits a body (it declares none). */
static int g_next_awaits;
static KlAsyncOp g_next_op;
static const KlHttpRequest *g_next_req;
static void next_resume(KlAsyncOp *op, void *ud) {
    (void)ud;
    kl_http_response_json(kl_http_conn_response(op->conn), 200, "{\"r\":2}", 7);
    kl_http_request_await_body(g_next_req);              /* a plain route: nothing to await */
}
static void next_complete(void *ud) { (void)ud; kl_async_complete(&g_srv, &g_next_op); }
static void next_handler(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    g_r.next_handler++;
    if (g_next_awaits) {
        memset(&g_next_op, 0, sizeof g_next_op);
        g_next_op.on_resume = next_resume;
        g_next_req = req;
        if (kl_async_suspend(&g_srv, kl_http_request_conn(req), &g_next_op) == 0) {
            (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 20, next_complete, NULL);
            return;
        }
    }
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
                     c->framing == F_CL ? "Content-Length: 256\r\n" :
                     c->framing == F_CHUNKED ? "Transfer-Encoding: chunked\r\n" : "",
                     c->close ? "Connection: close\r\n" : c->http10 ? "Connection: keep-alive\r\n" : "");
    memcpy(m, h, (size_t)n);
    memset(m + n, 'p', (size_t)(UNIT - 4 - n));
    memcpy(m + UNIT - 4, "\r\n\r\n", 4);
    char *b = m + UNIT;
    if (c->framing == F_NONE) return UNIT;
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
    static char in[BIG_BODY + 8192];
    char msg[4 * UNIT];
    size_t got = 0;
    in[0] = 0;                                 /* nothing received yet */
    memset(&g_r, 0, sizeof g_r);
    g_unpause_armed = 0;
    g_r.suspend_rc = -99;
    g_c = &c;
    g_req = NULL;
    g_conn = NULL;
    T_STORE(g_complete, 0);
    T_STORE(g_answered, 0);
    T_STORE(g_destroyed, 0);
    g_awaited = 0;
    g_defer_to_handler = 0;
    T_STORE(g_port, 0);
    T_STORE(g_started, 0);
    T_STORE(g_mem, 0);

    size_t first = make_first(&c, msg);
    size_t nnext = make_next(c.next, msg + first);
    size_t together = c.when == G_AFTER ? first : first + nnext;
    KlTlsConfig tc = { .factory = mock_tls_create };
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4,
                               .tls = c.tls ? &tc : NULL, .alloc = &g_alloc };
    if (c.answer == A_NEVER) cfg.header_timeout_ms = -1;   /* the head's deadline plays no part */
    /* The answer comes after a suspension: a half-closed client is still answered only under
     * RESET_ONLY (the default policy cancels a suspension at the client's FIN). */
    if (c.next == N_FIN) cfg.suspended_hangup = KL_HTTP_SUSPEND_HANGUP_RESET_ONLY;
    if (c.stop == S_DRAIN) cfg.drain_timeout_ms = 2000;
    cfg.read_timeout_ms = c.answer == A_NEVER || c.answer == A_SEND_OUTSIDE || c.answer == A_REFUSE_TIMER ||
                          c.answer == A_WITHDRAWN
                              ? STALL_TIMEOUT_MS : 20000;   /* body_timeout_ms: the same */
    cfg.reject_drain_timeout_ms = 20000;       /* a drain ends by what the client does, not by time */
    /* Plaintext reads what is there; TLS at most this much at a time. */
    size_t unit = c.when == G_SAME_READ ? 4 * UNIT : c.where == W_WITH_HEAD ? 2 * UNIT : UNIT;
    if (c.when == G_SAME_READ && c.where == W_LATER) unit = UNIT + UNIT / 2;   /* head+half, half+next */
    mock_tls_read_max = mock_tls_sock_serve_max = unit;
    mock_tls_split_record = c.tls && c.answer != A_SUSPEND_MID && c.answer != A_SUSPEND_MID_ANSWER &&
                            c.answer != A_WITHDRAWN_MID
                            ? together : 0;

    if (kl_http_server_init(&g_srv, &cfg) != 0) return g_r;
    g_r.completion = (kl_event_caps(&g_srv.ev.loop) & KL_EVENT_CAP_COMPLETION) != 0;
    int routes = c.route == R_ASYNC
        ? kl_http_server_route_streaming_async(&g_srv, "POST", "/up", up_handler, NULL, rd_factory)
        : kl_http_server_route_streaming(&g_srv, "POST", "/up", up_handler, NULL, rd_factory);
    routes |= kl_http_server_route(&g_srv, "GET", "/next", next_handler, NULL, NULL);
    (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 1, port_timer, NULL);
    if (c.answer == A_REFUSE_DONE_FN) {
        KlThreadPoolConfig pc = { .num_workers = 1, .queue_capacity = 4 };
        g_pool = kl_thread_pool_create(kl_http_server_event_ctx(&g_srv), &pc);
    }
    if (c.answer == A_REFUSE_SENDING && !g_big) {
        g_big = malloc(BIG_BODY);
        if (g_big) memset(g_big, 'x', BIG_BODY);
    }
    KlPlatThread tid;
    if (routes != 0 || kl_plat_thread_create(&tid, server_thread, NULL) != 0) {
        kl_http_server_free(&g_srv);
        return g_r;
    }
    (void)wait_flag(&g_port, 3000);
    KlSocketHandle fd = T_LOAD(g_port) > 0 ? dial(T_LOAD(g_port)) : KL_INVALID_SOCKET;
    if (kl_handle_valid(fd)) {
        g_r.setup = 1;
        const int mid = c.answer == A_SUSPEND_MID ||   /* half of the body while suspended */
                        c.answer == A_SUSPEND_MID_ANSWER || c.answer == A_WITHDRAWN_MID;
        if (mid || (!c.tls && c.where == W_LATER)) {    /* the head alone, then the rest */
            size_t cut = mid || c.when == G_SAME_READ ? UNIT + UNIT / 2 : UNIT;
            (void)kl_test_sockwrite(fd, msg, cut);
            kl_test_sleep_ms(mid ? 140 : 60);
            if (c.answer != A_SUSPEND_MID_ANSWER)     /* that one never gets the rest of its body */
                (void)kl_test_sockwrite(fd, msg + cut, together - cut);
        } else {
            (void)kl_test_sockwrite(fd, msg, together);
        }
        if (c.answer != A_SUSPEND_MID_ANSWER) (void)wait_flag(&g_complete, 2000);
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
        if (c.next == N_FLOOD) {               /* all the client can send, until nothing takes it */
            static char junk[16384];
            memset(junk, 'G', sizeof junk);
            (void)kl_test_set_nonblock(fd);
            int m0 = T_LOAD(g_mem);
            while (g_r.flooded < (64 << 20) && kl_test_poll1(fd, 1, 100) > 0) {
                long n = kl_test_sockwrite(fd, junk, sizeof junk);
                if (n <= 0) break;
                g_r.flooded += (int)n;
            }
            g_r.grew = T_LOAD(g_mem) - m0;
        }
        if (c.stop != S_END) {
            int ms = 0;
            kl_http_server_stop(&g_srv);
            while (!T_LOAD(g_started) && ms < 6000) { kl_test_sleep_ms(5); ms += 5; }
            g_r.stop_ms = ms;
        }
        kl_test_sleep_ms(20);
        int c0 = cpu_ms();
        kl_test_sleep_ms(c.answer == A_NEVER ? STALL_TIMEOUT_MS / 2 : ANSWER_MS / 2);
        g_r.cpu_ms = cpu_ms() - c0;
        if (c.answer == A_SUSPEND_MID_ANSWER) (void)wait_flag(&g_answered, 2000);
        if (c.answer != A_INLINE && c.answer != A_NEVER && c.answer != A_SUSPEND_MID &&
            c.answer != A_SUSPEND_MID_ANSWER && c.answer != A_WITHDRAWN_MID &&
            c.answer != A_SEND_OUTSIDE && c.stop != S_NOW)
            (void)wait_flag(&g_answered, 2000);
        /* The answers: until the connection ends, or (kept alive) nothing comes for a while. */
        while (kl_handle_valid(fd) && got < sizeof in - 1) {
            int quiet = c.stop == S_NOW ? 50 : c.answer == A_NEVER || c.answer == A_REFUSE_TIMER ||
                        c.answer == A_WITHDRAWN ? 3000 : 600;
            if (c.answer == A_NEVER && c.when == G_SAME_READ && count_of(in, " 408 ")) break;
            if (kl_test_poll1(fd, 0, quiet) <= 0) break;
            long n = kl_test_sockread(fd, in + got, sizeof in - 1 - got);
            if (n <= 0) { g_r.eof = 1; break; }
            got += (size_t)n;
            in[got] = 0;
        }
        if (c.stop != S_NOW) {
            int ms = 0;
            if (kl_handle_valid(fd)) kl_test_closesock(fd);   /* the client leaves */
            fd = KL_INVALID_SOCKET;
            while (!T_LOAD(g_destroyed) && ms < 1500) { kl_test_sleep_ms(5); ms += 5; }
            g_r.released = T_LOAD(g_destroyed);
            g_r.release_ms = ms;
        }
    }
    in[got] = 0;
    kl_http_server_stop(&g_srv);
    kl_plat_thread_join(&tid);
    if (g_pool) { kl_thread_pool_free(g_pool); g_pool = NULL; }
    kl_http_server_free(&g_srv);
    if (kl_handle_valid(fd)) kl_test_closesock(fd);
    mock_tls_read_max = mock_tls_sock_serve_max = 0;
    mock_tls_split_record = 0;
    g_r.got = (int)got;
    if (c.answer == A_REFUSE_SENDING) {                /* the body after the head, byte for byte */
        const char *b = strstr(in, "\r\n\r\n");
        size_t at = b ? (size_t)(b + 4 - in) : got;
        g_r.body_intact = got - at == BIG_BODY && memcmp(in + at, g_big, BIG_BODY) == 0;
    }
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
        EXPECT_EQ((size_t)((c).framing == F_CL ? 256 : (c).framing ? 245 : 0), (r).bytes); \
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
        EXPECT_EQ(1, r.resumed);                                              \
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
/* the client finished sending: the answer still reaches it (suspended_hangup RESET_ONLY), and the reader
 * is not told of an error */
CASE_SERVED(plain_fin,              0, P(.next = N_FIN, .where = W_LATER, .when = G_AFTER))
CASE_SERVED(tls_fin,                0, T(.next = N_FIN, .where = W_LATER, .when = G_AFTER))

/* The next request's first bytes came in the read that ended the body: the connection ends with this
 * answer, which says so; the next request is not served, and nothing of it reaches this one. */
#define CASE_CLOSES(name, ...)                                                    \
    UTEST(http_body_complete, name) {                                             \
        Case c = { __VA_ARGS__, .next = N_GET, .when = G_SAME_READ };             \
        Result r = run_case(c);                                                   \
        CHECK_READER(r, c);                                                       \
        EXPECT_EQ(1, r.resumed);                                              \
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

/* A paused body resumed from inside on_complete, with the next request still to come: there is no body
 * left to read, so nothing is read for it and the next request is served after the answer. */
UTEST(http_body_complete, resume_inside_on_complete) {
    for (int i = 0; i < 16; i++) {
        Case c = { .tls = i & 1, .where = (i & 2) ? W_LATER : W_WITH_HEAD,
                   .framing = (i & 4) ? F_CHUNKED : F_CL, .next = N_GET, .when = G_AFTER, .pause = 1,
                   .answer = (i & 8) ? A_RESUME_INSIDE_SUSPEND : A_RESUME_INSIDE };
        Result r = run_case(c);
        CHECK_READER(r, c);
        EXPECT_EQ(1, r.resumed);
        EXPECT_EQ(1, r.r1);
        EXPECT_EQ(1, r.r2);
    }
}

/* Suspended with the body half read, the rest coming meanwhile: it waits for the resume that awaits
 * it, is delivered once and in order, and the next request follows the answer. */
UTEST(http_body_complete, suspended_mid_body) {
    for (int i = 0; i < 4; i++) {
        Case c = { .tls = i & 1, .framing = (i & 2) ? F_CHUNKED : F_CL, .next = N_GET, .where = W_LATER,
                   .when = G_AFTER, .answer = A_SUSPEND_MID };
        Result r = run_case(c);
        CHECK_READER(r, c);
        EXPECT_EQ(0, r.suspend_rc);
        EXPECT_EQ(1, r.resumed);
        EXPECT_EQ(1, r.r1);
        EXPECT_EQ(1, r.r2);
    }
}

/* Suspended with half of its body read and answered without awaiting the rest: the answer is sent
 * whole, and the connection is not kept for another request (it waits in the drain for the rest of the
 * body, then ends), on every loop and with TLS. A paused body resumed from the resume's frame reads on
 * as usual. */
UTEST(http_body_complete, answered_before_the_body_ended) {
    for (int tls = 0; tls < 2; tls++) {
        Case c = { .tls = tls, .framing = F_CL, .next = N_NONE, .where = W_LATER, .when = G_AFTER,
                   .answer = A_SUSPEND_MID_ANSWER };
        Result r = run_case(c);
        ASSERT_EQ(1, r.setup);
        EXPECT_EQ(0, r.suspend_rc);
        EXPECT_EQ(1, r.resumed);
        EXPECT_EQ(0, r.completes);
        EXPECT_EQ(0, r.errors);
        EXPECT_EQ(1, r.destroys);
        EXPECT_EQ(1, r.r1);
        EXPECT_NE((int)KL_HTTP_CONN_READING, r.st_after);   /* not kept for another request */
        EXPECT_TRUE(r.st_after == (int)KL_HTTP_CONN_DRAINING || r.st_after == (int)KL_HTTP_CONN_CLOSED);
        EXPECT_EQ(0, r.next_handler);
    }
}
UTEST(http_body_complete, suspended_mid_body_paused) {
    for (int i = 0; i < 4; i++) {
        Case c = { .tls = i & 1, .framing = (i & 2) ? F_CHUNKED : F_CL, .next = N_GET, .where = W_LATER,
                   .when = G_AFTER, .answer = A_SUSPEND_MID, .pause = 1 };
        Result r = run_case(c);
        CHECK_READER(r, c);
        EXPECT_EQ(1, r.resumed);
        EXPECT_EQ(1, r.r1);
        EXPECT_EQ(1, r.r2);
    }
}

/* The request writers called where no frame drives the request change nothing: from a timer while
 * the body waits for its answer, from a thread pool's done_fn after the op completed, from a timer while
 * a large answer is going out, on a request whose connection was released, and in a body callback on a
 * request that waits on its op (suspended). Each request gets
 * exactly one answer, and a kept-alive connection serves the next request. */
UTEST(http_body_complete, writers_refused_outside_a_frame) {
    static const int modes[] = { A_REFUSE_TIMER, A_REFUSE_DONE_FN, A_REFUSE_SENDING, A_REFUSE_STALE,
                                 A_REFUSE_SUSPENDED };
    for (int i = 0; i < 10; i++) {
        const int m = modes[i / 2];
        Case c = { .tls = i & 1, .framing = F_CHUNKED, .where = W_LATER, .when = G_AFTER,
                   .next = m == A_REFUSE_SENDING || m == A_REFUSE_STALE ? N_NONE : N_GET,
                   .close = m == A_REFUSE_STALE, .answer = m };
        Result r = run_case(c);
        CHECK_READER(r, c);
        EXPECT_EQ(1, r.refused);
        EXPECT_EQ(r.st_before, r.st_after);
        EXPECT_EQ(0, r.slot_changed);              /* state, response, request: all as they were */
        if (m == A_REFUSE_TIMER) {                 /* nothing drives it any more: the deadline ends it */
            EXPECT_EQ((int)KL_HTTP_CONN_READING_BODY, r.st_before);
            /* The next request is still unread when the 408 closes the connection: the reset may make
             * a Windows client discard the 408 (see CASE_ENDS), so it is not required to arrive. */
            EXPECT_LE(r.n408, 1);
            EXPECT_EQ(0, r.ok200);
            EXPECT_EQ(1, r.released);
        }
        if (m == A_REFUSE_DONE_FN || m == A_REFUSE_SUSPENDED) {
            if (m == A_REFUSE_SUSPENDED) EXPECT_EQ((int)KL_HTTP_CONN_SUSPENDED, r.st_before);
            EXPECT_EQ(2, r.ok200);
            EXPECT_EQ(1, r.r1);
            EXPECT_EQ(1, r.r2);
        }
        if (m == A_REFUSE_SENDING) {
#ifdef _WIN32
            /* Winsock takes a 4 MiB send whole at once, on a loopback peer that reads nothing, so a
             * plaintext answer can be out before the timer: the writers then meet the request over
             * (no connection named) and its slot waiting for the next request. Over TLS on a
             * completion loop the answer goes out record by record, so it is still being sent. */
            if (c.tls && r.completion) {
                EXPECT_EQ((int)KL_HTTP_CONN_SENDING, r.st_before);
            } else if (r.st_before == -1) {
                EXPECT_EQ((int)KL_HTTP_CONN_READING, r.slot_state);
            } else {
                EXPECT_EQ((int)KL_HTTP_CONN_SENDING, r.st_before);
            }
#else
            EXPECT_EQ((int)KL_HTTP_CONN_SENDING, r.st_before);
#endif
            EXPECT_EQ(1, r.ok200);
            EXPECT_GE(r.got, (int)BIG_BODY);           /* all of it */
            EXPECT_EQ(1, r.body_intact);
        }
        if (m == A_REFUSE_STALE) {
            EXPECT_EQ((int)KL_HTTP_CONN_CLOSED, r.st_before);
            EXPECT_EQ(1, r.ok200);
            EXPECT_EQ(1, r.r1);
        }
    }
}

/* A plain route's resume that awaits a body (its GET declares none) is answered as it stands: the
 * call does nothing there, so the request neither waits for a body nor ends in a 408. */
UTEST(http_body_complete, plain_route_await_is_answered) {
    for (int i = 0; i < 4; i++) {
        Case c = { .tls = i & 1, .framing = F_CHUNKED, .next = N_GET, .where = W_LATER,
                   .when = (i & 1) ? G_TOGETHER : G_AFTER, .route = (i & 2) ? R_STREAMING : R_ASYNC };
        g_next_awaits = 1;
        Result r = run_case(c);
        g_next_awaits = 0;
        CHECK_READER(r, c);
        EXPECT_EQ(1, r.next_handler);
        EXPECT_EQ(1, r.r2);                        /* answered: a body awaited would leave it unanswered */
        EXPECT_EQ(2, r.ok200);
    }
}

/* A plain POST with a body, read by a reader or not, whose resume answers and awaits the body: the
 * call does nothing, the answer goes out with the body the reader got, and the connection serves the
 * next request. The deadline is short, so a request left waiting for a body would show as a 408. */
static KlAsyncOp g_post_op;
static const KlHttpRequest *g_post_req;
static char g_post_seen[32];
static void post_resume(KlAsyncOp *op, void *ud) {
    (void)ud;
    const KlHttpBufReader *br = (const KlHttpBufReader *)g_post_req->body_reader;
    if (br && br->len < sizeof g_post_seen) { memcpy(g_post_seen, br->data, br->len); g_post_seen[br->len] = 0; }
    kl_http_response_json(kl_http_conn_response(op->conn), 200, "{\"r\":3}", 7);
    kl_http_request_await_body(g_post_req);
}
static void post_complete(void *ud) { (void)ud; kl_async_complete(&g_srv, &g_post_op); }
static void post_handler(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    memset(&g_post_op, 0, sizeof g_post_op);
    g_post_op.on_resume = post_resume;
    g_post_req = req;
    if (kl_async_suspend(&g_srv, kl_http_request_conn(req), &g_post_op) == 0)
        (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 20, post_complete, NULL);
}
UTEST(http_body_complete, plain_post_await_is_answered) {
    static const char post[] = "POST /p HTTP/1.1\r\nHost: x\r\nContent-Length: 11\r\n\r\nhello world";
    static const char get[] = "GET /next HTTP/1.1\r\nHost: x\r\n\r\n";
    for (int i = 0; i < 4; i++) {
        const int tls = i & 1, reader = (i & 2) != 0;
        KlTlsConfig tc = { .factory = mock_tls_create };
        KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4,
                                   .tls = tls ? &tc : NULL, .alloc = &g_alloc, .read_timeout_ms = 1000 };
        memset(&g_r, 0, sizeof g_r);
        g_post_seen[0] = 0;
        T_STORE(g_port, 0);
        mock_tls_read_max = mock_tls_sock_serve_max = 0;
        mock_tls_split_record = 0;
        ASSERT_EQ(0, kl_http_server_init(&g_srv, &cfg));
        ASSERT_EQ(0, kl_http_server_route(&g_srv, "POST", "/p", post_handler, NULL,
                                          reader ? kl_http_body_reader_buffer : NULL));
        ASSERT_EQ(0, kl_http_server_route(&g_srv, "GET", "/next", next_handler, NULL, NULL));
        (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 1, port_timer, NULL);
        KlPlatThread tid;
        ASSERT_EQ(0, kl_plat_thread_create(&tid, server_thread, NULL));
        (void)wait_flag(&g_port, 3000);
        KlSocketHandle fd = dial(T_LOAD(g_port));
        ASSERT_TRUE(kl_handle_valid(fd));
        static char in[8192];
        size_t got = 0;
        in[0] = 0;
        for (int step = 0; step < 2; step++) {          /* the POST, then (once answered) a GET */
            const char *m = step ? get : post;
            if (step && !strstr(in, "{\"r\":3}")) break;
            (void)kl_test_sockwrite(fd, m, strlen(m));
            while (got < sizeof in - 1 && kl_test_poll1(fd, 0, 2500) > 0) {   /* past the 1 s deadline */
                long n = kl_test_sockread(fd, in + got, sizeof in - 1 - got);
                if (n <= 0) break;
                got += (size_t)n;
                in[got] = 0;
                if (strstr(in, step ? "{\"r\":2}" : "{\"r\":3}")) break;
            }
        }
        kl_test_closesock(fd);
        kl_http_server_stop(&g_srv);
        kl_plat_thread_join(&tid);
        kl_http_server_free(&g_srv);
        EXPECT_EQ(1, count_of(in, "{\"r\":3}"));        /* the POST answered */
        EXPECT_EQ(1, count_of(in, "{\"r\":2}"));        /* then the next request served */
        EXPECT_EQ(0, count_of(in, " 408 "));
        if (reader) EXPECT_STREQ("hello world", g_post_seen);
    }
}

/* An answer from outside any frame that drives the connection: sent or not, the slot is released by
 * the idle deadline, and nothing more was read for the request. */
UTEST(http_body_complete, answer_outside_a_frame_is_bounded) {
    for (int i = 0; i < 4; i++) {
        Case c = { .tls = i & 1, .framing = (i & 2) ? F_CHUNKED : F_CL, .next = N_NONE, .where = W_LATER,
                   .answer = A_SEND_OUTSIDE };
        Result r = run_case(c);
        CHECK_READER(r, c);
        EXPECT_LE(r.r1, 1);
        EXPECT_EQ(1, r.released);
    }
}

/* A streaming request with no body: what follows it is the next request, served after the answer. */
UTEST(http_body_complete, no_body_serves_next) {
    for (int i = 0; i < 8; i++) {
        Case c = { .tls = i & 1, .framing = F_NONE, .next = N_GET, .where = W_WITH_HEAD,
                   .when = (i & 2) ? G_AFTER : G_SAME_READ, .route = (i & 4) ? R_STREAMING : R_ASYNC };
        Result r = run_case(c);
        ASSERT_EQ(1, r.setup);
        EXPECT_EQ(1, r.handler);
        EXPECT_EQ(0, r.errors + r.completes + r.datas);
        EXPECT_EQ(1, r.resumed);
        EXPECT_EQ(1, r.r1);
        EXPECT_LT(r.cpu_ms, 90);
        EXPECT_EQ(c.when == G_AFTER, r.r2);          /* taken in the head's own read: answer, close */
        EXPECT_EQ(c.when != G_AFTER, r.close_hdr);
    }
}
UTEST(http_body_complete, no_body_never_answered) {
    for (int tls = 0; tls < 2; tls++) {
        Case c = { .tls = tls, .framing = F_NONE, .next = N_NONE, .where = W_WITH_HEAD, .answer = A_NEVER };
        Result r = run_case(c);
        ASSERT_EQ(1, r.setup);
        EXPECT_EQ(1, r.handler);
        EXPECT_EQ(1, r.n408);
        EXPECT_EQ(1, r.eof);
        EXPECT_LT(r.cpu_ms, 90);
    }
}

/* While the answer is pending the client may send all it likes: nothing is taken, so the server's
 * memory does not grow with it, and the deadline still ends the wait. */
UTEST(http_body_complete, wait_is_bounded) {
    for (int i = 0; i < 4; i++) {
        Case c = { .tls = i & 1, .framing = (i & 2) ? F_CHUNKED : F_CL, .next = N_FLOOD, .where = W_LATER,
                   .when = G_AFTER, .answer = A_NEVER };
        Result r = run_case(c);
        CHECK_READER(r, c);
        EXPECT_GT(r.flooded, 0);
        EXPECT_LT(r.flooded, (64 << 20));
        EXPECT_LT(r.grew, 4096);
        EXPECT_EQ(1, r.released);
        EXPECT_EQ(0, r.next_handler);
    }
}

/* The idle deadline that bounds the wait cannot be turned off. */
UTEST(http_body_complete, idle_deadline_always_set) {
    static const int v[] = { 0, -1 };
    for (int i = 0; i < 2; i++) {
        KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 1 };
        cfg.read_timeout_ms = cfg.body_timeout_ms = v[i];
        cfg.header_timeout_ms = -1;
        ASSERT_EQ(0, kl_http_server_init(&g_srv, &cfg));
        int t = g_srv.config.read_timeout_ms;
        kl_http_server_free(&g_srv);
        EXPECT_GT(t, 0);
    }
}

/* A stop does not wait for the pending answer (no drain configured); a drain does, and then ends. */
UTEST(http_body_complete, stop_while_waiting) {
    for (int tls = 0; tls < 2; tls++) {
        Case c = { .tls = tls, .next = N_GET, .where = W_LATER, .when = G_AFTER, .answer = A_NEVER,
                   .stop = S_NOW };
        Result r = run_case(c);
        ASSERT_EQ(1, r.setup);
        EXPECT_EQ(1, r.completes);
        EXPECT_EQ(0, r.errors + r.after_complete);
        EXPECT_EQ(1, r.destroys);
        EXPECT_LT(r.stop_ms, 500);
    }
}
UTEST(http_body_complete, drain_while_waiting) {
    for (int tls = 0; tls < 2; tls++) {
        Case c = { .tls = tls, .next = N_NONE, .where = W_LATER, .stop = S_DRAIN };
        Result r = run_case(c);
        CHECK_READER(r, c);
        EXPECT_EQ(1, r.r1);
        EXPECT_EQ(1, r.eof);
        EXPECT_LT(r.stop_ms, 1500);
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
        EXPECT_LE(r.r1, c.answer != A_NEVER);                                     \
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

/* Never answered, with the next request read together with the body's end: the client gets the 408,
 * and once it closes the connection the slot is released at once: not at the drain's deadline, nor
 * at a later timeout sweep (once a second), so every one of several runs must be quick. */
UTEST(http_body_complete, never_answered_input_taken) {
    for (int i = 0; i < 6; i++) {
        Case c = { .tls = i & 1, .framing = F_CHUNKED, .next = N_GET, .where = W_LATER, .when = G_SAME_READ,
                   .answer = A_NEVER };
        Result r = run_case(c);
        CHECK_READER(r, c);
        EXPECT_EQ(1, r.n408);
        EXPECT_EQ(0, r.next_handler);
        EXPECT_EQ(1, r.released);
        EXPECT_LT(r.release_ms, 250);
    }
}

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

/* Withdrawn in 3.6.2: answering a waiting request from outside its frames by suspending it from a
 * timer (3.6.1's kl_http_request_send_response documentation) and completing that op. The suspension
 * is refused (-1) and changes nothing in the slot; the request, which nothing drives any more, ends at
 * its deadline with a 408 and its slot is released. Every route, framing and transport. */
UTEST(http_body_complete, withdrawn_timer_suspend_is_refused) {
    for (int i = 0; i < 8; i++) {
        Case c = { .tls = i & 1, .framing = (i & 2) ? F_CHUNKED : F_CL, .route = (i & 4) ? R_STREAMING : R_ASYNC,
                   .next = N_NONE, .where = W_LATER, .answer = A_WITHDRAWN };
        Result r = run_case(c);
        CHECK_READER(r, c);
        EXPECT_EQ(1, r.withdrawn_tries);
        EXPECT_EQ(-1, r.withdrawn_rc);
        EXPECT_EQ(0, r.withdrawn_changed);
        EXPECT_EQ((int)KL_HTTP_CONN_READING_BODY, r.withdrawn_state);
        EXPECT_EQ(0, r.resumed);
        EXPECT_EQ(0, r.ok200);
        EXPECT_EQ(1, r.n408);
        EXPECT_EQ(1, r.released);
    }
}
/* The same for a streaming request that declares no body (the handler waits for the answer). */
UTEST(http_body_complete, withdrawn_timer_suspend_no_body_is_refused) {
    for (int i = 0; i < 4; i++) {
        Case c = { .tls = i & 1, .framing = F_NONE, .route = (i & 2) ? R_STREAMING : R_ASYNC, .next = N_NONE,
                   .where = W_WITH_HEAD, .answer = A_WITHDRAWN };
        Result r = run_case(c);
        ASSERT_EQ(1, r.setup);
        EXPECT_EQ(1, r.handler);
        EXPECT_EQ(1, r.withdrawn_tries);
        EXPECT_EQ(-1, r.withdrawn_rc);
        EXPECT_EQ(0, r.withdrawn_changed);
        EXPECT_EQ(0, r.ok200);
        EXPECT_EQ(1, r.n408);
    }
}
/* With half of the body read and the rest coming: a timer's suspension is refused and changes
 * nothing; the body is read on, on_complete answers from its own frame, and the next request is served. */
UTEST(http_body_complete, withdrawn_timer_suspend_mid_body_is_refused) {
    for (int i = 0; i < 4; i++) {
        Case c = { .tls = i & 1, .framing = (i & 2) ? F_CHUNKED : F_CL, .next = N_GET, .where = W_LATER,
                   .when = G_AFTER, .answer = A_WITHDRAWN_MID };
        Result r = run_case(c);
        CHECK_READER(r, c);
        EXPECT_EQ(1, r.withdrawn_tries);
        EXPECT_EQ(-1, r.withdrawn_rc);
        EXPECT_EQ(0, r.withdrawn_changed);
        EXPECT_EQ((int)KL_HTTP_CONN_READING_BODY, r.withdrawn_state);
        EXPECT_EQ(1, r.r1);
        EXPECT_EQ(1, r.r2);
    }
}

UTEST_MAIN();
