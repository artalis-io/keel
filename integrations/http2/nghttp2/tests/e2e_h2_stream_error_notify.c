/*
 * e2e_h2_stream_error_notify.c: a failure the response layer records on an HTTP/2 streamed
 * response (an invalid write, a compressed stream's codec failure) reaches the stream's sink, so the
 * stream is reset and its producer hears the close, whether or not the session asks for more data.
 * That includes the legacy compressed writer (kl_http_compress_stream_write / _end): its codec
 * failure fails the response's stream too.
 *
 * A real KEEL server (KlHttpServerConfig.h2 with the nghttp2 factory, h2c prior knowledge, a real
 * loopback socket) and a raw nghttp2 client. Every route's handler begins a stream, writes one
 * chunk and returns; the session takes the chunk and the stream is then idle (deferred: the session
 * waits for more body and will not ask for it). A timer, the producer, then:
 *
 *   /iov:       writes with a NULL base and a non-zero length (ERROR, an invalid write);
 *   /iovcnt:    writes with more iovecs than a write takes (ERROR, an invalid write);
 *   /codec:     writes through a compressed stream whose codec fails the feed (ERROR);
 *   /active:    writes a chunk (accepted: the session will pull it) and then an invalid write, in
 *               the same tick: the stream is not idle when it fails;
 *   /failcodec: fails the stream (kl_http_response_stream_fail), then writes through its compressed
 *               stream (ERROR: the stream already failed);
 *   /lwrite:    writes through the legacy compressed writer, whose codec fails the feed (-1);
 *   /lend:      ends through the legacy compressed finish, whose codec fails the feed (-1);
 *   /csnull:    a bounded compressed write with NULL data and a length (ERROR, refused as invalid);
 *   /unbw:      a codec without flush_bound, after legacy output: a bounded write (ERROR);
 *   /unbe:      the same, a bounded finish (ERROR, the codec released);
 *   /lwnull:    the writer from kl_http_response_begin_stream with NULL data and a length (-1,
 *               an invalid write, refused as the bounded writer refuses it);
 *   /lcsnull:   the legacy compressed writer with NULL data and a length (-1, refused as invalid
 *               as /csnull is, the codec never fed);
 *   /headlegacy: a HEAD request: a legacy compressed write and end in the handler (a HEAD stream
 *               is whole once its head is out), with a codec that fails if it is fed: on HEAD the
 *               codec is not fed, so the stream completes (END_STREAM, no
 *               RST) and its producer hears completed 1;
 *   /okay:      ends the stream: it arrives whole and its producer hears completed 1.
 *
 * Then a second connection carries one stream alone, /lone (failed as /iov is), a third one
 * /lonelegacy (failed as /lwrite is) and a fourth /loneunb (failed as /unbw is): with no sibling stream and no other event on the connection,
 * only the failure itself can get the stream's reset sent, so each case fails if the failure does
 * not schedule the flush that sends it.
 *
 * For each failing stream the client must see RST_STREAM INTERNAL_ERROR exactly once and never
 * END_STREAM, and the producer must hear the close notification exactly once with completed 0, never
 * from inside its own call, all while the connection stays open. The connection is closed only
 * after that check, so a stream that is not reset is reported as such rather than ended by the close.
 *
 * Exits non-zero on any failure. Runs on POSIX (the e2e target) and in the Windows CI jobs
 * (MinGW, the e2e-stream-error target, over Winsock select() and over IOCP).
 */
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#endif
#include <keel/keel.h>
#include <keel/compress.h>
#include <keel/http_compress.h>
#include "keel_http2_nghttp2.h"
#include <nghttp2/nghttp2.h>

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#ifdef _WIN32
typedef SOCKET CliSock;
#define CLI_BAD_SOCK INVALID_SOCKET
static int cli_would_block(void) { return WSAGetLastError() == WSAEWOULDBLOCK; }
static void cli_close(CliSock s) { closesocket(s); }
static int cli_nonblock(CliSock s) { u_long on = 1; return ioctlsocket(s, FIONBIO, &on); }
static int cli_poll_in(CliSock s, int ms) {
    WSAPOLLFD p = { s, POLLRDNORM, 0 };
    return WSAPoll(&p, 1, ms);
}
static void nap(int ms) { Sleep((DWORD)ms); }
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
typedef int CliSock;
#define CLI_BAD_SOCK (-1)
static int cli_would_block(void) { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }
static void cli_close(CliSock s) { close(s); }
static int cli_nonblock(CliSock s) {
    int fl = fcntl(s, F_GETFL, 0);
    return fl < 0 ? -1 : fcntl(s, F_SETFL, fl | O_NONBLOCK);
}
static int cli_poll_in(CliSock s, int ms) {
    struct pollfd p = { s, POLLIN, 0 };
    return poll(&p, 1, ms);
}
static void nap(int ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}
#endif

