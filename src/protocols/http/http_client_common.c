/*
 * http_client_common.c: HTTP/1.1 client shared helpers (sync + async)
 *
 * This TU holds the surface shared by the blocking
 * sync client (http_client_sync.c) and the event-driven async client
 * (http_client_async.c): the CRLF injection guard, the plain/TLS I/O abstraction,
 * heap request formatting, response header helpers, response decompression
 * (buffered + streaming wrapper), and kl_http_client_response_free.
 *
 * These must not pull the blocking path: no poll()/read()/write()/errno here.
 * All allocation through KlAllocator. No Hull dependencies.
 */

/* Private immutable diagnostic name for lifetime-owned I/O facades.
 * Callback identity, not this descriptive name, identifies private observations. */
const char kl_internal_tls_observer_identity[] = "keel-private-tls-io-observation";

#include <keel/http_client.h>
#include <keel/decompress.h>
#include "../../decompress_internal.h"   /* kl_decompress_vtable_valid: required-subset gate */

#include <limits.h>
#include <stdint.h>
#include <string.h>
#include <stddef.h>
#include <sys/types.h>

#include "tls_io_observer.h"
#include "socket.h"     /* seam: kl_sock_* + KlSockAddr (no direct sockaddr) */
#include "http_client_internal.h"
#include "kl_cstr.h"    /* locale-free append builders + ASCII case compare */
#include "url_internal.h"   /* kl_internal_url_authority */

/* ── CRLF injection guard ────────────────────────────────────────── */

int kl_internal_http_client_has_crlf(const char *s, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        if (s[i] == '\r' || s[i] == '\n')
            return 1;
    }
    return 0;
}

/* ── Authority (Host / absolute-form) ──────────────────────────────── */

/* The one authority builder, shared with the WebSocket and HTTP/2 clients (src/url.c). */
int kl_internal_http_client_authority(const KlUrl *url, char *out, size_t cap)
{
    return kl_internal_url_authority(url, out, cap);
}

/* ── I/O abstraction (plain or TLS) ──────────────────────────────── */

kl_ssize_t kl_internal_http_client_io_write(const KlSocketProvider *p, KlSocketHandle fd, KlTls *tls,
                              const void *buf, size_t len)
{
    if (tls)
        return tls->write(tls, fd, buf, len);
    return kl_sock_send(p, fd, buf, len);
}

kl_ssize_t kl_internal_http_client_io_read(const KlSocketProvider *p, KlSocketHandle fd, KlTls *tls,
                             void *buf, size_t len)
{
    if (tls)
        return tls->read(tls, fd, buf, len);
    return kl_sock_recv(p, fd, buf, len);
}

/* ── Build request into heap buffer ──────────────────────────────── */

char *kl_internal_http_client_build_request(KlAllocator *alloc,
                              const char *method, const KlUrl *url,
                              const KlHttpClientHeader *headers, int num_headers,
                              const char *body, size_t body_len,
                              size_t *out_len, int keep_alive,
                              const char *absolute_url)
{
    if (kl_internal_http_client_has_crlf(method, strlen(method)))
        return NULL;
    if (url->path_len > INT_MAX || url->host_len > INT_MAX)
        return NULL;

    const char *target;
    int target_len;
    if (absolute_url) {
        target = absolute_url;
        target_len = (int)strlen(absolute_url);
    } else if (url->path_len > 0) {
        target = url->path;
        target_len = (int)url->path_len;
    } else {
        target = "/";
        target_len = 1;
    }

    char authority[KL_HTTP_CLIENT_HOSTNAME_MAX + 16];
    int alen = kl_internal_http_client_authority(url, authority, sizeof authority);
    if (alen < 0) return NULL;
    char buf[KL_HTTP_CLIENT_REQ_BUF_SIZE];
    size_t off = 0;
    if (kl_internal_buf_append(buf, sizeof(buf), &off, method) != 0 ||
        kl_internal_buf_append_n(buf, sizeof(buf), &off, " ", 1) != 0 ||
        kl_internal_buf_append_n(buf, sizeof(buf), &off, target, (size_t)target_len) != 0 ||
        kl_internal_buf_append(buf, sizeof(buf), &off, " HTTP/1.1\r\nHost: ") != 0 ||
        kl_internal_buf_append_n(buf, sizeof(buf), &off, authority, (size_t)alen) != 0 ||
        kl_internal_buf_append(buf, sizeof(buf), &off, "\r\n") != 0)
        return NULL;

    for (int i = 0; i < num_headers; i++) {
        if (kl_internal_http_client_has_crlf(headers[i].name, strlen(headers[i].name)) ||
            kl_internal_http_client_has_crlf(headers[i].value, strlen(headers[i].value)))
            return NULL;
        if (kl_internal_buf_append(buf, sizeof(buf), &off, headers[i].name) != 0 ||
            kl_internal_buf_append_n(buf, sizeof(buf), &off, ": ", 2) != 0 ||
            kl_internal_buf_append(buf, sizeof(buf), &off, headers[i].value) != 0 ||
            kl_internal_buf_append(buf, sizeof(buf), &off, "\r\n") != 0)
            return NULL;
    }

    if (body && body_len > 0) {
        if (kl_internal_buf_append(buf, sizeof(buf), &off, "Content-Length: ") != 0 ||
            kl_internal_buf_append_u64(buf, sizeof(buf), &off, body_len) != 0 ||
            kl_internal_buf_append(buf, sizeof(buf), &off, "\r\n") != 0)
            return NULL;
    }

    if (kl_internal_buf_append(buf, sizeof(buf), &off, "Connection: ") != 0 ||
        kl_internal_buf_append(buf, sizeof(buf), &off,
                      keep_alive ? "keep-alive" : "close") != 0 ||
        kl_internal_buf_append(buf, sizeof(buf), &off, "\r\n\r\n") != 0)
        return NULL;

    if (body_len > SIZE_MAX - (size_t)off)
        return NULL;
    size_t total = (size_t)off + body_len;
    char *req = kl_malloc(alloc, total);
    if (!req)
        return NULL;

    memcpy(req, buf, (size_t)off);
    if (body && body_len > 0)
        memcpy(req + off, body, body_len);

    *out_len = total;
    return req;
}

