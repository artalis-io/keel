/*
 * http1_chunked_internal.h: INTERNAL. The chunked decoder with the position where its message ended.
 */
#ifndef KEEL_SRC_HTTP1_CHUNKED_INTERNAL_H
#define KEEL_SRC_HTTP1_CHUNKED_INTERNAL_H

#include <keel/http1_chunked.h>
#include <stddef.h>

/* A stop decision the caller owns: asked after each on_data the decoder delivers while bytes of
 * `data` remain; nonzero stops the decode there. The decoder learns nothing else from it. */
typedef int (*KlHttp1ChunkedStopFn)(void *ctx);

/* kl_http1_chunked_decode()'s result when `stop` asked it to stop: not an outcome of the body. */
#define KL_HTTP1_CHUNKED_STOPPED 2

/* kl_http1_chunked_decode(), also reporting in *used (when non-NULL) how many of the `len` bytes
 * it took: on a 1 (terminal chunk and trailers done) the bytes from data + *used on are past the end
 * of the request (the start of a pipelined one); on KL_HTTP1_CHUNKED_STOPPED they are the rest of the
 * body's input, not yet decoded (at least one byte; *used is at least one too): the decoder's state is
 * where it stopped, so feeding them next continues the body exactly there. Otherwise *used is `len`.
 * `stop` may be NULL (never stop); kl_http1_chunked_decode() passes NULL.
 *
 * `max_body` (0 = none) bounds the decoded body: chunk data that would take total_body past it fails
 * the decode (-1, the decoder in its error state, as when the reader refuses) before any of it is
 * delivered, so the reader never receives a byte beyond the limit. A body of exactly `max_body`
 * bytes passes. kl_http1_chunked_decode() passes 0. */
int kl_internal_http1_chunked_decode_used(KlHttp1ChunkedDecoder *dec, const char *data, size_t len,
                                 KlHttpBodyReader *reader, size_t *used,
                                 KlHttp1ChunkedStopFn stop, void *stop_ctx, size_t max_body);

#endif /* KEEL_SRC_HTTP1_CHUNKED_INTERNAL_H */
