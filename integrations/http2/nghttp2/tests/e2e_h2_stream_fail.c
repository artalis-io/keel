/*
 * e2e_h2_stream_fail.c: kl_http_response_stream_fail on an HTTP/2 stream, from its producer outside
 * the handler (a timer), on every event backend (readiness and completion alike).
 *
 * A real KEEL server (KlHttpServerConfig.h2 with the nghttp2 factory, h2c prior knowledge, a real
 * loopback socket) and a raw nghttp2 client.
 *
 *   /fail: the handler begins the stream, writes one chunk and returns. A timer (the producer,
 *          before the stream's close notification) writes another chunk and fails the stream.
 *          The call answers 0, a second call 0 (idempotent); a write after it answers ERROR and
 *          the end -1; the close notification has not run from inside it. The client sees
 *          RST_STREAM INTERNAL_ERROR and never END_STREAM; the producer hears completed 0 exactly
 *          once. A call made from inside that notification (the producer's authority over)
 *          changes nothing: the stream already failed, so it answers 0 as a repeat does, and no
 *          second reset follows. (A stream closed without a failure refuses it, -1: test_http2.c.)
 *   /idle: as /fail, but the timer writes nothing first: the stream is idle (deferred, nothing
 *          to pull) when it fails, so only the failure itself can get it reset. The client sees
 *          RST_STREAM INTERNAL_ERROR and never END_STREAM.
 *   /okay: a sibling stream on the same connection, ended from a timer: it arrives whole and its
 *          producer hears completed 1.
 *
 * Exits non-zero on any failure. Builds on POSIX and on Windows (MinGW, Winsock). CI runs it in the
 * Integrations job (Linux, epoll: the e2e target, through `make test`) and in the Windows jobs
 * "Windows (MinGW, full core)" over Winsock select() and "Windows (IOCP)" over IOCP (the
 * e2e-stream-fail target).
 */
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#endif
#include <keel/keel.h>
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

#define CHUNK 1024

static int fail(const char *m) { fprintf(stderr, "FAIL: %s\n", m); return 1; }

/* ── server side ──────────────────────────────────────────────────────────────────────────────── */

static KlHttpServer g_srv;
static KlEventCtx *ev(void) { return kl_http_server_event_ctx(&g_srv); }

typedef struct {
    int             failing;              /* /fail, /idle (else /okay) */
    int             idle;                 /* /idle: nothing written before the failure */
    KlHttpResponse *res;
    atomic_size_t   written;
    atomic_int      closed, completed;
    atomic_int      fail_rc, fail_again_rc, closed_during_fail, write_after, end_after;
    atomic_int      fail_in_close_rc;     /* the call from inside the close notification */
    atomic_int      ticked;
} Producer;

static Producer g_fail, g_idle, g_ok;
static char g_chunk[CHUNK];

static void producer_closed(void *ud, int completed) {
    Producer *p = ud;
    atomic_store(&p->completed, completed);
    atomic_fetch_add(&p->closed, 1);
    if (p->failing) atomic_store(&p->fail_in_close_rc, kl_http_response_stream_fail(p->res));
    p->res = NULL;                              /* no longer ours */
}

static void producer_tick(void *ud) {
    Producer *p = ud;
    atomic_store(&p->ticked, 1);
    if (atomic_load(&p->closed) || !p->res) return;
    if (!p->idle &&
        kl_http_response_stream_try_write(p->res, g_chunk, CHUNK) == KL_HTTP_STREAM_ACCEPTED)
        atomic_fetch_add(&p->written, CHUNK);
    if (!p->failing) {
        (void)kl_http_response_end_stream(p->res);
        return;
    }
    int closed0 = atomic_load(&p->closed);
    atomic_store(&p->fail_rc, kl_http_response_stream_fail(p->res));
    atomic_store(&p->closed_during_fail, atomic_load(&p->closed) - closed0);
    atomic_store(&p->fail_again_rc, kl_http_response_stream_fail(p->res));
    atomic_store(&p->write_after, (int)kl_http_response_stream_try_write(p->res, "x", 1));
    atomic_store(&p->end_after, kl_http_response_end_stream(p->res));
}

