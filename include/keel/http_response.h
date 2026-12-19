#ifndef KEEL_HTTP_RESPONSE_H
#define KEEL_HTTP_RESPONSE_H

#include <keel/allocator.h>
#include <keel/handle.h>
#include <keel/drain.h>
#include <keel/socket.h>   /* KlIoVec */
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif


typedef struct KlTls KlTls;
/* Back-pointer to the owning event ctx (for the internal socket provider,
 * ctx->sockets). Opaque forward decl keeps the provider seam out of this header. */
struct KlEventCtx;

/**
 * @brief Most application header fields one response holds (kl_http_response_header()), on
 *        HTTP/1.x and HTTP/2 alike.
 *
 * A field counts once per line: one added twice counts twice, and a connection-specific field that
 * HTTP/2 does not send (Connection, Keep-Alive, ...) still counts. The lines a body setter derives
 * (at most one each of Content-Type, Content-Encoding, Vary: Accept-Encoding and Cache-Control) and
 * the framing the server adds are not counted: room for them is reserved beside this bound, so a
 * response holding this many application fields still takes any body or stream, and every field it
 * holds is sent. The same bound Keel applies to a request's headers (KL_MAX_HEADERS).
 */
#define KL_HTTP_RESPONSE_MAX_HEADERS 64

/** @brief Pluggable write callback: same signature as sh_json's ShJsonWriteFn. */
typedef int (*KlHttpResponseWriteFn)(void *ctx, const char *data, size_t len);

typedef enum {
    KL_HTTP_BODY_NONE,       /**< No body */
    KL_HTTP_BODY_BUFFER,     /**< Buffered body */
    KL_HTTP_BODY_FILE,       /**< File body (sendfile) */
    KL_HTTP_BODY_STREAM      /**< Chunked streaming body */
} KlHttpBodyMode;

typedef struct KlHttpResponse {
    KlAllocator *alloc;     /**< Allocator for header buffer */
    KlSocketHandle conn_fd;            /**< Connection file descriptor */

    char *hdr_buf;          /**< Header buffer (allocated, grows via allocator) */
    size_t hdr_len;         /**< Header buffer used length */
    size_t hdr_cap;         /**< Header buffer capacity */

    int status;             /**< HTTP status code */
    int headers_sent;       /**< 1 if headers already flushed */
    KlHttpBodyMode body_mode;   /**< Body mode (none/buffer/file/stream) */

    const char *body;       /**< Buffered body pointer (borrowed) */
    size_t body_len;        /**< Buffered body length */

    char *body_owned;       /**< Owned body copy (for kl_http_response_body_copy) */
    size_t body_owned_size; /**< Owned body copy size */

    int file_fd;            /**< File descriptor for sendfile */
    uint64_t file_size;     /**< File size in bytes */
    uint64_t file_offset;   /**< File offset for sendfile resume */

    int stream_error;       /**< Streaming error flag */
    int stream_ended;       /**< 1 = end_stream called (drain flush will close), or the response
                                 was released or reset between a connection's requests: no stream
                                 can be begun or written until it is initialized again */
    int stream_inflight;    /**< Internal (historical name): 1 while the response is the one embedded in
                                 a pooled server connection, whose output queue a completion loop
                                 sends a stream through; 0 for any other response (an HTTP/2 stream's,
                                 a standalone one). Set by the server; do not touch. */

    KlDrain drain;          /**< Streaming backpressure buffer */
    int drain_enabled;      /**< 0 = off (default), 1 = on */

    size_t send_offset;     /**< Buffer send progress (partial writev resume) */

    int keep_alive;         /**< Keep-alive flag (set by connection layer) */
    int head_request;       /**< 1 if HEAD request (suppress body) */

    KlTls *tls;             /**< TLS session (NULL for plaintext) */
    struct KlEventCtx *ctx; /**< Back-pointer to event ctx (for ctx->sockets;
                                 bound with conn_fd, preserved across reset) */
    /* Appended after 3.5.0. */
    int close_notice;       /**< Internal: the connection closes after this response, for a server
                                 reason (a graceful drain; the head then says Connection: close
                                 unless the handler set a Connection header itself) or because the
                                 handler's own Connection header lists close (noted when the head is
                                 assembled; no keep-alive is announced beside it). Set by the
                                 server and the head's assembly. */

    /* Appended after 3.5.0: bounded streaming (kl_http_response_stream_try_writev). Set by the
     * server or by these functions; do not touch. */
    size_t stream_capacity;           /**< bound on pending stream output; 0 = the default (1 MiB) */
    int    stream_writable_armed;     /**< 1 = a WOULD_BLOCK armed the writable edge */
    void (*stream_writable_fn)(void *ctx); /**< the writable edge (a KlHttpStreamWritableFn) */
    void  *stream_writable_ctx;       /**< its argument */

    /* Appended after 3.6.0: a stream carried by something other than HTTP/1.1 chunked framing (an
     * HTTP/2 stream's response). Set by the server or by these functions; do not touch. */
    const struct KlHttpStreamSink *stream_sink; /**< where the stream's body goes (NULL: chunked) */
    void  *stream_sink_ctx;           /**< its argument */
    void (*stream_close_fn)(void *ctx, int completed); /**< the close notification (a KlHttpStreamCloseFn) */
    void  *stream_close_ctx;          /**< its argument */

    /* Appended for 4.0: the response commit. Set by the server and by these functions; do not touch. */
    int head_committed;     /**< Internal: the head was handed to an output driver, whether or not a
                                 byte of it was written yet (assembled for a send on any loop; an HTTP/2
                                 stream's answer submitted). With headers_sent (unchanged: a head byte
                                 was written, or a begun stream's head written or queued, all of it
                                 or, for a begin that failed part way, some of it) and
                                 send_offset it makes the response committed
                                 (kl_http_response_committed()). */
    int hdr_derived;        /**< Internal: which lines of hdr_buf a body setter derived from the body
                                 it set (Content-Type, Content-Encoding, the Accept-Encoding member of
                                 Vary, Cache-Control), as opposed to the application's ("Header
                                 ownership" below). Set by these functions; do not touch. */
} KlHttpResponse;