/* headers + "Proxy-Authorization: <auth>" in a new array (*owned, *out_n entries; the caller frees it
 * at *out_n * sizeof). NULL on allocation failure. */
const KlHttpClientHeader *kl_internal_http_client_with_proxy_auth(KlAllocator *alloc,
                                                         const KlHttpClientHeader *headers,
                                                         int num_headers, const char *auth,
                                                         KlHttpClientHeader **owned, int *out_n)
{
    *owned = NULL;
    if (num_headers < 0 || num_headers > INT_MAX - 1 ||
        (size_t)num_headers + 1 > SIZE_MAX / sizeof(KlHttpClientHeader))
        return NULL;
    KlHttpClientHeader *h = kl_malloc(alloc, ((size_t)num_headers + 1) * sizeof(KlHttpClientHeader));
    if (!h)
        return NULL;
    if (num_headers > 0)
        memcpy(h, headers, (size_t)num_headers * sizeof(KlHttpClientHeader));
    h[num_headers].name = "Proxy-Authorization";
    h[num_headers].value = auth;
    *owned = h;
    *out_n = num_headers + 1;
    return h;
}

/* ── Build headers-only request into heap buffer (chunked TE) ────── */

char *kl_internal_http_client_build_request_headers_only(KlAllocator *alloc,
                                           const char *method, const KlUrl *url,
                                           const KlHttpClientHeader *headers,
                                           int num_headers, size_t *out_len,
                                           int keep_alive,
                                           const char *absolute_url)
{
    if (kl_internal_http_client_has_crlf(method, strlen(method)))
        return NULL;
    if (url->path_len > INT_MAX || url->host_len > INT_MAX)
        return NULL;

    const char *target;
    int target_len;
    if (absolute_url) {
        target = absolute_url;
        target_len = (int)strlen(absolute_url);
    } else if (url->path_len > 0) {
        target = url->path;
        target_len = (int)url->path_len;
    } else {
        target = "/";
        target_len = 1;
    }

    char authority[KL_HTTP_CLIENT_HOSTNAME_MAX + 16];
    int alen = kl_internal_http_client_authority(url, authority, sizeof authority);
    if (alen < 0) return NULL;
    char buf[KL_HTTP_CLIENT_REQ_BUF_SIZE];
    size_t off = 0;
    if (kl_internal_buf_append(buf, sizeof(buf), &off, method) != 0 ||
        kl_internal_buf_append_n(buf, sizeof(buf), &off, " ", 1) != 0 ||
        kl_internal_buf_append_n(buf, sizeof(buf), &off, target, (size_t)target_len) != 0 ||
        kl_internal_buf_append(buf, sizeof(buf), &off, " HTTP/1.1\r\nHost: ") != 0 ||
        kl_internal_buf_append_n(buf, sizeof(buf), &off, authority, (size_t)alen) != 0 ||
        kl_internal_buf_append(buf, sizeof(buf), &off, "\r\n") != 0)
        return NULL;

    for (int i = 0; i < num_headers; i++) {
        if (kl_internal_http_client_has_crlf(headers[i].name, strlen(headers[i].name)) ||
            kl_internal_http_client_has_crlf(headers[i].value, strlen(headers[i].value)))
            return NULL;
        if (kl_internal_buf_append(buf, sizeof(buf), &off, headers[i].name) != 0 ||
            kl_internal_buf_append_n(buf, sizeof(buf), &off, ": ", 2) != 0 ||
            kl_internal_buf_append(buf, sizeof(buf), &off, headers[i].value) != 0 ||
            kl_internal_buf_append(buf, sizeof(buf), &off, "\r\n") != 0)
            return NULL;
    }

    if (kl_internal_buf_append(buf, sizeof(buf), &off,
                      "Transfer-Encoding: chunked\r\nConnection: ") != 0 ||
        kl_internal_buf_append(buf, sizeof(buf), &off,
                      keep_alive ? "keep-alive" : "close") != 0 ||
        kl_internal_buf_append(buf, sizeof(buf), &off, "\r\n\r\n") != 0)
        return NULL;

    char *req = kl_malloc(alloc, (size_t)off);
    if (!req)
        return NULL;
    memcpy(req, buf, (size_t)off);
    *out_len = (size_t)off;
    return req;
}

