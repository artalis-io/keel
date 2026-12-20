/*
 * test_http_router_sealed.c: the routing table is immutable while serving (http_server.h,
 * kl_http_server_route; http_router.h, kl_http_router_seal).
 *
 * The contract, case by case:
 *   - a router: kl_http_router_seal makes every kl_http_router_add* / kl_http_router_use* return -1
 *     and register nothing, so its tables never move and a match result stays valid; matching and
 *     dispatch are unchanged; the seal is idempotent, NULL-safe, and kl_http_router_init clears it;
 *   - a server, before kl_http_server_run: every registration works as it always has;
 *   - once kl_http_server_run has been entered: kl_http_server_route, _route_streaming,
 *     _route_streaming_async, _use, _use_post and kl_http_server_ws_upgrade each return -1, set
 *     last_error KL_ERR_INVALID_ARG, log at ERROR and register nothing, whether called from a
 *     handler, pre-body middleware, a timer, a watcher or another thread; a direct
 *     kl_http_router_add on the server's router is refused too (the run seals it); requests to the
 *     existing routes keep working;
 *   - a connection mid-body keeps its matched route while another connection's handler tries to
 *     register routes (the case that grew the table under it): the adds are refused and the first
 *     request completes through its route;
 *   - after kl_http_server_run has returned, also when it returned at once (a stop before the run),
 *     registration stays refused, and a second run is refused as before.
 *
 * A KEEL_DEBUG build asserts on a refused registration instead of returning, so the refusal cases
 * run in release builds and the debug build checks the assertion in forked children (POSIX).
 */
#include "utest.h"
#include <keel/keel.h>
#include <keel/http_router.h>
#include <keel/http_body_reader.h>
#include <keel/timer.h>
#include <keel/wakeup.h>
#include <keel/websocket_server.h>
#include "net_compat.h"
#include "platform_thread.h"
#include "atomic_flags.h"
#include "socket.h"          /* kl_sock_*: the listener a freestanding server brings up by hand */
#include "event_caps.h"      /* kl_internal_event_caps: is the loop a completion loop? */
#include "http_internal.h"   /* kl_internal_http_server_run_completion_loop: the freestanding run entry */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void h_ok(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    kl_http_response_json(res, 200, "{\"ok\":1}", 8);
}
static int mw_pass(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)res; (void)ud;
    return 0;
}
static KlWsServerConfig g_ws_cfg;   /* zero callbacks: never upgraded to in these tests */

/* ── The router seal ──────────────────────────────────────────────────────────────────────────── */

