#include <keel/clock.h>
#include <keel/http2_server.h>
#include <keel/http_connection.h>
#include <keel/http_router.h>
#include <keel/http_body_reader.h>
#include <keel/event.h>
#include <keel/tls.h>
#include <string.h>
#include <stdlib.h>
#ifndef KEEL_FREESTANDING
#include <assert.h>            /* the live-slot precondition in h2_stream_destroy (hosted only) */
#endif
#include <sys/types.h>
#include "http_internal.h"
#include "socket.h"        /* kl_sock_io_status: would-block classification */
#include "kl_cstr.h"   /* kl_ascii_strn?casecmp: ASCII, locale-free, portable */
#include "http2_internal.h"       /* KlHttp2ServerConn / KlHttp2ServerStream bodies (opaque now) */
#include "platform.h"   /* kl_plat_file_pread */
#include "http_proto_hooks.h"       /* H2 server upgrade seam: registered for the core */
#include "http_response_internal.h" /* KlHttpStreamSink: a streamed response's body as DATA */
#include "kl_atomic.h"   /* the head assembly guard's process-wide test knobs */

/* ═══════════════════════════════════════════════════════════════════
 * Stream management (static helpers)
 * ═══════════════════════════════════════════════════════════════════ */

static KlHttp2ServerStream *h2_stream_find(KlHttp2ServerConn *h2c,
                                         uint32_t stream_id) {
    for (int i = 0; i < h2c->slots_hwm; i++) {
        if (h2c->streams[i].in_use && h2c->streams[i].stream_id == stream_id)
            return &h2c->streams[i];
    }
    return NULL;
}

/* The lowest free slot. Slots never move: a streamed response's producer holds &stream->res across
 * events, and another stream's release must not relocate it (the table used to swap-remove). */
static KlHttp2ServerStream *h2_stream_create(KlHttp2ServerConn *h2c,
                                            uint32_t stream_id) {
    if (h2c->num_streams >= h2c->max_streams)
        return NULL;
    for (int i = 0; i < h2c->max_streams; i++) {
        KlHttp2ServerStream *s = &h2c->streams[i];
        if (s->in_use) continue;
        memset(s, 0, sizeof(*s));
        s->stream_id = stream_id;
        s->in_use = 1;
        s->h2c = h2c;
        h2c->num_streams++;
        if (i + 1 > h2c->slots_hwm) h2c->slots_hwm = i + 1;
        return s;
    }
    return NULL;
}

static void h2_stream_destroy(KlHttp2ServerConn *h2c, KlHttp2ServerStream *stream) {
    /* Only a live slot. A second release of the same stream (a close reported twice, a caller that
     * kept a pointer past the release) finds it free. A caller bug: the assert is live in every
     * default hosted build (no build sets NDEBUG); it is compiled out only when the embedder defines
     * NDEBUG, or under KEEL_FREESTANDING, and there the release is refused silently. */
    int live = stream && h2c->num_streams > 0 && stream >= h2c->streams &&
               stream < h2c->streams + h2c->max_streams && stream->in_use;
#ifndef KEEL_FREESTANDING
    assert(live);
#endif
    if (!live)
        return;
    if (stream->body_reader) {
        stream->body_reader->destroy(stream->body_reader);
        stream->body_reader = NULL;
    }
    if (stream->hdr_storage) {
        kl_free(h2c->alloc, stream->hdr_storage, stream->hdr_storage_len);
        stream->hdr_storage = NULL;
    }
    if (stream->obuf) {
        kl_free(h2c->alloc, stream->obuf, stream->ocap);
        stream->obuf = NULL;
    }
    if (stream->res.hdr_buf) {
        kl_http_response_free(&stream->res);
    }
    stream->in_use = 0;
    h2c->num_streams--;
    while (h2c->slots_hwm > 0 && !h2c->streams[h2c->slots_hwm - 1].in_use)
        h2c->slots_hwm--;
}

/* A streamed response's stream is being released: seal its response (every later write answers
 * CLOSED), then tell its producer, once. completed: the ended body went out and the stream did not
 * fail (h2_cb_on_stream_reset decides it; a release always passes 0). */
static void h2_stream_closed(KlHttp2ServerStream *stream, int completed) {
    if (!stream->streaming) return;
    stream->streaming = 0;
    stream->res.stream_ended = 1;
    kl_internal_http_response_stream_closed(&stream->res, completed);
}

/* Release every stream (the connection is going away). Every stream's response is sealed before
 * any producer hears of it, so a producer that touches another stream of this connection from its
 * notification finds it closed rather than half torn down. That includes a stream that has not
 * begun: stream_ended refuses kl_http_response_begin_stream on it, so no stream begins during the
 * release, and none is destroyed below with a notification owed that the pass before missed (a
 * stream at a lower slot than the notifying one is not visited again). */
static void h2_streams_release_all(KlHttp2ServerConn *h2c) {
    for (int i = 0; i < h2c->slots_hwm; i++)
        if (h2c->streams[i].in_use)
            h2c->streams[i].res.stream_ended = 1;
    for (int i = 0; i < h2c->slots_hwm; i++)
        if (h2c->streams[i].in_use)
            h2_stream_closed(&h2c->streams[i], 0);
    for (int i = h2c->slots_hwm - 1; i >= 0; i--)
        if (h2c->streams[i].in_use)
            h2_stream_destroy(h2c, &h2c->streams[i]);
}

/* ═══════════════════════════════════════════════════════════════════
 * Response header extraction
 * ═══════════════════════════════════════════════════════════════════ */

/* Every line a response's header block can hold: its application fields
 * (KL_HTTP_RESPONSE_MAX_HEADERS, bounded by kl_http_response_header()) and the reserve for derived
 * and framing lines (http_response_internal.h, where the reserve is enumerated and checked). */
#define H2_MAX_RESP_HEADERS KL_HDR_MAX_LINES

int kl_internal_http2_head_guard_expected;
int kl_internal_http2_head_guard_trips;

/* The head assembly guard tripped: count it, and assert in KEEL_DEBUG unless a test forced it. Both
 * knobs are process-wide and loops may run on several threads, so they are accessed atomically. */
static void h2_head_guard_tripped(void) {
    int n;
    do n = kl_atomic_load_int(&kl_internal_http2_head_guard_trips);
    while (!kl_atomic_cas_int(&kl_internal_http2_head_guard_trips, n, n + 1));
#if defined(KEEL_DEBUG) && !defined(KEEL_FREESTANDING)
    assert(kl_atomic_load_int(&kl_internal_http2_head_guard_expected) &&
           "HTTP/2 response header block exceeds KL_HDR_MAX_LINES (unreachable by construction)");
#endif
}

/* 1 when the response's header block holds more lines than the answer's arrays: the guard. Checked
 * before the block is split, so a tripped guard leaves it whole. */
static int h2_head_overflows(const KlHttpResponse *res) {
    return kl_internal_http_response_hdr_lines(res) > H2_MAX_RESP_HEADERS;
}

static int h2_extract_response_headers(char *hdr_buf, size_t hdr_len,
                                        const char **names, const char **values,
                                        int max_headers) {
    if (!hdr_buf || hdr_len == 0) return 0;

    const char *p = hdr_buf;
    const char *end = hdr_buf + hdr_len;

    int count = 0;
    while (p < end - 1 && count < max_headers) {
        if (p[0] == '\r' && p[1] == '\n')
            break;

        const char *colon = p;
        while (colon < end && *colon != ':')
            colon++;
        if (colon >= end) break;

        names[count] = p;

        const char *val = colon + 1;
        while (val < end && *val == ' ')
            val++;

        values[count] = val;

        const char *eol = val;
        while (eol < end - 1 && !(eol[0] == '\r' && eol[1] == '\n'))
            eol++;

        hdr_buf[colon - hdr_buf] = '\0';
        hdr_buf[eol - hdr_buf] = '\0';

        count++;
        p = (eol < end - 1) ? eol + 2 : end;
    }

    return count;
}

/* ═══════════════════════════════════════════════════════════════════
 * Response submission
 * ═══════════════════════════════════════════════════════════════════ */

/* A 500 in place of a response HTTP/2 cannot send as asked (a streaming body, an oversized or
 * unreadable file). A HEAD keeps the headers-only rule: the error text goes out only for other
 * methods. */
static void h2_submit_500(KlHttp2ServerConn *h2c, KlHttp2ServerStream *stream, const char *msg) {
    const char *err_names[] = {"content-type"};
    const char *err_values[] = {"text/plain"};
    int head = stream->res.head_request;
    h2c->session->submit_response(h2c->session, stream->stream_id, 500, err_names, err_values, 1,
                                  head ? NULL : msg, head ? 0 : strlen(msg));
}

static int h2c_hop_by_hop(const char *name, size_t len);

/* The response's header fields as HTTP/2 sends them: connection-specific fields are malformed in
 * HTTP/2 (RFC 9113 8.2.2), the same list the h2c upgrade strips from the request. Splits hdr_buf in
 * place (NULs over each field's first ':' and its CR); h2_response_fields_restore puts it back once
 * the session has copied the fields. Returns the field count. */
static int h2_response_fields(KlHttpResponse *res, const char **filt_names, const char **filt_values) {
    const char *names[H2_MAX_RESP_HEADERS];
    const char *values[H2_MAX_RESP_HEADERS];
    int num_hdrs = h2_extract_response_headers(
        res->hdr_buf, res->hdr_len, names, values, H2_MAX_RESP_HEADERS);
    int filt_count = 0;
    for (int i = 0; i < num_hdrs; i++) {
        if (h2c_hop_by_hop(names[i], strlen(names[i]))) continue;
        filt_names[filt_count] = names[i];
        filt_values[filt_count] = values[i];
        filt_count++;
    }
    return filt_count;
}

