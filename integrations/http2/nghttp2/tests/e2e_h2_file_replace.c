/*
 * e2e_h2_file_replace.c: a file body replaced by another body on an HTTP/2 stream, over a real
 * loopback socket with the nghttp2 server and client adapters.
 *
 * kl_http_response_file hands the descriptor to the response. When another body replaces the file
 * body (another file, borrowed, empty, copied, JSON, error, compressed), the replaced descriptor is
 * closed at the replacement, once, and nothing is left open after kl_http_server_free. The same
 * descriptor set twice is kept and sent. A file offered after a begun stream is refused and stays
 * the caller's. "Once": as soon as a descriptor is seen closed, a sentinel file of another size is
 * put on that very number, so any later close of the number (the stream's release, the server's
 * free) would close the sentinel instead. One server per case, so no number is shared between
 * cases. Exits non-zero on any mismatch or timeout. Builds on POSIX and on Windows (MinGW).
 */
#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#include <sys/stat.h>
#define FR_OPEN(p) _open((p), _O_RDONLY | _O_BINARY)
#define FR_CLOSE(fd) _close(fd)
#define FR_DUP2(a, b) _dup2((a), (b))
typedef struct _stat FrStat;
#define FR_FSTAT(fd, st) _fstat((fd), (st))
static void nap(int ms) { Sleep((DWORD)ms); }
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#define FR_OPEN(p) open((p), O_RDONLY | O_CLOEXEC)
#define FR_CLOSE(fd) close(fd)
#define FR_DUP2(a, b) dup2((a), (b))
typedef struct stat FrStat;
#define FR_FSTAT(fd, st) fstat((fd), (st))
static void nap(int ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}
#endif
#include <keel/keel.h>
#include "keel_http2_nghttp2.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char FIRST_BODY[] = "FIRST-FILE-REPLACED";
static const char FILE_BODY[] = "FILEBODY!";
static const char SENTINEL_BODY[] = "A-SENTINEL-OF-ANOTHER-SIZE";
static const char BUF_BODY[] = "BUFFERED-BODY-0123456789";
static char g_first[64], g_file[64], g_sentinel[64];

static int write_file(const char *path, const char *data) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    size_t n = strlen(data);
    int ok = fwrite(data, 1, n, f) == n;
    return fclose(f) == 0 && ok ? 0 : -1;
}
/* 1 while fd is open on a file of exactly `size` bytes. */
static int fd_is(int fd, size_t size) {
    FrStat st;
    return fd >= 0 && FR_FSTAT(fd, &st) == 0 && (size_t)st.st_size == size;
}
#define IS_FIRST(fd) fd_is((fd), sizeof FIRST_BODY - 1)
#define IS_FILE(fd) fd_is((fd), sizeof FILE_BODY - 1)
#define IS_SENTINEL(fd) fd_is((fd), sizeof SENTINEL_BODY - 1)
/* Put the sentinel on descriptor number `fd`, which is closed now. 1 when it holds the number. */
static int plant(int fd) {
    int s = FR_OPEN(g_sentinel);
    if (s < 0) return 0;
    if (s == fd) return 1;
    int ok = FR_DUP2(s, fd) == fd;
    (void)FR_CLOSE(s);
    return ok;
}

/* A fake codec: its output is the first half of the input (smaller, so it is used). */
static int fc_compress(KlCompress *c, const char *in, size_t n, char **out, size_t *ol,
                       KlAllocator *a) {
    (void)c;
    size_t h = n / 2 ? n / 2 : 1;
    *out = kl_malloc(a, h);
    if (!*out) return -1;
    memcpy(*out, in, h);
    *ol = h;
    return 0;
}
static int fc_feed(KlCompress *c, const char *d, size_t n, int fl,
                   int (*emit)(void *, const char *, size_t), void *ec) {
    (void)c; (void)fl;
    return n ? emit(ec, d, n) : 0;
}
static const char *fc_encoding(KlCompress *c) { (void)c; return "x-fake"; }
static void fc_destroy(KlCompress *c) { (void)c; }
static KlCompress g_fc = { fc_compress, fc_feed, fc_encoding, NULL, fc_destroy, NULL };
static KlCompress *fc_factory(KlCompressCtx *ctx, KlAllocator *a) { (void)ctx; (void)a; return &g_fc; }
static KlCompressConfig g_fc_cfg = { NULL, fc_factory, NULL };

enum { C_BORROW, C_EMPTY, C_COPY, C_JSON, C_ERROR, C_COMPRESS, C_FILE, C_SAME, C_REFUSED, C_COUNT };
static const char *const g_names[C_COUNT] = { "borrow", "empty", "copy", "json", "error", "compress",
                                              "file", "same fd twice", "file after a begin" };