UTEST(router_seal, a_sealed_router_refuses_every_registration_and_keeps_its_tables) {
    KlAllocator a = kl_allocator_default();
    KlHttpRouter r;
    ASSERT_EQ(kl_http_router_init(&r, &a), 0);
    EXPECT_EQ(kl_http_router_is_sealed(&r), 0);
    ASSERT_EQ(kl_http_router_add(&r, "GET", "/a/:id", h_ok, (void *)1, NULL), 0);
    ASSERT_EQ(kl_http_router_use(&r, "*", "/*", mw_pass, NULL), 0);
    ASSERT_EQ(kl_http_router_use_post(&r, "*", "/*", mw_pass, NULL), 0);

    KlHttpRoute *m = NULL;
    KlHttpParam p[KL_HTTP_ROUTER_MAX_PARAMS];
    int np = 0;
    ASSERT_EQ(kl_http_router_match(&r, "GET", 3, "/a/7", 4, &m, p, &np), 200);
    ASSERT_TRUE(m == &r.routes[0]);

    kl_http_router_seal(&r);
    EXPECT_EQ(kl_http_router_is_sealed(&r), 1);
    kl_http_router_seal(&r);                                       /* idempotent */
    EXPECT_EQ(kl_http_router_is_sealed(&r), 1);

    KlHttpRoute *routes = r.routes;
    const int count = r.count, cap = r.capacity, mw = r.mw_count, pmw = r.post_mw_count;
    /* More than the initial capacity: unsealed, these would have moved the table. */
    for (int i = 0; i < 64; i++) {
        EXPECT_EQ(kl_http_router_add(&r, "GET", "/x", h_ok, NULL, NULL), -1);
        EXPECT_EQ(kl_http_router_add_streaming(&r, "POST", "/s", h_ok, NULL, kl_http_body_reader_buffer), -1);
        EXPECT_EQ(kl_http_router_add_streaming_async(&r, "POST", "/sa", h_ok, NULL, kl_http_body_reader_buffer), -1);
        EXPECT_EQ(kl_http_router_use(&r, "*", "/y/*", mw_pass, NULL), -1);
        EXPECT_EQ(kl_http_router_use_post(&r, "*", "/z/*", mw_pass, NULL), -1);
    }
    EXPECT_TRUE(r.routes == routes);
    EXPECT_EQ(r.count, count);
    EXPECT_EQ(r.capacity, cap);
    EXPECT_EQ(r.mw_count, mw);
    EXPECT_EQ(r.post_mw_count, pmw);

    /* Matching and the held match result are unchanged. */
    KlHttpRoute *m2 = NULL;
    ASSERT_EQ(kl_http_router_match(&r, "GET", 3, "/a/8", 4, &m2, p, &np), 200);
    EXPECT_TRUE(m2 == m);
    EXPECT_TRUE(m->user_data == (void *)1);
    EXPECT_EQ(kl_http_router_match(&r, "GET", 3, "/x", 2, &m2, p, &np), 404);

    /* Synthetic dispatch runs on a sealed router. */
    KlHttpRequest req;
    memset(&req, 0, sizeof req);
    req.method = "GET"; req.method_len = 3; req.path = "/a/9"; req.path_len = 4;
    KlHttpResponse res;
    ASSERT_EQ(kl_http_response_init(&res, &a), 0);
    EXPECT_EQ(kl_http_router_dispatch_synthetic(&r, &req, &res, 1), 200);
    EXPECT_EQ(res.status, 200);
    kl_http_response_free(&res);

    kl_http_router_free(&r);
    /* A fresh init starts unsealed. */
    ASSERT_EQ(kl_http_router_init(&r, &a), 0);
    EXPECT_EQ(kl_http_router_is_sealed(&r), 0);
    EXPECT_EQ(kl_http_router_add(&r, "GET", "/again", h_ok, NULL, NULL), 0);
    kl_http_router_free(&r);
}

UTEST(router_seal, null_is_ignored) {
    kl_http_router_seal(NULL);
    EXPECT_EQ(kl_http_router_is_sealed(NULL), 0);
}

/* ── A server before its run ──────────────────────────────────────────────────────────────────── */

static int g_log_refused;   /* ERROR logs of a refused registration (atomic: any thread logs) */
static void count_log(int level, const char *fmt, va_list ap, void *ud) {
    (void)ud; (void)ap;
    /* The refusal's text is in the format itself (the arguments only name the call). */
    if (level == KL_HTTP_SERVER_LOG_ERROR && strstr(fmt, "refused, the routing table is fixed"))
        (void)T_INC(g_log_refused);
}

static KlHttpServerConfig quiet_cfg(void) {
    KlHttpServerConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.port = 0;
    cfg.bind_addr = "127.0.0.1";
    cfg.max_connections = 16;
    cfg.log_fn = count_log;
    return cfg;
}

