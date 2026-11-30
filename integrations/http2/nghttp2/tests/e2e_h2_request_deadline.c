/*
 * e2e_h2_request_deadline.c: an HTTP/2 request that never ends is timed out on its own stream, and
 * a connection left with nothing but such streams (or nothing but control frames) is closed.
 *
 * A raw nghttp2 client over a plain socket opens requests whose END_STREAM never comes, against a
 * KEEL server with read_timeout_ms = body_timeout_ms = header_timeout_ms = 400:
 *   silent:    HEADERS without END_STREAM, then nothing;
 *   ping:      the same, with a PING every 50 ms (control frames are not request progress);
 *   drip:      one DATA byte every 100 ms, never END_STREAM (body_timeout_ms is absolute);
 *   healthy:   an unfinished request beside one that completes within its own deadline but after
 *              the first one's: the first is answered 408, the second 200;
 *   staggered: two unfinished requests opened 300 ms apart (PINGs keep the loop busy): each is
 *              answered 408 at its own deadline.
 * In every case the stream must get its 408 near body_timeout_ms and the connection must then be
 * closed with a GOAWAY once it has been idle for read_timeout_ms, PINGs or not. A further case
 * checks that PINGs alone (no stream ever opened) do not keep a connection open either, and one
 * (release) that four unfinished 200000-byte uploads give back what they buffered with their 408s,
 * the connection still open. Three more on a buffered download, whose stream is gone from KEEL
 * once it is submitted: slow-read reads a 16 MiB response slowly but steadily through a 16 KiB
 * receive buffer, from a second server whose read_timeout_ms is SLOW_T_MS (it must arrive whole:
 * owed output the transport moves is not idle; the transport may take nothing for a while even
 * then, Linux reporting a socket writable only once a third of its buffer is free, so the bound
 * has to be long next to that); no-read
 * stops reading after the response begins (the connection must be ended, not held: owed output
 * that does not move is; no-read-ping does the same while sending PINGs, whose acknowledgements a
 * completion loop's own queue takes); wu-drip reads a 40000-byte response, then sends a 1-byte WINDOW_UPDATE
 * every 3/4 T_MS (the connection must still be ended in bounded time). Exits non-zero on any
 * failure, printing one line per case.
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
#include <stdatomic.h>

/* The server's allocator counts what it holds: a timed-out request's buffers must go with its 408,
 * not with the connection. */
static atomic_long g_live;
static void *c_malloc(void *ctx, size_t n) { (void)ctx; atomic_fetch_add(&g_live, (long)n); return malloc(n); }
static void *c_realloc(void *ctx, void *p, size_t o, size_t n) {
    (void)ctx; atomic_fetch_add(&g_live, (long)n - (long)o); return realloc(p, n);
}
static void c_free(void *ctx, void *p, size_t n) { (void)ctx; if (p) atomic_fetch_sub(&g_live, (long)n); free(p); }

#define T_MS 400                            /* every server timeout */

/* Sleep ms in full: a signal can cut nanosleep short (on io_uring, freeing a server interrupts the
 * thread that created its ring), and a client that resumes early tests nothing. */
static void nap(int ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L }, rem;
    while (nanosleep(&ts, &rem) != 0 && (rem.tv_sec > 0 || rem.tv_nsec > 0)) ts = rem;
}

static void handle_up(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    kl_http_response_json(res, 200, "{}", 2);
}

#define BIG_LEN ((size_t)16 << 20)
static char *g_big;
static void handle_big(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req;
    kl_http_response_status(res, 200);
    kl_http_response_body_borrow(res, g_big, ud ? *(const size_t *)ud : BIG_LEN);
}
/* Mid-sized bodies for no-read-ping: more than the kernel's buffers take, less than they and a
 * completion loop's output queue (1 MiB) take together, so the queue is not full and still admits
 * what the session writes (macOS loopback, then Linux, whose buffers grow larger). */
static const size_t g_mid_len[2] = { (size_t)1400 * 1024, (size_t)3500 * 1024 };