/**
 * @brief Initialize a response, allocating the header buffer.
 * @param res   Response to initialize.
 * @param alloc Allocator for header buffer growth.
 * @return 0 on success, -1 on allocation failure.
 */
int  kl_http_response_init(KlHttpResponse *res, KlAllocator *alloc);

/**
 * @brief Fast reinit for keep-alive: reuses header buffer, no alloc.
 *
 * On a response kl_http_response_free() released, it allocates the header buffer again (as
 * kl_http_response_init() does); if that fails, the response stays released and refuses writes.
 */
void kl_http_response_reset(KlHttpResponse *res);

/**
 * @brief Set the HTTP status code (default 200).
 *
 * Only before the response is committed (see kl_http_response_committed()). On a committed
 * response, and on one kl_http_response_free() released, the call is refused and changes nothing:
 * the status stays the one the head was committed with, which is what the access log reports. A
 * NULL @p res is refused the same way.
 *
 * It returned nothing through 3.x. A caller that ignores the result compiles and behaves as before;
 * only a function pointer of the old type needs its type updated.
 *
 * @return 0 when the status was set, -1 when the call was refused (a NULL, committed or released
 *         response).
 */
int kl_http_response_status(KlHttpResponse *res, int code);

/**
 * @brief Append an application header. Both name and value must be null-terminated.
 *        Strings containing CR or LF are rejected (header injection guard).
 *        Only before the response is committed (see kl_http_response_committed()): a
 *        committed response refuses it and its headers stay as committed. There are no trailers.
 *
 * Header ownership (docs/contracts/streaming.md, "Header ownership"). The header is the
 * application's: no body setter removes or replaces it.
 * - Content-Length and Transfer-Encoding are framing, derived from the body when the head is
 *   built: refused.
 * - Content-Type and Cache-Control take precedence over a value a body setter derived (json, error,
 *   SSE): if the field is currently derived, the derived line is removed and this one added; a
 *   derived setter called later derives none of it. Vary with a value that lists Accept-Encoding
 *   does the same for the member compression derives; any other Vary value is added beside it.
 * - Content-Encoding is symmetric with compression: while compression owns it (the body is one
 *   compression encoded) this call refuses it, as a different label would misdescribe the body;
 *   while the application owns it, compression refuses the response
 *   (kl_http_response_body_compress(), kl_http_compress_stream_begin()). Replacing the compressed
 *   body with a plain body removes the derived Content-Encoding, and the application may then set
 *   its own. Each refusal leaves the configuration and its ownership as they were.
 * - Anything else is appended. Ownership is not multiplicity: a field added twice is sent twice.
 * - A response holds at most KL_HTTP_RESPONSE_MAX_HEADERS application fields. The call that would
 *   add one more is refused and the response is unchanged; the fields already set are sent as set,
 *   on HTTP/1.x and HTTP/2 alike. An application Content-Type, Cache-Control or Vary listing
 *   Accept-Encoding that would supersede a derived line counts as an added field: at the limit it
 *   is refused and the derived line stays. Derived and framing lines never count against it, and a
 *   body setter that replaces the body (and its derived lines) consumes none of it. The fields set
 *   so far are the "Name: value\r\n" lines of hdr_buf.
 * - An empty name, or a name containing ':', is refused: the field a line belongs to is what
 *   precedes its first ':', so such a name would add a line of another field than the one checked.
 *   No other field-name validation is made.
 *
 * @return 0 on success, -1 on failure (CRLF injection, a NULL @p res, @p name or @p value, alloc
 *         failure, an empty name or one with ':', a framing field, Content-Encoding over a compressed body,
 *         a committed or released response, or one already holding KL_HTTP_RESPONSE_MAX_HEADERS
 *         application fields). On -1 the response is unchanged.
 */
int kl_http_response_header(KlHttpResponse *res, const char *name, const char *value);

/**
 * @brief Set a buffered body (pointer is borrowed, not copied).
 *
 * The body setters below (this one, kl_http_response_body_copy(), kl_http_response_file(),
 * kl_http_response_json(), kl_http_response_error()) and kl_http_response_body_compress()
 * (http_compress.h) refuse a committed response (kl_http_response_committed()): one whose
 * stream has begun (the stream is its body), or whose head was sent or handed to the server's send.
 * They change nothing (a file body's descriptor stays the response's), and those that return a
 * value return -1. A NULL @p res is refused the same way by each of them: nothing is touched, and
 * those that return a value return -1.
 *
 * NULL data with a length is refused the same way by the setters that take a length (this one,
 * kl_http_response_body_copy(), kl_http_response_json(), kl_http_response_body_compress()): nothing
 * changes (status, headers and any body set before stay as they are), and those that return a
 * value return -1. This one returns nothing, so a caller that may pass NULL checks it first. NULL
 * data with no length is a valid empty body.
 *
 * A response has one body: buffered (one of these setters) or streamed (a begin), never both.
 * Before the response is committed the setters may replace one another: the last body set is the
 * one sent. The header lines a setter derived from its body go with it (kl_http_response_json()
 * and kl_http_response_error() derive Content-Type, kl_http_response_body_compress()
 * Content-Encoding and Vary: Accept-Encoding): a later setter removes them before it derives its
 * own, and this one, kl_http_response_body_copy() and kl_http_response_file() derive none. The
 * application's headers (kl_http_response_header(), middleware) are never removed or replaced by a
 * body setter (docs/contracts/streaming.md, "Header ownership"). A file body that another body replaces (another file, or any of these setters) has
 * its descriptor closed by the replacement (kl_http_response_file()). Once a body has
 * been set by any of these setters, an explicitly empty one (`len` 0) included, a stream can no
 * longer begin on the response: kl_http_response_begin_stream(), kl_http_sse_begin() and
 * kl_http_compress_stream_begin() refuse it and leave the body, the status and the headers as they
 * were, so the buffered response is what is sent. There is no call that clears a body.
 *
 * @param res  Response.
 * @param data Body bytes (must remain valid until send completes).
 * @param len  Length in bytes.
 */
void kl_http_response_body_borrow(KlHttpResponse *res, const char *data, size_t len);

