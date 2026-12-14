/*
 * test_http_response_commit.c: a committed response refuses every call that would change it.
 *
 * A response is committed (kl_http_response_committed) once its head has been handed to an output:
 * any part of it written (a begun stream's: written or queued), its head assembled for a send (kl_http_response_build_iovec, the file head
 * of a send), a stream begun (HTTP/1.x chunked head written or queued, an HTTP/2 stream's HEADERS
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
 * Not covered: a completion loop's committed buffered and file states are tested at unit level only
 * (a direct kl_http_response_build_iovec call), never at server level after the driver has posted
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
    int cnt = kl_http_response_build_iovec(r, iov, 7, cl, sizeof cl, &total);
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
         * assembled for that send (a buffered one in kl_http_response_build_iovec, a file one in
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
 * sent; headers accumulate). */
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
    /* Read until the server's own close: on macOS a file body sent with sendfile under TCP_NOPUSH
     * can stay in the socket after its head until something else pushes it (clearing the option
     * does not). What matters here is everything the connection carried, and nothing after it. */
    size_t n = 0;
    wire[0] = '\0';
    KlSocketHandle fd = cl_connect(port);
    ASSERT_TRUE(fd != KL_INVALID_SOCKET);
    char rq[128];
    snprintf(rq, sizeof rq, "GET %s HTTP/1.1\r\nHost: x\r\n\r\n", path);
    (void)kl_test_sockwrite(fd, rq, strlen(rq));
    int logged = wait_log();
    for (int phase = 0; phase < 2; phase++) {
        uint64_t last = kl_monotonic_ms();
        while (n + 1 < sizeof wire && kl_monotonic_ms() - last < (phase ? 2000u : 300u)) {
            if (kl_test_poll1(fd, 0, 20) <= 0) continue;
            long r = kl_test_sockread(fd, wire + n, sizeof wire - 1 - n);
            if (r <= 0) break;
            n += (size_t)r;
            wire[n] = '\0';
            last = kl_monotonic_ms();
        }
        if (phase == 0) srv_stop();                   /* the server closes the connection */
    }
    kl_test_closesock(fd);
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

UTEST_MAIN();