#define SMALL_LEN 40000
static char g_small[SMALL_LEN];
static void handle_small(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    kl_http_response_status(res, 200);
    kl_http_response_body_borrow(res, g_small, SMALL_LEN);
}

static KlHttpServer g_srv, g_slow_srv;
static void *srv_thread(void *a) { kl_http_server_run(a); return NULL; }
#define SLOW_T_MS 2000                       /* the slow-read server's read timeout */

/* ── A raw nghttp2 client ────────────────────────────────────────────────────────────────────── */

#if defined(_WIN32)
typedef SOCKET RawSock;
#define RAW_BAD INVALID_SOCKET
static void raw_close(RawSock fd) { closesocket(fd); }
static int raw_poll(RawSock fd, int ms) {
    WSAPOLLFD p = { fd, POLLRDNORM, 0 };
    return WSAPoll(&p, 1, ms);
}
#else
typedef int RawSock;
#define RAW_BAD (-1)
static void raw_close(RawSock fd) { close(fd); }
static int raw_poll(RawSock fd, int ms) {
    struct pollfd p = { fd, POLLIN, 0 };
    return poll(&p, 1, ms);
}
#endif

#define MAX_SID 8
typedef struct {
    int32_t id;
    int status;                 /* :status received, 0 = none */
    uint64_t status_ms;         /* when, relative to the client's start */
    int closed;                 /* the stream closed (any way) */
    int deferred_eof;           /* the body provider ends the body on its next call */
    size_t drip;                /* bytes the body provider still hands out, one per call */
    size_t bulk;                /* bytes it hands out as fast as flow control allows */
} RawStream;

typedef struct {
    RawSock fd;
    nghttp2_session *ng;
    int goaway, eof;
    uint64_t t0, goaway_ms, eof_ms;
    size_t body;                /* response body bytes received (all streams) */
    RawStream st[MAX_SID];
    int nst;
} RawClient;

static uint64_t rel(const RawClient *c) { return kl_monotonic_ms() - c->t0; }

static RawStream *raw_stream(RawClient *c, int32_t id) {
    for (int i = 0; i < c->nst; i++) if (c->st[i].id == id) return &c->st[i];
    return NULL;
}

static ssize_t raw_send_cb(nghttp2_session *ng, const uint8_t *d, size_t n, int fl, void *ud) {
    (void)ng; (void)fl;
    RawClient *c = ud;
    int w = (int)send(c->fd, (const char *)d, (int)n, 0);
    return w > 0 ? (ssize_t)w : NGHTTP2_ERR_CALLBACK_FAILURE;
}
static int raw_frame_recv_cb(nghttp2_session *ng, const nghttp2_frame *f, void *ud) {
    (void)ng;
    RawClient *c = ud;
    if (f->hd.type == NGHTTP2_GOAWAY && !c->goaway) { c->goaway = 1; c->goaway_ms = rel(c); }
    return 0;
}
static int raw_header_cb(nghttp2_session *ng, const nghttp2_frame *f, const uint8_t *name,
                         size_t namelen, const uint8_t *value, size_t valuelen, uint8_t flags,
                         void *ud) {
    (void)ng; (void)flags;
    RawClient *c = ud;
    RawStream *s = raw_stream(c, f->hd.stream_id);
    if (s && !s->status && namelen == 7 && memcmp(name, ":status", 7) == 0 && valuelen < 8) {
        char v[8];
        memcpy(v, value, valuelen);
        v[valuelen] = '\0';
        s->status = atoi(v);
        s->status_ms = rel(c);
    }
    return 0;
}
static int raw_data_cb(nghttp2_session *ng, uint8_t fl, int32_t id, const uint8_t *d, size_t n,
                       void *ud) {
    (void)ng; (void)fl; (void)id; (void)d;
    ((RawClient *)ud)->body += n;
    return 0;
}
static int raw_close_cb(nghttp2_session *ng, int32_t id, uint32_t code, void *ud) {
    (void)ng; (void)code;
    RawStream *s = raw_stream(ud, id);
    if (s) s->closed = 1;
    return 0;
}