/* ── Response header helpers ──────────────────────────────────────── */

const char *kl_internal_http_client_find_header_value(const KlHttpClientResponse *resp,
                                        const char *name)
{
    for (int i = 0; i < resp->num_headers; i++) {
        if (kl_internal_ascii_strcasecmp(resp->headers[i].name, name) == 0)
            return resp->headers[i].value;
    }
    return NULL;
}

void kl_internal_http_client_remove_header(KlHttpClientResponse *resp, const char *name)
{
    for (int i = 0; i < resp->num_headers; i++) {
        if (kl_internal_ascii_strcasecmp(resp->headers[i].name, name) == 0) {
            /* The array is allocated at exactly num_headers entries, and kl_http_client_response_free
             * frees it at that size. Shrinking the count alone would free it with the wrong size, so
             * move the survivors into an array of the new size. If that allocation fails, keep the
             * header: a stale header is harmless, a wrong-size free is not. */
            int n = resp->num_headers - 1;
            KlHttpClientHeader *nh = NULL;
            if (n > 0) {
                nh = kl_malloc(&resp->alloc, (size_t)n * sizeof(KlHttpClientHeader));
                if (!nh) return;
            }
            kl_free(&resp->alloc, (char *)resp->headers[i].name,
                    strlen(resp->headers[i].name) + 1);
            kl_free(&resp->alloc, (char *)resp->headers[i].value,
                    strlen(resp->headers[i].value) + 1);
            if (nh)                                     /* NULL only when no header survives */
                for (int j = 0, k = 0; j < resp->num_headers; j++)
                    if (j != i) nh[k++] = resp->headers[j];
            kl_free(&resp->alloc, resp->headers,
                    (size_t)resp->num_headers * sizeof(KlHttpClientHeader));
            resp->headers = nh;
            resp->num_headers = n;
            return;
        }
    }
}

/* Connection is a comma-separated token list (RFC 9110 7.6.1): "close" anywhere in it closes. */
static int connection_has_close(const char *v)
{
    while (*v) {
        while (*v == ' ' || *v == '\t' || *v == ',') v++;
        const char *t = v;
        while (*v && *v != ',' && *v != ' ' && *v != '\t') v++;
        if (v - t == 5 && kl_ascii_strncasecmp(t, "close", 5) == 0) return 1;
    }
    return 0;
}

int kl_internal_http_client_server_wants_close(const KlHttpClientResponse *resp)
{
    if (resp->closes)                   /* what the parser derived (HTTP/1.0 rules included) */
        return 1;
    for (int i = 0; i < resp->num_headers; i++) {
        if (kl_internal_ascii_strcasecmp(resp->headers[i].name, "Connection") == 0 &&
            connection_has_close(resp->headers[i].value))
            return 1;
    }
    return 0;
}

/* ── Response decompression (buffered) ────────────────────────────── */

/* Accumulates a decompressed body for the bounded buffered path: grows a NUL-terminated buffer and
 * refuses output past max as soon as it is produced, rather than after the whole body inflated. */
typedef struct {
    KlAllocator *alloc;
    char        *buf;
    size_t       len, cap;     /* cap bytes allocated; len + 1 <= cap once anything is held */
    size_t       max;
    int          too_large;
} BoundedBody;

static int bounded_body_emit(void *ctx, const char *data, size_t n)
{
    BoundedBody *b = ctx;
    if (n > b->max || b->len > b->max - n) { b->too_large = 1; return -1; }
    if (b->len + n + 1 > b->cap) {
        size_t want = b->cap ? b->cap : 256;
        while (want < b->len + n + 1) want *= 2;          /* len + n + 1 <= max + 1: no overflow */
        if (want > b->max + 1) want = b->max + 1;
        char *nb = kl_realloc(b->alloc, b->buf, b->cap, want);
        if (!nb) return -1;
        b->buf = nb;
        b->cap = want;
    }
    memcpy(b->buf + b->len, data, n);
    b->len += n;
    return 0;
}

/**
 * Post-process a buffered response: decompress body if Content-Encoding
 * matches the decompressor's encoding. Replaces body and removes header.
 */
