/*
 * test_http_end_keepalive.c: kl_http_request_end_keepalive (http_request.h).
 *
 * The contract, case by case:
 *   - authority is the writers' frame rule and nothing else: the innermost frame on the calling
 *     thread drives the request's connection (its own frame; a hand-off thread after
 *     kl_http_server_exec_transfer_in). No frame, a frame of another connection of this server or
 *     of another server on top, and a hand-off thread without transfer_in are refused (-1);
 *   - the state table: handling a request (PROCESSING, READING_BODY, SENDING, SUSPENDED) ends
 *     keep-alive; draining or closing returns 0 and changes nothing; upgraded or not handling a
 *     request (the next request, a released slot, an HTTP/2 stream's request) is refused;
 *   - a refusal changes nothing; the call is idempotent and monotone;
 *   - the head: uncommitted, it says Connection: close; committed (a stream head, a partial
 *     buffered send, a head posted to a completion loop), its bytes stay as they were;
 *   - on the wire, on every loop: the response is the connection's last (a pipelined request is
 *     never answered, also one held in the TLS engine), the upgrades are declined after a pre-body
 *     call (WebSocket: the handshake refusal; h2c: served over HTTP/1.1) and taken without it;
 *     calls from a timer, a watcher, a done_fn, on_deadline, on_cancel and another connection's
 *     handler are refused and the connection is reused; a suspended request, an on_resume, a cut
 *     and a refused body, a graceful drain, HEAD and HTTP/1.0; and an on_resume run by
 *     kl_thread_pool_free after kl_http_server_run returned.
 */
#include "utest.h"
#include <keel/keel.h>
#include <keel/async.h>
#include <keel/thread_pool.h>
#include <keel/wakeup.h>
#include <keel/websocket_server.h>
#include <keel/http2_server.h>
#include "net_compat.h"
#include "platform_thread.h"
#include "event_caps.h"
#include "http_conn_internal.h"
#include "http_proto_hooks.h"
#include "atomic_flags.h"
#include "mock_tls.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

/* ── Part 1: the call on connections driven by hand ─────────────────────────────────────────── */

static void hs_init(KlHttpServer *s, int n) {
    memset(s, 0, sizeof *s);
    s->listen_fd = -1;
    s->alloc_storage = kl_allocator_default();
    s->ev.alloc = &s->alloc_storage;
    (void)kl_event_ctx_init(&s->ev, &s->alloc_storage);
    (void)kl_internal_http_conn_pool_init(&s->pool, n, &s->alloc_storage);
    for (int i = 0; i < n; i++) {
        s->pool.conns[i].parser = kl_http1_parser_llhttp(&s->alloc_storage);
        s->pool.conns[i].stream.ctx = &s->ev;
    }
}
static void hs_free(KlHttpServer *s) {
    for (int i = 0; i < s->pool.capacity; i++) s->pool.conns[i].stream.fd = -1;
    kl_event_ctx_free(&s->ev);
    kl_internal_http_conn_pool_free(&s->pool);
}
/* A connection handling a keep-alive request (as conn_init_response leaves it). */
static KlHttpConn *hs_conn(KlHttpServer *s, int i) {
    KlHttpConn *c = &s->pool.conns[i];
    c->state = KL_HTTP_CONN_PROCESSING;
    c->req._server_ctx = c;
    c->req.keep_alive = 1;
    c->res.keep_alive = 1;
    c->res.close_notice = 0;
    c->res.headers_sent = 0;
    c->res.send_offset = 0;
    c->keepalive_ended = 0;
    c->comp_closing = 0;
    return c;
}
typedef struct { int state, req_ka, res_ka, notice, ended; void *ctx; } Snap;
static Snap snap(const KlHttpConn *c) {
    Snap s;
    s.state = (int)c->state; s.req_ka = c->req.keep_alive; s.res_ka = c->res.keep_alive;
    s.notice = c->res.close_notice; s.ended = c->keepalive_ended; s.ctx = c->req._server_ctx;
    return s;
}
static int same(Snap a, Snap b) {                 /* field by field: a copy need not keep padding */
    return a.state == b.state && a.req_ka == b.req_ka && a.res_ka == b.res_ka &&
           a.notice == b.notice && a.ended == b.ended && a.ctx == b.ctx;
}
static int ended_uncommitted(const KlHttpConn *c) {
    return c->req.keep_alive == 0 && c->res.keep_alive == 0 && c->res.close_notice == 1 &&
           c->keepalive_ended == 1;
}

UTEST(end_keepalive, authority_is_the_innermost_frame_on_the_calling_thread) {
    KlHttpServer s1, s2;
    hs_init(&s1, 2);
    hs_init(&s2, 1);
    KlHttpConn *a = hs_conn(&s1, 0), *b = hs_conn(&s1, 1), *x = hs_conn(&s2, 0);
    Snap before = snap(a);
    EXPECT_EQ(kl_http_request_end_keepalive(&a->req), -1);            /* no frame */
    EXPECT_TRUE(same(before, snap(a)));
    KlHttpFrame fa = kl_http_conn_frame_enter(a);
    KlHttpFrame fb = kl_http_conn_frame_enter(b);                      /* this server's, on top */
    EXPECT_EQ(kl_http_request_end_keepalive(&a->req), -1);
    EXPECT_TRUE(same(before, snap(a)));
    kl_http_conn_frame_leave(b, fb);
    KlHttpFrame fx = kl_http_conn_frame_enter(x);                      /* another server's, on top */
    EXPECT_EQ(kl_http_request_end_keepalive(&a->req), -1);
    EXPECT_TRUE(same(before, snap(a)));
    kl_http_conn_frame_leave(x, fx);
    EXPECT_EQ(kl_http_request_end_keepalive(&a->req), 0);              /* a's own frame again */
    EXPECT_TRUE(ended_uncommitted(a));
    EXPECT_EQ(b->req.keep_alive, 1);                                   /* nobody else's */
    EXPECT_EQ(x->req.keep_alive, 1);
    kl_http_conn_frame_leave(a, fa);
    hs_free(&s1);
    hs_free(&s2);
}