static int raw_connect_rcvbuf(RawClient *c, int port, int rcvbuf) {
    memset(c, 0, sizeof *c);
    c->fd = socket(AF_INET, SOCK_STREAM, 0);
    if (c->fd == RAW_BAD) return -1;
    if (rcvbuf > 0)
        (void)setsockopt(c->fd, SOL_SOCKET, SO_RCVBUF, (const char *)&rcvbuf, sizeof rcvbuf);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)port);
    a.sin_addr.s_addr = htonl(0x7f000001u);
    if (connect(c->fd, (struct sockaddr *)&a, sizeof a) != 0) { raw_close(c->fd); return -1; }
    nghttp2_session_callbacks *cbs = NULL;
    nghttp2_session_callbacks_new(&cbs);
    nghttp2_session_callbacks_set_send_callback(cbs, raw_send_cb);
    nghttp2_session_callbacks_set_on_frame_recv_callback(cbs, raw_frame_recv_cb);
    nghttp2_session_callbacks_set_on_header_callback(cbs, raw_header_cb);
    nghttp2_session_callbacks_set_on_stream_close_callback(cbs, raw_close_cb);
    nghttp2_session_callbacks_set_on_data_chunk_recv_callback(cbs, raw_data_cb);
    nghttp2_session_client_new(&c->ng, cbs, c);
    nghttp2_session_callbacks_del(cbs);
    nghttp2_submit_settings(c->ng, NGHTTP2_FLAG_NONE, NULL, 0);
    c->t0 = kl_monotonic_ms();
    return 0;
}

static int raw_connect(RawClient *c, int port) { return raw_connect_rcvbuf(c, port, 0); }

static void raw_pump(RawClient *c, int ms) {
    if (c->eof) return;
    (void)nghttp2_session_send(c->ng);
    if (raw_poll(c->fd, ms) <= 0) return;
    char buf[16384];
    int n = (int)recv(c->fd, buf, (int)sizeof buf, 0);
    if (n <= 0) { c->eof = 1; c->eof_ms = rel(c); return; }
    (void)nghttp2_session_mem_recv(c->ng, (const uint8_t *)buf, (size_t)n);
}

/* The request body: deferred until the test hands out a byte (drip) or the end (deferred_eof). */
static ssize_t raw_body(nghttp2_session *ng, int32_t id, uint8_t *b, size_t l, uint32_t *fl,
                        nghttp2_data_source *src, void *ud) {
    (void)ng; (void)l; (void)src;
    RawStream *s = raw_stream(ud, id);
    if (!s) return NGHTTP2_ERR_DEFERRED;
    if (s->deferred_eof) { *fl |= NGHTTP2_DATA_FLAG_EOF; return 0; }
    if (s->drip > 0) { s->drip--; b[0] = 'x'; return 1; }
    if (s->bulk > 0) {
        size_t n = s->bulk < l ? s->bulk : l;
        memset(b, 'x', n);
        s->bulk -= n;
        return (ssize_t)n;
    }
    return NGHTTP2_ERR_DEFERRED;
}

/* A POST /up whose body is held back (END_STREAM only when the test says so). */
static RawStream *raw_open(RawClient *c) {
    nghttp2_nv nva[] = {
        { (uint8_t *)":method", (uint8_t *)"POST", 7, 4, NGHTTP2_NV_FLAG_NONE },
        { (uint8_t *)":path", (uint8_t *)"/up", 5, 3, NGHTTP2_NV_FLAG_NONE },
        { (uint8_t *)":scheme", (uint8_t *)"http", 7, 4, NGHTTP2_NV_FLAG_NONE },
        { (uint8_t *)":authority", (uint8_t *)"x", 10, 1, NGHTTP2_NV_FLAG_NONE },
    };
    nghttp2_data_provider prd = { .source.ptr = NULL, .read_callback = raw_body };
    if (c->nst >= MAX_SID) return NULL;
    int32_t id = nghttp2_submit_request(c->ng, NULL, nva, 4, &prd, NULL);
    if (id < 0) return NULL;
    RawStream *s = &c->st[c->nst++];
    memset(s, 0, sizeof *s);
    s->id = id;
    return s;
}