/**
 * @brief Set a buffered body by copying data into an owned buffer.
 *
 * Unlike kl_http_response_body_borrow(), the data is copied into a response-owned
 * allocation that is freed by kl_http_response_reset() / kl_http_response_free().
 * Safe when the source may be freed before the response is sent.
 *
 * @p data may point into the response's current body, including the response's owned body (one
 * set by this function or by kl_http_response_body_compress()): the copy is taken before that
 * body is released.
 *
 * On -1 the response is unchanged: it keeps its body, length, body mode and owned body, and that
 * body is what a later send transmits. A caller that does not want it sent sets another body;
 * kl_http_response_body_borrow() allocates nothing.
 *
 * Memory: a replacement briefly holds the response's owned body and the new copy together, so
 * under a bounded allocator a large replacement can return -1 (keeping the previous body) where
 * the same body set on an empty response would fit.
 *
 * @param res  Response.
 * @param data Body bytes (copied). May be NULL when @p len is 0.
 * @param len  Length in bytes. 0 sets an empty body and allocates nothing.
 * @return 0 on success; -1 if the allocation fails, if @p data is NULL with a nonzero @p len, or on
 *         a response that is NULL, released or committed. On -1 the response is unchanged.
 */
int kl_http_response_body_copy(KlHttpResponse *res, const char *data, size_t len);

/**
 * @brief Set a file body for zero-copy sendfile transfer.
 *
 * @p fd is a FILE descriptor, not a socket handle, and so is an `int` like every other file descriptor
 * on this surface: `KlSocketOps.sendfile` takes `int in_fd` beside `KlSocketHandle out_fd`,
 * `KlFileIO.submit` takes `int file_fd` beside `KlSocketHandle sock_fd`, and `KlHttpResponse.file_fd`
 * stores it as an `int`. It reaches `sendfile(2)` on POSIX and `_get_osfhandle()` on Windows, both of
 * which take an `int`.
 *
 * It was declared `KlSocketHandle` (pointer-width) through 3.0.1, which made it the one place on the
 * public API where a file descriptor was typed as a socket handle. On 64-bit Windows that is a real
 * narrowing, which MSVC correctly diagnoses; the value itself has always been a small `int`, so no
 * call that ever worked stops working.
 *
 * @param res  Response.
 * On Windows open it in binary mode (`_O_BINARY`): a text-mode descriptor translates CRLF and stops
 * at 0x1A, so it reads fewer bytes than `size`, and the response fails (HTTP/2 answers 500).
 *
 * A size the send paths cannot count (more than SIZE_MAX bytes: a file of 4 GiB or more on a 32-bit
 * build) is refused when the response is sent: nothing is written and the send fails (the server
 * closes the connection), rather than a truncated Content-Length and body.
 *
 * Ownership: once the call is accepted the descriptor is the response's, and the response closes
 * it exactly once: when another body replaces this one (another descriptor given to this function,
 * kl_http_response_body_borrow(), kl_http_response_body_copy(), kl_http_response_json(),
 * kl_http_response_error() or kl_http_response_body_compress(), each when it succeeds), or else
 * when the response is reset or freed. The caller does not close it. Setting the descriptor the
 * response already holds again (with the same or another size) keeps it open. A setter that is
 * refused or fails (it returns -1, or changes nothing) does not close it. In particular a committed
 * file response refuses every body setter, so a descriptor a send is still reading (a sendfile, a
 * completion loop's zero-copy file send) is closed only by the reset or free that ends the response.
 *
 * A call the response refuses (a committed response, a begun stream included, or a response
 * kl_http_response_free() released) changes nothing and does not take the descriptor: it stays the
 * caller's to close. The caller can tell by res->file_fd, which is then not @p fd. A NULL @p res is
 * refused the same way: the descriptor stays the caller's.
 *
 * @param fd   Open file descriptor (on success, ownership transferred to the response: closed
 *             when another body replaces it, or by kl_http_response_reset() /
 *             kl_http_response_free()).
 * @param size File size in bytes.
 */
void kl_http_response_file(KlHttpResponse *res, int fd, uint64_t size);

/**
 * @brief Free response resources (header buffer, close file fd).
 *
 * The response is left with no header buffer, no stream and no write target (only its allocator
 * kept): every stream call on it answers KL_HTTP_STREAM_CLOSED (or -1) and writes nothing, and every
 * setter and send (header, status, body, file, json, error, send, begin_stream, enable_drain) is
 * refused before it changes anything or touches the allocator, until kl_http_response_init() or
 * kl_http_response_reset() makes it usable again (a refused kl_http_response_file() leaves the
 * descriptor with the caller). A second free is harmless. This is a lifecycle state, not
 * stale-pointer protection: once the storage is initialized for another response, a pointer kept
 * from before acts on that response. A server connection's response is freed when the connection
 * is released, and initialized again for the slot's next connection. An HTTP/1.x producer does not
 * keep this pointer: outside a driving frame a suspended one takes it from kl_async_conn(token) for
 * each access. An HTTP/2 producer holds its begun stream's response only until the stream's close
 * notification (docs/contracts/streaming.md, "Lifetime").
 */
void kl_http_response_free(KlHttpResponse *res);

/**
 * @brief Convenience: set status, Content-Type: application/json, and body (borrowed, as
 *        kl_http_response_body_borrow()).
 *
 * The Content-Type is derived from this body: it replaces the header lines the previous body
 * derived, and goes when a later setter replaces this body. An application Content-Type
 * (kl_http_response_header()) takes precedence: with one on the response this derives none and
 * still succeeds (docs/contracts/streaming.md, "Header ownership").
 *
 * Refused (-1) before the status or a header changes for NULL @p json with a length, and on a
 * NULL @p res, a committed response (a begun stream included) or one kl_http_response_free()
 * released.
 *
 * On -1 the response is unchanged: the status, the headers (and which are derived) and the body
 * (an owned body, a file body's descriptor) are exactly as before the call, whether it was refused
 * or the Content-Type header could not be added (an allocation failure).
 * @return 0 on success, -1 on failure (as above, or the header could not be added).
 */
int kl_http_response_json(KlHttpResponse *res, int code, const char *json, size_t len);