#define CHUNK 512

static int fail(const char *m) { fprintf(stderr, "FAIL: %s\n", m); return 1; }

/* ── a codec that copies its input, and fails the feed on demand ─────────────────────────────── */

typedef struct { KlCompress base; int fail_feed; int unbounded; } TestCodec;

static int tc_compress(KlCompress *self, const char *in, size_t n, char **out, size_t *out_len,
                       KlAllocator *alloc) {
    (void)self; (void)in; (void)n; (void)out; (void)out_len; (void)alloc;
    return -1;                                      /* single-shot is not used here */
}
static int tc_feed(KlCompress *self, const char *data, size_t len, int flush,
                   int (*emit)(void *ctx, const char *data, size_t len), void *emit_ctx) {
    (void)flush;
    TestCodec *t = (TestCodec *)self;
    if (t->fail_feed) return -1;
    return len ? emit(emit_ctx, data, len) : 0;
}
static const char *tc_encoding(KlCompress *self) { (void)self; return "x-test"; }
static void tc_destroy(KlCompress *self) { (void)self; }
static size_t tc_bound(KlCompress *self, size_t len, int final) {
    (void)self; (void)final;
    return len + 16;
}

enum { R_IOV, R_IOVCNT, R_CODEC, R_ACTIVE, R_FAILCODEC, R_LWRITE, R_LEND, R_CSNULL, R_UNBW, R_UNBE,
       R_LWNULL, R_LCSNULL, R_HEADLEG, R_OKAY, R_LONE, R_LONE_LEGACY, R_LONE_UNB, R_N };
static const char *const g_paths[R_N] = { "/iov", "/iovcnt", "/codec", "/active", "/failcodec",
                                          "/lwrite", "/lend", "/csnull", "/unbw", "/unbe",
                                          "/lwnull", "/lcsnull", "/headlegacy", "/okay", "/lone",
                                          "/lonelegacy", "/loneunb" };
static const char *method_of(int route) { return route == R_HEADLEG ? "HEAD" : "GET"; }

static TestCodec g_codecs[R_N];
static KlCompress *tc_factory(KlCompressCtx *ctx, KlAllocator *alloc) {
    (void)alloc;
    TestCodec *t = (TestCodec *)(void *)ctx;
    t->base.compress = tc_compress;
    t->base.feed = tc_feed;
    t->base.encoding = tc_encoding;
    t->base.reset = NULL;
    t->base.destroy = tc_destroy;
    t->base.flush_bound = t->unbounded ? NULL : tc_bound;
    return &t->base;
}

/* ── server side ──────────────────────────────────────────────────────────────────────────────── */

static KlHttpServer g_srv;
static KlEventCtx *ev(void) { return kl_http_server_event_ctx(&g_srv); }

typedef struct {
    int                  route;
    KlHttpResponse      *res;
    KlHttpCompressStream cs;
    KlCompressConfig     ccfg;
    KlHttpResponseWriteFn w;                    /* the writer from begin_stream */
    void                *wctx;
    int                  compressed;
    atomic_int           closed, completed, closed_during, write_rc, fail_rc, ticked;
} Producer;

static Producer g_p[R_N];
static char g_chunk[CHUNK];

static void producer_closed(void *ud, int completed) {
    Producer *p = ud;
    atomic_store(&p->completed, completed);
    atomic_fetch_add(&p->closed, 1);
    p->res = NULL;                              /* no longer ours */
    if (p->compressed) kl_http_compress_stream_release(&p->cs);   /* its codec and staging are */
}

