/* test_http_server_body_limit.c: kl_http_server_set_max_body_size, the server-wide body limit set
 * after kl_http_server_init (http_server.h).
 *
 * The contract, case by case:
 *   - in the configuration phase (after a successful init, before the server starts serving) the
 *     call updates the configuration and every connection slot: a raised limit admits a body between
 *     the two values on HTTP/1.1, a lowered one answers 413 past it (Content-Length and chunked), and
 *     0 restores KL_HTTP_SERVER_DEFAULT_MAX_BODY_SIZE, as init does;
 *   - HTTP/2 enforces the same value (a minimal session driven by a real server, no nghttp2);
 *   - every connection sees it: requests reusing a keep-alive connection, and a new connection
 *     reusing the slot of a closed one (a one-slot server);
 *   - refused (-1, last_error KL_ERR_INVALID_ARG, the configuration and every slot unchanged) once
 *     the server has started serving: from a handler and from a timer while it runs, after a run
 *     that was stopped, after a run that returned at once, after a run that failed to start, and
 *     after the first tick of a
 *     freestanding completion loop; also for a failed init and a freed server; NULL is refused.
 *
 * Real server on loopback; the suite is enrolled on the readiness and completion lanes, so the
 * same observable result is asserted on every event backend. State written on the server thread is
 * read only after that thread is joined.
 */
#include "utest.h"
#include <keel/keel.h>
#include <keel/timer.h>
#include "net_compat.h"
#include "platform_thread.h"   /* Keel PAL threads: portable to MSVC */
#include "atomic_flags.h"
#include "event_caps.h"        /* kl_internal_event_caps: is the loop a completion loop? */
#include "http_internal.h"     /* kl_internal_http_server_run_completion_loop: the freestanding run entry */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static KlHttpServer sb_srv;
static KlPlatThread sb_tid;
static int sb_port;
static int sb_live;
static int sb_log_refused;      /* ERROR logs of a refused setter (atomic) */

static void sb_log(int level, const char *fmt, va_list ap, void *ud) {
    (void)ud; (void)ap;
    if (level == KL_HTTP_SERVER_LOG_ERROR && strstr(fmt, "configuration is fixed"))
        (void)T_INC(sb_log_refused);
}

/* Every slot carries `want` (and nothing else of the pool changed shape). */
static int sb_slots_are(const KlHttpServer *s, size_t want) {
    if (!s->pool.conns || s->pool.capacity <= 0) return 0;
    for (int i = 0; i < s->pool.capacity; i++)
        if (s->pool.conns[i].max_body_size != want) return 0;
    return 1;
}

/* Built-in buffer reader route: answers with the length it holds. */
static void sb_buf_handler(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    const KlHttpBufReader *br = (const KlHttpBufReader *)req->body_reader;
    char out[64];
    int n = snprintf(out, sizeof out, "n=%zu", br ? br->len : (size_t)0);
    kl_http_response_status(res, 200);
    kl_http_response_body_copy(res, out, (size_t)n);
}

/* ── A minimal HTTP/2 session ───────────────────────────────────────────────────────────────────
 * Not HTTP/2 framing: after the 24-byte preface each line "<n>\n" the client sends opens a new
 * stream (POST /buf, no content-length) and delivers an n-byte body in DATA pieces of up to 1000
 * bytes, then the end of the stream, through the server's session callbacks, which is where the
 * server applies its body limit. Each submitted response is written back as "<status>\n". */
typedef struct {
    KlHttp2ServerSession base;
    KlAllocator *alloc;
    KlHttp2ServerCallbacks *cb;
    void *ud;
    size_t preface_left;
    char line[32];
    size_t line_len;
    uint32_t next_id;
    char out[256];
    size_t out_len;
} SbH2;

static char sb_body[8192];

