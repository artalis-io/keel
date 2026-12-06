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
    int keep_alive;              /**< 1 if connection is keep-alive. Keel's: read it; end it with kl_http_request_end_keepalive. */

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

    void *_server_ctx;           /**< Opaque: set to KlHttpConn* by connection layer (do not modify);
                                      NULL once its connection is released or reads its next
                                      request (see kl_http_request_conn). */
};

/** @brief Forward declaration: full definition in http_connection.h. */
typedef struct KlHttpConn KlHttpConn;

/**
 * @brief Typed accessor for the connection handle (preferred over raw _server_ctx).
 *
 * Lifetime of a request pointer: a server-owned KlHttpRequest is valid while its request is being
 * handled, from the dispatch until its answer is complete (including any async suspension and the
 * body reader's callbacks in between). A pointer kept past that point is stale:
 *  - once the connection is released (closed and its slot returned to the pool), and once a
 *    kept-alive connection starts reading its next request, the request names no connection:
 *    this returns NULL, the request API refuses it (no effect) and the peer accessors fail;
 *  - while the connection is in no request phase (draining after its final answer, upgraded to
 *    WebSocket or HTTP/2, or closing), kl_http_request_await_body and kl_http_request_send_response
 *    refuse it (they return -1);
 *  - once the slot is handling a LATER request (the storage is per connection slot and is reused),
 *    the same pointer names that later request, and Keel cannot tell the two apart. Do not keep a
 *    request pointer past its request: drop it when the response is sent or the connection's
 *    on_cancel / body reader on_error / destroy runs.
 * Using the pointer after kl_http_server_free is undefined.
 */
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
 *  - A pause stops the reader's callbacks at once: once on_data has paused, no further on_data and
 *    no on_complete runs until the read is resumed, also for input already read (the later chunks
 *    of a chunked body read together, its terminal chunk and trailers). That input is kept, in
 *    order, and fed to the reader first when the read resumes, before anything more is read.
 *  - Readiness: pause drops READ interest immediately; resume re-arms it. Over TLS, the rest of
 *    the record already decrypted when on_data paused may still be read off the engine (at most one
 *    TLS record, about 16 KiB), since the socket would not signal those bytes again; it is kept, not
 *    delivered, until the resume.
 *  - Completion: pause stops posting the next recv; the one already-submitted recv may still
 *    complete (bounded to ≤1 in flight), and what it brings is kept, not delivered, until the
 *    resume; the resumed read delivers what was kept, then reads on.
 *  - Called outside a callback of the request's own connection, kl_http_request_resume_body()
 *    schedules the body read; the body's callbacks run from the server loop in a later iteration,
 *    never inside this call. Outside means as for the writers' frame rule below: a timer, a
 *    watcher, a thread-pool done_fn, on_deadline, on_cancel, a thread that did not take the
 *    execution context with kl_http_server_exec_transfer_in, and a frame of another connection of
 *    this server or another, even one running on top of a frame of this connection (an on_resume
 *    run by a kl_async_complete this connection's on_data made, resuming this body through a kept
 *    request pointer): the frame of this connection beneath it does not feed the rest of the body
 *    when it returns either. A callback that runs nested inside a frame of this connection (an
 *    on_cancel run by a kl_async_cancel that frame made, for instance) is inside that frame.
 *  - Body bytes read with the headers and kept while a streaming-async handler that suspended at
 *    dispatch waited are delivered first once the resumed body is read, before anything read after
 *    them. A pause in effect keeps them until the body is resumed.
 *  - A conn that stays paused is NOT exempt from the idle-read timeout: an indefinitely paused
 *    consumer is eventually timed out (slowloris/backpressure defense). What a paused connection
 *    holds is bounded by its read buffer (read_cap; on a completion loop, plus the one receive
 *    already posted) for at most read_timeout_ms.
 *  - A client that leaves while the body is paused is seen as before, per backend: on epoll and
 *    poll, whose registration reports a reset even with no interest, a reset ends the connection at
 *    once and the reader gets on_error, then destroy; the end of input (a FIN) is seen only by the
 *    read deadline, on every backend, as is a reset on kqueue and the completion loops: a 408, and
 *    the reader gets only destroy.
 *  - kl_http_request_resume_body never drives the connection inside the call, from any caller: no
 *    on_data, on_complete, handler, send, reset or release runs before it returns. What the
 *    connection holds (kept body bytes, an owed on_complete, records held in the TLS engine) is
 *    marked for the server loop's carry pass, and input still to arrive is read by the loop. The
 *    reader and the request stay valid across the call; after the loop has run, touch them only if
 *    the application knows they are still alive (e.g. its destroy has not run).
 *  - Pausing before/outside KL_HTTP_CONN_READING_BODY is a no-op-safe state set; resume only re-arms
 *    when a pause is in effect, and only while the body is being read.
 *  - While a suspension of the connection is pending (kl_async_suspend), both only record the flag:
 *    no READ interest changes and no receive is posted (the connection carries only its hang-up
 *    watch). kl_async_complete applies the flag when on_resume awaits the body.
 *  - A request pointer kept past its request (see kl_http_request_conn for when it stops being
 *    valid) is refused once its connection is released or has moved on to reading its next request.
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
 * Orthogonal to kl_http_request_pause_body / kl_http_request_resume_body, which are read-side flow
 * control WITHIN the body-reading state (and, unlike the writers, may be called outside a frame);
 * this selects the body-reading state itself.
 *
 * Frame rule (both writers, kl_http_request_await_body and kl_http_request_send_response): advancing
 * a request requires that the innermost frame on the stack drives that request's connection: its
 * handler, a body reader's
 * callback, or an op's on_resume, or a thread such a frame has handed its execution context to
 * (kl_http_server_exec_transfer_in/out). Elsewhere (a timer, a watcher, a thread-pool done_fn,
 * on_deadline, on_cancel, a frame of another connection of this server or another, even one
 * running on top of a frame of this connection) the call returns -1 and changes nothing,
 * since no frame there acts on the state it selects; to act from there, suspend in a frame and
 * end the op with its token (async.h, "Three authorities"). A callback that runs nested inside a
 * frame of the connection (an on_cancel run by a kl_async_cancel that frame made, for instance) is
 * inside that frame. Answering and then awaiting the rest of the body in the same frame is supported.
 *
 * Refused (returns -1, nothing changed) when the request no longer names a connection handling a
 * request: its connection was released, has moved on to its next request's head, is draining after its final
 * answer, was upgraded, or is closing. See kl_http_request_conn for when a request pointer stops
 * being valid; a pointer kept until its slot handles a later request acts on that request.
 *
 * Also refused on a route that is not a streaming route (and for a request no route matched): its
 * body was read before its handler ran (with no route, its body, if any, was discarded before it was
 * answered), so there is nothing to await, and the request is answered as it stands.
 *
 * Also refused while a suspension of the connection is pending (kl_async_suspend, until its
 * on_resume or on_cancel is entered): the pending op owns the request's lifecycle. Await the body
 * from on_resume instead (kl_async_complete makes that legal), or before suspending.
 *
 * Also refused, for the rest of the request, once body processing ended in an error: the body was
 * cut short (the client's end of input or reset, a failed read; the connection is then committed
 * to its end), or the server refused it as it read it (a framing or parse error, an on_data that
 * returned -1; see http_body_reader.h). The body is not read again, which is what keeps a second
 * on_error from being delivered. A refused body's request is still handled: see
 * kl_http_request_send_response.
 *
 * A refusal is recoverable and leaves the connection exactly as it was. If the connection was
 * already awaiting the body (a frame earlier selected it), the reads go on and on_data follows as
 * before; otherwise no on_data follows, and a caller that parked a consumer on the body must not
 * wait for it and should fail that wait instead.
 *
 * @param req The request (NULL is refused).
 * @return 0 if the connection now awaits the body; -1 if the call was refused (see above).
 */
