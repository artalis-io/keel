/*
 * test_http_response_commit.c: a committed response refuses every call that would change it.
 *
 * A response is committed once its head has been handed to an output driver: written (any part of
 * it) by kl_http_response_send() or the readiness driver, assembled for a completion loop's send
 * (kl_http_response_build_iovec), begun as a stream (HTTP/1.x chunked head written or queued, an
 * HTTP/2 stream's HEADERS submitted), or submitted as an HTTP/2 stream's buffered answer. From then
 * on kl_http_response_status, kl_http_response_header, every body setter
 * (kl_http_response_body_borrow, _body_copy, _file, _json, _error, kl_http_response_body_compress),
 * kl_http_response_enable_drain and every begin (kl_http_response_begin_stream, kl_http_sse_begin,
 * kl_http_compress_stream_begin) are refused and change nothing: the status, the header bytes, the
 * body, a file body's descriptor (never closed by a refusal), the send progress and the drain stay
 * as they were, and nothing reaches the wire.
 *
 * Covered:
 *   - unit: every committed state (a buffered, empty or file response sent, GET and HEAD; a begun,
 *     a HEAD and an ended stream; a stream over a sink, as HTTP/2's; a buffered, an empty and a
 *     file response assembled for a completion send) against every mutating call, with "nothing
 *     changed" checked field by field, the descriptor a refused kl_http_response_file is offered
 *     left the caller's, a file body's own descriptor left open, and, for a sent response, a later
 *     send that writes nothing (before: a status or header change re-laid the head and the resumed
 *     send put the tail of the new layout on the wire);
 *   - unit: an uncommitted response still takes every call, and setters still replace one another;
 *   - server (every loop): the access log reports the status that went out on a begun stream, in
 *     frame and through the suspension's token, GET and HEAD; a readiness loop's handler that sent
 *     its buffered or file response itself, then tried to change it, puts exactly one response on
 *     the wire and logs its status, and the file body's descriptor is not closed by the refused
 *     setters. A completion loop refuses the direct send, so nothing is committed in the frame.
 */
#include "utest.h"
#include <keel/keel.h>
#include <keel/async.h>
#include <keel/clock.h>
#include <keel/http_compress.h>
#include <keel/http_sse.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "net_compat.h"
#include "platform_thread.h"
#include "kl_atomic.h"
#include "atomic_flags.h"
#include "http_response_internal.h"   /* build_iovec (a completion send's assembly), the sink */

#if defined(_WIN32)
#include <io.h>
#include <fcntl.h>
#include <sys/stat.h>
#define RC_OPEN(p) _open((p), _O_RDONLY | _O_BINARY)
#define RC_CLOSE(fd) _close(fd)
typedef struct _stat RcStat;
#define RC_FSTAT(fd, st) _fstat((fd), (st))
#else
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#define RC_OPEN(p) open((p), O_RDONLY | O_CLOEXEC)
#define RC_CLOSE(fd) close(fd)
typedef struct stat RcStat;
#define RC_FSTAT(fd, st) fstat((fd), (st))
#endif

/* ── Files: the response's own file body, and one offered to a refused kl_http_response_file ─── */
#define RC_FILE_BODY "FILE-BODY-0123456789"
#define RC_OFFER_BODY "offered-file-of-another-size"
static char g_rc_file[64], g_rc_offer[64];

static int rc_write_file(const char *path, const char *data) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    size_t n = strlen(data);
    int ok = fwrite(data, 1, n, f) == n;
    return fclose(f) == 0 && ok ? 0 : -1;
}
static int rc_files(void) {
    if (g_rc_file[0]) return 0;
    unsigned r = (unsigned)rand();
    snprintf(g_rc_file, sizeof g_rc_file, "keel_rc_file_%u.tmp", r);
    snprintf(g_rc_offer, sizeof g_rc_offer, "keel_rc_offer_%u.tmp", r);
    return rc_write_file(g_rc_file, RC_FILE_BODY) == 0 &&
           rc_write_file(g_rc_offer, RC_OFFER_BODY) == 0 ? 0 : -1;
}
static void rc_files_remove(void) {
    if (!g_rc_file[0]) return;
    remove(g_rc_file);
    remove(g_rc_offer);
    g_rc_file[0] = '\0';
}
/* 1 while fd is open on a file of exactly `size` bytes. */
static int rc_fd_is(int fd, size_t size) {
    RcStat st;
    return fd >= 0 && RC_FSTAT(fd, &st) == 0 && (size_t)st.st_size == size;
}

