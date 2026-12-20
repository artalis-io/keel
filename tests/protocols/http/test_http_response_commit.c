/*
 * test_http_response_commit.c: a committed response refuses every call that would change it.
 *
 * A response is committed (kl_http_response_committed) once its head has been handed to an output:
 * any part of it written (a begun stream's: written or queued, also by a begin that then failed),
 * its head assembled for a send (kl_internal_http_response_build_iovec, the file head of a send), a stream
 * begun (HTTP/1.x chunked head written or queued, an HTTP/2 stream's HEADERS
 * submitted), or an HTTP/2 stream's buffered answer submitted. From then on
 * kl_http_response_status, kl_http_response_header, every body setter
 * (kl_http_response_body_borrow, _body_copy, _file, _json, _error, kl_http_response_body_compress),
 * kl_http_response_enable_drain and every begin (kl_http_response_begin_stream, kl_http_sse_begin,
 * kl_http_compress_stream_begin) are refused, and a refusal (1) mutates no state, (2) transfers no
 * ownership, (3) releases no resource and (4) does not disturb output already accepted.
 *
 * Covered:
 *   - unit: every committed state (a buffered, empty or file response sent, GET and HEAD; a
 *     buffered response partly sent; a begun, a HEAD, an ended and a failed stream; a stream over a
 *     sink, as HTTP/2's, and one aborted; a buffered, an empty and a file response, and a buffered and
 *     a file HEAD response, assembled for a completion send; a buffered and a file response whose
 *     send failed)
 *     against every mutating call. Each refusal property on its own: (1) the response byte for byte
 *     (the struct, its header, drain and owned-body bytes) and the predicate; (2) the descriptor a
 *     refused kl_http_response_file is offered stays the caller's, also after the response is
 *     freed, and no allocation is taken; (3) the response's own descriptor stays open, nothing is
 *     freed (a counting allocator), no codec is made; (4) the outbound buffer, the pending count and
 *     the sink are unchanged, and once the response is carried to its end the peer (and the sink)
 *     receive exactly what they receive without the call (a sent response's later send writes
 *     nothing; a completion send's bytes assemble again unchanged);
 *   - unit: the predicate is monotonic within one lifetime (after the end, a failed or aborted
 *     stream, a failed send), and a reset starts a fresh, mutable lifetime (0, and the setters are
 *     taken); after a free it answers 0 and the released response refuses;
 *   - unit: an uncommitted response takes every call (0 until a begin commits it), and setters still
 *     replace one another;
 *   - server (every loop): the access log reports the status that went out on a begun stream, in
 *     frame and through the suspension's token, GET and HEAD; a readiness loop's handler that sent
 *     its buffered or file response itself, then tried to change it, puts exactly one response on
 *     the wire and logs its status, and the file body's descriptor is not closed by the refused
 *     setters (a completion loop refuses the direct send, so nothing is committed in the frame); the
 *     next request on a kept-alive connection gets a fresh, mutable response.
 *
 *   - unit and server: a begin that fails is committed once any byte of its head may have left (cut
 *     off by the outbound bound, its status line included, by a transport failure; on TLS, a
 *     session that failed), every
 *     fallback setter is refused, and the peer gets only the partial head, then the close; one that
 *     fails with no byte out (an allocation, a socket that takes nothing) puts back its status and
 *     its headers (begin_stream's Transfer-Encoding, SSE's, compressed streaming's) and its outbound
 *     buffer, and its fallback is byte for byte the response sent without the begin; readiness,
 *     completion and TLS.
 *
 *   - unit: a buffered or file response whose send fails on its transport part way (a TLS session
 *     that fails, or whose WANT_WRITE spin gives up; a plaintext socket with no sendfile that fails
 *     in the body) is committed and failed for good: no later send writes to the session or socket,
 *     and a file body's progress counts exactly the bytes the transport took. A session that only
 *     blocks part way does not fail the response: a later send completes it.
 *
 * Not covered: a completion loop's committed buffered and file states are tested at unit level only
 * (a direct kl_internal_http_response_build_iovec call), never at server level after the driver has posted
 * the send, because that would need a hook into the completion driver.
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
#include "http_conn_internal.h"       /* white box: a response embedded in its connection */
#include "http_internal.h"            /* white box: conn_write / conn_write_all on a marked session */
#include <keel/tls.h>                 /* a bounded transport for a partly sent response */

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

/* ── A counting allocator: every allocation and release a call makes is seen ──────────────────── */
static long g_ca_mallocs, g_ca_reallocs, g_ca_frees;
static void *ca_malloc(void *ctx, size_t n) { (void)ctx; g_ca_mallocs++; return malloc(n); }
static void *ca_realloc(void *ctx, void *p, size_t o, size_t n) {
    (void)ctx; (void)o;
    g_ca_reallocs++;
    return realloc(p, n);
}
static void ca_free(void *ctx, void *p, size_t n) {
    (void)ctx; (void)n;
    if (p) g_ca_frees++;
    free(p);
}
static KlAllocator g_ca = { ca_malloc, ca_realloc, ca_free, NULL };

/* ── A stream sink standing in for an HTTP/2 stream's (no wire of its own); it keeps the bytes ─── */
static int g_sink_begins, g_sink_writes, g_sink_ends;
static char g_sink_buf[512];
static size_t g_sink_len;
static int sk_begin(void *ctx) { (void)ctx; g_sink_begins++; return 0; }
static int sk_write(void *ctx, const KlIoVec *iov, int n, size_t len, int bounded) {
    (void)ctx; (void)len; (void)bounded;
    g_sink_writes++;
    for (int i = 0; i < n; i++)
        for (size_t k = 0; k < iov[i].len && g_sink_len < sizeof g_sink_buf; k++)
            g_sink_buf[g_sink_len++] = ((const char *)iov[i].base)[k];
    return 0;
}
static int sk_end(void *ctx) { (void)ctx; g_sink_ends++; return 0; }
static size_t sk_pending(const void *ctx) { (void)ctx; return 0; }
static const KlHttpStreamSink g_rc_sink = { sk_begin, sk_write, sk_end, sk_pending, NULL, NULL };
/* The same with an abort op, as HTTP/2's: kl_http_response_stream_abort is accepted on it. */
static int g_sink_aborts;
static int sk_abort(void *ctx) { (void)ctx; g_sink_aborts++; return 0; }
static const KlHttpStreamSink g_rc_sink_ab = { sk_begin, sk_write, sk_end, sk_pending, sk_abort, NULL };

/* ── A transport that takes a bounded number of bytes, then blocks (WANT_WRITE) ─────────────────
 * A TLS write standing in for a socket that fills: it passes at most g_rc_budget bytes on to the
 * socket and answers 0 for the rest, so a buffered send stops part way (send_offset > 0). */
static size_t g_rc_budget;
static kl_ssize_t rc_tls_write(KlTls *tls, KlSocketHandle fd, const void *data, size_t n) {
    (void)tls;
    size_t k = n < g_rc_budget ? n : g_rc_budget;
    if (k == 0) return 0;
    long w = kl_test_sockwrite(fd, data, k);
    if (w <= 0) return -1;
    g_rc_budget -= (size_t)w;
    return (kl_ssize_t)w;
}
static KlTls g_rc_tls;

/* ── The calls ────────────────────────────────────────────────────────────────────────────────── */
enum { C_STATUS, C_HEADER, C_BORROW, C_EMPTY, C_COPY, C_FILE, C_JSON, C_ERROR, C_COMPRESS,
       C_DRAIN, C_BEGIN, C_SSE, C_CBEGIN, C_CALLS };
static const char *const g_call_names[C_CALLS] = {
    "status", "header", "body_borrow", "body_borrow (empty)", "body_copy", "file", "json", "error",
    "body_compress", "enable_drain", "begin_stream", "sse_begin", "compress_stream_begin" };

static const char RC_BODY[] = "a buffered body, long enough to halve";

/* Make call `call` on res. Returns its result; for a call that returns nothing (borrow, file), 0
 * when it took effect and -1 when it changed nothing. *offered receives the descriptor offered to
 * kl_http_response_file (C_FILE), else -1. */