static int sb_h2_stream(SbH2 *m, size_t n) {
    const uint32_t id = m->next_id;
    m->next_id += 2;
    if (m->cb->on_request(m->ud, id, "POST", 4, "/buf", 4, NULL, 0, NULL, NULL, NULL, NULL, 0) < 0)
        return -1;
    while (n > 0) {
        const size_t k = n < 1000 ? n : 1000;
        if (m->cb->on_data(m->ud, id, sb_body, k) < 0) return -1;
        n -= k;
    }
    return m->cb->on_stream_end(m->ud, id) < 0 ? -1 : 0;
}

static kl_ssize_t sb_h2_recv(KlHttp2ServerSession *self, const void *data, size_t len) {
    SbH2 *m = (SbH2 *)self;
    const char *p = data;
    for (size_t i = 0; i < len; i++) {
        if (m->preface_left > 0) { m->preface_left--; continue; }
        if (p[i] != '\n') {
            if (m->line_len + 1 >= sizeof m->line) return -1;
            m->line[m->line_len++] = p[i];
            continue;
        }
        m->line[m->line_len] = '\0';
        m->line_len = 0;
        const size_t n = (size_t)strtoul(m->line, NULL, 10);
        if (n > sizeof sb_body * 4) return -1;
        if (sb_h2_stream(m, n) < 0) return -1;
    }
    return (kl_ssize_t)len;
}

static int sb_h2_submit(KlHttp2ServerSession *self, uint32_t id, int status, const char **hn,
                        const char **hv, int nh, const void *body, size_t body_len) {
    SbH2 *m = (SbH2 *)self;
    (void)id; (void)hn; (void)hv; (void)nh; (void)body; (void)body_len;
    if (m->out_len + 8 > sizeof m->out) return -1;
    m->out_len += (size_t)snprintf(m->out + m->out_len, sizeof m->out - m->out_len, "%d\n", status);
    return 0;
}

static int sb_h2_want_write(KlHttp2ServerSession *self) { return ((SbH2 *)self)->out_len > 0; }

static int sb_h2_flush(KlHttp2ServerSession *self) {
    SbH2 *m = (SbH2 *)self;
    while (m->out_len > 0) {
        kl_ssize_t w = m->cb->send(m->ud, m->out, m->out_len);
        if (w < 0) return -1;
        if (w == 0) break;
        memmove(m->out, m->out + w, m->out_len - (size_t)w);
        m->out_len -= (size_t)w;
    }
    return 0;
}

static int sb_h2_shutdown(KlHttp2ServerSession *self) { (void)self; return 0; }

static void sb_h2_destroy(KlHttp2ServerSession *self) {
    SbH2 *m = (SbH2 *)self;
    kl_free(m->alloc, m, sizeof(*m));
}

static KlHttp2ServerSession *sb_h2_factory(KlAllocator *alloc, KlHttp2ServerCallbacks *cb,
                                           void *ud) {
    SbH2 *m = kl_malloc(alloc, sizeof(*m));
    if (!m) return NULL;
    memset(m, 0, sizeof(*m));
    m->base.recv = sb_h2_recv;
    m->base.submit_response = sb_h2_submit;
    m->base.want_write = sb_h2_want_write;
    m->base.flush = sb_h2_flush;
    m->base.shutdown = sb_h2_shutdown;
    m->base.destroy = sb_h2_destroy;
    m->alloc = alloc;
    m->cb = cb;
    m->ud = ud;
    m->preface_left = 24;
    m->next_id = 1;
    return &m->base;
}

static KlHttp2ServerConfig sb_h2_cfg = { .factory = sb_h2_factory };

/* ── Server lifecycle ───────────────────────────────────────────────────────────────────────── */

static void sb_thread(void *a) { (void)a; kl_http_server_run(&sb_srv); }

static void sb_join(void) {
    if (!sb_live) return;
    kl_http_server_stop(&sb_srv);
    kl_internal_plat_thread_join(&sb_tid);
    sb_live = 0;
}