/* ── A codec: half its input single-shot, identity streaming ─────────────────────────────────── */
static int g_rc_made;
static int rc_half(KlCompress *c, const char *in, size_t n, char **out, size_t *ol,
                   KlAllocator *a) {
    (void)c;
    size_t h = n / 2 ? n / 2 : 1;
    *out = kl_malloc(a, h);
    if (!*out) return -1;
    memcpy(*out, in, h);
    *ol = h;
    return 0;
}
static int rc_feed(KlCompress *c, const char *d, size_t n, int fl,
                   int (*emit)(void *, const char *, size_t), void *ec) {
    (void)c; (void)fl;
    return n ? emit(ec, d, n) : 0;
}
static const char *rc_enc(KlCompress *c) { (void)c; return "x-rc"; }
static void rc_destroy(KlCompress *c) { (void)c; }
static KlCompress g_rc_codec = { rc_half, rc_feed, rc_enc, NULL, rc_destroy, NULL };
static KlCompress *rc_factory(KlCompressCtx *ctx, KlAllocator *a) {
    (void)ctx; (void)a;
    g_rc_made++;
    return &g_rc_codec;
}
static KlCompressConfig g_rc_ccfg = { NULL, rc_factory, NULL };

/* ── A stream sink standing in for an HTTP/2 stream's (no wire of its own) ─────────────────────── */
static int g_sink_begins, g_sink_writes, g_sink_ends;
static int sk_begin(void *ctx) { (void)ctx; g_sink_begins++; return 0; }
static int sk_write(void *ctx, const KlIoVec *iov, int n, size_t len, int bounded) {
    (void)ctx; (void)iov; (void)n; (void)len; (void)bounded;
    g_sink_writes++;
    return 0;
}
static int sk_end(void *ctx) { (void)ctx; g_sink_ends++; return 0; }
static size_t sk_pending(const void *ctx) { (void)ctx; return 0; }
static const KlHttpStreamSink g_rc_sink = { sk_begin, sk_write, sk_end, sk_pending, NULL, NULL };

/* ── The calls ────────────────────────────────────────────────────────────────────────────────── */
enum { C_STATUS, C_HEADER, C_BORROW, C_EMPTY, C_COPY, C_FILE, C_JSON, C_ERROR, C_COMPRESS,
       C_DRAIN, C_BEGIN, C_SSE, C_CBEGIN, C_CALLS };
static const char *const g_call_names[C_CALLS] = {
    "status", "header", "body_borrow", "body_borrow (empty)", "body_copy", "file", "json", "error",
    "body_compress", "enable_drain", "begin_stream", "sse_begin", "compress_stream_begin" };

static const char RC_BODY[] = "a buffered body, long enough to halve";

/* Make call `call` on res. Returns its result; for a call that returns nothing (borrow, file), 0
 * when it took effect and -1 when it changed nothing. *offered
 * receives the descriptor offered to kl_http_response_file (C_FILE), else -1. */
static int rc_call(KlHttpResponse *res, int call, int *offered) {
    KlAllocator a = kl_allocator_default();
    *offered = -1;
    switch (call) {
    case C_STATUS: {
        int rc = kl_http_response_status(res, 599);
        /* The result and the field agree: 0 set it, -1 left it. */
        return (rc == 0) == (res->status == 599) ? rc : -3;
    }
    case C_HEADER: return kl_http_response_header(res, "X-Late", "1");
    case C_BORROW:
        kl_http_response_body_borrow(res, RC_BODY, sizeof RC_BODY - 1);
        return res->body == RC_BODY ? 0 : -1;
    case C_EMPTY: {
        static const char empty[] = "";
        kl_http_response_body_borrow(res, empty, 0);
        return res->body == empty ? 0 : -1;
    }
    case C_COPY: return kl_http_response_body_copy(res, RC_BODY, sizeof RC_BODY - 1);
    case C_FILE:
        *offered = RC_OPEN(g_rc_offer);
        if (*offered < 0) return -2;
        kl_http_response_file(res, *offered, sizeof RC_OFFER_BODY - 1);
        return res->file_fd == *offered ? 0 : -1;
    case C_JSON: return kl_http_response_json(res, 598, "{\"late\":1}", 10);
    case C_ERROR: return kl_http_response_error(res, 597, "late");
    case C_COMPRESS:
        return kl_http_response_body_compress(res, &g_rc_ccfg, RC_BODY, sizeof RC_BODY - 1);
    case C_DRAIN: return kl_http_response_enable_drain(res, &a, 4096);
    case C_BEGIN: {
        KlHttpResponseWriteFn w = NULL;
        void *wc = NULL;
        return kl_http_response_begin_stream(res, 596, &w, &wc);
    }
    case C_SSE: {
        KlHttpSse sse;
        memset(&sse, 0, sizeof sse);
        return kl_http_sse_begin(res, &sse);
    }
    case C_CBEGIN: {
        KlHttpCompressStream cs;
        memset(&cs, 0, sizeof cs);
        int rc = kl_http_compress_stream_begin(res, &g_rc_ccfg, 595, &cs);
        if (rc == 0) kl_http_compress_stream_release(&cs);
        return rc;
    }
    default: return -2;
    }
}

