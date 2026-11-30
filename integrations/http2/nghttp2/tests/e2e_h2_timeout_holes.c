/*
 * e2e_h2_timeout_holes.c: what bounds an HTTP/2 connection whose client never finishes a header
 * block, and one whose client keeps uploading after an early streamed answer.
 *
 * A raw client (nghttp2 for the frames it parses and for its own requests, hand-built frames for the
 * header block it trickles) against a KEEL server with read_timeout_ms = body_timeout_ms =
 * header_timeout_ms = 400 and max_connections = 8. Cases:
 *   hb-idle:   HEADERS without END_HEADERS, then a CONTINUATION whose payload trickles 1 byte per
 *              50 ms, on an otherwise idle connection;
 *   hb-ping:   HEADERS without END_HEADERS, then a PING 200 ms later instead of the CONTINUATION
 *              (not allowed inside a header block: a connection error), then the trickle;
 *   hb-active: the same, while another stream of the connection is held by the application (an
 *              endless streamed answer, one tick per 100 ms);
 *   sse:       control for hb-active: the endless streamed answer alone, no header block;
 *   up-ends:   pre-body middleware answers POST /early with a streamed response that ends after
 *              1 s while the client keeps uploading 1 byte per 50 ms, never END_STREAM;
 *   up-held:   the same with a streamed response that never ends.
 * Each case prints how long the server held the connection (6 s cap), whether a GOAWAY came, and the
 * bytes the client got to upload. Exits non-zero when a header block outlives header_timeout_ms, or
 * when an upload outlives its answer.
 */
#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#include <keel/keel.h>
#include "keel_http2_nghttp2.h"
#include <nghttp2/nghttp2.h>

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define T_MS 400
#define CAP_MS 6000

