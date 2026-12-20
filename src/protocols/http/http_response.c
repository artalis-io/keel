#include <keel/http_response.h>
#include <keel/tls.h>
#include <keel/event_ctx.h>
#include "socket.h"
#include "http_response_internal.h"
#include "drain_internal.h"     /* kl_internal_drain_write_taken: how much of a head left */
#include "platform.h"
#include "kl_cstr.h"          /* kl_ascii_strncasecmp: an existing Connection header */
#include "../../allocator_validate.h"   /* kl_allocator_ops_valid: valid-allocator gate */
#include <string.h>
/* Would-block / EINTR classified via the kl_sock_io_status seam (KlIoStatus), not
 * raw errno, so this TU carries no errno symbol into the freestanding archive. */
#include <stdint.h>
/* KlIoVec + the socket seam come from socket.h; sockaddr/TCP_NODELAY via
 * socket.h -> sockcompat.h. No raw net headers, and no platform iovec here;
 * scatter-gather uses the Keel-owned KlIoVec, translated to struct iovec/WSABUF
 * only inside the provider TUs. */

#define KL_HDR_INIT_CAP 512
#define KL_FILE_BUF_SIZE 8192   /* stack buffer for pread+write fallback */
#define KL_WRITE_SPIN_MAX 256  /* max retries on EAGAIN/WANT_WRITE before giving up */
#define KL_STREAM_WRITE_BUF_SIZE 4096
/* Default backpressure bound for streaming responses (SSE / chunked): the outbound stream
 * buffer holds unsent bytes when the client can't keep up. Bounded so a slow reader applies
 * backpressure to the producer instead of growing memory unboundedly. */
#define KL_STREAM_DRAIN_MAX (1u << 20)   /* 1 MiB */

/* ── Pre-built status lines: no snprintf in the hot path ─────────── */

typedef struct { const char *str; size_t len; } KlStatusLine;

#define SL(s) { (s), sizeof(s) - 1 }

/* "HTTP/1.1 NNN \r\n" for every code 100-599, built at compile time: the status line of a code
 * with no registered reason phrase. Static storage, since the line is sent by reference. */
#define KL_STATUS_LINE_BARE_LEN 15
#define SLB(h, t, u) "HTTP/1.1 " #h #t #u " \r\n"
#define SLB_TENS(h, t) SLB(h, t, 0), SLB(h, t, 1), SLB(h, t, 2), SLB(h, t, 3), SLB(h, t, 4), \
                       SLB(h, t, 5), SLB(h, t, 6), SLB(h, t, 7), SLB(h, t, 8), SLB(h, t, 9)
#define SLB_HUNDREDS(h) SLB_TENS(h, 0), SLB_TENS(h, 1), SLB_TENS(h, 2), SLB_TENS(h, 3), \
                        SLB_TENS(h, 4), SLB_TENS(h, 5), SLB_TENS(h, 6), SLB_TENS(h, 7), \
                        SLB_TENS(h, 8), SLB_TENS(h, 9)
static const char status_line_bare[500][KL_STATUS_LINE_BARE_LEN + 1] = {
    SLB_HUNDREDS(1), SLB_HUNDREDS(2), SLB_HUNDREDS(3), SLB_HUNDREDS(4), SLB_HUNDREDS(5)
};

static KlStatusLine status_line_for(int code) {
    switch (code) {
        case 200: return (KlStatusLine)SL("HTTP/1.1 200 OK\r\n");
        case 201: return (KlStatusLine)SL("HTTP/1.1 201 Created\r\n");
        case 202: return (KlStatusLine)SL("HTTP/1.1 202 Accepted\r\n");
        case 204: return (KlStatusLine)SL("HTTP/1.1 204 No Content\r\n");
        case 206: return (KlStatusLine)SL("HTTP/1.1 206 Partial Content\r\n");
        case 301: return (KlStatusLine)SL("HTTP/1.1 301 Moved Permanently\r\n");
        case 302: return (KlStatusLine)SL("HTTP/1.1 302 Found\r\n");
        case 303: return (KlStatusLine)SL("HTTP/1.1 303 See Other\r\n");
        case 304: return (KlStatusLine)SL("HTTP/1.1 304 Not Modified\r\n");
        case 307: return (KlStatusLine)SL("HTTP/1.1 307 Temporary Redirect\r\n");
        case 308: return (KlStatusLine)SL("HTTP/1.1 308 Permanent Redirect\r\n");
        case 400: return (KlStatusLine)SL("HTTP/1.1 400 Bad Request\r\n");
        case 401: return (KlStatusLine)SL("HTTP/1.1 401 Unauthorized\r\n");
        case 403: return (KlStatusLine)SL("HTTP/1.1 403 Forbidden\r\n");
        case 404: return (KlStatusLine)SL("HTTP/1.1 404 Not Found\r\n");
        case 405: return (KlStatusLine)SL("HTTP/1.1 405 Method Not Allowed\r\n");
        case 409: return (KlStatusLine)SL("HTTP/1.1 409 Conflict\r\n");
        case 410: return (KlStatusLine)SL("HTTP/1.1 410 Gone\r\n");
        case 413: return (KlStatusLine)SL("HTTP/1.1 413 Payload Too Large\r\n");
        case 415: return (KlStatusLine)SL("HTTP/1.1 415 Unsupported Media Type\r\n");
        case 422: return (KlStatusLine)SL("HTTP/1.1 422 Unprocessable Entity\r\n");
        case 429: return (KlStatusLine)SL("HTTP/1.1 429 Too Many Requests\r\n");
        case 500: return (KlStatusLine)SL("HTTP/1.1 500 Internal Server Error\r\n");
        case 502: return (KlStatusLine)SL("HTTP/1.1 502 Bad Gateway\r\n");
        case 503: return (KlStatusLine)SL("HTTP/1.1 503 Service Unavailable\r\n");
        case 504: return (KlStatusLine)SL("HTTP/1.1 504 Gateway Timeout\r\n");
        case 203: return (KlStatusLine)SL("HTTP/1.1 203 Non-Authoritative Information\r\n");
        case 205: return (KlStatusLine)SL("HTTP/1.1 205 Reset Content\r\n");
        case 207: return (KlStatusLine)SL("HTTP/1.1 207 Multi-Status\r\n");
        case 208: return (KlStatusLine)SL("HTTP/1.1 208 Already Reported\r\n");
        case 226: return (KlStatusLine)SL("HTTP/1.1 226 IM Used\r\n");
        case 300: return (KlStatusLine)SL("HTTP/1.1 300 Multiple Choices\r\n");
        case 305: return (KlStatusLine)SL("HTTP/1.1 305 Use Proxy\r\n");
        case 402: return (KlStatusLine)SL("HTTP/1.1 402 Payment Required\r\n");
        case 406: return (KlStatusLine)SL("HTTP/1.1 406 Not Acceptable\r\n");
        case 407: return (KlStatusLine)SL("HTTP/1.1 407 Proxy Authentication Required\r\n");
        case 408: return (KlStatusLine)SL("HTTP/1.1 408 Request Timeout\r\n");
        case 411: return (KlStatusLine)SL("HTTP/1.1 411 Length Required\r\n");
        case 412: return (KlStatusLine)SL("HTTP/1.1 412 Precondition Failed\r\n");
        case 414: return (KlStatusLine)SL("HTTP/1.1 414 URI Too Long\r\n");
        case 416: return (KlStatusLine)SL("HTTP/1.1 416 Range Not Satisfiable\r\n");
        case 417: return (KlStatusLine)SL("HTTP/1.1 417 Expectation Failed\r\n");
        case 421: return (KlStatusLine)SL("HTTP/1.1 421 Misdirected Request\r\n");
        case 423: return (KlStatusLine)SL("HTTP/1.1 423 Locked\r\n");
        case 424: return (KlStatusLine)SL("HTTP/1.1 424 Failed Dependency\r\n");
        case 425: return (KlStatusLine)SL("HTTP/1.1 425 Too Early\r\n");
        case 426: return (KlStatusLine)SL("HTTP/1.1 426 Upgrade Required\r\n");
        case 428: return (KlStatusLine)SL("HTTP/1.1 428 Precondition Required\r\n");
        case 431: return (KlStatusLine)SL("HTTP/1.1 431 Request Header Fields Too Large\r\n");
        case 451: return (KlStatusLine)SL("HTTP/1.1 451 Unavailable For Legal Reasons\r\n");
        case 501: return (KlStatusLine)SL("HTTP/1.1 501 Not Implemented\r\n");
        case 505: return (KlStatusLine)SL("HTTP/1.1 505 HTTP Version Not Supported\r\n");
        case 506: return (KlStatusLine)SL("HTTP/1.1 506 Variant Also Negotiates\r\n");
        case 507: return (KlStatusLine)SL("HTTP/1.1 507 Insufficient Storage\r\n");
        case 508: return (KlStatusLine)SL("HTTP/1.1 508 Loop Detected\r\n");
        case 510: return (KlStatusLine)SL("HTTP/1.1 510 Not Extended\r\n");
        case 511: return (KlStatusLine)SL("HTTP/1.1 511 Network Authentication Required\r\n");
        default:  break;
    }
    /* Any other final code goes out as itself with an empty reason phrase, which HTTP/1.1 allows
     * (status-line = HTTP-version SP status-code SP [ reason-phrase ]). A 1xx is interim and can
     * never be the final response this builder frames (100 Continue and 101 Switching Protocols
     * are written by their own paths), so it is sent as 500, as is a value that is not a status
     * code at all. */
    if (code >= 200 && code <= 599)
        return (KlStatusLine){ status_line_bare[code - 100], KL_STATUS_LINE_BARE_LEN };
    return (KlStatusLine)SL("HTTP/1.1 500 Internal Server Error\r\n");
}

/* ── Fast integer formatting: replaces snprintf for Content-Length ── */

static int format_uint(char *p, size_t n) {
    char tmp[21];  /* 20 digits max for 64-bit + safety margin */
    int ndigits = 0;
    if (n == 0) {
        *p = '0';
        return 1;
    }
    while (n > 0) {
        tmp[ndigits++] = '0' + (char)(n % 10);
        n /= 10;
    }
    for (int i = ndigits - 1; i >= 0; i--)
        *p++ = tmp[i];
    return ndigits;
}

/* The largest file body the send paths can carry: they count the head's Content-Length and the
 * bytes still to send in size_t, so on a 32-bit build a larger file would be announced and sent
 * truncated (2^32 + N bytes as N). Such a response is refused at its head, before any byte goes
 * out: the send fails and the connection closes. A variable, not a constant, so the 32-bit bound
 * can be exercised on a 64-bit host (http_response_internal.h). */
uint64_t kl_internal_http_response_file_max = (uint64_t)SIZE_MAX;

static int res_file_size_ok(const KlHttpResponse *res) {
    return res->file_size <= kl_internal_http_response_file_max;
}

/* "Content-Length: <n>\r\n" into buf, returns total length */
static int format_content_length(char *buf, size_t n) {
    memcpy(buf, "Content-Length: ", 16);
    int dlen = format_uint(buf + 16, n);
    buf[16 + dlen] = '\r';
    buf[17 + dlen] = '\n';
    return 18 + dlen;
}

