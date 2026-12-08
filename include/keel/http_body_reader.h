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
 * Once an on_data has suspended the connection (kl_async_suspend), selected an answer
 * (kl_http_request_send_response) or paused the read (kl_http_request_pause_body), the reader gets
 * no further on_data and no on_complete until the suspension's on_resume awaits the body or the
 * read is resumed, also when the rest of the body, or its end, was read with that chunk: it is kept
 * and delivered then, once, in order, and an error in it (malformed framing, a refusal by a later
 * on_data) reaches on_error only then. An on_data that itself returns -1 refuses the body at once:
 * its on_error follows in that call, and a suspension it started stands (async.h). An answer selected in
 * on_data ends body processing (see below): its reader gets no on_complete. The end of the body is
 * held this way by Keel's chunked decoding and by the built-in request parser
 * (kl_http1_request_parser_llhttp); a custom KlHttp1RequestParser that calls on_complete itself
 * calls it when it chooses.
 * An HTTP/1.1 request body that the client cuts short, by ending its input (a FIN, or a TLS
 * close_notify) or resetting the connection before the framing ends, delivers exactly one on_error,
 * then exactly one destroy: no on_complete, and nothing but the destroy after the on_error. This
 * is the same on every event loop, readiness and completion, and over TLS (a close_notify, or a
 * record the engine cannot read). One exception: a streaming-async route whose handler is suspended
 * (kl_async_suspend) when the client hangs up has its suspension cancelled (on_cancel, under
 * KlHttpServerConfig.suspended_hangup); on_cancel is then the terminal notification, and the
 * reader gets only its destroy.
 *
 * on_error for a cut body is a notification, delivered after the connection is committed to its
 * end (closed for the client's end of input or a reset). Nothing called from it, or from a
 * streaming handler it resumes, changes that: kl_async_suspend is refused (returns -1; there is no
 * on_cancel, since nothing was suspended), kl_http_request_await_body and
 * kl_http_request_send_response are refused (return -1, nothing changed),
 * kl_http_request_resume_body reads nothing, and the
 * request's response can no longer be sent or streamed (kl_http_response_send and
 * kl_http_response_begin_stream return -1). The request, the reader and its data stay valid until
 * on_error returns; destroy follows at release. A body cut by a deadline
 * (read_timeout_ms, body_timeout_ms) is answered 408 and its reader currently gets only destroy,
 * with no on_error, on every event loop. On HTTP/2, a stream reset or the request deadline ends a
 * body still arriving with on_error. A reader still reading when the server itself ends the
 * connection (kl_http_server_free, for one) is only destroyed.
 *
 * A body that has ended (on_complete ran, or the request has none) is never cut: a request parked
 * for its answer whose client then leaves is closed, and its reader gets only its destroy.
 *
 * HTTP/1.1, how body processing ends, and which callback that owes the reader (each reader gets at
 * most one of on_complete and on_error, never both, then exactly one destroy):
 * - The body completed: its framing ended, and on_complete was the terminal callback.
 * - Body processing was ended deliberately by an early response: the request was answered
 *   (kl_http_request_send_response, or a handler that answers without awaiting the body) before its
 *   body ended, and nothing awaits the rest. The reader gets no further callback but its destroy;
 *   the connection is not kept alive, and whatever more of the body the client sends is discarded
 *   within the post-response bounds, never fed to the reader.
 * - Body processing was still active (the connection was reading the body, including a body awaited
 *   again with kl_http_request_await_body after an early answer) when the transport ended it
 *   unexpectedly: the client's end of input, a reset, a failed read. Only this case owes the
 *   reader its terminal on_error (above).
 * A FIN or a reset that comes later gives the first two cases no new terminal notification.
 *
 * A body the server refuses as it reads it (a chunked framing or parser error, an on_data that
 * returns -1, a 100 Continue or a copy of the head that failed) also gets its one on_error. Body
 * processing has ended then; the request has not. kl_http_request_await_body is refused for the
 * rest of the request, so the body is never read again and no second on_error can follow. On a
 * streaming route whose handler is parked on its body, that on_error is a frame of the connection
 * and may still answer the request, in place of the default 413: write the structured response on
 * kl_http_conn_response() and select it with kl_http_request_send_response, or suspend
 * (kl_async_suspend) and answer from the op's on_resume. Select the answer that way, not with a raw
 * kl_http_response_send: a raw send from there races the server's own rejection, and what reaches
 * the client then depends on the event loop. A response on_data selected before it returned -1
 * still stands. In the head phase (a failed 100 Continue or head copy, before the handler ran) the
 * request is not handled yet, and the writers and kl_async_suspend are refused there by its state.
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
 * Suspension (kl_async_suspend): on a streaming route, on_data may suspend the connection, and so
 * may the on_error of a body refused as it is read (above), to prepare its answer asynchronously.
 * An op's on_resume that asks for such a body (kl_http_request_await_body, refused) and builds no
 * answer gets the refusal's own status (413, or 500 where the head could not be copied) instead of
 * an empty 200; one that does not ask for it is sent as it stands, a bare status 200 included.
 * On a plain route on_data and on_complete must not (see kl_async_suspend), nor may destroy. For a
 * body cut short (above), kl_async_suspend is refused from on_error: the connection is committed to
 * its end before on_error runs, so the call returns -1 and no on_cancel follows.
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
 * Pass NULL (0) for no reader limit.  Exceeding max_size returns -1 from
 * on_data, which aborts the parse and sends 413. The server's
 * KlHttpServerConfig.max_body_size bounds every route as well, so the
 * effective limit is the smaller of the two.
 */
typedef struct {
    KlHttpBodyReader base;  /**< Base body reader vtable */
    KlAllocator *alloc; /**< Allocator for buffer growth */
    char *data;         /**< Accumulated body data */
    size_t len;         /**< Current data length */
    size_t cap;         /**< Buffer capacity */
    size_t max_size;    /**< 0 = no reader limit (the server's max_body_size still applies) */
} KlHttpBufReader;

/**
 * @brief Factory: create a buffer body reader.
 *
 * Pass max_size as user_data via cast: (void *)(size_t)max_size.
 * Pass NULL (0) for no reader limit (the server's max_body_size still applies).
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