static void producer_tick(void *ud) {
    Producer *p = ud;
    atomic_store(&p->ticked, 1);
    if (atomic_load(&p->closed) || !p->res) return;
    int closed0 = atomic_load(&p->closed);
    int rc = 99;
    switch (p->route) {
    case R_IOV:
    case R_LONE:
        rc = (int)kl_http_response_stream_try_write(p->res, NULL, 5);
        break;
    case R_IOVCNT: {
        KlIoVec iov[40];
        for (int i = 0; i < 40; i++) iov[i] = (KlIoVec){ .base = g_chunk, .len = 1 };
        rc = (int)kl_http_response_stream_try_writev(p->res, iov, 40);
        break;
    }
    case R_CODEC:
        g_codecs[R_CODEC].fail_feed = 1;
        rc = (int)kl_http_compress_stream_try_write(&p->cs, g_chunk, CHUNK);
        break;
    case R_ACTIVE:
        (void)kl_http_response_stream_try_write(p->res, g_chunk, CHUNK);
        rc = (int)kl_http_response_stream_try_write(p->res, NULL, 5);
        break;
    case R_FAILCODEC:
        atomic_store(&p->fail_rc, kl_http_response_stream_fail(p->res));
        g_codecs[R_FAILCODEC].fail_feed = 1;
        rc = (int)kl_http_compress_stream_try_write(&p->cs, g_chunk, CHUNK);
        break;
    case R_LWRITE:                              /* -1 from the legacy writers reads as ERROR */
    case R_LONE_LEGACY:
        g_codecs[p->route].fail_feed = 1;
        rc = kl_http_compress_stream_write(&p->cs, g_chunk, CHUNK) < 0 ? (int)KL_HTTP_STREAM_ERROR
                                                                         : 0;
        break;
    case R_LEND:
        g_codecs[R_LEND].fail_feed = 1;
        rc = kl_http_compress_stream_end(&p->cs) < 0 ? (int)KL_HTTP_STREAM_ERROR : 0;
        break;
    case R_CSNULL:
        rc = (int)kl_http_compress_stream_try_write(&p->cs, NULL, 5);
        break;
    case R_UNBW:
    case R_LONE_UNB:
        rc = (int)kl_http_compress_stream_try_write(&p->cs, g_chunk, CHUNK);
        break;
    case R_UNBE:
        rc = (int)kl_http_compress_stream_try_end(&p->cs);
        break;
    case R_LWNULL:                              /* -1 from the legacy writer reads as ERROR */
        rc = p->w(p->wctx, NULL, 5) < 0 ? (int)KL_HTTP_STREAM_ERROR : 0;
        break;
    case R_LCSNULL:                             /* -1 reads as ERROR; a feed would fail too */
        g_codecs[R_LCSNULL].fail_feed = 1;
        rc = kl_http_compress_stream_write(&p->cs, NULL, 5) < 0 ? (int)KL_HTTP_STREAM_ERROR : 0;
        break;
    case R_HEADLEG:                             /* 0: both succeed without feeding the codec */
        g_codecs[R_HEADLEG].fail_feed = 1;
        rc = kl_http_compress_stream_write(&p->cs, g_chunk, CHUNK) < 0 ? -1 : 0;
        if (kl_http_compress_stream_end(&p->cs) < 0) rc = -1;
        break;
    default:
        rc = kl_http_response_end_stream(p->res);
        break;
    }
    atomic_store(&p->write_rc, rc);
    atomic_store(&p->closed_during, atomic_load(&p->closed) - closed0);
}