/* "<hex>\r\n" into buf, returns total length */
static int format_chunk_hdr(char *buf, size_t n) {
    static const char hex[] = "0123456789abcdef";
    char tmp[16];
    int ndigits = 0;
    size_t v = n;
    do {
        tmp[ndigits++] = hex[v & 0xf];
        v >>= 4;
    } while (v > 0);
    char *p = buf;
    for (int i = ndigits - 1; i >= 0; i--)
        *p++ = tmp[i];
    *p++ = '\r';
    *p++ = '\n';
    return ndigits + 2;
}

/* ── Header buffer management ────────────────────────────────────── */

/* 1 when there is no response (NULL) or it has no header buffer: kl_http_response_free() released
 * it (or init failed) and neither init nor reset has allocated it again. Every setter below (status,
 * header, body, file, json, error, and body_compress) refuses it before it changes anything, so a
 * NULL response is refused as a released one is, never dereferenced; growing a zero
 * capacity would double 0 into a kl_realloc(p, 0), which the allocator contract forbids (and which
 * frees p on some C libraries). The send paths need no buffer test: kl_http_response_free leaves no
 * write target (res_has_wire) and a sealed stream (stream_ended), so send, enable_drain,
 * begin_stream and end_stream already refuse a released response. */
int kl_internal_http_response_released(const KlHttpResponse *res) {
    return !res || !res->hdr_buf || res->hdr_cap == 0;
}

/* ── Init / Reset / Free ─────────────────────────────────────────── */

int kl_http_response_init(KlHttpResponse *res, KlAllocator *alloc) {
    memset(res, 0, sizeof(*res));
    /* A NULL/malformed allocator is invalid here (no documented default). Reject after
     * zeroing res (its deterministic failure state) and before the first allocation. */
    if (!kl_allocator_ops_valid(alloc)) return -1;
    res->alloc = alloc;
    res->status = 200;
    res->file_fd = -1;
    res->hdr_buf = kl_malloc(alloc, KL_HDR_INIT_CAP);
    if (!res->hdr_buf) return -1;
    res->hdr_cap = KL_HDR_INIT_CAP;
    return 0;
}

void kl_http_response_reset(KlHttpResponse *res) {
    /* Close file descriptor if one was set for sendfile */
    if (res->file_fd >= 0) {
        kl_plat_file_close(res->file_fd);
    }
    /* Free owned body copy if any */
    if (res->body_owned) {
        kl_free(res->alloc, res->body_owned, res->body_owned_size);
    }
    /* Free drain buffer if enabled */
    if (res->drain_enabled) {
        kl_drain_free(&res->drain);
    }

    /* Fast reinit for keep-alive: reuses header buffer, no alloc */
    char *buf = res->hdr_buf;
    size_t cap = res->hdr_cap;
    KlAllocator *alloc = res->alloc;
    KlSocketHandle conn_fd = res->conn_fd;   /* pointer-width: a Windows SOCKET does not fit an int */
    KlTls *tls = res->tls;
    struct KlEventCtx *ctx = res->ctx;
    int own = res->stream_inflight;          /* the pooled-connection mark, like the bindings */

    memset(res, 0, sizeof(*res));
    res->alloc = alloc;
    res->conn_fd = conn_fd;
    res->tls = tls;
    res->ctx = ctx;
    res->stream_inflight = own;
    res->status = 200;
    res->file_fd = -1;
    res->hdr_buf = buf;
    res->hdr_cap = cap;
    /* A response kl_http_response_free() released has no header buffer: allocate it again, as init
     * does, so a reset response is usable whatever came before. If that fails (or there is no valid
     * allocator), the response stays released and every write on it is refused. */
    if (kl_internal_http_response_released(res) && kl_allocator_ops_valid(alloc)) {
        res->hdr_buf = kl_malloc(alloc, KL_HDR_INIT_CAP);
        res->hdr_cap = res->hdr_buf ? KL_HDR_INIT_CAP : 0;
    }
}

void kl_http_response_free(KlHttpResponse *res) {
    if (res->file_fd >= 0) {
        kl_plat_file_close(res->file_fd);
        res->file_fd = -1;
    }
    if (res->body_owned) {
        kl_free(res->alloc, res->body_owned, res->body_owned_size);
        res->body_owned = NULL;
        res->body_owned_size = 0;
    }
    if (res->drain_enabled) {
        kl_drain_free(&res->drain);
        res->drain_enabled = 0;
    }
    if (res->hdr_buf) {
        kl_free(res->alloc, res->hdr_buf, res->hdr_cap);
        res->hdr_buf = NULL;
    }
    /* A released response has no stream and no write target: every stream call on it answers
     * CLOSED (or -1) and writes nothing, rather than reading a stream state that outlived its
     * buffers (a released stream used to answer ERROR, and the legacy writer spun on a socket
     * handle that was no longer this response's). Only the allocator is kept: a pooled connection
     * initializes the response again with it before its next request. */
    KlAllocator *alloc = res->alloc;
    memset(res, 0, sizeof(*res));
    res->alloc = alloc;
    res->conn_fd = KL_INVALID_SOCKET;
    res->file_fd = -1;
    res->status = 200;
    res->stream_ended = 1;   /* sealed: a stale begin_stream is refused before it changes anything */
}

/* ── Public API ──────────────────────────────────────────────────── */

/* The response's head is committed: any part of it was written (headers_sent, set by the first write
 * of a head, and by a begun stream's head written or queued, a begin that failed after part of it
 * left included (begin_failed); send_offset, a buffered send's
 * progress), or it was handed to an output driver that writes it later (head_committed: its head
 * assembled for sending, in
 * kl_internal_http_response_build_iovec or the file head of kl_internal_http_response_send_driven, or an HTTP/2 stream's
 * answer submitted). From then on its layout and its body are fixed: every setter, the header, the
 * status, enable_drain and every begin refuse it before they change anything. This is the one test
 * they make (public: http_response.h). Monotonic: nothing but kl_http_response_reset,
 * kl_http_response_free and kl_http_response_init clears the three fields.
 * Duplicated, narrower: conn_head_committed (http_connection.c) tests headers_sent and send_offset
 * only, for the connection's own keep-alive decisions; unifying the two is deferred. */
/* send_offset > 0 implies headers_sent on every current path (the buffered send sets both); the term
 * is kept so the predicate stays a superset of conn_head_committed, which tests the same two fields. */
int kl_http_response_committed(const KlHttpResponse *res) {
    return res && (res->headers_sent || res->send_offset > 0 || res->head_committed);
}

int kl_http_response_status(KlHttpResponse *res, int code) {
    if (kl_internal_http_response_released(res) || kl_http_response_committed(res)) return -1;
    res->status = code;
    return 0;
}

/* Reject strings containing \r or \n to prevent header injection */
static int contains_crlf(const char *s, size_t len) {
    for (size_t i = 0; i < len; i++)
        if (s[i] == '\r' || s[i] == '\n') return 1;
    return 0;
}

/* Room for `extra` more header bytes, doubling the buffer. The fallible step of every header change,
 * taken before anything changes: on -1 the buffer, its length and its contents are as they were (a
 * failed realloc keeps the old block). Capacity is not configuration. The released test is defence
 * in depth (the setters refuse a released response first): it is where a zero capacity would be
 * doubled into kl_realloc(p, 0). */
static int hdr_reserve(KlHttpResponse *res, size_t extra) {
    if (kl_internal_http_response_released(res)) return -1;
    if (extra > SIZE_MAX - res->hdr_len) return -1;
    while (res->hdr_len + extra > res->hdr_cap) {
        if (res->hdr_cap > SIZE_MAX / 2) return -1;
        size_t new_cap = res->hdr_cap * 2;
        char *new_buf = kl_realloc(res->alloc, res->hdr_buf, res->hdr_cap, new_cap);
        if (!new_buf) return -1;
        res->hdr_buf = new_buf;
        res->hdr_cap = new_cap;
    }
    return 0;
}

/* Append "name: value\r\n" into room hdr_reserve made: cannot fail. */
static void hdr_put(KlHttpResponse *res, const char *name, size_t nl, const char *value, size_t vl) {
    char *p = res->hdr_buf + res->hdr_len;
    memcpy(p, name, nl);           p += nl;
    memcpy(p, ": ", 2);            p += 2;
    memcpy(p, value, vl);          p += vl;
    memcpy(p, "\r\n", 2);
    res->hdr_len += nl + vl + 4;
}

/* The length of the line "name: value\r\n", or 0 when it would overflow. */
static size_t hdr_line_len(size_t nl, size_t vl) {
    if (nl > SIZE_MAX / 4 || vl > SIZE_MAX / 4) return 0;
    return nl + vl + 4;
}

/* ── Header ownership ────────────────────────────────────────────────────────────────────────────
 * Which lines are derived (http_response_internal.h, I1-I3): one bit per field, and a set bit names
 * a unique line, so a line's provenance needs no per-line mark. */

static const char *const drv_name[] = { "Content-Type", "Content-Encoding", "Vary", "Cache-Control" };
static const int drv_bit[] = { KL_HDR_DRV_CT, KL_HDR_DRV_CE, KL_HDR_DRV_VARY, KL_HDR_DRV_CC };

/* The framing fields: the only names kl_internal_http_response_header_framework() writes, one line each. */
static const char *const fw_name[] = { "Transfer-Encoding" };

/* The reserve beside KL_HTTP_RESPONSE_MAX_HEADERS (http_response_internal.h) is counted from these
 * tables: a field added to one of them without raising its count there fails here. */
_Static_assert(sizeof drv_name / sizeof drv_name[0] == KL_HDR_DERIVED_LINES,
               "a derived field needs its line in KL_HDR_DERIVED_LINES");
_Static_assert(sizeof drv_bit / sizeof drv_bit[0] == KL_HDR_DERIVED_LINES,
               "one ownership bit per derived field");
_Static_assert(KL_HDR_DRV_ALL == (1 << KL_HDR_DERIVED_LINES) - 1,
               "the KL_HDR_DRV_* bits are the derived fields, one each");
_Static_assert(sizeof fw_name / sizeof fw_name[0] == KL_HDR_FRAMEWORK_LINES,
               "a framing field needs its line in KL_HDR_FRAMEWORK_LINES");
_Static_assert(KL_HDR_MAX_LINES == KL_HTTP_RESPONSE_MAX_HEADERS + KL_HDR_DERIVED_LINES +
               KL_HDR_FRAMEWORK_LINES, "the block bound is the application bound plus the reserve");

static int name_is(const char *name, size_t nl, const char *field) {
    size_t fl = strlen(field);
    return nl == fl && kl_ascii_strncasecmp(name, field, fl) == 0;
}

/* The end of the line starting at i: past its LF (every line is "name: value\r\n"). */
static size_t line_end(const KlHttpResponse *res, size_t i) {
    size_t e = i;
    while (e < res->hdr_len && res->hdr_buf[e] != '\n') e++;
    return e < res->hdr_len ? e + 1 : e;
}

/* 1 when the comma-separated list value[0, len) lists `tok` (case-insensitive, optional whitespace). */
static int lists_token(const char *v, size_t len, const char *tok) {
    size_t tl = strlen(tok), i = 0;
    while (i < len) {
        while (i < len && (v[i] == ' ' || v[i] == '\t' || v[i] == ',')) i++;
        size_t t = i;
        while (i < len && v[i] != ',') i++;
        size_t e = i;
        while (e > t && (v[e - 1] == ' ' || v[e - 1] == '\t' || v[e - 1] == '\r' || v[e - 1] == '\n'))
            e--;
        if (e - t == tl && kl_ascii_strncasecmp(v + t, tok, tl) == 0) return 1;
    }
    return 0;
}