/* Everything a call could change on a response. */
typedef struct {
    int status, headers_sent, body_mode, file_fd, drain_enabled, stream_ended, stream_error;
    int keep_alive, close_notice;
    size_t hdr_len, body_len, body_owned_size, send_offset, drain_len, pending;
    const char *body;
    const char *drain_buf;
    char *body_owned;
    uint64_t file_size, file_offset;
    const struct KlHttpStreamSink *sink;
    char hdr[1024];
} Snap;

static void snap_take(const KlHttpResponse *r, Snap *s) {
    memset(s, 0, sizeof *s);
    s->status = r->status;
    s->headers_sent = r->headers_sent;
    s->body_mode = (int)r->body_mode;
    s->file_fd = r->file_fd;
    s->drain_enabled = r->drain_enabled;
    s->stream_ended = r->stream_ended;
    s->stream_error = r->stream_error;
    s->keep_alive = r->keep_alive;
    s->close_notice = r->close_notice;
    s->hdr_len = r->hdr_len;
    s->body_len = r->body_len;
    s->body_owned_size = r->body_owned_size;
    s->send_offset = r->send_offset;
    s->drain_len = r->drain_enabled ? r->drain.buf_len : 0;
    s->drain_buf = r->drain_enabled ? r->drain.buf : NULL;
    s->pending = kl_http_response_stream_pending(r);
    s->body = r->body;
    s->body_owned = r->body_owned;
    s->file_size = r->file_size;
    s->file_offset = r->file_offset;
    s->sink = r->stream_sink;
    if (r->hdr_buf)
        memcpy(s->hdr, r->hdr_buf, r->hdr_len < sizeof s->hdr ? r->hdr_len : sizeof s->hdr);
}

/* The first field that differs, or NULL. */
static const char *snap_diff(const Snap *a, const Snap *b) {
    if (a->status != b->status) return "status";
    if (a->headers_sent != b->headers_sent) return "headers_sent";
    if (a->body_mode != b->body_mode) return "body_mode";
    if (a->file_fd != b->file_fd) return "file_fd";
    if (a->drain_enabled != b->drain_enabled) return "drain_enabled";
    if (a->stream_ended != b->stream_ended) return "stream_ended";
    if (a->stream_error != b->stream_error) return "stream_error";
    if (a->keep_alive != b->keep_alive) return "keep_alive";
    if (a->close_notice != b->close_notice) return "close_notice";
    if (a->hdr_len != b->hdr_len) return "hdr_len";
    if (memcmp(a->hdr, b->hdr, a->hdr_len < sizeof a->hdr ? a->hdr_len : sizeof a->hdr) != 0)
        return "header bytes";
    if (a->body != b->body || a->body_len != b->body_len) return "body";
    if (a->body_owned != b->body_owned || a->body_owned_size != b->body_owned_size)
        return "body_owned";
    if (a->send_offset != b->send_offset) return "send_offset";
    if (a->drain_len != b->drain_len || a->drain_buf != b->drain_buf) return "drain";
    if (a->pending != b->pending) return "pending";
    if (a->file_size != b->file_size || a->file_offset != b->file_offset) return "file size/offset";
    if (a->sink != b->sink) return "sink";
    return NULL;
}

/* ── The committed states ─────────────────────────────────────────────────────────────────────── */
enum { ST_BUF_SENT, ST_BUF_HEAD_SENT, ST_EMPTY_SENT, ST_FILE_SENT, ST_FILE_HEAD_SENT, ST_STREAM,
       ST_STREAM_HEAD, ST_STREAM_ENDED, ST_SINK_STREAM, ST_BUILT_BUF, ST_BUILT_EMPTY, ST_BUILT_FILE,
       ST_STATES };
