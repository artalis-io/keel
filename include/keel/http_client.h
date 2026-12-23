/**
 * @file http_client.h
 * @brief HTTP/1.1 client (sync + async).
 *
 * Sync API: blocking request/response with poll()-based I/O.
 * Async API: non-blocking state machine driven by KlEventCtx watchers.
 *
 * The async client requires only KlEventCtx (not KlHttpServer), so it
 * can be used standalone or embedded in any event-loop-based program.
 */

#ifndef KEEL_HTTP_CLIENT_H
#define KEEL_HTTP_CLIENT_H

#include <keel/allocator.h>
#include <keel/decompress.h>
#include <keel/error.h>
#include <keel/event_ctx.h>
#include <keel/http1_parser.h>
#include <keel/resolver.h>
#include <keel/socket.h>
#include <keel/tls.h>
#include <keel/url.h>
#ifdef __cplusplus
extern "C" {
#endif


/* ── Constants ────────────────────────────────────────────────────── */

/** @brief Maximum hostname length. */
#define KL_HTTP_CLIENT_HOSTNAME_MAX       256
/** @brief Request buffer size. */
#define KL_HTTP_CLIENT_REQ_BUF_SIZE       4096
/** @brief Maximum request headers. */
#define KL_HTTP_CLIENT_MAX_REQ_HEADERS    64
/** @brief Default timeout (ms). */
#define KL_HTTP_CLIENT_DEFAULT_TIMEOUT_MS 30000
/** @brief Default max response size. */
#define KL_HTTP_CLIENT_DEFAULT_MAX_RESP   (4 * 1024 * 1024)
/** @brief Receive buffer size. */
#define KL_HTTP_CLIENT_RECV_BUF_SIZE      8192
/** @brief Chunked encoding buffer size. */
#define KL_HTTP_CLIENT_CHUNK_BUF_SIZE     4096
/** @brief Chunked header size. */
#define KL_HTTP_CLIENT_CHUNK_HDR_SIZE     24    /**< Chunk-size line: up to 16 hex digits + "\r\n" + NUL (18+1); 24 = margin. Real chunks are <= chunk_buf so <= 3 hex digits. */
/** @brief Final chunk length. */
#define KL_HTTP_CLIENT_FINAL_CHUNK_LEN    5     /**< "0\\r\\n\\r\\n" */
/** @brief Default Happy Eyeballs Connection Attempt Delay, ms (RFC 8305 §5). */
#define KL_HTTP_CLIENT_CONNECT_ATTEMPT_DELAY_MS 250
/**
 * @brief Interim (1xx other than 101) responses accepted before the final response.
 *
 * The HTTP/1.1 clients (sync and async, buffered and streaming) skip interim responses such as
 * 100 Continue and 103 Early Hints: they are not reported and their headers are not merged into
 * the final response. A response that is preceded by more than this many fails with KL_ERR_PARSE.
 * 101 Switching Protocols is a final response and is not counted. The bundled llhttp response
 * parser enforces this cap; a custom KlHttp1ResponseParser is not bound by it.
 */
#define KL_HTTP_CLIENT_MAX_INTERIM_RESPONSES 16

/* ── Proxy ────────────────────────────────────────────────────────── */

/**
 * @brief HTTP proxy configuration (borrowed pointers, caller-owned).
 *
 * Append-only config (see docs/contracts/compatibility.md): callers
 * zero-initialize and recompile per major version; host is required; every
 * other member is optional and its zero/NULL value selects the built-in
 * default. New members are appended after auth.
 */
typedef struct {
    const char *host;       /**< Proxy hostname */
    uint16_t    port;       /**< Proxy port (typically 8080, 3128) */
    const char *auth;       /**< "Basic <base64>" or NULL (no auth) */
} KlHttpProxyConfig;

/* ── Types ────────────────────────────────────────────────────────── */

typedef struct {
    const char *name;   /**< Header name */
    const char *value;  /**< Header value */
} KlHttpClientHeader;

typedef struct KlHttpClientResponse {
    int              status;
    char            *body;
    size_t           body_len;
    KlHttpClientHeader  *headers;
    int              num_headers;
    KlAllocator      alloc;     /**< Allocator used for body/headers (stored by value) */
    KlError          error;     /**< Diagnostic error code (KL_ERR_NONE on success) */
    int              closes;    /**< 1 if the server closes the connection after this response
                                 *   (HTTP/1.0 without Connection: keep-alive, or Connection: close);
                                 *   0 if it stays open or the parser does not report it */
} KlHttpClientResponse;

/*
 * Append-only config (see docs/contracts/compatibility.md): callers
 * zero-initialize and recompile per major version; every member is optional and
 * its zero/NULL value selects the built-in default. New members are appended
 * after sockets.
 */
typedef struct {
    int              timeout_ms;        /**< Whole-request deadline: connect, TLS, send and receive together (0 = default 30s) */
    size_t           max_response_size;  /**< Max response body (0 = default 4 MB) */
    KlTlsConfig     *tls;              /**< TLS config for HTTPS (NULL = no HTTPS) */
    KlResolver      *resolver;          /**< Async DNS resolver: takes precedence over the default. */
    int              system_dns;        /**< Async client: force blocking getaddrinfo (preserves /etc/hosts + search domains). Default 0 = built-in async DNS. Ignored when `resolver` is set. */
    KlDecompressConfig *decompress;     /**< Response decompression (NULL = no decompression) */
    KlHttpProxyConfig   *proxy;             /**< HTTP proxy (NULL = direct connection) */
    int              connect_attempt_delay_ms; /**< Async: Happy Eyeballs Connection Attempt Delay (RFC 8305). 0 = default 250ms. A large value degenerates to sequential connect. */
    const KlSocketProvider *sockets;    /**< custom socket provider (bring-your-own stack); NULL =
                                         *   built-in default. PER CLIENT: the async client takes
                                         *   this one, else the event context's ctx.sockets (read
                                         *   at start), and does all of its own socket I/O through
                                         *   it, including the built-in DNS resolver it creates
                                         *   when none is configured (its UDP socket and its TCP
                                         *   fallback; a provider without datagram ops makes that
                                         *   resolver fail to start, and the client falls back to
                                         *   blocking name resolution). A caller-supplied
                                         *   cfg.resolver keeps its own provider.
                                         *   The event context is never modified, so a server
                                         *   or another client sharing it keeps its own provider,
                                         *   whether this start succeeds or fails. A pooled
                                         *   connection keeps the provider it was made through: it
                                         *   is closed through it and reused only by a request on
                                         *   the same provider. Must advertise
                                         *   KL_SOCK_CAP_NATIVE_FD.
                                         *
                                         *   ON A COMPLETION LOOP (io_uring, IOCP) the client uses
                                         *   the backend's own (overlapped) provider, so a
                                         *   completion backend stays a drop-in: this provider is
                                         *   REPLACED, not used, unless it is that provider. A
                                         *   custom provider cannot take its place (the
                                         *   overlapped capability is Keel-internal; see
                                         *   <keel/socket.h>). A readiness-shaped decorator is therefore
                                         *   silently not consulted there, which matters if you rely
                                         *   on it for instrumentation. Only a pairing that cannot be
                                         *   repaired that way is refused (kl_http_client_start
                                         *   returns NULL). */
} KlHttpClientConfig;

/* ── Streaming types ──────────────────────────────────────────────── */

/**
 * @brief Return values of a KlHttpClientBodyFn.
 *
 * The callback's return type stays `int`; these name its values. CONTINUE (0) and ABORT (-1) are the
 * values the callback always had. Any other value except PAUSE aborts, as before.
 *
 * An abort fails the request with KL_ERR_PARSE, except during the final flush of a decompressed body
 * (the decoder's last output, delivered when the message ends), where it is reported as
 * KL_ERR_COMPRESS. The async client reports it through on_done, the sync client through its -1
 * return and KlHttpClientResponse.error.
 */
enum {
    KL_HTTP_CLIENT_BODY_CONTINUE = 0,  /**< Fragment consumed; delivery goes on. */
    KL_HTTP_CLIENT_BODY_ABORT    = -1, /**< Fail the request (unchanged abort behavior). */
    KL_HTTP_CLIENT_BODY_PAUSE    = 1   /**< Fragment consumed; deliver nothing more until
                                        *   kl_http_client_resume(). Async client only: the sync
                                        *   client has no resume and treats PAUSE as ABORT. */
};

/**
 * @brief Response body streaming callback (push-based).
 *
 * A fragment is never empty. Returning KL_HTTP_CLIENT_BODY_PAUSE (async client) accepts this fragment
 * and stops all further delivery: no body callback, no on_complete and no successful on_done runs
 * until kl_http_client_resume() is called. The client stops reading the connection, so the peer is
 * held back by TCP flow control rather than by buffering in the client. See kl_http_client_resume()
 * for the exact guarantees.
 *
 * @param data  Body chunk data.
 * @param len   Chunk length (> 0).
 * @param user_data  User context from KlHttpClientStreamCfg.
 * @return KL_HTTP_CLIENT_BODY_CONTINUE, KL_HTTP_CLIENT_BODY_ABORT or KL_HTTP_CLIENT_BODY_PAUSE.
 */
typedef int (*KlHttpClientBodyFn)(const char *data, size_t len, void *user_data);

/**
 * @brief Called when response headers are complete.
 * @return 0 to continue, -1 to abort.
 */
typedef int (*KlHttpClientHeadersFn)(int status, const KlHttpClientHeader *headers,
                                  int num_headers, void *user_data);

/**
 * @brief Request body streaming callback (pull-based, like read()).
 * @param buf      Buffer to fill.
 * @param buf_len  Buffer capacity.
 * @param user_data  User context from KlHttpClientStreamCfg.
 * @return >0 bytes produced, 0 = EOF, -1 = error.
 */
typedef kl_ssize_t (*KlHttpClientReadFn)(char *buf, size_t buf_len, void *user_data);

/**
 * @brief Per-request streaming configuration.
 *
 * When stream is non-NULL and on_body is set, response body chunks are
 * pushed via on_body instead of being accumulated into KlHttpClientResponse.body.
 *
 * When body_read is set, the request body is pulled via body_read and sent
 * with Transfer-Encoding: chunked (body/body_len parameters are ignored).
 */
typedef struct {
    KlHttpClientBodyFn     on_body;        /**< Response body callback (NULL = buffer) */
    KlHttpClientHeadersFn  on_headers;    /**< NULL = skip */
    /** Body complete (NULL = skip): the message ended and, when decompressing, the body decoded and
     *  validated. Not called when decoding fails, whether or not the body was paused; the failure
     *  (KL_ERR_COMPRESS or KL_ERR_PARSE) is reported through on_done by the async client, and
     *  through the -1 return and KlHttpClientResponse.error by the sync client. */
    void             (*on_complete)(void *user_data);

    KlHttpClientReadFn     body_read;     /**< Request body pull callback (NULL = use body/body_len) */

    void              *user_data;     /**< shared across all callbacks */
} KlHttpClientStreamCfg;

/* ── Sync API ─────────────────────────────────────────────────────── */

/**
 * @brief Perform a synchronous (blocking) HTTP request.
 *
 * Connects, optionally performs TLS handshake, sends request, receives
 * and parses response. Blocks until complete, error, or timeout.
 *
 * The synchronous client waits for its socket with the host's poll() on the handle
 * value the provider returns (cfg->sockets). It therefore needs a provider whose
 * handles are host OS descriptors: a provider whose handles are indices into another
 * stack (for example lwIP's BSD socket layer, even though it advertises
 * KL_SOCK_CAP_NATIVE_FD for its own loop) is not supported by the synchronous client;
 * use the async client on that stack's event provider instead.
 *
 * @param alloc       Allocator for response data.
 * @param cfg         Client config (timeouts, TLS, limits). May be NULL for defaults.
 * @param method      HTTP method ("GET", "POST", etc.).
 * @param url         Full URL ("http://host/path" or "https://host/path").
 * @param headers     Request headers (may be NULL if num_headers == 0).
 * @param num_headers Number of request headers.
 * @param body        Request body (may be NULL).
 * @param body_len    Request body length.
 * @param resp        Output: populated on success. Caller must call kl_http_client_response_free().
 * @return 0 on success, -1 on error.
 */
int kl_http_client_request(KlAllocator *alloc, const KlHttpClientConfig *cfg,
                      const char *method, const char *url,
                      const KlHttpClientHeader *headers, int num_headers,
                      const char *body, size_t body_len,
                      KlHttpClientResponse *resp);

/**
 * @brief Perform a synchronous (blocking) HTTP request with streaming.
 *
 * Same as kl_http_client_request but supports response and request body streaming.
 * When stream is NULL, behaves identically to kl_http_client_request.
 *
 * @param alloc       Allocator for response data.
 * @param cfg         Client config (timeouts, TLS, limits). May be NULL for defaults.
 * @param method      HTTP method ("GET", "POST", etc.).
 * @param url         Full URL ("http://host/path" or "https://host/path").
 * @param headers     Request headers (may be NULL if num_headers == 0).
 * @param num_headers Number of request headers.
 * @param body        Request body (may be NULL).
 * @param body_len    Request body length.
 * @param stream      Streaming config (NULL = buffer mode, same as kl_http_client_request).
 * @param resp        Output: populated on success. Caller must call kl_http_client_response_free().
 * @return 0 on success, -1 on error.
 */
int kl_http_client_request_s(KlAllocator *alloc, const KlHttpClientConfig *cfg,
                         const char *method, const char *url,
                         const KlHttpClientHeader *headers, int num_headers,
                         const char *body, size_t body_len,
                         const KlHttpClientStreamCfg *stream,
                         KlHttpClientResponse *resp);

/**
 * @brief Free response resources (body, headers).
 */
void kl_http_client_response_free(KlHttpClientResponse *resp);

/* ── Async API (requires KlEventCtx, NOT KlHttpServer) ───────────────── */

typedef struct KlHttpClient KlHttpClient;

/**
 * @brief Callback invoked when an async HTTP request completes.
 *
 * Called on the event loop thread. Check kl_http_client_error() for status,
 * then kl_http_client_response() for the response data.
 *
 * The callback may free the client (kl_http_client_free), on success and on every failure. It is
 * never called from inside kl_http_client_start: a failure found while starting (for example a
 * resolver that fails synchronously) is reported on a later loop tick.
 */
typedef void (*KlHttpClientDoneFn)(KlHttpClient *client, void *user_data);

/**
 * @brief Start an asynchronous HTTP request.
 *
 * Creates a non-blocking socket, initiates connect, and registers a
 * watcher on the event context. The state machine drives:
 *   connect → TLS handshake → send → recv/parse
 *
 * When complete (or on error), on_done is called on the event loop thread.
 * The caller must then inspect the result and call kl_http_client_free().
 *
 * @param ev_ctx      Event context for watcher registration (NOT KlHttpServer).
 * @param alloc       Allocator for client state and response.
 * @param cfg         Client config (timeouts, TLS, limits). May be NULL for defaults.
 * @param method      HTTP method.
 * @param url         Full URL.
 * @param headers     Request headers (may be NULL).
 * @param num_headers Number of request headers.
 * @param body        Request body (may be NULL).
 * @param body_len    Request body length.
 * @param on_done     Callback invoked on completion or error.
 * @param user_data   User data passed to on_done.
 * @return Client handle, or NULL on immediate failure.
 */
KlHttpClient *kl_http_client_start(KlEventCtx *ev_ctx, KlAllocator *alloc,
                           const KlHttpClientConfig *cfg,
                           const char *method, const char *url,
                           const KlHttpClientHeader *headers, int num_headers,
                           const char *body, size_t body_len,
                           KlHttpClientDoneFn on_done, void *user_data);

/**
 * @brief Start an asynchronous HTTP request with streaming.
 *
 * Same as kl_http_client_start but supports response and request body streaming.
 * When stream is NULL, behaves identically to kl_http_client_start.
 *
 * @param ev_ctx      Event context for watcher registration.
 * @param alloc       Allocator for client state and response.
 * @param cfg         Client config (timeouts, TLS, limits). May be NULL for defaults.
 * @param method      HTTP method.
 * @param url         Full URL.
 * @param headers     Request headers (may be NULL).
 * @param num_headers Number of request headers.
 * @param body        Request body (may be NULL).
 * @param body_len    Request body length.
 * @param stream      Streaming config (NULL = buffer mode, same as kl_http_client_start).
 * @param on_done     Callback invoked on completion or error.
 * @param user_data   User data passed to on_done.
 * @return Client handle, or NULL on immediate failure.
 */
KlHttpClient *kl_http_client_start_s(KlEventCtx *ev_ctx, KlAllocator *alloc,
                              const KlHttpClientConfig *cfg,
                              const char *method, const char *url,
                              const KlHttpClientHeader *headers, int num_headers,
                              const char *body, size_t body_len,
                              const KlHttpClientStreamCfg *stream,
                              KlHttpClientDoneFn on_done, void *user_data);

/**
 * @brief Get the response from a completed async request.
 * @return Response pointer (valid until kl_http_client_free), or NULL if error.
 */
const KlHttpClientResponse *kl_http_client_response(const KlHttpClient *client);

/**
 * @brief Check if the async request completed with an error.
 * @return 0 on success, -1 on error.
 */
int kl_http_client_error(const KlHttpClient *client);

/**
 * @brief Get the specific error code from a completed async request.
 * @return KL_ERR_NONE on success, specific KlError on failure.
 */
KlError kl_http_client_last_error(const KlHttpClient *client);

/**
 * @brief Cancel an in-flight async request (removes watcher, closes socket).
 */
void kl_http_client_cancel(KlHttpClient *client);

/**
 * @brief Resume response-body delivery after a body callback returned KL_HTTP_CLIENT_BODY_PAUSE.
 *
 * Delivery continues at the exact byte where it stopped: nothing is lost, repeated or reordered,
 * whatever the framing (Content-Length, chunked with trailers, close-delimited) and whether or not
 * the body is being decompressed or carried over TLS.
 *
 * Never re-entrant: this call only schedules the continuation, which runs on a later loop tick.
 * No callback is invoked from inside kl_http_client_resume(). The continuation may pause again.
 *
 * While paused the client does not read the connection (its watcher is removed), so the peer is
 * held back by TCP flow control. Memory stays bounded: the unparsed rest of one receive buffer
 * (KL_HTTP_CLIENT_RECV_BUF_SIZE), plus, when decompressing:
 *  - with a decoder that supplies KlDecompress.dfeed_stoppable (the shipped miniz gzip decoder
 *    does): nothing. The decoder is stopped at the fragment that paused and keeps its own state,
 *    whatever the compression ratio;
 *  - with any other decoder: the output it produces after the pause for the rest of one 512-byte
 *    slice of compressed input (KlDecompress.dfeed cannot stop part-way), capped at about 580 KiB
 *    (one slice at deflate's maximum ratio, plus slack). A decoder that produces more than the cap
 *    while the caller is paused (a ratio above about 1100:1, or output it held back and releases
 *    all at once, e.g. at the final flush) fails the request: KL_ERR_PARSE mid-body,
 *    KL_ERR_COMPRESS in the final flush. Whether that happens depends on when the caller pauses,
 *    so a decoder that can exceed the cap should supply dfeed_stoppable.
 * Bytes the TLS engine already holds stay inside it.
 *
 * The request deadline (KlHttpClientConfig.timeout_ms) bounds the WHOLE request and keeps running
 * while paused: a pause that outlasts it fails the request with KL_ERR_TIMEOUT. Set timeout_ms to
 * cover the longest expected pause.
 *
 * Calling rules (event-loop thread only):
 *  - From inside a streaming callback: allowed. It takes effect after the callback returns, and
 *    only if that callback returned PAUSE (it then works like a pause followed by a resume). From
 *    on_headers or on_complete, which cannot pause, it returns 0 and has no effect.
 *  - Repeated calls while a continuation is already scheduled return 0 and do nothing more.
 *  - kl_http_client_cancel() takes precedence: it drops a scheduled continuation. A streaming
 *    callback may call kl_http_client_cancel(); nothing more is delivered and on_done is not called.
 *    A streaming callback must not call kl_http_client_free().
 *  - The deadline ends a paused request (KL_ERR_TIMEOUT through on_done), and so does a decode
 *    failure found in the same decoder call that paused (for example a gzip trailer that arrived
 *    with the last body bytes and does not match). The connection is not watched while paused, so a
 *    peer reset or close is seen only after the resume, once the bytes received before it were
 *    delivered; it is then reported through on_done as usual.
 *
 * @return 0 if a continuation is scheduled (or already was), or if called from inside a streaming
 *         callback (recorded; it has an effect only if that callback returns PAUSE); -1 otherwise
 *         when the client is not paused (never paused, already running, finished or cancelled, all
 *         with no effect), or if the continuation could not be scheduled (allocation failure). In
 *         that case the client stays paused and the call may be retried.
 */
int kl_http_client_resume(KlHttpClient *client);

/**
 * @brief Free all client resources (response, buffers, parser).
 *
 * Safe to call after kl_http_client_cancel() or after completion callback, and while paused.
 */
void kl_http_client_free(KlHttpClient *client);

/* ── Streaming parser factory ─────────────────────────────────────── */

/**
 * @brief Create a streaming-capable llhttp response parser.
 *
 * When on_body is non-NULL, body chunks are forwarded to the callback
 * instead of being accumulated. Headers/status are still populated in
 * KlHttpClientResponse. Body is NULL and body_len is 0 in the response.
 *
 * @param max_response_size  Body size limit (still enforced in streaming mode).
 * @param alloc              Allocator for parser state.
 * @param on_body            Body chunk callback (NULL = accumulate).
 * @param on_headers         Headers-complete callback (NULL = skip).
 * @param on_complete        Body-complete callback (NULL = skip).
 * @param stream_user_data   User data passed to all callbacks.
 * @return Parser instance, or NULL on allocation failure.
 */
KlHttp1ResponseParser *kl_http1_response_parser_llhttp_s(size_t max_response_size,
                                                KlAllocator *alloc,
                                                KlHttpClientBodyFn on_body,
                                                KlHttpClientHeadersFn on_headers,
                                                void (*on_complete)(void *),
                                                void *stream_user_data);

#ifdef __cplusplus
}
#endif

#endif /* KEEL_HTTP_CLIENT_H */