/**
 * @brief Convenience: set status, Content-Type: text/plain, and error message (borrowed, as
 *        kl_http_response_body_borrow(); NULL @p message is an empty body).
 *
 * The Content-Type is derived as in kl_http_response_json(): it replaces the previous body's
 * derived lines (a json Content-Type included, so the response carries one), and an application
 * Content-Type takes precedence.
 *
 * Refused (-1) on a NULL @p res, a committed response (a begun stream included) or one
 * kl_http_response_free() released.
 * On -1 the response is unchanged: the status, the headers (and which are derived) and the body
 * are exactly as before the call, whether it was refused or the Content-Type header could not be
 * added (an allocation failure).
 * @return 0 on success, -1 on failure (as above, or the header could not be added).
 */
int kl_http_response_error(KlHttpResponse *res, int code, const char *message);

/**
 * @brief Enable drain-based backpressure for chunked streaming.
 *
 * Must be called before kl_http_response_begin_stream(). When enabled,
 * kl_stream_write() buffers data on would-block instead of spin-looping.
 *
 * The drain's writer flushes HTTP/1.1 bytes to the response's write target, so a response with no
 * HTTP/1.1 target refuses it: the buffered remainder could never be flushed. A committed response
 * (a begun stream included) refuses it too: its drain, if any, holds output a new one would drop.
 *
 * @param res      Response.
 * @param alloc    Allocator for drain buffer.
 * @param max_size Hard cap on buffered bytes (0 = unlimited).
 * @return 0 on success, -1 on error (including a response with no HTTP/1.1 write target, and a
 *         committed one).
 */
int kl_http_response_enable_drain(KlHttpResponse *res, KlAllocator *alloc,
                              size_t max_size);

/**
 * @brief Begin chunked streaming response.
 *
 * Emits eagerly: the status line, the headers and the terminating framing go out through the
 * response's write target as this is called. A response with no HTTP/1.1 write target (any response
 * never bound to a socket) therefore fails before any byte is produced, with @p out_write / @p
 * out_ctx left untouched: a failed begin with nothing out (below), not a refusal, since its body
 * mode becomes a stream. Check the return value before writing.
 *
 * An HTTP/2 stream's response is the exception: its body is not chunked but sent as the stream's
 * DATA by the HTTP/2 session. The begin submits the stream's HEADERS (the status and the headers
 * set so far), and every stream call below works on it as on HTTP/1.1, with the same bound
 * (counting payload bytes; there is no chunk framing). The stream stays open after the handler
 * returns: a producer writes it later and learns of its end from kl_http_response_stream_on_close().
 * This needs a session with the streaming ops (KlHttp2ServerSession::submit_stream_response; the
 * bundled nghttp2 adapter has them); with one that lacks them the begin fails with nothing out and
 * the stream is answered 500, unless a fallback body is set.
 *
 * The writer returns 0 when the chunk was accepted and -1 otherwise. It refuses, writing nothing,
 * once the stream has ended (kl_http_response_end_stream succeeded): termination is final, and a
 * chunk after the terminating chunk would be read as the start of the next response on the
 * connection. That refusal leaves the ended body intact. It refuses too when the response was reset
 * or released, and fails (stickily) on a transport or allocation error.
 *
 * NULL data with a length is an invalid write: on an open stream the writer returns -1 and fails
 * the stream as kl_http_response_stream_try_write() does with the same input (sticky; HTTP/1.x ends
 * the connection with no terminating chunk, HTTP/2 resets the stream), on a HEAD response too: the
 * argument is checked before a HEAD response takes the write. NULL data with no length is a valid
 * empty write: 0, nothing emitted.
 *
 * One stream per response: refused (-1, nothing written or changed) once the response is committed
 * (its head sent or handed to the server's send, a stream begun) or a stream was ended on it, and
 * on a server connection's response between requests.
 *
 * One body per response: refused the same way once a body has been set on it by any body setter
 * (kl_http_response_body_borrow(), kl_http_response_body_copy(), kl_http_response_json(),
 * kl_http_response_error(), kl_http_response_body_compress(), kl_http_response_file()), an
 * explicitly empty body included. The refusal preserves the response: its body (a file body's
 * descriptor stays the response's and is closed when the response is reset or freed), its status
 * and its headers are unchanged, @p out_write and @p out_ctx are left untouched, and the buffered
 * response is what is sent, on HTTP/1.x and HTTP/2 alike. A begin refused before anything is
 * written (a body already set, a committed response) writes nothing. A begin with no write target
 * writes nothing either, but is a failed begin with nothing out (below).
 *
 * A begin that fails (-1) once it has started (an allocation, the transport, or the outbound buffer's
 * bound, kl_http_response_stream_capacity(), refusing part of the head) leaves the response in one
 * of two states, and kl_http_response_committed() tells which:
 * - 1: some of its head may have left: written, or kept in the outbound buffer to be written. On
 *   TLS every failure once the head's write has started counts, whether or not the session took a
 *   byte (a failed or would-block TLS write leaves the session's state unknown). The head cannot be taken back: the response is committed and failed, every setter (a
 *   fallback body included) is refused, nothing more of it is written, and the server closes the
 *   connection after the partial head.
 * - 0: nothing of its head left. The status and every header the begin added (Transfer-Encoding;
 *   kl_http_sse_begin()'s and kl_http_compress_stream_begin()'s own) are as they were before it, so a
 *   fallback body set now is sent exactly as it would have been without the begin. Only its body
 *   mode differs: it stays a stream whose head never went out (not failed:
 *   kl_http_response_stream_error() was not called), so a second begin is refused, and with no
 *   fallback body the server sends nothing and closes the connection (HTTP/2: answers 500), as for
 *   any stream that never got its head out.
 * To answer with a fallback body when a stream cannot begin, attempt the begin first and, if it
 * fails, set the fallback body only when kl_http_response_committed() answers 0.
 *
 * On a server connection it may be called as in a frame of the request or, like the body writes
 * and kl_http_response_end_stream(), out of frame while the connection is suspended: on the
 * response of the connection the pending suspension's token names (kl_async_conn(),
 * kl_http_conn_response(), fetched again for each access and never kept), with the loop's
 * execution context held (docs/contracts/streaming.md, "Producing later").
 *
 * A NULL @p res, @p out_write or @p out_ctx is refused (-1) before anything changes: no head is
 * written or submitted (on HTTP/2, no HEADERS), the status, headers and body mode are untouched,
 * the response stays uncommitted, and neither out-pointer is written.
 *
 * @param res       Response.
 * @param status    HTTP status code.
 * @param out_write Receives the write callback function (required: not NULL).
 * @param out_ctx   Receives the write callback context (required: not NULL).
 * @return 0 on success, -1 on write error, when the response has no HTTP/1.1 write target (a
 *         failed begin with nothing out), or when it is refused (a NULL argument, or a stream or a
 *         body already set, above).
 */