static int rc_call(KlHttpResponse *res, int call, int *offered) {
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
    case C_DRAIN: return kl_http_response_enable_drain(res, &g_ca, 4096);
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

/* Everything a call could change: the whole response, the bytes its pointers reach, and what the
 * allocator, the codec factory and the sink saw. */
typedef struct {
    KlHttpResponse res;
    char hdr[1024], drain[4096], owned[256];
    size_t hdr_n, drain_n, owned_n, pending, sink_len;
    long mallocs, reallocs, frees;
    int made, sink_begins, sink_writes, sink_ends, committed;
} Snap;

static void snap_take(const KlHttpResponse *r, Snap *s) {
    memset(s, 0, sizeof *s);
    memcpy(&s->res, r, sizeof *r);
    s->hdr_n = r->hdr_buf && r->hdr_len <= sizeof s->hdr ? r->hdr_len : 0;
    if (s->hdr_n) memcpy(s->hdr, r->hdr_buf, s->hdr_n);
    s->drain_n = r->drain_enabled && r->drain.buf && r->drain.buf_len <= sizeof s->drain ?
                 r->drain.buf_len : 0;
    if (s->drain_n) memcpy(s->drain, r->drain.buf, s->drain_n);
    s->owned_n = r->body_owned && r->body_owned_size <= sizeof s->owned ? r->body_owned_size : 0;
    if (s->owned_n) memcpy(s->owned, r->body_owned, s->owned_n);
    s->pending = kl_http_response_stream_pending(r);
    s->sink_len = g_sink_len;
    s->mallocs = g_ca_mallocs;
    s->reallocs = g_ca_reallocs;
    s->frees = g_ca_frees;
    s->made = g_rc_made;
    s->sink_begins = g_sink_begins;
    s->sink_writes = g_sink_writes;
    s->sink_ends = g_sink_ends;
    s->committed = kl_http_response_committed(r);
}

/* Refusal property 1: no state of the response changed (every field, every byte it points at). */
static const char *snap_state_diff(const Snap *a, const Snap *b) {
    if (a->res.status != b->res.status) return "status";
    if (a->res.hdr_len != b->res.hdr_len || a->hdr_n != b->hdr_n ||
        memcmp(a->hdr, b->hdr, a->hdr_n) != 0) return "header bytes";
    if (a->res.body_mode != b->res.body_mode) return "body_mode";
    if (a->res.body != b->res.body || a->res.body_len != b->res.body_len) return "body";
    if (a->res.file_fd != b->res.file_fd) return "file_fd";
    if (a->owned_n != b->owned_n || memcmp(a->owned, b->owned, a->owned_n) != 0) return "owned bytes";
    if (memcmp(&a->res, &b->res, sizeof a->res) != 0) return "another field";
    if (a->committed != b->committed) return "commitment";
    return NULL;
}
/* Property 2: no ownership transferred (the offered descriptor, an allocation taken for a copy). */
/* Property 3: no resource released (the response's descriptor, an owned body, the header buffer). */
/* Property 4: accepted output not disturbed (the outbound buffer, the sink, the wire: checked by the
 * caller against a run without the call). */
static const char *snap_output_diff(const Snap *a, const Snap *b) {
    if (a->drain_n != b->drain_n || memcmp(a->drain, b->drain, a->drain_n) != 0) return "drain";
    if (a->pending != b->pending) return "pending";
    if (a->sink_len != b->sink_len || a->sink_begins != b->sink_begins ||
        a->sink_writes != b->sink_writes || a->sink_ends != b->sink_ends) return "sink";
    return NULL;
}

/* ── The committed states ─────────────────────────────────────────────────────────────────────── */
enum { ST_BUF_SENT, ST_BUF_HEAD_SENT, ST_EMPTY_SENT, ST_FILE_SENT, ST_FILE_HEAD_SENT, ST_STREAM,
       ST_STREAM_HEAD, ST_STREAM_ENDED, ST_STREAM_FAILED, ST_SINK_STREAM, ST_BUILT_BUF,
       ST_BUILT_EMPTY, ST_BUILT_FILE, ST_SEND_FAILED, ST_FILE_SEND_FAILED, ST_BUILT_HEAD_BUF,
       ST_BUILT_HEAD_FILE, ST_SINK_ABORTED, ST_BUF_PARTIAL, ST_STATES };
static const char *const g_state_names[ST_STATES] = {
    "buffered, sent", "buffered HEAD, sent", "empty, sent", "file, sent", "file HEAD, sent",
    "stream begun", "HEAD stream begun", "stream ended", "stream failed", "stream over a sink",
    "buffered, assembled for a completion send", "empty, assembled for a completion send",
    "file, assembled for a completion send", "buffered, its send failed",
    "file, its send failed", "buffered HEAD, assembled for a completion send",
    "file HEAD, assembled for a completion send", "stream over a sink, aborted",
    "buffered, partly sent" };

typedef struct {
    KlHttpResponse res;
    int sv[2];
    int own_fd;          /* the response's own file body, or -1 */
    int aux_fd;          /* a non-socket descriptor standing in for a failing transport, or -1 */
    int sent;            /* a send wrote the whole response: the continuation is a send */
    char built[512];     /* a completion send's bytes, as assembled at the commit */
    size_t built_n;
} Rc;

/* Everything the peer received so far. */
static size_t rc_peer_read(Rc *t, char *out, size_t cap) {
    size_t total = 0;
    while (total < cap && kl_test_poll1(t->sv[0], 0, 20) > 0) {
        long n = kl_test_sockread(t->sv[0], out + total, cap - total);
        if (n <= 0) break;
        total += (size_t)n;
    }
    return total;
}

/* The assembled bytes of a buffered head (and body), as a completion send would post them. */
static size_t rc_assemble(KlHttpResponse *r, char *out, size_t cap) {
    char cl[48];
    KlIoVec iov[7];
    size_t total = 0, n = 0;
    int cnt = kl_internal_http_response_build_iovec(r, iov, 7, cl, sizeof cl, &total);
    if (cnt < 0) return 0;
    for (int i = 0; i < cnt; i++)
        for (size_t k = 0; k < iov[i].len && n < cap; k++) out[n++] = ((const char *)iov[i].base)[k];
    return n;
}

/* Build state `st` on a fresh response bound to one end of a socket pair. 0, or -1. */
static int rc_setup(Rc *t, int st) {
    memset(t, 0, sizeof *t);
    t->own_fd = t->aux_fd = -1;
    g_sink_len = 0;
    if (kl_test_socketpair(t->sv) != 0) return -1;
    if (kl_http_response_init(&t->res, &g_ca) != 0) return -1;
    KlHttpResponse *r = &t->res;
    r->conn_fd = t->sv[1];
    if (kl_http_response_header(r, "X-Pre", "1") != 0) return -1;
    if (kl_http_response_committed(r)) return -1;            /* a fresh lifetime is mutable */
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
    case ST_STREAM_ENDED:
    case ST_STREAM_FAILED:
        if (kl_http_response_begin_stream(r, 201, &w, &wc) != 0) return -1;
        if (w(wc, "abc", 3) != 0) return -1;
        if (st == ST_STREAM_ENDED && kl_http_response_end_stream(r) != 0) return -1;
        if (st == ST_STREAM_FAILED && kl_http_response_stream_fail(r) != 0) return -1;
        break;
    case ST_SINK_ABORTED:
    case ST_SINK_STREAM:
        r->conn_fd = KL_INVALID_SOCKET;     /* as an HTTP/2 stream's: no HTTP/1.1 write target */
        r->stream_sink = st == ST_SINK_ABORTED ? &g_rc_sink_ab : &g_rc_sink;
        r->stream_sink_ctx = t;
        if (kl_http_response_begin_stream(r, 201, &w, &wc) != 0) return -1;
        if (w(wc, "abc", 3) != 0) return -1;
        if (st == ST_SINK_ABORTED && kl_http_response_stream_abort(r) != 0) return -1;
        break;
    case ST_BUF_PARTIAL:
        /* The transport takes the first 10 bytes of the head and then blocks: the send stops part
         * way, with send_offset short of the response. */
        memset(&g_rc_tls, 0, sizeof g_rc_tls);
        g_rc_tls.write = rc_tls_write;
        g_rc_budget = 10;
        r->tls = &g_rc_tls;
        kl_http_response_body_borrow(r, "hello", 5);
        if (kl_http_response_send(r) != 1 || r->send_offset != 10) return -1;
        break;
    case ST_BUILT_HEAD_BUF:
    case ST_BUILT_HEAD_FILE:
        r->head_request = 1;
        if (st == ST_BUILT_HEAD_BUF) {
            kl_http_response_body_borrow(r, "hello", 5);
        } else {
            t->own_fd = RC_OPEN(g_rc_file);
            if (t->own_fd < 0) return -1;
            kl_http_response_file(r, t->own_fd, sizeof RC_FILE_BODY - 1);
        }
        t->built_n = rc_assemble(r, t->built, sizeof t->built);
        if (t->built_n == 0) return -1;
        break;
    case ST_BUILT_FILE:
        t->own_fd = RC_OPEN(g_rc_file);
        if (t->own_fd < 0) return -1;
        kl_http_response_file(r, t->own_fd, sizeof RC_FILE_BODY - 1);
        /* fall through */
    case ST_BUILT_BUF:
    case ST_BUILT_EMPTY:
        if (st == ST_BUILT_BUF) kl_http_response_body_borrow(r, "hello", 5);
        /* What a completion loop's driver does before it posts the send (comp_send_response, the
         * TLS variant): assemble the head. Nothing is written here; the driver owns the bytes. */
        t->built_n = rc_assemble(r, t->built, sizeof t->built);
        if (t->built_n == 0) return -1;
        break;
    case ST_SEND_FAILED:
    case ST_FILE_SEND_FAILED:
        /* A transport that fails the first send: a descriptor that is not a socket. The head was
         * assembled for that send (a buffered one in kl_internal_http_response_build_iovec, a file one in
         * the send's file head), so the response is committed, and stays so. */
        t->aux_fd = RC_OPEN(g_rc_file);
        if (t->aux_fd < 0) return -1;
        r->conn_fd = (KlSocketHandle)t->aux_fd;
        if (st == ST_FILE_SEND_FAILED) {
            t->own_fd = RC_OPEN(g_rc_file);
            if (t->own_fd < 0) return -1;
            kl_http_response_file(r, t->own_fd, sizeof RC_FILE_BODY - 1);
        } else {
            kl_http_response_body_borrow(r, "hello", 5);
        }
        if (kl_http_response_send(r) != -1) return -1;
        break;
    default: return -1;
    }
    return kl_http_response_committed(r) ? 0 : -1;
}

/* Carry the response on to its end, as its driver would, and return 1 if that worked: a stream is
 * written and ended (the sink's likewise), a sent response is sent again (nothing is left), and a
 * completion send's bytes are assembled again and match those assembled at the commit. */
static int rc_continue(Rc *t, int st) {
    KlHttpResponse *r = &t->res;
    switch (st) {
    case ST_STREAM: case ST_STREAM_HEAD: case ST_SINK_STREAM:
        return kl_http_response_stream_try_write(r, "xyz", 3) == KL_HTTP_STREAM_ACCEPTED &&
               kl_http_response_end_stream(r) == 0;
    case ST_STREAM_ENDED: return kl_http_response_end_stream(r) == 0;      /* already ended */
    case ST_STREAM_FAILED: return kl_http_response_end_stream(r) == -1;    /* failed for good */
    case ST_SINK_ABORTED: return kl_http_response_end_stream(r) == -1;     /* aborted for good */
    case ST_BUF_PARTIAL: {                                  /* the transport frees up: the rest */
        int rc;
        g_rc_budget = 4096;
        do { rc = kl_http_response_send(r); } while (rc == 1 && g_rc_budget > 0);
        return rc == 0;
    }
    case ST_BUILT_BUF: case ST_BUILT_EMPTY: case ST_BUILT_FILE:
    case ST_BUILT_HEAD_BUF: case ST_BUILT_HEAD_FILE: {
        char again[512];
        size_t n = rc_assemble(r, again, sizeof again);
        return n == t->built_n && memcmp(again, t->built, n) == 0;
    }
    case ST_SEND_FAILED: case ST_FILE_SEND_FAILED: return 1;
    default: return !t->sent || kl_http_response_send(r) == 0;
    }
}

static void rc_teardown(Rc *t) {
    kl_http_response_free(&t->res);         /* closes the response's own file body, once */
    if (t->aux_fd >= 0) (void)RC_CLOSE(t->aux_fd);
    kl_test_closesock(t->sv[0]);
    kl_test_closesock(t->sv[1]);
}

/* The reference: what the peer and the sink receive for state `st` with no call made. */
static int rc_reference(int st, char *wire, size_t cap, size_t *wire_n, char *sink, size_t *sink_n) {
    Rc t;
    int ok = rc_setup(&t, st) == 0 && rc_continue(&t, st);
    *wire_n = rc_peer_read(&t, wire, cap);
    *sink_n = g_sink_len;
    memcpy(sink, g_sink_buf, g_sink_len);
    rc_teardown(&t);
    return ok ? 0 : -1;
}

/* Every committed state against every mutating call: refused (-1, or nothing changed for a call that
 * returns nothing), with each refusal property checked on its own:
 *   1. no state mutation (the response, byte for byte, and the predicate);
 *   2. no ownership transfer (the offered descriptor stays the caller's, also after the response is
 *      freed; no allocation taken);
 *   3. no resource release (the response's descriptor stays open; no free; no codec made);
 *   4. accepted output undisturbed (the outbound buffer and the sink as they were, and the peer
 *      receives exactly what it receives without the call once the response is carried to its end).
 * The predicate answers 1 from the commit, after the call and after the end (a failed send and a
 * failed stream included); a reset then starts a fresh, mutable lifetime. */
UTEST(response_commit, every_mutating_call_is_refused_on_every_committed_state) {
    ASSERT_EQ(0, rc_files());
    int failures = 0;
    for (int st = 0; st < ST_STATES; st++) {
        static char ref[8192], wire[8192];
        char ref_sink[512];
        size_t ref_n = 0, ref_sink_n = 0;
        if (rc_reference(st, ref, sizeof ref, &ref_n, ref_sink, &ref_sink_n) != 0) {
            printf("  reference failed: %s\n", g_state_names[st]);
            failures++;
            continue;
        }
        for (int call = 0; call < C_CALLS; call++) {
            Rc t;
            if (rc_setup(&t, st) != 0) {
                printf("  setup failed: %s\n", g_state_names[st]);
                failures++;
                rc_teardown(&t);
                continue;
            }
            Snap before, after;
            snap_take(&t.res, &before);
            int offered = -1;
            int rc = rc_call(&t.res, call, &offered);
            snap_take(&t.res, &after);
            const char *p1 = snap_state_diff(&before, &after);
            int offered_kept = offered < 0 || (t.res.file_fd != offered &&
                                               rc_fd_is(offered, sizeof RC_OFFER_BODY - 1));
            int p2 = offered_kept && after.mallocs == before.mallocs &&
                     after.reallocs == before.reallocs;
            int own_open = t.own_fd < 0 || rc_fd_is(t.own_fd, sizeof RC_FILE_BODY - 1);
            int p3 = own_open && after.frees == before.frees && after.made == before.made;
            const char *p4 = snap_output_diff(&before, &after);
            int cont = rc_continue(&t, st);
            size_t wire_n = rc_peer_read(&t, wire, sizeof wire);
            int p4_wire = cont && wire_n == ref_n && memcmp(wire, ref, ref_n) == 0 &&
                          g_sink_len == ref_sink_n && memcmp(g_sink_buf, ref_sink, ref_sink_n) == 0;
            int still = kl_http_response_committed(&t.res);
            rc_teardown(&t);
            if (offered >= 0 && !rc_fd_is(offered, sizeof RC_OFFER_BODY - 1)) p2 = 0;  /* freed with it */
            int ok = rc == -1 && !p1 && p2 && p3 && !p4 && p4_wire && still;
            if (!ok) {
                printf("  NOT REFUSED: %-42s %-22s rc %d; state %s; ownership %s; release %s; "
                       "output %s%s; committed after %d\n", g_state_names[st], g_call_names[call],
                       rc, p1 ? p1 : "ok", p2 ? "ok" : "TRANSFERRED", p3 ? "ok" : "RELEASED",
                       p4 ? p4 : "ok", p4_wire ? "" : " (wire differs)", still);
                failures++;
            }
            if (offered >= 0 && rc_fd_is(offered, sizeof RC_OFFER_BODY - 1)) (void)RC_CLOSE(offered);
        }
    }
    rc_files_remove();
    ASSERT_EQ(0, failures);
}