/* What the handler saw (server thread; read after the server thread is joined). */
typedef struct {
    int ran, fd1, fd2, set_rc, taken, closed_at_replace, planted, kept, refused, callers, end_rc;
} Rec;
static Rec g_rec;
static int g_case;

static void handle(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    Rec *r = &g_rec;
    r->ran = 1;
    r->fd1 = r->fd2 = -1;
    if (g_case == C_REFUSED) {
        KlHttpResponseWriteFn w = NULL;
        void *wc = NULL;
        r->set_rc = kl_http_response_begin_stream(res, 200, &w, &wc);
        int fd = FR_OPEN(g_first);
        kl_http_response_file(res, fd, sizeof FIRST_BODY - 1);
        r->refused = fd >= 0 && res->file_fd != fd;
        r->callers = IS_FIRST(fd);                          /* not closed: the caller's */
        if (fd >= 0) (void)FR_CLOSE(fd);
        r->end_rc = kl_http_response_end_stream(res);
        return;
    }
    if (g_case == C_SAME) {
        int fd = FR_OPEN(g_file);
        r->fd2 = fd;
        kl_http_response_file(res, fd, sizeof FILE_BODY - 1);
        kl_http_response_file(res, fd, sizeof FILE_BODY - 1);
        r->kept = fd >= 0 && res->file_fd == fd && IS_FILE(fd);
        r->set_rc = r->kept ? 0 : -1;
        return;
    }
    int fd1 = FR_OPEN(g_first);
    r->fd1 = fd1;
    kl_http_response_file(res, fd1, sizeof FIRST_BODY - 1);
    r->taken = fd1 >= 0 && res->file_fd == fd1;
    switch (g_case) {
    case C_BORROW: kl_http_response_body_borrow(res, BUF_BODY, sizeof BUF_BODY - 1); break;
    case C_EMPTY: kl_http_response_body_borrow(res, "", 0); break;
    case C_COPY: r->set_rc = kl_http_response_body_copy(res, BUF_BODY, sizeof BUF_BODY - 1); break;
    case C_JSON: r->set_rc = kl_http_response_json(res, 202, "{\"a\":1}", 7); break;
    case C_ERROR: r->set_rc = kl_http_response_error(res, 404, "Not Found Body"); break;
    case C_COMPRESS:
        r->set_rc = kl_http_response_body_compress(res, &g_fc_cfg, BUF_BODY, sizeof BUF_BODY - 1);
        break;
    case C_FILE: {
        int fd2 = FR_OPEN(g_file);
        r->fd2 = fd2;
        kl_http_response_file(res, fd2, sizeof FILE_BODY - 1);
        r->set_rc = fd2 >= 0 && res->file_fd == fd2 ? 0 : -1;
        break;
    }
    default: r->set_rc = -1; break;
    }
    r->closed_at_replace = !IS_FIRST(fd1);
    r->planted = r->closed_at_replace && plant(fd1);
}

static KlHttpServer g_srv;
static void *srv_thread(void *a) { (void)a; kl_http_server_run(&g_srv); return NULL; }

typedef struct { int done, status, err; char body[512]; size_t body_len; } CliState;
static void on_response(KlHttp2ClientConn *c, int32_t sid, const KlHttp2ClientResponse *resp,
                        void *ud) {
    (void)c; (void)sid;
    CliState *st = ud;
    st->status = resp->status;
    st->body_len = resp->body_len < sizeof(st->body) ? resp->body_len : sizeof(st->body);
    if (resp->body && st->body_len) memcpy(st->body, resp->body, st->body_len);
    st->done = 1;
}
static void on_error(KlHttp2ClientConn *c, const char *msg, void *ud) {
    (void)c;
    CliState *st = ud;
    fprintf(stderr, "client error: %s\n", msg);
    st->err = 1;
    st->done = 1;
}

/* The status and body the client must receive. */
static void expected(int c, int *status, const char **body, size_t *len) {
    *status = 200;
    *body = BUF_BODY;
    *len = sizeof BUF_BODY - 1;
    switch (c) {
    case C_EMPTY: case C_REFUSED: *body = ""; *len = 0; break;
    case C_JSON: *status = 202; *body = "{\"a\":1}"; *len = 7; break;
    case C_ERROR: *status = 404; *body = "Not Found Body"; *len = 14; break;
    case C_COMPRESS: *len = (sizeof BUF_BODY - 1) / 2; break;
    case C_FILE: case C_SAME: *body = FILE_BODY; *len = sizeof FILE_BODY - 1; break;
    default: break;
    }
}

