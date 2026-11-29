/**
 * @file http2_server.h
 * @brief Server-side HTTP/2 API
 *
 * Server-side HTTP/2 types and functions. Shared protocol constants
 * (max streams, window size) live in http2.h.
 */

#ifndef KEEL_HTTP2_SERVER_H
#define KEEL_HTTP2_SERVER_H

#include <stddef.h>
#include <stdint.h>
#include <keel/handle.h>   /* kl_ssize_t */
#include <keel/http2.h>
#include <keel/http_request.h>
#include <keel/http_response.h>
#include <keel/http_body_reader.h>
#include <keel/http_router.h>
#ifdef __cplusplus
extern "C" {
#endif


/* ── Forward declarations ────────────────────────────────────────── */

typedef struct KlHttp2ServerSession KlHttp2ServerSession;
typedef struct KlHttp2ServerCallbacks KlHttp2ServerCallbacks;
typedef struct KlHttp2ServerStream KlHttp2ServerStream;
typedef struct KlHttp2ServerConn KlHttp2ServerConn;
typedef struct KlHttpConn KlHttpConn;

/* ── KlHttp2ServerCallbacks: KEEL provides these to the session ────── */

struct KlHttp2ServerCallbacks {
    int (*on_request)(void *ud, uint32_t stream_id,
                      const char *method, size_t method_len,
                      const char *path, size_t path_len,
                      const char *authority, size_t authority_len,
                      const char **hdr_names, const char **hdr_values,
                      const size_t *hdr_name_lens, const size_t *hdr_value_lens,
                      int num_headers);          /**< Headers received for a new stream. */
    int (*on_data)(void *ud, uint32_t stream_id,
                   const char *data, size_t len); /**< Body data received for a stream. */
    int (*on_stream_end)(void *ud,
                         uint32_t stream_id);     /**< Stream fully received (END_STREAM). */
    void (*on_stream_reset)(void *ud, uint32_t stream_id,
                            uint32_t error_code); /**< Stream reset by peer. */
    /**
     * Write data to the network.  May return short (`< len` bytes
     * written) under socket backpressure.  The session library MUST
     * handle short returns by re-queuing the un-written tail and
     * retrying on the next @ref KlHttp2ServerSession::flush call.  A
     * session implementation that assumes "send always writes
     * everything" will silently truncate HTTP/2 frames under load,
     * which the peer then rejects with PROTOCOL_ERROR or
     * COMPRESSION_ERROR.
     *
     * (KEEL's WebSocket server wraps the equivalent boundary with
     * @ref kl_drain; there's no analogous helper for HTTP/2 yet;
     * the session library is expected to manage its own send queue.)
     */
    kl_ssize_t (*send)(void *ud, const void *data, size_t len);
    /* Limits the session advertises in its SETTINGS and enforces (appended members; 0 selects the
     * session's default). KEEL fills them from KlHttp2ServerConfig. */
    uint32_t max_concurrent_streams;   /**< SETTINGS_MAX_CONCURRENT_STREAMS */
    uint32_t initial_window_size;      /**< SETTINGS_INITIAL_WINDOW_SIZE (0: protocol default) */
    uint32_t max_header_list_size;     /**< SETTINGS_MAX_HEADER_LIST_SIZE, and the per-request cap */
    /**
     * Appended after 3.6.0 (streamed responses; see KlHttp2ServerSession::submit_stream_response).
     * Pull the next bytes of a streamed response's body into @p buf, at most @p len. Returns:
     * - the bytes copied (>= 0), with `*eof` set to 1 when they complete the body (the last bytes,
     *   or none): the session then ends the stream (END_STREAM);
     * - KL_HTTP2_BODY_DEFERRED when no byte is ready yet: the session asks no more for this stream
     *   until KlHttp2ServerSession::resume_body names it;
     * - -1 when the stream failed: the session resets it.
     * The session calls it while it sends (from flush), only for a stream whose flow-control windows
     * have room, so a stalled stream is simply not asked and every other stream keeps going. It
     * never calls back into the session.
     */
    kl_ssize_t (*read_body)(void *ud, uint32_t stream_id, void *buf, size_t len, int *eof);
};

/** KlHttp2ServerCallbacks::read_body: nothing to send for the stream yet. */
#define KL_HTTP2_BODY_DEFERRED (-2)

/* ── KlHttp2ServerSession: user-provided vtable ───────────────────── */

/*
 * Append-only vtable (see docs/contracts/compatibility.md): the adapter
 * zero-initializes and recompiles against the header of the KEEL it links. A minor
 * release may append ops, and the struct carries no size or version field: KEEL reads
 * every op of its own header, so a session object built against an older header is not
 * supported (source + static-relink only, no binary compatibility). Source compatibility
 * holds for designated, positional (leading members only) and memset-zero initializers
 * alike, since C zero-fills the members an initializer leaves out. Required (the adapter
 * fills them; core calls them): recv, submit_response, want_write, flush, shutdown,
 * destroy. Optional (NULL = legacy behavior): want_read, upgrade and every op appended after
 * it. New ops are appended after receiving_headers.
 */
struct KlHttp2ServerSession {
    kl_ssize_t (*recv)(KlHttp2ServerSession *self, const void *data,
                       size_t len);                /**< Feed received network data. */
    int (*submit_response)(KlHttp2ServerSession *self, uint32_t stream_id,
                           int status, const char **hdr_names,
                           const char **hdr_values, int num_headers,
                           const void *body, size_t body_len);
                                                   /**< Submit a response for a stream. The header
                                                    *   fields and body are borrowed for the call
                                                    *   only: the session copies what it keeps, as
                                                    *   KEEL drops the stream before it flushes.
                                                    *   Must not report a stream close
                                                    *   (on_stream_reset) from inside the call:
                                                    *   KEEL releases the stream right after
                                                    *   submit returns, so a close reported here
                                                    *   leaves it releasing a stale stream. Only
                                                    *   flush may. */
    int (*want_write)(KlHttp2ServerSession *self);    /**< Returns non-zero if output is pending. */
    int (*flush)(KlHttp2ServerSession *self);         /**< Flush pending output via send callback.
                                                       *   May report a stream it closes while
                                                       *   sending (on_stream_reset) from inside the
                                                       *   call; KEEL holds no stream across it. */
    int (*shutdown)(KlHttp2ServerSession *self);      /**< Initiate graceful GOAWAY. */
    void (*destroy)(KlHttp2ServerSession *self);      /**< Free session resources. */
    /**
     * Optional (may be NULL): returns non-zero while the session still wants to
     * read more input. When a session provides it, KEEL closes the connection
     * once the session wants neither read nor write, i.e. it has terminated
     * (e.g. sent a GOAWAY for a protocol error, or completed a graceful
     * shutdown). A NULL want_read keeps the connection open until the peer
     * closes (legacy behavior).
     */
    int (*want_read)(KlHttp2ServerSession *self);
    /**
     * Optional (may be NULL): take over an HTTP/1.1 connection that asked for
     * `Upgrade: h2c` (RFC 7540 3.2). `settings` is the request's HTTP2-Settings
     * header value as received (base64url, unpadded); the session decodes and
     * applies it, and opens stream 1 half-closed (remote) for the upgrading
     * request, which KEEL then answers on stream 1. `head_request` is non-zero for
     * a HEAD request. Called before any client data is fed, and BEFORE KEEL writes the
     * `101 Switching Protocols`: the session must not send anything from here (no
     * callbacks.send call); its output, the SETTINGS preface included, goes out on the next
     * flush, after the 101. Returns 0 on success, -1 on error (a malformed HTTP2-Settings
     * included, or values the session refuses), which declines the upgrade. A NULL upgrade makes KEEL
     * decline h2c upgrades: the request is answered over HTTP/1.1, which RFC 9113
     * allows (the Upgrade header may be ignored).
     */
    int (*upgrade)(KlHttp2ServerSession *self, const char *settings, size_t settings_len,
                   int head_request);
    /* Appended after 3.6.0: streamed responses. Optional, as a set: a session that provides all
     * three serves kl_http_response_begin_stream() (and SSE) over HTTP/2; with any of them NULL KEEL
     * answers a streamed response 500, as before. None of them may call back into KEEL: a stream
     * close they cause is reported (on_stream_reset) from a later flush or recv. */
    /**
     * Submit a streamed response's HEADERS for @p stream_id. Its body is then pulled through
     * KlHttp2ServerCallbacks::read_body, as flow control allows, until read_body reports the end.
     * The header fields are borrowed for the call only, as for submit_response. 0, or -1.
     */
    int (*submit_stream_response)(KlHttp2ServerSession *self, uint32_t stream_id, int status,
                                  const char **hdr_names, const char **hdr_values, int num_headers);
    /** read_body has bytes (or the end) again for a stream it answered KL_HTTP2_BODY_DEFERRED. A
     *  stream that is not deferred, or no longer open, is not an error. 0, or -1. */
    int (*resume_body)(KlHttp2ServerSession *self, uint32_t stream_id);
    /** Reset a stream (RST_STREAM with @p error_code), a streamed response KEEL cannot finish. The
     *  close is reported from a later flush (on_stream_reset). 0, or -1. */
    int (*reset_stream)(KlHttp2ServerSession *self, uint32_t stream_id, uint32_t error_code);
    /**
     * Appended after 3.6.0. Optional (may be NULL): a count that advances whenever request or
     * response content moves on any stream (the start of a request's header block, a HEADERS or
     * DATA frame received, a HEADERS or DATA frame sent, and credit connection-level
     * WINDOW_UPDATEs give back for DATA sent: the client consuming a response, counted once a
     * meaningful share of what is owed has come back, as the nghttp2 adapter does with half,
     * 16 KiB or the rest) and never for
     * control frames alone (PING, SETTINGS, PRIORITY, RST_STREAM, GOAWAY, credit beyond the DATA
     * sent, credit a byte at a time). Only its changes matter. With it, a connection with no
     * request in progress is idle once the count has not moved for read_timeout_ms and no output
     * it owes (what the session can send now, want_write, or a completion loop's queue) has moved
     * for read_timeout_ms. Moved means taken by the socket: on a readiness loop what the
     * session's writes report taken (with TLS, what KlTls::write reports, see tls.h), on a
     * completion loop what the engine's sends move, never what KEEL's own queue admits. So a
     * client that only sends PINGs, never opens its window for a response, or stops reading one
     * (with or without PINGs whose acknowledgements are queued) does not keep the connection open. NULL keeps the older rule: any byte
     * read or written is activity, and a connection with output pending is never idle.
     * KEEL compares the count only for inequality with the value it saw at its previous sweep
     * (at most about once a loop iteration), so it may wrap and need not be monotonic; a session
     * keeps it as a plain counter bumped from its frame callbacks (no allocation, no scan).
     */
    uint64_t (*stream_activity)(KlHttp2ServerSession *self);
    /**
     * Appended after 3.6.0. Optional (may be NULL): 0 while no header block is arriving; while one
     * is (a HEADERS frame and its CONTINUATION frames, a request's head or its trailers, begun and
     * not complete), a non-zero number naming that block, different from the previous block's (a
     * count of the blocks begun will do). Nothing else may arrive on the connection meanwhile (RFC 9113 6.10), and the
     * session reports no request before its head is complete, so this is how KEEL applies
     * header_timeout_ms to it: a header block not complete within header_timeout_ms of its start
     * ends the connection (GOAWAY first, then the lingering half-close), as a slow HTTP/1.1 head
     * does. A block the session refuses (the nghttp2 adapter: reset for too many fields) is no
     * longer reported from its refusal on, and one it ignores (trailers on a stream it already
     * closed) need not be reported. NULL: a header block on a connection with an open
     * stream has no time bound of its own.
     */
    uint64_t (*receiving_headers)(KlHttp2ServerSession *self);
};

/* ── Factory ─────────────────────────────────────────────────────── */

/** @brief Factory for creating server-side HTTP/2 sessions.
 *  The signature is frozen (see docs/contracts/compatibility.md): pass new
 *  construction inputs through KlHttp2ServerCallbacks, user_data, or the allocator
 *  context, never by changing it. */
typedef KlHttp2ServerSession *(*KlHttp2ServerSessionFactory)(KlAllocator *alloc,
                                                        KlHttp2ServerCallbacks *callbacks,
                                                        void *user_data);

/* ── Config ──────────────────────────────────────────────────────── */

/*
 * Append-only config (see docs/contracts/compatibility.md): callers
 * zero-initialize and recompile per major version; factory is required; every
 * other member is optional and its zero/NULL value selects the built-in default.
 * New members are appended after initial_window_size.
 */
typedef struct KlHttp2ServerConfig {
    KlHttp2ServerSessionFactory factory; /**< Session factory (required). */
    int max_concurrent_streams;  /**< 0 = KL_HTTP2_DEFAULT_MAX_STREAMS */
    int initial_window_size;     /**< 0 = KL_HTTP2_DEFAULT_WINDOW_SIZE */
} KlHttp2ServerConfig;

/* Per-stream (KlHttp2ServerStream) and per-connection (KlHttp2ServerConn) state are opaque:
 * their bodies are internal (src/protocols/http2/http2_internal.h). Users interact with HTTP/2 only through
 * the KlHttp2ServerSession vtable + KlHttp2ServerConfig above; the connection is passed to the
 * session callbacks as an opaque void*. Keeping the bodies out of this public header lets
 * KEEL evolve internal h2 state (buffering seams, etc.) without a public-API change. */

/* ── Internal functions (used by http_connection.c, http_server.c) ─────────── */

/** @brief Upgrade a connection to HTTP/2 (direct h2c). */
int  kl_http2_server_upgrade(KlHttpConn *c, KlHttpRouter *router, KlHttp2ServerConfig *cfg,
                           const char *leftover, size_t leftover_len);
/** @brief Upgrade a connection to HTTP/2 from an HTTP/1.1 `Upgrade: h2c` request (c->req, before
 *  its body is read), answering that request on stream 1. Returns the new connection state, or
 *  KL_HTTP2_UPGRADE_DECLINED when the upgrade cannot be done (no single HTTP2-Settings header, a
 *  request body, a session without the upgrade op, or a session that refuses the settings): the
 *  caller then serves the request over HTTP/1.1 as if no Upgrade had been asked for. */
#define KL_HTTP2_UPGRADE_DECLINED (-1)
int  kl_http2_server_upgrade_from_h1(KlHttpConn *c, KlHttpRouter *router,
                                   KlHttp2ServerConfig *cfg,
                                   const char *leftover, size_t leftover_len);
/** @brief Handle readable event on an HTTP/2 connection. */
int  kl_http2_server_on_readable(KlHttpConn *c);
/** @brief Handle writable event on an HTTP/2 connection. */
int  kl_http2_server_on_writable(KlHttpConn *c);
/** @brief Initiate graceful GOAWAY drain on an HTTP/2 connection. */
void kl_http2_server_drain_shutdown(KlHttpConn *c);
/** @brief Clean up all HTTP/2 state for a connection. */
void kl_http2_server_cleanup(KlHttpConn *c);

#ifdef __cplusplus
}
#endif

#endif