static void sb_teardown(void) {
    sb_join();
    kl_http_server_free(&sb_srv);
}

static KlHttpServerConfig sb_cfg(size_t init_limit, int max_conns, int h2) {
    KlHttpServerConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.port = 0;
    cfg.bind_addr = "127.0.0.1";
    cfg.max_body_size = init_limit;
    cfg.max_connections = max_conns;
    cfg.log_fn = sb_log;
    if (h2) cfg.h2 = &sb_h2_cfg;
    return cfg;
}

static int sb_init(size_t init_limit, int max_conns, int h2) {
    KlHttpServerConfig cfg = sb_cfg(init_limit, max_conns, h2);
    T_STORE(sb_log_refused, 0);
    if (kl_http_server_init(&sb_srv, &cfg) != 0) return -1;
    if (kl_http_server_route(&sb_srv, "POST", "/buf", sb_buf_handler, NULL,
                             kl_http_body_reader_buffer) != 0) return -1;
    return 0;
}

static int sb_run(void) {
    if (kl_internal_plat_thread_create(&sb_tid, sb_thread, NULL) != 0) return -1;
    sb_live = 1;
    for (int i = 0; i < 400 && kl_http_server_bound_port(&sb_srv) == 0; i++) kl_test_sleep_ms(5);
    sb_port = kl_http_server_bound_port(&sb_srv);
    return sb_port > 0 ? 0 : -1;
}

/* ── Client helpers ─────────────────────────────────────────────────────────────────────────── */

static int sb_connect(void) {
    int fd = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)sb_port);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0) { kl_test_closesock(fd); return -1; }
    kl_test_set_rcvtimeo(fd, 5000);   /* a regression fails rather than hangs */
    return fd;
}

static int sb_write_all(int fd, const char *p, size_t n) {
    while (n > 0) {
        long w = kl_test_sockwrite(fd, p, n);
        if (w <= 0) return -1;
        p += w; n -= (size_t)w;
    }
    return 0;
}

/* One request on `fd`: a Content-Length body of `n` bytes (chunked: chunks of up to 500). With
 * `body` 0 only the head is sent (the server can refuse a declared length before the body). */
static int sb_send(int fd, size_t n, int chunked, int body, int close) {
    char head[256];
    snprintf(head, sizeof head, "POST /buf HTTP/1.1\r\nHost: x\r\n%s%s\r\n",
             chunked ? "Transfer-Encoding: chunked\r\n" : "",
             close ? "Connection: close\r\n" : "");
    if (!chunked) {
        char cl[64];
        snprintf(cl, sizeof cl, "Content-Length: %zu\r\n\r\n", n);
        /* Head without its final CRLF, then the length line and the blank line. */
        size_t hl = strlen(head) - 2;
        if (sb_write_all(fd, head, hl) < 0 || sb_write_all(fd, cl, strlen(cl)) < 0) return -1;
        return body && n ? sb_write_all(fd, sb_body, n) : 0;
    }
    if (sb_write_all(fd, head, strlen(head)) < 0) return -1;
    while (n > 0) {
        const size_t k = n < 500 ? n : 500;
        char sz[32];
        snprintf(sz, sizeof sz, "%zx\r\n", k);
        if (sb_write_all(fd, sz, strlen(sz)) < 0 || sb_write_all(fd, sb_body, k) < 0 ||
            sb_write_all(fd, "\r\n", 2) < 0) return -1;
        n -= k;
    }
    return sb_write_all(fd, "0\r\n\r\n", 5);
}

