#ifndef KEEL_HTTP_COMPRESS_H
#define KEEL_HTTP_COMPRESS_H

#include <keel/compress.h>
#include <keel/http_response.h>
#include <keel/allocator.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif


/**
 * @file http_compress.h
 * @brief HTTP response-compression adapter over the generic codec (compress.h).
 *
 * The generic byte-in/byte-out codec vtable lives in <keel/compress.h>; this
 * header is the HTTP-specific adapter that drives it against a KlHttpResponse
 * (single-shot body compression + chunked compressed streaming, with
 * Content-Encoding/Vary handling). Implementation: src/protocols/http/http_compress.c.
 */

/**
 * @brief Compressed streaming handle.
 *
 * Wraps a chunked streaming response with compression.
 * Like KlHttpSse, this is a caller-owned struct initialized by
 * kl_http_compress_stream_begin.
 */
typedef struct {
    KlCompress  *comp;       /**< Compression session (owned) */
    KlHttpResponseWriteFn    write_fn;   /**< Underlying chunked stream write */
    void        *write_ctx;  /**< Underlying chunked stream context */
    KlHttpResponse  *res;        /**< Response (for end_stream) */
    KlAllocator *alloc;      /**< For destroying comp */
    int          error;      /**< Sticky error flag */
    /* Appended after 3.5.0: bounded streaming (kl_http_compress_stream_try_write). Keel-owned. */
    char        *stage;      /**< One flush's output before it is admitted as a chunk */
    size_t       stage_cap;  /**< Its size: the largest bound admitted so far */
} KlHttpCompressStream;

/**
 * @brief Compress a buffer body and set it on the response.
 *
 * Creates a compression session, compresses data, and derives Content-Encoding and Vary:
 * Accept-Encoding from the encoded body. If compression expands the data, falls back to the
 * uncompressed body, as kl_http_response_body_borrow() sets it (no Content-Encoding header).
 * Refused (-1, nothing changed) on a committed response (a begun stream included; see
 * kl_http_response_committed()), like the other body setters (kl_http_response_body_borrow()). Like
 * them it sets the response's body: a stream can no longer begin on the response afterwards.
 *
 * Header ownership (docs/contracts/streaming.md, "Header ownership"): it replaces the header lines
 * the previous body derived (a json Content-Type included), and its own go when a later setter
 * replaces this body. An application Vary that lists Accept-Encoding stands in for the derived
 * member (Vary: Origin from CORS is kept beside it). Content-Encoding is owned by one party at a
 * time: a response with an application Content-Encoding is refused (-1, nothing changed), as
 * compression does not reinterpret the application's encoding; while compression owns it,
 * kl_http_response_header() refuses an application Content-Encoding; replacing the compressed body
 * with a plain body removes the derived Content-Encoding and Vary member, and the application may
 * then set its own. Each refusal leaves the configuration and its ownership as they were.
 *
 * Failure: every fallible step (the session, the compression, room for the headers) comes before
 * the response changes, so on -1 the response keeps its status, headers, body and what it owns
 * (an owned body, a file body's descriptor).
 *
 * @param res  Response to set body on.
 * @param cfg  Compression config (factory + context).
 * @param data Body data to compress.
 * @param len  Body data length.
 * @return 0 on success, -1 on error.
 */
int kl_http_response_body_compress(KlHttpResponse *res, KlCompressConfig *cfg,
                               const char *data, size_t len);

/**
 * @brief Begin a compressed chunked streaming response.
 *
 * Derives Content-Encoding and Vary: Accept-Encoding (as kl_http_response_body_compress()), starts
 * the chunked stream, and initializes the compress stream handle. Refused (-1, nothing changed)
 * on a response with an application Content-Encoding. A begin that fails with nothing of its head
 * out takes the two headers back.
 *
 * @param res    Response.
 * @param cfg    Compression config.
 * Refused before the codec is created or a header added (-1) on a response that is committed
 * (kl_http_response_committed()), already has a stream (begun or ended) or a body set by any body
 * setter (an empty one included), like kl_http_response_begin_stream(): the response keeps its
 * body, status and headers and is sent as it was built, and @p cs is left untouched.
 *
 * @param status HTTP status code.
 * @param cs     Compress stream handle to initialize (caller-owned).
 * @return 0 on success, -1 on error.
 */
int kl_http_compress_stream_begin(KlHttpResponse *res, KlCompressConfig *cfg,
                              int status, KlHttpCompressStream *cs);