UTEST(server_registration, every_registration_works_before_the_run) {
    KlHttpServer s;
    KlHttpServerConfig cfg = quiet_cfg();
    ASSERT_EQ(kl_http_server_init(&s, &cfg), 0);
    T_STORE(g_log_refused, 0);
    EXPECT_EQ(kl_http_server_route(&s, "GET", "/a", h_ok, NULL, NULL), 0);
    EXPECT_EQ(kl_http_server_route_streaming(&s, "POST", "/s", h_ok, NULL, kl_http_body_reader_buffer), 0);
    EXPECT_EQ(kl_http_server_route_streaming_async(&s, "POST", "/sa", h_ok, NULL, kl_http_body_reader_buffer), 0);
    EXPECT_EQ(kl_http_server_use(&s, "*", "/*", mw_pass, NULL), 0);
    EXPECT_EQ(kl_http_server_use_post(&s, "*", "/*", mw_pass, NULL), 0);
    EXPECT_EQ(kl_http_server_ws_upgrade(&s, "/ws", &g_ws_cfg), 0);
    EXPECT_EQ(s.router.count, 4);
    EXPECT_TRUE(s.router.routes[3].ws_config == &g_ws_cfg);        /* ws_upgrade's slot write */
    EXPECT_EQ(s.router.mw_count, 1);
    EXPECT_EQ(s.router.post_mw_count, 1);
    EXPECT_EQ(kl_http_router_is_sealed(&s.router), 0);
    EXPECT_EQ(T_LOAD(g_log_refused), 0);
    EXPECT_EQ(kl_http_server_route(NULL, "GET", "/n", h_ok, NULL, NULL), -1);   /* NULL server */
    kl_http_server_free(&s);
}

#ifndef KEEL_DEBUG

/* ── Once the run has been entered ────────────────────────────────────────────────────────────── */

/* What one attempt at all six registrations (plus a direct router add) returned. */
typedef struct {
    int rc[7];
    int err[7];
    int done;   /* atomic */
} Attempt;

static KlHttpServer g_srv;
static KlPlatThread g_tid;
static int g_running;

static void try_all(Attempt *at) {
    int i = 0;
    KlHttpServer *s = &g_srv;
#define TRY(call) do { s->last_error = KL_ERR_NONE; at->rc[i] = (call); at->err[i] = (int)s->last_error; i++; } while (0)
    TRY(kl_http_server_route(s, "GET", "/late", h_ok, NULL, NULL));
    TRY(kl_http_server_route_streaming(s, "POST", "/late-s", h_ok, NULL, kl_http_body_reader_buffer));
    TRY(kl_http_server_route_streaming_async(s, "POST", "/late-sa", h_ok, NULL, kl_http_body_reader_buffer));
    TRY(kl_http_server_use(s, "*", "/late/*", mw_pass, NULL));
    TRY(kl_http_server_use_post(s, "*", "/late/*", mw_pass, NULL));
    TRY(kl_http_server_ws_upgrade(s, "/late-ws", &g_ws_cfg));
#undef TRY
    at->rc[i] = kl_http_router_add(&s->router, "GET", "/late-direct", h_ok, NULL, NULL);   /* the seal */
    at->err[i] = KL_ERR_INVALID_ARG;   /* the router has no last_error; only rc is checked */
    T_STORE(at->done, 1);
}

static int g_base_routes, g_base_mw, g_base_pmw;
static KlHttpRoute *g_base_table;

/* Each attempt: every call refused with KL_ERR_INVALID_ARG, six ERROR logs (the router add logs
 * nothing), nothing registered and the table where it was. */
static int refused_everything(const Attempt *at, int logs_before) {
    for (int i = 0; i < 7; i++)
        if (at->rc[i] != -1 || at->err[i] != (int)KL_ERR_INVALID_ARG) return 0;
    return T_LOAD(g_log_refused) - logs_before == 6 && g_srv.router.count == g_base_routes &&
           g_srv.router.mw_count == g_base_mw && g_srv.router.post_mw_count == g_base_pmw &&
           g_srv.router.routes == g_base_table;
}

static Attempt g_in_handler, g_in_mw, g_in_timer, g_in_watcher;
static void h_try(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud; (void)req;
    try_all(&g_in_handler);
    kl_http_response_json(res, 200, "{\"tried\":1}", 11);
}
static int mw_try(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)res; (void)ud;
    try_all(&g_in_mw);
    return 0;
}
static void t_try(void *ud) { (void)ud; try_all(&g_in_timer); }
static void h_arm_timer(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 10, t_try, NULL);
    kl_http_response_json(res, 200, "{\"armed\":1}", 11);
}
static KlWakeup g_wk;
static int g_wk_open;
static void w_try(KlSocketHandle fd, KlEventMask ready, void *ud) {
    (void)fd; (void)ready; (void)ud;
    kl_wakeup_drain(&g_wk);
    if (!T_LOAD(g_in_watcher.done)) try_all(&g_in_watcher);
}

