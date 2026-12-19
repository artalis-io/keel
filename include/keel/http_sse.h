#ifndef KEEL_HTTP_SSE_H
#define KEEL_HTTP_SSE_H

#include <keel/http_response.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif


/**
 * @brief SSE (Server-Sent Events) stream handle.
 *
 * Wraps a chunked streaming response with SSE line framing.
 * All writes go through write_fn; zero allocation.
 */
typedef struct {
    KlHttpResponseWriteFn  write_fn;   /**< Chunked stream write callback */
    void      *write_ctx;  /**< Chunked stream write context */
    KlHttpResponse *res;       /**< Response (for end_stream) */
} KlHttpSse;

/**
 * @brief Begin an SSE stream.
 *
 * Derives Content-Type: text/event-stream and Cache-Control: no-cache, and starts a chunked
 * streaming response at status 200. An application Content-Type or Cache-Control set before
 * takes precedence: that field is not derived, and the begin proceeds (docs/contracts/streaming.md,
 * "Header ownership"). A begin that fails with nothing of its head out takes the derived headers
 * back. Refused (-1) before either header is
 * added, changing nothing, on a response that is committed (kl_http_response_committed()), already
 * has a stream (begun or ended) or a body set by any body setter (an empty one included), like
 * kl_http_response_begin_stream(): the response keeps its body, status and headers and is sent as
 * it was built, and @p sse is left untouched.
 *
 * @param res  Response to stream on.
 * @param sse  SSE handle to initialize (caller-owned).
 * @return 0 on success, -1 on failure.
 */
int kl_http_sse_begin(KlHttpResponse *res, KlHttpSse *sse);

/**
 * @brief Send an SSE event.
 *
 * Writes event:/id:/data: fields followed by a blank line.
 * NULL event or id omits that field. Multiline data is auto-split
 * on '\n'; each line gets its own "data: " prefix.
 *
 * Invalid input is a plain refusal: NULL data with a length, or an event or id holding a line
 * break, returns -1 before anything is written, and the stream is not failed (unlike the legacy
 * stream writer and kl_http_compress_stream_write(), which fail an open stream on NULL data with a
 * length): a later valid event still goes out and kl_http_sse_end() still ends the stream. NULL
 * data with no length is a valid event with one empty data line. A NULL @p sse, or a zeroed
 * handle no kl_http_sse_begin() has succeeded on, is refused the same way.
 *
 * @param sse      SSE handle from kl_http_sse_begin.
 * @param event    Event type (NULL to omit).
 * @param data     Event data (may contain '\n' for multiline).
 * @param data_len Length of data in bytes.
 * @param id       Event ID (NULL to omit).
 * @return 0 on success, -1 on write error.
 */
int kl_http_sse_event(KlHttpSse *sse, const char *event,
                 const char *data, size_t data_len, const char *id);

/**
 * @brief Send an SSE comment (keep-alive ping pattern).
 *
 * Writes ": text\n". Comments are ignored by SSE clients but
 * keep the connection alive through proxies.
 *
 * NULL text with a length is a plain refusal, as for kl_http_sse_event(): -1, nothing written, the
 * stream not failed. So are a NULL @p sse and a zeroed handle that was never begun.
 *
 * @param sse  SSE handle.
 * @param text Comment text.
 * @param len  Length of text in bytes.
 * @return 0 on success, -1 on write error.
 */
int kl_http_sse_comment(KlHttpSse *sse, const char *text, size_t len);

/**
 * @brief End the SSE stream.
 *
 * Sends the final zero-length chunk via kl_http_response_end_stream.
 *
 * @param sse  SSE handle.
 * @return 0 on success, -1 on error (also for a NULL @p sse and a zeroed handle that was never
 *         begun: it has no response).
 */
int kl_http_sse_end(KlHttpSse *sse);

#ifdef __cplusplus
}
#endif

#endif
