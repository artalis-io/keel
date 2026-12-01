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
 * HTTP/2: a request body still arriving when its stream or its connection ends early (the client's
 * RST_STREAM, the request deadline, or the loss of the connection: the client's FIN or reset, a
 * failed send, a session error or end, the connection's close) delivers exactly one on_error, then
 * exactly one destroy: no on_complete, and nothing but the destroy after the on_error. This is the
 * same on every event loop. On the loss of the connection the end is committed first: every stream
 * of the connection is marked terminal and its response sealed. In on_error, on this stream or any
 * other of the connection, kl_http_response_begin_stream, the stream writes, end_stream, send and
 * stream_on_close are refused (-1; KL_HTTP_STREAM_CLOSED from kl_http_response_stream_try_write(v)
 * and kl_http_response_stream_admit) and change nothing in the response; nothing reaches the
 * session or the client. Calls that only build a response (kl_http_response_status, _header,
 * _json) still change it, but it is destroyed unsent. The request, the reader and the response
 * stay valid until on_error returns; a streamed response already begun hears once that it was cut
 * short, after the on_error. A body that
 * completed (on_complete) never gets on_error. A reader still reading when the server itself is
 * freed (kl_http_server_free) is only destroyed.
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