static void raw_ping(RawClient *c) { (void)nghttp2_submit_ping(c->ng, NGHTTP2_FLAG_NONE, NULL); }

static void raw_free(RawClient *c) {
    if (c->ng) nghttp2_session_del(c->ng);
    raw_close(c->fd);
}

/* ── Cases ───────────────────────────────────────────────────────────────────────────────────── */

enum { SILENT, PING, DRIP, HEALTHY, STAGGERED, PING_ONLY };
static const char *const case_name[] = { "silent", "ping", "drip", "healthy", "staggered",
                                         "ping-only" };

/* The stream's 408 came within [T_MS, T_MS + slack] of when it was opened. */
static int timed_out_at(const RawStream *s, uint64_t opened, const char *what, const char *cname) {
    if (s->status != 408) {
        printf("  %s: %s stream got status %d (want 408)\n", cname, what, s->status);
        return 0;
    }
    uint64_t age = s->status_ms - opened;
    if (age < (uint64_t)T_MS || age > (uint64_t)T_MS + 1500) {
        printf("  %s: %s stream answered 408 %llu ms after it opened (want %d..%d)\n", cname, what,
               (unsigned long long)age, T_MS, T_MS + 1500);
        return 0;
    }
    return 1;
}

static int run_case(int kind, int port) {
    RawClient c;
    if (raw_connect(&c, port) < 0) { printf("FAIL %s: connect\n", case_name[kind]); return 1; }
    RawStream *a = NULL, *b = NULL;
    uint64_t a_open = 0, b_open = 0;
    if (kind != PING_ONLY) { a = raw_open(&c); a_open = rel(&c); }
    int pinging = (kind == PING || kind == STAGGERED || kind == PING_ONLY);
    uint64_t last_ping = 0, last_drip = 0;
    /* Run until the server closes the connection, or 6 s. */
    while (!c.eof && rel(&c) < 6000) {
        uint64_t t = rel(&c);
        if (pinging && t - last_ping >= 50) { raw_ping(&c); last_ping = t; }
        if (kind == DRIP && a && !a->status && t - last_drip >= 100) {
            a->drip++;
            (void)nghttp2_session_resume_data(c.ng, a->id);
            last_drip = t;
        }
        if ((kind == HEALTHY || kind == STAGGERED) && !b && t >= 300) { b = raw_open(&c); b_open = t; }
        if (kind == HEALTHY && b && !b->deferred_eof && t >= 600) {
            b->deferred_eof = 1;                     /* 300 ms into its own 400 ms: in time */
            (void)nghttp2_session_resume_data(c.ng, b->id);
        }
        raw_pump(&c, 10);
    }
    int ok = 1;
    const char *cn = case_name[kind];
    if (a && !timed_out_at(a, a_open, "the unfinished", cn)) ok = 0;
    if (kind == HEALTHY && b && b->status != 200) {
        printf("  %s: the healthy stream got status %d (want 200)\n", cn, b->status);
        ok = 0;
    }
    if (kind == STAGGERED && b) {
        if (!timed_out_at(b, b_open, "the later", cn)) ok = 0;
        else if (b->status_ms < a->status_ms + 150) {
            printf("  %s: the later stream was answered %llu ms after the first (want >= 150)\n",
                   cn, (unsigned long long)(b->status_ms - a->status_ms));
            ok = 0;
        }
    }
    if (!c.eof) {
        printf("  %s: the connection was still open after %llu ms\n", cn,
               (unsigned long long)rel(&c));
        ok = 0;
    } else if (!c.goaway) {
        printf("  %s: the connection was closed without a GOAWAY\n", cn);
        ok = 0;
    }
    printf("%s %s: first stream %d at %llu ms, second %d at %llu ms, goaway %d at %llu ms, "
           "closed %d at %llu ms\n", ok ? "ok  " : "FAIL", cn, a ? a->status : 0,
           (a && a->status) ? (unsigned long long)(a->status_ms - a_open) : 0ULL,
           b ? b->status : 0, (b && b->status) ? (unsigned long long)(b->status_ms - b_open) : 0ULL, c.goaway,
           (unsigned long long)c.goaway_ms, c.eof, (unsigned long long)c.eof_ms);
    raw_free(&c);
    return ok ? 0 : 1;
}