static KlHttpServer *ho_srv;
static KlHttpConn *ho_conn;
static int ho_without = 99, ho_with = 99, ho_after = 99;
static Snap ho_snap_without, ho_snap_before;
static void ho_thread(void *u) {
    (void)u;
    ho_snap_before = snap(ho_conn);
    ho_without = kl_http_request_end_keepalive(&ho_conn->req);       /* no transfer_in: refused */
    ho_snap_without = snap(ho_conn);
    KlHttpServerExecOwner p = kl_http_server_exec_transfer_in(ho_srv);
    ho_with = kl_http_request_end_keepalive(&ho_conn->req);          /* the loop's frame: accepted */
    kl_http_server_exec_transfer_out(ho_srv, p);
    ho_after = kl_http_request_end_keepalive(&ho_conn->req);         /* given back: refused */
}
UTEST(end_keepalive, a_hand_off_thread_acts_only_after_transfer_in) {
    KlHttpServer s;
    hs_init(&s, 1);
    ho_srv = &s;
    ho_conn = hs_conn(&s, 0);
    ho_without = ho_with = ho_after = 99;
    KlHttpFrame f = kl_http_conn_frame_enter(ho_conn);                 /* the loop thread, blocked */
    KlPlatThread t;
    ASSERT_EQ(kl_internal_plat_thread_create(&t, ho_thread, NULL), 0);
    kl_internal_plat_thread_join(&t);
    kl_http_conn_frame_leave(ho_conn, f);
    EXPECT_EQ(ho_without, -1);
    EXPECT_TRUE(same(ho_snap_before, ho_snap_without));
    EXPECT_EQ(ho_with, 0);
    EXPECT_EQ(ho_after, -1);
    EXPECT_TRUE(ended_uncommitted(ho_conn));
    hs_free(&s);
}

/* Every connection state, in a frame that drives the connection. */
UTEST(end_keepalive, the_state_table) {
    static const struct { KlHttpConnState st; int rc, changes; } T[] = {
        { KL_HTTP_CONN_PROCESSING,    0, 1 },
        { KL_HTTP_CONN_READING_BODY,  0, 1 },
        { KL_HTTP_CONN_SENDING,       0, 1 },
        { KL_HTTP_CONN_SUSPENDED,     0, 1 },
        { KL_HTTP_CONN_DRAINING,      0, 0 },
        { KL_HTTP_CONN_CLOSED,        0, 0 },
        { KL_HTTP_CONN_WEBSOCKET,    -1, 0 },
        { KL_HTTP_CONN_HTTP2,        -1, 0 },
        { KL_HTTP_CONN_READING,       0, 1 },   /* its head's dispatch (pre-body middleware) */
        { KL_HTTP_CONN_TLS_HANDSHAKE,-1, 0 },
        { KL_HTTP_CONN_PROXY_HEADER, -1, 0 },
    };
    KlHttpServer s;
    hs_init(&s, 1);
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
        KlHttpConn *c = hs_conn(&s, 0);
        c->state = T[i].st;
        Snap b = snap(c);
        KlHttpFrame f = kl_http_conn_frame_enter(c);
        int rc = kl_http_request_end_keepalive(&c->req);
        kl_http_conn_frame_leave(c, f);
        EXPECT_EQ(rc, T[i].rc);
        if (T[i].changes) {
            EXPECT_TRUE(ended_uncommitted(c));
            EXPECT_EQ((int)c->state, (int)T[i].st);                   /* no state change */
        } else {
            EXPECT_TRUE(same(b, snap(c)));                             /* nothing changed */
        }
    }
    /* Released with ops outstanding (a completion loop): closing, 0, nothing changed. */
    KlHttpConn *c = hs_conn(&s, 0);
    c->comp_closing = 1;
    Snap b = snap(c);
    KlHttpFrame f = kl_http_conn_frame_enter(c);
    EXPECT_EQ(kl_http_request_end_keepalive(&c->req), 0);
    EXPECT_TRUE(same(b, snap(c)));
    /* A request that names no connection: NULL, a released slot (or the next request's head, which
     * clears it too), an HTTP/2 stream's request (its own, never tied to a connection). */
    EXPECT_EQ(kl_http_request_end_keepalive(NULL), -1);
    c = hs_conn(&s, 0);
    c->req._server_ctx = NULL;
    b = snap(c);
    EXPECT_EQ(kl_http_request_end_keepalive(&c->req), -1);
    EXPECT_TRUE(same(b, snap(c)));
    KlHttpRequest h2req;
    memset(&h2req, 0, sizeof h2req);
    h2req.keep_alive = 1;
    EXPECT_EQ(kl_http_request_end_keepalive(&h2req), -1);
    EXPECT_EQ(h2req.keep_alive, 1);
    kl_http_conn_frame_leave(c, f);
    hs_free(&s);
}

UTEST(end_keepalive, idempotent_and_monotone) {
    KlHttpServer s;
    hs_init(&s, 1);
    KlHttpConn *c = hs_conn(&s, 0);
    KlHttpFrame f = kl_http_conn_frame_enter(c);
    EXPECT_EQ(kl_http_request_end_keepalive(&c->req), 0);
    Snap once = snap(c);
    for (int i = 0; i < 3; i++) {
        EXPECT_EQ(kl_http_request_end_keepalive(&c->req), 0);
        EXPECT_TRUE(same(once, snap(c)));
    }
    EXPECT_TRUE(ended_uncommitted(c));
    /* Keep-alive already off (HTTP/1.0, the client's close): 0, and the head says close. */
    c = hs_conn(&s, 0);
    c->req.keep_alive = c->res.keep_alive = 0;
    EXPECT_EQ(kl_http_request_end_keepalive(&c->req), 0);
    EXPECT_TRUE(ended_uncommitted(c));
    kl_http_conn_frame_leave(c, f);
    hs_free(&s);
}

/* Once a byte of the head is out, only the reuse changes: the head's fields stay as committed. */
UTEST(end_keepalive, a_committed_head_keeps_its_fields) {
    KlHttpServer s;
    hs_init(&s, 1);
    for (int k = 0; k < 2; k++) {
        KlHttpConn *c = hs_conn(&s, 0);
        if (k == 0) c->res.headers_sent = 1; else c->res.send_offset = 7;
        KlHttpFrame f = kl_http_conn_frame_enter(c);
        EXPECT_EQ(kl_http_request_end_keepalive(&c->req), 0);
        kl_http_conn_frame_leave(c, f);
        EXPECT_EQ(c->req.keep_alive, 0);                                /* not reused */
        EXPECT_EQ(c->res.keep_alive, 1);                                /* the head as committed */
        EXPECT_EQ(c->res.close_notice, 0);
        EXPECT_EQ(c->keepalive_ended, 1);
    }
    hs_free(&s);
}

/* ── Part 2: a live server, on whatever loop this build runs ─────────────────────────────────── */

static KlHttpServer g_srv;
static KlPlatThread g_tid;
static int g_srv_running;
static int g_rc[8];                    /* the calls' results, per scenario step */
static int g_calls;                    /* handler runs, all routes (loop thread only) */
static const KlHttpRequest *g_kept;    /* a request kept by a handler, for another frame to try */
static KlAsyncOp g_op, g_op2;
static KlAsyncToken g_tok, g_tok2;
static KlWakeup g_wk;
static int g_wk_open;
static KlThreadPool *g_pool;