static void nap(int ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

/* ── Server: an endless (or 1 s) streamed answer, from a handler or from pre-body middleware ── */

typedef struct {
    KlHttpResponse *res;
    int64_t timer;
    int armed, closed;
    uint64_t end_at;            /* 0: never ends */
} Producer;

static KlHttpServer g_srv;
static Producer g_prod[16];
static int g_nprod;
static KlEventCtx *ev(void) { return kl_http_server_event_ctx(&g_srv); }

static void prod_tick(void *ud) {
    Producer *p = ud;
    p->armed = 0;
    if (p->closed || !p->res) return;
    if (p->end_at && kl_monotonic_ms() >= p->end_at) {
        (void)kl_http_response_end_stream(p->res);
        return;
    }
    (void)kl_http_response_stream_try_write(p->res, "x\n", 2);
    p->timer = kl_timer_add(ev(), 100, prod_tick, p);
    p->armed = p->timer >= 0;
}
static void prod_closed(void *ud, int completed) {
    (void)completed;
    Producer *p = ud;
    p->closed = 1;
    p->res = NULL;
    if (p->armed) kl_timer_cancel(ev(), p->timer);
    p->armed = 0;
}
static void prod_begin(KlHttpResponse *res, uint64_t end_after_ms) {
    if (g_nprod >= 16) return;
    Producer *p = &g_prod[g_nprod++];
    memset(p, 0, sizeof *p);
    KlHttpResponseWriteFn w; void *wc;
    if (kl_http_response_begin_stream(res, 200, &w, &wc) < 0) return;
    p->res = res;
    p->end_at = end_after_ms ? kl_monotonic_ms() + end_after_ms : 0;
    kl_http_response_stream_on_close(res, prod_closed, p);
    prod_tick(p);
}
static void handle_events(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    prod_begin(res, 0);
}
static int early_mw(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    if (req->path_len == 6 && memcmp(req->path, "/early", 6) == 0) { prod_begin(res, 1000); return 1; }
    if (req->path_len == 5 && memcmp(req->path, "/held", 5) == 0) { prod_begin(res, 0); return 1; }
    return 0;
}
static void handle_up(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    kl_http_response_json(res, 200, "{}", 2);
}
static void *srv_thread(void *a) { (void)a; kl_http_server_run(&g_srv); return NULL; }

/* ── Client ── */

#if defined(_WIN32)
typedef SOCKET RawSock;
#define RAW_BAD INVALID_SOCKET
static void raw_close(RawSock fd) { closesocket(fd); }
static int raw_poll(RawSock fd, int ms) { WSAPOLLFD p = { fd, POLLRDNORM, 0 }; return WSAPoll(&p, 1, ms); }
#else
typedef int RawSock;
#define RAW_BAD (-1)
static void raw_close(RawSock fd) { close(fd); }
static int raw_poll(RawSock fd, int ms) { struct pollfd p = { fd, POLLIN, 0 }; return poll(&p, 1, ms); }
#endif

typedef struct {
    RawSock fd;
    nghttp2_session *ng;
    int goaway, eof;
    uint64_t t0, eof_ms;
    int32_t up_id;              /* the uploading stream */
    int up_closed, up_ended_by_server;
    uint32_t up_close_code;
    size_t uploaded;
    int drip;                   /* bytes the body provider may hand out */
} Cli;

static uint64_t rel(const Cli *c) { return kl_monotonic_ms() - c->t0; }

static ssize_t cli_send_cb(nghttp2_session *ng, const uint8_t *d, size_t n, int fl, void *ud) {
    (void)ng; (void)fl;
    Cli *c = ud;
    int w = (int)send(c->fd, (const char *)d, (int)n, 0);
    return w > 0 ? (ssize_t)w : NGHTTP2_ERR_CALLBACK_FAILURE;
}
static int cli_frame_cb(nghttp2_session *ng, const nghttp2_frame *f, void *ud) {
    (void)ng;
    Cli *c = ud;
    if (f->hd.type == NGHTTP2_GOAWAY) c->goaway = 1;
    if (f->hd.stream_id == c->up_id && (f->hd.flags & NGHTTP2_FLAG_END_STREAM) &&
        (f->hd.type == NGHTTP2_DATA || f->hd.type == NGHTTP2_HEADERS))
        c->up_ended_by_server = 1;
    return 0;
}
static int cli_close_cb(nghttp2_session *ng, int32_t id, uint32_t code, void *ud) {
    (void)ng;
    Cli *c = ud;
    if (id == c->up_id) { c->up_closed = 1; c->up_close_code = code; }
    return 0;
}
static ssize_t cli_body(nghttp2_session *ng, int32_t id, uint8_t *b, size_t l, uint32_t *fl,
                        nghttp2_data_source *src, void *ud) {
    (void)ng; (void)id; (void)l; (void)fl; (void)src;
    Cli *c = ud;
    if (c->drip <= 0) return NGHTTP2_ERR_DEFERRED;
    c->drip--;
    b[0] = 'u';
    c->uploaded++;
    return 1;
}

static int cli_connect(Cli *c, int port) {
    memset(c, 0, sizeof *c);
    c->fd = socket(AF_INET, SOCK_STREAM, 0);
    if (c->fd == RAW_BAD) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)port);
    a.sin_addr.s_addr = htonl(0x7f000001u);
    if (connect(c->fd, (struct sockaddr *)&a, sizeof a) != 0) { raw_close(c->fd); return -1; }
    nghttp2_session_callbacks *cbs = NULL;
    nghttp2_session_callbacks_new(&cbs);
    nghttp2_session_callbacks_set_send_callback(cbs, cli_send_cb);
    nghttp2_session_callbacks_set_on_frame_recv_callback(cbs, cli_frame_cb);
    nghttp2_session_callbacks_set_on_stream_close_callback(cbs, cli_close_cb);
    nghttp2_session_client_new(&c->ng, cbs, c);
    nghttp2_session_callbacks_del(cbs);
    nghttp2_submit_settings(c->ng, NGHTTP2_FLAG_NONE, NULL, 0);
    c->up_id = -1;
    c->t0 = kl_monotonic_ms();
    return 0;
}
static void cli_pump(Cli *c, int ms) {
    if (c->eof) return;
    (void)nghttp2_session_send(c->ng);
    if (raw_poll(c->fd, ms) <= 0) return;
    char buf[16384];
    int n = (int)recv(c->fd, buf, (int)sizeof buf, 0);
    if (n <= 0) { c->eof = 1; c->eof_ms = rel(c); return; }
    (void)nghttp2_session_mem_recv(c->ng, (const uint8_t *)buf, (size_t)n);
}
static void cli_raw(Cli *c, const void *d, size_t n) {
    (void)nghttp2_session_send(c->ng);                 /* what nghttp2 queued goes first */
    (void)send(c->fd, (const char *)d, (int)n, 0);
}
static int32_t cli_request(Cli *c, const char *method, const char *path, int with_body) {
    nghttp2_nv nva[] = {
        { (uint8_t *)":method", (uint8_t *)method, 7, strlen(method), NGHTTP2_NV_FLAG_NONE },
        { (uint8_t *)":path", (uint8_t *)path, 5, strlen(path), NGHTTP2_NV_FLAG_NONE },
        { (uint8_t *)":scheme", (uint8_t *)"http", 7, 4, NGHTTP2_NV_FLAG_NONE },
        { (uint8_t *)":authority", (uint8_t *)"x", 10, 1, NGHTTP2_NV_FLAG_NONE },
    };
    nghttp2_data_provider prd = { .source.ptr = NULL, .read_callback = cli_body };
    return nghttp2_submit_request(c->ng, NULL, nva, 4, with_body ? &prd : NULL, NULL);
}

