/*
 * http_response_internal.h: INTERNAL. Response serialization for the completion driver.
 *
 * kl_http_response_send() serializes a buffered response (status line + headers +
 * Content-Length + Connection + CRLF + body) into an iovec and writes it with the
 * synchronous seam writev. The IOCP completion driver cannot use that synchronous
 * path; it must post the same bytes via overlapped WSASend. This exposes the
 * iovec assembly (the single source of truth for the byte layout) so the driver
 * builds the identical response and posts it itself. See docs/archive/phases/phase8_iocp_design.md.
 */
#ifndef KEEL_SRC_HTTP_RESPONSE_INTERNAL_H
#define KEEL_SRC_HTTP_RESPONSE_INTERNAL_H

#include <keel/http_response.h>
#include <keel/socket.h>   /* KlIoVec */
#include <stddef.h>
#include <stdint.h>

/* Assemble the full wire bytes of a buffered response (KL_HTTP_BODY_BUFFER/KL_HTTP_BODY_NONE)
 * into iov[0..return). `cl_buf` is caller-owned scratch (>= 48 bytes) that holds the
 * formatted Content-Length line; the returned iov may point into it, so it must
 * outlive the caller's use of iov. Sets *total_out to the byte total. Returns the
 * iovec count (<= cap), or -1 if the mode is not buffer/none or cap is too small
 * (needs 7). The single source of truth shared with kl_http_response_send().
 * A successful assembly commits the head (head_committed): it is called only to send the
 * response, or to measure one already committed. */
int kl_internal_http_response_build_iovec(KlHttpResponse *res, KlIoVec *iov, int cap,
                            char *cl_buf, size_t cl_buf_cap, size_t *total_out);

/* The flush behind kl_http_response_send(), without its output-ownership check: for the server's own
 * output drivers only. A completion loop's driver flushes a streamed response through it; the public
 * function refuses an application's direct send while that driver owns the response's transmission
 * (kl_internal_http_comp_owns_output). Same return contract as kl_http_response_send(). */
int kl_internal_http_response_send_driven(KlHttpResponse *res);

/* 1 when the completion machinery owns the transmission of this response: it is the one embedded in
 * a pooled server connection (stream_inflight) and that connection is driven by a completion loop
 * (comp_driven). A response has exactly one output driver, so the application must not then
 * initiate direct transmission. Always 0 on readiness, for any other response, and in a build
 * without the completion axis. */
int kl_internal_http_comp_owns_output(const KlHttpResponse *res);

/* 1 while the response has a stream that takes body bytes: begun (its head written), not ended, and
 * not reset or released since. Every stream write, legacy or bounded, compressed or not, is refused
 * when it is 0, so nothing follows the terminating chunk. */
int kl_internal_http_response_stream_open(const KlHttpResponse *res);

/* The largest file body (kl_http_response_file) a response sends: SIZE_MAX, since the send paths
 * count in size_t. A larger one is refused at its head (the build and the send return -1, nothing
 * written). Tests lower it to exercise the 32-bit bound on a 64-bit host; nothing else writes it. */
extern uint64_t kl_internal_http_response_file_max;

/* Close the response's file body descriptor, if it holds one, and forget it: a body setter that
 * replaces a file body with another body calls it once its new body is in place. */
void kl_internal_http_response_drop_file(KlHttpResponse *res);

/* ── Header ownership (http_response.h, "Header ownership") ─────────────────────────────────────
 *
 * Derived header lines: the representation metadata a body setter derives from the body it sets.
 * KlHttpResponse.hdr_derived records which lines of hdr_buf are derived, one bit per field:
 *   I1 (CT, CE, CC) a set bit means exactly one line of that name exists, and it is the derived one;
 *   I2 (VARY) a set bit means exactly one Vary line lists the token Accept-Encoding; it is the
 *      derived one and reads "Vary: Accept-Encoding". Vary lines without the token are never derived;
 *   I3 a set bit means the response has a body or a stream (body_mode is not NONE).
 * Every other line is the application's, or a begin's Transfer-Encoding (framing). */