/* release: four requests each upload 200000 bytes (held by their buffer readers) and never end.
 * When their 408s are in, the server holds what it held before they began, give or take 64 KiB,
 * while the connection is still open. */
static int run_release(int port) {
    RawClient c;
    if (raw_connect(&c, port) < 0) { printf("FAIL release: connect\n"); return 1; }
    for (int i = 0; i < 20; i++) raw_pump(&c, 10);
    long base = atomic_load(&g_live);
    RawStream *s[4];
    for (int i = 0; i < 4; i++) {
        s[i] = raw_open(&c);
        if (!s[i]) { printf("FAIL release: open\n"); raw_free(&c); return 1; }
        s[i]->bulk = 200000;
    }
    long peak = 0;
    int answered = 0;
    while (!c.eof && rel(&c) < 5000 && answered < 4) {
        for (int i = 0; i < 4; i++) (void)nghttp2_session_resume_data(c.ng, s[i]->id);
        raw_pump(&c, 10);
        long now = atomic_load(&g_live);
        if (now > peak) peak = now;
        answered = 0;
        for (int i = 0; i < 4; i++) answered += s[i]->status == 408;
    }
    for (int i = 0; i < 10; i++) raw_pump(&c, 10);
    long after = atomic_load(&g_live);
    int ok = answered == 4 && !c.eof && peak - base > 4 * 150000 && after - base < 64 * 1024;
    printf("%s release: 4 unfinished uploads held %ld bytes at the peak, %ld after their 408s "
           "(connection still open %d)\n", ok ? "ok  " : "FAIL", peak - base, after - base, !c.eof);
    raw_free(&c);
    return ok ? 0 : 1;
}

/* GET path on a fresh stream of c. */
static RawStream *raw_get(RawClient *c, const char *path) {
    nghttp2_nv nva[] = {
        { (uint8_t *)":method", (uint8_t *)"GET", 7, 3, NGHTTP2_NV_FLAG_NONE },
        { (uint8_t *)":path", (uint8_t *)path, 5, strlen(path), NGHTTP2_NV_FLAG_NONE },
        { (uint8_t *)":scheme", (uint8_t *)"http", 7, 4, NGHTTP2_NV_FLAG_NONE },
        { (uint8_t *)":authority", (uint8_t *)"x", 10, 1, NGHTTP2_NV_FLAG_NONE },
    };
    if (c->nst >= MAX_SID) return NULL;
    int32_t id = nghttp2_submit_request(c->ng, NULL, nva, 4, NULL, NULL);
    if (id < 0) return NULL;
    RawStream *s = &c->st[c->nst++];
    memset(s, 0, sizeof *s);
    s->id = id;
    return s;
}

/* Windows the client never has to update: the server is held back only by the transport. */
static void raw_big_windows(RawClient *c) {
    nghttp2_settings_entry win = { NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, 0x7fffffff };
    (void)nghttp2_submit_settings(c->ng, NGHTTP2_FLAG_NONE, &win, 1);
    (void)nghttp2_submit_window_update(c->ng, NGHTTP2_FLAG_NONE, 0, 0x7fffffff - 65535);
}

/* slow-read: GET /big through a 16 KiB receive buffer, one read at most every 10 ms for the first
 * 2 s (far slower than the transport could go, its buffers full all along), then at full speed. */
static int run_slow_read(int port) {
    RawClient c;
    if (raw_connect_rcvbuf(&c, port, 16384) < 0) { printf("FAIL slow-read: connect\n"); return 1; }
    raw_big_windows(&c);
    RawStream *s = raw_get(&c, "/big");
    if (!s) { printf("FAIL slow-read: request\n"); raw_free(&c); return 1; }
    while (!c.eof && !s->closed && rel(&c) < 2000) {
        raw_pump(&c, 0);
        nap(10);
    }
    size_t slow = c.body;
    while (!c.eof && !s->closed && rel(&c) < 30000) raw_pump(&c, 10);
    int ok = s->status == 200 && s->closed && c.body == BIG_LEN;
    printf("%s slow-read: status %d, %zu of %zu bytes (%zu in the slow 2 s), stream closed %d, "
           "goaway %d, eof %d at %llu ms\n", ok ? "ok  " : "FAIL", s->status, c.body, BIG_LEN, slow,
           s->closed, c.goaway, c.eof, (unsigned long long)rel(&c));
    raw_free(&c);
    return ok ? 0 : 1;
}