static void handle(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req;
    Producer *p = ud;
    KlHttpResponseWriteFn w; void *wctx;
    if (kl_http_response_begin_stream(res, 200, &w, &wctx) < 0) return;
    p->res = res;
    kl_http_response_stream_on_close(res, producer_closed, p);
    if (kl_http_response_stream_try_write(res, g_chunk, CHUNK) == KL_HTTP_STREAM_ACCEPTED)
        atomic_fetch_add(&p->written, CHUNK);
    (void)kl_timer_add(ev(), 50, producer_tick, p);
}

static void *srv_thread(void *a) { (void)a; kl_http_server_run(&g_srv); return NULL; }

/* ── client side ──────────────────────────────────────────────────────────────────────────────── */

typedef struct {
    CliSock fd;
    nghttp2_session *ng;
    int32_t fail_id, ok_id, idle_id;
    size_t idle_bytes;
    int idle_end_stream, idle_closed, idle_rst;
    uint32_t idle_code;
    size_t fail_bytes, ok_bytes;
    int fail_end_stream, ok_ended;
    int fail_closed, ok_closed;
    uint32_t fail_code;
    int fail_rst;
    int statuses_ok;
} Cli;

static Cli c;

static ssize_t cli_send(nghttp2_session *s, const uint8_t *d, size_t n, int fl, void *ud) {
    (void)s; (void)fl; (void)ud;
    int len = n > 65536 ? 65536 : (int)n;
    int w = (int)send(c.fd, (const char *)d, len, 0);
    if (w < 0) return cli_would_block() ? NGHTTP2_ERR_WOULDBLOCK : NGHTTP2_ERR_CALLBACK_FAILURE;
    return w;
}

static int cli_on_header(nghttp2_session *s, const nghttp2_frame *f, const uint8_t *name, size_t nl,
                         const uint8_t *value, size_t vl, uint8_t fl, void *ud) {
    (void)s; (void)f; (void)fl; (void)ud;
    if (nl == 7 && memcmp(name, ":status", 7) == 0 && !(vl == 3 && memcmp(value, "200", 3) == 0))
        c.statuses_ok = 0;
    return 0;
}

static int cli_on_data(nghttp2_session *s, uint8_t fl, int32_t sid, const uint8_t *d, size_t n,
                       void *ud) {
    (void)s; (void)fl; (void)d; (void)ud;
    if (sid == c.fail_id) c.fail_bytes += n;
    if (sid == c.idle_id) c.idle_bytes += n;
    if (sid == c.ok_id) c.ok_bytes += n;
    return 0;
}

static int cli_on_frame_recv(nghttp2_session *s, const nghttp2_frame *f, void *ud) {
    (void)s; (void)ud;
    if ((f->hd.type == NGHTTP2_DATA || f->hd.type == NGHTTP2_HEADERS) &&
        (f->hd.flags & NGHTTP2_FLAG_END_STREAM)) {
        if (f->hd.stream_id == c.fail_id) c.fail_end_stream = 1;
        if (f->hd.stream_id == c.idle_id) c.idle_end_stream = 1;
        if (f->hd.stream_id == c.ok_id) c.ok_ended = 1;
    }
    if (f->hd.type == NGHTTP2_RST_STREAM && f->hd.stream_id == c.fail_id) {
        c.fail_rst++;
        c.fail_code = f->rst_stream.error_code;
    }
    if (f->hd.type == NGHTTP2_RST_STREAM && f->hd.stream_id == c.idle_id) {
        c.idle_rst++;
        c.idle_code = f->rst_stream.error_code;
    }
    return 0;
}