static const char *const g_state_names[ST_STATES] = {
    "buffered, sent", "buffered HEAD, sent", "empty, sent", "file, sent", "file HEAD, sent",
    "stream begun", "HEAD stream begun", "stream ended", "stream over a sink",
    "buffered, assembled for a completion send", "empty, assembled for a completion send",
    "file, assembled for a completion send" };

typedef struct {
    KlAllocator a;
    KlHttpResponse res;
    int sv[2];
    int own_fd;          /* the response's own file body, or -1 */
    int sent;            /* a send wrote the whole response (a later send must write nothing) */
} Rc;

/* Drain what the peer received so far; the byte count. */
static size_t rc_peer_drain(Rc *t) {
    size_t total = 0;
    char buf[4096];
    while (kl_test_poll1(t->sv[0], 0, 0) > 0) {
        long n = kl_test_sockread(t->sv[0], buf, sizeof buf);
        if (n <= 0) break;
        total += (size_t)n;
    }
    return total;
}

/* Build state `st` on a fresh response bound to one end of a socket pair. 0, or -1. */
static int rc_setup(Rc *t, int st) {
    memset(t, 0, sizeof *t);
    t->own_fd = -1;
    t->a = kl_allocator_default();
    if (kl_test_socketpair(t->sv) != 0) return -1;
    if (kl_http_response_init(&t->res, &t->a) != 0) return -1;
    KlHttpResponse *r = &t->res;
    r->conn_fd = t->sv[1];
    if (kl_http_response_header(r, "X-Pre", "1") != 0) return -1;
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    switch (st) {
    case ST_BUF_HEAD_SENT: r->head_request = 1; /* fall through */
    case ST_BUF_SENT:
        kl_http_response_body_borrow(r, "hello", 5);
        if (kl_http_response_send(r) != 0) return -1;
        t->sent = 1;
        break;
    case ST_EMPTY_SENT:
        if (kl_http_response_send(r) != 0) return -1;
        t->sent = 1;
        break;
    case ST_FILE_HEAD_SENT: r->head_request = 1; /* fall through */
    case ST_FILE_SENT:
        t->own_fd = RC_OPEN(g_rc_file);
        if (t->own_fd < 0) return -1;
        kl_http_response_file(r, t->own_fd, sizeof RC_FILE_BODY - 1);
        for (int i = 0; i < 100; i++) {
            int s = kl_http_response_send(r);
            if (s < 0) return -1;
            if (s == 0) break;
        }
        if (!r->headers_sent || (!r->head_request && r->file_offset != r->file_size)) return -1;
        t->sent = 1;
        break;
    case ST_STREAM_HEAD: r->head_request = 1; /* fall through */
    case ST_STREAM:
        if (kl_http_response_begin_stream(r, 201, &w, &wc) != 0) return -1;
        if (w(wc, "abc", 3) != 0) return -1;
        break;
    case ST_STREAM_ENDED:
        if (kl_http_response_begin_stream(r, 201, &w, &wc) != 0) return -1;
        if (w(wc, "abc", 3) != 0 || kl_http_response_end_stream(r) != 0) return -1;
        break;
    case ST_SINK_STREAM:
        r->conn_fd = KL_INVALID_SOCKET;     /* as an HTTP/2 stream's: no HTTP/1.1 write target */
        r->stream_sink = &g_rc_sink;
        r->stream_sink_ctx = t;
        if (kl_http_response_begin_stream(r, 201, &w, &wc) != 0) return -1;
        if (w(wc, "abc", 3) != 0) return -1;
        break;
    case ST_BUILT_FILE:
        t->own_fd = RC_OPEN(g_rc_file);
        if (t->own_fd < 0) return -1;
        kl_http_response_file(r, t->own_fd, sizeof RC_FILE_BODY - 1);
        /* fall through */
    case ST_BUILT_BUF:
    case ST_BUILT_EMPTY: {
        if (st == ST_BUILT_BUF) kl_http_response_body_borrow(r, "hello", 5);
        /* What a completion loop's driver does before it posts the send (comp_send_response, the
         * TLS variant): assemble the head. Nothing is written here; the driver owns the bytes. */
        char cl[48];
        KlIoVec iov[7];
        size_t total = 0;
        if (kl_http_response_build_iovec(r, iov, 7, cl, sizeof cl, &total) < 0) return -1;
        break;
    }
    default: return -1;
    }
    return 0;
}