/**
 * @brief Write data to a compressed stream.
 *
 * Feeds data through the compressor and emits compressed chunks
 * to the underlying chunked stream.
 *
 * Refused (-1, the codec not fed, the response left as it is) once the response's stream has ended
 * or was reset or released, whatever the arguments. On a stream still open, NULL data with a
 * length is invalid, as for kl_http_compress_stream_try_write(): -1, the codec not fed, and a
 * failure (below) of the compressed stream and the response's stream. NULL data with no length is
 * a valid empty write.
 *
 * On a HEAD response (no body leaves it) a valid write returns 0 without feeding the codec, as
 * kl_http_compress_stream_try_write() does there (-1 when the response's stream already failed);
 * so a codec cannot fail a HEAD stream. The checks above still come first: NULL data with a
 * length fails a HEAD stream too, as the bounded write does.
 *
 * A failure (-1, sticky): NULL data with a length, the codec's feed failed, or the response's
 * stream refused its output. The codec may have advanced, or the body is not the one the producer
 * meant to send, so the stream can never finish: the response's stream fails with it
 * (kl_http_response_stream_error), as for a bounded write. The call writes nothing more and runs
 * nothing. HTTP/1.x: no terminating chunk is ever written; the connection ends at the handover (the
 * handler returns, or the op holding the connection completes), or once its buffered output is
 * handled if the handover already happened (a write from on_drain), and is never kept alive. The
 * client reads a truncated
 * chunked body and the connection's end. HTTP/2: the stream is reset once (RST_STREAM
 * INTERNAL_ERROR) and its close notification (kl_http_response_stream_on_close) fires once with
 * completed 0, both after the failing call returns, possibly in the same event.
 *
 * After a failure the producer must not write or end again (every write and end, through this
 * stream or the response, is refused); it releases the codec (kl_http_compress_stream_release, or
 * kl_http_compress_stream_end, which then writes nothing, but only while the response is still the
 * producer's: never after the HTTP/2 close notification or once the HTTP/1.x connection released it,
 * where kl_http_compress_stream_release is the call). kl_http_response_stream_fail is not
 * needed (it answers 0 and changes nothing), and kl_http_response_stream_abort is refused (-1,
 * nothing changed). On HTTP/1.x it hands the response back as usual (returns, or completes its op:
 * the failure cancels nothing); on HTTP/2 it drops the response at the close notification. See
 * docs/contracts/streaming.md, "The producer after a failure".
 *
 * @param cs   Compress stream handle.
 * @param data Data to compress and write.
 * @param len  Data length.
 * @return 0 on success, -1 on error.
 */
int kl_http_compress_stream_write(KlHttpCompressStream *cs, const char *data,
                              size_t len);

/**
 * @brief End a compressed stream.
 *
 * Flushes remaining compressed data (trailer), destroys the compression
 * session, and ends the underlying chunked stream.
 *
 * It releases the session in every state, but it also writes the finish and the
 * terminal chunk through the legacy writer, outside the capacity. To abandon a
 * bounded stream use kl_http_compress_stream_release(), which writes nothing.
 *
 * When the response's stream has already ended (kl_http_response_end_stream was called directly),
 * or was reset or released, it writes nothing: the codec's finish would follow the terminating
 * chunk, where the client reads it as the start of the next response. The session is released and
 * it returns -1 (the body the client got ends in a truncated member). The response is left as it is.
 *
 * A failure (-1): the codec's finish failed, or the compressed stream had failed before (every such
 * failure has already failed an open response; this is a safeguard). On a response whose stream is
 * still open the response's stream then fails with it, exactly as for a failed
 * kl_http_compress_stream_write (no terminating chunk on HTTP/1.x; one reset and one close
 * notification on HTTP/2, after the call returns), and the session is released. The producer then
 * neither writes nor ends the response again, and needs no further call.
 *
 * On a HEAD response there is no codec finish (no body leaves it; the session is not fed), as
 * kl_http_compress_stream_try_end() does there: the session is released and the response ended.
 *
 * It reads (and may fail) the response, so call it only while the response is still the
 * producer's: before the HTTP/2 close notification (kl_http_response_stream_on_close) and before
 * the HTTP/1.x connection released it (on_cancel, a closed connection). Afterwards the response may
 * be another request's or stream's: use kl_http_compress_stream_release(), which touches only the
 * codec and its staging buffer.
 *
 * @param cs  Compress stream handle.
 * @return 0 on success, -1 on error (including a response stream already ended).
 */
int kl_http_compress_stream_end(KlHttpCompressStream *cs);