/* 1 when the line [i, end) is a line of field k: named drv_name[k] and, for Vary, listing
 * Accept-Encoding. */
static int line_of_field(const KlHttpResponse *res, size_t i, size_t end, int k) {
    const char *name = drv_name[k];
    size_t nl = strlen(name);
    if (end - i <= nl || res->hdr_buf[i + nl] != ':' ||
        kl_ascii_strncasecmp(res->hdr_buf + i, name, nl) != 0)
        return 0;
    if (drv_bit[k] != KL_HDR_DRV_VARY) return 1;
    return lists_token(res->hdr_buf + i + nl + 1, end - i - nl - 1, "Accept-Encoding");
}

/* The first line of field k: 1 with [*ls, *le), or 0. */
static int find_field(const KlHttpResponse *res, int k, size_t *ls, size_t *le) {
    size_t i = 0;
    while (i < res->hdr_len) {
        size_t e = line_end(res, i);
        if (line_of_field(res, i, e, k)) { *ls = i; *le = e; return 1; }
        i = e;
    }
    return 0;
}

static int drv_index(int bit) {
    for (int k = 0; k < KL_HDR_DERIVED_LINES; k++) if (drv_bit[k] == bit) return k;
    return -1;
}

int kl_internal_http_response_app_holds(const KlHttpResponse *res, int bit) {
    int k = drv_index(bit);
    size_t ls, le;
    if (!res || k < 0 || (res->hdr_derived & bit)) return 0;   /* set: by I1/I2 the only such line is derived */
    return find_field(res, k, &ls, &le);
}

int kl_internal_http_response_line_derived(const KlHttpResponse *res, size_t off, size_t len) {
    if (!res || off > res->hdr_len || len > res->hdr_len - off) return 0;
    for (int k = 0; k < KL_HDR_DERIVED_LINES; k++)
        if ((res->hdr_derived & drv_bit[k]) && line_of_field(res, off, off + len, k)) return 1;
    return 0;
}

/* Remove the derived line of field k (its bit is set, so it exists and is unique) and clear the bit. */
static void drop_derived_field(KlHttpResponse *res, int k) {
    size_t ls, le;
    if (find_field(res, k, &ls, &le)) {
        memmove(res->hdr_buf + ls, res->hdr_buf + le, res->hdr_len - le);
        res->hdr_len -= le - ls;
    }
    res->hdr_derived &= ~drv_bit[k];
}

int kl_internal_http_response_derive(KlHttpResponse *res, const KlHttpDerived *d) {
    if (kl_internal_http_response_released(res)) return -1;   /* NULL or released: refused, nothing read */
    const char *val[KL_HDR_DERIVED_LINES] = { NULL, NULL, NULL, NULL };
    if (d) {
        val[0] = d->content_type;
        val[1] = d->content_encoding;
        val[2] = d->vary_accept_encoding ? "Accept-Encoding" : NULL;
        val[3] = d->cache_control;
    }
    /* The block's own bound first, before any line is read: what it would add must be countable
     * (a header block can never reach it, so this refuses nothing a real response holds). */
    size_t most = 0;
    for (int k = 0; k < KL_HDR_DERIVED_LINES; k++) {
        if (!val[k]) continue;
        size_t line = hdr_line_len(strlen(drv_name[k]), strlen(val[k]));
        if (line == 0 || line > SIZE_MAX / 8) return -1;
        most += line;
    }
    if (most > SIZE_MAX - res->hdr_len) return -1;
    /* What it adds, and what it removes (every line derived from the previous body). */
    size_t need = 0, freed = 0;
    int add = 0;
    for (int k = 0; k < KL_HDR_DERIVED_LINES; k++) {
        size_t ls, le;
        if ((res->hdr_derived & drv_bit[k]) && find_field(res, k, &ls, &le)) freed += le - ls;
        if (!val[k]) continue;
        size_t vl = strlen(val[k]);
        if (contains_crlf(val[k], vl)) return -1;
        if (kl_internal_http_response_app_holds(res, drv_bit[k])) continue;    /* the application's stands */
        need += hdr_line_len(strlen(drv_name[k]), vl);
        add |= drv_bit[k];
    }
    /* The fallible step, before any change. */
    if (need > freed && hdr_reserve(res, need - freed) < 0) return -1;
    for (int k = 0; k < KL_HDR_DERIVED_LINES; k++)
        if (res->hdr_derived & drv_bit[k]) drop_derived_field(res, k);
    for (int k = 0; k < KL_HDR_DERIVED_LINES; k++)
        if (add & drv_bit[k]) {
            hdr_put(res, drv_name[k], strlen(drv_name[k]), val[k], strlen(val[k]));
            res->hdr_derived |= drv_bit[k];
        }
    return 0;
}

/* 1 when the line [i, end) is a line of the field `name` (its name, then ':'). */
static int line_named(const KlHttpResponse *res, size_t i, size_t end, const char *name) {
    size_t nl = strlen(name);
    return end - i > nl && res->hdr_buf[i + nl] == ':' &&
           kl_ascii_strncasecmp(res->hdr_buf + i, name, nl) == 0;
}

/* 1 when the line [i, end) is a framing line (a field of fw_name). */
static int line_framework(const KlHttpResponse *res, size_t i, size_t end) {
    for (size_t j = 0; j < sizeof fw_name / sizeof fw_name[0]; j++)
        if (line_named(res, i, end, fw_name[j])) return 1;
    return 0;
}

int kl_internal_http_response_hdr_lines(const KlHttpResponse *res) {
    if (kl_internal_http_response_released(res)) return 0;
    int n = 0;
    for (size_t i = 0; i < res->hdr_len; i = line_end(res, i)) n++;
    return n;
}

/* Application lines: every line less the framing ones and the derived ones (a set bit names one
 * unique line, I1/I2). An application line is never framing: kl_http_response_header() refuses
 * those names. */
int kl_internal_http_response_app_fields(const KlHttpResponse *res) {
    if (kl_internal_http_response_released(res)) return 0;
    int n = 0;
    for (size_t i = 0; i < res->hdr_len;) {
        size_t e = line_end(res, i);
        if (!line_framework(res, i, e)) n++;
        i = e;
    }
    for (int k = 0; k < KL_HDR_DERIVED_LINES; k++)
        if (res->hdr_derived & drv_bit[k]) n--;
    return n;
}

int kl_internal_http_response_header_framework(KlHttpResponse *res, const char *name, const char *value) {
    if (!name || !value || kl_internal_http_response_released(res)) return -1;
    size_t nl = strlen(name), vl = strlen(value);
    if (contains_crlf(name, nl) || contains_crlf(value, vl)) return -1;
    /* Only a framing field, once: the bound KL_HDR_FRAMEWORK_LINES counts on it. */
    int known = 0;
    for (size_t j = 0; j < sizeof fw_name / sizeof fw_name[0]; j++)
        if (name_is(name, nl, fw_name[j])) known = 1;
    if (!known) return -1;
    for (size_t i = 0; i < res->hdr_len;) {
        size_t e = line_end(res, i);
        if (line_named(res, i, e, name)) return -1;
        i = e;
    }
    size_t line = hdr_line_len(nl, vl);
    if (line == 0 || hdr_reserve(res, line) < 0) return -1;
    hdr_put(res, name, nl, value, vl);
    return 0;
}

int kl_http_response_header(KlHttpResponse *res, const char *name, const char *value) {
    if (!name || !value || kl_internal_http_response_released(res) || kl_http_response_committed(res))
        return -1;
    size_t name_len = strlen(name);
    size_t value_len = strlen(value);
    if (contains_crlf(name, name_len) || contains_crlf(value, value_len))
        return -1;
    /* An empty name, or one with a ':', is refused: the line's name is what precedes its first ':',
     * so such a name would make a line of another field (or of none) than the one checked below,
     * and the ownership invariants (http_response_internal.h, I1/I2) identify a field's lines by
     * that name. No other field-name validation is made here (deferred). */
    if (name_len == 0) return -1;
    for (size_t i = 0; i < name_len; i++)
        if (name[i] == ':') return -1;
    /* Framing fields are the framework's: it derives them from the body when the head is built. */
    if (name_is(name, name_len, "Content-Length") || name_is(name, name_len, "Transfer-Encoding"))
        return -1;
    /* The derived field this application value supersedes, if any. Content-Encoding is not
     * superseded: a derived one labels a body compression encoded, and another label would
     * misdescribe it. */
    int k = -1;
    if (name_is(name, name_len, "Content-Encoding")) {
        if (res->hdr_derived & KL_HDR_DRV_CE) return -1;
    } else if (name_is(name, name_len, "Content-Type")) {
        k = 0;
    } else if (name_is(name, name_len, "Cache-Control")) {
        k = 3;
    } else if (name_is(name, name_len, "Vary") &&
               lists_token(value, value_len, "Accept-Encoding")) {
        k = 2;
    }
    size_t line = hdr_line_len(name_len, value_len);
    if (line == 0 || line > SIZE_MAX - res->hdr_len) return -1;   /* the bound, before any line is read */
    /* The field-count bound: every accepted call adds one application line, a supersede included
     * (it turns a derived line into the application's), so the response is full at the bound. */
    if (kl_internal_http_response_app_fields(res) >= KL_HTTP_RESPONSE_MAX_HEADERS) return -1;
    size_t freed = 0, ls, le;
    int supersede = k >= 0 && (res->hdr_derived & drv_bit[k]) && find_field(res, k, &ls, &le);
    if (supersede) freed = le - ls;
    if (line > freed && hdr_reserve(res, line - freed) < 0)
        return -1;                                       /* the only fallible step: nothing changed */
    if (k >= 0 && (res->hdr_derived & drv_bit[k])) drop_derived_field(res, k);
    hdr_put(res, name, name_len, value, value_len);
    return 0;
}

/* A file body's descriptor is the response's from kl_http_response_file until the body is
 * replaced, reset or freed. A setter that replaces it with any other body closes it here, once,
 * and only when the new body is in place: a refused or failed setter changes nothing. */
void kl_internal_http_response_drop_file(KlHttpResponse *res) {
    if (res->file_fd >= 0) kl_plat_file_close(res->file_fd);
    res->file_fd = -1;
}

/* Install a buffered body (borrowed): the infallible tail of every buffered setter. */
static void res_set_buffer(KlHttpResponse *res, const char *data, size_t len) {
    kl_internal_http_response_drop_file(res);
    res->body_mode = KL_HTTP_BODY_BUFFER;
    res->body = data;
    res->body_len = len;
}

void kl_http_response_body_borrow(KlHttpResponse *res, const char *data, size_t len) {
    if (len > 0 && !data) return;
    if (kl_internal_http_response_released(res) || kl_http_response_committed(res)) return;
    (void)kl_internal_http_response_derive(res, NULL);   /* the previous body's metadata goes: cannot fail */
    res_set_buffer(res, data, len);
}