static void rc_teardown(Rc *t) {
    kl_http_response_free(&t->res);         /* closes the response's own file body, once */
    kl_test_closesock(t->sv[0]);
    kl_test_closesock(t->sv[1]);
}

UTEST(response_commit, every_mutating_call_is_refused_on_every_committed_state) {
    ASSERT_EQ(0, rc_files());
    int failures = 0;
    for (int st = 0; st < ST_STATES; st++) {
        for (int call = 0; call < C_CALLS; call++) {
            Rc t;
            if (rc_setup(&t, st) != 0) {
                printf("  setup failed: %s\n", g_state_names[st]);
                failures++;
                rc_teardown(&t);
                continue;
            }
            (void)rc_peer_drain(&t);
            Snap before, after;
            snap_take(&t.res, &before);
            int made = g_rc_made, begins = g_sink_begins;
            int offered = -1;
            int rc = rc_call(&t.res, call, &offered);
            snap_take(&t.res, &after);
            const char *diff = snap_diff(&before, &after);
            int offered_kept = offered < 0 || (t.res.file_fd != offered &&
                                               rc_fd_is(offered, sizeof RC_OFFER_BODY - 1));
            int own_open = t.own_fd < 0 || rc_fd_is(t.own_fd, sizeof RC_FILE_BODY - 1);
            size_t wrote = rc_peer_drain(&t);
            /* A sent response: a later send has nothing left to write. Before, a status or header
             * changed after the send re-laid the head, and the send wrote the new layout's tail. */
            int resend = 0;
            size_t rewrote = 0;
            if (t.sent) {
                resend = kl_http_response_send(&t.res);
                kl_test_sleep_ms(1);
                rewrote = rc_peer_drain(&t);
            }
            int ok = rc == -1 && !diff && offered_kept && own_open && wrote == 0 &&
                     made == g_rc_made && begins == g_sink_begins &&
                     (!t.sent || (resend == 0 && rewrote == 0));
            if (!ok) {
                printf("  NOT REFUSED: %-42s %-22s rc %d, changed %s, offered fd kept %d, own fd "
                       "open %d, wrote %zu, codec %d, resend %d (+%zu bytes)\n",
                       g_state_names[st], g_call_names[call], rc, diff ? diff : "nothing",
                       offered_kept, own_open, wrote, g_rc_made - made, resend, rewrote);
                failures++;
            }
            if (offered >= 0 && t.res.file_fd != offered) (void)RC_CLOSE(offered);
            rc_teardown(&t);
        }
    }
    rc_files_remove();
    ASSERT_EQ(0, failures);
}

/* The control: before the head is committed every call is taken, and setters still replace one
 * another (the last body set is the one sent; headers accumulate). */
UTEST(response_commit, an_uncommitted_response_takes_every_call) {
    ASSERT_EQ(0, rc_files());
    int failures = 0;
    for (int call = 0; call < C_CALLS; call++) {
        Rc t;
        memset(&t, 0, sizeof t);
        t.a = kl_allocator_default();
        ASSERT_EQ(0, kl_test_socketpair(t.sv));
        ASSERT_EQ(0, kl_http_response_init(&t.res, &t.a));
        t.res.conn_fd = t.sv[1];
        t.own_fd = -1;
        int offered = -1;
        int rc = rc_call(&t.res, call, &offered);
        if (rc != 0) {
            printf("  refused before commitment: %s (rc %d)\n", g_call_names[call], rc);
            failures++;
        }
        /* A replacement after it, before commitment, is taken too (except after a begin). */
        if (call != C_BEGIN && call != C_SSE && call != C_CBEGIN && call != C_DRAIN) {
            kl_http_response_body_borrow(&t.res, "second", 6);
            if (t.res.body_len != 6 || t.res.body_mode != KL_HTTP_BODY_BUFFER) {
                printf("  no replacement after %s\n", g_call_names[call]);
                failures++;
            }
        }
        rc_teardown(&t);
    }
    rc_files_remove();
    ASSERT_EQ(0, failures);
}

/* ── Server: what the access log and the wire report ─────────────────────────────────────────── */
static KlHttpServer g_srv;
static KlPlatThread g_tid;
static int g_log_n, g_log_status;
static size_t g_log_bytes;

static void rc_access_log(const KlHttpRequest *req, int status, size_t bytes, double ms, void *ud) {
    (void)req; (void)ms; (void)ud;
    g_log_bytes = bytes;
    T_STORE(g_log_status, status);
    T_INC(g_log_n);
}