/* no-read: GET /big, read its first bytes, then nothing for 10 * T_MS; then read at full speed. The
 * server must have ended the connection meanwhile: the client finds the end of the transport
 * before the end of the body. With `pinging`, the client also sends a PING every T_MS / 2 while it
 * does not read: their acknowledgements are output too, and on a completion loop KEEL's own queue
 * takes them; that must not count as the client reading. */
static int run_no_read_ex(int port, int pinging, const char *path, size_t len) {
    const char *name = pinging ? "no-read-ping" : "no-read";
    RawClient c;
    if (raw_connect_rcvbuf(&c, port, 16384) < 0) { printf("FAIL %s: connect\n", name); return 1; }
    raw_big_windows(&c);
    RawStream *s = raw_get(&c, path);
    if (!s) { printf("FAIL %s: request\n", name); raw_free(&c); return 1; }
    while (!c.eof && !s->status && rel(&c) < 2000) raw_pump(&c, 10);
    /* Reads nothing for 10 * T_MS: the transport fills. Linux can keep taking bytes for a while
     * after the client stops (its send buffer grows on a connection that follows earlier traffic),
     * and output that moves is not idle, so the stall is long next to read_timeout_ms. */
    for (int i = 0; i < 20; i++) {
        nap(T_MS / 2);
        if (pinging) {
            raw_ping(&c);
            (void)nghttp2_session_send(c.ng);        /* sent, the socket not read */
        }
    }
    uint64_t resumed = rel(&c);
    while (!c.eof && !s->closed && rel(&c) < resumed + 5000) raw_pump(&c, 10);
    int ok = s->status == 200 && c.eof && !s->closed && c.body < len;
    printf("%s %s %s: status %d, %zu of %zu bytes, stream closed %d, transport ended %d "
           "(%llu ms after the client resumed)\n", ok ? "ok  " : "FAIL", name, path, s->status,
           c.body, len, s->closed, c.eof,
           (unsigned long long)(c.eof ? c.eof_ms - resumed : rel(&c) - resumed));
    raw_free(&c);
    return ok ? 0 : 1;
}

static int run_no_read(int port) { return run_no_read_ex(port, 0, "/big", BIG_LEN); }
static int run_no_read_ping(int port) {
    return run_no_read_ex(port, 1, "/mid1", g_mid_len[0]) +
           run_no_read_ex(port, 1, "/mid2", g_mid_len[1]);
}

/* wu-drip: GET /small and read it whole, then a 1-byte connection WINDOW_UPDATE every 3/4 T_MS.
 * Credit given back a byte at a time is no response being consumed: the connection must be ended
 * within a few idle timeouts. */
static int run_wu_drip(int port) {
    RawClient c;
    if (raw_connect(&c, port) < 0) { printf("FAIL wu-drip: connect\n"); return 1; }
    RawStream *s = raw_get(&c, "/small");
    if (!s) { printf("FAIL wu-drip: request\n"); raw_free(&c); return 1; }
    while (!c.eof && !s->closed && rel(&c) < 2000) raw_pump(&c, 10);
    uint64_t done = rel(&c), last = done;
    while (!c.eof && rel(&c) < done + 10000) {
        if (rel(&c) - last >= (uint64_t)(3 * T_MS / 4)) {
            (void)nghttp2_submit_window_update(c.ng, NGHTTP2_FLAG_NONE, 0, 1);
            last = rel(&c);
        }
        raw_pump(&c, 10);
    }
    uint64_t held = c.eof ? c.eof_ms - done : rel(&c) - done;
    int ok = s->status == 200 && c.body == SMALL_LEN && c.eof && held < (uint64_t)(8 * T_MS);
    printf("%s wu-drip: status %d, %zu bytes, then held %llu ms by 1-byte updates (want < %d), "
           "goaway %d\n", ok ? "ok  " : "FAIL", s->status, c.body, (unsigned long long)held,
           8 * T_MS, c.goaway);
    raw_free(&c);
    return ok ? 0 : 1;
}