static void server_thread_fn(void *arg) { kl_http_server_run((KlHttpServer *)arg); }
static int mw_post(KlHttpRequest *req, KlHttpResponse *res, void *ud);
static void h_nested(KlHttpRequest *req, KlHttpResponse *res, void *ud);
static void h_after_run(KlHttpRequest *req, KlHttpResponse *res, void *ud);

static void rc_reset(void) { for (int i = 0; i < 8; i++) g_rc[i] = 99; g_calls = 0; g_kept = NULL; }

/* Plain answers. */
static void h_plain(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud; g_calls++;
    kl_http_response_json(res, 200, "{}", 2);
}
static void h_end(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud; g_calls++;
    g_rc[0] = kl_http_request_end_keepalive(req);
    kl_http_response_json(res, 200, "{}", 2);
}
static void h_end_twice(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud; g_calls++;
    g_rc[0] = kl_http_request_end_keepalive(req);
    kl_http_response_json(res, 200, "{}", 2);
    g_rc[1] = kl_http_request_end_keepalive(req);
}
static void h_end_own_header(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud; g_calls++;
    kl_http_response_header(res, "Connection", "close");
    g_rc[0] = kl_http_request_end_keepalive(req);
    kl_http_response_json(res, 200, "{}", 2);
}
/* A stream head goes out first; the call comes after it. */
static void h_stream(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    g_calls++;
    KlHttpResponseWriteFn w; void *wc;
    if (kl_http_response_begin_stream(res, 200, &w, &wc) != 0) return;
    w(wc, "ab", 2);
    if (ud) g_rc[0] = kl_http_request_end_keepalive(req);
    w(wc, "cd", 2);
    kl_http_response_end_stream(res);
}
/* Suspended: the handler's frame ends keep-alive after suspending, a timer completes. */
static void op_resume_answer(KlAsyncOp *op, void *ud) {
    (void)ud;
    kl_http_response_json(kl_http_conn_response(op->conn), 200, "{}", 2);
}
static void op_resume_end(KlAsyncOp *op, void *ud) {
    (void)ud;
    g_rc[1] = kl_http_request_end_keepalive(&op->conn->req);
    kl_http_response_json(kl_http_conn_response(op->conn), 200, "{}", 2);
}
static void t_complete(void *ud) { (void)ud; (void)kl_async_complete(&g_srv, g_tok); }
static void h_suspend_then_end(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud; g_calls++;
    memset(&g_op, 0, sizeof g_op);
    g_op.on_resume = op_resume_answer;
    if (kl_async_suspend(&g_srv, kl_http_request_conn(req), &g_op, &g_tok) != 0) return;
    g_rc[0] = kl_http_request_end_keepalive(req);                     /* SUSPENDED, in its frame */
    (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 20, t_complete, NULL);
}
static void h_end_in_resume(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud; g_calls++;
    memset(&g_op, 0, sizeof g_op);
    g_op.on_resume = op_resume_end;
    if (kl_async_suspend(&g_srv, kl_http_request_conn(req), &g_op, &g_tok) != 0) return;
    (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 20, t_complete, NULL);
}
/* Refused contexts: each tries the call (refused), then the op completes and answers. */
static void t_try_then_complete(void *ud) {
    (void)ud;
    g_rc[0] = kl_http_request_end_keepalive(g_kept);                  /* a timer */
    (void)kl_async_complete(&g_srv, g_tok);
}
static void w_try_then_complete(KlSocketHandle fd, KlEventMask m, void *ud) {
    (void)fd; (void)m; (void)ud;
    kl_wakeup_drain(&g_wk);
    g_rc[0] = kl_http_request_end_keepalive(g_kept);                  /* a watcher */
    (void)kl_async_complete(&g_srv, g_tok);
}
static void tp_work(void *ud) { (void)ud; }
static void tp_done(void *ud) {
    (void)ud;
    g_rc[0] = kl_http_request_end_keepalive(g_kept);                  /* a done_fn */
    (void)kl_async_complete(&g_srv, g_tok);
}
static void op_deadline_try(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    g_rc[0] = kl_http_request_end_keepalive(g_kept);                  /* on_deadline */
    (void)kl_async_complete(&g_srv, g_tok);
}
static void op_cancel_try(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    g_rc[0] = kl_http_request_end_keepalive(g_kept);                  /* on_cancel, outside a frame */
}
static void t_cancel(void *ud) { (void)ud; (void)kl_async_cancel(&g_srv, g_tok); }
enum { RZ_TIMER = 1, RZ_WATCHER, RZ_DONEFN, RZ_DEADLINE, RZ_CANCEL };
static void h_refused(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; g_calls++;
    if (g_calls > 1) { kl_http_response_json(res, 200, "{}", 2); return; }   /* the next request */
    int how = (int)(intptr_t)ud;
    g_kept = req;
    memset(&g_op, 0, sizeof g_op);
    g_op.on_resume = op_resume_answer;
    if (how == RZ_DEADLINE) { g_op.on_deadline = op_deadline_try; g_op.deadline_ms = kl_monotonic_ms() + 20; }
    if (how == RZ_CANCEL) g_op.on_cancel = op_cancel_try;
    if (kl_async_suspend(&g_srv, kl_http_request_conn(req), &g_op, &g_tok) != 0) return;
    KlEventCtx *ev = kl_http_server_event_ctx(&g_srv);
    if (how == RZ_TIMER) (void)kl_timer_add(ev, 20, t_try_then_complete, NULL);
    if (how == RZ_WATCHER) kl_wakeup_signal(&g_wk);
    if (how == RZ_DONEFN) {
        KlWorkItem it = { .work_fn = tp_work, .done_fn = tp_done, .user_data = NULL };
        (void)kl_thread_pool_submit(g_pool, &it);
    }
    if (how == RZ_CANCEL) (void)kl_timer_add(ev, 20, t_cancel, NULL);
}
/* Another connection's handler tries the kept request of a suspended one, then completes it. */
static void h_hold(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud; g_calls++;
    if (g_kept) { kl_http_response_json(res, 200, "{}", 2); return; }   /* the next request */
    g_kept = req;
    memset(&g_op, 0, sizeof g_op);
    g_op.on_resume = op_resume_answer;
    (void)kl_async_suspend(&g_srv, kl_http_request_conn(req), &g_op, &g_tok);
}
static void h_other(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud; g_calls++;
    g_rc[0] = kl_http_request_end_keepalive(g_kept);                  /* another connection's frame */
    (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 10, t_complete, NULL);
    kl_http_response_json(res, 200, "{}", 2);
}
/* Pre-body middleware: ends keep-alive when the request carries X-End, and continues. */
static int mw_end(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud;
    if (kl_http_request_header(req, "X-End")) g_rc[2] = kl_http_request_end_keepalive(req);
    return 0;
}
/* A body that is cut (FIN) or refused (bad chunked framing): on_error ends keep-alive. */
typedef struct { KlHttpBodyReader base; const KlHttpRequest *req; } EkReader;
static int ek_data(KlHttpBodyReader *self, const char *d, size_t n) { (void)self; (void)d; (void)n; return 0; }
static void ek_complete(KlHttpBodyReader *self) { (void)self; }
static void ek_error(KlHttpBodyReader *self) {
    EkReader *r = (EkReader *)self;
    T_STORE(g_rc[3], kl_http_request_end_keepalive(r->req));   /* the cut case waits for it */
}
static void ek_destroy(KlHttpBodyReader *self) { free(self); }
static KlHttpBodyReader *ek_factory(KlAllocator *a, const KlHttpRequest *req, void *ud) {
    (void)a; (void)ud;
    EkReader *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->base.on_data = ek_data; r->base.on_complete = ek_complete;
    r->base.on_error = ek_error; r->base.destroy = ek_destroy;
    r->req = req;
    return &r->base;
}
static void h_body(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud; g_calls++;
    if (kl_http_request_await_body(req) != 0) kl_http_response_json(res, 200, "{}", 2);
}
/* U1: the handler writes a raw 503 itself and shuts its write side, then ends keep-alive. The client
 * can see that answer and the close before the call returns, so its result is stored atomically and
 * the test waits for it. */