int kl_http_response_body_copy(KlHttpResponse *res, const char *data, size_t len) {
    if (len > 0 && !data) return -1;
    if (kl_internal_http_response_released(res) || kl_http_response_committed(res)) return -1;

    /* Contract (http_response.h): on -1 the response is unchanged, and data may point into the
     * response's current body. The new body is complete before the response's owned body is
     * released. The copy is the only fallible step. */
    char *owned = NULL;
    if (len > 0) {
        owned = kl_malloc(res->alloc, len);
        if (!owned) return -1;
        memcpy(owned, data, len);
    }

    (void)kl_internal_http_response_derive(res, NULL);   /* nothing to add: cannot fail */
    if (res->body_owned)
        kl_free(res->alloc, res->body_owned, res->body_owned_size);
    res->body_owned = owned;
    res->body_owned_size = len;
    res_set_buffer(res, owned ? owned : "", len);
    return 0;
}

void kl_http_response_file(KlHttpResponse *res, int fd, uint64_t size) {
    if (kl_internal_http_response_released(res) || kl_http_response_committed(res)) return;
    (void)kl_internal_http_response_derive(res, NULL);   /* nothing to add: cannot fail */
    if (res->file_fd != fd) kl_internal_http_response_drop_file(res);   /* the same one again: kept */
    res->body_mode = KL_HTTP_BODY_FILE;
    res->file_fd = fd;
    res->file_size = size;
    res->file_offset = 0;
}

/* json and error: the derived Content-Type replaces the previous body's metadata first. It is the
 * only step that can fail (room for the line), and it changes nothing when it does; the status and
 * the body cannot fail after the refusals that precede them. So on -1 the status, the headers, the
 * derived marks and the body (a file body's descriptor, an owned body) are exactly as before. */
static int res_set_typed(KlHttpResponse *res, int code, const char *ctype, const char *data,
                         size_t len) {
    const KlHttpDerived d = { .content_type = ctype };
    if (kl_internal_http_response_derive(res, &d) < 0) return -1;
    kl_http_response_status(res, code);
    res_set_buffer(res, data, len);
    return 0;
}

int kl_http_response_json(KlHttpResponse *res, int code, const char *json, size_t len) {
    /* NULL with a length is refused as kl_http_response_body_copy refuses it, before the status or
     * a header changes. */
    if (len > 0 && !json) return -1;
    if (kl_internal_http_response_released(res) || kl_http_response_committed(res))
        return -1;                                        /* refused before anything changes */
    return res_set_typed(res, code, "application/json", json, len);
}

int kl_http_response_error(KlHttpResponse *res, int code, const char *message) {
    if (kl_internal_http_response_released(res) || kl_http_response_committed(res))
        return -1;                                        /* refused before anything changes */
    if (!message) message = "";
    return res_set_typed(res, code, "text/plain", message, strlen(message));
}

/* The socket provider for a response (ctx->sockets; NULL = POSIX). */
static inline const KlSocketProvider *res_provider(const KlHttpResponse *res) {
    return res->ctx ? res->ctx->sockets : NULL;
}

/* Whether this response has anything an HTTP/1.1 response can be written to: a raw socket, or a TLS
 * session to encrypt into. The entry points below that emit HTTP/1.1 framing *as they are called*
 * (begin_stream, end_stream, enable_drain, send) refuse when it is false, so a response that was
 * never bound to an HTTP/1.1 transport cannot put one on some other transport's wire. That is the
 * state of an HTTP/2 stream's response (http2_server.c gives it no target, because there the session
 * owns the connection and frames it) and of any response the caller never connected to a socket. It
 * mirrors the policy the completion axis already applies to a streamed response that is not a pooled
 * connection's own: kl_internal_http_comp_stream_write() refuses it rather than treat it as some connection
 * it is not part of. Validity is kl_handle_valid(), never `< 0`: the handle is pointer-width and the
 * invalid sentinel is not negative on every platform. */
static inline int res_has_wire(const KlHttpResponse *res) {
    return res->tls || kl_handle_valid(res->conn_fd);
}

/* Vectored write through the socket provider: the raw writev() when the provider
 * supports vectored I/O (POSIX / NULL), else a serialized kl_sock_send over the
 * iov. Same return contract as writev (bytes written, -1 on error, errno set). */
static kl_ssize_t seam_writev(const KlSocketProvider *p, KlSocketHandle fd,
                           const KlIoVec *iov, int iovcnt) {
    if (!p || p->ops->writev)                     /* NULL=POSIX, or a writev op */
        return kl_sock_writev(p, fd, iov, iovcnt);
    kl_ssize_t total = 0;                            /* no writev op → serialize */
    for (int i = 0; i < iovcnt; i++) {
        size_t off = 0;
        while (off < iov[i].len) {
            kl_ssize_t nw = kl_sock_send(p, fd, (char *)iov[i].base + off,
                                      iov[i].len - off);
            if (nw < 0) return total > 0 ? total : -1;   /* errno from send */
            if (nw == 0) return total;
            off += (size_t)nw;
            total += nw;
        }
    }
    return total;
}

/* ── try_writev: single attempt, returns bytes written ──────────── */

static kl_ssize_t try_writev(const KlSocketProvider *p, KlSocketHandle fd, KlTls *tls,
                          KlIoVec *iov, int iovcnt) {
    if (!tls) {
        kl_ssize_t nw = seam_writev(p, fd, iov, iovcnt);
        if (nw < 0) {
            KlIoStatus st = kl_sock_io_status(p);
            if (st == KL_IO_WOULD_BLOCK || st == KL_IO_INTERRUPTED) return 0;
        }
        return nw;
    }
    /* TLS: write first non-empty segment */
    for (int i = 0; i < iovcnt; i++) {
        if (iov[i].len == 0) continue;
        kl_ssize_t nw = tls->write(tls, fd, iov[i].base, iov[i].len);
        if (nw < 0) return -1;
        return nw;  /* 0 = WANT_WRITE, >0 = bytes written */
    }
    return 0;
}

/* ── stream_writev_all: spin-write for streaming (small chunks) ── */

/* `*sent` (when non-NULL) counts the bytes that went out, also on failure: a write cut off part way
 * has put some of them on the wire. */
static int stream_writev_sent(const KlSocketProvider *p, KlSocketHandle fd, KlTls *tls,
                              KlIoVec *iov, int iovcnt, size_t *sent) {
    int spins = 0;
    size_t total = 0;
    if (sent) *sent = 0;

    if (!tls) {
        while (iovcnt > 0) {
            kl_ssize_t nw = seam_writev(p, fd, iov, iovcnt);
            if (nw < 0) {
                KlIoStatus st = kl_sock_io_status(p);
                if (st == KL_IO_INTERRUPTED) continue;
                if (st == KL_IO_WOULD_BLOCK) {
                    if (++spins > KL_WRITE_SPIN_MAX) return -1;
                    continue;
                }
                return -1;
            }
            spins = 0;
            size_t written = (size_t)nw;
            total += written;
            if (sent) *sent = total;
            while (iovcnt > 0 && written >= iov[0].len) {
                written -= iov[0].len;
                iov++;
                iovcnt--;
            }
            if (iovcnt > 0 && written > 0) {
                iov[0].base = (char *)iov[0].base + written;
                iov[0].len -= written;
            }
        }
        return 0;
    }

    /* TLS: linearize segments through tls->write */
    for (int i = 0; i < iovcnt; i++) {
        const char *seg = iov[i].base;
        size_t remaining = iov[i].len;
        while (remaining > 0) {
            kl_ssize_t nw = tls->write(tls, fd, seg, remaining);
            if (nw < 0) return -1;
            if (nw == 0) {
                if (++spins > KL_WRITE_SPIN_MAX) return -1;
                continue;
            }
            spins = 0;
            seg += nw;
            remaining -= (size_t)nw;
            total += (size_t)nw;
            if (sent) *sent = total;
        }
    }
    return 0;
}

static int stream_writev_all(const KlSocketProvider *p, KlSocketHandle fd, KlTls *tls,
                             KlIoVec *iov, int iovcnt) {
    return stream_writev_sent(p, fd, tls, iov, iovcnt, NULL);
}

/* A write of this response failed on its transport, part way or before its first byte. The
 * response is failed (stream_error: sticky until the response is retired, refusing every later send
 * and stream write, so it is never resumed and its connection never reused). Over TLS the session
 * returned an error (KL_TLS_ERROR, -1: terminal for the session by the KlTls contract) or a
 * WANT_WRITE spin gave up with a record possibly left partly out: the session's state is unknown, so
 * a server connection's own response also marks its connection to end with no further TLS output,
 * no close_notify after it (kl_internal_http_conn_res_tls_failed). The caller sets headers_sent where the
 * head may have left. */
static void res_send_failed(KlHttpResponse *res) {
    if (res->tls) kl_internal_http_conn_res_tls_failed(res);
    kl_internal_http_response_stream_error(res);
}

/* ── Send: headers + body with partial-send resume ───────────────── */

static const char kl_keepalive_hdr[] = "Connection: keep-alive\r\n";
static const char kl_close_hdr[] = "Connection: close\r\n";

/* The handler's (or middleware's) own Connection header: RES_CONN_SET when it set one, plus
 * RES_CONN_CLOSE when a value lists the "close" option. The field is a comma-separated list of
 * case-insensitive tokens with optional whitespace around each, and may appear more than once (RFC
 * 9110 section 7.6.1). Every line is "name: value\r\n" (kl_http_response_header). */
enum { RES_CONN_SET = 1, RES_CONN_CLOSE = 2 };
static int res_connection_header(const KlHttpResponse *res) {
    static const char name[] = "connection:";
    const size_t n = sizeof(name) - 1;
    int found = 0;
    size_t i = 0;
    while (i + n <= res->hdr_len) {   /* each header line starts at 0 or after a '\n' */
        size_t eol = i;
        while (eol < res->hdr_len && res->hdr_buf[eol] != '\n') eol++;
        if (kl_ascii_strncasecmp(res->hdr_buf + i, name, n) == 0) {
            found |= RES_CONN_SET;
            size_t p = i + n;
            while (p < eol) {
                while (p < eol && (res->hdr_buf[p] == ' ' || res->hdr_buf[p] == '\t' ||
                                   res->hdr_buf[p] == ',' || res->hdr_buf[p] == '\r')) p++;
                size_t t = p;
                while (p < eol && res->hdr_buf[p] != ',' && res->hdr_buf[p] != ' ' &&
                       res->hdr_buf[p] != '\t' && res->hdr_buf[p] != '\r') p++;
                if (p - t == 5 && kl_ascii_strncasecmp(res->hdr_buf + t, "close", 5) == 0)
                    found |= RES_CONN_CLOSE;
            }
        }
        i = eol + 1;
    }
    return found;
}

/* Say Connection: close in the head: the connection closes after this response (res.close_notice)
 * and the handler did not already say what happens to it with its own Connection header. Set by the
 * server for its own reasons (a graceful drain in conn_init_response, a pipelined request in
 * conn_note_overrun, stray input past the body in kl_internal_http_conn_stray_input: http_connection.c), and by res_head_app_close for the handler's own close, where
 * the handler's field is the one the head carries. */
static int res_close_notice(const KlHttpResponse *res) {
    return res->close_notice && !res->keep_alive && !res_connection_header(res);
}