int kl_http_response_begin_stream(KlHttpResponse *res, int status,
                             KlHttpResponseWriteFn *out_write, void **out_ctx);

/**
 * @brief End chunked stream (sends final zero-length chunk).
 *
 * Needs the same write target as kl_http_response_begin_stream(): with none there is no stream to
 * terminate, and it is refused rather than framing written somewhere else.
 *
 * Idempotent once it has succeeded: once the terminating chunk has been accepted for sending, a
 * further call emits nothing and returns 0. A second terminating chunk would not be a repeat of a
 * harmless step -- it is framing the client reads as the start of whatever comes next on the
 * connection.
 *
 * Success is acceptance, not delivery: it means the terminating chunk was handed to this response's
 * output path (written inline, or admitted to the drain when one is enabled by
 * kl_http_response_enable_drain()), and bytes may still be queued when the call returns. Neither
 * physical transmission nor any peer acknowledgment follows from a 0 return.
 *
 * A call that *failed* is not a completed one: it returns -1, and a retry still reports the failure
 * rather than being swallowed as "already ended".
 *
 * Once it succeeded no body byte can follow: every stream writer (the one from
 * kl_http_response_begin_stream, kl_http_response_stream_try_writev, the compressed writers) refuses.
 * The connection is reused for another request only after everything, the terminating chunk
 * included, was sent.
 *
 * With no stream to end (never begun, or the response was reset or released) it returns -1 and
 * writes nothing; so does a NULL @p res.
 *
 * @return 0 on success (including "already ended"), -1 on error (including a NULL response, no
 *         HTTP/1.1 write target and no stream).
 */
int kl_http_response_end_stream(KlHttpResponse *res);

/* ── Bounded streaming: non-fatal, atomic admission and a writable edge ──────────────────────────
 *
 * The same contract as KlStream's write facet (<keel/stream.h>: kl_stream_write,
 * kl_stream_on_writable), for a chunked response begun with kl_http_response_begin_stream(). Every
 * byte Keel holds for the response and has not yet handed to the kernel counts toward one bound,
 * the response's stream capacity (KlHttpServerConfig.stream_capacity; 1 MiB by default): its
 * outbound buffer and, on a completion loop, the connection's output queue (ciphertext with TLS).
 * The bound is guaranteed for a response written ONLY through these functions. The writer returned
 * by kl_http_response_begin_stream() keeps its own semantics: its bytes count toward the pending
 * total but it is not refused by it (it fails only at its outbound buffer's cap, which is the
 * stream capacity, and on a completion loop the output queue does not count against it). Mixing the
 * two on one response keeps framing and order intact (both append whole chunks to one ordered
 * pipeline), but forfeits the bound: pending can exceed the capacity, and the functions below then
 * return WOULD_BLOCK until it falls back under it.
 *
 * The capacity bounds pending bytes, not memory: a buffer grows by doubling, and a completion
 * queue keeps the previous buffer while a send from it is in flight. For capacity C, retained
 * memory is at most about C on readiness and about 5C + 64 KiB + min(256 KiB, C) on a completion
 * loop, plus fixed per-connection buffers (exact terms: docs/contracts/streaming.md, "Bounded
 * streaming").
 */

/** Result of a bounded stream write. */
typedef enum {
    KL_HTTP_STREAM_ACCEPTED = 0,  /**< the whole write was taken (copied); Keel delivers it */
    KL_HTTP_STREAM_WOULD_BLOCK,   /**< nothing taken: retry after the writable edge */
    KL_HTTP_STREAM_TOO_LARGE,     /**< its framed size exceeds the capacity: permanent, split it */
    KL_HTTP_STREAM_CLOSED,        /**< no open stream: not begun, ended, or the response is gone */
    KL_HTTP_STREAM_ERROR          /**< the stream failed (allocation or transport), sticky */
} KlHttpStreamStatus;

/**
 * @brief Write one chunk, all or nothing, without blocking or failing on a full stream.
 *
 * The vector is framed as ONE chunk (its total size, the bytes, CRLF) and admitted whole or not at
 * all: on any status other than ACCEPTED no byte of it, framing included, entered the response's
 * output. Accepted bytes are copied before return; refused ones stay the caller's.
 *
 * - ACCEPTED: taken. A zero-length write is ACCEPTED and emits nothing (a zero-size chunk would
 *   end the body). A HEAD response takes everything and emits nothing.
 * - WOULD_BLOCK: the framed chunk fits the capacity but not the room left now. It arms the writable
 *   edge (kl_http_response_stream_on_writable).
 * - TOO_LARGE: the framed chunk exceeds the capacity (or its size overflows): it can never fit.
 *   A total above SIZE_MAX / 2 is TOO_LARGE and leaves the stream as it is. The legacy
 *   scatter-gather writer (internal; SSE uses it) has no TOO_LARGE status: it fails the stream on
 *   a total that overflows size_t. An invalid argument (below) is ERROR even when the total also
 *   overflows: the arguments are checked first.
 * - CLOSED: the stream was not begun, was ended, or the response was reset or released. A
 *   released or reset response answers CLOSED to every stream call until a new stream is begun on
 *   it; on a server connection that is the slot's next request. An HTTP/1.x producer does not keep
 *   this pointer: outside a driving frame a suspended one takes it from kl_async_conn(token) for
 *   each access. An HTTP/2 producer holds its begun stream's response only until the stream's close
 *   notification (docs/contracts/streaming.md, "Lifetime").
 * - ERROR: the stream failed earlier or now; every later write and kl_http_response_end_stream()
 *   fail too, and the connection closes (HTTP/1.x) or the stream is reset (HTTP/2: the reset and
 *   the close notification, once with completed 0, come after the failing call returns, possibly in
 *   the same event). Invalid arguments (a NULL vector with a count, a negative count or more than
 *   32 entries, a NULL base with a length) are ERROR as well, on a HEAD response too: they are
 *   checked first. The writer from kl_http_response_begin_stream() refuses the same input the
 *   same way (-1).
 *
 * Loop thread only, like every response call.
 */