/* Undo h2_response_fields' split. kl_http_response_header() writes every field as
 * "name: value\r\n" from C strings it has checked for CR and LF, so every NUL in the block is one
 * the split wrote: the one before an LF was the CR, any other was the ':'. A submit borrows the
 * fields for the call only, so the block is whole again for whatever follows it (the buffered
 * answer a handler gives after a refused begin_stream). */
static void h2_response_fields_restore(KlHttpResponse *res) {
    for (size_t i = 0; i < res->hdr_len; i++)
        if (res->hdr_buf[i] == '\0')
            res->hdr_buf[i] = (i + 1 < res->hdr_len && res->hdr_buf[i + 1] == '\n') ? '\r' : ':';
}

static int h2_submit_response(KlHttp2ServerConn *h2c, KlHttp2ServerStream *stream) {
    if (stream->response_submitted) return 0;
    stream->response_submitted = 1;

    KlHttpResponse *res = &stream->res;
    /* The guard, before anything is submitted. A response still mutable here (not committed: the
     * normal case, this call commits it) is answered 500 by the framework, as for a file it cannot
     * send. One already committed is never replaced: its stream fails (reset), as a failed stream
     * write does. Never a truncated head. */
    if (h2_head_overflows(res)) {
        h2_head_guard_tripped();
        if (!kl_http_response_committed(res)) {
            res->head_committed = 1;
            h2_submit_500(h2c, stream, "Internal server error");
            return 0;
        }
        res->stream_error = 1;
        if (!h2c->session->reset_stream) return -1;      /* no reset: the session's failure */
        (void)h2c->session->reset_stream(h2c->session, stream->stream_id, 2u /* INTERNAL_ERROR */);
        return 0;
    }
    /* The answer is the session's from here on (a 500 in its place included): the response is
     * committed, and a setter that runs before the stream is released (a body reader's on_error
     * after a request deadline's 408) is refused rather than change what was submitted. */
    res->head_committed = 1;
    const void *body = NULL;
    size_t body_len = 0;
    char *file_buf = NULL;

    if (res->body_mode == KL_HTTP_BODY_BUFFER) {
        body = res->body;
        body_len = res->body_len;
    } else if (res->body_mode == KL_HTTP_BODY_FILE) {
        if (res->file_size > 16 * 1024 * 1024) {
            h2_submit_500(h2c, stream, "File too large for HTTP/2 response");
            return 0;
        }
        if (res->file_size > 0 && !res->head_request) {     /* HEAD: no body to read */
            size_t fsize = (size_t)res->file_size;
            file_buf = kl_malloc(h2c->alloc, fsize);
            if (!file_buf) {
                h2_submit_500(h2c, stream, "Internal server error");
                return 0;
            }
            kl_ssize_t nr = kl_plat_file_pread(res->file_fd, file_buf, fsize, 0);
            /* All of it, or a 500: the file may have shrunk after the handler sized it, and HTTP/2
             * sends no content-length here, so a short body would look complete to the client. */
            if (nr < 0 || (size_t)nr != fsize) {
                kl_free(h2c->alloc, file_buf, fsize);
                h2_submit_500(h2c, stream, "File shorter than its declared size");
                return 0;
            }
            body = file_buf;
            body_len = fsize;
        }
    } else if (res->body_mode == KL_HTTP_BODY_STREAM) {
        h2_submit_500(h2c, stream, "Streaming responses not supported over HTTP/2");
        return 0;
    }
    if (res->head_request) {            /* HEAD: the headers only, as on HTTP/1.1 */
        body = NULL;
        body_len = 0;
    }

    const char *filt_names[H2_MAX_RESP_HEADERS];
    const char *filt_values[H2_MAX_RESP_HEADERS];
    int filt_count = h2_response_fields(res, filt_names, filt_values);

    int rc = h2c->session->submit_response(h2c->session, stream->stream_id,
                                            res->status, filt_names,
                                            filt_values, filt_count,
                                            body, body_len);
    h2_response_fields_restore(res);

    if (file_buf)
        kl_free(h2c->alloc, file_buf, (size_t)res->file_size);

    return rc;
}

/* ═══════════════════════════════════════════════════════════════════
 * Streamed responses: the body as DATA, pulled by the session
 * ═══════════════════════════════════════════════════════════════════
 *
 * kl_http_response_begin_stream() on a stream's response submits its HEADERS
 * (submit_stream_response) and the stream stays open after the handler returns. The producer's
 * bytes wait in the stream's own buffer, bounded by the response's stream capacity; the session
 * pulls them (read_body) as the stream's flow-control windows allow, so a stalled stream fills only
 * its own buffer while the others keep sending. Output a producer adds outside the connection's
 * events is sent by the server's settle pass before the loop next waits: never from inside a
 * response call, so a stream's close cannot happen under its producer's own write. */

static int h2_session_streams(const KlHttp2ServerConn *h2c) {
    const KlHttp2ServerSession *ss = h2c->session;
    return ss && ss->submit_stream_response && ss->resume_body && ss->reset_stream;
}

static int h2_flush_ex(KlHttp2ServerConn *h2c, int force);
static int h2_flush(KlHttp2ServerConn *h2c) { return h2_flush_ex(h2c, 0); }

/* A flush from outside the connection's own events (the settle hook, the drain's GOAWAY). Every
 * such flush goes through here: it clears flush_due, so it, not the settle pass, must ask for WRITE
 * while output is held. Nothing here closes the connection: a failure marks the session failed
 * (h2_flush_ex) and the sweep closes it, on readiness and completion alike. */
static void h2_flush_outside(KlHttp2ServerConn *h2c) {
    if (h2_flush(h2c) < 0) return;
    /* Readiness: output that is still held (a full socket) needs WRITE interest, which only the
     * connection's own events recompute. A completion loop sends from its queue. */
    if (h2c->session->want_write(h2c->session))
        kl_internal_http_conn_request_write(h2c->conn);
}

/* Output to send soon. Never a flush from here: this runs inside a producer's call. Inside the
 * connection's own events the event's flush sends it; otherwise the server's pass does, before the
 * loop next waits (kl_http2_server_settle_hook), which nothing can refuse. */
static void h2_schedule_flush(KlHttp2ServerConn *h2c) {
    h2c->flush_due = 1;
}

/* New body bytes, or the end, for a stream: un-defer it with the session and send soon. */
static void h2_stream_resume(KlHttp2ServerConn *h2c, KlHttp2ServerStream *s) {
    /* Deferred until the resume succeeds: one that fails (no memory) is retried by the next flush,
     * rather than leaving the session waiting for a resume that never comes. */
    if (h2c->session->resume_body(h2c->session, s->stream_id) == 0) {
        s->deferred = 0;
        s->resume_due = 0;
    } else {
        s->resume_due = 1;
    }
}

static void h2_stream_body_ready(KlHttp2ServerStream *s) {
    KlHttp2ServerConn *h2c = s->h2c;
    if (s->deferred) h2_stream_resume(h2c, s);
    h2_schedule_flush(h2c);
}

static int h2_stream_fail(KlHttp2ServerStream *s) {
    s->reset_due = 1;
    h2_schedule_flush(s->h2c);
    return -1;
}

static int h2_sink_begin(void *ctx) {
    KlHttp2ServerStream *s = ctx;
    KlHttp2ServerConn *h2c = s->h2c;
    if (s->response_submitted || h2c->failed) return -1;
    /* The guard: the begin is refused with nothing submitted (the response stays mutable), so the
     * stream's answer is the framework's 500 from h2_submit_response, whatever fallback follows. */
    if (h2_head_overflows(&s->res)) {
        h2_head_guard_tripped();
        return -1;
    }
    const char *names[H2_MAX_RESP_HEADERS];
    const char *values[H2_MAX_RESP_HEADERS];
    int n = h2_response_fields(&s->res, names, values);
    int rc;
    if (s->res.head_request) {
        /* HEAD: the head is the whole response. The stream still lives until the session reports
         * its close, so the producer's notification comes as for any other stream. */
        rc = h2c->session->submit_response(h2c->session, s->stream_id, s->res.status,
                                           names, values, n, NULL, 0);
        s->eof_sent = 1;
        s->body_end = 1;
    } else {
        rc = h2c->session->submit_stream_response(h2c->session, s->stream_id, s->res.status,
                                                  names, values, n);
    }
    h2_response_fields_restore(&s->res);   /* a refused begin leaves the headers for a fallback */
    if (rc != 0) return -1;
    s->response_submitted = 1;
    s->streaming = 1;
    h2_schedule_flush(h2c);
    return 0;
}

static int h2_sink_write(void *ctx, const KlIoVec *iov, int iovcnt, size_t len, int bounded) {
    KlHttp2ServerStream *s = ctx;
    KlAllocator *a = s->h2c->alloc;
    if (s->h2c->failed) return -1;              /* nothing more reaches a failed session */
    size_t pend = s->olen - s->ooff;
    size_t cap = kl_http_response_stream_capacity(&s->res);
    /* The legacy writer is not admitted against the bound, but the buffer stops at it (as an
     * HTTP/1.1 drain stops at its cap): past it the stream fails, rather than growing without end. */
    if (!bounded && (len > cap || pend > cap - len)) return h2_stream_fail(s);
    if (len > SIZE_MAX / 2 - pend) return h2_stream_fail(s);
    if (s->olen + len > s->ocap && s->ooff > 0) {           /* reclaim what the session took */
        memmove(s->obuf, s->obuf + s->ooff, pend);
        s->ooff = 0;
        s->olen = pend;
    }
    if (s->olen + len > s->ocap) {
        size_t need = s->olen + len;
        size_t ncap = s->ocap ? s->ocap : 4096;
        while (ncap < need) ncap = ncap > SIZE_MAX / 2 ? need : ncap * 2;
        char *nb = s->obuf ? kl_realloc(a, s->obuf, s->ocap, ncap) : kl_malloc(a, ncap);
        if (!nb) return h2_stream_fail(s);
        s->obuf = nb;
        s->ocap = ncap;
    }
    for (int i = 0; i < iovcnt; i++) {
        if (!iov[i].len) continue;
        memcpy(s->obuf + s->olen, iov[i].base, iov[i].len);
        s->olen += iov[i].len;
    }
    h2_stream_body_ready(s);
    return 0;
}