int kl_http_request_await_body(const KlHttpRequest *req);

/**
 * @brief Streaming-async handler: the response is complete, send it (the send-side partner to
 *        kl_http_request_await_body).
 *
 * A kl_http_server_route_streaming_async / kl_http_router_add_streaming_async handler that is resumed
 * from the body reader's on_data callback (rather than via kl_async_complete) has no KlAsyncOp to
 * complete and is not re-invoked by the dispatch, which returns the connection state as the handler left
 * it. Where kl_http_request_await_body says "keep reading", this says "I am done reading; the response I
 * built on kl_http_conn_response() is ready". Call it (from the handler, a body reader's callback or an
 * op's on_resume; see the frame rule below) after producing the response, including an error response such as 413.
 *
 * This transitions the connection to sending; it does NOT itself flush, unlike kl_http_response_send
 * (which operates on a KlHttpResponse and writes bytes to the fd). The existing write machinery performs
 * the send, handling partial writes / would-block by re-arming WRITE. Outside a streaming-async handler
 * it has no useful effect.
 *
 * Refused (returns -1, nothing changed) under the same conditions as kl_http_request_await_body, except
 * its refusal on a route that is not a streaming route, which applies to kl_http_request_await_body
 * only: a request whose connection was released, has moved on to its next request's head, is
 * draining after its final answer, was upgraded, or is closing, while a suspension of its
 * connection is pending, and once the request's body was cut short by the transport (from the body
 * reader's on_error: the connection is already committed to closing, CLOSED, before that
 * on_error runs). A body the server refused as it read it does not refuse it:
 * that on_error, on a streaming route still in its body phase, and the on_resume of an op suspended
 * there may select the request's answer (http_body_reader.h). A
 * response built while an op is pending is sent by its completion: kl_async_complete sends what
 * on_resume leaves, and on_resume may also call this. See kl_http_request_conn for when a request
 * pointer stops being valid.
 *
 * Sent while the request's body is still being read, the response ends body processing
 * deliberately (an early response; http_body_reader.h): unless a frame awaits the body again, the
 * reader gets no further callback but its destroy, the connection is not kept alive, and a FIN or a
 * reset that comes later gives the reader no on_error. A body awaited again after the answer is
 * being read once more: an unexpected end of the transport then owes the reader its on_error.
 *
 * Frame rule (both writers, kl_http_request_await_body and kl_http_request_send_response): advancing
 * a request requires that the innermost frame on the stack drives that request's connection: its
 * handler, a body reader's
 * callback, or an op's on_resume, or a thread such a frame has handed its execution context to
 * (kl_http_server_exec_transfer_in/out). Elsewhere (a timer, a watcher, a thread-pool done_fn,
 * on_deadline, on_cancel, a frame of another connection of this server or another, even one
 * running on top of a frame of this connection) the call returns -1 and changes nothing,
 * since no frame there acts on the state it selects; to act from there, suspend in a frame and
 * end the op with its token (async.h, "Three authorities"). A callback that runs nested inside a
 * frame of the connection (an on_cancel run by a kl_async_cancel that frame made, for instance) is
 * inside that frame. Answering and then awaiting the rest of the body in the same frame is supported.
 *
 * A refusal is recoverable: the response stays built, and the connection is answered by whatever owns
 * it then (the pending op's completion), or not at all if the request is over.
 *
 * @param req The request (NULL is refused).
 * @return 0 if the connection now sends its response; -1 if the call was refused (see above).
 */