KlHttpStreamStatus kl_http_response_stream_try_writev(KlHttpResponse *res, const KlIoVec *iov,
                                                      int iovcnt);

/** @brief kl_http_response_stream_try_writev() of one buffer. */
KlHttpStreamStatus kl_http_response_stream_try_write(KlHttpResponse *res, const void *data,
                                                     size_t len);

/**
 * @brief Bytes accepted for this response and not yet handed to the kernel: its outbound buffer,
 *        plus, on a completion loop, the connection's output queue (posted sends included).
 */
size_t kl_http_response_stream_pending(const KlHttpResponse *res);

/** @brief The bound kl_http_response_stream_pending() is admitted against. */
size_t kl_http_response_stream_capacity(const KlHttpResponse *res);

/** Writable-edge callback: "retry the write you were refused". Carries no status; the retry's own
 *  KlHttpStreamStatus is the answer. */
typedef void (*KlHttpStreamWritableFn)(void *ctx);

/**
 * @brief Install (or, with @p fn NULL, remove) the writable edge: "retry the write you were refused".
 *
 * After kl_http_response_stream_try_writev() returns WOULD_BLOCK, @p fn fires at most once, when the
 * pending bytes fell below the capacity; the retry's own status is the answer (WOULD_BLOCK again if
 * it needs more room than has freed, which re-arms). Only a WOULD_BLOCK arms it and an ACCEPTED
 * write disarms it; draining alone never fires it.
 *
 * A refusal before @p fn was installed is remembered: once it is installed, it fires as above, from
 * a progress point, without the producer polling, even if the output had already gone by then. On a
 * readiness loop the next wait watches the connection for writability and the edge fires from that
 * report (at once if the socket has room, otherwise once the client reads). On a completion loop,
 * where no send may be left to complete, the loop fires it on its next iteration, before it waits,
 * with no transport event needed. Never from inside this call.
 *
 * It fires only while the connection is suspended (kl_async_suspend: a producer owns the stream),
 * from the point where output progressed (a writable socket's flush, a completed send), never from
 * inside a write. It never fires once the stream ended, failed or was reset, or once the op
 * completed or was cancelled: on_cancel is the terminal signal. The callback may write, end the
 * stream, complete or cancel the op; it must not free the response. Firing disarms it.
 *
 * @return 0, or -1 for a NULL response.
 */
int kl_http_response_stream_on_writable(KlHttpResponse *res, KlHttpStreamWritableFn fn, void *ctx);

/** Close notification: the stream's response is gone. @p completed is 1 when its body was ended and
 *  all of it went out and the stream never failed, 0 when it was cut short or failed. */
typedef void (*KlHttpStreamCloseFn)(void *ctx, int completed);

/**
 * @brief Install (or, with @p fn NULL, remove) the close notification of an HTTP/2 stream's response.
 *
 * An HTTP/2 handler returns while its streamed response stays open, and a producer outside the
 * handler (a timer, a watcher, a thread pool's done_fn) writes the body later, with the same calls
 * as on HTTP/1.1: kl_http_response_stream_try_writev() and its writable edge, the writer from
 * kl_http_response_begin_stream(), kl_http_sse_*, the compressed writers, and
 * kl_http_response_end_stream(). There is no KlAsyncOp: the connection carries other streams, so it
 * is not suspended. This notification is the producer's terminal signal instead. It fires exactly
 * once, when the stream is released: with @p completed 1 once the ended body went out (END_STREAM
 * sent), with 0 when the client reset the stream, the connection closed, or the server was freed
 * first. A failed stream is never reported completed: one that failed or was reset by the server
 * (a write that failed, kl_http_response_stream_fail(), an accepted abort, a request body refused
 * after the stream began, by a body reader or max_body_size, a HEAD stream marked failed included)
 * closes with @p completed 0, also when the end of its body had already been handed to the session
 * and the session reports the close as clean before the reset goes out. From then on the response
 * pointer is not this producer's to use: stop writing and drop it.
 * It fires from the loop, never from inside a response call, and no writable edge fires after it.
 * When kl_http_server_free ends the stream, it fires before the server's event context is freed:
 * the producer may still cancel its timers and watchers, and what it arms there is released
 * without being delivered (kl_http_server_free lists what it may do).
 *
 * Each stream on a connection is bounded and flow-controlled on its own: a stream whose client
 * stops opening its window fills only its own buffer (the response's stream capacity), its writes
 * answer WOULD_BLOCK, and the connection's other streams keep sending. Resetting that stream fires
 * only its own notification.
 *
 * Install it after kl_http_response_begin_stream() succeeded (for an HTTP/2 response a begin
 * submits the stream's HEADERS). Loop thread only.
 *
 * @return 0, or -1 for a NULL response or one that is not an HTTP/2 stream's begun stream (an
 *         HTTP/1.1 producer has its KlAsyncOp's on_cancel instead).
 */
int kl_http_response_stream_on_close(KlHttpResponse *res, KlHttpStreamCloseFn fn, void *ctx);

/**
 * @brief Abort an HTTP/2 stream's begun streamed response: reset the stream (RST_STREAM CANCEL).
 *
 * The producer's way to give up on a stream, typically one its client stopped reading (a stream
 * whose flow-control window stays closed never fires its writable edge again, and holds its buffer
 * until it closes). It needs no writable edge or other progress on the stream: what the stream
 * buffered is dropped at once, and the reset is sent from the next loop iteration. The connection
 * and its other streams are unaffected.
 *
 * After a successful abort the stream is terminated: writes answer KL_HTTP_STREAM_ERROR (the
 * writer from kl_http_response_begin_stream() returns -1), kl_http_response_end_stream() returns
 * -1, no writable edge fires, and a second abort returns -1. The close notification
 * (kl_http_response_stream_on_close()) still fires exactly once, from the loop, never from inside
 * this call, with completed 0. The response pointer stays the producer's until then.
 *
 * Once the end of the stream's body has been handed to the session (it sends END_STREAM, possibly
 * after this call; for a HEAD response, once its head was submitted) the response is complete and
 * the abort is refused: -1, nothing changed, and the close notification reports what happened
 * (completed 1 when the stream then closes cleanly and has not failed). From then on the abort can
 * no longer stop a request body that is still arriving. If the request was answered early
 * (pre-body middleware began the stream and short-circuited), its remaining body is ignored and
 * resets nothing. Otherwise a body reader that refuses the data (on_data returning -1) or the
 * server's max_body_size still resets the stream, which then closes with completed 0, whatever the
 * close's error code. A stream that was ended (kl_http_response_end_stream() succeeded) but whose
 * body is still buffered, behind a closed flow-control window for instance, can still be aborted:
 * its END_STREAM never goes out.
 *
 * Loop thread only.
 *
 * @return 0, or -1 for a NULL response, one that is not an HTTP/2 stream's begun stream (an
 *         HTTP/1.1 producer cancels through its KlAsyncOp instead), a stream that is no longer
 *         open (already aborted, failed, or closed), or one whose body's end was already handed
 *         to the session.
 */