static int h2_sink_end(void *ctx) {
    KlHttp2ServerStream *s = ctx;
    if (s->h2c->failed) return -1;
    s->body_end = 1;
    h2_stream_body_ready(s);
    return 0;
}

static size_t h2_sink_pending(const void *ctx) {
    const KlHttp2ServerStream *s = ctx;
    return s->olen - s->ooff;
}

/* The producer gives up on the stream (kl_http_response_stream_abort): what it buffered is dropped
 * now, the RST_STREAM (CANCEL) goes out with the next flush, and the producer's close notification
 * follows when the session reports the stream closed. -1 when the stream is not open (closed,
 * already reset, or failed) or the end of its body was already handed to the session (eof_sent:
 * read_body answered the end, so the session sends END_STREAM, possibly not yet on the socket; a
 * HEAD stream's at its begin): the response is complete. An accepted abort always closes with
 * completed 0: the close notification's completed needs eof_sent and no failure (stream_error, set
 * by the abort, or reset_due), whatever the close's error code. An ended
 * body still buffered here (body_end without eof_sent) can be aborted: its end was not handed over. */
static int h2_sink_abort(void *ctx) {
    KlHttp2ServerStream *s = ctx;
    if (!s->in_use || !s->streaming || s->eof_sent || s->reset_due || s->res.stream_error)
        return -1;
    if (s->obuf) kl_free(s->h2c->alloc, s->obuf, s->ocap);
    s->obuf = NULL;
    s->ocap = s->olen = s->ooff = 0;
    s->reset_due = 1;
    s->reset_code = 8u;                        /* CANCEL (RFC 9113 7) */
    h2_schedule_flush(s->h2c);
    return 0;
}

/* The response's stream failed (kl_internal_http_response_stream_error: a failure the response layer
 * recorded, or the producer's kl_http_response_stream_fail): the stream is reset as for a write that
 * could not be buffered (h2_stream_fail), whether or not the session is waiting for more body
 * (deferred). The reset and the close notification (from the session's close) come after the
 * failing call returns, possibly in the same event. */
static void h2_sink_fail(void *ctx) {
    KlHttp2ServerStream *s = ctx;
    if (!s->in_use || !s->streaming || s->reset_due) return;
    (void)h2_stream_fail(s);
}

static const KlHttpStreamSink h2_stream_sink = {
    .begin = h2_sink_begin,
    .write = h2_sink_write,
    .end = h2_sink_end,
    .pending = h2_sink_pending,
    .abort = h2_sink_abort,
    .fail = h2_sink_fail,
};

/* The session pulls a streamed body (from inside its flush). */
static kl_ssize_t h2_cb_read_body(void *ud, uint32_t stream_id, void *buf, size_t len, int *eof) {
    KlHttp2ServerConn *h2c = ud;
    *eof = 0;
    KlHttp2ServerStream *s = h2_stream_find(h2c, stream_id);
    if (!s || !s->streaming) { *eof = 1; return 0; }  /* no body here (anymore): end it */
    if (s->res.stream_error || s->reset_due) {
        /* -1: the session resets the stream itself (read_body's contract; nghttp2 through
         * TEMPORAL_CALLBACK_FAILURE). A reset Keel still owes the stream (it failed, and the
         * session pulls it before Keel's flush submits that reset) would then be a second
         * RST_STREAM: the session's takes its place. Only that pending reset is dropped; the
         * stream's close notification still comes once, from the session's report of the close. */
        s->reset_due = 0;
        return -1;
    }
    size_t avail = s->olen - s->ooff;
    size_t n = avail < len ? avail : len;
    if (n > 0) {
        memcpy(buf, s->obuf + s->ooff, n);
        s->ooff += n;
        if (s->ooff == s->olen) s->ooff = s->olen = 0;
        s->progress_due = 1;
    }
    if (s->olen == s->ooff && s->body_end) {
        s->eof_sent = 1;
        *eof = 1;
        return (kl_ssize_t)n;
    }
    if (n == 0) {
        s->deferred = 1;
        return KL_HTTP2_BODY_DEFERRED;
    }
    return (kl_ssize_t)n;
}

/* Reset the streams whose response failed (a write that could not be buffered), then send, then
 * fire the writable edge of every stream the session took bytes from. The edges run after the
 * session's send, outside it: a producer that writes from its edge only schedules the next flush. */
static int h2_flush_ex(KlHttp2ServerConn *h2c, int force) {
    if (!h2c->session || h2c->failed) return -1;
    h2c->flush_due = 0;
    for (int i = 0; i < h2c->slots_hwm; i++) {
        KlHttp2ServerStream *s = &h2c->streams[i];
        if (!s->in_use) continue;
        if (s->resume_due && s->deferred && !s->reset_due) h2_stream_resume(h2c, s);
        if (!s->reset_due) continue;
        s->reset_due = 0;
        s->res.stream_error = 1;
        (void)h2c->session->reset_stream(h2c->session, s->stream_id,
                                         s->reset_code ? s->reset_code : 2u /* INTERNAL_ERROR */);
    }
    int rc = 0;
    h2c->out_refused = 0;
    if (force || h2c->session->want_write(h2c->session))   /* force: a writable event asked */
        rc = h2c->session->flush(h2c->session);
    if (rc < 0) {
        h2c->failed = 1;
        return rc;
    }
    for (int i = 0; i < h2c->slots_hwm; i++) {
        KlHttp2ServerStream *s = &h2c->streams[i];
        if (!s->in_use || !s->progress_due) continue;
        s->progress_due = 0;
        kl_internal_http_response_stream_progress(&s->res);
    }
    return rc;
}

KlHttpConnState kl_internal_http2_server_comp_sent(KlHttpConn *c) {
    KlHttp2ServerConn *h2c = c->h2;
    if (!h2c || !h2c->session || h2c->failed) return KL_HTTP_CONN_CLOSED;
    if (!h2c->out_refused) return KL_HTTP_CONN_HTTP2;
    if (h2_flush(h2c) < 0) {          /* in the connection's own event: end the streams, as feed does */
        h2_streams_release_all(h2c);
        return KL_HTTP_CONN_CLOSED;
    }
    return KL_HTTP_CONN_HTTP2;
}

/* Submit a stream's response, release the stream, and only then flush. The session copies what it
 * keeps at submit (the body and header fields), so the stream is not needed past it. And a flush
 * that really sends (one outside the session's recv, such as stream 1 of an h2c upgrade) closes a
 * stream whose END_STREAM goes out, and reports that close (on_stream_reset) from inside the flush:
 * by then the stream must already be gone, or it is destroyed twice. Any other stream that close
 * releases moves slots too, so no stream pointer is held across the flush. 0, or -1 if the
 * session refused the response. */
static int h2_answer_and_release(KlHttp2ServerConn *h2c, KlHttp2ServerStream *stream) {
    /* A streamed response stays: its body follows, and the stream is released when it closes. It
     * is answered: a request that has not ended yet (pre-body middleware began the stream and
     * short-circuited) gets no handler, no fallback and no body delivery at its end. */
    if (stream->streaming) {
        stream->answered = 1;
        (void)h2_flush(h2c);
        return 0;
    }
    int rc = h2_submit_response(h2c, stream);
    h2_stream_destroy(h2c, stream);
    (void)h2_flush(h2c);
    return rc < 0 ? -1 : 0;
}

/* Stream 1 of an h2c upgrade: take over what the HTTP/1.1-phase middleware left on the connection's
 * request and response, since it does not run again for the stream. The response headers are its
 * "Name: value\r\n" lines, re-added one by one as the application's, except the lines a body setter
 * derived (their body is not carried). They are the HTTP/1.1-phase response's application lines, so
 * at most KL_HTTP_RESPONSE_MAX_HEADERS: the stream's fresh response takes every one of them. 0, or
 * -1 on allocation failure. */
static int h2_carry_upgrade_state(KlHttp2ServerStream *stream, const KlHttpRequest *req1,
                                  const KlHttpResponse *res1) {
    stream->req.ctx = req1->ctx;
    const char *p = res1->hdr_buf, *end = res1->hdr_buf ? res1->hdr_buf + res1->hdr_len : NULL;
    while (p && p < end) {
        const char *eol = p;
        while (eol + 1 < end && !(eol[0] == '\r' && eol[1] == '\n')) eol++;
        if (eol + 1 >= end) break;                    /* no terminated line left */
        const char *colon = p;                        /* (no memchr: freestanding builds) */
        while (colon < eol && *colon != ':') colon++;
        /* A derived line describes the HTTP/1.1-phase body, which is not carried: it goes with it. */
        if (colon < eol &&
            !kl_internal_http_response_line_derived(res1, (size_t)(p - res1->hdr_buf), (size_t)(eol + 2 - p))) {
            const char *v = colon + 1;
            while (v < eol && *v == ' ') v++;
            size_t nl = (size_t)(colon - p), vl = (size_t)(eol - v);
            char *tmp = kl_malloc(stream->res.alloc, nl + vl + 2);
            if (!tmp) return -1;
            memcpy(tmp, p, nl); tmp[nl] = '\0';
            memcpy(tmp + nl + 1, v, vl); tmp[nl + 1 + vl] = '\0';
            int rc = kl_http_response_header(&stream->res, tmp, tmp + nl + 1);
            kl_free(stream->res.alloc, tmp, nl + vl + 2);
            if (rc < 0) return -1;
        }
        p = eol + 2;
    }
    return 0;
}