/* The mid-body case: A's route counts its handler runs and checks its own user_data. */
static int g_a_factory;     /* atomic: A's headers were matched and its body reader made */
static int g_a_handled;     /* atomic */
static int g_a_marker;
static Attempt g_in_grow;
static KlHttpBodyReader *a_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    (void)ud;
    T_STORE(g_a_factory, 1);
    return kl_http_body_reader_buffer(alloc, req, NULL);
}
static void h_upload(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    const KlHttpBufReader *br = (const KlHttpBufReader *)req->body_reader;
    if (ud == &g_a_marker && br && br->len == 10 && memcmp(br->data, "0123456789", 10) == 0)
        (void)T_INC(g_a_handled);
    kl_http_response_json(res, 200, "{\"a\":1}", 7);
}
/* The handler that used to grow the table under A: many routes, well past any capacity. */
static void h_grow(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    int refused = 0;
    for (int i = 0; i < 200; i++)
        if (kl_http_server_route(&g_srv, "GET", "/filler", h_ok, NULL, NULL) < 0) refused++;
    try_all(&g_in_grow);
    kl_http_response_json(res, refused == 200 ? 200 : 500, "{}", 2);
}

static void server_thread_fn(void *arg) { (void)kl_http_server_run((KlHttpServer *)arg); }

static int start_server(void) {
    KlHttpServerConfig cfg = quiet_cfg();
    memset(&g_in_handler, 0, sizeof g_in_handler); memset(&g_in_mw, 0, sizeof g_in_mw);
    memset(&g_in_timer, 0, sizeof g_in_timer); memset(&g_in_watcher, 0, sizeof g_in_watcher);
    memset(&g_in_grow, 0, sizeof g_in_grow);
    T_STORE(g_a_factory, 0); T_STORE(g_a_handled, 0); T_STORE(g_log_refused, 0);
    if (kl_http_server_init(&g_srv, &cfg) != 0) return -1;
    if (kl_http_server_route(&g_srv, "GET", "/ok", h_ok, NULL, NULL) != 0) return -1;
    if (kl_http_server_route(&g_srv, "GET", "/try", h_try, NULL, NULL) != 0) return -1;
    if (kl_http_server_route(&g_srv, "GET", "/mw/try", h_ok, NULL, NULL) != 0) return -1;
    if (kl_http_server_route(&g_srv, "GET", "/arm", h_arm_timer, NULL, NULL) != 0) return -1;
    if (kl_http_server_route(&g_srv, "POST", "/upload", h_upload, &g_a_marker, a_factory) != 0) return -1;
    if (kl_http_server_route(&g_srv, "GET", "/grow", h_grow, NULL, NULL) != 0) return -1;
    if (kl_http_server_use(&g_srv, "GET", "/mw/*", mw_try, NULL) != 0) return -1;
    if (kl_wakeup_open(&g_wk) != 0) return -1;
    g_wk_open = 1;
    if (kl_watcher_add(kl_http_server_event_ctx(&g_srv), g_wk.rd, KL_EVENT_READ, w_try, NULL) != 0) return -1;
    g_base_routes = g_srv.router.count;
    g_base_mw = g_srv.router.mw_count;
    g_base_pmw = g_srv.router.post_mw_count;
    g_base_table = g_srv.router.routes;
    if (kl_internal_plat_thread_create(&g_tid, server_thread_fn, &g_srv) != 0) return -1;
    g_running = 1;
    for (int i = 0; i < 300 && kl_http_server_bound_port(&g_srv) <= 0; i++) kl_test_sleep_ms(10);
    return kl_http_server_bound_port(&g_srv);
}
static void stop_server(void) {
    if (g_running) { kl_http_server_stop(&g_srv); kl_internal_plat_thread_join(&g_tid); g_running = 0; }
}
static void free_server(void) {
    stop_server();
    if (g_wk_open) { kl_watcher_del(kl_http_server_event_ctx(&g_srv), g_wk.rd); kl_wakeup_close(&g_wk); g_wk_open = 0; }
    kl_http_server_free(&g_srv);
}