static void server_thread_fn(void *arg) { kl_http_server_run((KlHttpServer *)arg); }

static int srv_start(void (*routes)(KlHttpServer *)) {
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4, .access_log = rc_access_log };
    if (kl_http_server_init(&g_srv, &cfg) < 0) return -1;
    routes(&g_srv);
    T_STORE(g_log_n, 0);
    T_STORE(g_log_status, 0);
    kl_plat_thread_create(&g_tid, server_thread_fn, &g_srv);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&g_srv) == 0; i++) kl_test_sleep_ms(10);
    return kl_http_server_bound_port(&g_srv);
}

static void srv_stop(void) {
    kl_http_server_stop(&g_srv);
    kl_plat_thread_join(&g_tid);
    kl_http_server_free(&g_srv);
}

/* Every late call made on a committed response; each result is recorded (loop thread, read by the
 * test thread once the access log has fired). */
typedef struct {
    int done;
    int send_rc;           /* the handler's own send (readiness: 0; completion: refused, -1) */
    int status_rc;         /* the late kl_http_response_status */
    int status_after;      /* res->status after it */
    int header_rc, json_rc, error_rc, copy_rc, compress_rc, drain_rc, begin_rc;
    int borrow_kept, file_kept;   /* the late borrow / file changed nothing */
    int own_fd_open;       /* a file body's descriptor survived every refused setter */
    int offered_fd;        /* the descriptor offered to the late kl_http_response_file */
    size_t hdr_len_before, hdr_len_after;
} Late;
static Late g_late;

static void late_calls(KlHttpResponse *res, int own_fd) {
    Late *l = &g_late;
    l->hdr_len_before = res->hdr_len;
    const char *body = res->body;
    size_t body_len = res->body_len;
    int mode = (int)res->body_mode, fd = res->file_fd;
    l->status_rc = kl_http_response_status(res, 500);
    l->status_after = res->status;
    l->header_rc = kl_http_response_header(res, "X-Late", "1");
    l->json_rc = kl_http_response_json(res, 502, "{}", 2);
    l->error_rc = kl_http_response_error(res, 503, "late");
    l->copy_rc = kl_http_response_body_copy(res, "late", 4);
    l->compress_rc = kl_http_response_body_compress(res, &g_rc_ccfg, RC_BODY, sizeof RC_BODY - 1);
    kl_http_response_body_borrow(res, "late", 4);
    l->borrow_kept = res->body == body && res->body_len == body_len && (int)res->body_mode == mode;
    l->offered_fd = RC_OPEN(g_rc_offer);
    if (l->offered_fd >= 0) kl_http_response_file(res, l->offered_fd, sizeof RC_OFFER_BODY - 1);
    l->file_kept = res->file_fd == fd && (int)res->body_mode == mode;
    if (l->offered_fd >= 0 && res->file_fd != l->offered_fd) {
        (void)RC_CLOSE(l->offered_fd);       /* refused: still the caller's */
        l->offered_fd = -1;
    }
    KlAllocator a = kl_allocator_default();
    l->drain_rc = res->body_mode == KL_HTTP_BODY_STREAM ? kl_http_response_enable_drain(res, &a, 64)
                                                         : -1;
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    l->begin_rc = kl_http_response_begin_stream(res, 504, &w, &wc);
    l->own_fd_open = own_fd < 0 || rc_fd_is(own_fd, sizeof RC_FILE_BODY - 1);
    l->hdr_len_after = res->hdr_len;
}

/* A stream begun in the frame, then the late calls, then the body and the end. */
static void h_stream(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    if (kl_http_response_begin_stream(res, 200, &w, &wc) != 0) return;
    (void)w(wc, "abc", 3);
    late_calls(res, -1);
    (void)w(wc, "def", 3);
    (void)kl_http_response_end_stream(res);
    g_late.done = 1;
}

/* A readiness loop's handler that sends its own buffered response, then tries to change it. */
static void h_send(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    kl_http_response_body_borrow(res, "hello", 5);
    g_late.send_rc = kl_http_response_send(res);
    if (g_late.send_rc == 0) late_calls(res, -1);
    g_late.done = 1;
}

/* The same with a file body: the refused setters must not close its descriptor. */
static void h_send_file(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    int fd = RC_OPEN(g_rc_file);
    if (fd < 0) return;
    kl_http_response_file(res, fd, sizeof RC_FILE_BODY - 1);
    g_late.send_rc = kl_http_response_send(res);
    for (int i = 0; i < 100 && g_late.send_rc == 1; i++)
        g_late.send_rc = kl_http_response_send(res);
    if (g_late.send_rc == 0) late_calls(res, fd);
    g_late.done = 1;
}