/* ═══════════════════════════════════════════════════════════════════
 * Callback implementations (wired into KlHttp2ServerCallbacks)
 * ═══════════════════════════════════════════════════════════════════ */

/* Answer a stream KEEL will not serve with a plain-text error, refusing that stream rather than the
 * connection (a -1 from the request callback is fatal to every stream on it). No stream is created,
 * so its DATA, if any, is ignored as for any finished stream. 0, or -1 if the session failed. */
static int h2_refuse_stream(KlHttp2ServerConn *h2c, uint32_t stream_id, int status,
                            const char *body, size_t body_len) {
    static const char *const names[] = { "content-type" };
    static const char *const values[] = { "text/plain" };
    if (h2c->session->submit_response(h2c->session, stream_id, status, (const char **)names,
                                      (const char **)values, 1, body, body_len) != 0)
        return -1;
    return 0;
}

static int h2_cb_on_request(void *ud, uint32_t stream_id,
                             const char *method, size_t method_len,
                             const char *path, size_t path_len,
                             const char *authority, size_t authority_len,
                             const char **hdr_names, const char **hdr_values,
                             const size_t *hdr_name_lens,
                             const size_t *hdr_value_lens,
                             int num_headers) {
    KlHttp2ServerConn *h2c = ud;

    /* Converge :authority (HTTP/2) with Host (HTTP/1.1): the shared request model
     * exposes authority via a "host" header, so handlers read it the same way over
     * both protocols. Inject a synthetic host field from :authority unless the
     * peer already sent one (it should not, in HTTP/2). */
    int has_host = 0;
    for (int i = 0; i < num_headers; i++) {
        if (hdr_name_lens[i] == 4 && kl_ascii_strncasecmp(hdr_names[i], "host", 4) == 0) {
            has_host = 1;
            break;
        }
    }
    int inject_host = (authority && authority_len > 0 && !has_host);

    /* More fields than KEEL keeps (a session that does not enforce the cap, or the synthetic host
     * field one past it): refuse this stream with 431, not drop a field the client sent. */
    if (num_headers > KL_MAX_HEADERS || (inject_host && num_headers >= KL_MAX_HEADERS)) {
        static const char too_large_body[] = "Request Header Fields Too Large";
        return h2_refuse_stream(h2c, stream_id, 431, too_large_body, sizeof(too_large_body) - 1);
    }

    KlHttp2ServerStream *stream = h2_stream_create(h2c, stream_id);
    if (!stream) {
        /* Stream table full: refuse this stream. */
        static const char busy_body[] = "Service Unavailable";
        return h2_refuse_stream(h2c, stream_id, 503, busy_body, sizeof(busy_body) - 1);
    }
    /* Its head is complete: the request's end must follow within body_timeout_ms (the sweep). */
    stream->req_start_ms = kl_monotonic_ms();
    if (h2c->req_oldest_ms == 0) h2c->req_oldest_ms = stream->req_start_ms;

    /* Calculate total header storage needed */
    size_t total = method_len + 1 + path_len + 1;
    if (method_len > SIZE_MAX / 2 || path_len > SIZE_MAX / 2 ||
        authority_len > SIZE_MAX / 2) {
        h2_stream_destroy(h2c, stream);
        return -1;
    }
    for (int i = 0; i < num_headers; i++) {
        size_t entry = hdr_name_lens[i] + 1 + hdr_value_lens[i] + 1;
        if (hdr_name_lens[i] > SIZE_MAX / 2 || hdr_value_lens[i] > SIZE_MAX / 2 ||
            entry > SIZE_MAX - total) {
            h2_stream_destroy(h2c, stream);
            return -1;
        }
        total += entry;
    }
    if (inject_host) {
        size_t host_entry = 4 + 1 + authority_len + 1;   /* "host" + authority */
        if (host_entry > SIZE_MAX - total) {
            h2_stream_destroy(h2c, stream);
            return -1;
        }
        total += host_entry;
    }

    stream->hdr_storage = kl_malloc(h2c->alloc, total);
    if (!stream->hdr_storage) {
        h2_stream_destroy(h2c, stream);
        return -1;
    }
    stream->hdr_storage_len = total;

    char *p = stream->hdr_storage;
    KlHttpRequest *req = &stream->req;
    memset(req, 0, sizeof(*req));

    /* Method */
    memcpy(p, method, method_len);
    p[method_len] = '\0';
    req->method = p;
    req->method_len = method_len;
    p += method_len + 1;

    /* Path: split query if present */
    memcpy(p, path, path_len);
    p[path_len] = '\0';
    req->path = p;
    req->path_len = path_len;

    for (size_t i = 0; i < path_len; i++) {
        if (p[i] == '?') {
            req->path_len = i;
            req->query = p + i + 1;
            req->query_len = path_len - i - 1;
            break;
        }
    }
    p += path_len + 1;

    /* Headers */
    int hdr_count = 0;
    size_t content_length = 0;
    int cl_present = 0;
    for (int i = 0; i < num_headers && hdr_count < KL_MAX_HEADERS; i++) {
        memcpy(p, hdr_names[i], hdr_name_lens[i]);
        p[hdr_name_lens[i]] = '\0';
        req->headers[hdr_count].name = p;
        req->headers[hdr_count].name_len = hdr_name_lens[i];
        p += hdr_name_lens[i] + 1;

        memcpy(p, hdr_values[i], hdr_value_lens[i]);
        p[hdr_value_lens[i]] = '\0';
        req->headers[hdr_count].value = p;
        req->headers[hdr_count].value_len = hdr_value_lens[i];
        p += hdr_value_lens[i] + 1;

        if (hdr_name_lens[i] == 14 &&
            kl_ascii_strncasecmp(req->headers[hdr_count].name, "content-length", 14) == 0) {
            cl_present = 1;
            content_length = 0;
            int cl_valid = (hdr_value_lens[i] > 0) ? 1 : 0;
            for (size_t j = 0; j < hdr_value_lens[i]; j++) {
                char ch = req->headers[hdr_count].value[j];
                if (ch < '0' || ch > '9') { cl_valid = 0; break; }
                size_t d = (size_t)(ch - '0');
                if (content_length > (SIZE_MAX - d) / 10) { cl_valid = 0; break; }
                content_length = content_length * 10 + d;
            }
            if (!cl_valid) {
                h2_stream_destroy(h2c, stream);
                return -1;
            }
        }

        hdr_count++;
    }

    /* Synthetic host header from :authority (converges with HTTP/1.1 Host). */
    if (inject_host && hdr_count < KL_MAX_HEADERS) {
        memcpy(p, "host", 4);
        p[4] = '\0';
        req->headers[hdr_count].name = p;
        req->headers[hdr_count].name_len = 4;
        p += 5;
        memcpy(p, authority, authority_len);
        p[authority_len] = '\0';
        req->headers[hdr_count].value = p;
        req->headers[hdr_count].value_len = authority_len;
        /* host is the last thing written into hdr_storage; no further p advance. */
        hdr_count++;
    }

    req->num_headers = hdr_count;
    req->content_length = content_length;
    req->version_major = 2;
    req->version_minor = 0;
    req->keep_alive = 1;

    /* Route match */
    stream->route_result = kl_http_router_match(h2c->router,
                                            req->method, req->method_len,
                                            req->path, req->path_len,
                                            &stream->route, stream->params,
                                            &stream->num_params);
    memcpy(req->params, stream->params,
           sizeof(KlHttpParam) * (size_t)stream->num_params);
    req->num_params = stream->num_params;

    /* Initialize response */
    if (kl_http_response_init(&stream->res, h2c->alloc) < 0) {
        h2_stream_destroy(h2c, stream);
        return -1;
    }
    /* An HTTP/2 stream has no HTTP/1.1 write target. The session owns the connection and frames
     * what goes on it, so the stream's response must not be able to write the socket or the
     * connection's TLS session by itself: kl_http_response_begin_stream() and
     * kl_http_response_send() write *eagerly*, through exactly these two fields, so a handler that
     * streams (a chunked body, or any kl_http_sse_* route) put "HTTP/1.1 200 OK ... Transfer-Encoding:
     * chunked" framing on the HTTP/2 connection -- in the clear on a plaintext one, and into the TLS
     * record stream that carries the frames on a TLS one -- long before h2_submit_response() got a
     * chance to reject the streaming body. With no target the response layer refuses them
     * (http_response.c res_has_wire) and the existing 500 fallback still answers the stream.
     * The handle is set to the invalid sentinel rather than left alone: the stream slot is memset,
     * so an unassigned conn_fd would be 0, which is a *valid* handle (and stdin). ctx is kept: it
     * is not a write target, and it records the loop this stream's own I/O is bound to. */
    stream->res.conn_fd = KL_INVALID_SOCKET;
    stream->res.tls = NULL;
    stream->res.ctx = h2c->conn->stream.ctx;
    stream->res.keep_alive = 1;
    stream->res.head_request = (req->method_len == 4 &&
                                 memcmp(req->method, "HEAD", 4) == 0);
    /* A session that can pull a body (submit_stream_response and friends) serves a streamed
     * response: its body goes to this stream's buffer, bounded as an HTTP/1.1 stream is. */
    stream->res.stream_capacity = h2c->conn->stream_capacity;
    if (h2_session_streams(h2c)) {
        stream->res.stream_sink = &h2_stream_sink;
        stream->res.stream_sink_ctx = stream;
    }

    /* The upgrading request's stream 1 does not run the pre-body middleware again: it ran in the
     * HTTP/1.1 phase, on the connection's own request and response. Carry what it left there: the
     * request context (how middleware hands data to the handler) and the response headers it added. */
    if (h2c->upgrading && stream_id == 1 &&
        h2_carry_upgrade_state(stream, &h2c->conn->req, &h2c->conn->res) < 0) {
        h2_stream_destroy(h2c, stream);
        return -1;
    }

    /* Run middleware, except for the upgrading request's stream 1: it ran in its HTTP/1.1 phase. */
    if (!(h2c->upgrading && stream_id == 1) &&
        kl_http_router_run_middleware(h2c->router, req, &stream->res) != 0)
        return h2_answer_and_release(h2c, stream);

    /* Create body reader if needed. HTTP/2 frames a body by END_STREAM, so content-length is
     * optional: without one, the route's reader is made on the first DATA frame (h2_cb_on_data). A
     * request that ends with its HEADERS then never gets one, and runs its handler as a bodiless
     * HTTP/1.1 request does, rather than meeting a factory that needs a body. */
    int has_body = (req->content_length > 0) ||
                   (!cl_present && stream->route && stream->route->body_reader);
    if (!cl_present && stream->route && stream->route->body_reader)
        stream->reader_lazy = 1;
    else if (has_body && stream->route && stream->route->body_reader) {
        KlHttpBodyReader *br = stream->route->body_reader(
            h2c->alloc, req, stream->route->user_data);
        if (!br) {
            kl_http_response_error(&stream->res, 415, "Unsupported Media Type");
            return h2_answer_and_release(h2c, stream);
        }
        stream->body_reader = br;
        req->body_reader = br;
    }

    return 0;
}