static int run_case(int c) {
    KlAllocator alloc = kl_allocator_default();
    memset(&g_rec, 0, sizeof g_rec);
    g_case = c;
    KlHttp2ServerConfig h2cfg = { .factory = kl_http2_nghttp2_server_session };
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .h2 = &h2cfg };
    if (kl_http_server_init(&g_srv, &cfg) < 0) { fprintf(stderr, "server init\n"); return 0; }
    kl_http_server_route(&g_srv, "GET", "/fr", handle, NULL, NULL);
    pthread_t tid;
    if (pthread_create(&tid, NULL, srv_thread, NULL) != 0) {
        kl_http_server_free(&g_srv);
        return 0;
    }
    for (int i = 0; i < 400 && kl_http_server_bound_port(&g_srv) == 0; i++) nap(5);
    char url[64];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d", kl_http_server_bound_port(&g_srv));

    CliState st;
    memset(&st, 0, sizeof st);
    KlEventCtx ev;
    int ev_ok = kl_event_ctx_init(&ev, &alloc) == 0;
    KlHttp2ClientConfig ccfg = { .session = kl_http2_nghttp2_client_session };
    KlHttp2ClientConn *cl = ev_ok ? kl_http2_client_connect(&ev, &alloc, &ccfg, url, on_error, &st)
                                  : NULL;
    int32_t sid = -1;
    for (int i = 0; cl && i < 500 && !st.done; i++) {
        if (sid < 0 && !st.err)
            sid = kl_http2_client_request(cl, "GET", "/fr", NULL, 0, NULL, 0, on_response, &st);
        if (kl_event_ctx_run(&ev, 16, 20) < 0) break;
    }
    if (cl) kl_http2_client_free(cl);
    if (ev_ok) kl_event_ctx_free(&ev);
    kl_http_server_stop(&g_srv);
    pthread_join(tid, NULL);
    kl_http_server_free(&g_srv);

    /* After the server's free: nothing the response held is open, and no number closed twice. */
    Rec r = g_rec;
    int leaked = r.fd1 >= 0 && IS_FIRST(r.fd1);
    int kept_closed = r.fd2 < 0 || !IS_FILE(r.fd2);
    int kept_planted = r.fd2 >= 0 && kept_closed && plant(r.fd2);
    int intact = !r.planted || IS_SENTINEL(r.fd1);
    if (r.planted || leaked) (void)FR_CLOSE(r.fd1);
    if (kept_planted) (void)FR_CLOSE(r.fd2);
    else if (r.fd2 >= 0 && !kept_closed) (void)FR_CLOSE(r.fd2);

    int want_status;
    const char *want_body;
    size_t want_len;
    expected(c, &want_status, &want_body, &want_len);
    int wire_ok = st.done && !st.err && st.status == want_status && st.body_len == want_len &&
                  memcmp(st.body, want_body, want_len) == 0;
    printf("  %-18s: set %d wire %d (status %d, %zu bytes) | closed at replacement %d, leaked after "
           "free %d, kept closed %d, closed once %d%s\n", g_names[c], r.set_rc, wire_ok, st.status,
           st.body_len, r.closed_at_replace, leaked, kept_closed, intact,
           c == C_REFUSED ? (r.refused && r.callers ? ", refused file stays the caller's"
                                                    : ", REFUSED FILE TAKEN OR CLOSED") : "");
    int ok = r.ran && r.set_rc == 0 && wire_ok && !leaked && kept_closed && intact;
    if (c == C_REFUSED) ok = ok && r.refused && r.callers && r.end_rc == 0;
    else if (c == C_SAME) ok = ok && r.kept;
    else ok = ok && r.taken && r.closed_at_replace && r.planted && (c != C_FILE || kept_planted);
    return ok;
}

int main(void) {
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;
#endif
    unsigned r = (unsigned)time(NULL) ^ (unsigned)rand();
    snprintf(g_first, sizeof g_first, "keel_h2fr_first_%u.tmp", r);
    snprintf(g_file, sizeof g_file, "keel_h2fr_file_%u.tmp", r);
    snprintf(g_sentinel, sizeof g_sentinel, "keel_h2fr_sent_%u.tmp", r);
    if (write_file(g_first, FIRST_BODY) || write_file(g_file, FILE_BODY) ||
        write_file(g_sentinel, SENTINEL_BODY)) {
        fprintf(stderr, "FAIL: cannot write the test files\n");
        return 1;
    }
    int fails = 0;
    for (int c = 0; c < C_COUNT; c++) fails += !run_case(c);
    remove(g_first);
    remove(g_file);
    remove(g_sentinel);
    if (fails) {
        fprintf(stderr, "FAIL: %d of %d cases\n", fails, C_COUNT);
        return 1;
    }
    printf("nghttp2 e2e file_replace OK: %d cases, each replaced descriptor closed once\n", C_COUNT);
    return 0;
}