int kl_http_request_send_response(const KlHttpRequest *req);

/**
 * @brief End keep-alive: the connection is not reused after this request's response (4.0).
 *
 * One intent: the response to @p req is its connection's last. The response is finished and sent as
 * it would be otherwise (nothing is cut short, cancelled or closed now); once it is complete the
 * connection ends as an HTTP/1.1 connection that is not kept alive does (the bounded drain of unread
 * request input, then the close) instead of reading another request. Request input already received
 * past this request, or held for later (a TLS record decrypted ahead), is never dispatched.
 *
 * The head: while no byte of the response head has been written, the head says `Connection: close`
 * (unless the handler set a Connection header itself, which is sent as set) and never
 * `Connection: keep-alive`. Once any byte of the head is out (a stream head, a partial buffered send),
 * or the head is already posted to a completion loop, the head stays exactly as committed and only
 * the reuse changes.
 *
 * Upgrades: a request whose keep-alive was ended is not upgraded. On a WebSocket route the handshake
 * is refused as an invalid one is (400, then the close); an `Upgrade: h2c` is declined, and the
 * request is served over HTTP/1.1. A request on which the call is never made upgrades as before.
 *
 * The call only records the decision: it sends nothing, does no I/O, changes no connection state,
 * dispatches nothing, completes or cancels no op and calls no callback. It does not take over the
 * response, restart body processing or revive a request that ended. It is idempotent and monotone:
 * nothing makes the connection reusable again. Keel decides reuse from its own state
 * (req.keep_alive and res.close_notice); the call is the way to change it, not writes to those
 * fields. It composes with every other reason keep-alive ends (the client's `Connection: close`, an
 * HTTP/1.0 request, a graceful drain, an unread body); a graceful drain and kl_http_server_stop
 * behave exactly as without it.
 *
 * Authority (the writers' frame rule; no other): the innermost frame on the calling thread must drive
 * @p req's connection: its handler, its pre- or post-body middleware, a body reader's callback, an
 * op's on_resume, or a thread such a frame has handed its execution context to with
 * kl_http_server_exec_transfer_in. A frame of the connection that has just suspended it may call it
 * too: the op's completion sends its answer and then ends the connection. Work that ends with
 * kl_async_complete (a thread-pool done_fn, a timer, a watcher, a done_fn run by
 * kl_thread_pool_free after kl_http_server_run returned) cannot call it directly: give the op an
 * on_resume and call it there. kl_async_complete runs on_resume in a frame of the connection
 * before it sends the response or reads anything more from the connection.
 *
 * @param req The request (NULL is refused).
 * @return 0 when the connection will not be reused after this request: ended now, or already (a
 *         repeated call, or a connection already draining after its final answer or closing,
 *         changes nothing).
 *         -1, nothing changed: the innermost frame on the calling thread does not drive the request's
 *         connection (a timer, a watcher, a done_fn, on_deadline, an on_cancel outside a frame of
 *         the connection, a frame of another connection even one entered on top of this
 *         connection's, a hand-off thread that did not call kl_http_server_exec_transfer_in);
 *         @p req is NULL or names no HTTP/1.1 connection handling it (an HTTP/2 stream's request, a
 *         request whose connection was released or has moved on to its next request); or the
 *         connection was upgraded (WebSocket, HTTP/2).
 */
int kl_http_request_end_keepalive(const KlHttpRequest *req);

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