/* The handler selected Connection: close itself: this response is the connection's last. Decided
 * where an HTTP/1.1 head is assembled, before any byte of it is out, so it is what the head says
 * (a header added once the head is committed changes nothing). The head then carries no
 * Connection: keep-alive beside the handler's close (res.keep_alive off) and no second Connection
 * line (res_close_notice defers to the handler's), and res.close_notice tells the connection not to
 * reuse it (kl_internal_http_conn_send_complete ends keep-alive, then the usual drain and close). A
 * Connection header without the close option leaves the head as it was (keep-alive is still
 * announced beside it). An HTTP/2 stream's head never comes here (its sink, or h2_submit_response,
 * which drops connection-specific fields).
 * Each head runs this once, before any of it is committed. The committed-head guard is defensive:
 * it keeps a later rebuild of a head that is already (partly) out (kl_internal_http_response_build_iovec
 * measuring a committed response) from changing the layout or the reuse decision. A committed
 * response refuses a header (kl_http_response_committed), so no path reaches it with a changed one. */
static void res_head_app_close(KlHttpResponse *res) {
    if (res->headers_sent || res->send_offset > 0) return;
    if (res_connection_header(res) & RES_CONN_CLOSE) {
        res->keep_alive = 0;
        res->close_notice = 1;
    }
}

/* Assemble the buffered-response wire bytes into iov: the single source of truth
 * for the byte layout, shared by kl_http_response_send (synchronous seam writev) and the
 * IOCP completion driver (overlapped WSASend). See http_response_internal.h. */
int kl_internal_http_response_build_iovec(KlHttpResponse *res, KlIoVec *iov, int cap,
                            char *cl_buf, size_t cl_buf_cap, size_t *total_out) {
    (void)cl_buf_cap;   /* caller guarantees >= 48 (Content-Length line) */
    /* FILE mode assembles the HEAD only (Content-Length = file_size, no body iov);
     * the caller sends the file bytes separately (TransmitFile / sendfile). */
    int is_file = (res->body_mode == KL_HTTP_BODY_FILE);
    if (res->body_mode != KL_HTTP_BODY_BUFFER && res->body_mode != KL_HTTP_BODY_NONE && !is_file)
        return -1;
    if (cap < 7)
        return -1;
    if (is_file && !res_file_size_ok(res))
        return -1;
    res_head_app_close(res);
    /* Assembled for sending: the head is committed. A completion loop's driver posts these bytes
     * (and a file body's descriptor) once this returns, so nothing may change them from here on. */
    res->head_committed = 1;

    KlStatusLine sl = status_line_for(res->status);
    size_t clen = is_file ? (size_t)res->file_size : res->body_len;
    int cl_len = format_content_length(cl_buf, clen);

    int n = 0;
    size_t total = 0;

    iov[n].base = (void *)sl.str;  iov[n].len = sl.len;  total += sl.len;  n++;

    if (res->hdr_len > 0) {
        iov[n].base = res->hdr_buf; iov[n].len = res->hdr_len;
        total += res->hdr_len; n++;
    }
    if (cl_len > 0) {
        iov[n].base = cl_buf; iov[n].len = (size_t)cl_len;
        total += (size_t)cl_len; n++;
    }
    if (res->keep_alive) {
        iov[n].base = (void *)kl_keepalive_hdr;
        iov[n].len = sizeof(kl_keepalive_hdr) - 1;
        total += sizeof(kl_keepalive_hdr) - 1; n++;
    } else if (res_close_notice(res)) {
        iov[n].base = (void *)kl_close_hdr;
        iov[n].len = sizeof(kl_close_hdr) - 1;
        total += sizeof(kl_close_hdr) - 1; n++;
    }
    iov[n].base = (void *)"\r\n"; iov[n].len = 2; total += 2; n++;

    if (!is_file && res->body_len > 0 && !res->head_request) {
        iov[n].base = (void *)res->body; iov[n].len = res->body_len;
        total += res->body_len; n++;
    }

    *total_out = total;
    return n;
}

/* A response has exactly one output driver. On a completion loop the server's completion machinery
 * owns the transmission of a pooled connection's response: once the handler returns (or the async op
 * resumes) it builds the response's bytes from kl_internal_http_response_build_iovec() and posts them itself,
 * from the start. A direct send by the application as well put the response on the wire twice. So the
 * public entry point refuses there, before anything is written: no byte, no send_offset, no
 * headers_sent, no stream_error, so what the driver sends later is exactly what it would have sent
 * without the call. A streamed response with an outbound buffer is the exception: flushing it moves
 * the buffer onto that same connection's output queue, which the driver sends, so it stays one
 * output driver. Decided from the response's own state (the pooled-connection mark and its
 * connection's drive model), never from the backend's identity. */
int kl_http_response_send(KlHttpResponse *res) {
    if (kl_internal_http_comp_owns_output(res) &&
        !(res->body_mode == KL_HTTP_BODY_STREAM && res->drain_enabled))
        return -1;
    return kl_internal_http_response_send_driven(res);
}

int kl_internal_http_response_send_driven(KlHttpResponse *res) {
    /* No HTTP/1.1 transport: refuse before a status line is built, rather than write one to a
     * handle that is not this response's to write (an HTTP/2 stream's, or an unbound one). */
    if (!res_has_wire(res)) return -1;
    /* Buffer body path: single-attempt writev with send_offset tracking */
    if (res->body_mode == KL_HTTP_BODY_BUFFER || res->body_mode == KL_HTTP_BODY_NONE) {
        /* A send that failed (below) failed the response: nothing more of it is sent, by this
         * caller or another (a handler's direct send, then the server's driver). */
        if (res->stream_error) return -1;
        char cl_buf[48];
        KlIoVec iov[7];
        size_t total = 0;
        int iovcnt = kl_internal_http_response_build_iovec(res, iov, 7, cl_buf,
                                             sizeof(cl_buf), &total);
        if (iovcnt < 0) return -1;

        /* Skip past already-sent bytes (send_offset) */
        size_t skip = res->send_offset;
        int first = 0;
        while (first < iovcnt && skip >= iov[first].len) {
            skip -= iov[first].len;
            first++;
        }
        if (first >= iovcnt)
            return 0;  /* already done */

        /* Adjust first iovec segment */
        iov[first].base = (char *)iov[first].base + skip;
        iov[first].len -= skip;

        kl_ssize_t nw = try_writev(res_provider(res), res->conn_fd, res->tls,
                                &iov[first], iovcnt - first);
        if (nw < 0) {
            /* A failed write. Over TLS the session failed (terminal), whether or not it took a byte
             * of this response before; over plaintext, bytes already out make the response partial.
             * Either way it is committed (headers_sent) and failed, so no later send resumes it and
             * the connection is never reused: a partly sent response is not a delivered one.
             * Nothing out over plaintext stays as before (uncommitted; the caller closes). */
            if (res->tls || res->send_offset > 0) {
                res->headers_sent = 1;
                res_send_failed(res);
            }
            return -1;
        }
        res->send_offset += (size_t)nw;
        res->headers_sent = 1;

        if (res->send_offset >= total)
            return 0;  /* done */
        return 1;  /* partial: yield to event loop */
    }

    /* A file send that failed (its head cut off part way, any TLS failure, its body cut off by a
     * TLS failure: below) failed the response: nothing more of it may be sent. */
    if (res->body_mode == KL_HTTP_BODY_FILE && res->stream_error) return -1;

    if (!res->headers_sent) {
        res_head_app_close(res);
        KlStatusLine sl = status_line_for(res->status);

        char cl_buf[48];
        int cl_len = 0;
        if (res->body_mode == KL_HTTP_BODY_FILE) {
            if (!res_file_size_ok(res)) return -1;   /* before any byte of the head */
            cl_len = format_content_length(cl_buf, (size_t)res->file_size);
            /* Assembled for sending, as kl_internal_http_response_build_iovec commits a buffered head: the
             * same point on every loop, whether or not a byte of it then goes out. */
            res->head_committed = 1;
        }

        KlIoVec iov[5];
        int iovcnt = 0;

        iov[iovcnt].base = (void *)sl.str;
        iov[iovcnt].len = sl.len;
        iovcnt++;

        if (res->hdr_len > 0) {
            iov[iovcnt].base = res->hdr_buf;
            iov[iovcnt].len = res->hdr_len;
            iovcnt++;
        }

        if (cl_len > 0) {
            iov[iovcnt].base = cl_buf;
            iov[iovcnt].len = (size_t)cl_len;
            iovcnt++;
        }

        if (res->keep_alive) {
            iov[iovcnt].base = (void *)kl_keepalive_hdr;
            iov[iovcnt].len = sizeof(kl_keepalive_hdr) - 1;
            iovcnt++;
        } else if (res_close_notice(res)) {
            iov[iovcnt].base = (void *)kl_close_hdr;
            iov[iovcnt].len = sizeof(kl_close_hdr) - 1;
            iovcnt++;
        }

        iov[iovcnt].base = (void *)"\r\n";
        iov[iovcnt].len = 2;
        iovcnt++;

        size_t head_sent = 0;
        if (stream_writev_sent(res_provider(res), res->conn_fd, res->tls, iov, iovcnt,
                               &head_sent) < 0) {
            /* Once any response head byte has been transmitted, nothing may be injected after it
             * and its layout is immutable. A head cut off part way (the spin gave up on a full
             * socket) is on the wire in part: mark the response committed (headers_sent) and failed
             * (stream_error), so no rejection is written into it, its layout is not changed, and
             * the connection closes rather than resume it. Over TLS that holds on any failure, as
             * for a failed begin (begin_failed): head_sent counts only what tls->write accepted,
             * and a session that failed, or whose WANT_WRITE spin gave up, may have left a record
             * partly out whether or not it accepted a byte. Nothing sent over plaintext: still
             * uncommitted. */
            if (head_sent > 0 || res->tls) {
                res->headers_sent = 1;
                res_send_failed(res);
            }
            return -1;
        }
        res->headers_sent = 1;

        if (res->head_request)
            return 0;
    }

    /* Drain-based stream flush (backpressure path) */
    if (res->body_mode == KL_HTTP_BODY_STREAM && res->drain_enabled) {
        int r = kl_drain_flush(&res->drain);
        if (r < 0) return -1;
        if (r == 1) return 1;  /* more pending */
        /* kl_drain_flush decides "drained" before it calls the drain's on_drain, which may write
         * more (and end the stream) into the drain it just emptied. Those bytes are this response's:
         * it is not finished, and its connection must not be reused, until they are out too. The
         * response outlives the callback (it is the connection's, or the caller's), so re-check it. */
        if (res->stream_error) return -1;
        if (kl_drain_pending(&res->drain)) return 1;
        /* Fully drained; if stream ended, we're done */
        if (res->stream_ended) return 0;
        /* Not ended: a producer may write more. The server's driver knows whether one can (a
         * connection that is SENDING has none left) and ends the response itself. */
        return 1;
    }

    /* Send file body. A HEAD response has none: its head is the whole response, also on a send
     * after the one that wrote the head (a handler's direct send, then the driver's). */
    if (res->body_mode == KL_HTTP_BODY_FILE) {
        if (res->head_request) return 0;
        if (res->tls) {
            /* TLS: sendfile bypasses userspace, incompatible with encryption.
             * Fall back to pread + tls->write, one chunk per event tick
             * to avoid head-of-line blocking on slow connections. */
            if (res->file_offset >= res->file_size) return 0;
            size_t remaining = (size_t)(res->file_size - res->file_offset);
            char buf[KL_FILE_BUF_SIZE];
            size_t to_read = remaining < sizeof(buf) ? remaining : sizeof(buf);
            kl_ssize_t nr = kl_plat_file_pread(res->file_fd, buf, to_read, (long long)res->file_offset);
            if (nr <= 0) return -1;
            const char *p = buf;
            size_t left = (size_t)nr;
            while (left > 0) {
                kl_ssize_t nw = res->tls->write(res->tls, res->conn_fd, p, left);
                if (nw < 0) {
                    /* The session failed part way through the body: count what it accepted of this
                     * chunk before (file_offset stays the bytes taken, never re-read and resent),
                     * then fail the response. */
                    res->file_offset += (uint64_t)((size_t)nr - left);
                    res_send_failed(res);
                    return -1;
                }
                if (nw == 0) break;  /* WANT_WRITE: yield to event loop */
                p += nw;
                left -= (size_t)nw;
            }
            res->file_offset += (uint64_t)((size_t)nr - left);
            return (res->file_offset < res->file_size) ? 1 : 0;
        }

        /* Provider without sendfile support (e.g. a mock, or a stack whose fds
         * aren't sendfile-able): pread + provider send, one chunk per tick,
         * same shape as the TLS branch. */
        const KlSocketProvider *sp = res_provider(res);
        if (sp && !sp->ops->sendfile) {
            if (res->file_offset >= res->file_size) return 0;
            size_t remaining = (size_t)(res->file_size - res->file_offset);
            char buf[KL_FILE_BUF_SIZE];
            size_t to_read = remaining < sizeof(buf) ? remaining : sizeof(buf);
            kl_ssize_t nr = kl_plat_file_pread(res->file_fd, buf, to_read, (long long)res->file_offset);
            if (nr <= 0) return -1;
            const char *p = buf;
            size_t left = (size_t)nr;
            while (left > 0) {
                kl_ssize_t nw = kl_sock_send(sp, res->conn_fd, p, left);
                if (nw < 0) {
                    if (kl_sock_io_status(sp) == KL_IO_WOULD_BLOCK) break;
                    /* The transport failed part way through the body (the head is out): the
                     * response is partial, so it is failed as the TLS branch fails it, with
                     * file_offset counting what was accepted. A provider whose failed send is not
                     * sticky (a user-space stack) could otherwise take a later send's re-read of
                     * this chunk and put bytes on the wire twice. */
                    res->file_offset += (uint64_t)((size_t)nr - left);
                    res_send_failed(res);
                    return -1;
                }
                if (nw == 0) break;
                p += nw;
                left -= (size_t)nw;
            }
            res->file_offset += (uint64_t)((size_t)nr - left);
            return (res->file_offset < res->file_size) ? 1 : 0;
        }

        /* Cork the body (best-effort): the head is already sent, so this only lets the kernel
         * coalesce the sendfile'd segments, where the provider's cork sends what it held when it
         * is cleared (not on Apple, whose provider reports the option unavailable). */
        (void)kl_sock_set_cork(sp, res->conn_fd, 1);
        size_t remaining = (size_t)(res->file_size - res->file_offset);
        while (remaining > 0) {
            /* file_offset is uint64_t end to end, matching the sendfile seam op;
             * the kernel advances it in place, no off_t conversion needed. */
            kl_ssize_t sent = kl_sock_sendfile(sp, res->conn_fd, res->file_fd,
                                            &res->file_offset, remaining);
            if (sent < 0) {
                KlIoStatus st = kl_sock_io_status(sp);
                if (st == KL_IO_WOULD_BLOCK) return 1;
                if (st == KL_IO_INTERRUPTED) continue;   /* a signal before any byte moved */
                /* The transport failed with the head out: the response is partial, failed as
                 * every other file body branch fails it (file_offset is the provider's, moved in
                 * place by what it sent). */
                res_send_failed(res);
                return -1;
            }
            if (sent == 0) {    /* end of file before file_size: it shrank after sizing, so */
                res_send_failed(res);   /* the body cannot reach its length: failed, closed */
                return -1;
            }
            remaining = (size_t)(res->file_size - res->file_offset);
        }
        (void)kl_sock_set_cork(sp, res->conn_fd, 0);   /* uncork: send any held tail */
        return 0;
    }

    return 0;
}