static int cli_on_close(nghttp2_session *s, int32_t sid, uint32_t code, void *ud) {
    (void)s; (void)code; (void)ud;
    if (sid == c.fail_id) c.fail_closed = 1;
    if (sid == c.idle_id) c.idle_closed = 1;
    if (sid == c.ok_id) c.ok_closed = 1;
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

static int32_t cli_get(const char *path) {
    const nghttp2_nv nva[] = {
        { (uint8_t *)":method", (uint8_t *)"GET", 7, 3, NGHTTP2_NV_FLAG_NONE },
        { (uint8_t *)":scheme", (uint8_t *)"http", 7, 4, NGHTTP2_NV_FLAG_NONE },
        { (uint8_t *)":authority", (uint8_t *)"localhost", 10, 9, NGHTTP2_NV_FLAG_NONE },
        { (uint8_t *)":path", (uint8_t *)path, 5, strlen(path), NGHTTP2_NV_FLAG_NONE },
    };
    return nghttp2_submit_request(c.ng, NULL, nva, 4, NULL, NULL);
}

static int run_client(void) {
    c.fail_id = cli_get("/fail");
    c.ok_id = cli_get("/okay");
    c.idle_id = cli_get("/idle");
    for (int i = 0; i < 500 && !(c.fail_closed && c.ok_closed && c.idle_closed); i++)
        if (cli_pump(10) < 0) return fail("client I/O");
    for (int i = 0; i < 100 && (!atomic_load(&g_fail.closed) || !atomic_load(&g_ok.closed) ||
                                !atomic_load(&g_idle.closed)); i++)
        cli_pump(10);
    printf("stream_fail idle: /idle %zu of %zu bytes, rst %d (code %u), END_STREAM %d; producer: "
           "fail %d, again %d, closed during it %d, closed %d completed %d\n", c.idle_bytes,
           (size_t)atomic_load(&g_idle.written), c.idle_rst, c.idle_code, c.idle_end_stream,
           atomic_load(&g_idle.fail_rc), atomic_load(&g_idle.fail_again_rc),
           atomic_load(&g_idle.closed_during_fail), atomic_load(&g_idle.closed),
           atomic_load(&g_idle.completed));
    printf("stream_fail: /fail %zu of %zu bytes, rst %d (code %u), END_STREAM %d; producer: "
           "fail %d, again %d, closed during it %d, write after %d, end after %d, closed %d "
           "completed %d, in-close fail %d; /okay %zu bytes, ended %d, producer closed %d "
           "completed %d\n",
           c.fail_bytes, (size_t)atomic_load(&g_fail.written), c.fail_rst, c.fail_code,
           c.fail_end_stream,
           atomic_load(&g_fail.fail_rc), atomic_load(&g_fail.fail_again_rc),
           atomic_load(&g_fail.closed_during_fail), atomic_load(&g_fail.write_after),
           atomic_load(&g_fail.end_after), atomic_load(&g_fail.closed),
           atomic_load(&g_fail.completed), atomic_load(&g_fail.fail_in_close_rc), c.ok_bytes,
           c.ok_ended, atomic_load(&g_ok.closed), atomic_load(&g_ok.completed));
    if (!c.statuses_ok) return fail("a response was not 200");
    if (!atomic_load(&g_fail.ticked)) return fail("the producer's timer never ran");
    if (atomic_load(&g_fail.fail_rc) != 0) return fail("stream_fail refused from the producer");
    if (atomic_load(&g_fail.fail_again_rc) != 0) return fail("a second stream_fail not 0");
    if (atomic_load(&g_fail.closed_during_fail) != 0)
        return fail("the close notification ran from inside the call");
    if (atomic_load(&g_fail.write_after) != KL_HTTP_STREAM_ERROR)
        return fail("a write after the failure was not ERROR");
    if (atomic_load(&g_fail.end_after) != -1) return fail("an end after the failure succeeded");
    if (!c.fail_closed || c.fail_rst != 1 || c.fail_code != NGHTTP2_INTERNAL_ERROR)
        return fail("/fail not reset once with INTERNAL_ERROR");
    if (c.fail_end_stream) return fail("/fail ended cleanly");
    if (c.fail_bytes > atomic_load(&g_fail.written))
        return fail("/fail delivered more than was accepted");
    if (atomic_load(&g_fail.closed) != 1 || atomic_load(&g_fail.completed) != 0)
        return fail("/fail's producer not told completed=0 exactly once");
    if (atomic_load(&g_fail.fail_in_close_rc) != 0)
        return fail("stream_fail on a failed, closed stream did not answer 0 (already failed)");
    if (!atomic_load(&g_idle.ticked) || atomic_load(&g_idle.fail_rc) != 0 ||
        atomic_load(&g_idle.fail_again_rc) != 0 || atomic_load(&g_idle.closed_during_fail) != 0)
        return fail("/idle: the failure was refused, not idempotent or ran the close notification");
    if (!c.idle_closed || c.idle_rst != 1 || c.idle_code != NGHTTP2_INTERNAL_ERROR)
        return fail("/idle not reset once with INTERNAL_ERROR (an idle stream's failure lost)");
    if (c.idle_end_stream) return fail("/idle ended cleanly");
    if (atomic_load(&g_idle.closed) != 1 || atomic_load(&g_idle.completed) != 0)
        return fail("/idle's producer not told completed=0 exactly once");
    if (!c.ok_ended || c.ok_bytes != atomic_load(&g_ok.written))
        return fail("/okay did not arrive whole");
    if (atomic_load(&g_ok.closed) != 1 || atomic_load(&g_ok.completed) != 1)
        return fail("/okay's producer not completed exactly once");
    return 0;
}

int main(void) {
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return fail("WSAStartup");
#endif
    memset(g_chunk, 'f', sizeof(g_chunk));
    g_fail.failing = 1;
    g_idle.failing = 1;
    g_idle.idle = 1;
    atomic_store(&g_idle.fail_rc, 99);
    atomic_store(&g_idle.fail_again_rc, 99);
    atomic_store(&g_idle.closed_during_fail, 99);
    atomic_store(&g_idle.fail_in_close_rc, 99);
    atomic_store(&g_fail.fail_rc, 99);
    atomic_store(&g_fail.fail_again_rc, 99);
    atomic_store(&g_fail.closed_during_fail, 99);
    atomic_store(&g_fail.write_after, 99);
    atomic_store(&g_fail.end_after, 99);
    atomic_store(&g_fail.fail_in_close_rc, 99);

    KlHttp2ServerConfig h2cfg = { .factory = kl_http2_nghttp2_server_session };
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .h2 = &h2cfg };
    if (kl_http_server_init(&g_srv, &cfg) < 0) return fail("server init");
    kl_http_server_route(&g_srv, "GET", "/fail", handle, &g_fail, NULL);
    kl_http_server_route(&g_srv, "GET", "/okay", handle, &g_ok, NULL);
    kl_http_server_route(&g_srv, "GET", "/idle", handle, &g_idle, NULL);
    pthread_t tid;
    if (pthread_create(&tid, NULL, srv_thread, NULL) != 0) return fail("server thread");
    for (int i = 0; i < 400 && kl_http_server_bound_port(&g_srv) == 0; i++) nap(5);
    if (kl_http_server_bound_port(&g_srv) <= 0) return fail("server never bound");

    memset(&c, 0, sizeof(c));
    c.statuses_ok = 1;
    c.fail_id = c.ok_id = c.idle_id = -1;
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
    nghttp2_session_callbacks_set_on_header_callback(cbs, cli_on_header);
    nghttp2_session_callbacks_set_on_data_chunk_recv_callback(cbs, cli_on_data);
    nghttp2_session_callbacks_set_on_frame_recv_callback(cbs, cli_on_frame_recv);
    nghttp2_session_callbacks_set_on_stream_close_callback(cbs, cli_on_close);
    nghttp2_session_client_new(&c.ng, cbs, NULL);
    nghttp2_session_callbacks_del(cbs);
    nghttp2_submit_settings(c.ng, NGHTTP2_FLAG_NONE, NULL, 0);

    int rc = run_client();

    nghttp2_session_del(c.ng);
    cli_close(c.fd);
    kl_http_server_stop(&g_srv);
    pthread_join(tid, NULL);
    kl_http_server_free(&g_srv);
    if (rc == 0) printf("nghttp2 stream_fail: a producer's failure resets its stream only, idle or "
                        "not, OK\n");
    return rc;
}