int kl_http_response_stream_abort(KlHttpResponse *res);

/**
 * @brief Fail a begun streamed response: its body is truncated.
 *
 * For a producer that must abandon a stream whose head is out, for a reason Keel cannot see (its
 * own work failed after the head, a write of its own could not be completed). It puts the response
 * in the failed state Keel's response-layer failures leave (a codec failure on a compressed
 * stream, on a bounded write or a legacy kl_http_compress_stream_write / _end; a write refused as
 * invalid), and the handling of that state applies. On HTTP/2 that
 * state is told to the stream's sink, by this call as by those failures, and the sink resets the
 * stream:
 * - every later write answers KL_HTTP_STREAM_ERROR (the writer from kl_http_response_begin_stream()
 *   returns -1) and kl_http_response_end_stream() returns -1, so the stream can never complete;
 * - an armed writable edge is disarmed and never fires (no callback runs from inside this call);
 * - on HTTP/1.1, when the response is handed back to Keel (the handler returns, or the producer
 *   completes the op that suspended the connection) the connection ends: no terminating chunk is
 *   written and it is never kept alive. Until then, accepted bytes may keep flowing to the client.
 *   The client receives some prefix of the accepted bytes - possibly none (the head itself may still
 *   be buffered), possibly cut inside a chunk - or a reset; never the terminating chunk. A readiness
 *   loop drops what is still buffered at the handover; a completion loop delivers what it queued.
 *   A stream that fails after the handover (from on_drain) ends the same way at the connection's
 *   next send. This is the handover of every failed stream, this call's or Keel's own;
 * - on HTTP/2 the sink resets the stream (RST_STREAM INTERNAL_ERROR) after the failing call
 *   returns, possibly in the same event, as it does for a write it could not buffer; its buffered
 *   bytes are not dropped first (that is kl_http_response_stream_abort(), which resets with
 *   CANCEL). The connection and its other streams are unaffected, and the close notification
 *   (kl_http_response_stream_on_close()) fires once, with completed 0, after the failing call
 *   returns, possibly in the same event.
 *
 * Unlike a transport or allocation failure inside Keel's outbound buffer, which ends the connection
 * itself and cancels a pending suspension (on_cancel), this call cancels nothing: a pending
 * suspension stays the producer's, and the producer completes it (or Keel cancels it later for its
 * own reasons, a hang-up for instance). It sends nothing, completes no op and does not change the
 * connection's state; the response stays the producer's. kl_http_response_stream_open() still
 * answers 1 (open is not writable). A compressed stream over it (http_compress.h) fails its next
 * write; its codec is released by the producer as usual. The response is committed, so a body
 * setter, a header or a status set on it afterwards is refused.
 *
 * It is not an error response: a response whose head has not gone out is not failed (it can still
 * be answered, with kl_http_response_error() for instance) and the call refuses it.
 *
 * Checks, in this order:
 * - NULL, or a body that is not a stream: -1;
 * - the stream already failed: 0, nothing changed (the call is idempotent). That includes a stream
 *   Keel failed itself (even one whose head write failed in Keel's buffer) and one terminated by
 *   kl_http_response_stream_abort(). The sink is not told then, so on HTTP/2 a 0 for a stream that
 *   was already failed promises no reset beyond what that earlier failure caused;
 * - the stream is over: -1. kl_http_response_end_stream() succeeded (its terminating chunk is
 *   committed), or, on HTTP/2, the stream was closed (reset by the peer, or the connection went);
 * - a HEAD response: -1 (it has no body to fail; its response is complete once the head is out);
 * - its head has not gone out: -1.
 * A refusal changes nothing. The checks are the stream writes' own: a stream the writes answer ERROR
 * is failed already (0), one they answer CLOSED (not begun, its head not out, ended, closed, reset or
 * released) is refused; a HEAD stream, which the writes take as a no-op, has no body to fail.
 *
 * Authority: exactly that of the stream writes it terminates (the writer from
 * kl_http_response_begin_stream(), kl_http_response_stream_try_write() / _try_writev(),
 * kl_http_response_end_stream()), with no mechanism of its own. Like them it checks only the
 * response's state, never where it is called from: it may be called on a response wherever, and
 * only wherever, those writes may be called on it, as their contract documents (async.h, "Three
 * authorities"; docs/contracts/streaming.md, "Producing later: suspend", "Lifetime", and for HTTP/2
 * "Producing later: no suspend" and "Termination: the close notification"). Keeping to that is the
 * caller's obligation, as it is for the writes. It makes no other request call callable and extends
 * no lifetime: where the writes may no longer use a response pointer, neither may this call.
 * Loop thread only.
 *
 * @return 0 when the stream is failed (by this call or before), -1 when refused.
 */
int kl_http_response_stream_fail(KlHttpResponse *res);