/* ── Drain writer: wraps raw write/TLS for KlDrainWriteFn ───────── */

static kl_ssize_t response_drain_writer(const char *data, size_t len, void *ctx) {
    KlHttpResponse *res = ctx;
    kl_ssize_t nw;
    if (res->tls) {
        if (kl_internal_http_comp_stream_tls_full(res)) return 0;      /* completion: backpressure */
        nw = res->tls->write(res->tls, res->conn_fd, data, len);
        if (nw < 0) {                                          /* the session failed */
            res_send_failed(res);
            return -1;
        }
        if (kl_internal_http_comp_stream_tls_flush(res) < 0) return -1;   /* completion: send it now */
        return nw;  /* 0 = WANT_WRITE (would-block) */
    }
    /* A completion loop: the connection's output queue sends it, in order with everything else the
     * connection sends; a synchronous send here would block the loop (io_uring accepted sockets are
     * blocking) or overtake a send already posted. Chosen by the loop's drive model, not by what
     * the socket provider advertises. */
    if (kl_internal_http_comp_stream_driven(res))
        return kl_internal_http_comp_stream_write(res, data, len);
    const KlSocketProvider *sp = res_provider(res);
    nw = kl_sock_send(sp, res->conn_fd, data, len);
    if (nw < 0) {
        KlIoStatus st = kl_sock_io_status(res_provider(res));
        if (st == KL_IO_WOULD_BLOCK || st == KL_IO_INTERRUPTED)
            return 0;
        return -1;
    }
    return nw;
}

int kl_http_response_enable_drain(KlHttpResponse *res, KlAllocator *alloc,
                              size_t max_size) {
    /* The drain's writer flushes HTTP/1.1 bytes to the response's write target; with none, refuse
     * rather than install an emitter that cannot emit. */
    if (!res || !kl_allocator_ops_valid(alloc) || !res_has_wire(res)) return -1;
    /* Before a begin only (it enables one itself): a committed response's drain, if any, holds its
     * output, and a second init would drop it. */
    if (kl_http_response_committed(res)) return -1;
    kl_drain_init(&res->drain, response_drain_writer, res, alloc);
    if (max_size > 0)
        kl_drain_set_max_size(&res->drain, max_size);
    res->drain_enabled = 1;
    return 0;
}

/* ── Chunked streaming ───────────────────────────────────────────── */

int kl_internal_http_response_stream_open(const KlHttpResponse *res) {
    return res && res->body_mode == KL_HTTP_BODY_STREAM && res->headers_sent && !res->stream_ended;
}

/* ── Stream capacity: one bound over everything Keel holds for the response ───────────────────── */

size_t kl_http_response_stream_capacity(const KlHttpResponse *res) {
    if (!res) return 0;
    size_t cap = res->stream_capacity ? res->stream_capacity : KL_STREAM_DRAIN_MAX;
    /* A drain a caller enabled with a smaller hard cap (kl_http_response_enable_drain) bounds it
     * too: admission must never let the drain refuse part of an admitted chunk. */
    if (res->drain_enabled && res->drain.max_size > 0 && res->drain.max_size < cap)
        cap = res->drain.max_size;
    return cap;
}

size_t kl_http_response_stream_pending(const KlHttpResponse *res) {
    if (!res) return 0;
    if (res->stream_sink) return res->stream_sink->pending(res->stream_sink_ctx);
    size_t p = res->drain_enabled ? kl_drain_buffered(&res->drain) : 0;
    size_t q = kl_internal_http_comp_stream_queued(res);
    return q > SIZE_MAX - p ? SIZE_MAX : p + q;
}

/* The framed size of a chunk of `len` payload bytes: hex size line, payload, CRLF. 0 on overflow. */
static size_t chunk_framed_len(size_t len, size_t *hdr_len_out, char hdr[24]) {
    int hl = format_chunk_hdr(hdr, len);
    if (hl <= 0) return 0;
    *hdr_len_out = (size_t)hl;
    if (len > SIZE_MAX / 2 - (size_t)hl - 2) return 0;
    return (size_t)hl + len + 2;
}

/* 1 when a framed chunk of `framed` bytes fits the room left under the capacity now. */
static int stream_room_for(const KlHttpResponse *res, size_t framed) {
    size_t cap = kl_http_response_stream_capacity(res);
    if (framed > cap) return 0;
    return kl_http_response_stream_pending(res) <= cap - framed;
}

int kl_http_response_stream_on_writable(KlHttpResponse *res, KlHttpStreamWritableFn fn, void *ctx) {
    if (!res) return -1;
    res->stream_writable_fn = fn;
    res->stream_writable_ctx = fn ? ctx : NULL;
    if (!fn) res->stream_writable_armed = 0;
    return 0;
}

int kl_http_response_stream_on_close(KlHttpResponse *res, KlHttpStreamCloseFn fn, void *ctx) {
    if (!res || !res->stream_sink || res->body_mode != KL_HTTP_BODY_STREAM || !res->headers_sent)
        return -1;
    res->stream_close_fn = fn;
    res->stream_close_ctx = fn ? ctx : NULL;
    return 0;
}

void kl_internal_http_response_stream_closed(KlHttpResponse *res, int completed) {
    if (!res) return;
    KlHttpStreamCloseFn fn = res->stream_close_fn;
    void *ctx = res->stream_close_ctx;
    res->stream_close_fn = NULL;                 /* once */
    res->stream_close_ctx = NULL;
    res->stream_writable_armed = 0;              /* and no edge after it */
    res->stream_writable_fn = NULL;
    if (fn) fn(ctx, completed);
}

int kl_http_response_stream_abort(KlHttpResponse *res) {
    if (!res || !res->stream_sink || !res->stream_sink->abort ||
        res->body_mode != KL_HTTP_BODY_STREAM || !res->headers_sent)
        return -1;
    if (res->stream_sink->abort(res->stream_sink_ctx) < 0) return -1;
    res->stream_error = 1;                       /* terminated: every later write and end fails */
    res->stream_ended = 1;
    res->stream_writable_armed = 0;              /* no edge: on_close is what comes next */
    return 0;
}

void kl_internal_http_response_stream_error(KlHttpResponse *res) {
    /* Only the first failure tells the sink: once stream_error is set (by this, by an abort, or by
     * the sink's own reset at its flush) the sink already knows, and a second fail op could reset
     * the stream twice. A stream that cannot be failed any more (ended, a HEAD response whose head
     * is the whole response, no head out) is marked as before and its sink left alone, as
     * kl_http_response_stream_fail refuses it. */
    if (!res->stream_error && res->stream_sink && res->stream_sink->fail &&
        res->body_mode == KL_HTTP_BODY_STREAM && res->headers_sent && !res->stream_ended &&
        !res->head_request)
        res->stream_sink->fail(res->stream_sink_ctx);
    res->stream_error = 1;
}