/* A stream begun in the frame, finished through the suspension's token from a timer. */
static struct { KlAsyncOp op; KlAsyncToken tok; } g_sus;
static void sus_resume(KlAsyncOp *op, void *ud) { (void)op; (void)ud; }
static void sus_cancel(KlAsyncOp *op, void *ud) { (void)op; (void)ud; }
static void sus_tick(void *ud) {
    (void)ud;
    KlHttpConn *c = kl_async_conn(&g_srv, g_sus.tok);
    if (!c) { g_late.done = 1; return; }
    KlHttpResponse *res = kl_http_conn_response(c);
    late_calls(res, -1);
    (void)kl_http_response_stream_try_write(res, "def", 3);
    (void)kl_http_response_end_stream(res);
    (void)kl_async_complete(&g_srv, g_sus.tok);
    g_late.done = 1;
}
static void h_suspend(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    if (kl_http_response_begin_stream(res, 200, &w, &wc) != 0) return;
    (void)kl_http_response_stream_try_write(res, "abc", 3);
    memset(&g_sus, 0, sizeof g_sus);
    g_sus.op.on_resume = sus_resume;
    g_sus.op.on_cancel = sus_cancel;
    if (kl_async_suspend(&g_srv, kl_http_request_conn(req), &g_sus.op, &g_sus.tok) == 0)
        (void)kl_timer_add(kl_http_server_event_ctx(&g_srv), 5, sus_tick, NULL);
}

static void routes(KlHttpServer *s) {
    kl_http_server_route(s, "GET", "/stream", h_stream, NULL, NULL);
    kl_http_server_route(s, "HEAD", "/stream", h_stream, NULL, NULL);
    kl_http_server_route(s, "GET", "/send", h_send, NULL, NULL);
    kl_http_server_route(s, "GET", "/send-file", h_send_file, NULL, NULL);
    kl_http_server_route(s, "GET", "/suspend", h_suspend, NULL, NULL);
}

static KlSocketHandle cl_connect(int port) {
    KlSocketHandle fd = (KlSocketHandle)socket(AF_INET, SOCK_STREAM, 0);
    if (fd == KL_INVALID_SOCKET) return KL_INVALID_SOCKET;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
        kl_test_closesock(fd);
        return KL_INVALID_SOCKET;
    }
    return fd;
}

/* One request; everything the server sends within `ms` of the last byte (or until it closes). */
static size_t exchange(int port, const char *method, const char *path, char *out, size_t cap,
                       int ms) {
    size_t len = 0;
    out[0] = '\0';
    KlSocketHandle fd = cl_connect(port);
    if (fd == KL_INVALID_SOCKET) return 0;
    char rq[128];
    snprintf(rq, sizeof rq, "%s %s HTTP/1.1\r\nHost: x\r\n\r\n", method, path);
    (void)kl_test_sockwrite(fd, rq, strlen(rq));
    uint64_t last = kl_monotonic_ms();
    while (len + 1 < cap && kl_monotonic_ms() - last < (uint64_t)ms) {
        if (kl_test_poll1(fd, 0, 20) <= 0) continue;
        long n = kl_test_sockread(fd, out + len, cap - 1 - len);
        if (n <= 0) break;
        len += (size_t)n;
        out[len] = '\0';
        last = kl_monotonic_ms();
    }
    kl_test_closesock(fd);
    return len;
}

static int wait_log(void) {
    for (int i = 0; i < 300 && T_LOAD(g_log_n) == 0; i++) kl_test_sleep_ms(10);
    return T_LOAD(g_log_n);
}

/* The late calls on a committed response were all refused. */
static int late_refused(const Late *l, int stream) {
    return l->status_rc == -1 && l->status_after == 200 && l->header_rc == -1 &&
           l->json_rc == -1 && l->error_rc == -1 &&
           l->copy_rc == -1 && l->compress_rc == -1 && l->borrow_kept && l->file_kept &&
           l->offered_fd == -1 && l->begin_rc == -1 && (!stream || l->drain_rc == -1) &&
           l->own_fd_open && l->hdr_len_after == l->hdr_len_before;
}