int kl_internal_http_client_decompress_response_body(KlHttpClientResponse *resp,
                                       KlDecompressConfig *dcfg, size_t max)
{
    if (!dcfg || !dcfg->factory)
        return 0;  /* no decompression configured: not an error */
    if (!resp->body || resp->body_len == 0)
        return 0;

    const char *enc = kl_internal_http_client_find_header_value(resp, "Content-Encoding");
    if (!enc)
        return 0;  /* no encoding: nothing to do */

    /* Create session and check encoding match */
    KlDecompress *decomp = dcfg->factory(dcfg->ctx, &resp->alloc);
    if (!decomp)
        return -1;
    if (!kl_decompress_vtable_valid(decomp)) {
        if (decomp->destroy) decomp->destroy(decomp);   /* guard: a malformed table may omit destroy */
        return -1;
    }

    const char *supported = decomp->encoding(decomp);
    if (kl_internal_ascii_strcasecmp(enc, supported) != 0) {
        decomp->destroy(decomp);
        return 0;  /* encoding mismatch: leave body as-is */
    }

    if (max > 0 && max < SIZE_MAX - 1) {
        /* Bounded: inflate through the streaming op and stop at the limit, so a small body that
         * inflates past it costs at most max bytes, not the whole inflated size first. */
        BoundedBody b = { &resp->alloc, NULL, 0, 0, max, 0 };
        /* The input with flush=0, then the final call with none (decompress.h: data NULL, len 0 when
         * flush=1); a backend may ignore input on the final call, or refuse it. */
        int frc = decomp->dfeed(decomp, resp->body, resp->body_len, 0, bounded_body_emit, &b);
        if (frc == 0 && !b.too_large)
            frc = decomp->dfeed(decomp, NULL, 0, 1, bounded_body_emit, &b);
        decomp->destroy(decomp);
        if (frc < 0 || b.too_large) {
            if (b.buf) kl_free(&resp->alloc, b.buf, b.cap);
            return b.too_large ? -2 : -1;
        }
        if (b.cap != b.len + 1) {                /* body-shaped: freed later at body_len + 1 */
            char *nb = kl_realloc(&resp->alloc, b.buf, b.cap, b.len + 1);
            if (!nb) { if (b.buf) kl_free(&resp->alloc, b.buf, b.cap); return -1; }
            b.buf = nb;
        }
        b.buf[b.len] = '\0';
        kl_free(&resp->alloc, resp->body, resp->body_len + 1);
        resp->body = b.buf;
        resp->body_len = b.len;
        kl_internal_http_client_remove_header(resp, "Content-Encoding");
        return 0;
    }

    /* Unbounded: one shot. */
    char *out = NULL;
    size_t out_len = 0;
    int rc = decomp->decompress(decomp, resp->body, resp->body_len,
                                 &out, &out_len, &resp->alloc);
    decomp->destroy(decomp);

    if (rc < 0)
        return -1;

    /* The decompressor's buffer is out_len bytes (KlDecompress contract: free with out_len), while a
     * response body is NUL-terminated and freed at body_len + 1. Move it into a body-shaped buffer
     * so every later free uses the size the block was allocated with. */
    if (out_len > SIZE_MAX - 1) {
        kl_free(&resp->alloc, out, out_len);
        return -1;
    }
    char *body = kl_malloc(&resp->alloc, out_len + 1);
    if (!body) {
        kl_free(&resp->alloc, out, out_len);
        return -1;
    }
    if (out_len) memcpy(body, out, out_len);
    body[out_len] = '\0';
    if (out) kl_free(&resp->alloc, out, out_len);

    /* Replace body */
    kl_free(&resp->alloc, resp->body, resp->body_len + 1);
    resp->body = body;
    resp->body_len = out_len;

    /* Remove Content-Encoding header */
    kl_internal_http_client_remove_header(resp, "Content-Encoding");

    return 0;
}

/* ── Streaming decompression wrapper ─────────────────────────────── */

/* Hold decoded output produced after the user paused (bounded; see DecompStreamWrap). */
static int decomp_stash(DecompStreamWrap *w, const char *data, size_t len)
{
    if (len > KL_HTTP_CLIENT_DECOMP_STASH_MAX - w->stash_len) {
        w->failed = 1;
        return -1;
    }
    size_t need = w->stash_len + len;
    if (need > w->stash_cap) {
        size_t cap = w->stash_cap ? w->stash_cap : 4096;
        while (cap < need)
            cap *= 2;                               /* need <= STASH_MAX: no overflow */
        if (cap > KL_HTTP_CLIENT_DECOMP_STASH_MAX)
            cap = KL_HTTP_CLIENT_DECOMP_STASH_MAX;
        char *nb = kl_realloc(w->ds.alloc, w->stash, w->stash_cap, cap);
        if (!nb) {
            w->failed = 1;
            return -1;
        }
        w->stash = nb;
        w->stash_cap = cap;
    }
    memcpy(w->stash + w->stash_len, data, len);
    w->stash_len += len;
    return 0;
}

static void decomp_stash_free(DecompStreamWrap *w)
{
    if (w->stash)
        kl_free(w->ds.alloc, w->stash, w->stash_cap);
    w->stash = NULL;
    w->stash_len = w->stash_off = w->stash_cap = 0;
}

/* Hand one fragment to the user. Returns 0 to go on, -1 to abort; a PAUSE sets w->paused (only on a
 * pausable wrapper: the sync path cannot resume, so there PAUSE aborts as before). */
static int decomp_deliver(DecompStreamWrap *w, const char *data, size_t len)
{
    if (!w->user_on_body)
        return 0;
    int r = w->user_on_body(data, len, w->user_data);
    if (r == KL_HTTP_CLIENT_BODY_CONTINUE)
        return 0;
    if (r == KL_HTTP_CLIENT_BODY_PAUSE && w->pausable) {
        w->paused = 1;
        return 0;
    }
    return -1;
}

