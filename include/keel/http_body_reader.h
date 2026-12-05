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
 * A body the server refuses as it reads it (a chunked framing or parse error, an on_data that
 * returns -1, a 100 Continue or a copy of the request head that failed) gets its one on_error, and
 * body processing ends there: from then on, for that request, kl_http_request_await_body does nothing,
 * so no second on_error (nor an on_data or on_complete) can follow. The request itself has not ended:
 * a response an on_data selected before it returned -1, one the on_error chain selects with
 * kl_http_request_send_response where a handler is driving the request (a parked streaming handler),
 * or one sent after a suspension made from on_error (kl_async_suspend, then kl_async_complete)
 * stands. A resume that asks for the body (refused) and builds no answer gets the refusal's own
 * status (413, or 500 where the head could not be copied) instead of an empty 200. Where the 100 Continue could not be written, the connection itself is lost.
 *
 * Once an on_data has suspended the connection (kl_async_suspend), selected an answer
 * (kl_http_request_send_response) or paused the read (kl_http_request_pause_body), the reader gets
 * no further on_data and no on_complete until the suspension's on_resume awaits the body or the
 * read is resumed (since 3.6.2), also when the rest of the body, or its end, was read with that
 * chunk: it is kept and delivered then, once, in order, and an error in it (malformed framing, a
 * refusal by a later on_data) reaches on_error only then. An on_data that itself returns -1 refuses
 * the body at once: its on_error follows in that call, and a suspension it started stands
 * (async.h). An answer selected in on_data ends body processing: its reader gets no on_complete,
 * only destroy, and the answer says Connection: close. The end of the body is held this way by
 * Keel's chunked decoding and by the built-in request parser (kl_http1_request_parser_llhttp); a
 * custom KlHttp1RequestParser that calls on_complete itself calls it when it chooses.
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