/* A 9-byte frame header. */
static void frame_hd(uint8_t *p, size_t len, uint8_t type, uint8_t flags, uint32_t sid) {
    p[0] = (uint8_t)(len >> 16); p[1] = (uint8_t)(len >> 8); p[2] = (uint8_t)len;
    p[3] = type; p[4] = flags;
    p[5] = (uint8_t)(sid >> 24) & 0x7f; p[6] = (uint8_t)(sid >> 16); p[7] = (uint8_t)(sid >> 8);
    p[8] = (uint8_t)sid;
}

/* The header block trickled on stream sid: :method POST, :scheme http, :path /, then a literal
 * never-indexed x-pad field of 4000 bytes (HPACK, RFC 7541; static-table references only, so the
 * server's dynamic table is not touched). HEADERS carries the first 4 bytes; a CONTINUATION
 * (END_HEADERS) announces the rest, whose payload goes out one byte at a time. */
static uint8_t g_block[4100];
static size_t g_block_len;
static void block_build(void) {
    size_t n = 0;
    g_block[n++] = 0x83; g_block[n++] = 0x86; g_block[n++] = 0x84;   /* POST, http, / */
    g_block[n++] = 0x10;                                             /* literal, never indexed */
    g_block[n++] = 5; memcpy(g_block + n, "x-pad", 5); n += 5;
    g_block[n++] = 0x7f; g_block[n++] = 0xA1; g_block[n++] = 0x1E;   /* length 4000 */
    memset(g_block + n, 'a', 4000); n += 4000;
    g_block_len = n;
}

enum { HB_IDLE, HB_PING, HB_ACTIVE, SSE, UP_ENDS, UP_HELD };
static const char *const names[] = { "hb-idle", "hb-ping", "hb-active", "sse", "up-ends", "up-held" };