static void handle(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req;
    Producer *p = ud;
    if (p->compressed) {
        p->ccfg.ctx = (KlCompressCtx *)(void *)&g_codecs[p->route];
        p->ccfg.factory = tc_factory;
        if (kl_http_compress_stream_begin(res, &p->ccfg, 200, &p->cs) < 0) return;
        p->res = res;
        kl_http_response_stream_on_close(res, producer_closed, p);
        if (g_codecs[p->route].unbounded || p->route == R_HEADLEG)   /* legacy output first */
            (void)kl_http_compress_stream_write(&p->cs, g_chunk, CHUNK);
        else
            (void)kl_http_compress_stream_try_write(&p->cs, g_chunk, CHUNK);
    } else {
        if (kl_http_response_begin_stream(res, 200, &p->w, &p->wctx) < 0) return;
        p->res = res;
        kl_http_response_stream_on_close(res, producer_closed, p);
        (void)kl_http_response_stream_try_write(res, g_chunk, CHUNK);
    }
    /* A HEAD stream is whole once its head is out, so its producer works in the handler. */
    if (p->route == R_HEADLEG) producer_tick(p);
    else (void)kl_timer_add(ev(), 100, producer_tick, p);
}

static void *srv_thread(void *a) { (void)a; kl_http_server_run(&g_srv); return NULL; }

/* ── client side ──────────────────────────────────────────────────────────────────────────────── */

typedef struct {
    int32_t id;
    size_t bytes;
    int end_stream, closed, rst;
    uint32_t code;
} CliStream;

typedef struct {
    CliSock fd;
    nghttp2_session *ng;
    CliStream s[R_N];
} Cli;

static Cli c;

static CliStream *cli_stream(int32_t id) {
    for (int i = 0; i < R_N; i++) if (c.s[i].id == id) return &c.s[i];
    return NULL;
}

static ssize_t cli_send(nghttp2_session *s, const uint8_t *d, size_t n, int fl, void *ud) {
    (void)s; (void)fl; (void)ud;
    int len = n > 65536 ? 65536 : (int)n;
    int w = (int)send(c.fd, (const char *)d, len, 0);
    if (w < 0) return cli_would_block() ? NGHTTP2_ERR_WOULDBLOCK : NGHTTP2_ERR_CALLBACK_FAILURE;
    return w;
}

static int cli_on_data(nghttp2_session *s, uint8_t fl, int32_t sid, const uint8_t *d, size_t n,
                       void *ud) {
    (void)s; (void)fl; (void)d; (void)ud;
    CliStream *cs = cli_stream(sid);
    if (cs) cs->bytes += n;
    return 0;
}

static int cli_on_frame_recv(nghttp2_session *s, const nghttp2_frame *f, void *ud) {
    (void)s; (void)ud;
    CliStream *cs = cli_stream(f->hd.stream_id);
    if (!cs) return 0;
    if ((f->hd.type == NGHTTP2_DATA || f->hd.type == NGHTTP2_HEADERS) &&
        (f->hd.flags & NGHTTP2_FLAG_END_STREAM))
        cs->end_stream = 1;
    if (f->hd.type == NGHTTP2_RST_STREAM) {
        cs->rst++;
        cs->code = f->rst_stream.error_code;
    }
    return 0;
}

static int cli_on_close(nghttp2_session *s, int32_t sid, uint32_t code, void *ud) {
    (void)s; (void)code; (void)ud;
    CliStream *cs = cli_stream(sid);
    if (cs) cs->closed = 1;
    return 0;
}

static int cli_pump(int ms) {
    for (int waited = 0; waited < ms; waited += 5) {
        if (nghttp2_session_send(c.ng) != 0) return -1;
        if (cli_poll_in(c.fd, 5) > 0) {
            char buf[16384];
            int n = (int)recv(c.fd, buf, (int)sizeof(buf), 0);
            if (n == 0) return -1;
            if (n < 0) { if (cli_would_block()) continue; return -1; }
            if (nghttp2_session_mem_recv(c.ng, (const uint8_t *)buf, (size_t)n) < 0) return -1;
        }
    }
    return nghttp2_session_send(c.ng) == 0 ? 0 : -1;
}

static int32_t cli_get(const char *method, const char *path) {
    const nghttp2_nv nva[] = {
        { (uint8_t *)":method", (uint8_t *)method, 7, strlen(method), NGHTTP2_NV_FLAG_NONE },
        { (uint8_t *)":scheme", (uint8_t *)"http", 7, 4, NGHTTP2_NV_FLAG_NONE },
        { (uint8_t *)":authority", (uint8_t *)"localhost", 10, 9, NGHTTP2_NV_FLAG_NONE },
        { (uint8_t *)":path", (uint8_t *)path, 5, strlen(path), NGHTTP2_NV_FLAG_NONE },
    };
    return nghttp2_submit_request(c.ng, NULL, nva, 4, NULL, NULL);
}