enum {
    KL_HDR_DRV_CT   = 1,   /* Content-Type */
    KL_HDR_DRV_CE   = 2,   /* Content-Encoding */
    KL_HDR_DRV_VARY = 4,   /* the Accept-Encoding member of Vary */
    KL_HDR_DRV_CC   = 8    /* Cache-Control */
};
#define KL_HDR_DRV_ALL (KL_HDR_DRV_CT | KL_HDR_DRV_CE | KL_HDR_DRV_VARY | KL_HDR_DRV_CC)

/* ── Header line capacity (KL_HTTP_RESPONSE_MAX_HEADERS) ─────────────────────────────────────────
 *
 * kl_http_response_header() bounds the application's lines at KL_HTTP_RESPONSE_MAX_HEADERS. Every
 * other line hdr_buf can hold is enumerated here, so the whole block is bounded by KL_HDR_MAX_LINES
 * and an HTTP/2 answer (whose field arrays are sized by it) never has to drop one:
 *   - derived lines: one per KL_HDR_DRV_* bit (I1/I2 above), written only by
 *     kl_internal_http_response_derive() from its table of derived fields (drv_name, http_response.c). Every
 *     derived setter goes through it: json/error (Content-Type), body_compress and
 *     compress_stream_begin (Content-Encoding, Vary: Accept-Encoding), sse_begin (Content-Type,
 *     Cache-Control). A later derive replaces the earlier set, so at most KL_HDR_DERIVED_LINES are
 *     present at once;
 *   - framing lines: written only by kl_internal_http_response_header_framework(), which accepts only the
 *     names of its table (fw_name, http_response.c), at most one line each: the HTTP/1.1 begin's
 *     Transfer-Encoding: chunked. An HTTP/2 begin goes through the stream sink and adds none;
 *   - nothing else writes hdr_buf. Lines generated outside it are not counted because they are not
 *     in it: the HTTP/1.1 status line, Content-Length and Connection (assembled beside the block),
 *     HTTP/2's :status (added by the session). A HEAD answer adds no line. The h2c upgrade re-adds
 *     stream 1's lines through kl_http_response_header() (application lines, bounded the same way;
 *     the HTTP/1.1 phase's derived lines are not carried). HTTP/2 drops connection-specific lines
 *     (h2c_hop_by_hop) from the block, which only lowers the count it sends.
 * http_response.c checks both tables against these counts at compile time: a derived field or a
 * framing field added to a table without raising its count here fails the build. */
#define KL_HDR_DERIVED_LINES   4
#define KL_HDR_FRAMEWORK_LINES 1
#define KL_HDR_RESERVED_LINES  (KL_HDR_DERIVED_LINES + KL_HDR_FRAMEWORK_LINES)
#define KL_HDR_MAX_LINES       (KL_HTTP_RESPONSE_MAX_HEADERS + KL_HDR_RESERVED_LINES)

/* The response's application lines: every line of hdr_buf that is neither derived nor framing (the
 * count kl_http_response_header() bounds at KL_HTTP_RESPONSE_MAX_HEADERS). 0 for NULL or a released
 * response. */
int kl_internal_http_response_app_fields(const KlHttpResponse *res);

/* Every line of hdr_buf, whoever wrote it (at most KL_HDR_MAX_LINES). 0 for NULL or a released
 * response. */
int kl_internal_http_response_hdr_lines(const KlHttpResponse *res);

/* The derived metadata of a body: a NULL (0) member derives nothing for that field. */
typedef struct {
    const char *content_type;
    const char *content_encoding;
    int         vary_accept_encoding;
    const char *cache_control;
} KlHttpDerived;

/* Replace the response's derived header lines with those of `d` (NULL: none), all or nothing. A field
 * the application already holds a value for is not derived: the setter defers to it. The fallible
 * steps (a value with CR or LF, room in the header buffer) come before any change: on -1 nothing
 * changed. With nothing to add it cannot fail on a live response. A NULL or released response is
 * refused (-1, nothing read); it does not check the commit: callers refuse a committed response first. */
int kl_internal_http_response_derive(KlHttpResponse *res, const KlHttpDerived *d);

/* 1 when the application holds a value for the field of `bit` (KL_HDR_DRV_*): a line of that name
 * (for VARY, a Vary line listing Accept-Encoding) that is not the derived one. 0 for NULL. */
int kl_internal_http_response_app_holds(const KlHttpResponse *res, int bit);

/* 1 when the line hdr_buf[off, off + len) (one whole "Name: value\r\n" line) is a derived one; 0 for
 * NULL or a range outside the header block. */