int main(void) {
#if defined(_WIN32)
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    KlHttp2ServerConfig h2cfg = { .factory = kl_http2_nghttp2_server_session };
    KlAllocator alloc = { .malloc = c_malloc, .realloc = c_realloc, .free = c_free, .ctx = NULL };
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .h2 = &h2cfg, .alloc = &alloc,
                               .read_timeout_ms = T_MS, .body_timeout_ms = T_MS,
                               .header_timeout_ms = T_MS, .max_connections = 8 };
    if (kl_http_server_init(&g_srv, &cfg) < 0) { fprintf(stderr, "FAIL: server init\n"); return 2; }
    kl_http_server_route(&g_srv, "POST", "/up", handle_up, NULL, kl_http_body_reader_buffer);
    kl_http_server_route(&g_srv, "GET", "/big", handle_big, NULL, NULL);
    kl_http_server_route(&g_srv, "GET", "/small", handle_small, NULL, NULL);
    kl_http_server_route(&g_srv, "GET", "/mid1", handle_big, (void *)&g_mid_len[0], NULL);
    kl_http_server_route(&g_srv, "GET", "/mid2", handle_big, (void *)&g_mid_len[1], NULL);
    memset(g_small, 's', sizeof g_small);
    g_big = malloc(BIG_LEN);
    if (!g_big) return 2;
    memset(g_big, 'b', BIG_LEN);
    pthread_t tid;
    if (pthread_create(&tid, NULL, srv_thread, &g_srv) != 0) return 2;
    for (int i = 0; i < 200 && g_srv.bound_port == 0; i++) nap(5);
    if (g_srv.bound_port <= 0) { fprintf(stderr, "FAIL: server never bound\n"); return 2; }

    const char *only = getenv("E2E_H2_DEADLINE_CASE");    /* run one case by name */
    int failures = 0;
    for (int k = SILENT; k <= PING_ONLY; k++) {
        if (only && strcmp(only, case_name[k]) != 0) continue;
        failures += run_case(k, g_srv.bound_port);
    }
    if (!only || strcmp(only, "release") == 0) failures += run_release(g_srv.bound_port);
    if (!only || strcmp(only, "slow-read") == 0) {
        KlHttpServerConfig scfg = cfg;
        scfg.read_timeout_ms = SLOW_T_MS;
        pthread_t stid;
        if (kl_http_server_init(&g_slow_srv, &scfg) < 0) { fprintf(stderr, "FAIL: init\n"); return 2; }
        kl_http_server_route(&g_slow_srv, "GET", "/big", handle_big, NULL, NULL);
        if (pthread_create(&stid, NULL, srv_thread, &g_slow_srv) != 0) return 2;
        for (int i = 0; i < 200 && kl_http_server_bound_port(&g_slow_srv) == 0; i++) nap(5);
        failures += run_slow_read(kl_http_server_bound_port(&g_slow_srv));
        kl_http_server_stop(&g_slow_srv);
        pthread_join(stid, NULL);
        kl_http_server_free(&g_slow_srv);
    }
    if (!only || strcmp(only, "no-read") == 0) failures += run_no_read(g_srv.bound_port);
    if (!only || strcmp(only, "no-read-ping") == 0) failures += run_no_read_ping(g_srv.bound_port);
    if (!only || strcmp(only, "wu-drip") == 0) failures += run_wu_drip(g_srv.bound_port);

    kl_http_server_stop(&g_srv);
    pthread_join(tid, NULL);
    kl_http_server_free(&g_srv);
    free(g_big);
    if (failures) { fprintf(stderr, "FAIL: %d case(s)\n", failures); return 1; }
    printf("nghttp2 request deadlines: every unfinished request timed out on its own stream OK\n");
    return 0;
}