static void h_raw503(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud; g_calls++;
    static const char raw[] = "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    KlSocketHandle fd = kl_http_request_conn(req)->stream.fd;
    (void)kl_test_sockwrite(fd, raw, sizeof raw - 1);
#if defined(_WIN32)
    (void)shutdown((SOCKET)fd, SD_SEND);
#else
    (void)shutdown((int)fd, SHUT_WR);
#endif
    T_STORE(g_rc[0], kl_http_request_end_keepalive(req));
    kl_http_response_json(res, 200, "{}", 2);
}
/* U2(i): the handler hands its execution context to another thread and blocks until it is back
 * (the join synchronizes); that thread ends keep-alive, annotated or not. */
static const KlHttpRequest *g_ho_req;
static int g_ho_annotate;
static void ho_body(void *u) {
    (void)u;
    KlHttpServerExecOwner p = { 0, 0, NULL, NULL };
    if (g_ho_annotate) p = kl_http_server_exec_transfer_in(&g_srv);
    g_rc[0] = kl_http_request_end_keepalive(g_ho_req);
    if (g_ho_annotate) kl_http_server_exec_transfer_out(&g_srv, p);
}
static void h_handoff(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    g_calls++;
    g_ho_req = req;
    g_ho_annotate = ud != NULL;
    KlPlatThread t;
    if (kl_internal_plat_thread_create(&t, ho_body, NULL) == 0) kl_internal_plat_thread_join(&t);
    kl_http_response_json(res, 200, "{}", 2);
}

/* Post-body middleware short-circuits with its own answer (keep-alive stays on there); with X-End
 * it ends keep-alive first. */
static int mw_post(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud; g_calls++;
    if (kl_http_request_header(req, "X-End")) g_rc[3] = kl_http_request_end_keepalive(req);
    kl_http_response_json(res, 200, "{}", 2);
    return 1;
}
/* The handler completes its own op: the op's on_resume runs nested inside the handler's frame. */
static void h_nested(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; g_calls++;
    memset(&g_op, 0, sizeof g_op);
    g_op.on_resume = ud ? op_resume_end : op_resume_answer;
    if (kl_async_suspend(&g_srv, kl_http_request_conn(req), &g_op, &g_tok) != 0) return;
    g_rc[2] = kl_async_complete(&g_srv, g_tok);
}

/* h2c: the upgrade hook is replaced by one that counts and declines (served over HTTP/1.1). */
static int g_h2c_attempts;
static KlHttp2ServerHooks g_h2h;
static const KlHttp2ServerHooks *g_h2_orig;
static int count_h2c(KlHttpConn *c, KlHttpRouter *r, KlHttp2ServerConfig *cfg, const char *l, size_t n) {
    (void)c; (void)r; (void)cfg; (void)l; (void)n;
    g_h2c_attempts++;
    return KL_HTTP2_UPGRADE_DECLINED;
}
static KlHttp2ServerSession *no_session(KlAllocator *a, KlHttp2ServerCallbacks *cb, void *ud) {
    (void)a; (void)cb; (void)ud; return NULL;
}

static KlWsServerConfig g_ws;
static KlHttp2ServerConfig g_h2cfg;
static KlTlsConfig g_tlscfg;