static int decomp_emit_to_user(void *ctx, const char *data, size_t len)
{
    DecompStreamWrap *w = ctx;
    if (len == 0)
        return 0;
    /* max_response_size bounds the decompressed bytes delivered, not only those on the wire. */
    if (w->max > 0 && (len > w->max || w->emitted > w->max - len)) {
        w->failed = 1;
        return -1;
    }
    w->emitted += len;
    if (w->paused)
        return decomp_stash(w, data, len);   /* the decoder cannot stop mid-feed: hold the rest */
    return decomp_deliver(w, data, len);
}

int kl_internal_http_client_decomp_on_headers(int status, const KlHttpClientHeader *headers,
                                int num_headers, void *user_data)
{
    DecompStreamWrap *w = user_data;

    /* Check if Content-Encoding matches our decompressor */
    for (int i = 0; i < num_headers; i++) {
        if (kl_internal_ascii_strcasecmp(headers[i].name, "Content-Encoding") == 0) {
            /* Create session and check encoding */
            KlDecompress *decomp = w->dcfg->factory(w->dcfg->ctx,
                                                      w->ds.alloc);
            if (decomp && !kl_decompress_vtable_valid(decomp)) {
                /* Malformed session: leave decompression inactive (graceful, like an
                 * encoding mismatch). Guard destroy (a malformed table may omit it). */
                if (decomp->destroy) decomp->destroy(decomp);
                decomp = NULL;
            }
            if (decomp) {
                const char *supported = decomp->encoding(decomp);
                if (kl_internal_ascii_strcasecmp(headers[i].value, supported) == 0) {
                    w->ds.decomp = decomp;
                    w->ds.error = 0;
                    w->active = 1;
                    w->stoppable = w->pausable && decomp->dfeed_stoppable != NULL;
                } else {
                    decomp->destroy(decomp);
                }
            }
            break;
        }
    }

    if (w->user_on_headers)
        return w->user_on_headers(status, headers, num_headers, w->user_data);
    return 0;
}

/* Emit for dfeed_stoppable: hand the fragment to the user and, if the user paused on it, ask the
 * decoder to stop (1). The decoder must not emit again in that call; if it does, the stream fails
 * rather than deliver while paused or hold the output here. */
static int decomp_emit_stoppable(void *ctx, const char *data, size_t len)
{
    DecompStreamWrap *w = ctx;
    if (len == 0)
        return 0;
    if (w->paused) {
        w->failed = 1;
        return -1;
    }
    if (w->max > 0 && (len > w->max || w->emitted > w->max - len)) {
        w->failed = 1;
        return -1;
    }
    w->emitted += len;
    if (decomp_deliver(w, data, len) < 0)
        return -1;
    if (w->paused) {
        w->stop_asked = 1;
        return 1;
    }
    return 0;
}

/* One dfeed_stoppable call. Returns 0 (all input taken, nothing held), PAUSE (the user paused: the
 * input not taken is in pend_in and, if the decoder stopped with work left, feed_more / flush_more
 * say to call it again first), or -1. The decoder's report is checked, so one that breaks the
 * contract (stops unasked, claims more input than it was given, or says it finished without taking
 * all of it) fails the stream instead of replaying bytes or spinning through empty resumes: every
 * resume that calls the decoder again follows a fragment the user accepted and paused on. */
static int decomp_feed_stoppable(DecompStreamWrap *w, const char *data, size_t len, int flush)
{
    KlDecompressStream *ds = &w->ds;
    size_t consumed = 0;
    w->stop_asked = 0;
    int r = ds->error ? -1
                      : ds->decomp->dfeed_stoppable(ds->decomp, data, len, flush, &consumed,
                                                    decomp_emit_stoppable, w);
    if (r < 0 || w->failed || (r != 0 && r != 1) || (r == 1 && !w->stop_asked) || consumed > len ||
        (r == 0 && consumed != len)) {
        ds->error = 1;
        w->failed = 1;
        return -1;
    }
    w->feed_more = r == 1;
    w->flush_more = r == 1 && flush;
    w->pend_in = consumed < len ? data + consumed : NULL;
    w->pend_in_len = len - consumed;
    return w->paused ? KL_HTTP_CLIENT_BODY_PAUSE : 0;
}

/* Feed compressed input. A stoppable decoder takes it whole and stops itself at the user's pause; a
 * pausable wrapper over any other decoder feeds it in bounded slices and stops between slices once
 * the user paused, leaving the unfed rest in pend_in. Returns 0, PAUSE, or -1. */
static int decomp_feed(DecompStreamWrap *w, const char *data, size_t len)
{
    if (w->stoppable)
        return decomp_feed_stoppable(w, data, len, 0);
    size_t slice = w->pausable ? KL_HTTP_CLIENT_DECOMP_SLICE : len;
    size_t off = 0;
    while (off < len) {
        size_t n = len - off < slice ? len - off : slice;
        if (kl_decompress_stream_feed(&w->ds, data + off, n, 0, decomp_emit_to_user, w) < 0) {
            w->failed = 1;
            return -1;
        }
        off += n;
        if (w->paused) {
            w->pend_in = off < len ? data + off : NULL;
            w->pend_in_len = len - off;
            return KL_HTTP_CLIENT_BODY_PAUSE;
        }
    }
    return 0;
}