/* A request refused after its response began streaming (a body over the limit, a reader that
 * refused it): a 413 or 415 can no longer be sent, so the stream is reset instead, and the rest of
 * its request is ignored. The producer hears completed=0, also when the end of its body was already
 * handed to the session (eof_sent) and the session reports the close as clean
 * (h2_cb_on_stream_reset checks the failure, not only the error code). */
static int h2_refuse_begun(KlHttp2ServerConn *h2c, KlHttp2ServerStream *stream) {
    stream->answered = 1;
    stream->reset_due = 1;
    (void)h2_flush(h2c);
    return 0;
}

static int h2_cb_on_data(void *ud, uint32_t stream_id,
                          const char *data, size_t len) {
    KlHttp2ServerConn *h2c = ud;
    KlHttp2ServerStream *stream = h2_stream_find(h2c, stream_id);
    /* A stream already answered (a rejected request, a refused stream) still receives the client's
     * DATA: ignore it. A -1 is fatal to the whole session, and every other stream on it. So does
     * a stream answered before its request ended. */
    if (!stream || stream->answered) return 0;

    if (stream->reader_lazy && !stream->body_reader) {     /* the first DATA of a length-less body */
        stream->reader_lazy = 0;
        KlHttpBodyReader *br = stream->route->body_reader(h2c->alloc, &stream->req,
                                                          stream->route->user_data);
        if (!br) {                                          /* refused on this stream only */
            if (stream->streaming) return h2_refuse_begun(h2c, stream);
            kl_http_response_error(&stream->res, 415, "Unsupported Media Type");
            return h2_answer_and_release(h2c, stream);
        }
        stream->body_reader = br;
        stream->req.body_reader = br;
    }

    /* The server's body limit (max_body_size), the same one HTTP/1.1 applies: it holds for every
     * route, with a body reader or without, counts the body as received, and is checked before the
     * reader sees the DATA that would cross it, so a reader never receives a byte beyond it; a
     * reader may refuse sooner with a tighter limit of its own. (HTTP/1.1 also refuses a declared
     * Content-Length past it before the body; here the DATA that crosses it is refused.) An
     * over-limit body, or a reader that refuses the data, is answered 413 on THIS stream (reset, if
     * its response already began) and the stream is dropped; a -1 here would fail the whole
     * session, and every other stream multiplexed on it. Later DATA for the stream finds no stream
     * and is ignored (above). */
    size_t max = h2c->conn->max_body_size;
    int refuse = 0;
    if (max > 0) {
        if (len > max - stream->body_received) refuse = 1;
        else stream->body_received += len;
    }
    if (!refuse && stream->body_reader &&
        stream->body_reader->on_data(stream->body_reader, data, len) < 0)
        refuse = 1;
    if (refuse) {
        if (stream->body_reader && !stream->body_done) {
            stream->body_done = 1;
            stream->body_reader->on_error(stream->body_reader);
        }
        if (stream->streaming) return h2_refuse_begun(h2c, stream);
        kl_http_response_error(&stream->res, 413, "Payload Too Large");
        return h2_answer_and_release(h2c, stream);
    }
    return 0;
}

static int h2_cb_on_stream_end(void *ud, uint32_t stream_id) {
    KlHttp2ServerConn *h2c = ud;
    KlHttp2ServerStream *stream = h2_stream_find(h2c, stream_id);
    if (!stream) return 0;                     /* already answered: see h2_cb_on_data */
    /* Answered while its request was still arriving: the answer stands. No post-body middleware,
     * no handler, no 404 (a buffered error body would replace the open stream's). */
    if (stream->answered) return 0;

    if (stream->body_reader && !stream->body_done) {
        stream->body_done = 1;                 /* on_complete is its last word: no on_error after */
        stream->body_reader->on_complete(stream->body_reader);
    }

    if (kl_http_router_run_post_middleware(h2c->router, &stream->req,
                                      &stream->res) != 0)
        return h2_answer_and_release(h2c, stream);

    if (stream->route_result == 200 && stream->route && stream->route->handler) {
        stream->route->handler(&stream->req, &stream->res,
                                stream->route->user_data);
    } else if (stream->route_result == 405) {
        kl_http_response_error(&stream->res, 405, "Method Not Allowed");
    } else {
        kl_http_response_error(&stream->res, 404, "Not Found");
    }

    return h2_answer_and_release(h2c, stream);
}

static void h2_cb_on_stream_reset(void *ud, uint32_t stream_id,
                                    uint32_t error_code) {
    KlHttp2ServerConn *h2c = ud;

    KlHttp2ServerStream *stream = h2_stream_find(h2c, stream_id);
    if (!stream) return;

    /* A reader still taking the body hears it was cut short. One whose body completed does not: a
     * streamed response outlives its request, and its close is not the body's error. */
    if (stream->body_reader && !stream->body_done) {
        stream->body_done = 1;
        stream->body_reader->on_error(stream->body_reader);
    }

    /* A streamed response's producer hears that it is over: completed when its ended body went out
     * and the stream closed without error, and only if the stream had not failed. A failed stream
     * keeps that outcome: one whose reset was submitted (res.stream_error) or is still owed
     * (reset_due: the flush that would submit it has not run, or found the session failed) closes
     * with completed 0 whatever the close's error code, as when a request body is refused after the
     * end was handed to the session (h2_refuse_begun) and the session reports a clean close before
     * the reset goes out. Only this stream: the others are untouched. */
    h2_stream_closed(stream, stream->eof_sent && error_code == 0 && !stream->res.stream_error &&
                                 !stream->reset_due);
    h2_stream_destroy(h2c, stream);
}

/* Output writer: write the connection (TLS-aware conn_write; on a completion loop, the
 * connection's output queue). */
static kl_ssize_t h2_out_conn_write(void *ctx, const void *data, size_t len) {
    KlHttp2ServerConn *h2c = ctx;
    KlHttpConn *c = h2c->conn;
    /* A completion output queue takes everything, so streamed bodies (refilled by their producers)
     * could pile up there for a client that does not read. Past the queue's producer bound the frames
     * wait in the session instead, and a send completion flushes again (kl_internal_http2_server_comp_sent). */
    if (kl_internal_http_conn_out_would_block(c, len)) {
        h2c->out_refused = 1;
        return 0;
    }
    kl_ssize_t nw = conn_write(c, data, len);
    /* A full send buffer on plaintext is "nothing sent yet", as TLS reports WANT_WRITE: the
     * session keeps the tail and the want_write hook re-arms WRITE. -1 here is fatal to the
     * whole session (every stream), so it is reserved for real errors. */
    if (nw < 0 && !c->tls &&
        kl_sock_io_status(c->stream.ctx ? c->stream.ctx->sockets : NULL) == KL_IO_WOULD_BLOCK)
        return 0;
    return nw;
}

/* The session emits produced frame bytes here; route them through the output boundary. */
static kl_ssize_t h2_cb_send(void *ud, const void *data, size_t len) {
    KlHttp2ServerConn *h2c = ud;
    kl_ssize_t w = h2c->out_write(h2c->out_ctx, data, len);
    /* Output that moves is activity, as a read is: KEEL forgets a stream once its response is
     * submitted, so a connection whose download is still going out (flushed on write readiness)
     * would otherwise look idle and be timed out under it. */
    if (w > 0) {
        h2c->conn->last_active_ms = kl_monotonic_ms();
        /* The idle rule's send progress, on readiness only: there w is what the socket took (with
         * TLS, what the engine reports written, which the KlTls::write contract requires to be on
         * the socket, tls.h). On a completion loop w is what KEEL's own queue took, which
         * says nothing about the client: a client that never reads could keep it moving with the
         * acknowledgements of its own PINGs. There the engine's send_progress is the measure. */
        if (!h2c->conn->comp_driven) h2c->out_moved += (uint64_t)w;
    }
    return w;
}

/* ═══════════════════════════════════════════════════════════════════
 * Connection lifecycle
 * ═══════════════════════════════════════════════════════════════════ */