static int server_start(int tls, int drain_ms) {
    rc_reset();
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 8, .read_timeout_ms = 2000,
                               .drain_timeout_ms = drain_ms };
    if (tls) { memset(&g_tlscfg, 0, sizeof g_tlscfg); g_tlscfg.factory = mock_tls_create; cfg.tls = &g_tlscfg; }
    else { memset(&g_h2cfg, 0, sizeof g_h2cfg); g_h2cfg.factory = no_session; cfg.h2 = &g_h2cfg; }
    if (kl_http_server_init(&g_srv, &cfg) < 0) return -1;
    if (!tls) {
        g_h2_orig = kl_internal_http2_server_hooks();
        g_h2h = *g_h2_orig;
        g_h2h.upgrade_from_h1 = count_h2c;
        kl_internal_http2_server_hooks_set(NULL);                 /* installed once: reset, then replace */
        kl_internal_http2_server_hooks_set(&g_h2h);
    }
    g_h2c_attempts = 0;
    kl_http_server_use(&g_srv, "*", "/*", mw_end, NULL);
    kl_http_server_route(&g_srv, "GET", "/plain", h_plain, NULL, NULL);
    kl_http_server_route(&g_srv, "HEAD", "/plain", h_plain, NULL, NULL);
    kl_http_server_route(&g_srv, "GET", "/end", h_end, NULL, NULL);
    kl_http_server_route(&g_srv, "HEAD", "/end", h_end, NULL, NULL);
    kl_http_server_route(&g_srv, "GET", "/end2", h_end_twice, NULL, NULL);
    kl_http_server_route(&g_srv, "GET", "/ownhdr", h_end_own_header, NULL, NULL);
    kl_http_server_route(&g_srv, "GET", "/stream", h_stream, NULL, NULL);
    kl_http_server_route(&g_srv, "GET", "/streamend", h_stream, (void *)1, NULL);
    kl_http_server_route(&g_srv, "GET", "/susp", h_suspend_then_end, NULL, NULL);
    kl_http_server_route(&g_srv, "GET", "/resume", h_end_in_resume, NULL, NULL);
    kl_http_server_route(&g_srv, "GET", "/r/timer", h_refused, (void *)(intptr_t)RZ_TIMER, NULL);
    kl_http_server_route(&g_srv, "GET", "/r/watcher", h_refused, (void *)(intptr_t)RZ_WATCHER, NULL);
    kl_http_server_route(&g_srv, "GET", "/r/donefn", h_refused, (void *)(intptr_t)RZ_DONEFN, NULL);
    kl_http_server_route(&g_srv, "GET", "/r/deadline", h_refused, (void *)(intptr_t)RZ_DEADLINE, NULL);
    kl_http_server_route(&g_srv, "GET", "/r/cancel", h_refused, (void *)(intptr_t)RZ_CANCEL, NULL);
    kl_http_server_route(&g_srv, "GET", "/hold", h_hold, NULL, NULL);
    kl_http_server_route(&g_srv, "GET", "/other", h_other, NULL, NULL);
    kl_http_server_route_streaming_async(&g_srv, "POST", "/body", h_body, NULL, ek_factory);
    kl_http_server_route(&g_srv, "GET", "/afterrun", h_after_run, (void *)1, NULL);
    kl_http_server_route(&g_srv, "GET", "/afterrun_plain", h_after_run, NULL, NULL);
    kl_http_server_use_post(&g_srv, "*", "/postmw", mw_post, NULL);
    kl_http_server_route(&g_srv, "GET", "/postmw", h_plain, NULL, NULL);
    kl_http_server_route(&g_srv, "GET", "/nested", h_nested, (void *)1, NULL);
    kl_http_server_route(&g_srv, "GET", "/nested_plain", h_nested, NULL, NULL);
    kl_http_server_route(&g_srv, "GET", "/raw503", h_raw503, NULL, NULL);
    kl_http_server_route(&g_srv, "GET", "/handoff", h_handoff, (void *)1, NULL);
    kl_http_server_route(&g_srv, "GET", "/handoff_bare", h_handoff, NULL, NULL);
    kl_ws_server_config_init(&g_ws);
    kl_http_server_ws_upgrade(&g_srv, "/ws", &g_ws);
    if (kl_wakeup_open(&g_wk) == 0) {
        g_wk_open = 1;
        kl_watcher_add(kl_http_server_event_ctx(&g_srv), g_wk.rd, KL_EVENT_READ, w_try_then_complete, NULL);
    }
    KlThreadPoolConfig pc = { .num_workers = 1, .queue_capacity = 4 };
    g_pool = kl_thread_pool_create(kl_http_server_event_ctx(&g_srv), &pc);
    kl_internal_plat_thread_create(&g_tid, server_thread_fn, &g_srv);
    g_srv_running = 1;
    for (int i = 0; i < 300 && kl_http_server_bound_port(&g_srv) == 0; i++) kl_test_sleep_ms(10);
    return kl_http_server_bound_port(&g_srv);
}
static void server_stop(void) {
    if (g_srv_running) { kl_http_server_stop(&g_srv); kl_internal_plat_thread_join(&g_tid); g_srv_running = 0; }
    if (g_pool) { kl_thread_pool_free(g_pool); g_pool = NULL; }
    if (g_wk_open) { kl_watcher_del(kl_http_server_event_ctx(&g_srv), g_wk.rd); kl_wakeup_close(&g_wk); g_wk_open = 0; }
    kl_http_server_free(&g_srv);
    if (g_h2_orig) { kl_internal_http2_server_hooks_set(NULL); kl_internal_http2_server_hooks_set(g_h2_orig); g_h2_orig = NULL; }
    mock_tls_read_max = 0;
}

static int connect_to(int port) {
    int fd = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) { kl_test_closesock(fd); return -1; }
    return fd;
}
static int send_all(int fd, const char *p, size_t n) {
    while (n > 0) {
        long w = kl_test_sockwrite(fd, p, n);
        if (w <= 0) return -1;
        p += w; n -= (size_t)w;
    }
    return 0;
}
static int send_str(int fd, const char *s) { return send_all(fd, s, strlen(s)); }

/* What one exchange received: the start of the bytes, their count, and whether the server closed. */
static char g_got[16384];
static size_t g_got_len, g_total;
static int g_closed;
static void read_until(int fd, int ms) {
    char buf[65536];
    g_got_len = g_total = 0; g_closed = 0; g_got[0] = '\0';
    kl_test_set_rcvtimeo(fd, 100);
    for (int waited = 0; waited < ms; waited += 100) {
        long n = kl_test_sockread(fd, buf, sizeof buf);
        if (n < 0 && kl_test_poll1(fd, 0, 0) != 0) {
            /* The receive timed out, yet the socket is readable: bytes that arrived since (kept
             * like any other read), the close (0), or a reset (< 0, over). */
            n = kl_test_sockread(fd, buf, sizeof buf);
            if (n < 0) { g_closed = 1; return; }
        }
        if (n == 0) { g_closed = 1; return; }
        if (n > 0) {
            g_total += (size_t)n;
            size_t room = sizeof g_got - 1 - g_got_len, k = (size_t)n < room ? (size_t)n : room;
            memcpy(g_got + g_got_len, buf, k); g_got_len += k; g_got[g_got_len] = '\0';
            waited -= 100;                                  /* data: keep reading */
            if (waited < -100000) return;
            continue;
        }
    }
}
static int count_of(const char *hay, const char *needle) {
    int k = 0;
    for (const char *p = hay; (p = strstr(p, needle)) != NULL; p += strlen(needle)) k++;
    return k;
}
static int ci_has(const char *hay, const char *needle) {   /* case-insensitive substring */
    size_t n = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < n && p[i] && ((p[i] | 32) == (needle[i] | 32))) i++;
        if (i == n) return 1;
    }
    return 0;
}
/* The first response's head (up to the blank line). */
static size_t head_len(const char *s) { const char *e = strstr(s, "\r\n\r\n"); return e ? (size_t)(e - s) + 4 : 0; }

#define REQ(path) "GET " path " HTTP/1.1\r\nHost: t\r\n\r\n"

/* Read one response: its head, then its body by Content-Length or to the chunked terminator (none
 * for HEAD); or until the server closes. */