/* Monotonic within one lifetime, and a fresh lifetime after a reset: the predicate answers 1 from
 * the commit, after a further failure of the transmission (the stream failed, the head of a send
 * that failed), and 0 again only once kl_http_response_reset starts the next request's response,
 * which then takes the status, a header and a body (and a stream) as a new one does. */
UTEST(response_commit, a_reset_starts_a_fresh_mutable_lifetime) {
    ASSERT_EQ(0, rc_files());
    int failures = 0;
    for (int st = 0; st < ST_STATES; st++) {
        Rc t;
        int ok = rc_setup(&t, st) == 0;
        int committed = kl_http_response_committed(&t.res);
        (void)rc_continue(&t, st);
        if (st == ST_STREAM || st == ST_STREAM_HEAD) (void)kl_http_response_stream_fail(&t.res);
        int after_end = kl_http_response_committed(&t.res);
        (void)rc_peer_read(&t, (char[4096]){0}, 4096);
        kl_http_response_reset(&t.res);                  /* the next request on the connection */
        t.own_fd = -1;                                   /* the reset closed it */
        t.res.stream_sink = NULL;
        int fresh = kl_http_response_committed(&t.res);
        int status_rc = kl_http_response_status(&t.res, 201);
        int header_rc = kl_http_response_header(&t.res, "X-Next", "1");
        kl_http_response_body_borrow(&t.res, "next", 4);
        int body_ok = t.res.body_len == 4 && t.res.body_mode == KL_HTTP_BODY_BUFFER;
        int still_fresh = kl_http_response_committed(&t.res);
        rc_teardown(&t);
        /* A free ends the lifetime too: the released response answers 0 (and refuses every setter
         * for being released). */
        Rc u;
        int freed = rc_setup(&u, st) == 0 && kl_http_response_committed(&u.res) == 1;
        (void)rc_peer_read(&u, (char[4096]){0}, 4096);
        kl_http_response_free(&u.res);
        u.own_fd = -1;
        freed = freed && kl_http_response_committed(&u.res) == 0 &&
                kl_http_response_status(&u.res, 201) == -1;
        rc_teardown(&u);
        if (!(ok && committed == 1 && after_end == 1 && fresh == 0 && status_rc == 0 &&
              header_rc == 0 && body_ok && still_fresh == 0 && freed)) {
            printf("  %s: setup %d, committed %d, after the end %d, after reset %d, status %d, "
                   "header %d, body %d, before its send %d, after a free %d\n", g_state_names[st],
                   ok, committed, after_end, fresh, status_rc, header_rc, body_ok, still_fresh, freed);
            failures++;
        }
    }
    rc_files_remove();
    ASSERT_EQ(0, failures);
}

/* The control: before the head is committed every call is taken (the predicate stays 0 until a
 * begin commits the response), and setters still replace one another (the last body set is the one
 * sent; the header lines a setter derived go with its body). */