/* Read one response (head + Content-Length body); returns its status, or -1. `out` gets the body. */
static int sb_recv(int fd, char *out, size_t cap) {
    char buf[4096];
    size_t got = 0;
    out[0] = '\0';
    for (;;) {
        buf[got] = '\0';
        char *eoh = strstr(buf, "\r\n\r\n");
        if (eoh) {
            const char *cl = strstr(buf, "Content-Length: ");
            size_t blen = cl && cl < eoh ? (size_t)strtoul(cl + 16, NULL, 10) : 0;
            size_t hlen = (size_t)(eoh + 4 - buf);
            while (got < hlen + blen && got < sizeof buf - 1) {
                long r = kl_test_sockread(fd, buf + got, sizeof buf - 1 - got);
                if (r <= 0) return -1;
                got += (size_t)r;
            }
            if (got < hlen + blen) return -1;
            size_t k = blen < cap - 1 ? blen : cap - 1;
            memcpy(out, buf + hlen, k);
            out[k] = '\0';
            if (strncmp(buf, "HTTP/1.1 ", 9) != 0) return -1;
            return atoi(buf + 9);
        }
        if (got >= sizeof buf - 1) return -1;
        long r = kl_test_sockread(fd, buf + got, sizeof buf - 1 - got);
        if (r <= 0) return -1;
        got += (size_t)r;
    }
}

/* One request on a fresh connection that closes after it. */
static int sb_exchange(size_t n, int chunked, char *out, size_t cap) {
    int fd = sb_connect();
    if (fd < 0) return -1;
    /* A declared length over the limit is refused before the body: do not send it. */
    int st = sb_send(fd, n, chunked, 1, 1) < 0 ? -1 : sb_recv(fd, out, cap);
    kl_test_closesock(fd);
    return st;
}

static int sb_status_n(size_t n, int chunked) {
    char out[128];
    int st = sb_exchange(n, chunked, out, sizeof out);
    if (st == 200) {
        char want[64];
        snprintf(want, sizeof want, "n=%zu", n);
        if (strcmp(out, want) != 0) return -2;   /* the body did not arrive whole */
    }
    return st;
}

/* HTTP/2: one stream per body size on one connection; returns the status of each. */
static int sb_h2_statuses(const size_t *sizes, int count, int *status) {
    int fd = sb_connect();
    if (fd < 0) return -1;
    static const char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    int rc = sb_write_all(fd, preface, 24);
    for (int i = 0; rc == 0 && i < count; i++) {
        char line[32];
        snprintf(line, sizeof line, "%zu\n", sizes[i]);
        if (sb_write_all(fd, line, strlen(line)) < 0) { rc = -1; break; }
        char got[16];
        size_t k = 0;
        for (;;) {
            long r = kl_test_sockread(fd, got + k, 1);
            if (r <= 0) { rc = -1; break; }
            if (got[k] == '\n') { got[k] = '\0'; break; }
            if (++k >= sizeof got - 1) { rc = -1; break; }
        }
        if (rc == 0) status[i] = atoi(got);
    }
    kl_test_closesock(fd);
    return rc;
}

/* ── The configuration phase ────────────────────────────────────────────────────────────────── */

/* Raised: a body between the init limit and the new one is accepted, Content-Length and chunked;
 * past the new one it is still refused. */
UTEST(server_body_limit, increase_admits_a_body_between_the_limits) {
    ASSERT_EQ(0, sb_init(1000, 4, 0));
    ASSERT_EQ(kl_http_server_set_max_body_size(&sb_srv, 4000), 0);
    EXPECT_EQ(sb_srv.config.max_body_size, (size_t)4000);
    EXPECT_TRUE(sb_slots_are(&sb_srv, 4000));
    ASSERT_EQ(0, sb_run());
    EXPECT_EQ(sb_status_n(3000, 0), 200);
    EXPECT_EQ(sb_status_n(3000, 1), 200);
    EXPECT_EQ(sb_status_n(4000, 0), 200);
    EXPECT_EQ(sb_status_n(4001, 0), 413);
    EXPECT_EQ(sb_status_n(4500, 1), 413);
    sb_teardown();
    EXPECT_EQ(T_LOAD(sb_log_refused), 0);
}

