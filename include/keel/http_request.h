#ifndef KEEL_HTTP_REQUEST_H
#define KEEL_HTTP_REQUEST_H

#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif


/** @brief Maximum number of request headers. */
#define KL_MAX_HEADERS 64

/*
 * http_request.h is a header-only, zero-allocation part of the public API and is in
 * the freestanding gate (tests/freestanding_headers.c). To stay hosted-libc-free
 * it uses these tiny inline primitives instead of <string.h>/<strings.h>:
 * kl_ascii_strncasecmp for the (ASCII, locale-free) header-name match, and
 * kl_req_strlen/kl_req_memeq for the name-length and byte-compare. Behavior is
 * identical to strlen/memcmp==0; names stay short and match RFC 7230 tokens.
 */

/**
 * @brief ASCII-only, locale-independent case-insensitive compare of the first
 *        @p n bytes of two buffers. Returns 0 when the two @p n-byte spans are
 *        equal ignoring ASCII A-Z/a-z case (header-name matching, RFC 7230).
 */
static inline int kl_ascii_strncasecmp(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb - 'A' + 'a');
        if (ca != cb) return (int)ca - (int)cb;
    }
    return 0;
}

/** @brief Length of a NUL-terminated C string (freestanding strlen). */
static inline size_t kl_req_strlen(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

/** @brief 1 iff the first @p n bytes of @p a and @p b are equal (freestanding). */
static inline int kl_req_memeq(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (a[i] != b[i]) return 0;
    return 1;
}

/** @brief Forward declaration: full definition in http_body_reader.h. */
typedef struct KlHttpBodyReader KlHttpBodyReader;

typedef struct {
    const char *name;   /**< Parameter name pointer. */
    size_t name_len;    /**< Parameter name length. */
    const char *value;  /**< Parameter value pointer. */
    size_t value_len;   /**< Parameter value length. */
} KlHttpParam;

/** @brief Maximum number of route parameters. */
#define KL_HTTP_ROUTER_MAX_PARAMS 16

typedef struct KlHttpRequest KlHttpRequest;

struct KlHttpRequest {
    const char *method;          /**< HTTP method pointer. */
    size_t method_len;           /**< HTTP method length. */
    const char *path;            /**< Request path pointer. */
    size_t path_len;             /**< Request path length. */
    const char *query;           /**< After '?' or NULL. */
    size_t query_len;            /**< Query string length. */
    int version_major;           /**< HTTP major version. */
    int version_minor;           /**< HTTP minor version. */
    int keep_alive;              /**< 1 if connection is keep-alive. */

    struct {
        const char *name;  size_t name_len;
        const char *value; size_t value_len;
    } headers[KL_MAX_HEADERS];  /**< Parsed request headers. */
    int num_headers;             /**< Number of parsed headers. */

    size_t content_length;       /**< Content-Length value. */
    int chunked;                 /**< 1 if Transfer-Encoding: chunked. */
    KlHttpBodyReader *body_reader;   /**< Set by connection layer, NULL if no body. */
    void *ctx;                   /**< Opaque per-request context, set by middleware. */

    KlHttpParam params[KL_HTTP_ROUTER_MAX_PARAMS]; /**< Matched route parameters. */
    int num_params;              /**< Number of matched route parameters. */

    void *_server_ctx;           /**< Opaque: set to KlHttpConn* by connection layer (do not modify). */
};

/** @brief Forward declaration: full definition in http_connection.h. */
typedef struct KlHttpConn KlHttpConn;

/** @brief Typed accessor for the connection handle (preferred over raw _server_ctx). */
static inline KlHttpConn *kl_http_request_conn(const KlHttpRequest *req) {
    return (KlHttpConn *)req->_server_ctx;
}

/**
 * @brief Read-side body flow control: pause / resume request-body reading.
 *
 * A streamed-body consumer whose downstream sink is full calls kl_http_request_pause_body() to stop
 * Keel reading more body bytes off the connection, bounding accumulation without aborting the
 * body. It re-enables reading with kl_http_request_resume_body() once the sink drains. Both are
 * idempotent and must be called on the event-loop thread (e.g. from the body reader's on_data,
 * or later from a watcher/timer/thread-pool completion that drives the sink).
 *
 * Semantics:
 *  - A pause stops the reader's callbacks at once (since 3.6.2): once on_data has paused, no further
 *    on_data and no on_complete runs until the read is resumed, also for input already read (the
 *    later chunks of a chunked body read together, its terminal chunk and trailers). That input is
 *    kept, in order, and fed to the reader first when the read resumes, before anything more is read.
 *  - Readiness: pause drops READ interest immediately; resume re-arms it. Over TLS, the rest of
 *    the record already decrypted when on_data paused may still be read off the engine (at most one
 *    TLS record, about 16 KiB), since the socket would not signal those bytes again; it is kept, not
 *    delivered, until the resume.
 *  - Completion: pause stops posting the next recv; the one already-submitted recv may still
 *    complete (bounded to ≤1 in flight), and what it brings is kept, not delivered, until the
 *    resume; resume feeds what was kept, then posts a fresh recv.
 *  - Body bytes read with the headers and kept while a streaming-async handler that suspended at
 *    dispatch waited are fed on the resume that awaits the body, or, if a pause is in effect then,
 *    when the read is resumed.
 *  - A conn that stays paused is NOT exempt from the idle-read timeout: an indefinitely paused
 *    consumer is eventually timed out (slowloris/backpressure defense). What a paused connection
 *    holds is bounded by its read buffer (on a completion loop, plus the one receive already
 *    posted) for at most read_timeout_ms.
 *  - A client that leaves while the body is paused is seen as before, per backend: on epoll and
 *    poll, whose registration reports a reset even with no interest, a reset ends the connection at
 *    once and the reader gets on_error, then destroy; the end of input (a FIN) is seen only by the
 *    read deadline, on every backend, as is a reset on kqueue and the completion loops: a 408, and
 *    the reader gets only destroy.
 *  - kl_http_request_resume_body called outside a frame that drives the connection (a timer, a
 *    watcher, a thread pool's done_fn) drives the connection before it returns: within the call it
 *    may run on_data and on_complete, a plain route's handler, the send of the answer, the reset for
 *    the next request or the release of the connection, and the reader's destroy. After the call,
 *    the reader's state and the request may be touched only if the application knows they are still
 *    alive (e.g. its destroy has not run).
 *  - Pausing before/outside KL_HTTP_CONN_READING_BODY is a no-op-safe state set; resume only re-arms
 *    when a pause is in effect.
 */
/* const: they mutate the *connection's* read state (via kl_http_request_conn), not the KlHttpRequest. */
void kl_http_request_pause_body(const KlHttpRequest *req);
void kl_http_request_resume_body(const KlHttpRequest *req);

/**
 * @brief Streaming-async handler: yield for more request body ("park on the body reader").
 *
 * The only supported way for a kl_http_server_route_streaming_async / kl_http_router_add_streaming_async
 * handler to signal "I have not produced a response; keep reading body bytes and re-enter me via the
 * body reader's on_data callback." Call this (instead of writing a response) when your incremental
 * reader returns NEED_DATA. Without it the dispatch treats the returning handler as having produced a
 * buffered response and sends it, ending the stream.
 *
 * Call from the streaming-async handler (or its on_data resume) on the event-loop thread. Orthogonal to
 * kl_http_request_pause_body / kl_http_request_resume_body, which are read-side flow control WITHIN the
 * body-reading state; this selects the body-reading state itself. On a route that is not a streaming
 * route it does nothing: that route's body was read before its handler ran.
 *
 * It takes effect only when the innermost frame on the stack drives the request: its handler, a body
 * reader's callback, an op's on_resume, or a thread that frame handed its execution context to.
 * Anywhere else (a timer, a watcher, a thread-pool done_fn, a frame of another connection, a request
 * whose connection has moved on) the call does nothing.
 * Nor does it once the request's body ended in an error the server found reading it (a chunked framing
 * or parse error, an on_data that returned -1, a 100 Continue or a copy of the request head that
 * failed): body processing has ended and that body is not read again (http_body_reader.h). The
 * request can still be answered.
 */
void kl_http_request_await_body(const KlHttpRequest *req);

/**
 * @brief Streaming-async handler: the response is complete, send it (the send-side partner to
 *        kl_http_request_await_body).
 *
 * A kl_http_server_route_streaming_async / kl_http_router_add_streaming_async handler that is resumed
 * from the body reader's on_data callback (rather than via kl_async_complete) has no KlAsyncOp to
 * complete and is not re-invoked by the dispatch, which returns the connection state as the handler left
 * it. Where kl_http_request_await_body says "keep reading", this says "I am done reading; the response I
 * built on kl_http_conn_response() is ready". Call it (on the event-loop thread, from the handler or its
 * on_data resume) after producing the response, including an error response such as 413.
 *
 * It takes effect only when the innermost frame on the stack drives the request: its handler, a body
 * reader's callback, an op's on_resume, or a thread that frame handed its execution context to.
 * Anywhere else (a timer, a watcher, a thread-pool done_fn, a frame of another connection, a request
 * whose connection has moved on) the call does nothing. To answer from there, suspend the request
 * inside one of its frames, while it is still being handled (kl_async_suspend), keep the op, and
 * complete it from there with kl_async_complete. Up to 3.6.1 this
 * documentation described suspending from the timer, watcher or done_fn itself and completing at once;
 * 3.6.2 withdraws that pattern for security reasons, and kl_async_suspend refuses it (async.h).
 *
 * This transitions the connection to sending; it does NOT itself flush, unlike kl_http_response_send
 * (which operates on a KlHttpResponse and writes bytes to the fd). The existing write machinery performs
 * the send, handling partial writes / would-block by re-arming WRITE. Outside a streaming-async handler
 * it has no useful effect.
 */
void kl_http_request_send_response(const KlHttpRequest *req);

/** @brief Find header by name (case-insensitive).
 *  @return Null-terminated value pointer, or NULL if not found. */
static inline const char *kl_http_request_header(const KlHttpRequest *req,
                                            const char *name) {
    size_t nlen = kl_req_strlen(name);
    for (int i = 0; i < req->num_headers; i++) {
        if (req->headers[i].name_len == nlen &&
            kl_ascii_strncasecmp(req->headers[i].name, name, nlen) == 0) {
            return req->headers[i].value;
        }
    }
    return NULL;
}

/** @brief Find header by name (case-insensitive).
 *  @return Value pointer (sets *out_len), or NULL if not found. */
static inline const char *kl_http_request_header_len(const KlHttpRequest *req,
                                                const char *name,
                                                size_t *out_len) {
    size_t nlen = kl_req_strlen(name);
    for (int i = 0; i < req->num_headers; i++) {
        if (req->headers[i].name_len == nlen &&
            kl_ascii_strncasecmp(req->headers[i].name, name, nlen) == 0) {
            if (out_len) *out_len = req->headers[i].value_len;
            return req->headers[i].value;
        }
    }
    return NULL;
}

/** @brief Find route parameter by name.
 *  @return Value pointer (sets *out_len), or NULL if not found. */
static inline const char *kl_http_request_param(const KlHttpRequest *req,
                                            const char *name,
                                            size_t *out_len) {
    size_t nlen = kl_req_strlen(name);
    for (int i = 0; i < req->num_params; i++) {
        if (req->params[i].name_len == nlen &&
            kl_req_memeq(req->params[i].name, name, nlen)) {
            if (out_len) *out_len = req->params[i].value_len;
            return req->params[i].value;
        }
    }
    return NULL;
}

#ifdef __cplusplus
}
#endif

#endif