/* Free an h2 connection object that never became c->h2 (session destroyed too). */
static void h2_conn_abandon(KlHttp2ServerConn *h2c) {
    KlAllocator *alloc = h2c->alloc;
    h2_streams_release_all(h2c);                /* streams a fed leftover created: their storage */
    if (h2c->session && h2c->session->destroy)
        h2c->session->destroy(h2c->session);
    kl_free(alloc, h2c->streams, sizeof(KlHttp2ServerStream) * (size_t)h2c->max_streams);
    kl_free(alloc, h2c, sizeof(KlHttp2ServerConn));
}

/* Create the h2 connection object and its session, with no data fed. NULL on failure, with
 * everything freed (a session the factory returned is destroyed). */
static KlHttp2ServerConn *h2_conn_open(KlHttpConn *c, KlHttpRouter *router,
                                       KlHttp2ServerConfig *cfg) {
    KlAllocator *alloc = c->stream.alloc;

    KlHttp2ServerConn *h2c = kl_malloc(alloc, sizeof(KlHttp2ServerConn));
    if (!h2c) return NULL;
    memset(h2c, 0, sizeof(*h2c));

    h2c->conn = c;
    h2c->alloc = alloc;
    h2c->router = router;

    h2c->max_streams = cfg->max_concurrent_streams > 0
                       ? cfg->max_concurrent_streams
                       : KL_HTTP2_DEFAULT_MAX_STREAMS;

    if ((size_t)h2c->max_streams > SIZE_MAX / sizeof(KlHttp2ServerStream)) {
        kl_free(alloc, h2c, sizeof(KlHttp2ServerConn));
        return NULL;
    }
    size_t streams_size = sizeof(KlHttp2ServerStream) * (size_t)h2c->max_streams;
    h2c->streams = kl_malloc(alloc, streams_size);
    if (!h2c->streams) {
        kl_free(alloc, h2c, sizeof(KlHttp2ServerConn));
        return NULL;
    }
    memset(h2c->streams, 0, streams_size);

    h2c->callbacks.on_request = h2_cb_on_request;
    h2c->callbacks.on_data = h2_cb_on_data;
    h2c->callbacks.on_stream_end = h2_cb_on_stream_end;
    h2c->callbacks.on_stream_reset = h2_cb_on_stream_reset;
    h2c->callbacks.send = h2_cb_send;
    h2c->callbacks.read_body = h2_cb_read_body;
    h2c->callbacks.max_concurrent_streams = (uint32_t)h2c->max_streams;
    h2c->callbacks.initial_window_size = cfg->initial_window_size > 0
                                         ? (uint32_t)cfg->initial_window_size : 0;
    h2c->callbacks.max_header_list_size = KL_HTTP2_MAX_HEADER_LIST_SIZE;
    h2c->out_write = h2_out_conn_write;   /* the connection: socket or completion output queue */
    h2c->out_ctx = h2c;

    h2c->session = cfg->factory(alloc, &h2c->callbacks, h2c);
    if (!h2c->session ||
        !h2c->session->recv || !h2c->session->submit_response ||
        !h2c->session->want_write || !h2c->session->flush ||
        !h2c->session->shutdown || !h2c->session->destroy) {
        h2_conn_abandon(h2c);
        return NULL;
    }
    h2c->quiet_since_ms = h2c->sent_since_ms = kl_monotonic_ms();
    h2c->send_progress_seen = h2c->out_moved + c->stream.send_progress;
    if (h2c->session->stream_activity)
        h2c->activity_seen = h2c->session->stream_activity(h2c->session);
    return h2c;
}

int kl_http2_server_upgrade(KlHttpConn *c, KlHttpRouter *router, KlHttp2ServerConfig *cfg,
                          const char *leftover, size_t leftover_len) {
    KlHttp2ServerConn *h2c = h2_conn_open(c, router, cfg);
    if (!h2c) return KL_HTTP_CONN_CLOSED;

    if (leftover && leftover_len > 0) {
        kl_ssize_t r = h2c->session->recv(h2c->session, leftover, leftover_len);
        if (r < 0) {
            h2_conn_abandon(h2c);
            return KL_HTTP_CONN_CLOSED;
        }
    }

    (void)h2_flush(h2c);

    c->h2 = h2c;
    c->state = KL_HTTP_CONN_HTTP2;
    return KL_HTTP_CONN_HTTP2;
}

static const char h2c_101_response[] =
    "HTTP/1.1 101 Switching Protocols\r\n"
    "Connection: Upgrade\r\n"
    "Upgrade: h2c\r\n"
    "\r\n";

/* Hop-by-hop request headers that do not carry over to the HTTP/2 stream (RFC 7540 8.1.2.2). */
static int h2c_hop_by_hop(const char *name, size_t len) {
    static const char *const hop[] = { "connection", "upgrade", "http2-settings", "keep-alive",
                                       "proxy-connection", "transfer-encoding", "te" };
    for (size_t i = 0; i < sizeof(hop) / sizeof(hop[0]); i++)
        if (strlen(hop[i]) == len && kl_ascii_strncasecmp(name, hop[i], len) == 0) return 1;
    return 0;
}

/* RFC 7540 3.2: answer the upgrading HTTP/1.1 request on stream 1 of the new HTTP/2 connection.
 * The request (c->req) is still intact: this runs at header time, before any body is read. */
int kl_http2_server_upgrade_from_h1(KlHttpConn *c, KlHttpRouter *router,
                                  KlHttp2ServerConfig *cfg,
                                  const char *leftover, size_t leftover_len) {
    const KlHttpRequest *req = &c->req;

    /* Eligibility, decided before anything goes on the wire, so a decline can still be answered
     * over HTTP/1.1: exactly one HTTP2-Settings header, and no request body (the body would have
     * to be read in full before switching; RFC 9113 lets a server ignore the Upgrade instead). */
    const char *settings = NULL;
    size_t settings_len = 0;
    int n_settings = 0;
    for (int i = 0; i < req->num_headers; i++) {
        if (req->headers[i].name_len == 14 &&
            kl_ascii_strncasecmp(req->headers[i].name, "http2-settings", 14) == 0) {
            settings = req->headers[i].value;
            settings_len = req->headers[i].value_len;
            n_settings++;
        }
    }
    if (n_settings != 1 || req->content_length > 0 || req->chunked || !req->method || !req->path)
        return KL_HTTP2_UPGRADE_DECLINED;
    /* HTTP2-Settings is base64url of whole 6-byte settings (RFC 7540 3.2.1). Check its shape now,
     * while a bad one can still be answered over HTTP/1.1, rather than after the 101. */
    {
        size_t len = settings_len;
        while (len > 0 && settings[len - 1] == '=') len--;   /* padding is tolerated */
        for (size_t i = 0; i < len; i++) {
            char ch = settings[i];
            if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                  (ch >= '0' && ch <= '9') || ch == '-' || ch == '_'))
                return KL_HTTP2_UPGRADE_DECLINED;
        }
        if (len % 4 == 1 || ((len / 4) * 3 + (len % 4 ? len % 4 - 1 : 0)) % 6 != 0)
            return KL_HTTP2_UPGRADE_DECLINED;
    }
    if (req->path_len > SIZE_MAX / 4 || req->query_len > SIZE_MAX / 4)
        return KL_HTTP2_UPGRADE_DECLINED;

    KlHttp2ServerConn *h2c = h2_conn_open(c, router, cfg);
    if (!h2c) return KL_HTTP2_UPGRADE_DECLINED;
    if (!h2c->session->upgrade) {               /* the session cannot take over: stay HTTP/1.1 */
        h2_conn_abandon(h2c);
        return KL_HTTP2_UPGRADE_DECLINED;
    }

    /* Rebuild the request target (the server NUL-terminated the path where its '?' was). */
    size_t target_len = req->path_len + (req->query ? 1 + req->query_len : 0);
    char *target = kl_malloc(h2c->alloc, target_len + 1);
    if (!target) {
        h2_conn_abandon(h2c);
        return KL_HTTP2_UPGRADE_DECLINED;
    }
    memcpy(target, req->path, req->path_len);
    if (req->query) {
        target[req->path_len] = '?';
        memcpy(target + req->path_len + 1, req->query, req->query_len);
    }
    target[target_len] = '\0';

    /* Hand the settings to the session BEFORE the 101: it can still refuse them (a value out of
     * range, more settings than it takes), and a refusal is then a decline answered over HTTP/1.1.
     * The session writes nothing until it is flushed, so nothing reaches the wire before the 101. */
    int is_head = req->method_len == 4 && memcmp(req->method, "HEAD", 4) == 0;
    if (h2c->session->upgrade(h2c->session, settings, settings_len, is_head) != 0) {
        kl_free(h2c->alloc, target, target_len + 1);
        h2_conn_abandon(h2c);
        return KL_HTTP2_UPGRADE_DECLINED;
    }

    if (conn_write_all(c, h2c_101_response, sizeof(h2c_101_response) - 1) < 0) {
        kl_free(h2c->alloc, target, target_len + 1);
        h2_conn_abandon(h2c);
        return KL_HTTP_CONN_CLOSED;
    }

    c->h2 = h2c;
    c->state = KL_HTTP_CONN_HTTP2;

    /* Stream 1 is the upgrading request, through the same path as any HTTP/2 request. */
    const char *names[KL_MAX_HEADERS], *values[KL_MAX_HEADERS];
    size_t name_lens[KL_MAX_HEADERS], value_lens[KL_MAX_HEADERS];
    int nh = 0;
    for (int i = 0; i < req->num_headers && nh < KL_MAX_HEADERS; i++) {
        if (h2c_hop_by_hop(req->headers[i].name, req->headers[i].name_len)) continue;
        names[nh] = req->headers[i].name;
        name_lens[nh] = req->headers[i].name_len;
        values[nh] = req->headers[i].value;
        value_lens[nh] = req->headers[i].value_len;
        nh++;
    }
    h2c->upgrading = 1;                          /* its pre-body middleware already ran */
    /* The header arrays are filled for [0, nh) just above and h2_cb_on_request reads only those;
     * cppcheck assumes the loop may run zero times and flags the (then unread) arrays. */
    int rc = h2_cb_on_request(h2c, 1, req->method, req->method_len, target, target_len,
                              // cppcheck-suppress uninitvar
                              NULL, 0, names, values, name_lens, value_lens, nh);
    kl_free(h2c->alloc, target, target_len + 1);
    if (rc == 0 && h2_stream_find(h2c, 1))      /* not already answered by middleware */
        rc = h2_cb_on_stream_end(h2c, 1);
    h2c->upgrading = 0;
    /* Every close below is this event's, as in kl_internal_http2_server_feed: the streams end here, so their
     * producers hear of it now rather than when a completion close's queued output drains. c->h2
     * itself is freed by the connection's cleanup. A session whose flush failed while stream 1 was
     * answered can answer nothing more, so the leftover is not parsed: its requests would run
     * handlers for answers that could only be the close. */
    if (rc < 0 || h2c->failed) {
        h2_streams_release_all(h2c);
        return KL_HTTP_CONN_CLOSED;
    }

    if (leftover && leftover_len > 0 &&
        h2c->session->recv(h2c->session, leftover, leftover_len) < 0) {
        h2_streams_release_all(h2c);
        return KL_HTTP_CONN_CLOSED;
    }

    (void)h2_flush(h2c);
    return KL_HTTP_CONN_HTTP2;
}

