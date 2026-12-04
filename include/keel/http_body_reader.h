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
 * Append-only vtable (see docs/contracts/compatibility.md): implementers
 * zero-initialize and recompile per major version. All four ops (on_data,
 * on_complete, on_error, destroy) are required; core calls each. New ops are
 * appended after destroy.
 *
 * HTTP/2 request deadline (body_timeout_ms from a stream's head to its
 * END_STREAM): the stream's outcome is committed first (its 408 submitted, or
 * the stream reset when no answer can be built), then on_error is called once,
 * as a notification, and destroy follows. The request, the reader and the
 * stream's response stay valid during it, but the response is sealed:
 * kl_http_response_begin_stream, the stream writes, kl_http_response_end_stream
 * and kl_http_response_send return -1, and nothing set on it reaches the
 * client. The outcome is that stream's only: the connection's other streams
 * go on.
 *
 * Suspension (kl_async_suspend): only a streaming route's on_data may suspend the connection.
 * on_error and destroy must not: on_error runs because the connection is ending, and it is closed
 * right after, so a suspension started there is cancelled at once (on_cancel). On a plain route
 * on_data and on_complete must not either (see kl_async_suspend).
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