static int connect_to(int port) {
    int fd = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) { kl_test_closesock(fd); return -1; }
    return fd;
}
static int send_str(int fd, const char *p) {
    size_t n = strlen(p);
    while (n > 0) {
        long w = kl_test_sockwrite(fd, p, n);
        if (w <= 0) return -1;
        p += w; n -= (size_t)w;
    }
    return 0;
}
/* Read until the server closes (every request below says Connection: close) or ms pass. */
static char g_resp[8192];
static void read_all(int fd, int ms) {
    size_t len = 0;
    g_resp[0] = '\0';
    kl_test_set_rcvtimeo(fd, 100);
    for (int waited = 0; waited < ms; ) {
        long n = kl_test_sockread(fd, g_resp + len, sizeof g_resp - 1 - len);
        if (n == 0) break;
        if (n < 0) {
            if (kl_test_poll1(fd, 0, 0) != 0) {
                n = kl_test_sockread(fd, g_resp + len, sizeof g_resp - 1 - len);
                if (n <= 0) break;
            } else { waited += 100; continue; }
        }
        len += (size_t)n;
        g_resp[len] = '\0';
        if (len >= sizeof g_resp - 1) break;
    }
}
/* One request on its own connection; 1 if the answer is a 200 carrying `body_has`. */
static int get_200(int port, const char *path, const char *body_has) {
    int fd = connect_to(port);
    if (fd < 0) return 0;
    char rq[256];
    snprintf(rq, sizeof rq, "GET %s HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n", path);
    int ok = send_str(fd, rq) == 0;
    if (ok) read_all(fd, 3000);
    kl_test_closesock(fd);
    return ok && strncmp(g_resp, "HTTP/1.1 200", 12) == 0 && strstr(g_resp, body_has) != NULL;
}
static int wait_done(const Attempt *at) {
    for (int i = 0; i < 300 && !T_LOAD(*(int *)&at->done); i++) kl_test_sleep_ms(10);
    return T_LOAD(*(int *)&at->done);
}

UTEST(server_registration, refused_from_a_handler) {
    int port = start_server();
    ASSERT_GT(port, 0);
    EXPECT_EQ(kl_http_router_is_sealed(&g_srv.router), 1);
    EXPECT_TRUE(get_200(port, "/try", "\"tried\""));
    EXPECT_TRUE(wait_done(&g_in_handler));
    EXPECT_TRUE(refused_everything(&g_in_handler, 0));
    EXPECT_TRUE(get_200(port, "/ok", "\"ok\""));
    EXPECT_TRUE(get_200(port, "/late", "") == 0);                  /* never registered */
    free_server();
}

UTEST(server_registration, refused_from_pre_body_middleware) {
    int port = start_server();
    ASSERT_GT(port, 0);
    EXPECT_TRUE(get_200(port, "/mw/try", "\"ok\""));               /* the request goes on */
    EXPECT_TRUE(wait_done(&g_in_mw));
    EXPECT_TRUE(refused_everything(&g_in_mw, 0));
    EXPECT_TRUE(get_200(port, "/ok", "\"ok\""));
    free_server();
}

UTEST(server_registration, refused_from_a_timer_on_the_loop) {
    int port = start_server();
    ASSERT_GT(port, 0);
    EXPECT_TRUE(get_200(port, "/arm", "\"armed\""));
    EXPECT_TRUE(wait_done(&g_in_timer));
    EXPECT_TRUE(refused_everything(&g_in_timer, 0));
    EXPECT_TRUE(get_200(port, "/ok", "\"ok\""));
    free_server();
}

UTEST(server_registration, refused_from_a_watcher_on_the_loop) {
    int port = start_server();
    ASSERT_GT(port, 0);
    kl_wakeup_signal(&g_wk);
    EXPECT_TRUE(wait_done(&g_in_watcher));
    EXPECT_TRUE(refused_everything(&g_in_watcher, 0));
    EXPECT_TRUE(get_200(port, "/ok", "\"ok\""));
    free_server();
}