static void late_print(const char *what, const Late *l, int logged, const char *wire) {
    printf("  %s: status %d (after: %d), header %d, json %d, error %d, copy %d, compress %d, "
           "borrow kept %d, file kept %d, drain %d, begin %d, own fd open %d, hdr %zu->%zu; logged "
           "%d status %d; wire starts \"%.12s\"\n", what, l->status_rc, l->status_after,
           l->header_rc, l->json_rc, l->error_rc, l->copy_rc, l->compress_rc, l->borrow_kept,
           l->file_kept, l->drain_rc, l->begin_rc, l->own_fd_open, l->hdr_len_before,
           l->hdr_len_after, logged, T_LOAD(g_log_status), wire);
}

static void stream_case(int *utest_result, const char *method, const char *path) {
    ASSERT_EQ(0, rc_files());
    memset(&g_late, 0, sizeof g_late);
    int port = srv_start(routes);
    ASSERT_GT(port, 0);
    static char wire[8192];
    size_t n = exchange(port, method, path, wire, sizeof wire, 300);
    int logged = wait_log();
    srv_stop();
    rc_files_remove();
    late_print(path, &g_late, logged, wire);
    ASSERT_TRUE(n > 0);
    ASSERT_TRUE(g_late.done);
    ASSERT_EQ(1, logged);
    ASSERT_EQ(200, T_LOAD(g_log_status));            /* what went out (before: 500) */
    ASSERT_TRUE(strncmp(wire, "HTTP/1.1 200 ", 13) == 0);
    ASSERT_TRUE(strstr(wire, "X-Late") == NULL);
    ASSERT_TRUE(late_refused(&g_late, 1));
    if (strcmp(method, "HEAD") != 0)
        ASSERT_TRUE(strstr(wire, "\r\n\r\n3\r\nabc\r\n3\r\ndef\r\n0\r\n\r\n") != NULL);
}

UTEST(response_commit, a_begun_stream_logs_the_status_it_sent) {
    stream_case(utest_result, "GET", "/stream");
}
UTEST(response_commit, a_begun_head_stream_logs_the_status_it_sent) {
    stream_case(utest_result, "HEAD", "/stream");
}
UTEST(response_commit, a_stream_finished_through_the_token_logs_the_status_it_sent) {
    stream_case(utest_result, "GET", "/suspend");
}

/* A handler's direct send (readiness) commits the response in the frame: one response on the
 * wire, exactly, and the access log says what it said. A completion loop refuses the send. */
static void send_case(int *utest_result, const char *path, const char *body) {
    ASSERT_EQ(0, rc_files());
    memset(&g_late, 0, sizeof g_late);
    int port = srv_start(routes);
    ASSERT_GT(port, 0);
    static char wire[8192];
    size_t n = exchange(port, "GET", path, wire, sizeof wire, 300);
    int logged = wait_log();
    srv_stop();
    rc_files_remove();
    late_print(path, &g_late, logged, wire);
    const char *he = strstr(wire, "\r\n\r\n");
    size_t head = he ? (size_t)(he + 4 - wire) : 0;
    printf("  wire: %zu bytes, one response is %zu (head %zu + body %zu)\n", n,
           head + strlen(body), head, strlen(body));
    ASSERT_TRUE(g_late.done);
    ASSERT_EQ(1, logged);
    ASSERT_TRUE(strncmp(wire, "HTTP/1.1 200 ", 13) == 0);
    ASSERT_EQ(200, T_LOAD(g_log_status));            /* before (readiness): 500 */
    if (g_late.send_rc == -1) {                       /* a completion loop: nothing committed */
        printf("  (completion loop: the direct send was refused; the server sent the response)\n");
        return;
    }
    ASSERT_EQ(0, g_late.send_rc);
    ASSERT_TRUE(late_refused(&g_late, 0));
    /* Exactly one response: its head, then Content-Length bytes, then nothing (before: the tail of
     * a head re-laid with the late status and header followed it). */
    ASSERT_TRUE(he != NULL);
    ASSERT_EQ(head + strlen(body), n);
    ASSERT_TRUE(memcmp(he + 4, body, strlen(body)) == 0);
    ASSERT_TRUE(strstr(wire, "X-Late") == NULL);
}

UTEST(response_commit, a_buffered_response_sent_by_its_handler_stays_as_sent) {
    send_case(utest_result, "/send", "hello");
}
UTEST(response_commit, a_file_response_sent_by_its_handler_keeps_its_descriptor) {
    send_case(utest_result, "/send-file", RC_FILE_BODY);
}

UTEST_MAIN();