/* Lowered: a body over the new limit is answered 413, Content-Length and chunked; at it, 200. */
UTEST(server_body_limit, decrease_refuses_past_the_new_limit) {
    ASSERT_EQ(0, sb_init(0, 4, 0));                  /* the 1 MB default */
    ASSERT_EQ(kl_http_server_set_max_body_size(&sb_srv, 1000), 0);
    EXPECT_TRUE(sb_slots_are(&sb_srv, 1000));
    ASSERT_EQ(0, sb_run());
    EXPECT_EQ(sb_status_n(1001, 0), 413);
    EXPECT_EQ(sb_status_n(1500, 1), 413);
    EXPECT_EQ(sb_status_n(1000, 0), 200);
    EXPECT_EQ(sb_status_n(1000, 1), 200);
    sb_teardown();
}

/* 0 selects KL_HTTP_SERVER_DEFAULT_MAX_BODY_SIZE, as init does, also after a nonzero set. */
UTEST(server_body_limit, zero_restores_the_default) {
    ASSERT_EQ(0, sb_init(1000, 4, 0));
    ASSERT_EQ(kl_http_server_set_max_body_size(&sb_srv, 5000), 0);
    ASSERT_EQ(kl_http_server_set_max_body_size(&sb_srv, 0), 0);
    EXPECT_EQ(sb_srv.config.max_body_size, (size_t)KL_HTTP_SERVER_DEFAULT_MAX_BODY_SIZE);
    EXPECT_TRUE(sb_slots_are(&sb_srv, KL_HTTP_SERVER_DEFAULT_MAX_BODY_SIZE));
    ASSERT_EQ(0, sb_run());
    EXPECT_EQ(sb_status_n(6000, 0), 200);            /* over both 1000 and 5000 */
    EXPECT_EQ(sb_status_n(6000, 1), 200);
    sb_teardown();
}

/* The last set before the run wins; SIZE_MAX is a value like any other. */
UTEST(server_body_limit, the_last_set_wins) {
    ASSERT_EQ(0, sb_init(1000, 4, 0));
    ASSERT_EQ(kl_http_server_set_max_body_size(&sb_srv, SIZE_MAX), 0);
    EXPECT_TRUE(sb_slots_are(&sb_srv, SIZE_MAX));
    ASSERT_EQ(kl_http_server_set_max_body_size(&sb_srv, 2000), 0);
    EXPECT_EQ(sb_srv.config.max_body_size, (size_t)2000);
    EXPECT_TRUE(sb_slots_are(&sb_srv, 2000));
    ASSERT_EQ(0, sb_run());
    EXPECT_EQ(sb_status_n(2000, 0), 200);
    EXPECT_EQ(sb_status_n(2001, 0), 413);
    sb_teardown();
}

/* HTTP/2 enforces the value the call set: raised (a body between the limits is answered 200, one
 * past the new limit 413) and lowered (past the new limit 413, at it 200). */
UTEST(server_body_limit, http2_enforces_the_set_limit) {
    ASSERT_EQ(0, sb_init(1000, 4, 1));
    ASSERT_EQ(kl_http_server_set_max_body_size(&sb_srv, 4000), 0);
    ASSERT_EQ(0, sb_run());
    size_t up[] = { 3000, 4000, 4001, 500 };
    int st_up[4] = { 0, 0, 0, 0 };
    EXPECT_EQ(sb_h2_statuses(up, 4, st_up), 0);
    sb_teardown();
    EXPECT_EQ(st_up[0], 200);
    EXPECT_EQ(st_up[1], 200);
    EXPECT_EQ(st_up[2], 413);
    EXPECT_EQ(st_up[3], 200);                         /* the session goes on after a 413 */

    ASSERT_EQ(0, sb_init(0, 4, 1));
    ASSERT_EQ(kl_http_server_set_max_body_size(&sb_srv, 1000), 0);
    ASSERT_EQ(0, sb_run());
    size_t down[] = { 1500, 1000 };
    int st_down[2] = { 0, 0 };
    EXPECT_EQ(sb_h2_statuses(down, 2, st_down), 0);
    sb_teardown();
    EXPECT_EQ(st_down[0], 413);
    EXPECT_EQ(st_down[1], 200);
}