int kl_internal_http_client_decomp_on_body(const char *data, size_t len, void *user_data)
{
    DecompStreamWrap *w = user_data;
    if (w->active) {
        int r = decomp_feed(w, data, len);
        if (r < 0 && !w->failed)
            w->failed = 1;   /* a user abort inside an emit surfaces as a failed feed */
        return r;
    }
    /* Passthrough */
    if (w->user_on_body) {
        int r = w->user_on_body(data, len, w->user_data);
        if (r == KL_HTTP_CLIENT_BODY_PAUSE && !w->pausable)
            return KL_HTTP_CLIENT_BODY_ABORT;
        return r;
    }
    return 0;
}

void kl_internal_http_client_decomp_on_complete(void *user_data)
{
    DecompStreamWrap *w = user_data;
    if (w->active) {
        /* Final flush: a failure here (a truncated stream) fails the request; on_complete has no
         * error channel, so the client checks `failed` once the response is parsed. A stoppable
         * decoder stopped part-way keeps its session (and the trailer check) for the resume; other
         * decoders' output after a pause is stashed like any other. */
        if (w->stoppable)
            (void)decomp_feed_stoppable(w, NULL, 0, 1);
        else if (kl_decompress_stream_feed(&w->ds, NULL, 0, 1, decomp_emit_to_user, w) < 0)
            w->failed = 1;
        if (!w->feed_more || w->failed) {
            kl_decompress_stream_free(&w->ds);
            w->active = 0;
        }
    }
    /* on_complete means the body ended AND decoded cleanly: a failed decode (including the final
     * flush's trailer check) is reported through on_done only, paused or not. */
    if (w->failed)
        return;
    if (w->paused) {
        w->complete_pending = 1;   /* the user hears of completion only after the resume */
        return;
    }
    if (w->user_on_complete)
        w->user_on_complete(w->user_data);
}

int kl_internal_http_client_decomp_resume(DecompStreamWrap *w)
{
    w->paused = 0;
    /* 1. Output already decoded: in bounded fragments, stopping at the next pause. */
    while (w->stash_off < w->stash_len) {
        size_t n = w->stash_len - w->stash_off;
        if (n > KL_HTTP_CLIENT_DECOMP_FRAG)
            n = KL_HTTP_CLIENT_DECOMP_FRAG;
        const char *frag = w->stash + w->stash_off;
        w->stash_off += n;
        if (decomp_deliver(w, frag, n) < 0)
            return -1;
        if (w->paused)
            return 1;
    }
    decomp_stash_free(w);   /* drained: no memory is held while running */
    /* 2. A stoppable decoder: the work it stopped on (output it still holds, then the input it did
     *    not take; in the final flush, then the trailer check). */
    if (w->stoppable && (w->feed_more || w->pend_in_len > 0)) {
        const char *in = w->pend_in;
        size_t n = w->pend_in_len;
        int flush = w->flush_more;
        w->pend_in = NULL;
        w->pend_in_len = 0;
        w->feed_more = w->flush_more = 0;
        int r = decomp_feed_stoppable(w, in, n, flush);
        if (flush && (r < 0 || !w->feed_more)) {
            /* The final flush finished (or failed). As when it runs unpaused, a failure skips
             * on_complete and is reported once the response completes (KL_ERR_COMPRESS). */
            kl_decompress_stream_free(&w->ds);
            w->active = 0;
            if (r < 0) {
                w->complete_pending = 0;
                return 0;
            }
        }
        if (r < 0)
            return -1;
        if (r == KL_HTTP_CLIENT_BODY_PAUSE)
            return 1;
    }
    /* 2'. Other decoders: compressed input the parser already framed but had not fed yet. */
    if (!w->stoppable && w->pend_in_len > 0) {
        const char *in = w->pend_in;
        size_t n = w->pend_in_len;
        w->pend_in = NULL;
        w->pend_in_len = 0;
        int r = decomp_feed(w, in, n);
        if (r < 0)
            return -1;
        if (r == KL_HTTP_CLIENT_BODY_PAUSE)
            return 1;
    }
    /* 3. The message completed while paused: the user's on_complete was deferred to here. */
    if (w->complete_pending) {
        w->complete_pending = 0;
        if (w->user_on_complete)
            w->user_on_complete(w->user_data);
    }
    return 0;
}

void kl_internal_http_client_decomp_release(DecompStreamWrap *w)
{
    if (w->active) {
        kl_decompress_stream_free(&w->ds);
        w->active = 0;
    }
    decomp_stash_free(w);
    w->pend_in = NULL;
    w->pend_in_len = 0;
}

/* ── Response free ────────────────────────────────────────────────── */