int kl_internal_http_response_line_derived(const KlHttpResponse *res, size_t off, size_t len);

/* Append "name: value\r\n" with no ownership or limit check: the framework's own lines (a begin's
 * Transfer-Encoding). Only a framing field (fw_name, http_response.c; KL_HDR_FRAMEWORK_LINES above),
 * at most one line of each. 0, or -1 (a NULL or released response, a NULL name or value, CR/LF in
 * either, a name that is not a framing field, a line of that field already present, an allocation
 * failure) with nothing changed. */
int kl_internal_http_response_header_framework(KlHttpResponse *res, const char *name, const char *value);

/* 1 when the response is NULL or has no header buffer: kl_http_response_free() released it and
 * neither kl_http_response_init() nor kl_http_response_reset() has allocated it again. Every setter
 * and body helper refuses such a response before it changes anything (the send paths refuse it
 * because it has no write target and a sealed stream). */
int kl_internal_http_response_released(const KlHttpResponse *res);

/* 1 while kl_http_response_begin_stream() would accept the response: no head sent, no stream begun
 * or ended, and no body set (any body setter, an empty body included). Wrappers that add headers
 * first (SSE, compression) check it before touching the response, so a refused begin changes
 * nothing. */
int kl_internal_http_response_stream_can_begin(const KlHttpResponse *res);

/* The built-in chunked stream writer and its scatter-gather form. The latter emits one HTTP chunk
 * whose payload is the concatenation of iov[0..iovcnt). Kept internal so protocol helpers can batch
 * logical output without changing KlHttpResponseWriteFn or the public response ABI.
 * Both refuse an invalid write on an open stream as kl_http_response_stream_try_writev does, with
 * the same checks in the same order (before the HEAD shortcut), and fail the stream
 * (kl_internal_http_response_stream_error): -1. Invalid: a negative count or more than
 * KL_HTTP_STREAM_IOV_MAX entries, a NULL vector with a count, an entry with a NULL base and a
 * length; for the scatter-gather form also a total that overflows size_t. An empty write (NULL data
 * with no length, no entries, NULL-based empty entries) is valid: 0, nothing emitted. */
#define KL_HTTP_STREAM_IOV_MAX 32
int kl_internal_http_response_stream_write(void *ctx, const char *data, size_t len);
int kl_internal_http_response_stream_writev(KlHttpResponse *res, const KlIoVec *iov, int iovcnt);

/* 1 when a streamed plaintext response's writes belong on an output queue rather than a send on the
 * loop thread: the response is bound to a completion loop (completion_http_server.c). Decided by how
 * the loop drives its connections, never by the socket provider's capability bits: a provider placed
 * on the context without negotiation does not change the drive model. Always 0 on readiness and in
 * a build without the completion axis. */
int kl_internal_http_comp_stream_driven(const KlHttpResponse *res);

/* A streamed plaintext response on a completion loop: hand the bytes to the connection's output
 * queue (completion_http_server.c) instead of sending them on the loop thread. Called by the
 * response's outbound-buffer writer only when kl_internal_http_comp_stream_driven says so. Bytes taken (all
 * of them), 0 to leave them buffered (backpressure), or -1 (also for a response that is not a
 * pooled completion-driven connection's own). */
kl_ssize_t kl_internal_http_comp_stream_write(KlHttpResponse *res, const char *data, size_t len);

/* A streamed TLS response: after the engine took a write, move its output onto a completion-driven
 * connection's output queue and start sending it, as conn_write does (a chunk written from a timer
 * while the connection is suspended would otherwise wait in the engine for the resume). 0 when
 * there is nothing to do (readiness, a response that is not a pooled connection's, the driver
 * already moving it), else 0 or -1 from the flush. */
int kl_internal_http_comp_stream_tls_flush(KlHttpResponse *res);

/* Before a streamed TLS write on a completion loop: 1 when the connection's output queue holds as
 * much as a producer may add (the write is then refused as would-block, and the response's drain
 * buffers it), else 0. Always 0 on readiness. */
int kl_internal_http_comp_stream_tls_full(KlHttpResponse *res);

/* The bytes of a streamed response a completion-driven connection's output queue holds and has not
 * seen completed (queued, posted, ciphertext with TLS). 0 on readiness and for a response that is
 * not a pooled completion-driven connection's own. Counted toward the response's stream capacity. */