UTEST(response_commit, an_uncommitted_response_takes_every_call) {
    ASSERT_EQ(0, rc_files());
    int failures = 0;
    ASSERT_EQ(0, kl_http_response_committed(NULL));
    for (int call = 0; call < C_CALLS; call++) {
        Rc t;
        memset(&t, 0, sizeof t);
        ASSERT_EQ(0, kl_test_socketpair(t.sv));
        ASSERT_EQ(0, kl_http_response_init(&t.res, &g_ca));
        t.res.conn_fd = t.sv[1];
        t.own_fd = t.aux_fd = -1;
        int offered = -1;
        int rc = rc_call(&t.res, call, &offered);
        int begin = call == C_BEGIN || call == C_SSE || call == C_CBEGIN;
        if (rc != 0 || kl_http_response_committed(&t.res) != begin) {
            printf("  before commitment: %s rc %d, committed %d\n", g_call_names[call], rc,
                   kl_http_response_committed(&t.res));
            failures++;
        }
        /* A replacement after it, before commitment, is taken too (except after a begin). */
        if (!begin && call != C_DRAIN) {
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
static int g_log_n, g_log_status, g_log_outcome;
static size_t g_log_bytes;

static void rc_access_log(const KlHttpRequest *req, int status, KlHttpAccessOutcome outcome,
                          size_t bytes, double ms, void *ud) {
    (void)req; (void)ms; (void)ud;
    g_log_bytes = bytes;
    T_STORE(g_log_outcome, (int)outcome);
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
    T_STORE(g_log_outcome, -1);
    kl_internal_plat_thread_create(&g_tid, server_thread_fn, &g_srv);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&g_srv) == 0; i++) kl_test_sleep_ms(10);
    return kl_http_server_bound_port(&g_srv);
}

static void srv_stop(void) {
    kl_http_server_stop(&g_srv);
    kl_internal_plat_thread_join(&g_tid);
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
    int committed_before, committed_after;   /* kl_http_response_committed around the late calls */
} Late;
static Late g_late;

static void late_calls(KlHttpResponse *res, int own_fd) {
    Late *l = &g_late;
    l->committed_before = kl_http_response_committed(res);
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
    l->committed_after = kl_http_response_committed(res);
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

/* The next request on a kept-alive connection: its response is a fresh lifetime. */
static int g_fresh_committed = -1, g_fresh_status_rc = -9, g_fresh_header_rc = -9;
static void h_fresh(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    g_fresh_committed = kl_http_response_committed(res);
    g_fresh_status_rc = kl_http_response_status(res, 201);
    g_fresh_header_rc = kl_http_response_header(res, "X-Fresh", "1");
    kl_http_response_body_borrow(res, "fresh", 5);
}

static void routes(KlHttpServer *s) {
    kl_http_server_route(s, "GET", "/fresh", h_fresh, NULL, NULL);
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
           l->own_fd_open && l->hdr_len_after == l->hdr_len_before && l->committed_before == 1 &&
           l->committed_after == 1;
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
    ASSERT_EQ((int)KL_HTTP_ACCESS_COMPLETED, T_LOAD(g_log_outcome));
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
    ASSERT_EQ((int)KL_HTTP_ACCESS_COMPLETED, T_LOAD(g_log_outcome));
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

/* A committed, ended stream, then the next request on the same connection: the response is reset
 * for it (a fresh lifetime), so the predicate answers 0 and the status, a header and a body are
 * taken; the second response says 201 with its header. */
UTEST(response_commit, the_next_request_on_a_kept_alive_connection_gets_a_fresh_response) {
    ASSERT_EQ(0, rc_files());
    memset(&g_late, 0, sizeof g_late);
    g_fresh_committed = -1;
    g_fresh_status_rc = g_fresh_header_rc = -9;
    int port = srv_start(routes);
    ASSERT_GT(port, 0);
    static char wire[8192];
    size_t len = 0;
    KlSocketHandle fd = cl_connect(port);
    ASSERT_TRUE(fd != KL_INVALID_SOCKET);
    /* One request at a time: Keel does not pipeline (a request sent with another ends the
     * connection after the first). */
    const char *rqs[2] = { "GET /stream HTTP/1.1\r\nHost: x\r\n\r\n",
                           "GET /fresh HTTP/1.1\r\nHost: x\r\n\r\n" };
    const char *ends[2] = { "0\r\n\r\n", "\r\n\r\nfresh" };
    for (int i = 0; i < 2; i++) {
        (void)kl_test_sockwrite(fd, rqs[i], strlen(rqs[i]));
        uint64_t start = kl_monotonic_ms();
        while (len + 1 < sizeof wire && kl_monotonic_ms() - start < 3000 &&
               !strstr(i ? (strstr(wire, "HTTP/1.1 201 ") ? strstr(wire, "HTTP/1.1 201 ") : "") : wire,
                       ends[i])) {
            if (kl_test_poll1(fd, 0, 20) <= 0) continue;
            long n = kl_test_sockread(fd, wire + len, sizeof wire - 1 - len);
            if (n <= 0) break;
            len += (size_t)n;
            wire[len] = '\0';
        }
    }
    kl_test_closesock(fd);
    srv_stop();
    rc_files_remove();
    printf("  fresh: committed %d, status %d, header %d; wire %zu bytes\n", g_fresh_committed,
           g_fresh_status_rc, g_fresh_header_rc, len);
    ASSERT_TRUE(late_refused(&g_late, 1));            /* the first response: committed, refused */
    ASSERT_EQ(0, g_fresh_committed);
    ASSERT_EQ(0, g_fresh_status_rc);
    ASSERT_EQ(0, g_fresh_header_rc);
    const char *second = strstr(wire, "HTTP/1.1 201 ");
    ASSERT_TRUE(second != NULL);
    ASSERT_TRUE(strstr(second, "\r\nX-Fresh: 1\r\n") != NULL);
    ASSERT_TRUE(strstr(second, "\r\n\r\nfresh") != NULL);
}

/* ── A begin that fails: committed once any byte of its head left, else as if never called ─────
 * A begin writes its head as it is called. If it fails after part of the head left (written, or kept
 * in the outbound buffer to be written; on TLS, once the session was written to), the response is
 * committed and failed: every fallback setter is refused and only the partial head reaches the
 * peer. If nothing left, the status and every header the begin (or SSE, or compressed streaming)
 * added are put back, and a fallback body goes out exactly as it does without the begin. */

/* An allocator that fails every request while g_fa_fail is set, and every request above
 * g_fa_over bytes while that is non-zero. */
static int g_fa_fail;
static size_t g_fa_over;
static int fa_refuse(size_t n) { return T_LOAD(g_fa_fail) || (g_fa_over && n > g_fa_over); }
static void *fa_malloc(void *ctx, size_t n) { (void)ctx; return fa_refuse(n) ? NULL : malloc(n); }
static void *fa_realloc(void *ctx, void *p, size_t o, size_t n) {
    (void)ctx; (void)o;
    return fa_refuse(n) ? NULL : realloc(p, n);
}
static void fa_free(void *ctx, void *p, size_t n) { (void)ctx; (void)n; free(p); }
static KlAllocator g_fa = { fa_malloc, fa_realloc, fa_free, NULL };

/* Every fallback a handler could set after a failed begin, on a committed response: each refused,
 * nothing changed, and the descriptor offered to kl_http_response_file still the caller's. */
static int bf_fallback_refused(KlHttpResponse *r) {
    size_t hdr = r->hdr_len;
    int st = r->status, mode = (int)r->body_mode;
    int ok = kl_http_response_status(r, 503) == -1 &&
             kl_http_response_header(r, "X-Fallback", "1") == -1 &&
             kl_http_response_error(r, 503, "fallback") == -1 &&
             kl_http_response_json(r, 503, "{}", 2) == -1 &&
             kl_http_response_body_copy(r, "fallback", 8) == -1;
    kl_http_response_body_borrow(r, "fallback", 8);
    int fd = RC_OPEN(g_rc_offer);
    if (fd < 0) return 0;
    kl_http_response_file(r, fd, sizeof RC_OFFER_BODY - 1);
    int kept = r->file_fd != fd && rc_fd_is(fd, sizeof RC_OFFER_BODY - 1);
    (void)RC_CLOSE(fd);
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    ok = ok && kl_http_response_begin_stream(r, 503, &w, &wc) == -1 && w == NULL;
    return ok && kept && r->hdr_len == hdr && r->status == st && (int)r->body_mode == mode &&
           r->body == NULL && kl_http_response_committed(r) == 1;
}

/* A response bound to the write end of a fresh socket pair, with an allocator. */
static int bf_open(Rc *t, KlAllocator *a) {
    memset(t, 0, sizeof *t);
    t->own_fd = t->aux_fd = -1;
    if (kl_test_socketpair(t->sv) != 0) return -1;
    if (kl_http_response_init(&t->res, a) != 0) return -1;
    t->res.conn_fd = (KlSocketHandle)t->sv[1];
    return 0;
}

/* Read everything the peer gets until the writer's end is closed (bounded by cap; counts past it). */
static size_t bf_read_all(int fd, char *out, size_t cap, size_t *total) {
    size_t n = 0;
    *total = 0;
    char tmp[65536];
    for (;;) {
        if (kl_test_poll1((KlSocketHandle)fd, 0, 2000) <= 0) break;
        long k = kl_test_sockread((KlSocketHandle)fd, tmp, sizeof tmp);
        if (k <= 0) break;
        for (long i = 0; i < k && n < cap; i++) out[n++] = tmp[i];
        *total += (size_t)k;
    }
    return n;
}

/* Send a response in full (the socket drains into the peer as it goes), then read what arrived. */
static size_t bf_send_and_read(Rc *t, char *out, size_t cap) {
    size_t n = 0, total = 0;
    int rc = 1;
    for (int i = 0; i < 2000 && rc == 1; i++) {
        rc = kl_http_response_send(&t->res);
        char tmp[4096];
        while (kl_test_poll1((KlSocketHandle)t->sv[0], 0, 0) > 0) {
            long k = kl_test_sockread((KlSocketHandle)t->sv[0], tmp, sizeof tmp);
            if (k <= 0) break;
            for (long j = 0; j < k && n < cap; j++) out[n++] = tmp[j];
        }
    }
    kl_test_closesock((KlSocketHandle)t->sv[1]);
    t->sv[1] = -1;
    n += bf_read_all(t->sv[0], out + n, cap - n, &total);
    return rc == 0 ? n : 0;
}

/* The same response (same headers) answered by the fallback, with no begin ever made: the bytes a
 * no-byte failure's fallback must reproduce exactly. */
static size_t bf_reference(void (*headers)(KlHttpResponse *), char *out, size_t cap) {
    Rc t;
    if (bf_open(&t, &g_ca) != 0) return 0;
    headers(&t.res);
    size_t n = 0;
    if (kl_http_response_error(&t.res, 503, "fallback") == 0) n = bf_send_and_read(&t, out, cap);
    kl_http_response_free(&t.res);
    kl_test_closesock((KlSocketHandle)t.sv[0]);
    return n;
}

static void bf_close(Rc *t) {
    kl_http_response_free(&t->res);
    if (t->sv[1] >= 0) kl_test_closesock((KlSocketHandle)t->sv[1]);
    kl_test_closesock((KlSocketHandle)t->sv[0]);
}

/* Fill the write end until it would block: a begin's first write then takes nothing. Returns how
 * many bytes are queued for the peer. */
static size_t bf_fill(Rc *t) {
    (void)kl_test_set_nonblock((KlSocketHandle)t->sv[1]);
    static char junk[65536];
    memset(junk, 'j', sizeof junk);
    size_t total = 0;
    for (int i = 0; i < 100000; i++) {
        long k = kl_test_sockwrite((KlSocketHandle)t->sv[1], junk, sizeof junk);
        if (k <= 0) {
            if (kl_test_sockwrite((KlSocketHandle)t->sv[1], junk, 1) <= 0) break;
            total += 1;
            continue;
        }
        total += (size_t)k;
    }
    return total;
}

/* Read and discard exactly n bytes from the peer. */
static int bf_skip(Rc *t, size_t n) {
    char tmp[65536];
    while (n > 0) {
        if (kl_test_poll1((KlSocketHandle)t->sv[0], 0, 2000) <= 0) return -1;
        long k = kl_test_sockread((KlSocketHandle)t->sv[0], tmp, n < sizeof tmp ? n : sizeof tmp);
        if (k <= 0) return -1;
        n -= (size_t)k;
    }
    return 0;
}

static void bf_hdr_plain(KlHttpResponse *r) { (void)kl_http_response_header(r, "X-Pre", "1"); }

/* Pad the header block to exactly its capacity: the next header must grow it (an allocation). */
static void bf_hdr_full(KlHttpResponse *r) {
    (void)kl_http_response_header(r, "X-Pre", "1");
    while (r->hdr_cap - r->hdr_len < 10) (void)kl_http_response_header(r, "X-F", "1");
    size_t v = r->hdr_cap - r->hdr_len - 9;           /* "X-Pad: " + value + CRLF */
    char *pad = malloc(v + 1);
    if (!pad) return;
    memset(pad, 'p', v);
    pad[v] = '\0';
    (void)kl_http_response_header(r, "X-Pad", pad);
    free(pad);
}

/* A large header: more than the socket pair takes, so a begin's head goes out in part. */
#define BF_BIG (8u << 20)
static void bf_hdr_big(KlHttpResponse *r) {
    char *v = malloc(BF_BIG + 1);
    if (!v) return;
    memset(v, 'v', BF_BIG);
    v[BF_BIG] = '\0';
    (void)kl_http_response_header(r, "X-Big", v);
    free(v);
}

/* The bytes the peer got are the start of the begun head (its status line, then the big header's
 * value) and nothing else: one head, cut off inside X-Big, no fallback after it. */
static int bf_wire_is_partial_head(const char *w, size_t n, size_t total) {
    static const char lead[] = "HTTP/1.1 200 OK\r\nX-Big: ";
    if (n < sizeof lead - 1 || memcmp(w, lead, sizeof lead - 1) != 0) return 0;
    for (size_t i = sizeof lead - 1; i < n; i++)
        if (w[i] != 'v') return 0;
    return total < BF_BIG;
}

UTEST(begin_fail, a_head_cut_off_by_the_outbound_bound_commits_the_response) {
    ASSERT_EQ(0, rc_files());
    Rc t;
    ASSERT_EQ(0, bf_open(&t, &g_ca));
    bf_hdr_big(&t.res);
    ASSERT_EQ((size_t)BF_BIG + 9, t.res.hdr_len);
    (void)kl_test_set_nonblock((KlSocketHandle)t.sv[1]);
    t.res.stream_capacity = 64;                       /* the remainder cannot be kept */
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    int rc = kl_http_response_begin_stream(&t.res, 200, &w, &wc);
    printf("  bound: begin %d, committed %d, headers_sent %d, head_committed %d, stream_error %d\n",
           rc, kl_http_response_committed(&t.res), t.res.headers_sent, t.res.head_committed,
           t.res.stream_error);
#ifdef _WIN32
    /* A Windows loopback pair may take the whole 8 MiB in one non-blocking send: then the head is
     * out in full and the begin succeeds, which is not this case. The partial path is still run
     * on this platform by the TLS cases below, whose transport stops where they say. */
    if (rc == 0) {
        printf("  bound: the transport took the whole head; the partial case is not reached here\n");
        ASSERT_EQ(1, kl_http_response_committed(&t.res));
        ASSERT_EQ(0, t.res.stream_error);
        bf_close(&t);
        rc_files_remove();
        return;
    }
#endif
    ASSERT_EQ(-1, rc);
    ASSERT_EQ(1, kl_http_response_committed(&t.res));
    ASSERT_EQ(1, t.res.headers_sent);
    ASSERT_EQ(1, t.res.head_committed);
    ASSERT_EQ(1, t.res.stream_error);
    ASSERT_TRUE(bf_fallback_refused(&t.res));
    ASSERT_EQ(-1, kl_http_response_send(&t.res));     /* nothing more of it goes out */
    ASSERT_EQ(-1, kl_http_response_end_stream(&t.res));
    kl_test_closesock((KlSocketHandle)t.sv[1]);       /* the connection closes */
    t.sv[1] = -1;
    static char wire[1 << 16];
    size_t total = 0;
    size_t n = bf_read_all(t.sv[0], wire, sizeof wire, &total);
    printf("  bound: peer got %zu bytes\n", total);
    ASSERT_TRUE(bf_wire_is_partial_head(wire, n, total));
    bf_close(&t);
    rc_files_remove();
}

/* A TLS transport standing in for the socket: it takes g_bf_budget bytes, then blocks (0) or fails
 * (-1), recording what it took. */
static char g_bf_wire[4096];
static size_t g_bf_wn, g_bf_budget;
static int g_bf_then_fail, g_bf_tls_calls;
static kl_ssize_t bf_tls_write(KlTls *tls, KlSocketHandle fd, const void *d, size_t n) {
    (void)tls; (void)fd;
    g_bf_tls_calls++;
    if (g_bf_budget == 0) return g_bf_then_fail ? -1 : 0;
    size_t k = n < g_bf_budget ? n : g_bf_budget;
    if (k > sizeof g_bf_wire - g_bf_wn) k = sizeof g_bf_wire - g_bf_wn;
    memcpy(g_bf_wire + g_bf_wn, d, k);
    g_bf_wn += k;
    g_bf_budget -= k;
    return (kl_ssize_t)k;
}

static void bf_tls_case(int *utest_result, size_t budget, int then_fail, size_t capacity) {
    ASSERT_EQ(0, rc_files());
    static KlTls tls;
    memset(&tls, 0, sizeof tls);
    tls.write = bf_tls_write;
    g_bf_wn = 0;
    g_bf_budget = budget;
    g_bf_then_fail = then_fail;
    g_bf_tls_calls = 0;
    KlHttpResponse r;
    ASSERT_EQ(0, kl_http_response_init(&r, &g_ca));
    r.tls = &tls;
    r.stream_capacity = capacity;
    char v[201];
    memset(v, 'v', 200);
    v[200] = '\0';
    ASSERT_EQ(0, kl_http_response_header(&r, "X-Big", v));
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    int rc = kl_http_response_begin_stream(&r, 200, &w, &wc);
    size_t on_wire = g_bf_wn;
    printf("  tls (budget %zu, %s, capacity %zu): begin %d, on wire %zu, committed %d\n", budget,
           then_fail ? "then fails" : "then blocks", capacity, rc, on_wire,
           kl_http_response_committed(&r));
    ASSERT_EQ(-1, rc);
    ASSERT_EQ(1, kl_http_response_committed(&r));
    ASSERT_EQ(1, r.stream_error);
    ASSERT_TRUE(bf_fallback_refused(&r));
    g_bf_budget = sizeof g_bf_wire;                   /* the transport would take anything now */
    ASSERT_EQ(-1, kl_http_response_send(&r));
    ASSERT_EQ(on_wire, g_bf_wn);                      /* nothing followed the partial head */
    ASSERT_TRUE(on_wire < 17 || memcmp(g_bf_wire, "HTTP/1.1 200 OK\r\n", 17) == 0);
    kl_http_response_free(&r);
    rc_files_remove();
}

/* The status line itself goes out in part: a drain the caller enabled, whose writer takes 10 bytes,
 * cannot keep the other 7 under its bound of 4. The 10 bytes count (the failing segment's own
 * share): committed, the fallback refused. No socket is written, so every platform runs it. */
static size_t g_bf_room;
static kl_ssize_t bf_ten_write(const char *d, size_t n, void *ctx) {
    (void)ctx;
    size_t k = n < g_bf_room ? n : g_bf_room;
    if (k > sizeof g_bf_wire - g_bf_wn) k = sizeof g_bf_wire - g_bf_wn;
    memcpy(g_bf_wire + g_bf_wn, d, k);
    g_bf_wn += k;
    g_bf_room -= k;
    return (kl_ssize_t)k;
}
UTEST(begin_fail, a_status_line_cut_off_by_a_callers_bound_commits_the_response) {
    ASSERT_EQ(0, rc_files());
    Rc t;
    ASSERT_EQ(0, bf_open(&t, &g_ca));                 /* a write target the begin accepts */
    kl_drain_init(&t.res.drain, bf_ten_write, NULL, &g_ca);
    kl_drain_set_max_size(&t.res.drain, 4);
    t.res.drain_enabled = 1;
    g_bf_wn = 0;
    g_bf_room = 10;
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    int rc = kl_http_response_begin_stream(&t.res, 200, &w, &wc);
    printf("  caller's bound: begin %d, on wire %zu, committed %d\n", rc, g_bf_wn,
           kl_http_response_committed(&t.res));
    ASSERT_EQ(-1, rc);
    ASSERT_EQ((size_t)10, g_bf_wn);
    ASSERT_TRUE(memcmp(g_bf_wire, "HTTP/1.1 2", 10) == 0);
    ASSERT_EQ(1, kl_http_response_committed(&t.res));
    ASSERT_EQ(1, t.res.stream_error);
    ASSERT_TRUE(bf_fallback_refused(&t.res));
    ASSERT_EQ((size_t)10, g_bf_wn);                   /* nothing more went out */
    bf_close(&t);
    rc_files_remove();
}

UTEST(begin_fail, tls_a_head_cut_off_by_the_outbound_bound_commits_the_response) {
    bf_tls_case(utest_result, 100, 0, 64);
}
UTEST(begin_fail, tls_a_head_cut_off_by_a_transport_failure_commits_the_response) {
    bf_tls_case(utest_result, 100, 1, 0);
}
/* A TLS session that failed on the first byte of the head: its state is unknown (a record may be
 * partly out), so the response is not offered for a fallback either. */
UTEST(begin_fail, tls_a_session_that_failed_on_the_head_commits_the_response) {
    bf_tls_case(utest_result, 0, 1, 0);
}

/* The same TLS rule on the begin's path without an outbound buffer: a response with no allocator
 * cannot enable its drain, so the head goes straight to the session (stream_writev_sent). A session
 * that failed on the first byte of the head leaves its state unknown: committed and failed, the
 * fallback refused, although no byte was counted as sent. No server connection takes this path (its
 * response always has the connection's allocator); a standalone response reaches it. */
UTEST(begin_fail, tls_without_an_outbound_buffer_a_session_that_failed_commits_the_response) {
    ASSERT_EQ(0, rc_files());
    static KlTls tls;
    memset(&tls, 0, sizeof tls);
    tls.write = bf_tls_write;
    g_bf_wn = 0;
    g_bf_budget = 0;
    g_bf_then_fail = 1;
    g_bf_tls_calls = 0;
    KlHttpResponse r;
    ASSERT_EQ(0, kl_http_response_init(&r, &g_ca));
    r.tls = &tls;
    r.alloc = NULL;                                    /* no drain: the direct write path */
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    int rc = kl_http_response_begin_stream(&r, 200, &w, &wc);
    int drain = r.drain_enabled, committed = kl_http_response_committed(&r), failed = r.stream_error;
    int tls_calls = g_bf_tls_calls;
    r.alloc = &g_ca;
    int refused = bf_fallback_refused(&r);
    r.tls = NULL;
    kl_http_response_free(&r);
    rc_files_remove();
    ASSERT_EQ(-1, rc);
    ASSERT_EQ(0, drain);
    ASSERT_GE(tls_calls, 1);                           /* the head's write was started */
    ASSERT_EQ((size_t)0, g_bf_wn);
    ASSERT_EQ(1, committed);                           /* was 0: offered for a fallback */
    ASSERT_EQ(1, failed);
    ASSERT_TRUE(refused);
}

/* ── A buffered or file response whose TLS send fails part way ──────────────────────────────────
 * kl_http_response_send over a TLS session that fails (-1), or whose WANT_WRITE spin gives up, part
 * way through a buffered or file response. The session's state is unknown from then on: a record may
 * be partly out, and a fatal error means no more application data may be written to it. A partly
 * sent response is not a delivered one, so the response is failed (stream_error, as a failed begin
 * is) and no later send writes to that session again: not a handler's direct send followed by the
 * server driver's, not a retry on a later writable event. Here the transport is made to take bytes
 * again after the failure, as a session that does not latch its error would: a later send must
 * still fail and write nothing (before: it wrote the rest, or the whole response again, and
 * reported the response sent). */
enum { SF_BUFFER, SF_FILE };
static size_t sf_file_head_len(void) {           /* the head a file response's send writes */
    KlHttpResponse r;
    if (kl_http_response_init(&r, &g_ca) < 0) return 0;
    int fd = RC_OPEN(g_rc_file);
    if (fd < 0) { kl_http_response_free(&r); return 0; }
    kl_http_response_file(&r, fd, sizeof RC_FILE_BODY - 1);
    char cl[48];
    KlIoVec iov[7];
    size_t total = 0;
    if (kl_internal_http_response_build_iovec(&r, iov, 7, cl, sizeof cl, &total) < 0) total = 0;
    kl_http_response_free(&r);
    return total;
}
static void sf_tls_case(int *utest_result, int mode, size_t budget, int then_fail) {
    ASSERT_EQ(0, rc_files());
    static KlTls tls;
    memset(&tls, 0, sizeof tls);
    tls.write = bf_tls_write;
    g_bf_wn = 0;
    g_bf_budget = budget;
    g_bf_then_fail = then_fail;
    g_bf_tls_calls = 0;
    KlHttpResponse r;
    ASSERT_EQ(0, kl_http_response_init(&r, &g_ca));
    r.tls = &tls;
    if (mode == SF_FILE) {
        int fd = RC_OPEN(g_rc_file);
        ASSERT_TRUE(fd >= 0);
        kl_http_response_file(&r, fd, sizeof RC_FILE_BODY - 1);
    } else {
        ASSERT_EQ(0, kl_http_response_body_copy(&r, RC_BODY, sizeof RC_BODY - 1));
    }
    int rc, sends = 0;
    do { rc = kl_http_response_send(&r); } while (rc == 1 && ++sends < 64);   /* event ticks */
    size_t on_wire = g_bf_wn;
    int failed = r.stream_error, committed = kl_http_response_committed(&r);
    int calls = g_bf_tls_calls;
    g_bf_budget = sizeof g_bf_wire;                   /* the session would take anything now */
    int later = kl_http_response_send(&r);           /* a later send: driver, writable event */
    size_t later_wn = g_bf_wn;
    int later_calls = g_bf_tls_calls - calls;
    printf("  tls %s (budget %zu, %s): send %d, on wire %zu, committed %d, failed %d; "
           "later send %d, %d session writes, on wire %zu\n",
           mode == SF_FILE ? "file" : "buffered", budget, then_fail ? "then fails" : "then blocks",
           rc, on_wire, committed, failed, later, later_calls, later_wn);
    kl_http_response_free(&r);
    rc_files_remove();
    ASSERT_EQ(-1, rc);
    ASSERT_EQ(1, committed);
    ASSERT_EQ(1, failed);                             /* was 0: not failed */
    ASSERT_EQ(-1, later);                             /* was 0 or 1: sent on a failed session */
    ASSERT_EQ(0, later_calls);                        /* was >= 1: the failed session written */
    ASSERT_EQ(on_wire, later_wn);                     /* nothing followed the failure */
}

UTEST(send_fail, tls_a_buffered_response_cut_off_by_a_session_failure_is_failed) {
    sf_tls_case(utest_result, SF_BUFFER, 20, 1);     /* the status line and 3 header bytes */
}
UTEST(send_fail, tls_a_buffered_response_whose_session_failed_on_the_head_is_failed) {
    sf_tls_case(utest_result, SF_BUFFER, 0, 1);
}
UTEST(send_fail, tls_a_file_head_whose_session_failed_on_its_first_byte_is_failed) {
    sf_tls_case(utest_result, SF_FILE, 0, 1);
}
UTEST(send_fail, tls_a_file_head_whose_want_write_spin_gave_up_is_failed) {
    sf_tls_case(utest_result, SF_FILE, 0, 0);        /* nothing counted: a record may be partly out */
}
UTEST(send_fail, tls_a_file_body_cut_off_by_a_session_failure_is_failed) {
    ASSERT_EQ(0, rc_files());
    size_t head = sf_file_head_len();
    ASSERT_GT(head, (size_t)0);
    sf_tls_case(utest_result, SF_FILE, head + 5, 1);  /* the head and 5 body bytes, then -1 */
}

/* The file body's progress after a failure counts what the transport accepted, no more and no less:
 * file_offset is the body bytes the session (or socket) took before it failed, so nothing is read
 * again and resent behind them. Over TLS (the session takes the head and 5 body bytes, then fails),
 * and over a plaintext provider with no sendfile (the pread fallback: the socket takes the head and 5
 * body bytes, then fails for good), where a provider whose failure is not sticky would otherwise
 * take a later send's re-read of the chunk: the 5 bytes on the wire twice. */
static char g_sp_wire[4096];
static size_t g_sp_wn, g_sp_budget;
static int g_sp_calls;
static KlIoStatus g_sp_last;
static kl_ssize_t sp_send(void *ctx, KlSocketHandle fd, const void *d, size_t n) {
    (void)ctx; (void)fd;
    g_sp_calls++;
    if (g_sp_budget == 0) { g_sp_last = KL_IO_FATAL; return -1; }
    size_t k = n < g_sp_budget ? n : g_sp_budget;
    if (k > sizeof g_sp_wire - g_sp_wn) k = sizeof g_sp_wire - g_sp_wn;
    memcpy(g_sp_wire + g_sp_wn, d, k);
    g_sp_wn += k;
    g_sp_budget -= k;
    return (kl_ssize_t)k;
}
static KlIoStatus sp_io_status(void *ctx) { (void)ctx; return g_sp_last; }
static const KlSocketOps g_sp_ops = { .send = sp_send, .io_status = sp_io_status, .name = "no-sendfile" };

UTEST(send_fail, a_file_body_cut_off_counts_what_the_transport_took) {
    ASSERT_EQ(0, rc_files());
    size_t head = sf_file_head_len();
    ASSERT_GT(head, (size_t)0);
    for (int plain = 0; plain < 2; plain++) {
        static KlTls tls;
        memset(&tls, 0, sizeof tls);
        tls.write = bf_tls_write;
        KlSocketProvider prov = { .ops = &g_sp_ops, .context = NULL };
        KlEventCtx ev;
        memset(&ev, 0, sizeof ev);
        ev.sockets = &prov;
        g_bf_wn = g_sp_wn = 0;
        g_bf_budget = g_sp_budget = head + 5;
        g_bf_then_fail = 1;
        g_bf_tls_calls = g_sp_calls = 0;
        KlHttpResponse r;
        ASSERT_EQ(0, kl_http_response_init(&r, &g_ca));
        if (plain) {
            r.conn_fd = (KlSocketHandle)1;            /* the provider ignores it */
            r.ctx = &ev;
        } else {
            r.tls = &tls;
        }
        int fd = RC_OPEN(g_rc_file);
        ASSERT_TRUE(fd >= 0);
        kl_http_response_file(&r, fd, sizeof RC_FILE_BODY - 1);
        int rc, sends = 0;
        do { rc = kl_http_response_send(&r); } while (rc == 1 && ++sends < 64);
        size_t on_wire = plain ? g_sp_wn : g_bf_wn;
        uint64_t off = r.file_offset;
        int failed = r.stream_error, calls = plain ? g_sp_calls : g_bf_tls_calls;
        g_bf_budget = g_sp_budget = sizeof g_sp_wire;  /* the transport would take anything now */
        int later = kl_http_response_send(&r);
        int later_calls = (plain ? g_sp_calls : g_bf_tls_calls) - calls;
        size_t later_wn = plain ? g_sp_wn : g_bf_wn;
        printf("  %s file body: send %d, on wire %zu (head %zu), file_offset %llu, failed %d; "
               "later send %d, %d writes, on wire %zu\n", plain ? "plaintext (pread)" : "tls", rc,
               on_wire, head, (unsigned long long)off, failed, later, later_calls, later_wn);
        kl_http_response_free(&r);
        ASSERT_EQ(-1, rc);
        ASSERT_EQ(head + 5, on_wire);
        ASSERT_EQ((uint64_t)5, off);                  /* was 0: the 5 accepted bytes not counted */
        ASSERT_EQ(1, failed);
        ASSERT_EQ(-1, later);
        ASSERT_EQ(0, later_calls);
        ASSERT_EQ(on_wire, later_wn);                 /* was head + 10: the 5 bytes again */
    }
    rc_files_remove();
}

/* The plaintext sendfile branch: the head goes out through the provider's send, then its sendfile
 * fails for good (KL_IO_FATAL) after moving 5 bytes of the body. The response is failed as every
 * other file body branch fails it: no later send calls the provider again. Before: the send
 * returned -1 and left the response unfailed, so a later send went back to sendfile. */
static int g_sp_sendfiles;
static kl_ssize_t sp_sendfile(void *ctx, KlSocketHandle out_fd, int in_fd, uint64_t *offset,
                              size_t count) {
    (void)ctx; (void)out_fd; (void)in_fd; (void)count;
    if (g_sp_sendfiles++ == 0) { *offset += 5; return 5; }
    g_sp_last = KL_IO_FATAL;
    return -1;
}
static const KlSocketOps g_spf_ops = { .send = sp_send, .io_status = sp_io_status,
                                       .sendfile = sp_sendfile, .name = "sendfile-fails" };

UTEST(send_fail, a_plaintext_sendfile_body_that_fails_is_failed) {
    ASSERT_EQ(0, rc_files());
    KlSocketProvider prov = { .ops = &g_spf_ops, .context = NULL };
    KlEventCtx ev;
    memset(&ev, 0, sizeof ev);
    ev.sockets = &prov;
    g_sp_wn = 0;
    g_sp_budget = sizeof g_sp_wire;
    g_sp_calls = g_sp_sendfiles = 0;
    KlHttpResponse r;
    ASSERT_EQ(0, kl_http_response_init(&r, &g_ca));
    r.conn_fd = (KlSocketHandle)1;
    r.ctx = &ev;
    int fd = RC_OPEN(g_rc_file);
    ASSERT_TRUE(fd >= 0);
    kl_http_response_file(&r, fd, sizeof RC_FILE_BODY - 1);
    int rc, sends = 0;
    do { rc = kl_http_response_send(&r); } while (rc == 1 && ++sends < 64);
    int failed = r.stream_error, calls = g_sp_calls + g_sp_sendfiles;
    uint64_t off = r.file_offset;
    int later = kl_http_response_send(&r);
    int later_calls = g_sp_calls + g_sp_sendfiles - calls;
    printf("  plaintext sendfile body: send %d, file_offset %llu, failed %d; later send %d, %d calls\n",
           rc, (unsigned long long)off, failed, later, later_calls);
    kl_http_response_free(&r);
    rc_files_remove();
    ASSERT_EQ(-1, rc);
    ASSERT_EQ((uint64_t)5, off);
    ASSERT_EQ(1, failed);                             /* was 0 */
    ASSERT_EQ(-1, later);
    ASSERT_EQ(0, later_calls);                        /* was 1: sendfile again */
}

/* White box: the stream paths that write to the session directly mark the connection too. A server
 * connection's stream always runs through its outbound buffer (kl_http_response_begin_stream enables
 * it whenever the response has an allocator, and the drain writer marks the connection), so the
 * direct paths run only for a response with no outbound buffer. Here one is embedded in a
 * KlHttpConn, as a pooled connection's is (stream_inflight), with its allocator cleared so no
 * buffer is enabled: a begin whose head fails, a chunk that fails and an end that fails each fail
 * the response and mark the connection (kl_internal_http_conn_res_tls_failed: tls_failed, close_notify
 * recorded as sent and abandoned). */
enum { IM_BEGIN, IM_CHUNK, IM_END };
static void im_case(int *utest_result, int which) {
    static KlTls tls;
    memset(&tls, 0, sizeof tls);
    tls.write = bf_tls_write;
    KlHttpConn *c = calloc(1, sizeof *c);
    ASSERT_TRUE(c != NULL);
    ASSERT_EQ(0, kl_http_response_init(&c->res, &g_ca));
    c->tls = &tls;
    c->res.tls = &tls;
    c->res.stream_inflight = 1;                       /* the connection's own response */
    KlAllocator *alloc = c->res.alloc;
    c->res.alloc = NULL;                              /* no outbound buffer: the direct paths */
    g_bf_wn = 0;
    g_bf_budget = which == IM_BEGIN ? 0 : sizeof g_bf_wire;
    g_bf_then_fail = 1;
    g_bf_tls_calls = 0;
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    int rb = kl_http_response_begin_stream(&c->res, 200, &w, &wc);
    int rw = 0, re = 0;
    if (which == IM_CHUNK) {
        g_bf_budget = 0;                              /* the session fails from here */
        rw = w ? w(wc, "chunk", 5) : -2;
    } else if (which == IM_END) {
        rw = w ? w(wc, "chunk", 5) : -2;
        g_bf_budget = 0;
        re = kl_http_response_end_stream(&c->res);
    }
    int failed = c->res.stream_error, marked = c->tls_failed;
    int notify_skipped = c->tls_shutdown_sent && c->tls_shutdown_abandoned;
    printf("  direct %s: begin %d, write %d, end %d; failed %d, connection marked %d, close_notify "
           "skipped %d\n", which == IM_BEGIN ? "begin" : which == IM_CHUNK ? "chunk" : "end",
           rb, rw, re, failed, marked, notify_skipped);
    c->res.alloc = alloc;
    c->res.stream_inflight = 0;
    kl_http_response_free(&c->res);
    free(c);
    ASSERT_EQ(which == IM_BEGIN ? -1 : 0, rb);
    if (which == IM_CHUNK) ASSERT_EQ(-1, rw);
    if (which == IM_END) { ASSERT_EQ(0, rw); ASSERT_EQ(-1, re); }
    ASSERT_EQ(1, failed);
    ASSERT_EQ(1, marked);                             /* was 0 with the path's mark dropped */
    ASSERT_EQ(1, notify_skipped);
}
UTEST(send_fail, tls_a_direct_begin_that_fails_marks_its_connection) { im_case(utest_result, IM_BEGIN); }
UTEST(send_fail, tls_a_direct_chunk_that_fails_marks_its_connection) { im_case(utest_result, IM_CHUNK); }
UTEST(send_fail, tls_a_direct_end_that_fails_marks_its_connection) { im_case(utest_result, IM_END); }

/* White box: the connection-level writes. conn_write (a WebSocket or HTTP/2 frame, a rejection
 * answer) refuses a session the connection marked failed without calling it, and conn_write_all that
 * gives up a refused (WANT_WRITE) readiness write marks the session, as a record of those bytes may
 * be left partly out. */
static int g_cw_calls;
static kl_ssize_t cw_write(KlTls *tls, KlSocketHandle fd, const void *d, size_t n) {
    (void)tls; (void)fd; (void)d; (void)n;
    g_cw_calls++;
    return 0;                                         /* WANT_WRITE, always */
}
UTEST(send_fail, tls_conn_write_refuses_a_marked_session_and_a_given_up_write_marks_it) {
    static KlTls tls;
    memset(&tls, 0, sizeof tls);
    tls.write = cw_write;
    KlHttpConn *c = calloc(1, sizeof *c);
    ASSERT_TRUE(c != NULL);
    c->tls = &tls;
    g_cw_calls = 0;
    int spun = conn_write_all(c, "x", 1);              /* never taken: given up */
    int calls = g_cw_calls, marked = c->tls_failed;
    g_cw_calls = 0;
    kl_ssize_t after = conn_write(c, "y", 1);          /* the marked session */
    int after_calls = g_cw_calls;
    printf("  conn_write_all gave up %d after %d writes, marked %d; conn_write then %zd, %d writes\n",
           spun, calls, marked, (ssize_t)after, after_calls);
    free(c);
    ASSERT_EQ(-1, spun);
    ASSERT_GT(calls, 1);
    ASSERT_EQ(1, marked);                             /* was 0: the spin gave up unmarked */
    ASSERT_EQ(-1, (int)after);
    ASSERT_EQ(0, after_calls);                        /* was 1: the failed session written */
}

/* The other side of the contract: a TLS session that only defers (WANT_WRITE, 0) part way through a
 * buffered response does not fail it. The session takes exactly the status line (the first segment,
 * 17 bytes), so the next send's write is answered 0 at a segment boundary: the send yields (1) with
 * nothing taken, nothing is marked, and a later send with room resumes at send_offset and completes
 * it (0), every byte once. */
UTEST(send_fail, tls_a_buffered_response_whose_session_blocks_part_way_resumes) {
    static KlTls tls;
    memset(&tls, 0, sizeof tls);
    tls.write = bf_tls_write;
    g_bf_wn = 0;
    g_bf_budget = 17;                                 /* "HTTP/1.1 200 OK\r\n", the first segment */
    g_bf_then_fail = 0;                               /* then blocks: WANT_WRITE */
    g_bf_tls_calls = 0;
    KlHttpResponse r;
    ASSERT_EQ(0, kl_http_response_init(&r, &g_ca));
    r.tls = &tls;
    ASSERT_EQ(0, kl_http_response_body_copy(&r, RC_BODY, sizeof RC_BODY - 1));
    int first = kl_http_response_send(&r);           /* takes the status line, 17 */
    int calls1 = g_bf_tls_calls;
    size_t wn1 = g_bf_wn;
    int second = kl_http_response_send(&r);          /* the session answers 0: WANT_WRITE */
    int blocked_write = g_bf_tls_calls == calls1 + 1 && g_bf_wn == wn1;
    int failed = r.stream_error;
    g_bf_budget = sizeof g_bf_wire;
    int rc, sends = 0;
    do { rc = kl_http_response_send(&r); } while (rc == 1 && ++sends < 64);
    char cl[48];
    KlIoVec iov[7];
    size_t total = 0;
    ASSERT_GT(kl_internal_http_response_build_iovec(&r, iov, 7, cl, sizeof cl, &total), 0);
    printf("  tls blocks part way: %d then %d (failed %d), then %d; on wire %zu of %zu\n", first,
           second, failed, rc, g_bf_wn, total);
    int whole = g_bf_wn == total && memcmp(g_bf_wire + g_bf_wn - (sizeof RC_BODY - 1), RC_BODY,
                                           sizeof RC_BODY - 1) == 0;
    kl_http_response_free(&r);
    ASSERT_EQ(1, first);
    ASSERT_EQ((size_t)17, wn1);
    ASSERT_TRUE(blocked_write);                       /* the session was asked and took nothing */
    ASSERT_EQ(1, second);                             /* yields: not -1 */
    ASSERT_EQ(0, failed);
    ASSERT_EQ(0, rc);
    ASSERT_TRUE(whole);
}

/* A begin with no write target at all (a response bound to no socket, TLS session or stream sink):
 * a failed begin with nothing out, not a refusal. Its status and headers are unchanged, nothing is
 * committed, and a fallback body is accepted; only its body mode is a stream whose head never went
 * out, so a second begin is refused. (On an HTTP/2 stream whose session has no streaming ops that
 * body mode is what answers 500.) */
UTEST(begin_fail, a_begin_with_no_write_target_fails_with_nothing_out) {
    KlHttpResponse r;
    ASSERT_EQ(0, kl_http_response_init(&r, &g_ca));
    r.conn_fd = KL_INVALID_SOCKET;                    /* bound to nothing (init leaves 0) */
    ASSERT_EQ(0, kl_http_response_status(&r, 201));
    ASSERT_EQ(0, kl_http_response_header(&r, "X-A", "one"));
    size_t hdr = r.hdr_len;
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    int rc = kl_http_response_begin_stream(&r, 206, &w, &wc);
    int status = r.status, mode = (int)r.body_mode, committed = kl_http_response_committed(&r);
    size_t hdr_after = r.hdr_len;
    int failed = r.stream_error;
    int again = kl_http_response_begin_stream(&r, 206, &w, &wc);
    int fallback = kl_http_response_body_copy(&r, "fallback", 8);
    int mode_after = (int)r.body_mode;
    kl_http_response_free(&r);
    ASSERT_EQ(-1, rc);
    ASSERT_TRUE(w == NULL && wc == NULL);
    ASSERT_EQ(201, status);
    ASSERT_EQ(hdr, hdr_after);
    ASSERT_EQ(0, committed);
    ASSERT_EQ(0, failed);
    ASSERT_EQ((int)KL_HTTP_BODY_STREAM, mode);         /* the one difference from a refusal */
    ASSERT_EQ(-1, again);
    ASSERT_EQ(0, fallback);
    ASSERT_EQ((int)KL_HTTP_BODY_BUFFER, mode_after);
}

/* The begin's own allocation fails before any byte left (the Transfer-Encoding header cannot grow
 * the header block): nothing changed, and the fallback is exactly the reference response. */
UTEST(begin_fail, an_allocation_failure_before_the_head_leaves_the_response_as_it_was) {
    ASSERT_EQ(0, rc_files());
    Rc t;
    ASSERT_EQ(0, bf_open(&t, &g_fa));
    bf_hdr_full(&t.res);
    ASSERT_EQ(t.res.hdr_cap, t.res.hdr_len);
    size_t hdr = t.res.hdr_len;
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    T_STORE(g_fa_fail, 1);
    int rc = kl_http_response_begin_stream(&t.res, 201, &w, &wc);
    T_STORE(g_fa_fail, 0);
    printf("  alloc: begin %d, committed %d, status %d, hdr %zu->%zu, stream_error %d, drain %d\n",
           rc, kl_http_response_committed(&t.res), t.res.status, hdr, t.res.hdr_len,
           t.res.stream_error, t.res.drain_enabled);
    ASSERT_EQ(-1, rc);
    ASSERT_EQ(0, kl_http_response_committed(&t.res));
    ASSERT_EQ(200, t.res.status);
    ASSERT_EQ(hdr, t.res.hdr_len);
    ASSERT_EQ(0, t.res.stream_error);
    ASSERT_EQ(0, t.res.drain_enabled);
    ASSERT_TRUE(w == NULL);
    ASSERT_EQ(0, kl_http_response_error(&t.res, 503, "fallback"));
    static char wire[4096], ref[4096];
    size_t n = bf_send_and_read(&t, wire, sizeof wire);
    size_t rn = bf_reference(bf_hdr_full, ref, sizeof ref);
    ASSERT_TRUE(n > 0);
    ASSERT_EQ(rn, n);
    ASSERT_TRUE(memcmp(wire, ref, n) == 0);
    bf_close(&t);
    rc_files_remove();
}

/* The socket takes nothing and the outbound buffer cannot be allocated: the begin fails with no
 * byte of its head out. Before, the fallback carried the begin's Transfer-Encoding: chunked. */
typedef enum { BF_BEGIN, BF_SSE, BF_COMPRESS } BfKind;
static int bf_begin(KlHttpResponse *r, BfKind k) {
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    KlHttpSse sse;
    KlHttpCompressStream cs;
    switch (k) {
    case BF_BEGIN: return kl_http_response_begin_stream(r, 201, &w, &wc);
    case BF_SSE: return kl_http_sse_begin(r, &sse);
    case BF_COMPRESS: return kl_http_compress_stream_begin(r, &g_rc_ccfg, 201, &cs);
    }
    return 0;
}
/* Every field of two drains equal (not memcmp: padding is not part of the value). */
static int bf_drain_same(const KlDrain *a, const KlDrain *b) {
    return a->write_fn == b->write_fn && a->write_ctx == b->write_ctx &&
           a->on_drain == b->on_drain && a->drain_ctx == b->drain_ctx && a->alloc == b->alloc &&
           a->buf == b->buf && a->buf_len == b->buf_len && a->buf_cap == b->buf_cap &&
           a->max_size == b->max_size && a->error == b->error && a->prealloc == b->prealloc &&
           a->low_water == b->low_water && a->on_writable == b->on_writable &&
           a->writable_ctx == b->writable_ctx;
}
static void bf_nobyte_case(int *utest_result, BfKind k) {
    ASSERT_EQ(0, rc_files());
    Rc t;
    ASSERT_EQ(0, bf_open(&t, &g_fa));
    bf_hdr_plain(&t.res);
    size_t hdr = t.res.hdr_len;
    size_t queued = bf_fill(&t);
    KlDrain drain_before = t.res.drain;
    T_STORE(g_fa_fail, 1);
    int rc = bf_begin(&t.res, k);
    T_STORE(g_fa_fail, 0);
    printf("  no byte (%d): begin %d, committed %d, status %d, hdr %zu->%zu, stream_error %d, "
           "drain %d, queued %zu\n", (int)k, rc, kl_http_response_committed(&t.res), t.res.status,
           hdr, t.res.hdr_len, t.res.stream_error, t.res.drain_enabled, queued);
    ASSERT_EQ(-1, rc);
    ASSERT_EQ(0, kl_http_response_committed(&t.res));
    ASSERT_EQ(200, t.res.status);
    ASSERT_EQ(hdr, t.res.hdr_len);                    /* no Transfer-Encoding, SSE or codec header */
    ASSERT_EQ(0, t.res.stream_error);
    ASSERT_EQ(0, t.res.drain_enabled);
    ASSERT_TRUE(bf_drain_same(&t.res.drain, &drain_before));
    ASSERT_EQ(0, kl_http_response_error(&t.res, 503, "fallback"));
    ASSERT_EQ(0, bf_skip(&t, queued));                /* the filler, then only the fallback */
    static char wire[4096], ref[4096];
    size_t n = bf_send_and_read(&t, wire, sizeof wire);
    size_t rn = bf_reference(bf_hdr_plain, ref, sizeof ref);
    wire[n < sizeof wire ? n : sizeof wire - 1] = '\0';
    ASSERT_TRUE(n > 0);
    ASSERT_TRUE(strstr(wire, "Transfer-Encoding") == NULL);
    ASSERT_EQ(rn, n);
    ASSERT_TRUE(memcmp(wire, ref, n) == 0);
    bf_close(&t);
    rc_files_remove();
}
UTEST(begin_fail, no_byte_out_begin_stream_takes_back_its_header_and_status) {
    bf_nobyte_case(utest_result, BF_BEGIN);
}
UTEST(begin_fail, no_byte_out_sse_takes_back_its_headers) {
    bf_nobyte_case(utest_result, BF_SSE);
}
UTEST(begin_fail, no_byte_out_compressed_stream_takes_back_its_headers) {
    bf_nobyte_case(utest_result, BF_COMPRESS);
}

/* Server (every loop): the handler's begin fails with part of its head out, then it tries a
 * fallback. The readiness loop writes the head inline and the outbound bound refuses the rest; a
 * completion loop queues the status line and the queue cannot take the 8 MiB header (the allocator
 * refuses it). Either way the response is committed, the fallback refused, and the peer gets at most
 * the one partial head, then the close. A second handler fails with no byte out (its header block
 * cannot grow) and answers with the fallback, which arrives whole and alone. A third fails the same
 * way and sets no fallback: nothing was committed, so the connection closes with no answer.
 * The access log: the partial head is committed, so it is logged once, FAILED; the fallback once,
 * COMPLETED, with its own status; the bare failed begin not at all (3.x logged it with the status
 * the begin had been given, which never went out). */
static struct { int done, rc, committed, refused, fb_rc; } g_bfs;
static void h_bf_partial(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    bf_hdr_big(res);
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    g_fa_over = 4u << 20;
    g_bfs.rc = kl_http_response_begin_stream(res, 200, &w, &wc);
    g_fa_over = 0;
    g_bfs.committed = kl_http_response_committed(res);
    g_bfs.refused = g_bfs.rc == -1 && bf_fallback_refused(res);
    if (g_bfs.rc == 0) (void)kl_http_response_end_stream(res);
    T_STORE(g_bfs.done, 1);
}
static void h_bf_nobyte(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    bf_hdr_full(res);
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    T_STORE(g_fa_fail, 1);
    g_bfs.rc = kl_http_response_begin_stream(res, 200, &w, &wc);
    T_STORE(g_fa_fail, 0);
    g_bfs.committed = kl_http_response_committed(res);
    g_bfs.fb_rc = kl_http_response_error(res, 503, "fallback");
    T_STORE(g_bfs.done, 1);
}
static void h_bf_bare(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    bf_hdr_full(res);
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    T_STORE(g_fa_fail, 1);
    g_bfs.rc = kl_http_response_begin_stream(res, 200, &w, &wc);
    T_STORE(g_fa_fail, 0);
    g_bfs.committed = kl_http_response_committed(res);
    T_STORE(g_bfs.done, 1);
}
static void bf_routes(KlHttpServer *s) {
    kl_http_server_route(s, "GET", "/partial", h_bf_partial, NULL, NULL);
    kl_http_server_route(s, "GET", "/nobyte", h_bf_nobyte, NULL, NULL);
    kl_http_server_route(s, "GET", "/bare", h_bf_bare, NULL, NULL);
}
static int bf_srv_start(void) {
    KlHttpServerConfig cfg = { .port = 0, .max_connections = 4, .alloc = &g_fa,
                               .access_log = rc_access_log };
    T_STORE(g_log_n, 0);
    T_STORE(g_log_status, 0);
    T_STORE(g_log_outcome, -1);
    if (kl_http_server_init(&g_srv, &cfg) < 0) return -1;
    bf_routes(&g_srv);
    kl_internal_plat_thread_create(&g_tid, server_thread_fn, &g_srv);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&g_srv) == 0; i++) kl_test_sleep_ms(10);
    return kl_http_server_bound_port(&g_srv);
}
/* One request; then, once the handler has run, everything until the server closes (or 3 s). */
static size_t bf_exchange(int port, const char *path, char *out, size_t cap, size_t *total,
                          int *closed) {
    *total = 0;
    *closed = 0;
    KlSocketHandle fd = cl_connect(port);
    if (fd == KL_INVALID_SOCKET) return 0;
    char rq[128];
    snprintf(rq, sizeof rq, "GET %s HTTP/1.1\r\nHost: x\r\n\r\n", path);
    (void)kl_test_sockwrite(fd, rq, strlen(rq));
    for (int i = 0; i < 300 && !T_LOAD(g_bfs.done); i++) kl_test_sleep_ms(10);
    size_t n = 0;
    char tmp[65536];
    uint64_t start = kl_monotonic_ms();
    while (kl_monotonic_ms() - start < 3000) {
        if (kl_test_poll1(fd, 0, 50) <= 0) continue;
        long k = kl_test_sockread(fd, tmp, sizeof tmp);
        if (k <= 0) { *closed = 1; break; }
        for (long j = 0; j < k && n + 1 < cap; j++) out[n++] = tmp[j];
        *total += (size_t)k;
    }
    out[n] = '\0';
    kl_test_closesock(fd);
    return n;
}

UTEST(begin_fail, server_a_partial_head_is_committed_and_closed_on_every_loop) {
    ASSERT_EQ(0, rc_files());
    memset(&g_bfs, 0, sizeof g_bfs);
    int port = bf_srv_start();
    ASSERT_GT(port, 0);
    static char wire[1 << 16];
    size_t total = 0;
    int closed = 0;
    size_t n = bf_exchange(port, "/partial", wire, sizeof wire, &total, &closed);
    srv_stop();
    rc_files_remove();
    printf("  server partial: begin %d, committed %d, fallback refused %d; peer got %zu bytes, "
           "closed %d\n", g_bfs.rc, g_bfs.committed, g_bfs.refused, total, closed);
    ASSERT_TRUE(T_LOAD(g_bfs.done));
#ifdef _WIN32
    /* A Windows readiness loop's socket may take the whole 8 MiB head in one send: then the begin
     * succeeds and the stream ends normally, one head on the wire (the completion loop still fails
     * the begin through its queue's allocation). */
    if (g_bfs.rc == 0) {
        printf("  server partial: the transport took the whole head; the partial case is not "
               "reached here\n");
        ASSERT_EQ(1, g_bfs.committed);
        ASSERT_TRUE(n >= 17 && memcmp(wire, "HTTP/1.1 200 OK\r\n", 17) == 0);
        ASSERT_TRUE(total > BF_BIG);
        ASSERT_EQ(1, T_LOAD(g_log_n));
        ASSERT_EQ((int)KL_HTTP_ACCESS_COMPLETED, T_LOAD(g_log_outcome));
        return;
    }
#endif
    ASSERT_EQ(-1, g_bfs.rc);
    ASSERT_EQ(1, g_bfs.committed);
    ASSERT_EQ(1, g_bfs.refused);
    ASSERT_EQ(1, closed);
    /* At most the status line (a completion loop may drop what it queued at the close), or the
     * partial head; never a second head or the fallback. */
    ASSERT_TRUE(n == 0 || bf_wire_is_partial_head(wire, n, total) ||
                (n == 17 && memcmp(wire, "HTTP/1.1 200 OK\r\n", 17) == 0));
    printf("  access log: %d entr%s, status %d, outcome %d\n", T_LOAD(g_log_n),
           T_LOAD(g_log_n) == 1 ? "y" : "ies", T_LOAD(g_log_status), T_LOAD(g_log_outcome));
    ASSERT_EQ(1, T_LOAD(g_log_n));                    /* committed: logged once, */
    ASSERT_EQ(200, T_LOAD(g_log_status));
    ASSERT_EQ((int)KL_HTTP_ACCESS_FAILED, T_LOAD(g_log_outcome));   /* as FAILED */
}

UTEST(begin_fail, server_a_begin_with_no_byte_out_sends_the_fallback_on_every_loop) {
    ASSERT_EQ(0, rc_files());
    memset(&g_bfs, 0, sizeof g_bfs);
    int port = bf_srv_start();
    ASSERT_GT(port, 0);
    static char wire[8192];
    size_t total = 0;
    int closed = 0;
    size_t n = bf_exchange(port, "/nobyte", wire, sizeof wire, &total, &closed);
    srv_stop();
    rc_files_remove();
    printf("  server no byte: begin %d, committed %d, fallback %d; peer got %zu bytes\n", g_bfs.rc,
           g_bfs.committed, g_bfs.fb_rc, n);
    ASSERT_TRUE(T_LOAD(g_bfs.done));
    ASSERT_EQ(-1, g_bfs.rc);
    ASSERT_EQ(0, g_bfs.committed);
    ASSERT_EQ(0, g_bfs.fb_rc);
    ASSERT_TRUE(strncmp(wire, "HTTP/1.1 503 ", 13) == 0);
    ASSERT_TRUE(strstr(wire, "Transfer-Encoding") == NULL);
    ASSERT_TRUE(strstr(wire, "\r\nContent-Length: 8\r\n") != NULL);
    const char *body = strstr(wire, "\r\n\r\n");
    ASSERT_TRUE(body != NULL);
    ASSERT_STREQ("fallback", body + 4);               /* the whole answer, and nothing after it */
    ASSERT_TRUE(strstr(body + 4, "HTTP/1.1") == NULL);
    ASSERT_EQ(1, T_LOAD(g_log_n));                    /* the fallback, once, with its status */
    ASSERT_EQ(503, T_LOAD(g_log_status));
    ASSERT_EQ((int)KL_HTTP_ACCESS_COMPLETED, T_LOAD(g_log_outcome));
}

/* The same failed begin with no fallback: nothing committed, so no answer and no access log entry
 * (3.x logged one, with the status 200 the begin was given and that never went out). */
UTEST(begin_fail, server_a_begin_with_no_byte_out_and_no_fallback_is_not_logged) {
    ASSERT_EQ(0, rc_files());
    memset(&g_bfs, 0, sizeof g_bfs);
    int port = bf_srv_start();
    ASSERT_GT(port, 0);
    static char wire[8192];
    size_t total = 0;
    int closed = 0;
    size_t n = bf_exchange(port, "/bare", wire, sizeof wire, &total, &closed);
    kl_test_sleep_ms(50);
    srv_stop();
    rc_files_remove();
    printf("  server bare: begin %d, committed %d; peer got %zu bytes, closed %d; logged %d\n",
           g_bfs.rc, g_bfs.committed, n, closed, T_LOAD(g_log_n));
    ASSERT_TRUE(T_LOAD(g_bfs.done));
    ASSERT_EQ(-1, g_bfs.rc);
    ASSERT_EQ(0, g_bfs.committed);
    ASSERT_EQ((size_t)0, n);
    ASSERT_EQ(1, closed);
    ASSERT_EQ(0, T_LOAD(g_log_n));
}

/* ── NULL arguments to the begin/end stream family ──────────────────────────────────────────────
 * kl_http_response_begin_stream, kl_http_response_end_stream, the stream writers (the writer a begin
 * hands out, kl_http_response_stream_try_write/_try_writev), kl_http_sse_begin and its writers, and
 * kl_http_compress_stream_begin and its writers, each called with NULL in every pointer argument
 * (and with a zeroed handle that was never begun). Each is refused (-1, or a refusing stream
 * status) before any state or ownership changes: the response byte for byte, its commitment, no
 * head on the wire (HTTP/1.1, a socket pair) and nothing submitted to the sink (HTTP/2's stand-in),
 * no codec made, the out-pointers untouched. Against an uncommitted response (the refused begin
 * leaves it able to begin) and a begun stream (it still writes and ends). */
enum { N_BEGIN_NO_WRITE, N_BEGIN_NO_CTX, N_BEGIN_NO_OUTS, N_BEGIN_NO_RES, N_END_NO_RES,
       N_WRITER_NO_CTX, N_TRY_WRITE_NO_RES, N_TRY_WRITEV_NO_RES,
       N_SSE_NO_RES, N_SSE_NO_HANDLE, N_SSE_EVENT_NO_HANDLE, N_SSE_COMMENT_NO_HANDLE,
       N_SSE_END_NO_HANDLE, N_SSE_EVENT_ZEROED, N_SSE_COMMENT_ZEROED, N_SSE_END_ZEROED,
       N_CBEGIN_NO_RES, N_CBEGIN_NO_CFG, N_CBEGIN_NO_HANDLE, N_CS_WRITE_NO_HANDLE,
       N_CS_END_NO_HANDLE, N_CS_TRY_WRITE_NO_HANDLE, N_CS_TRY_END_NO_HANDLE, N_CS_WRITE_ZEROED,
       N_CS_END_ZEROED, N_CS_TRY_WRITE_ZEROED, N_CS_TRY_END_ZEROED, N_CALLS };

static int g_nw_calls;
static int nw_write(void *ctx, const char *d, size_t n) { (void)ctx; (void)d; (void)n; g_nw_calls++; return 0; }

/* Make NULL call `call` against res. 1 if it was refused with its out-pointers untouched, 0 if it
 * was taken (or wrote through an out-pointer). */
static int nl_call(KlHttpResponse *res, int call) {
    KlHttpResponseWriteFn w = nw_write;
    void *wc = &g_nw_calls;
    KlHttpSse sse, sse0;
    memset(&sse, 0, sizeof sse);
    KlHttpCompressStream cs, cs0;
    memset(&cs, 0x5A, sizeof cs);
    memcpy(&cs0, &cs, sizeof cs);
    KlHttpCompressStream csz;
    memset(&csz, 0, sizeof csz);
    KlIoVec iov = { .base = (void *)"x", .len = 1 };
    int rc;
    switch (call) {
    case N_BEGIN_NO_WRITE: rc = kl_http_response_begin_stream(res, 201, NULL, &wc); break;
    case N_BEGIN_NO_CTX:   rc = kl_http_response_begin_stream(res, 201, &w, NULL); break;
    case N_BEGIN_NO_OUTS:  rc = kl_http_response_begin_stream(res, 201, NULL, NULL); break;
    case N_BEGIN_NO_RES:   rc = kl_http_response_begin_stream(NULL, 201, &w, &wc); break;
    case N_END_NO_RES:     rc = kl_http_response_end_stream(NULL); break;
    case N_WRITER_NO_CTX:  rc = kl_internal_http_response_stream_write(NULL, "x", 1); break;
    case N_TRY_WRITE_NO_RES:
        rc = kl_http_response_stream_try_write(NULL, "x", 1) == KL_HTTP_STREAM_ERROR ? -1 : 0;
        break;
    case N_TRY_WRITEV_NO_RES:
        rc = kl_http_response_stream_try_writev(NULL, &iov, 1) == KL_HTTP_STREAM_ERROR ? -1 : 0;
        break;
    case N_SSE_NO_RES:
        memset(&sse, 0x5A, sizeof sse);
        memcpy(&sse0, &sse, sizeof sse);
        rc = kl_http_sse_begin(NULL, &sse);
        if (memcmp(&sse, &sse0, sizeof sse) != 0) return 0;
        break;
    case N_SSE_NO_HANDLE:         rc = kl_http_sse_begin(res, NULL); break;
    case N_SSE_EVENT_NO_HANDLE:   rc = kl_http_sse_event(NULL, NULL, "d", 1, NULL); break;
    case N_SSE_COMMENT_NO_HANDLE: rc = kl_http_sse_comment(NULL, "c", 1); break;
    case N_SSE_END_NO_HANDLE:     rc = kl_http_sse_end(NULL); break;
    case N_SSE_EVENT_ZEROED:      rc = kl_http_sse_event(&sse, NULL, "d", 1, NULL); break;
    case N_SSE_COMMENT_ZEROED:    rc = kl_http_sse_comment(&sse, "c", 1); break;
    case N_SSE_END_ZEROED:        rc = kl_http_sse_end(&sse); break;
    case N_CBEGIN_NO_RES:
        rc = kl_http_compress_stream_begin(NULL, &g_rc_ccfg, 201, &cs);
        if (memcmp(&cs, &cs0, sizeof cs) != 0) return 0;
        break;
    case N_CBEGIN_NO_CFG:
        rc = kl_http_compress_stream_begin(res, NULL, 201, &cs);
        if (memcmp(&cs, &cs0, sizeof cs) != 0) return 0;
        break;
    case N_CBEGIN_NO_HANDLE:      rc = kl_http_compress_stream_begin(res, &g_rc_ccfg, 201, NULL); break;
    case N_CS_WRITE_NO_HANDLE:    rc = kl_http_compress_stream_write(NULL, "x", 1); break;
    case N_CS_END_NO_HANDLE:      rc = kl_http_compress_stream_end(NULL); break;
    case N_CS_TRY_WRITE_NO_HANDLE:
        rc = kl_http_compress_stream_try_write(NULL, "x", 1) == KL_HTTP_STREAM_ERROR ? -1 : 0;
        break;
    case N_CS_TRY_END_NO_HANDLE:
        rc = kl_http_compress_stream_try_end(NULL) == KL_HTTP_STREAM_ERROR ? -1 : 0;
        break;
    case N_CS_WRITE_ZEROED:       rc = kl_http_compress_stream_write(&csz, "x", 1); break;
    case N_CS_END_ZEROED:         rc = kl_http_compress_stream_end(&csz); break;
    case N_CS_TRY_WRITE_ZEROED:
        rc = kl_http_compress_stream_try_write(&csz, "x", 1) == KL_HTTP_STREAM_CLOSED ? -1 : 0;
        break;
    case N_CS_TRY_END_ZEROED:
        rc = kl_http_compress_stream_try_end(&csz) == KL_HTTP_STREAM_CLOSED ? -1 : 0;
        break;
    default: return 0;
    }
    return rc == -1 && w == nw_write && wc == &g_nw_calls && g_nw_calls == 0;
}

/* A fresh response on HTTP/1.1 (one end of a socket pair) or over the sink (HTTP/2: no wire of its
 * own), with an application header; begun (a stream with one write) when `begun`. 0, or -1. */
static int nl_setup(Rc *t, int h2, int begun) {
    memset(t, 0, sizeof *t);
    t->own_fd = t->aux_fd = -1;
    g_sink_len = 0;
    g_sink_begins = g_sink_writes = g_sink_ends = 0;
    if (kl_test_socketpair(t->sv) != 0) return -1;
    if (kl_http_response_init(&t->res, &g_ca) != 0) return -1;
    KlHttpResponse *r = &t->res;
    r->conn_fd = t->sv[1];
    if (h2) {
        r->conn_fd = KL_INVALID_SOCKET;
        r->stream_sink = &g_rc_sink;
        r->stream_sink_ctx = t;
    }
    if (kl_http_response_header(r, "X-Pre", "1") != 0) return -1;
    if (!begun) return 0;
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    if (kl_http_response_begin_stream(r, 202, &w, &wc) != 0) return -1;
    return w(wc, "abc", 3);
}

UTEST(response_null, the_stream_family_refuses_null_before_any_change) {
    int failures = 0;
    for (int h2 = 0; h2 < 2; h2++)
        for (int begun = 0; begun < 2; begun++)
            for (int call = 0; call < N_CALLS; call++) {
                Rc t;
                ASSERT_EQ(0, nl_setup(&t, h2, begun));
                char before[1024], after[1024];
                size_t nb = rc_peer_read(&t, before, sizeof before);   /* the begun head, if any */
                g_nw_calls = 0;
                int made = g_rc_made;
                Snap s0, s1;
                snap_take(&t.res, &s0);
                int refused = nl_call(&t.res, call);
                snap_take(&t.res, &s1);
                size_t na = rc_peer_read(&t, after, sizeof after);
                const char *sd = snap_state_diff(&s0, &s1);
                const char *od = snap_output_diff(&s0, &s1);
                int ok = refused && !sd && !od && na == 0 && made == g_rc_made &&
                         s1.committed == begun && (h2 || !begun || nb > 0);
                /* The refusal left the response usable: a fresh one begins (its head then goes out,
                 * or to the sink), a begun one writes and ends. */
                KlHttpResponseWriteFn w = NULL;
                void *wc = NULL;
                if (!begun) {
                    ok = ok && kl_http_response_begin_stream(&t.res, 201, &w, &wc) == 0 && w && wc &&
                         (h2 ? g_sink_begins == 1 : rc_peer_read(&t, after, sizeof after) > 0);
                } else {
                    ok = ok && kl_internal_http_response_stream_write(&t.res, "def", 3) == 0 &&
                         kl_http_response_end_stream(&t.res) == 0 &&
                         (h2 ? g_sink_ends == 1 : rc_peer_read(&t, after, sizeof after) > 0);
                }
                if (!ok) {
                    failures++;
                    printf("  %s %s call %d: refused %d state %s output %s wire %zu made %d\n",
                           h2 ? "h2" : "h1", begun ? "begun" : "fresh", call, refused,
                           sd ? sd : "-", od ? od : "-", na, g_rc_made - made);
                }
                rc_teardown(&t);
            }
    ASSERT_EQ(0, failures);
}

UTEST_MAIN();