void kl_http_client_response_free(KlHttpClientResponse *resp)
{
    if (!resp || !resp->alloc.malloc)
        return;

    if (resp->body) {
        kl_free(&resp->alloc, resp->body, resp->body_len + 1);
        resp->body = NULL;
        resp->body_len = 0;
    }

    if (resp->headers) {
        for (int i = 0; i < resp->num_headers; i++) {
            kl_free(&resp->alloc, (char *)resp->headers[i].name,
                    strlen(resp->headers[i].name) + 1);
            kl_free(&resp->alloc, (char *)resp->headers[i].value,
                    strlen(resp->headers[i].value) + 1);
        }
        kl_free(&resp->alloc, resp->headers,
                (size_t)resp->num_headers * sizeof(KlHttpClientHeader));
        resp->headers = NULL;
    }
    resp->num_headers = 0;
    resp->status = 0;
    memset(&resp->alloc, 0, sizeof(resp->alloc));
}

/* Every object type this file places in memory obtained from a KlAllocator. */
KL_STATIC_ASSERT_ALLOC_ALIGN(KlHttpClientHeader);

/* Compare the callback installed by this TU, not a copied descriptive name.
 * Other TUs must not compare their own static-inline callback addresses. */
void kl_internal_tls_observer_pending_output(const KlSocketProvider *provider) {
    if (provider && provider->ops && provider->ops->io_status == tls_observe_status)
        ((KlTlsIoObservation *)provider->context)->blocked |= KL_EVENT_WRITE;
}

/* One immutable private facade survives through final inner retirement. Later
 * external bindings remain caller-owned; the original route never changes. */
typedef struct {
    KlTls base;
    KlTls *inner;
    KlAllocator alloc;
    KlTlsIoObservation io; /* immutable provider/ops/base addresses until destroy */
    const KlSocketProvider *current_base;
    int unobserved_rebinding;
} ObservedTlsOwner;
KL_STATIC_ASSERT_ALLOC_ALIGN(ObservedTlsOwner);