static char g_first[16384];
static size_t g_first_len;
static int g_first_closed;
static void read_response(int fd, int head_only, int ms) {
    g_first_len = 0; g_first[0] = '\0'; g_first_closed = 0;
    kl_test_set_rcvtimeo(fd, 100);
    for (int waited = 0; waited < ms; ) {
        const char *e = strstr(g_first, "\r\n\r\n");
        if (e) {
            size_t hl = (size_t)(e - g_first) + 4;
            if (head_only) return;
            const char *cl = strstr(g_first, "Content-Length: ");
            if (cl && cl < e) {
                size_t want = (size_t)strtoul(cl + 16, NULL, 10);
                if (g_first_len >= hl + want) return;
            } else if (strstr(e, "\r\n0\r\n\r\n") || strstr(e + 4, "0\r\n\r\n") == e + 4) {
                return;
            }
        }
        char buf[4096];
        long n = kl_test_sockread(fd, buf, sizeof buf);
        if (n < 0 && kl_test_poll1(fd, 0, 0) != 0) {
            /* The receive timed out, yet the socket is readable: bytes that arrived since (kept
             * like any other read), the close (0), or a reset (< 0, over). */
            n = kl_test_sockread(fd, buf, sizeof buf);
            if (n < 0) { g_first_closed = 1; return; }
        }
        if (n == 0) { g_first_closed = 1; return; }
        if (n > 0) {
            size_t room = sizeof g_first - 1 - g_first_len, k = (size_t)n < room ? (size_t)n : room;
            memcpy(g_first + g_first_len, buf, k); g_first_len += k; g_first[g_first_len] = '\0';
            continue;
        }
        waited += 100;
    }
}

/* One request, its response read whole (g_first); then, if given, a second request on the same
 * connection, read to the close or for ms (g_got, g_closed). */
static void seq(int port, const char *first, int head_only, const char *second, int ms) {
    g_got_len = 0; g_got[0] = '\0'; g_closed = 0;
    int fd = connect_to(port);
    if (fd < 0) return;
    send_str(fd, first);
    read_response(fd, head_only, 2000);
    if (second && !g_first_closed) {
        send_str(fd, second);
        read_until(fd, ms);
    } else {
        read_until(fd, ms);
    }
    kl_test_closesock(fd);
}
/* Both requests in one write. */
static void pipelined(int port, const char *first, const char *second, int ms) {
    g_got_len = 0; g_got[0] = '\0'; g_closed = 0;
    int fd = connect_to(port);
    if (fd < 0) return;
    char both[1024];
    snprintf(both, sizeof both, "%s%s", first, second ? second : "");
    send_str(fd, both);
    read_until(fd, ms);
    kl_test_closesock(fd);
}

/* After the first response: the connection was reused (the second request answered) or ended. */
#define EXPECT_REUSED()  do { EXPECT_EQ(count_of(g_got, "HTTP/1.1 200"), 1); } while (0)
#define EXPECT_ENDED()   do { EXPECT_EQ(count_of(g_got, "HTTP/1."), 0); EXPECT_EQ(g_closed, 1); } while (0)
#define EXPECT_CLOSE_HEAD() do { EXPECT_TRUE(ci_has(g_first, "Connection: close")); \
                                 EXPECT_FALSE(ci_has(g_first, "keep-alive")); } while (0)