/* ── Bounded compressed streaming ────────────────────────────────────────────────────────────────
 *
 * kl_http_response_stream_try_write() for a compressed stream: the same statuses, the same writable
 * edge (kl_http_response_stream_on_writable on cs->res), the same capacity. Each accepted write is
 * compressed and flushed whole (KL_COMPRESS_FLUSH_SYNC), so its bytes reach the client without
 * waiting for later input and the codec holds nothing back between writes; the output goes out as
 * one chunk. Admission is decided before the codec is touched, against the codec's worst case for
 * this input (KlCompress.flush_bound) framed as one chunk: a refused write leaves the codec and the
 * output exactly as they were. Only a codec that supplies flush_bound can be used
 * (kl_http_compress_stream_bounded, to check before the first bounded call); on any other,
 * try_write and try_end answer ERROR, never feed it, and fail the response's stream as any bounded
 * ERROR does (below): one terminal-error contract for every ERROR.
 *
 * Flushing every write costs some ratio on very small writes (each flush ends a deflate block);
 * a producer of many tiny fragments that can wait may batch them into fewer writes. Memory: one
 * staging buffer per stream, at most the largest admitted bound (never more than the capacity),
 * freed when the stream ends. Do not mix with kl_http_compress_stream_write on one stream if the
 * bound matters: an unflushed write leaves output owed, which the next bound has to cover.
 */

/**
 * @brief Release the stream's codec and staging buffer, writing nothing.
 *
 * For a stream that will not be finished: from the op's on_cancel, or after try_end answered
 * TOO_LARGE. (try_end releases it itself on ACCEPTED, ERROR and CLOSED, and try_write on CLOSED;
 * releasing again is safe.) The response is left as it is. Do not end it afterwards (the client would get a
 * cleanly terminated body holding a truncated gzip member): close the connection instead, which
 * on_cancel already does and kl_async_cancel does otherwise. Safe on a released stream.
 */
void kl_http_compress_stream_release(KlHttpCompressStream *cs);

/** @brief 1 when the stream's codec supplies flush_bound (bounded writes are possible), else 0. */
int kl_http_compress_stream_bounded(const KlHttpCompressStream *cs);

/**
 * @brief Compress and write @p data as one flushed chunk, all or nothing, without blocking.
 *
 * - ACCEPTED: compressed, flushed and queued. A zero-length write is ACCEPTED and feeds nothing.
 * - WOULD_BLOCK: the worst case fits the capacity but not the room left; nothing was fed. Arms the
 *   writable edge.
 * - TOO_LARGE: the worst case exceeds the capacity (or does not fit a size_t): split the input.
 * - CLOSED: the stream has ended or the response is gone. Final: the codec and staging buffer are
 *   released before it returns (later calls answer CLOSED; kl_http_compress_stream_release is safe).
 * - ERROR: sticky and terminal. The codec lacks flush_bound or data is NULL with a length (refused,
 *   nothing fed), or, once admitted, the staging buffer could not be allocated, the codec failed or
 *   emitted more than its bound. In every case the response's stream, if still open, fails as well
 *   and the connection closes (HTTP/1.x) or the stream is reset (HTTP/2, RST_STREAM INTERNAL_ERROR,
 *   whether or not the session is waiting for more body), after the call returns; an ended, reset
 *   or released response is left as it is. Also when the response's stream had already failed.
 *   Release with
 *   kl_http_compress_stream_release(); the producer's obligations are kl_http_compress_stream_write's.
 *
 * On a HEAD response the write is ACCEPTED without running the codec (no body is sent), as the
 * legacy kl_http_compress_stream_write() returns 0 there; a codec without flush_bound still answers
 * ERROR (the capability check comes first, the one difference from the legacy writer), and the
 * HEAD stream fails as above.
 * KlCompress.flush_bound answering SIZE_MAX (its overflow value) is TOO_LARGE.
 */
KlHttpStreamStatus kl_http_compress_stream_try_write(KlHttpCompressStream *cs, const char *data,
                                                      size_t len);

/**
 * @brief Finish a bounded compressed stream: its final output, then the terminal chunk.
 *
 * The codec's finish output is admitted like a write (its flush_bound with final set), so a full
 * stream answers WOULD_BLOCK and ends once room frees: finishing never deadlocks on a stream that
 * is still moving, and the terminal chunk itself is never refused. On ACCEPTED, ERROR or CLOSED the
 * session and staging buffer are released (do not call kl_http_compress_stream_end() afterwards);
 * on WOULD_BLOCK or TOO_LARGE nothing changed. WOULD_BLOCK arms the writable edge, and retries
 * leave the codec untouched until one fits; the finish's worst case is fixed once nothing more is
 * written, so it fits as soon as pending output drains far enough. TOO_LARGE means it can never fit:
 * the stream's capacity is smaller than the codec's finish (a few dozen bytes for gzip). That is
 * permanent; release the stream with kl_http_compress_stream_release().
 *
 * ERROR follows kl_http_compress_stream_try_write's terminal-error contract, a codec without
 * flush_bound included (never fed; the session is still released): the response's stream, if
 * still open, fails with it, so it is never terminated.
 */
KlHttpStreamStatus kl_http_compress_stream_try_end(KlHttpCompressStream *cs);

#ifdef __cplusplus
}
#endif

#endif /* KEEL_HTTP_COMPRESS_H */