static void observed_tls_destroy(KlTls *self);
static ObservedTlsOwner *observed_tls_owner(KlTls *tls) {
    return tls && tls->destroy == observed_tls_destroy ? (ObservedTlsOwner *)tls : NULL;
}
int kl_internal_tls_observer_is(const KlTls *tls) {
    return tls && tls->destroy == observed_tls_destroy;
}
static void observed_tls_begin(ObservedTlsOwner *t) {
    t->io.blocked = t->io.failed = 0;
    t->io.input = t->io.output = 0;
    t->io.calls = 0;
}
static KlTlsResult observed_tls_handshake(KlTls *self, KlSocketHandle fd) {
    ObservedTlsOwner *t = (ObservedTlsOwner *)self;
    if (!t->inner) return KL_TLS_ERROR;
    observed_tls_begin(t);
    return t->inner->handshake(t->inner, fd);
}
static kl_ssize_t observed_tls_read(KlTls *self, KlSocketHandle fd, void *buf, size_t len) {
    ObservedTlsOwner *t = (ObservedTlsOwner *)self;
    if (!t->inner) return -1;
    observed_tls_begin(t);
    return t->inner->read(t->inner, fd, buf, len);
}
static kl_ssize_t observed_tls_write(KlTls *self, KlSocketHandle fd, const void *buf, size_t len) {
    ObservedTlsOwner *t = (ObservedTlsOwner *)self;
    if (!t->inner) return -1;
    observed_tls_begin(t);
    return t->inner->write(t->inner, fd, buf, len);
}
static KlTlsResult observed_tls_shutdown(KlTls *self, KlSocketHandle fd) {
    ObservedTlsOwner *t = (ObservedTlsOwner *)self;
    if (!t->inner) return KL_TLS_ERROR;
    observed_tls_begin(t);
    return t->inner->shutdown(t->inner, fd);
}
static size_t observed_tls_pending(KlTls *self) {
    ObservedTlsOwner *t = (ObservedTlsOwner *)self;
    if (!t->inner) return 0;
    /* pending is part of the current read/completion observation. A private
     * bounded lookahead can add owned wire without discarding earlier needs. */
    return t->inner->pending(t->inner);
}
static void observed_tls_reset(KlTls *self) {
    ObservedTlsOwner *t = (ObservedTlsOwner *)self;
    if (t->inner) t->inner->reset(t->inner);
    observed_tls_begin(t);
    /* Retained borrows can survive reset. An unobserved routing history cannot
     * become observable merely because the protocol state was reset. */
}
static void observed_tls_destroy(KlTls *self) {
    ObservedTlsOwner *t = (ObservedTlsOwner *)self;
    KlAllocator alloc = t->alloc;
    if (t->inner) t->inner->destroy(t->inner);
    kl_free(&alloc, t, sizeof(*t));
}
static void observed_tls_provider(KlTls *self, const KlSocketProvider *base) {
    ObservedTlsOwner *t = (ObservedTlsOwner *)self;
    if (!t->inner || base == t->current_base) return;
    t->current_base = base;
    if (base == t->io.base) {
        t->inner->set_socket_provider(t->inner, &t->io.provider);
    } else {
        /* Preserve legitimate external setter semantics without mutating an
         * earlier retained facade or allocating an unbounded binding registry.
         * Framework reuse will retire/reconnect this unobservable history. */
        t->unobserved_rebinding = 1;
        t->inner->set_socket_provider(t->inner, base);
    }
}
static const char *observed_tls_alpn(KlTls *self) {
    ObservedTlsOwner *t = (ObservedTlsOwner *)self;
    return t->inner->alpn_protocol(t->inner);
}
static int observed_tls_hostname(KlTls *self, const char *name) {
    ObservedTlsOwner *t = (ObservedTlsOwner *)self;
    return t->inner->set_hostname(t->inner, name);
}
static int observed_tls_peer(KlTls *self, KlPeerCert *out) {
    ObservedTlsOwner *t = (ObservedTlsOwner *)self;
    return t->inner->peer_cert(t->inner, out);
}
static int observed_tls_feed(KlTls *self, const void *buf, size_t len) {
    ObservedTlsOwner *t = (ObservedTlsOwner *)self;
    return t->inner->feed_input(t->inner, buf, len);
}
static kl_ssize_t observed_tls_drain(KlTls *self, void *buf, size_t len) {
    ObservedTlsOwner *t = (ObservedTlsOwner *)self;
    return t->inner->drain_output(t->inner, buf, len);
}
static int observed_tls_eof(KlTls *self) {
    ObservedTlsOwner *t = (ObservedTlsOwner *)self;
    return t->inner->at_eof(t->inner);
}
KlTls *kl_internal_tls_observer_wrap(KlTls *inner, const KlSocketProvider *base, KlAllocator *alloc) {
    if (!inner || !inner->set_socket_provider) return inner;
    const ObservedTlsOwner *existing = observed_tls_owner(inner);
    if (existing) {
        if (!existing->unobserved_rebinding && existing->io.base == base) return inner;
        inner->destroy(inner);
        return NULL;
    }
    ObservedTlsOwner *t = kl_malloc(alloc, sizeof(*t));
    if (!t) { inner->destroy(inner); return NULL; }
    memset(t, 0, sizeof(*t));
    t->inner = inner; t->alloc = *alloc;
    tls_observe_init(&t->io, base);
    t->current_base = base;
    t->base.handshake = observed_tls_handshake;
    t->base.read = observed_tls_read; t->base.write = observed_tls_write;
    t->base.shutdown = observed_tls_shutdown; t->base.pending = observed_tls_pending;
    t->base.reset = observed_tls_reset; t->base.destroy = observed_tls_destroy;
    t->base.set_socket_provider = observed_tls_provider;
    t->base.alpn_protocol = inner->alpn_protocol ? observed_tls_alpn : NULL;
    t->base.set_hostname = inner->set_hostname ? observed_tls_hostname : NULL;
    t->base.peer_cert = inner->peer_cert ? observed_tls_peer : NULL;
    t->base.feed_input = inner->feed_input ? observed_tls_feed : NULL;
    t->base.drain_output = inner->drain_output ? observed_tls_drain : NULL;
    t->base.at_eof = inner->at_eof ? observed_tls_eof : NULL;
    inner->set_socket_provider(inner, &t->io.provider);
    return &t->base;
}
KlTls *kl_internal_tls_observer_inner(KlTls *tls) {
    ObservedTlsOwner *t = observed_tls_owner(tls);
    return t ? t->inner : tls;
}
KlTls *kl_internal_tls_observer_take_inner(KlTls *tls) {
    ObservedTlsOwner *t = observed_tls_owner(tls);
    if (!t) return tls;
    KlTls *inner = t->inner; t->inner = NULL; return inner;
}
void kl_internal_tls_observer_replace_inner(KlTls *tls, KlTls *inner) {
    ObservedTlsOwner *t = observed_tls_owner(tls);
    if (t) { t->inner = inner; observed_tls_begin(t); }
}
const KlSocketProvider *kl_internal_tls_observer_provider(KlTls *tls) {
    ObservedTlsOwner *t = observed_tls_owner(tls);
    return t ? &t->io.provider : NULL;
}
int kl_internal_tls_observer_reusable(KlTls *tls, const KlSocketProvider *base) {
    ObservedTlsOwner *t = observed_tls_owner(tls);
    return !t || (!t->unobserved_rebinding && t->io.base == base);
}
KlEventMask kl_internal_tls_observer_want(KlTls *tls) {
    ObservedTlsOwner *t = observed_tls_owner(tls);
    return t && !t->unobserved_rebinding ? t->io.blocked : 0;
}

size_t kl_internal_tls_observer_output(KlTls *tls) {
    ObservedTlsOwner *t = observed_tls_owner(tls);
    return t && !t->unobserved_rebinding ? t->io.output : 0;
}

kl_ssize_t kl_internal_tls_observed_read(KlTls *tls, const KlSocketProvider *base,
                          KlSocketHandle fd, void *buf, size_t len, KlEventMask *want) {
    (void)base;
    kl_ssize_t n = tls->read(tls, fd, buf, len);
    KlEventMask observed = kl_internal_tls_observer_want(tls);
    *want = n == 0 && observed ? observed : KL_EVENT_READ;
    return n;
}