/* Every connection sees the value: requests reusing a keep-alive connection, then a new connection
 * on the server's only slot (the slot the first one released). */
UTEST(server_body_limit, keep_alive_and_slot_reuse_see_the_updated_limit) {
    ASSERT_EQ(0, sb_init(1000, 1, 0));               /* one slot: every connection reuses it */
    ASSERT_EQ(kl_http_server_set_max_body_size(&sb_srv, 3000), 0);
    ASSERT_EQ(0, sb_run());
    char out[128];

    int fd = sb_connect();
    ASSERT_TRUE(fd >= 0);
    int a1 = sb_send(fd, 2000, 0, 1, 0) == 0 ? sb_recv(fd, out, sizeof out) : -1;
    int a2 = sb_send(fd, 2500, 1, 1, 0) == 0 ? sb_recv(fd, out, sizeof out) : -1;
    int a2_whole = strcmp(out, "n=2500") == 0;
    int a3 = sb_send(fd, 3500, 0, 0, 0) == 0 ? sb_recv(fd, out, sizeof out) : -1;
    kl_test_closesock(fd);

    int b1 = sb_status_n(2000, 0);                    /* a new connection, the same slot */
    int b2 = sb_status_n(3001, 1);
    int b3 = sb_status_n(3000, 1);
    sb_teardown();
    EXPECT_EQ(a1, 200);
    EXPECT_EQ(a2, 200);
    EXPECT_TRUE(a2_whole);
    EXPECT_EQ(a3, 413);
    EXPECT_EQ(b1, 200);
    EXPECT_EQ(b2, 413);
    EXPECT_EQ(b3, 200);
}

/* ── Refusals ───────────────────────────────────────────────────────────────────────────────── */

typedef struct {
    int rc;
    int err;
    size_t cfg;
    int slots_kept;
    int ran;
} SbTry;

static SbTry sb_from_handler, sb_from_timer;

static void sb_try(SbTry *t, size_t expect_kept) {
    sb_srv.last_error = KL_ERR_NONE;
    t->rc = kl_http_server_set_max_body_size(&sb_srv, 77);
    t->err = (int)sb_srv.last_error;
    t->cfg = sb_srv.config.max_body_size;
    t->slots_kept = sb_slots_are(&sb_srv, expect_kept);
    t->ran = 1;
}

static void sb_try_handler(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    sb_try(&sb_from_handler, 2000);
    kl_http_response_status(res, 200);
    kl_http_response_body_copy(res, "tried", 5);
}

static void sb_try_timer(void *ud) { (void)ud; sb_try(&sb_from_timer, 2000); }

/* While the server runs: refused from a handler and from a timer on its loop, nothing changed, and
 * requests keep the limit set before the run. */