int kl_http_response_stream_fail(KlHttpResponse *res) {
    if (!res || res->body_mode != KL_HTTP_BODY_STREAM) return -1;
    if (res->stream_error) return 0;             /* failed already: idempotent */
    /* Ended, a HEAD response (it carries no body: Keel's own failures cannot reach it, and its
     * response is complete once the head is out), or no head out yet. */
    if (res->stream_ended || res->head_request || !res->headers_sent) return -1;
    kl_internal_http_response_stream_error(res);          /* the state Keel's own failures set, sink told */
    res->stream_writable_armed = 0;              /* no edge after it (stream_progress checks too) */
    return 0;
}

void kl_internal_http_response_stream_progress(KlHttpResponse *res) {
    if (!res || !res->stream_writable_armed || !res->stream_writable_fn) return;
    if (res->stream_error || res->stream_ended || res->body_mode != KL_HTTP_BODY_STREAM) {
        res->stream_writable_armed = 0;
        return;
    }
    if (kl_http_response_stream_pending(res) >= kl_http_response_stream_capacity(res)) return;
    res->stream_writable_armed = 0;              /* firing disarms, whether or not it retries */
    res->stream_writable_fn(res->stream_writable_ctx);
}

static int drain_writev_coalesced(KlDrain *drain, const KlIoVec *iov, int iovcnt) {
    char buf[KL_STREAM_WRITE_BUF_SIZE];
    size_t used = 0;

    for (int i = 0; i < iovcnt; i++) {
        const char *data = iov[i].base;
        size_t left = iov[i].len;
        while (left > 0) {
            if (used == 0 && left >= sizeof(buf)) {
                if (kl_drain_write(drain, data, left) < 0) return -1;
                break;
            }
            size_t avail = sizeof(buf) - used;
            size_t copy_len = left < avail ? left : avail;
            memcpy(buf + used, data, copy_len);
            used += copy_len;
            data += copy_len;
            left -= copy_len;
            if (used == sizeof(buf)) {
                if (kl_drain_write(drain, buf, used) < 0) return -1;
                used = 0;
            }
        }
    }
    if (used > 0 && kl_drain_write(drain, buf, used) < 0) return -1;
    return 0;
}

/* 1 when a vector is not a write any stream writer takes: a count outside 0..KL_HTTP_STREAM_IOV_MAX,
 * a NULL vector with a count, or an entry with a NULL base and a length. Every stream writer checks
 * it on an open stream before anything else (a HEAD response included), and refuses such a write as
 * invalid: the stream fails (kl_internal_http_response_stream_error). An empty entry may have a NULL base. */
static int stream_iov_invalid(const KlIoVec *iov, int iovcnt) {
    if (iovcnt < 0 || iovcnt > KL_HTTP_STREAM_IOV_MAX || (iovcnt > 0 && !iov)) return 1;
    for (int i = 0; i < iovcnt; i++)
        if (iov[i].len > 0 && !iov[i].base) return 1;
    return 0;
}

int kl_internal_http_response_stream_writev(KlHttpResponse *res, const KlIoVec *iov, int iovcnt) {
    if (!res) return -1;
    if (res->stream_error) return -1;
    /* Only an open stream takes body bytes: one that was begun, has not been ended, and whose
     * response was not reset or released since. A chunk after the terminating chunk is not part of
     * this body at all: the client reads it as the start of whatever comes next on the connection.
     * Refused before anything is written, and not sticky: the ended response stays intact. */
    if (!kl_internal_http_response_stream_open(res)) return -1;
    /* The arguments first, as the bounded writer checks them: an invalid write fails the stream,
     * on a HEAD response too. */
    if (stream_iov_invalid(iov, iovcnt)) {
        kl_internal_http_response_stream_error(res);
        return -1;
    }

    size_t len = 0;
    for (int i = 0; i < iovcnt; i++) {
        if (iov[i].len > SIZE_MAX - len) {
            kl_internal_http_response_stream_error(res);
            return -1;
        }
        len += iov[i].len;
    }
    if (len == 0 || res->head_request) return 0;

    if (res->stream_sink) {                     /* unframed: the sink's transport frames it */
        if (res->stream_sink->write(res->stream_sink_ctx, iov, iovcnt, len, 0) < 0) {
            kl_internal_http_response_stream_error(res);
            return -1;
        }
        return 0;
    }

    char hdr[24];
    int hdr_len = format_chunk_hdr(hdr, len);

    if (res->drain_enabled) {
        KlIoVec wire_iov[KL_HTTP_STREAM_IOV_MAX + 2];
        wire_iov[0] = (KlIoVec){ .base = hdr, .len = (size_t)hdr_len };
        for (int i = 0; i < iovcnt; i++)
            wire_iov[i + 1] = iov[i];
        wire_iov[iovcnt + 1] = (KlIoVec){ .base = (void *)"\r\n", .len = 2 };
        if (drain_writev_coalesced(&res->drain, wire_iov, iovcnt + 2) < 0) {
            kl_internal_http_response_stream_error(res);
            return -1;
        }
        return 0;
    }

    KlIoVec wire_iov[KL_HTTP_STREAM_IOV_MAX + 2];
    wire_iov[0] = (KlIoVec){ .base = hdr, .len = (size_t)hdr_len };
    for (int i = 0; i < iovcnt; i++)
        wire_iov[i + 1] = iov[i];
    wire_iov[iovcnt + 1] = (KlIoVec){ .base = (void *)"\r\n", .len = 2 };

    int wire_count = iovcnt + 2;
    for (int first = 0; first < wire_count; first += KL_SOCK_IOV_MAX) {
        int count = wire_count - first;
        if (count > KL_SOCK_IOV_MAX) count = KL_SOCK_IOV_MAX;
        if (stream_writev_all(res_provider(res), res->conn_fd, res->tls,
                              wire_iov + first, count) < 0) {
            res_send_failed(res);
            return -1;
        }
    }
    return 0;
}

int kl_internal_http_response_stream_write(void *ctx, const char *data, size_t len) {
    KlIoVec iov = { .base = (void *)data, .len = len };
    return kl_internal_http_response_stream_writev(ctx, &iov, 1);
}

KlHttpStreamStatus kl_http_response_stream_try_writev(KlHttpResponse *res, const KlIoVec *iov,
                                                      int iovcnt) {
    if (!res) return KL_HTTP_STREAM_ERROR;
    if (res->stream_error) return KL_HTTP_STREAM_ERROR;
    if (!kl_internal_http_response_stream_open(res)) return KL_HTTP_STREAM_CLOSED;
    if (stream_iov_invalid(iov, iovcnt)) {
        kl_internal_http_response_stream_error(res);
        return KL_HTTP_STREAM_ERROR;
    }
    size_t len = 0;
    for (int i = 0; i < iovcnt; i++) {
        if (iov[i].len > SIZE_MAX / 2 - len) return KL_HTTP_STREAM_TOO_LARGE;
        len += iov[i].len;
    }
    if (len == 0 || res->head_request) {
        res->stream_writable_armed = 0;
        return KL_HTTP_STREAM_ACCEPTED;
    }
    if (res->stream_sink) {                     /* unframed: the payload is all that counts */
        if (len > kl_http_response_stream_capacity(res)) return KL_HTTP_STREAM_TOO_LARGE;
        if (!stream_room_for(res, len)) {
            res->stream_writable_armed = 1;
            return KL_HTTP_STREAM_WOULD_BLOCK;
        }
        if (res->stream_sink->write(res->stream_sink_ctx, iov, iovcnt, len, 1) < 0) {
            kl_internal_http_response_stream_error(res);
            return KL_HTTP_STREAM_ERROR;
        }
        res->stream_writable_armed = 0;
        return KL_HTTP_STREAM_ACCEPTED;
    }
    /* Without an outbound buffer (no allocator) a write could only block: not this API. */
    if (!res->drain_enabled) {
        kl_internal_http_response_stream_error(res);
        return KL_HTTP_STREAM_ERROR;
    }
    char hdr[24];
    size_t hdr_len = 0;
    size_t framed = chunk_framed_len(len, &hdr_len, hdr);
    if (framed == 0 || framed > kl_http_response_stream_capacity(res))
        return KL_HTTP_STREAM_TOO_LARGE;
    if (!stream_room_for(res, framed)) {
        res->stream_writable_armed = 1;          /* the next progress point below capacity fires */
        return KL_HTTP_STREAM_WOULD_BLOCK;
    }
    /* Admitted whole: the room check covers everything below (the drain's own cap is at least the
     * capacity), so no piece of this chunk can be refused for room. Only an allocation or transport
     * failure can stop it part way, and that ends the stream (ERROR, the connection closes). */
    KlIoVec wire_iov[KL_HTTP_STREAM_IOV_MAX + 2];
    wire_iov[0] = (KlIoVec){ .base = hdr, .len = hdr_len };
    for (int i = 0; i < iovcnt; i++)
        wire_iov[i + 1] = iov[i];
    wire_iov[iovcnt + 1] = (KlIoVec){ .base = (void *)"\r\n", .len = 2 };
    if (drain_writev_coalesced(&res->drain, wire_iov, iovcnt + 2) < 0) {
        kl_internal_http_response_stream_error(res);
        return KL_HTTP_STREAM_ERROR;
    }
    res->stream_writable_armed = 0;
    return KL_HTTP_STREAM_ACCEPTED;
}

KlHttpStreamStatus kl_http_response_stream_try_write(KlHttpResponse *res, const void *data,
                                                     size_t len) {
    KlIoVec iov = { .base = (void *)data, .len = len };
    return kl_http_response_stream_try_writev(res, &iov, 1);
}

KlHttpStreamStatus kl_internal_http_response_stream_admit(KlHttpResponse *res, size_t len) {
    if (!res) return KL_HTTP_STREAM_ERROR;
    if (res->stream_error) return KL_HTTP_STREAM_ERROR;
    if (!kl_internal_http_response_stream_open(res)) return KL_HTTP_STREAM_CLOSED;
    if (len == 0 || res->head_request) return KL_HTTP_STREAM_ACCEPTED;
    if (res->stream_sink) {
        if (len > kl_http_response_stream_capacity(res)) return KL_HTTP_STREAM_TOO_LARGE;
        if (!stream_room_for(res, len)) {
            res->stream_writable_armed = 1;
            return KL_HTTP_STREAM_WOULD_BLOCK;
        }
        return KL_HTTP_STREAM_ACCEPTED;
    }
    if (!res->drain_enabled) {
        kl_internal_http_response_stream_error(res);
        return KL_HTTP_STREAM_ERROR;
    }
    char hdr[24];
    size_t hdr_len = 0;
    size_t framed = chunk_framed_len(len, &hdr_len, hdr);
    if (framed == 0 || framed > kl_http_response_stream_capacity(res))
        return KL_HTTP_STREAM_TOO_LARGE;
    if (!stream_room_for(res, framed)) {
        res->stream_writable_armed = 1;
        return KL_HTTP_STREAM_WOULD_BLOCK;
    }
    return KL_HTTP_STREAM_ACCEPTED;
}

/* A response begins a stream only while it has no body at all: no head sent, no stream begun or
 * ended, and no body set. A body set by any setter (borrowed, copied, JSON, error, compressed or a
 * file, an explicitly empty one included) is the response's answer, and a begin would discard it
 * (on HTTP/2 the stream then answered 500 with the body lost), so the begin is refused and the
 * response is sent as it was built. This is the one gate of kl_http_response_begin_stream, SSE and
 * compressed streaming, so each refuses before it adds a header. */
