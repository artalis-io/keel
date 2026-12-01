#ifndef KEEL_HTTP_BODY_READER_H
#define KEEL_HTTP_BODY_READER_H

#include <keel/allocator.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif


/** @brief Forward declaration: full definition in http_request.h. */
typedef struct KlHttpRequest KlHttpRequest;

/**
 * @brief Pluggable body reader interface.
 *
 * The factory receives a fully-parsed KlHttpRequest with valid header pointers.
 * Inspect method, path, Content-Type, Content-Length, etc. in the factory;
 * header pointers into read_buf may be invalidated once the body spans
 * multiple socket reads.  Handlers should access body data exclusively
 * through the body reader, not through KlHttpRequest header fields.
 *
 * Callback order: on_data for each chunk as it arrives, then on_complete once the body's framing
 * ends (the declared Content-Length reached, or the terminal chunk), then destroy at release.
 * An HTTP/1.1 request body that the client cuts short, by ending its input (a FIN, or a TLS
 * close_notify) or resetting the connection before the framing ends, delivers exactly one on_error,
 * then exactly one destroy: no on_complete, and nothing but the destroy after the on_error. So
 * does a body cut by its deadline (body_timeout_ms, or read_timeout_ms with no progress), which is
 * answered 408 first. This is the same on every event loop, readiness and completion, and over TLS
 * (a close_notify, or a record the engine cannot read). One exception: a streaming-async route
 * whose handler is suspended (kl_async_suspend) when the client hangs up has its suspension
 * cancelled (on_cancel, under KlHttpServerConfig.suspended_hangup); on_cancel is then the terminal
 * notification, and the reader gets only its destroy.
 *
 * on_error for a cut body is a notification, delivered after the connection is committed to its
 * end (closed for the client's end of input or a reset; the 408 and the drain, or the close, for
 * the deadline). Nothing called from it, or from a
 * streaming handler it resumes, changes that: kl_async_suspend is refused (returns -1; there is no
 * on_cancel, since nothing was suspended), kl_http_request_await_body and
 * kl_http_request_send_response are refused (return -1, nothing changed),
 * kl_http_request_resume_body reads nothing, and the
 * request's response can no longer be sent or streamed (kl_http_response_send and
 * kl_http_response_begin_stream return -1; only an answer whose head was already out before the
 * deadline goes on being finished). The request, the reader and its data stay valid until
 * on_error returns; destroy follows at release. On HTTP/2, a stream reset or the request deadline ends a
 * body still arriving with on_error. A reader still reading when the server itself ends the
 * connection (kl_http_server_free, for one) is only destroyed.
 *
 * Append-only vtable (see docs/contracts/compatibility.md): implementers
 * zero-initialize and recompile per major version. All four ops (on_data,
 * on_complete, on_error, destroy) are required; core calls each. New ops are
 * appended after destroy.
 */
typedef struct KlHttpBodyReader KlHttpBodyReader;

struct KlHttpBodyReader {
    int  (*on_data)(KlHttpBodyReader *self, const char *data, size_t len); /**< Feed body chunk; return -1 to abort */
    void (*on_complete)(KlHttpBodyReader *self);  /**< End of body signal */
    void (*on_error)(KlHttpBodyReader *self);     /**< Connection error cleanup */
    void (*destroy)(KlHttpBodyReader *self);      /**< Free all reader resources */
};

/**
 * @brief Factory creates a body reader for a given request.
 *
 * user_data is the value passed to kl_http_server_route / kl_http_router_add.
 * Return NULL to reject the request (KEEL sends 415 and closes).
 *
 * The factory signature is frozen (see docs/contracts/compatibility.md): pass new
 * construction inputs through user_data or the request, never by changing this
 * signature.
 */
typedef KlHttpBodyReader *(*KlHttpBodyReaderFactory)(KlAllocator *alloc,
                                              const KlHttpRequest *req,
                                              void *user_data);

/**
 * @brief Built-in buffer reader: accumulates body into a growable buffer.
 *
 * Pass max_size as user_data via cast: (void *)(size_t)max_size.
 * Pass NULL (0) for unlimited.  Exceeding max_size returns -1 from
 * on_data, which aborts the parse and sends 413.
 */
typedef struct {
    KlHttpBodyReader base;  /**< Base body reader vtable */
    KlAllocator *alloc; /**< Allocator for buffer growth */
    char *data;         /**< Accumulated body data */
    size_t len;         /**< Current data length */
    size_t cap;         /**< Buffer capacity */
    size_t max_size;    /**< 0 = unlimited */
} KlHttpBufReader;

/**
 * @brief Factory: create a buffer body reader.
 *
 * Pass max_size as user_data via cast: (void *)(size_t)max_size.
 * Pass NULL (0) for unlimited.
 *
 * @param alloc     Allocator for buffer growth.
 * @param req       Parsed request (headers inspectable).
 * @param user_data Cast to size_t max_size limit.
 * @return Body reader, or NULL on allocation failure.
 */
KlHttpBodyReader *kl_http_body_reader_buffer(KlAllocator *alloc, const KlHttpRequest *req,
                                     void *user_data);

#ifdef __cplusplus
}
#endif

#endif