UTEST(server_body_limit, refused_while_serving_from_a_handler_and_a_timer) {
    ASSERT_EQ(0, sb_init(1000, 4, 0));
    ASSERT_EQ(kl_http_server_route(&sb_srv, "GET", "/try", sb_try_handler, NULL, NULL), 0);
    ASSERT_EQ(kl_http_server_set_max_body_size(&sb_srv, 2000), 0);
    memset(&sb_from_handler, 0, sizeof sb_from_handler);
    memset(&sb_from_timer, 0, sizeof sb_from_timer);
    ASSERT_TRUE(kl_timer_add(kl_http_server_event_ctx(&sb_srv), 1, sb_try_timer, NULL) >= 0);
    ASSERT_EQ(0, sb_run());

    int fd = sb_connect();
    ASSERT_TRUE(fd >= 0);
    const char *rq = "GET /try HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    char out[128];
    int tried = sb_write_all(fd, rq, strlen(rq)) == 0 ? sb_recv(fd, out, sizeof out) : -1;
    kl_test_closesock(fd);
    int still = sb_status_n(2000, 0);                 /* the limit set before the run */
    int over = sb_status_n(2001, 0);
    for (int i = 0; i < 200 && T_LOAD(sb_log_refused) < 2; i++) kl_test_sleep_ms(5);
    sb_join();

    EXPECT_EQ(tried, 200);
    EXPECT_EQ(still, 200);
    EXPECT_EQ(over, 413);
    EXPECT_EQ(sb_from_handler.ran, 1);
    EXPECT_EQ(sb_from_handler.rc, -1);
    EXPECT_EQ(sb_from_handler.err, (int)KL_ERR_INVALID_ARG);
    EXPECT_EQ(sb_from_handler.cfg, (size_t)2000);
    EXPECT_TRUE(sb_from_handler.slots_kept);
    EXPECT_EQ(sb_from_timer.ran, 1);
    EXPECT_EQ(sb_from_timer.rc, -1);
    EXPECT_EQ(sb_from_timer.err, (int)KL_ERR_INVALID_ARG);
    EXPECT_EQ(sb_from_timer.cfg, (size_t)2000);
    EXPECT_TRUE(sb_from_timer.slots_kept);
    EXPECT_EQ(T_LOAD(sb_log_refused), 2);
    EXPECT_EQ(sb_srv.config.max_body_size, (size_t)2000);
    EXPECT_TRUE(sb_slots_are(&sb_srv, 2000));
    kl_http_server_free(&sb_srv);
}

/* A server that ran and was stopped is not back in its configuration phase: refused, nothing
 * changed. The same after a run that returned at once (a stop before the run), and 0 (the default)
 * is refused like any other value. */
UTEST(server_body_limit, refused_after_the_server_ran_and_stopped) {
    ASSERT_EQ(0, sb_init(1000, 4, 0));
    ASSERT_EQ(kl_http_server_set_max_body_size(&sb_srv, 1500), 0);
    ASSERT_EQ(0, sb_run());
    EXPECT_EQ(sb_status_n(1500, 0), 200);
    sb_join();
    EXPECT_EQ(kl_atomic_load_int(&sb_srv.running), 0);

    sb_srv.last_error = KL_ERR_NONE;
    EXPECT_EQ(kl_http_server_set_max_body_size(&sb_srv, 9000), -1);
    EXPECT_EQ(sb_srv.last_error, KL_ERR_INVALID_ARG);
    EXPECT_EQ(kl_http_server_set_max_body_size(&sb_srv, 0), -1);
    EXPECT_EQ(sb_srv.config.max_body_size, (size_t)1500);
    EXPECT_TRUE(sb_slots_are(&sb_srv, 1500));
    EXPECT_EQ(T_LOAD(sb_log_refused), 2);
    kl_http_server_free(&sb_srv);

    /* A run that returned at once: it still started serving. */
    ASSERT_EQ(0, sb_init(1000, 4, 0));
    kl_http_server_stop(&sb_srv);
    EXPECT_EQ(kl_http_server_run(&sb_srv), 0);
    sb_srv.last_error = KL_ERR_NONE;
    EXPECT_EQ(kl_http_server_set_max_body_size(&sb_srv, 9000), -1);
    EXPECT_EQ(sb_srv.last_error, KL_ERR_INVALID_ARG);
    EXPECT_EQ(sb_srv.config.max_body_size, (size_t)1000);
    EXPECT_TRUE(sb_slots_are(&sb_srv, 1000));
    kl_http_server_free(&sb_srv);
}

/* A run that fails to start (an invalid bind address: refused before any socket exists, the same on
 * every platform) has still started serving: kl_http_server_run returns -1 and the setter is refused,
 * nothing changed. A failed start must not reopen the configuration phase. */