/* Session-done: once the session (if it can report readiness) wants neither read nor write, it
 * has terminated: it sent a GOAWAY for a protocol violation, or finished a graceful shutdown (GOAWAY
 * out, no stream left). want_read is optional (NULL: legacy, stay open until the peer closes). */
static int h2_session_done(const KlHttp2ServerConn *h2c) {
    return h2c->session->want_read &&
           !h2c->session->want_read(h2c->session) &&
           !h2c->session->want_write(h2c->session);
}

/* A done session ends through the lingering half-close (kl_internal_http_conn_begin_linger), never a close:
 * the client's frames that cross the GOAWAY (PING, WINDOW_UPDATE, SETTINGS acknowledgements, the
 * normal case) would be unread input at the close, and a close over unread input is a reset that
 * drops the tail the kernel still holds of responses the server counts as sent. A done session has
 * no stream left; any the bookkeeping still holds are released (their producers told) first, so
 * nothing writes to the connection once it lingers. A failed session closes, as before. */
static KlHttpConnState h2_finish_done(KlHttpConn *c, KlHttpLingerKind kind) {
    KlHttp2ServerConn *h2c = c->h2;
    if (!h2c || !h2c->session || h2c->failed) return KL_HTTP_CONN_CLOSED;
    h2_streams_release_all(h2c);
    return kl_internal_http_conn_begin_linger(c, kind);
}

/* Transport-agnostic h2 core: feed already-received plaintext to the session (parse
 * frames + flush produced output). Shared by the readiness drive below and the
 * completion driver; see internal.h. */
KlHttpConnState kl_internal_http2_server_feed(KlHttpConn *c, const void *data, size_t len) {
    KlHttp2ServerConn *h2c = c->h2;
    if (!h2c || !h2c->session) return KL_HTTP_CONN_CLOSED;
    /* A failed session can answer nothing: its input would only run handlers for requests whose
     * answer is the close. */
    if (h2c->failed) return KL_HTTP_CONN_CLOSED;

    c->last_active_ms = kl_monotonic_ms();

    kl_ssize_t consumed = h2c->session->recv(h2c->session, data, len);
    if (consumed < 0) {               /* a fatal session error: the close is this event's, as below */
        h2_streams_release_all(h2c);
        return KL_HTTP_CONN_CLOSED;
    }

    /* A failed flush ends the streams here, inside the connection's own event and outside every
     * producer's call: a completion close then waits for the queued output, which a client that
     * stopped reading never takes, and the settle pass does not visit a closing connection. */
    if (h2_flush(h2c) < 0) {
        h2_streams_release_all(h2c);
        return KL_HTTP_CONN_CLOSED;
    }

    /* Session done: end it now rather than waiting until the peer times out. Flushed above, so
     * the GOAWAY is on its way; the linger lets it, and everything before it, arrive. */
    if (h2_session_done(h2c))
        return h2_finish_done(c, KL_HTTP_LINGER_AFTER_OUTPUT);

    return KL_HTTP_CONN_HTTP2;
}

int kl_http2_server_on_readable(KlHttpConn *c) {
    if (!c->h2 || !c->h2->session) return KL_HTTP_CONN_CLOSED;

    int drains = 0;
read_more:
    ;
    kl_ssize_t nr = conn_read(c, c->stream.read_buf, c->stream.read_cap);
    if (nr == 0 && c->tls)
        return KL_HTTP_CONN_HTTP2;   /* TLS WANT_READ: part of a record arrived; wait for it */
    if (nr <= 0) return KL_HTTP_CONN_CLOSED;

    KlHttpConnState st = kl_internal_http2_server_feed(c, c->stream.read_buf, (size_t)nr);
    if (st != KL_HTTP_CONN_HTTP2) return (int)st;

    if (c->tls && c->tls->pending(c->tls) > 0 && ++drains < 256)
        goto read_more;

    return KL_HTTP_CONN_HTTP2;
}

int kl_http2_server_on_writable(KlHttpConn *c) {
    KlHttp2ServerConn *h2c = c->h2;
    if (!h2c || !h2c->session) return KL_HTTP_CONN_CLOSED;

    if (h2_flush_ex(h2c, 1) < 0)
        return KL_HTTP_CONN_CLOSED;

    /* The last response of a graceful shutdown can finish here rather than after a read. */
    if (h2_session_done(h2c))
        return h2_finish_done(c, KL_HTTP_LINGER_AFTER_OUTPUT);

    return KL_HTTP_CONN_HTTP2;
}

void kl_http2_server_drain_shutdown(KlHttpConn *c) {
    KlHttp2ServerConn *h2c = c->h2;
    if (!h2c || !h2c->session || h2c->goaway_sent) return;

    h2c->session->shutdown(h2c->session);
    /* Outside the connection's events (the drain's progress step): held output, the GOAWAY or a
     * producer's, needs WRITE interest on readiness, or it waits for the client's next frame. */
    h2_flush_outside(h2c);
    h2c->goaway_sent = 1;
}

void kl_http2_server_cleanup(KlHttpConn *c) {
    KlHttp2ServerConn *h2c = c->h2;
    if (!h2c) return;

    h2_streams_release_all(h2c);   /* a streamed response's producer hears it was cut short */

    if (h2c->streams) {
        kl_free(h2c->alloc, h2c->streams,
                sizeof(KlHttp2ServerStream) * (size_t)h2c->max_streams);
    }

    if (h2c->session)
        h2c->session->destroy(h2c->session);

    kl_free(h2c->alloc, h2c, sizeof(KlHttp2ServerConn));
    c->h2 = NULL;
}

/* ── HTTP/2 server upgrade seam registration (http_proto_hooks.h) ─────────────────
 * The shared server core reaches HTTP/2 only through this table; installing it
 * both wires the core and forces server_h2.o out of the static archive. */
/* Readiness WRITE-interest predicate (h2 analogue of ws drain_pending): does the session
 * have queued output? Keeps http_server.c's rearm from peeking KlHttp2ServerConn internals. */
static int kl_http2_server_want_write_hook(const KlHttpConn *c) {
    return c->h2 && c->h2->session && c->h2->session->want_write(c->h2->session);
}

/* Idle for longer than timeout (the connection's read timeout): no stream open, and nothing a
 * request or response is made of has moved. With the session's stream_activity count, control
 * frames do not count: a client that only sends PINGs (or never opens its window for an answer)
 * would otherwise hold the slot for good, after its requests timed out as before them. Without
 * it, the older rule: no output pending and no byte read or written.
 *
 * Output still owed is not idle while the transport moves it: a buffered response's stream is
 * forgotten at submit, so its download is owed output and nothing else, and a slow reader takes
 * longer than timeout between two DATA frames handed over. Owed output is what the session holds
 * (want_write: sendable now, so not DATA a closed flow-control window holds back) or a completion
 * loop's queue holds; it moves when the socket takes bytes: on readiness what the session hands
 * the transport (a partial write counts), on a completion loop what a posted send moves (the
 * stream's send_progress; bytes merely added to KEEL's queue do not count). Once it
 * has not moved for timeout the transport refuses it (a client that does not read: a large
 * response, many small ones, acknowledgements of its own PINGs), and the activity rule decides,
 * as for any connection: timeout bounds a stalled transport here as it bounds an HTTP/1.1
 * response, so a reader whose window stays shut longer than that is cut off there too. A
 * completion engine counts a send when it completes: on IOCP a WSASend completes once Winsock has
 * taken all of it, so there the window runs from the last completed send of at most
 * KL_COMP_QUEUE_POST_MAX (256 KiB), and a reader slower than about that per timeout can be cut
 * off where a readiness loop, counting each partial write, keeps it. */
static int kl_http2_server_idle_hook(KlHttpConn *c, uint64_t now, uint64_t timeout) {
    KlHttp2ServerConn *h2c = c->h2;
    if (!h2c || !h2c->session) return 0;
    if (!h2c->session->stream_activity)
        return h2c->num_streams == 0 && !h2c->session->want_write(h2c->session) &&
               now - c->last_active_ms > timeout;
    uint64_t a = h2c->session->stream_activity(h2c->session);
    if (a != h2c->activity_seen) {
        h2c->activity_seen = a;
        h2c->quiet_since_ms = now;
    }
    uint64_t sent = h2c->out_moved + c->stream.send_progress;
    if (sent != h2c->send_progress_seen) {
        h2c->send_progress_seen = sent;
        h2c->sent_since_ms = now;
    }
    int owed = h2c->session->want_write(h2c->session) ||            /* the session holds output */
               c->comp_tlsq_appended != c->comp_tlsq_sent;          /* or a completion queue does */
    if (owed && !(now > h2c->sent_since_ms && now - h2c->sent_since_ms > timeout))
        return 0;                                    /* owed output the transport is still moving */
    return h2c->num_streams == 0 && now > h2c->quiet_since_ms &&
           now - h2c->quiet_since_ms > timeout;
}