static int all_closed(int lo, int hi) {
    for (int i = lo; i < hi; i++) if (!c.s[i].closed || !atomic_load(&g_p[i].closed)) return 0;
    return 1;
}

static void report(const char *when, int lo, int hi) {
    for (int i = lo; i < hi; i++) {
        printf("%s %-10s: client bytes %zu rst %d (code %u) END_STREAM %d closed %d | producer "
               "ticked %d rc %d fail_rc %d closed %d completed %d closed-during-call %d\n",
               when, g_paths[i], c.s[i].bytes, c.s[i].rst, c.s[i].code, c.s[i].end_stream,
               c.s[i].closed, atomic_load(&g_p[i].ticked), atomic_load(&g_p[i].write_rc),
               atomic_load(&g_p[i].fail_rc), atomic_load(&g_p[i].closed),
               atomic_load(&g_p[i].completed), atomic_load(&g_p[i].closed_during));
    }
    fflush(stdout);
}

static int check(int lo, int hi) {
    int bad = 0;
    for (int i = lo; i < hi; i++) {
        Producer *p = &g_p[i];
        CliStream *s = &c.s[i];
        char m[160];
        if (!atomic_load(&p->ticked)) {
            snprintf(m, sizeof m, "%s: the producer's timer never ran", g_paths[i]);
            bad |= fail(m);
            continue;
        }
        if (atomic_load(&p->closed_during) != 0) {
            snprintf(m, sizeof m, "%s: the close notification ran inside the call", g_paths[i]);
            bad |= fail(m);
        }
        if (i == R_HEADLEG) {                   /* the head alone, ended, never reset */
            if (!s->end_stream || s->rst || s->bytes != 0 || atomic_load(&p->write_rc) != 0 ||
                atomic_load(&p->closed) != 1 || atomic_load(&p->completed) != 1)
                bad |= fail("/headlegacy did not complete as a whole HEAD response, once");
            continue;
        }
        if (i == R_OKAY) {
            if (!s->end_stream || s->rst || s->bytes != CHUNK || atomic_load(&p->closed) != 1 ||
                atomic_load(&p->completed) != 1)
                bad |= fail("/okay did not complete whole, once");
            continue;
        }
        if (atomic_load(&p->write_rc) != KL_HTTP_STREAM_ERROR) {
            snprintf(m, sizeof m, "%s: the failing write did not answer ERROR", g_paths[i]);
            bad |= fail(m);
        }
        if (i == R_FAILCODEC && atomic_load(&p->fail_rc) != 0)
            bad |= fail("/failcodec: kl_http_response_stream_fail did not answer 0");
        if (s->rst != 1 || s->code != NGHTTP2_INTERNAL_ERROR || s->end_stream) {
            snprintf(m, sizeof m, "%s: not reset exactly once with INTERNAL_ERROR (rst %d)",
                     g_paths[i], s->rst);
            bad |= fail(m);
        }
        if (atomic_load(&p->closed) != 1 || atomic_load(&p->completed) != 0) {
            snprintf(m, sizeof m, "%s: the producer did not hear completed 0 exactly once "
                     "(closed %d)", g_paths[i], atomic_load(&p->closed));
            bad |= fail(m);
        }
    }
    return bad;
}

/* One client connection requesting routes [lo, hi), checked with the connection still open, then
 * closed (and what its close does to the rest reported). 0 when every check held. */