UTEST(server_registration, refused_from_another_thread_while_running) {
    int port = start_server();
    ASSERT_GT(port, 0);
    Attempt at;
    memset(&at, 0, sizeof at);
    try_all(&at);                                                  /* this thread is not the loop's */
    EXPECT_TRUE(refused_everything(&at, 0));
    EXPECT_TRUE(get_200(port, "/ok", "\"ok\""));
    free_server();
}

/* Connection A is mid-body on /upload (its route matched and held) while B's handler tries to add
 * routes. Before the contract, the adds grew the table and A's dispatch read the freed one. */
UTEST(server_registration, a_request_mid_body_keeps_its_route_while_another_handler_registers) {
    int port = start_server();
    ASSERT_GT(port, 0);
    int a = connect_to(port);
    ASSERT_TRUE(a >= 0);
    ASSERT_EQ(send_str(a, "POST /upload HTTP/1.1\r\nHost: t\r\nConnection: close\r\n"
                          "Content-Length: 10\r\n\r\n01234"), 0);
    for (int i = 0; i < 300 && !T_LOAD(g_a_factory); i++) kl_test_sleep_ms(10);
    ASSERT_EQ(T_LOAD(g_a_factory), 1);                             /* A is reading its body */

    EXPECT_TRUE(get_200(port, "/grow", "{}"));                     /* every add refused */
    EXPECT_TRUE(wait_done(&g_in_grow));
    EXPECT_TRUE(refused_everything(&g_in_grow, 200));              /* 200 adds + the six logged */
    EXPECT_EQ(T_LOAD(g_log_refused), 206);

    ASSERT_EQ(send_str(a, "56789"), 0);
    read_all(a, 3000);
    kl_test_closesock(a);
    EXPECT_EQ(strncmp(g_resp, "HTTP/1.1 200", 12), 0);
    EXPECT_TRUE(strstr(g_resp, "{\"a\":1}") != NULL);
    EXPECT_EQ(T_LOAD(g_a_handled), 1);                             /* through A's own route */
    EXPECT_TRUE(g_srv.router.routes == g_base_table);
    free_server();
}

/* After the run returns the server has run once: registration stays closed, a rerun is refused. */
UTEST(server_registration, refused_after_the_run_returned) {
    int port = start_server();
    ASSERT_GT(port, 0);
    stop_server();
    Attempt at;
    memset(&at, 0, sizeof at);
    try_all(&at);
    EXPECT_TRUE(refused_everything(&at, 0));
    g_srv.last_error = KL_ERR_NONE;
    EXPECT_EQ(kl_http_server_run(&g_srv), -1);                     /* run once per init, as before */
    EXPECT_EQ(g_srv.last_error, KL_ERR_INVALID_ARG);
    free_server();
}

/* A stop before the run makes it return 0 at once, without listening; it was still entered. */
UTEST(server_registration, refused_after_a_run_that_returned_at_once) {
    KlHttpServerConfig cfg = quiet_cfg();
    ASSERT_EQ(kl_http_server_init(&g_srv, &cfg), 0);
    ASSERT_EQ(kl_http_server_route(&g_srv, "GET", "/ok", h_ok, NULL, NULL), 0);
    g_base_routes = g_srv.router.count; g_base_mw = 0; g_base_pmw = 0; g_base_table = g_srv.router.routes;
    T_STORE(g_log_refused, 0);
    kl_http_server_stop(&g_srv);
    EXPECT_EQ(kl_http_server_run(&g_srv), 0);
    Attempt at;
    memset(&at, 0, sizeof at);
    try_all(&at);
    EXPECT_TRUE(refused_everything(&at, 0));
    kl_http_server_free(&g_srv);
}

#endif /* !KEEL_DEBUG */