static int run_case(int k, int port) {
    Cli c;
    if (cli_connect(&c, port) < 0) { printf("FAIL %s: connect\n", names[k]); return 1; }
    for (int i = 0; i < 10; i++) cli_pump(&c, 10);      /* preface and SETTINGS both ways */
    if (k == HB_ACTIVE || k == SSE) {
        (void)cli_request(&c, "GET", "/events", 0);
        for (int i = 0; i < 20; i++) cli_pump(&c, 10);
    }
    if (k == UP_ENDS || k == UP_HELD) {
        c.up_id = cli_request(&c, "POST", k == UP_ENDS ? "/early" : "/held", 1);
        c.drip = 1;
        (void)nghttp2_session_resume_data(c.ng, c.up_id);
    }
    int hb = (k == HB_IDLE || k == HB_PING || k == HB_ACTIVE);
    size_t hb_off = 4, hb_sent_at_close = 0;
    uint64_t start = rel(&c), last_drip = start;
    if (hb) {
        uint32_t sid = (k == HB_ACTIVE) ? 3 : 1;
        uint8_t f[9 + 4];
        frame_hd(f, 4, 0x1 /* HEADERS */, 0, sid);
        memcpy(f + 9, g_block, 4);
        cli_raw(&c, f, sizeof f);
        if (k == HB_PING) {                              /* a PING where only CONTINUATION may be */
            for (int i = 0; i < 20 && !c.eof; i++) cli_pump(&c, 10);
            uint8_t p[17];
            frame_hd(p, 8, 0x6 /* PING */, 0, 0);
            memset(p + 9, 0, 8);
            cli_raw(&c, p, sizeof p);
        }
        frame_hd(f, g_block_len - 4, 0x9 /* CONTINUATION */, 0x4 /* END_HEADERS */, sid);
        cli_raw(&c, f, 9);
    }
    while (!c.eof && rel(&c) - start < CAP_MS) {
        uint64_t t = rel(&c);
        if (hb && t - last_drip >= 50 && hb_off < g_block_len - 1) {
            cli_raw(&c, g_block + hb_off, 1);
            hb_off++;
            last_drip = t;
        }
        if ((k == UP_ENDS || k == UP_HELD) && !c.up_closed && t - last_drip >= 50) {
            c.drip++;
            (void)nghttp2_session_resume_data(c.ng, c.up_id);
            last_drip = t;
        }
        cli_pump(&c, 10);
    }
    hb_sent_at_close = hb_off - 4;
    uint64_t held = c.eof ? c.eof_ms - start : rel(&c) - start;
    int ok = 1;
    if (hb && (!c.eof || held > (uint64_t)T_MS + 1500)) ok = 0;   /* header_timeout_ms + a sweep */
    if (k == UP_ENDS && (!c.up_ended_by_server || !c.up_closed)) ok = 0;
    printf("%s %-9s: held %llu ms%s, goaway %d, header-block bytes trickled %zu, uploaded %zu "
           "(upload stream closed %d, code %u)\n", ok ? "ok  " : "FAIL", names[k],
           (unsigned long long)held, c.eof ? "" : " (still open)", c.goaway, hb ? hb_sent_at_close : 0,
           c.uploaded, c.up_closed, c.up_close_code);
    nghttp2_session_del(c.ng);
    raw_close(c.fd);
    return ok ? 0 : 1;
}

int main(void) {
#if defined(_WIN32)
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    block_build();
    KlHttp2ServerConfig h2cfg = { .factory = kl_http2_nghttp2_server_session };
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .h2 = &h2cfg,
                               .read_timeout_ms = T_MS, .body_timeout_ms = T_MS,
                               .header_timeout_ms = T_MS, .max_connections = 8 };
    if (kl_http_server_init(&g_srv, &cfg) < 0) return 2;
    kl_http_server_use(&g_srv, "*", "/*", early_mw, NULL);
    kl_http_server_route(&g_srv, "GET", "/events", handle_events, NULL, NULL);
    kl_http_server_route(&g_srv, "POST", "/", handle_up, NULL, NULL);
    pthread_t tid;
    if (pthread_create(&tid, NULL, srv_thread, NULL) != 0) return 2;
    for (int i = 0; i < 200 && g_srv.bound_port == 0; i++) nap(5);
    if (g_srv.bound_port <= 0) return 2;

    const char *only = getenv("E2E_H2_HOLES_CASE");
    int failures = 0;
    for (int k = HB_IDLE; k <= UP_HELD; k++) {
        if (only && strcmp(only, names[k]) != 0) continue;
        failures += run_case(k, g_srv.bound_port);
    }
    kl_http_server_stop(&g_srv);
    pthread_join(tid, NULL);
    kl_http_server_free(&g_srv);
    if (failures) { fprintf(stderr, "FAIL: %d case(s)\n", failures); return 1; }
    printf("nghttp2 timeout holes: header blocks bounded by header_timeout_ms, uploads by their "
           "answer OK\n");
    return 0;
}