UTEST(server_body_limit, refused_after_a_run_that_failed_to_start) {
    KlHttpServerConfig cfg = sb_cfg(1000, 4, 0);
    cfg.bind_addr = "not-an-address";
    T_STORE(sb_log_refused, 0);
    ASSERT_EQ(kl_http_server_init(&sb_srv, &cfg), 0);
    ASSERT_EQ(kl_http_server_set_max_body_size(&sb_srv, 1500), 0);
    EXPECT_EQ(kl_http_server_run(&sb_srv), -1);
    EXPECT_EQ(kl_atomic_load_int(&sb_srv.running), 0);
    sb_srv.last_error = KL_ERR_NONE;
    EXPECT_EQ(kl_http_server_set_max_body_size(&sb_srv, 9000), -1);
    EXPECT_EQ(sb_srv.last_error, KL_ERR_INVALID_ARG);
    EXPECT_EQ(kl_http_server_set_max_body_size(&sb_srv, 0), -1);
    EXPECT_EQ(sb_srv.config.max_body_size, (size_t)1500);
    EXPECT_TRUE(sb_slots_are(&sb_srv, 1500));
    EXPECT_EQ(T_LOAD(sb_log_refused), 2);
    kl_http_server_free(&sb_srv);
}

/* The freestanding run entry: the first tick of kl_internal_http_server_run_completion_loop starts serving,
 * as kl_http_server_run does. Completion loops only (a readiness build skips). */
UTEST(server_body_limit, refused_after_the_first_freestanding_tick) {
    ASSERT_EQ(0, sb_init(1000, 4, 0));
    if (!(kl_internal_event_caps(&sb_srv.ev.loop) & KL_EVENT_CAP_COMPLETION)) {
        kl_http_server_free(&sb_srv);
        UTEST_SKIP("a readiness loop: the completion loop is not its run");
    }
    ASSERT_EQ(kl_http_server_set_max_body_size(&sb_srv, 1200), 0);
    (void)kl_internal_http_server_run_completion_loop(&sb_srv);
    sb_srv.last_error = KL_ERR_NONE;
    EXPECT_EQ(kl_http_server_set_max_body_size(&sb_srv, 9000), -1);
    EXPECT_EQ(sb_srv.last_error, KL_ERR_INVALID_ARG);
    EXPECT_EQ(sb_srv.config.max_body_size, (size_t)1200);
    EXPECT_TRUE(sb_slots_are(&sb_srv, 1200));
    kl_http_server_free(&sb_srv);
}

/* Not a server in its configuration phase: NULL, a failed init, a freed server. */
UTEST(server_body_limit, refused_without_an_initialised_server) {
    EXPECT_EQ(kl_http_server_set_max_body_size(NULL, 1000), -1);

    KlHttpServerConfig cfg = sb_cfg(1000, 4, 0);
    cfg.transport = (KlHttpServerTransport)99;          /* init fails */
    ASSERT_EQ(kl_http_server_init(&sb_srv, &cfg), -1);
    sb_srv.last_error = KL_ERR_NONE;
    EXPECT_EQ(kl_http_server_set_max_body_size(&sb_srv, 2000), -1);
    EXPECT_EQ(sb_srv.last_error, KL_ERR_INVALID_ARG);
    EXPECT_EQ(sb_srv.config.max_body_size, (size_t)1000);

    ASSERT_EQ(0, sb_init(1000, 4, 0));
    kl_http_server_free(&sb_srv);
    sb_srv.last_error = KL_ERR_NONE;
    EXPECT_EQ(kl_http_server_set_max_body_size(&sb_srv, 2000), -1);
    EXPECT_EQ(sb_srv.last_error, KL_ERR_INVALID_ARG);
    EXPECT_EQ(sb_srv.config.max_body_size, (size_t)1000);
    EXPECT_EQ(T_LOAD(sb_log_refused), 0);             /* only a serving server's refusal logs */
}

UTEST_MAIN();