int kl_internal_http_response_stream_can_begin(const KlHttpResponse *res) {
    return res && !kl_http_response_committed(res) && !res->stream_ended &&
           res->body_mode == KL_HTTP_BODY_NONE;
}

/* What a begin may change before its head leaves, so that a begin that fails with nothing of its
 * head out can put it back (begin_failed). */
typedef struct {
    int status;
    size_t hdr_len;
    int keep_alive, close_notice, stream_error, drain_enabled;
    KlDrain drain;   /* the outbound buffer as it was: put back whole */
} BeginUndo;

/* A begin failed after it had changed the response. `left` is 1 when any byte of its head may have
 * left: written, or kept in the outbound buffer to be written. A TLS response counts as left on
 * any failure once the head's write has started (res->tls), whether or not the session took a
 * byte: a failed or would-block TLS write leaves the session's state unknown (a record may be
 * partly out, or owed again with the same bytes). Then the head is out in part and cannot be taken back: the response is
 * committed (headers_sent, head_committed) and failed (stream_error), so every setter, a fallback
 * body included, is refused and the connection closes (conn_stream_handed_over), rather than a
 * second head following the partial one. Otherwise nothing of it left: the status, the headers
 * (Transfer-Encoding: chunked), the connection markers and the outbound buffer (the drain struct
 * and drain_enabled, a buffer the begin allocated freed) are put back as they were, and
 * stream_error stays clear, so a fallback body is sent as if no begin had run. Only body_mode
 * differs from before the begin: it stays STREAM (a stream whose head never went out, not failed:
 * stream_error is 0), so a response that gets no fallback is still not sent as an empty success
 * (HTTP/1.x closes the connection, as for any stream whose head never went out; HTTP/2 answers
 * 500), and a second begin is refused. Returns -1. */
static int begin_failed(KlHttpResponse *res, int left, const BeginUndo *u) {
    if (left) {
        res->headers_sent = 1;
        res->head_committed = 1;
        res_send_failed(res);
        return -1;
    }
    res->status = u->status;
    res->hdr_len = u->hdr_len;
    res->keep_alive = u->keep_alive;
    res->close_notice = u->close_notice;
    res->stream_error = u->stream_error;
    /* Nothing was taken, so a drain the caller had enabled holds what it held (nothing; a begin
     * comes before any stream write) and only its error flag changed; one the begin enabled is
     * freed. Either way the struct is put back whole. */
    if (res->drain_enabled && !u->drain_enabled) kl_drain_free(&res->drain);
    res->drain = u->drain;
    res->drain_enabled = u->drain_enabled;
    return -1;
}

int kl_http_response_begin_stream(KlHttpResponse *res, int status,
                             KlHttpResponseWriteFn *out_write, void **out_ctx) {
    /* One stream per response. A second begin (after the first, or after its end) wrote a second
     * head after the terminating chunk, and left a response that could never be ended (stream_ended
     * was already set): the connection was then kept alive behind it. A response that was reset
     * between requests is sealed the same way until its next request initializes it. A response
     * that already has a body (any body setter, an empty body included) keeps it: the begin is
     * refused and the buffered answer is what is sent. Refused before anything changes, as are a
     * NULL response and a NULL out_write or out_ctx: both receive the stream's writer once its head
     * is committed (on HTTP/2, after the sink submitted HEADERS), so a call that has nowhere to put
     * it is refused before the head, the status or the body mode is touched. */
    if (!out_write || !out_ctx) return -1;
    if (!kl_internal_http_response_stream_can_begin(res)) return -1;
    const BeginUndo undo = { res->status, res->hdr_len, res->keep_alive, res->close_notice,
                             res->stream_error, res->drain_enabled, res->drain };
    res->body_mode = KL_HTTP_BODY_STREAM;
    /* Refuse before the status line, the headers and the first chunk are written: this function
     * emits as it is called, so the check has to precede the first write rather than follow it.
     * body_mode is left as STREAM, so an HTTP/2 stream still gets the 500 that
     * h2_submit_response() already reserves for a streaming body, and the caller sees the failure
     * in the return value it already checks. The no-wire return below is therefore a failed begin
     * with nothing out, not a refusal: it keeps that body_mode. Moving it above the body_mode store
     * would answer such an HTTP/2 stream (a session without streaming ops) with whatever response
     * was built instead of the 500. */
    if (res->stream_sink) {
        /* A sink's transport frames the body itself (HTTP/2 DATA): no chunked framing, no head
         * bytes here. The sink commits the head (status + headers) as it is called, in one submit:
         * a refused one submitted nothing, so the status is put back for a fallback. */
        kl_http_response_status(res, status);
        if (res->stream_sink->begin(res->stream_sink_ctx) < 0) {
            res->status = undo.status;
            return -1;
        }
        res->headers_sent = 1;
        *out_write = kl_internal_http_response_stream_write;
        *out_ctx = res;
        return 0;
    }
    if (!res_has_wire(res)) return -1;
    kl_http_response_status(res, status);
    if (kl_internal_http_response_header_framework(res, "Transfer-Encoding", "chunked") < 0)
        return begin_failed(res, 0, &undo);

    /* Wire the transport-neutral outbound stream buffer by default: stream writes
     * go through KlDrain: a non-blocking inline send with the would-block remainder
     * buffered (bounded, backpressure), flushed by the transport (readiness:
     * kl_internal_http_conn_on_writable; completion: kl_internal_http_response_send_driven in comp_send_stream, and the
     * overlapped drive). This replaces the busy-spin-then-drop behavior of stream_writev_all
     * on a slow client. If no allocator is available, fall back to the spin-write path. */
    if (!res->drain_enabled && res->alloc)
        (void)kl_http_response_enable_drain(res, res->alloc, kl_http_response_stream_capacity(res));

    res_head_app_close(res);
    KlStatusLine sl = status_line_for(res->status);

    KlIoVec iov[4];
    int iovcnt = 0;

    iov[iovcnt].base = (void *)sl.str;
    iov[iovcnt].len = sl.len;
    iovcnt++;

    if (res->hdr_len > 0) {
        iov[iovcnt].base = res->hdr_buf;
        iov[iovcnt].len = res->hdr_len;
        iovcnt++;
    }

    if (res_close_notice(res)) {
        iov[iovcnt].base = (void *)kl_close_hdr;
        iov[iovcnt].len = sizeof(kl_close_hdr) - 1;
        iovcnt++;
    }

    iov[iovcnt].base = (void *)"\r\n";
    iov[iovcnt].len = 2;
    iovcnt++;

    /* A failure part way leaves the head partly out: begin_failed decides from how much left. */
    if (res->drain_enabled) {
        size_t left = 0;
        for (int i = 0; i < iovcnt; i++) {
            size_t took = 0;
            if (kl_internal_drain_write_taken(&res->drain, iov[i].base, iov[i].len, &took) < 0)
                return begin_failed(res, left + took > 0 || res->tls, &undo);
            left += iov[i].len;
        }
    } else {
        size_t sent = 0;
        if (stream_writev_sent(res_provider(res), res->conn_fd, res->tls, iov, iovcnt, &sent) < 0)
            return begin_failed(res, sent > 0 || res->tls, &undo);
    }

    res->headers_sent = 1;
    *out_write = kl_internal_http_response_stream_write;
    *out_ctx = res;
    return 0;
}

int kl_http_response_end_stream(KlHttpResponse *res) {
    if (!res) return -1;                 /* no response, no stream: refused, as every stream call */
    if (res->stream_error) return -1;
    if (res->stream_sink) {
        if (res->body_mode != KL_HTTP_BODY_STREAM || !res->headers_sent) return -1;
        if (res->stream_ended) return 0;        /* already ended: nothing more to say */
        if (!res->head_request &&               /* a HEAD stream was ended by its head */
            res->stream_sink->end(res->stream_sink_ctx) < 0) {
            kl_internal_http_response_stream_error(res);
            return -1;
        }
        res->stream_ended = 1;
        res->stream_writable_armed = 0;
        return 0;
    }
    if (!res_has_wire(res)) return -1;   /* nothing to write the terminating chunk to */
    /* No stream to end: never begun, or the response was reset (a kept-alive connection's next
     * request) or released since. A terminating chunk there would be framing on a connection
     * whose current response is not a stream, or not this caller's. */
    if (res->body_mode != KL_HTTP_BODY_STREAM) return -1;
    if (res->head_request) {          /* no body to end, but the stream is over all the same */
        res->stream_ended = 1;
        return 0;
    }
    if (!res->headers_sent) return -1;   /* its head never went out: no body was begun */

    /* Already ended: there is nothing left to do, and nothing to emit. The terminating chunk is what
     * *ends* a chunked body, so writing a second one does not repeat a harmless step -- it puts
     * framing where the next response on the connection has to start, and because stream_ended is then
     * set the "a stream that was never ended is never kept alive" rule does not fire, so on a stream
     * the driver does keep (docs/contracts/streaming.md bounds the unended stream and the size of the
     * buffered remainder, KlDrain.max_size) the stray bytes go out behind the client. Whether a given
     * streamed response is kept is the driver's existing decision, not this guard's, and it varies with
     * the path taken (scope note, tests/protocols/http/test_completion_output.c).
     * A handler that ends its own stream and a helper that also ends it (kl_http_sse_end, a compression
     * wrapper) is the ordinary way to get here, so the second call reports the success it has always
     * reported and writes nothing: the caller's request -- "this stream is finished" -- is satisfied.
     * Returning -1 instead would be the larger change: it would send a caller that checks the return
     * value down an error path for a state that is exactly what it asked for.
     * Tested against failure, not against the call: stream_ended is set only once the terminator has
     * been accepted for sending -- written inline, or admitted to the drain when one is enabled -- so a
     * termination that failed still returns -1 and is not swallowed here. Acceptance is not delivery:
     * with a drain the terminating bytes can still be queued when this returns 0, which is the
     * documented contract of this function, not a defect of the guard. */
    if (res->stream_ended) return 0;

    if (res->drain_enabled) {
        /* The terminating chunk is never refused by the stream's bound: a producer that filled its
         * buffer to the cap must still be able to end the response. Exactly these 5 bytes get a
         * reserved allowance past max_size (restored at once), behind everything already accepted;
         * a real failure (allocation, transport) is still reported. */
        const size_t cap = res->drain.max_size;
        if (cap > 0 && cap <= SIZE_MAX - 5) res->drain.max_size = cap + 5;
        int wr = kl_drain_write(&res->drain, "0\r\n\r\n", 5);
        res->drain.max_size = cap;
        if (wr < 0) {
            kl_internal_http_response_stream_error(res);
            return -1;
        }
        res->stream_ended = 1;
        res->stream_writable_armed = 0;          /* an ended stream has no writable edge */
        return 0;
    }

    KlIoVec iov = { .base = (void *)"0\r\n\r\n", .len = 5 };
    if (stream_writev_all(res_provider(res), res->conn_fd, res->tls, &iov, 1) < 0) {
        res_send_failed(res);
        return -1;
    }
    res->stream_ended = 1;
    return 0;
}