/* A request that did not end in time. The stream's outcome is committed first: it is answered 408
 * (a session such as the nghttp2 adapter then resets the half-closed stream, RFC 9113 8.1), or
 * reset if the answer cannot be built or submitted, and its response is sealed and unbound from
 * the stream's sink, so nothing can begin, write, end or send an answer on it any more. Only then
 * does its reader hear, once, that the body was cut short: the request, the reader and the
 * response are still valid in on_error, and nothing done there reaches the client. The stream is
 * released after it, with what it buffered. The outcome is this stream's alone: no other stream
 * of the connection is touched. */
static void h2_request_timeout(KlHttp2ServerConn *h2c, KlHttp2ServerStream *s) {
    KlHttpBodyReader *br = (s->body_reader && !s->body_done) ? s->body_reader : NULL;
    s->body_done = 1;                          /* one on_error, and none from another path */
    s->answered = 1;                           /* terminal: nothing of its request runs any more */
    uint32_t id = s->stream_id;
    int rc = kl_http_response_error(&s->res, 408, "Request Timeout");
    if (rc == 0) rc = h2_submit_response(h2c, s);
    if (rc < 0 && h2c->session->reset_stream)
        (void)h2c->session->reset_stream(h2c->session, id, 8u /* CANCEL */);
    /* The seal. It decides the outcome only when no 408 could be built and the stream was reset:
     * kl_http_response_begin_stream would otherwise submit a head on the reset stream. Either half
     * refuses that begin alone: stream_ended in the response, or no sink to begin through (the
     * stream has no HTTP/1.1 wire either). With the 408 submitted it is defence in depth: the
     * sink's begin already refuses a submitted stream, and kl_http_response_send has no wire. */
    s->res.stream_ended = 1;
    s->res.stream_sink = NULL;
    s->res.stream_sink_ctx = NULL;
    if (br) br->on_error(br);
    h2_stream_destroy(h2c, s);
}

/* The request deadline, at stream granularity: every stream whose request is still arriving (its
 * head is in, its END_STREAM is not) for longer than body_timeout is timed out, as HTTP/1.1's body
 * deadline is: absolute from the head, whatever the client sends meanwhile (DATA, PINGs). A stream
 * the application answered (a streamed response that began before or after the request ended) is
 * the application's, not timed out here. Other streams are untouched. Streams are walked only once
 * the oldest request could be due, so a connection with none costs one comparison. */
static void h2_expire_requests(KlHttp2ServerConn *h2c, uint64_t now, uint64_t body_timeout) {
    if (h2c->req_oldest_ms == 0) return;
    if (now <= h2c->req_oldest_ms || now - h2c->req_oldest_ms <= body_timeout) return;
    uint64_t oldest = 0;
    int expired = 0;
    for (int i = 0; i < h2c->slots_hwm; i++) {
        KlHttp2ServerStream *s = &h2c->streams[i];
        if (!s->in_use || s->answered || s->streaming || s->req_start_ms == 0) continue;
        if (now > s->req_start_ms && now - s->req_start_ms > body_timeout) {
            h2_request_timeout(h2c, s);              /* slots never move: the walk goes on */
            expired = 1;
        } else if (oldest == 0 || s->req_start_ms < oldest) {
            oldest = s->req_start_ms;
        }
    }
    h2c->req_oldest_ms = oldest;
    /* Outside the connection's events: the 408s go out now, or on write readiness. */
    if (expired) h2_flush_outside(h2c);
}

/* The head deadline for a header block the session is still receiving (a request's head, or its
 * trailers): absolute from when the sweep first saw it, which is the loop iteration that read its
 * first frame. Nothing else may arrive on the connection until the block is complete (RFC 9113
 * 6.10) and its stream cannot be reset half way (the header compression state is the
 * connection's), so a block past header_timeout ends the connection, as HTTP/1.1 does. 1: close. */
static int h2_header_block_late(KlHttp2ServerConn *h2c, uint64_t now, uint64_t header_timeout) {
    uint64_t b = h2c->session->receiving_headers ? h2c->session->receiving_headers(h2c->session) : 0;
    if (b != h2c->hblock_seen) {                 /* a new block (or none): its clock starts now */
        h2c->hblock_seen = b;
        h2c->hblock_since_ms = now;
    }
    return b != 0 && header_timeout > 0 && now > h2c->hblock_since_ms &&
           now - h2c->hblock_since_ms > header_timeout;
}

static int kl_http2_server_expire_hook(KlHttpConn *c, uint64_t now, uint64_t body_timeout,
                                       uint64_t header_timeout) {
    KlHttp2ServerConn *h2c = c->h2;
    if (!h2c || !h2c->session || h2c->failed) return 0;
    h2_expire_requests(h2c, now, body_timeout);
    return h2_header_block_late(h2c, now, header_timeout);
}

/* Done: the session wants neither read nor write (a graceful GOAWAY with no stream left), or a
 * flush failed. The sweep closes such a connection at once, whatever its idle time; the close
 * (kl_http2_server_cleanup) tells every open stream's producer it was cut short. */
static int kl_http2_server_done_hook(const KlHttpConn *c) {
    return c->h2 && c->h2->session && (c->h2->failed || h2_session_done(c->h2));
}

/* The sweep ends a connection gracefully: the linger (DRAINING), or CLOSED for a failed session or
 * with the drain disabled. A done session's last output is owed to the client (the answer's
 * bounds); a timed-out one (`timed_out`: idle past its timeout, or a header block past its
 * deadline, its GOAWAY just out) only needs its GOAWAY to arrive (the drain's short bounds). */
static KlHttpConnState kl_http2_server_finish_hook(KlHttpConn *c, int timed_out) {
    return h2_finish_done(c, timed_out ? KL_HTTP_LINGER_NOTICE : KL_HTTP_LINGER_AFTER_OUTPUT);
}

/* Once per loop iteration, before the loop waits, on both event models (kl_internal_http_server_settle_h2):
 * the flush of output written from outside the connection's events, the retry of a body resume
 * that failed, and the release of a failed session's streams (each producer told once, `completed`
 * 0), for a failure first seen outside the connection's events (a failure inside them ends the
 * streams in kl_internal_http2_server_feed). Their streams end here, not when the connection is released: a
 * completion close waits for the queued output, which a client that stopped reading never takes.
 * The sweep then closes it (done). */
static void kl_http2_server_settle_hook(KlHttpConn *c) {
    KlHttp2ServerConn *h2c = c->h2;
    if (!h2c || !h2c->session) return;
    if (!h2c->failed) {
        int due = h2c->flush_due;
        for (int i = 0; !due && i < h2c->slots_hwm; i++)
            due = h2c->streams[i].in_use && h2c->streams[i].resume_due;
        if (due) h2_flush_outside(h2c);
    }
    if (h2c->failed && h2c->num_streams > 0) h2_streams_release_all(h2c);
}

/* Is something for the settle hook still to do: output that became due after its pass (a producer
 * that wrote from a writable edge or a close notification), or a failed session not yet settled?
 * A resume that failed again is not: it is retried on the next pass, not in a zero-wait loop. Or
 * is the session done, its end not yet begun (it became done outside its connection's events: the
 * drain's GOAWAY, the settle pass's flush)? The sweep after the wait ends it (finish), which takes
 * it out of the HTTP2 state, so this cannot keep the loop from waiting. */
static int kl_http2_server_settle_due_hook(const KlHttpConn *c) {
    const KlHttp2ServerConn *h2c = c->h2;
    if (!h2c || !h2c->session) return 0;
    return h2c->failed ? h2c->num_streams > 0 : (h2c->flush_due || h2_session_done(h2c));
}

static const KlHttp2ServerHooks kl_http2_server_hooks_table = {
    .upgrade         = kl_http2_server_upgrade,
    .upgrade_from_h1 = kl_http2_server_upgrade_from_h1,
    .on_readable     = kl_http2_server_on_readable,
    .on_writable     = kl_http2_server_on_writable,
    .want_write      = kl_http2_server_want_write_hook,
    .cleanup         = kl_http2_server_cleanup,
    .drain_shutdown  = kl_http2_server_drain_shutdown,
    .idle            = kl_http2_server_idle_hook,
    .done            = kl_http2_server_done_hook,
    .finish          = kl_http2_server_finish_hook,
    .settle          = kl_http2_server_settle_hook,
    .settle_due      = kl_http2_server_settle_due_hook,
    .expire          = kl_http2_server_expire_hook,
};

/* No GCC constructor auto-installing this. kl_http_server_init() calls every installer
 * explicitly and is the documented mechanism, so the constructor was a second lifecycle
 * mechanism for the same thing: redundant on GCC and unavailable under MSVC. kl_internal_proxy_hooks_install
 * never had one and works the same way, which is what confirmed the explicit path is sufficient. */
void kl_internal_http2_server_hooks_install(void) {
    kl_internal_http2_server_hooks_set(&kl_http2_server_hooks_table);
}


/* Every object type this file places in memory obtained from a KlAllocator. */
KL_STATIC_ASSERT_ALLOC_ALIGN(KlHttp2ServerConn);
KL_STATIC_ASSERT_ALLOC_ALIGN(KlHttp2ServerStream);