/* ── The freestanding run entry: the completion loop driven directly ─────────────────────────────
 * A freestanding server (the UEFI selftests) never calls kl_http_server_run: it brings its listener
 * up by hand and calls kl_internal_http_server_run_completion_loop in a loop of its own. That entry closes
 * registration on its first tick, before the tick accepts or matches anything. Here the same loop
 * runs on a hosted completion backend (pollcomp, io_uring, IOCP); a readiness build skips. On
 * POSIX a request is already waiting on a listener brought up by hand, as the UEFI selftests bring
 * theirs up; on Windows (IOCP) the tick runs without a listener, because a hand-built listener is
 * not one the IOCP accept path serves (the accept never completes), so only the first-tick claim
 * and the refusals are checked there. */
static KlHttpServer fs_srv;
static int fs_rc = 99, fs_err = -1, fs_sealed_in_handler = -1;
static void fs_handler(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    fs_sealed_in_handler = kl_http_router_is_sealed(&fs_srv.router);
#ifndef KEEL_DEBUG
    fs_srv.last_error = KL_ERR_NONE;
    fs_rc = kl_http_server_route(&fs_srv, "GET", "/late", h_ok, NULL, NULL);   /* refused */
    fs_err = (int)fs_srv.last_error;
#endif
    kl_http_response_json(res, 200, "{\"fs\":1}", 8);
}
UTEST(freestanding_entry, the_first_completion_tick_closes_registration) {
    KlHttpServerConfig cfg = quiet_cfg();
    ASSERT_EQ(kl_http_server_init(&fs_srv, &cfg), 0);
    if (!(kl_internal_event_caps(&fs_srv.ev.loop) & KL_EVENT_CAP_COMPLETION)) {
        kl_http_server_free(&fs_srv);
        UTEST_SKIP("a readiness loop: the completion loop is not its run");
    }
    ASSERT_EQ(kl_http_server_route(&fs_srv, "GET", "/fs", fs_handler, NULL, NULL), 0);
    const int routes = fs_srv.router.count;
    T_STORE(g_log_refused, 0);
    fs_rc = 99; fs_err = -1; fs_sealed_in_handler = -1;

#ifndef _WIN32
    /* The listener, by hand, as the UEFI selftests bring theirs up. */
    KlSockAddr sa;
    ASSERT_EQ(kl_sockaddr_parse(&sa, "127.0.0.1", 0), 0);
    fs_srv.listen_fd = kl_sock_socket(fs_srv.ev.sockets, AF_INET, SOCK_STREAM, 0);
    ASSERT_TRUE(kl_handle_valid(fs_srv.listen_fd));
    kl_sock_set_cloexec(fs_srv.ev.sockets, fs_srv.listen_fd);
    ASSERT_EQ(kl_sock_bind(fs_srv.ev.sockets, fs_srv.listen_fd, &sa), 0);
    ASSERT_EQ(kl_sock_listen(fs_srv.ev.sockets, fs_srv.listen_fd, 16), 0);
    ASSERT_EQ(kl_sock_set_nonblocking(fs_srv.ev.sockets, fs_srv.listen_fd), 0);
    KlSockAddr la;
    ASSERT_EQ(kl_sock_get_local_addr(fs_srv.ev.sockets, fs_srv.listen_fd, &la), 0);
    const int port = (int)kl_sockaddr_port(&la);

    /* A request is already waiting when the first tick runs. */
    int fd = (int)socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_TRUE(fd >= 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    ASSERT_EQ(connect(fd, (struct sockaddr *)&addr, sizeof addr), 0);
    const char *rq = "GET /fs HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n";
    ASSERT_EQ(kl_test_sockwrite(fd, rq, strlen(rq)), (long)strlen(rq));
#endif

    EXPECT_EQ(kl_http_router_is_sealed(&fs_srv.router), 0);
    (void)kl_internal_http_server_run_completion_loop(&fs_srv);               /* the first tick */
    EXPECT_EQ(kl_http_router_is_sealed(&fs_srv.router), 1);
    EXPECT_EQ(kl_atomic_load_int(&fs_srv.run_started), 1);
#ifndef KEEL_DEBUG
    fs_srv.last_error = KL_ERR_NONE;
    EXPECT_EQ(kl_http_server_use(&fs_srv, "*", "/*", mw_pass, NULL), -1);
    EXPECT_EQ(fs_srv.last_error, KL_ERR_INVALID_ARG);
    EXPECT_EQ(kl_http_router_add(&fs_srv.router, "GET", "/direct", h_ok, NULL, NULL), -1);
#endif

#ifndef _WIN32
    /* Serve the waiting request: its handler already sees the sealed table and cannot register. */
    char buf[1024];
    size_t got = 0;
    buf[0] = '\0';
    for (int i = 0; i < 200 && !strstr(buf, "{\"fs\":1}"); i++) {
        (void)kl_internal_http_server_run_completion_loop(&fs_srv);
        while (got < sizeof buf - 1 && kl_test_poll1(fd, 0, 0) > 0) {
            long n = kl_test_sockread(fd, buf + got, sizeof buf - 1 - got);
            if (n <= 0) break;
            got += (size_t)n;
            buf[got] = '\0';
        }
    }
    kl_test_closesock(fd);
    EXPECT_EQ(strncmp(buf, "HTTP/1.1 200", 12), 0);
    EXPECT_EQ(fs_sealed_in_handler, 1);
#ifndef KEEL_DEBUG
    EXPECT_EQ(fs_rc, -1);
    EXPECT_EQ(fs_err, (int)KL_ERR_INVALID_ARG);
    EXPECT_EQ(T_LOAD(g_log_refused), 2);                              /* the use above + the handler's */
#endif
#endif /* !_WIN32 */
    EXPECT_EQ(fs_srv.router.count, routes);
    /* That was its run, so kl_http_server_run is refused. Only asked when the run was claimed: on
     * a server whose tick did not claim it, a run would serve here until stopped. */
    if (kl_atomic_load_int(&fs_srv.run_started))
        EXPECT_EQ(kl_http_server_run(&fs_srv), -1);
    kl_http_server_free(&fs_srv);
}

#if defined(KEEL_DEBUG) && !defined(NDEBUG) && !defined(_WIN32)
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
/* KEEL_DEBUG: a registration once the run has been entered asserts. Each child runs a server that
 * returns at once (a stop before the run), then registers, and must abort; the control child
 * registers before its run and must not. */
static void dt_quiet(int level, const char *fmt, va_list ap, void *ud) { (void)level; (void)fmt; (void)ap; (void)ud; }
static int dt_child(int which, int before_run) {
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        static KlHttpServer s;
        KlHttpServerConfig cfg;
        memset(&cfg, 0, sizeof cfg);
        cfg.bind_addr = "127.0.0.1";
        cfg.log_fn = dt_quiet;
        if (kl_http_server_init(&s, &cfg) != 0) _exit(3);
        if (!before_run) { kl_http_server_stop(&s); (void)kl_http_server_run(&s); }
        switch (which) {
        case 0: (void)kl_http_server_route(&s, "GET", "/x", h_ok, NULL, NULL); break;
        case 1: (void)kl_http_server_route_streaming(&s, "POST", "/x", h_ok, NULL, kl_http_body_reader_buffer); break;
        case 2: (void)kl_http_server_route_streaming_async(&s, "POST", "/x", h_ok, NULL, kl_http_body_reader_buffer); break;
        case 3: (void)kl_http_server_use(&s, "*", "/*", mw_pass, NULL); break;
        case 4: (void)kl_http_server_use_post(&s, "*", "/*", mw_pass, NULL); break;
        default: (void)kl_http_server_ws_upgrade(&s, "/ws", &g_ws_cfg); break;
        }
        _exit(0);   /* reaching here: nothing was detected */
    }
    int st = 0;
    if (waitpid(pid, &st, 0) != pid) return -1;
    if (WIFSIGNALED(st)) return WTERMSIG(st) == SIGABRT ? 1 : -1;
    return WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : -1;
}
UTEST(server_registration_debug, each_registration_after_the_run_asserts) {
    for (int which = 0; which < 6; which++) {
        EXPECT_EQ(dt_child(which, 0), 1);
        EXPECT_EQ(dt_child(which, 1), 0);                          /* control: before the run */
    }
}
#endif

UTEST_MAIN();