static int run_phase(int lo, int hi, const char *open_tag, const char *closed_tag) {
    memset(&c, 0, sizeof(c));
    for (int i = 0; i < R_N; i++) c.s[i].id = -1;
    c.fd = socket(AF_INET, SOCK_STREAM, 0);
    if (c.fd == CLI_BAD_SOCK) return fail("socket");
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)kl_http_server_bound_port(&g_srv));
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(c.fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) return fail("connect");
    if (cli_nonblock(c.fd) != 0) return fail("nonblocking");

    nghttp2_session_callbacks *cbs;
    nghttp2_session_callbacks_new(&cbs);
    nghttp2_session_callbacks_set_send_callback(cbs, cli_send);
    nghttp2_session_callbacks_set_on_data_chunk_recv_callback(cbs, cli_on_data);
    nghttp2_session_callbacks_set_on_frame_recv_callback(cbs, cli_on_frame_recv);
    nghttp2_session_callbacks_set_on_stream_close_callback(cbs, cli_on_close);
    nghttp2_session_client_new(&c.ng, cbs, NULL);
    nghttp2_session_callbacks_del(cbs);
    nghttp2_submit_settings(c.ng, NGHTTP2_FLAG_NONE, NULL, 0);

    for (int i = lo; i < hi; i++) c.s[i].id = cli_get(method_of(i), g_paths[i]);
    /* Up to 2 s with the connection open: every stream should have closed long before. */
    int io = 0;
    for (int i = 0; i < 200 && !all_closed(lo, hi); i++)
        if (cli_pump(10) < 0) { io = 1; break; }
    report(open_tag, lo, hi);
    int rc = io ? fail("client I/O") : check(lo, hi);

    nghttp2_session_del(c.ng);
    cli_close(c.fd);
    for (int i = 0; i < 200; i++) {                /* what the connection's end does to the rest */
        int all = 1;
        for (int k = lo; k < hi; k++) all &= atomic_load(&g_p[k].closed) >= 1;
        if (all) break;
        nap(5);
    }
    report(closed_tag, lo, hi);
    return rc;
}

int main(void) {
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return fail("WSAStartup");
#endif
    memset(g_chunk, 'e', sizeof(g_chunk));
    for (int i = 0; i < R_N; i++) {
        g_p[i].route = i;
        g_p[i].compressed = i == R_CODEC || i == R_FAILCODEC || i == R_LWRITE || i == R_LEND ||
                            i == R_CSNULL || i == R_LONE_LEGACY || i == R_UNBW || i == R_UNBE ||
                            i == R_LONE_UNB || i == R_HEADLEG || i == R_LCSNULL;
        g_codecs[i].unbounded = i == R_UNBW || i == R_UNBE || i == R_LONE_UNB;
        atomic_store(&g_p[i].write_rc, 99);
        atomic_store(&g_p[i].fail_rc, 99);
        atomic_store(&g_p[i].closed_during, 99);
    }

    KlHttp2ServerConfig h2cfg = { .factory = kl_http2_nghttp2_server_session };
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .h2 = &h2cfg };
    if (kl_http_server_init(&g_srv, &cfg) < 0) return fail("server init");
    for (int i = 0; i < R_N; i++)
        kl_http_server_route(&g_srv, method_of(i), g_paths[i], handle, &g_p[i], NULL);
    pthread_t tid;
    if (pthread_create(&tid, NULL, srv_thread, NULL) != 0) return fail("server thread");
    for (int i = 0; i < 400 && kl_http_server_bound_port(&g_srv) == 0; i++) nap(5);
    if (kl_http_server_bound_port(&g_srv) <= 0) return fail("server never bound");

    /* Every route but the lone ones on one connection, then each lone route alone on another. */
    int rc = run_phase(0, R_LONE, "connection-open", "after-client-close");
    rc |= run_phase(R_LONE, R_LONE + 1, "lone-open", "lone-after-client-close");
    rc |= run_phase(R_LONE_LEGACY, R_LONE_LEGACY + 1, "lone-legacy-open",
                    "lone-legacy-after-client-close");
    rc |= run_phase(R_LONE_UNB, R_N, "lone-unbounded-open", "lone-unbounded-after-client-close");
    kl_http_server_stop(&g_srv);
    pthread_join(tid, NULL);
    kl_http_server_free(&g_srv);
    if (rc == 0) printf("nghttp2 stream error notify: every response-layer failure resets its "
                        "stream once and closes it once, idle or not, alone or not, OK\n");
    return rc;
}