/**
 * @brief Whether the response is committed: its configuration can no longer change.
 *
 * One response lifetime passes through three conceptual states, with the same meaning on a readiness
 * loop, a completion loop and an HTTP/2 stream (only the timing of the transmission differs). They
 * describe the existing fields (the head markers, stream_ended, stream_error, the released state);
 * there is no separate state variable:
 * - MUTABLE: the status, the headers and the body configuration (its framing: buffered, file or a
 *   stream; its body) may change, under the rules below.
 * - COMMITTED: the head was handed to an output: a buffered or file head assembled for a send (by
 *   kl_http_response_send() or the server's send, on any loop; before any byte of it is written),
 *   its stream begun successfully (kl_http_response_begin_stream(), kl_http_sse_begin(),
 *   kl_http_compress_stream_begin(); on HTTP/2 the stream's HEADERS submitted), or, on HTTP/2, the
 *   stream's buffered answer submitted. A HEAD response is committed at the same points. The
 *   configuration is immutable from here on; transport progress and the stream operations a begun
 *   stream permits continue. A begin that fails after any of its head may have left (an HTTP/1.x
 *   head written or queued in part, before the transport or the outbound buffer refused the rest)
 *   is committed (and failed) too; one that fails with nothing of its head out is not, and changed
 *   nothing a fallback can see (kl_http_response_begin_stream()).
 * - TERMINAL: production is over: the body ended (kl_http_response_end_stream() succeeded, or a
 *   buffered or file response was sent in full) or failed (a stream failure, a transport failure,
 *   kl_http_response_stream_fail(), kl_http_response_stream_abort()). A terminal response that was
 *   committed stays committed. Its resources are then retired by the object's lifecycle
 *   (kl_http_response_reset(), kl_http_response_free()), as before. stream_ended is not a terminal
 *   marker by itself: it also seals a response that never produced (kl_http_response_free() sets
 *   it, an HTTP/2 stream whose request timed out is sealed with it, and so is every stream of an
 *   HTTP/2 connection being released, begun or not, before its close notifications run), so no
 *   stream can begin on it. A stream abort accepted before the body's end was handed to the HTTP/2
 *   session is a failure; once the end was handed over the abort is refused and the response stays
 *   complete (kl_http_response_stream_abort()).
 *
 * Guarantees:
 * - It answers 1 once the response's configuration (status, headers, framing, body configuration) is
 *   immutable: kl_http_response_status(), kl_http_response_header(), every body setter
 *   (kl_http_response_body_borrow(), kl_http_response_body_copy(), kl_http_response_file(),
 *   kl_http_response_json(), kl_http_response_error(), kl_http_response_body_compress()),
 *   kl_http_response_enable_drain() and every begin refuse the response from then on.
 * - Monotonic within one response lifetime: once it answers 1 it never answers 0 again in that
 *   lifetime, whatever happens to the transmission (a send that fails, a peer that resets, a stream
 *   that fails or is aborted). A lifetime ends when the response is retired: kl_http_response_reset()
 *   (a kept-alive connection's next request), or kl_http_response_free() followed by
 *   kl_http_response_init() (a server slot's next connection). Each starts a fresh lifetime, MUTABLE
 *   again, and this answers 0.
 * - It does not mean delivered: the bytes may still be queued, or never arrive.
 * - 0 does not mean every setter is accepted: the other lifecycle rules still apply. A response
 *   kl_http_response_free() released (0 here) refuses every setter; a body set refuses a begin, and a
 *   begun stream refuses a body (one body per response).
 *
 * A refused call changes nothing: no state of the response changes, no ownership is transferred (a
 * descriptor offered to kl_http_response_file() stays the caller's; nothing borrowed is kept), no
 * resource is released (a file body's descriptor stays the response's, an owned body stays
 * allocated), and output already accepted is not disturbed (nothing is written, dropped or
 * reordered). kl_http_response_reset() and kl_http_response_free() are object lifecycle, not
 * configuration: this contract does not refuse them, and their ownership preconditions still apply
 * (a server connection's response is reset and freed by the server, never by the application while
 * its request is being handled).
 *
 * Loop thread only, like every response call.
 *
 * @return 1 when committed, 0 otherwise (and for NULL).
 */
int kl_http_response_committed(const KlHttpResponse *res);

/**
 * @brief Flush headers + body to the connection fd.
 *
 * Only for a response bound to an HTTP/1.1 write target (its own connection fd or TLS session).
 * A response with none is refused rather than written to a handle that is not its own: an HTTP/2
 * stream's response, for instance, is sent by the HTTP/2 session, never flushed here.
 *
 * A response must have exactly one output driver. An application must not initiate direct
 * transmission while the completion-driven server machinery owns transmission of that response.
 * On a completion loop (io_uring, IOCP, pollcomp, and the completion integrations) the server owns
 * the transmission of every response it hands a handler: it sends the response itself once the
 * handler returns or the async op completes. There this call is refused for a buffered, empty or
 * file response, and for a streamed one without an outbound buffer: it returns -1 and writes
 * nothing, leaving the response and its send progress exactly as they were, so the server's send
 * is the only one. (A streamed response with an outbound buffer, the default from
 * kl_http_response_begin_stream(), is not refused: flushing it only moves its buffered bytes onto
 * the connection's output queue, which the server sends.) A handler needs no call to send its
 * response on any loop: building it is enough. On a readiness loop the call stays a direct flush,
 * and the server resumes from what it wrote. The application and the server still drive one
 * output there, in turn: after a direct send that returned 0 (nothing left for the server to send)
 * the server sends nothing more of that response, and after one that returned 1 it sends only the
 * rest.
 *
 * A HEAD response carries no body, however often it is sent: its head is the whole response,
 * written once, whatever body (buffer, file or stream) the response was given.
 *
 * Committed. Once its head is handed to an output (its head assembled for a send by this call or by
 * the server, its stream begun, or on HTTP/2 its answer submitted) the
 * response is committed: see kl_http_response_committed() for the states, the guarantees and the
 * calls a committed response refuses. A committed response still takes the calls that carry it to
 * its end: the stream writes, kl_http_response_end_stream, the stream control calls (on_writable,
 * on_close, abort, fail), and on a readiness loop a further kl_http_response_send, which resumes
 * it. Keel itself never alters a committed response: when it must end the connection it clears only
 * the request's keep-alive and closes after the response. A response is valid for its producer only
 * while its request is being handled (see docs/contracts/streaming.md, "Lifetime").
 *
 * @return 0 when done, positive if more to send, -1 on error (including no write target, and a
 *         response whose transmission the completion machinery owns).
 */
int kl_http_response_send(KlHttpResponse *res);

#ifdef __cplusplus
}
#endif

#endif