static void wire_cases(int *utest_result, int tls) {
    int port = server_start(tls, 0);
    ASSERT_GT(port, 0);

    /* Control: the connection is reused. */
    rc_reset();
    seq(port, REQ("/plain"), 0, REQ("/plain"), 600);
    EXPECT_EQ(strncmp(g_first, "HTTP/1.1 200", 12), 0);
    EXPECT_FALSE(ci_has(g_first, "Connection: close"));
    EXPECT_REUSED();

    /* The call: Connection: close and no keep-alive line, then the close; the next request on the
     * connection is never answered. */
    rc_reset();
    seq(port, REQ("/end"), 0, REQ("/plain"), 1500);
    EXPECT_EQ(g_rc[0], 0);
    EXPECT_EQ(strncmp(g_first, "HTTP/1.1 200", 12), 0);
    EXPECT_CLOSE_HEAD();
    EXPECT_ENDED();
    static char one[sizeof g_first]; memcpy(one, g_first, g_first_len + 1);

    /* Twice: the same bytes as once. */
    rc_reset();
    seq(port, REQ("/end2"), 0, REQ("/plain"), 1500);
    EXPECT_EQ(g_rc[0], 0);
    EXPECT_EQ(g_rc[1], 0);
    EXPECT_EQ(strcmp(g_first, one), 0);
    EXPECT_ENDED();

    /* The handler's own Connection header: sent as set, once. */
    rc_reset();
    seq(port, REQ("/ownhdr"), 0, REQ("/plain"), 1500);
    EXPECT_EQ(g_rc[0], 0);
    EXPECT_EQ(count_of(g_first, "onnection:"), 1);
    EXPECT_ENDED();

    /* A stream head committed before the call: the same head as without it, the terminator, no reuse. */
    rc_reset();
    seq(port, REQ("/stream"), 0, REQ("/plain"), 600);
    char shead[1024]; size_t sl = head_len(g_first); snprintf(shead, sizeof shead, "%.*s", (int)sl, g_first);
    EXPECT_REUSED();
    rc_reset();
    seq(port, REQ("/streamend"), 0, REQ("/plain"), 1500);
    EXPECT_EQ(g_rc[0], 0);
    EXPECT_EQ(head_len(g_first), sl);
    EXPECT_EQ(strncmp(g_first, shead, sl), 0);
    EXPECT_TRUE(strstr(g_first, "0\r\n\r\n") != NULL);
    EXPECT_ENDED();

    /* Suspended: the call in the frame that suspended it; the completion answers, then the close. */
    rc_reset();
    seq(port, REQ("/susp"), 0, REQ("/plain"), 1500);
    EXPECT_EQ(g_rc[0], 0);
    EXPECT_CLOSE_HEAD();
    EXPECT_ENDED();

    /* In on_resume. */
    rc_reset();
    seq(port, REQ("/resume"), 0, REQ("/plain"), 1500);
    EXPECT_EQ(g_rc[1], 0);
    EXPECT_CLOSE_HEAD();
    EXPECT_ENDED();

    /* A hand-off thread: accepted after transfer_in (close), refused without it (reused). */
    rc_reset();
    seq(port, REQ("/handoff"), 0, REQ("/plain"), 1500);
    EXPECT_EQ(g_rc[0], 0);
    EXPECT_CLOSE_HEAD();
    EXPECT_ENDED();
    rc_reset();
    seq(port, REQ("/handoff_bare"), 0, REQ("/plain"), 800);
    EXPECT_EQ(g_rc[0], -1);
    EXPECT_REUSED();

    /* A raw answer the handler wrote itself, its write side shut: the call returns 0, the client
     * sees that answer and then the close, and nothing more. */
    if (!tls) {
        rc_reset();
        seq(port, REQ("/raw503"), 0, NULL, 1500);
        for (int i = 0; i < 200 && T_LOAD(g_rc[0]) == 99; i++) kl_test_sleep_ms(10);
        EXPECT_EQ(T_LOAD(g_rc[0]), 0);
        EXPECT_EQ(strncmp(g_first, "HTTP/1.1 503", 12), 0);
        EXPECT_EQ(count_of(g_first, "HTTP/1."), 1);
        EXPECT_EQ(g_closed || g_first_closed, 1);
        EXPECT_EQ(g_calls, 1);
    }

    /* Post-body middleware's short-circuit: reused without the call, ended with it. */
    rc_reset();
    seq(port, REQ("/postmw"), 0, REQ("/postmw"), 800);
    EXPECT_FALSE(ci_has(g_first, "Connection: close"));
    EXPECT_REUSED();
    rc_reset();
    seq(port, "GET /postmw HTTP/1.1\r\nHost: t\r\nX-End: 1\r\n\r\n", 0, REQ("/postmw"), 1500);
    EXPECT_EQ(g_rc[3], 0);
    EXPECT_CLOSE_HEAD();
    EXPECT_ENDED();

    /* A completion nested in the request's own frame (the handler completes its own op): the call in
     * that on_resume returns 0 and ends reuse; without it the connection is reused. */
    rc_reset();
    seq(port, REQ("/nested_plain"), 0, REQ("/plain"), 800);
    EXPECT_EQ(g_rc[2], 0);
    EXPECT_FALSE(ci_has(g_first, "Connection: close"));
    EXPECT_REUSED();
    rc_reset();
    seq(port, REQ("/nested"), 0, REQ("/plain"), 1500);
    EXPECT_EQ(g_rc[2], 0);
    EXPECT_EQ(g_rc[1], 0);
    EXPECT_CLOSE_HEAD();
    EXPECT_ENDED();

    /* Refused from a timer, a watcher, a done_fn, on_deadline: -1, and the connection is reused. */
    static const char *const refused[] = { REQ("/r/timer"), REQ("/r/watcher"), REQ("/r/donefn"), REQ("/r/deadline") };
    for (int i = 0; i < 4; i++) {
        rc_reset();
        seq(port, refused[i], 0, refused[i], 800);
        EXPECT_EQ(g_rc[0], -1);
        EXPECT_FALSE(ci_has(g_first, "Connection: close"));
        EXPECT_REUSED();
    }
    /* on_cancel outside a frame of the connection: -1 (the cancel closes the connection). */
    rc_reset();
    seq(port, REQ("/r/cancel"), 0, NULL, 800);
    EXPECT_EQ(g_rc[0], -1);

    /* Another connection's handler, with the kept request of a suspended one: -1, and the suspended
     * one is answered and reused. */
    rc_reset();
    {
        int a = connect_to(port), b = connect_to(port);
        send_str(a, REQ("/hold"));
        for (int i = 0; i < 100 && !g_kept; i++) kl_test_sleep_ms(10);
        send_str(b, REQ("/other"));
        read_response(b, 0, 1000);
        read_response(a, 0, 1000);
        EXPECT_FALSE(ci_has(g_first, "Connection: close"));
        send_str(a, REQ("/hold"));
        read_until(a, 600);
        EXPECT_EQ(g_rc[0], -1);
        EXPECT_REUSED();
        kl_test_closesock(a); kl_test_closesock(b);
    }

    /* HEAD: the head says close, there is no body, the connection closes. */
    rc_reset();
    seq(port, "HEAD /end HTTP/1.1\r\nHost: t\r\n\r\n", 1, REQ("/plain"), 1500);
    EXPECT_EQ(g_rc[0], 0);
    EXPECT_CLOSE_HEAD();
    EXPECT_ENDED();

    /* HTTP/1.0: as without the call (the same head, then the close). */
    rc_reset();
    seq(port, "GET /plain HTTP/1.0\r\n\r\n", 0, NULL, 1500);
    static char h10[sizeof g_first]; memcpy(h10, g_first, g_first_len + 1);
    rc_reset();
    seq(port, "GET /end HTTP/1.0\r\n\r\n", 0, NULL, 1500);
    EXPECT_EQ(g_rc[0], 0);
    EXPECT_EQ(ci_has(g_first, "keep-alive"), ci_has(h10, "keep-alive"));
    EXPECT_EQ(g_closed || g_first_closed, 1);

    /* Pre-body middleware on a plain route: close after the answer. */
    rc_reset();
    seq(port, "GET /plain HTTP/1.1\r\nHost: t\r\nX-End: 1\r\n\r\n", 0, REQ("/plain"), 1500);
    EXPECT_EQ(g_rc[2], 0);
    EXPECT_CLOSE_HEAD();
    EXPECT_ENDED();

    /* A cut body (FIN): on_error's call returns 0 (the connection is closing). */
    rc_reset();
    {
        int fd = connect_to(port);
        send_str(fd, "POST /body HTTP/1.1\r\nHost: t\r\nContent-Length: 100\r\n\r\nabc");
        kl_test_sleep_ms(100);
#if defined(_WIN32)
        (void)shutdown((SOCKET)fd, SD_SEND);
#else
        (void)shutdown(fd, SHUT_WR);
#endif
        read_until(fd, 800);
        kl_test_closesock(fd);
        for (int i = 0; i < 100 && T_LOAD(g_rc[3]) == 99; i++) kl_test_sleep_ms(10);
        EXPECT_EQ(T_LOAD(g_rc[3]), 0);
    }
    /* A refused body (bad chunked framing): on_error's call returns 0; then the close. */
    rc_reset();
    seq(port, "POST /body HTTP/1.1\r\nHost: t\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\n", 0, NULL, 1500);
    EXPECT_EQ(g_rc[3], 0);
    EXPECT_EQ(g_closed || g_first_closed, 1);

    /* TLS: a next request held in the TLS engine (decrypted ahead, not yet in the read buffer) is
     * never dispatched. (Keel does not pipeline: without the call such input ends keep-alive too.) */
    if (tls) {
        mock_tls_read_max = strlen(REQ("/end"));
        rc_reset();
        pipelined(port, REQ("/end"), REQ("/plain"), 1500);
        EXPECT_EQ(g_rc[0], 0);
        EXPECT_EQ(count_of(g_got, "HTTP/1.1 200"), 1);
        EXPECT_EQ(g_calls, 1);
        EXPECT_EQ(g_closed, 1);
        mock_tls_read_max = 0;
    }

    if (!tls) {
        /* WebSocket: without the call, the 101; with a pre-body call, the handshake refusal. */
        const char *ws = "GET /ws HTTP/1.1\r\nHost: t\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                         "Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n";
        char req[512];
        rc_reset();
        snprintf(req, sizeof req, "%s\r\n", ws);
        seq(port, req, 1, NULL, 200);
        EXPECT_EQ(strncmp(g_first, "HTTP/1.1 101", 12), 0);
        rc_reset();
        snprintf(req, sizeof req, "%sX-End: 1\r\n\r\n", ws);
        seq(port, req, 1, NULL, 1500);
        EXPECT_EQ(g_rc[2], 0);
        EXPECT_EQ(strncmp(g_first, "HTTP/1.1 400", 12), 0);
        EXPECT_EQ(g_closed || g_first_closed, 1);

        /* h2c: without the call the upgrade is tried; with a pre-body call it is not, and the request
         * is served over HTTP/1.1, then the close. */
        rc_reset();
        g_h2c_attempts = 0;
        seq(port, "GET /plain HTTP/1.1\r\nHost: t\r\nUpgrade: h2c\r\nHTTP2-Settings: AAMAAABk\r\n\r\n", 0, NULL, 200);
        EXPECT_EQ(g_h2c_attempts, 1);
        rc_reset();
        g_h2c_attempts = 0;
        seq(port, "GET /plain HTTP/1.1\r\nHost: t\r\nUpgrade: h2c\r\nHTTP2-Settings: AAMAAABk\r\nX-End: 1\r\n\r\n",
            0, REQ("/plain"), 1500);
        EXPECT_EQ(g_rc[2], 0);
        EXPECT_EQ(g_h2c_attempts, 0);
        EXPECT_EQ(strncmp(g_first, "HTTP/1.1 200", 12), 0);
        EXPECT_CLOSE_HEAD();
        EXPECT_ENDED();
    }
    server_stop();
}