size_t kl_internal_http_comp_stream_queued(const KlHttpResponse *res);

/* Would kl_http_response_stream_try_writev() take a chunk of `len` payload bytes now? The same
 * checks in the same order, returning the status that write would, with nothing written: ACCEPTED
 * means it fits (nothing taken, the edge left as it was), WOULD_BLOCK arms the writable edge as a
 * refused write does, ERROR is sticky as there. A write of at most `len` bytes made before anything
 * else changes the stream is then ACCEPTED (the framed size grows with the length). For writers
 * that must know a chunk fits before producing it (a compressor's flush). */
KlHttpStreamStatus kl_internal_http_response_stream_admit(KlHttpResponse *res, size_t len);

/* A progress point of a suspended streamed response (its output moved): fire the writable edge if
 * it is armed and the pending bytes are below the capacity. The caller re-validates the connection
 * afterwards: the callback may write, end the stream, complete or cancel the op. */
void kl_internal_http_response_stream_progress(KlHttpResponse *res);

/* Where a stream's body goes when it is not HTTP/1.1 chunked framing on the response's own write
 * target: an HTTP/2 stream's response, whose body the HTTP/2 session frames as DATA
 * (http2_server.c installs one before the handler runs). The response layer keeps its rules (one
 * begin, nothing after the end, all-or-nothing admission against the stream capacity, the writable
 * edge) and hands the sink unframed body bytes. No op calls back into the response or the producer:
 * output moves, the edge fires and the stream closes later, from the loop. */
typedef struct KlHttpStreamSink {
    /* The head (status + the response's headers) is committed. 0, or -1 (the begin is refused). */
    int    (*begin)(void *ctx);
    /* Take `len` body bytes, the concatenation of iov[0..iovcnt). Admission was checked by the
     * caller for a bounded write; the legacy writer passes bounded 0 and the sink then refuses only
     * past its hard cap (the capacity). 0, or -1 (the stream fails). */
    int    (*write)(void *ctx, const KlIoVec *iov, int iovcnt, size_t len, int bounded);
    /* The body is complete. 0, or -1. */
    int    (*end)(void *ctx);
    /* Bytes accepted and not yet taken by the transport. */
    size_t (*pending)(const void *ctx);
    /* The producer gives up: drop what is buffered and reset the stream; its close notification
     * follows from the loop. 0, or -1 when the stream is not open. May be NULL (no abort). */
    int    (*abort)(void *ctx);
    /* The response's stream failed (kl_internal_http_response_stream_error: a failure the response layer
     * recorded, or kl_http_response_stream_fail): fail the stream as the sink fails it itself after
     * a write it could not take. Called at most once per response. Nothing is called back from
     * inside it. May be NULL (the response's own state is all there is). */
    void   (*fail)(void *ctx);
} KlHttpStreamSink;

/* The close notification: fire it once and clear it (the HTTP/2 stream is being released). */
void kl_internal_http_response_stream_closed(KlHttpResponse *res, int completed);

/* Record that the response's stream failed (stream_error: sticky, every later write answers ERROR
 * and the end is refused). Every failure the response layer records goes through here, in this TU
 * and in the wrappers built on it (a bounded compressed stream's failure after admission), and so
 * does kl_http_response_stream_fail. The first failure of a stream that has a sink and can still be
 * failed (begun, head out, not ended, not HEAD) also calls the sink's fail op, so the transport ends
 * the stream whether or not it asks for more body; a later one does not. Nothing is called back from
 * inside it. Without a sink (HTTP/1.x) it sets the flag and nothing else. */
void kl_internal_http_response_stream_error(KlHttpResponse *res);

/* A write of the response on its TLS session failed (http_response.c): the session returned an
 * error, or a WANT_WRITE spin on it was given up on. When the response is a pooled server
 * connection's own (stream_inflight), marks that connection's session failed
 * (kl_internal_http_conn_tls_failed): it ends with no further TLS output, no close_notify. Any other
 * response (a standalone one, an HTTP/2 stream's): nothing. Only stores; no I/O, no callback. */
void kl_internal_http_conn_res_tls_failed(KlHttpResponse *res);

#endif /* KEEL_SRC_HTTP_RESPONSE_INTERNAL_H */