UTEST(end_keepalive_wire, plaintext) { wire_cases(utest_result, 0); }
UTEST(end_keepalive_wire, tls) { wire_cases(utest_result, 1); }

/* A graceful drain: the call in on_resume returns 0, the answer says close, the run returns. */
UTEST(end_keepalive_wire, graceful_drain) {
    int port = server_start(0, 2000);
    ASSERT_GT(port, 0);
    int fd = connect_to(port);
    send_str(fd, REQ("/resume"));
    kl_test_sleep_ms(5);
    kl_http_server_stop(&g_srv);                         /* the drain starts while it is suspended */
    read_response(fd, 0, 2000);
    read_until(fd, 2000);
    kl_test_closesock(fd);
    kl_internal_plat_thread_join(&g_tid);
    g_srv_running = 0;
    EXPECT_EQ(g_rc[1], 0);
    EXPECT_EQ(strncmp(g_first, "HTTP/1.1 200", 12), 0);
    EXPECT_TRUE(ci_has(g_first, "Connection: close"));
    EXPECT_EQ(g_closed || g_first_closed, 1);
    server_stop();
}

/* After kl_http_server_run returned: kl_thread_pool_free runs the done_fn, which completes; the
 * call in on_resume returns 0 and the pipelined request is never started. */
static int g_release;
static void tp_block(void *ud) { (void)ud; while (!T_LOAD(g_release)) kl_test_sleep_ms(5); }
static void tp_complete(void *ud) { (void)ud; (void)kl_async_complete(&g_srv, g_tok2); }
static void h_after_run(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)res; (void)ud; g_calls++;
    memset(&g_op2, 0, sizeof g_op2);
    g_op2.on_resume = ud ? op_resume_end : op_resume_answer;
    if (kl_async_suspend(&g_srv, kl_http_request_conn(req), &g_op2, &g_tok2) != 0) return;
    KlWorkItem it = { .work_fn = tp_block, .done_fn = tp_complete, .user_data = NULL };
    (void)kl_thread_pool_submit(g_pool, &it);
    g_kept = req;
}
/* After kl_http_server_run returned: kl_thread_pool_free runs the done_fn, which completes. With the
 * call in on_resume the answer says close and the connection ends (the client reads its end before
 * the server is freed); without it the answer says keep-alive and the connection stays open until
 * kl_http_server_free. One request each: no pipelined input to end keep-alive on its own. On a
 * completion loop the answer is posted, and no loop runs to handle its completion (the reuse
 * decision, the drain, the close). IOCP issues the send when it is posted, so its bytes do go out;
 * pollcomp queues it and io_uring submits it from the loop, so there nothing is sent. Either way the
 * connection's own state carries the decision there (keep-alive off, the mark set). */
static void after_run_case(int *utest_result, int call) {
    int port = server_start(0, 0);
    ASSERT_GT(port, 0);
    T_STORE(g_release, 0);
    int fd = connect_to(port);
    send_str(fd, call ? REQ("/afterrun") : REQ("/afterrun_plain"));
    for (int i = 0; i < 200 && !g_kept; i++) kl_test_sleep_ms(10);
    ASSERT_TRUE(g_kept != NULL);
    kl_http_server_stop(&g_srv);
    kl_internal_plat_thread_join(&g_tid);                         /* the run returned */
    g_srv_running = 0;
    KlHttpConn *kc = kl_http_request_conn(g_kept);
    const int completion = (kl_internal_event_caps(&g_srv.ev.loop) & KL_EVENT_CAP_COMPLETION) != 0;
    T_STORE(g_release, 1);
    kl_thread_pool_free(g_pool);                         /* done_fn: kl_async_complete */
    g_pool = NULL;
    EXPECT_EQ(g_calls, 1);
    if (completion) {
        /* No loop handles the posted send's completion: the decision is the connection's state. */
        if (call) EXPECT_EQ(g_rc[1], 0);
        EXPECT_EQ(kc->req.keep_alive, call ? 0 : 1);
        EXPECT_EQ(kc->keepalive_ended, call);
        server_stop();
        kl_test_closesock(fd);
        return;
    }
    read_response(fd, 0, 2000);
    g_got_len = 0; g_closed = 0;
    if (!g_first_closed) read_until(fd, 600);            /* before kl_http_server_free */
    EXPECT_EQ(strncmp(g_first, "HTTP/1.1 200", 12), 0);
    if (call) {
        EXPECT_EQ(g_rc[1], 0);
        EXPECT_CLOSE_HEAD();
        EXPECT_EQ(g_closed || g_first_closed, 1);        /* the end of the connection */
    } else {
        EXPECT_FALSE(ci_has(g_first, "Connection: close"));
        EXPECT_EQ(g_closed || g_first_closed, 0);        /* open until the free */
    }
    server_stop();
    kl_test_closesock(fd);
}
UTEST(end_keepalive_wire, an_on_resume_after_the_run_returned) { after_run_case(utest_result, 1); }
UTEST(end_keepalive_wire, after_the_run_returned_without_the_call) { after_run_case(utest_result, 0); }

UTEST_MAIN()
