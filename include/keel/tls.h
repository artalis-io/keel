#ifndef KEEL_TLS_H
#define KEEL_TLS_H

#include <keel/allocator.h>
#include <keel/handle.h>   /* KlSocketHandle, kl_ssize_t */
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif


/**
 * @brief Result codes for non-blocking TLS operations.
 */
typedef enum {
    KL_TLS_OK,          /**< Operation complete */
    KL_TLS_WANT_READ,   /**< Need more data from socket */
    KL_TLS_WANT_WRITE,  /**< Need to flush data to socket */
    KL_TLS_ERROR        /**< Fatal error */
} KlTlsResult;

/**
 * @brief Pluggable TLS session vtable.
 *
 * Users implement this interface to provide TLS (BearSSL, LibreSSL, OpenSSL,
 * rustls-ffi, etc.). One KlTls instance exists per connection slot, pre-allocated
 * at server init and reused via reset() across keep-alive connections.
 */
typedef struct KlTls KlTls;

/* A KlSocketProvider (keel/socket.h): forward-declared so the optional
 * set_socket_provider hook can route the transport's socket I/O without this
 * public header depending on the socket seam. */
struct KlSocketProvider;

/**
 * @brief Peer certificate identity from a completed handshake.
 *
 * Filled by the optional KlTls::peer_cert method, on either side: on a server
 * it is the client certificate of an mTLS handshake; on a client it is the
 * server's certificate. `verified` is 1 only when the session's context
 * verifies peers and the certificate passed that verification. It is 0 when
 * the certificate is present but failed (chain, expiry, or a hostname set with
 * set_hostname) and the handshake completed anyway, as a server with optional
 * client authentication allows. It is also 0 whenever the context verifies
 * nothing: an insecure client context reports every server certificate with
 * `verified` 0. Always check `verified` before trusting the identity fields.
 *
 * `verified` covers a hostname only when set_hostname named one before the
 * handshake. Without it, a 1 means only that the chain passed: it does not say
 * the certificate belongs to the host you meant to reach. Keel's HTTP, HTTP/2
 * and WebSocket clients always call set_hostname with the URL's host and refuse
 * to connect when it fails, so this concerns a KlTls session driven directly.
 *
 * String fields are always NUL-terminated (empty string when the field is
 * absent from the certificate). On success, `der` points to backend-owned
 * bytes. Its address and contents remain valid and unchanged until the next
 * reset() or destroy() on this session, including across later peer_cert()
 * calls. Copy the bytes if you need them beyond that point. If the peer
 * certificate has changed since an earlier successful call in this session,
 * peer_cert() returns -1.
 */
typedef struct {
    int      verified;               /**< 1 = verified and passed, 0 = not verified or failed (see above) */
    char     subject_cn[256];        /**< Subject CommonName, or "" */
    char     san[512];               /**< Comma-separated DNS/IP SANs, or "" */
    char     issuer_cn[256];         /**< Issuer CommonName, or "" */
    char     fingerprint_sha256[65]; /**< Lowercase hex SHA-256 of the DER cert, or "" */
    int64_t  not_before;             /**< Validity start (unix time), or 0 */
    int64_t  not_after;              /**< Validity end (unix time), or 0 */
    const uint8_t *der;              /**< Raw DER certificate (backend-owned) */
    size_t   der_len;                /**< Length of `der`, 0 if none */
} KlPeerCert;

/*
 * Append-only vtable (see docs/contracts/compatibility.md): implementers
 * zero-initialize and recompile per major version. Required subset (enforced at
 * the factory boundary by kl_tls_vtable_valid): handshake, read, write, shutdown,
 * pending, reset, destroy. Optional (NULL = not supplied; core NULL-checks each):
 * alpn_protocol, set_hostname, peer_cert, feed_input, drain_output,
 * set_socket_provider, at_eof. New ops are appended after at_eof.
 */
struct KlTls {
    /**
     * @brief Non-blocking handshake step. Call repeatedly until OK or ERROR.
     * @param self TLS session.
     * @param fd   Socket file descriptor.
     * @return KL_TLS_OK on completion, WANT_READ/WANT_WRITE to retry, ERROR on failure.
     */
    KlTlsResult (*handshake)(KlTls *self, KlSocketHandle fd);

    /**
     * @brief Decrypt: read up to len bytes of plaintext into buf.
     * @return Bytes read (>0), 0 when further protocol/transport progress is needed,
     *         -1 for EOF or error (see at_eof).
     */
    kl_ssize_t (*read)(KlTls *self, KlSocketHandle fd, void *buf, size_t len);

    /**
     * @brief Encrypt: write up to len bytes of plaintext from buf.
     * @return Bytes written (>0), 0 when protocol/transport progress is needed, -1 for error.
     *
     * On a readiness loop (the engine on the socket fd), a positive return means the records
     * carrying those bytes were handed to the socket. The engine may keep back only the records
     * of a write it answered with 0 (WANT_WRITE), which the caller retries with the same bytes;
     * it must not report bytes written that it holds in a buffer of its own (reporting fewer,
     * as an engine holding several records of one blocked write does, is safe). KEEL relies on
     * this on a readiness loop: WRITE interest, backpressure and the HTTP/2 idle timeout's send
     * progress (owed output that moves is not idle) all read a positive return as the socket
     * having taken the bytes, so an engine that buffered would make a client that never reads
     * look like a slow one. The shipped adapters (OpenSSL, BoringSSL, LibreSSL, mbedTLS) return
     * only after the records are flushed. On a completion loop (feed_input and drain_output set) the records go to the
     * engine's output, which drain_output hands to KEEL's queue; there KEEL counts its own posted
     * sends as progress, never this return.
     *
     * Retryable outcomes leave the session usable. 0 (WANT_WRITE, or an engine that must read
     * first) is retried later with the same bytes: the same data from the same first byte, and at
     * least the blocked write's length (KEEL's outbound buffer retries from its own copy and may
     * have appended more; the engine acknowledges no more than the blocked write's length). A
     * positive return below len (one record's worth, or a partial write) is progress, and the
     * caller continues with the rest.
     *
     * A read() remains callable after a retryable write. The adapter respects its engine
     * operation restrictions: it can defer an unsafe underlying read by returning 0,
     * while permitting reads when the write needs input or buffered plaintext consumption.
     * Reading plaintext does not acknowledge the pending write; its original prefix still
     * belongs to the caller until write() accepts it. A zero return alone is no application
     * byte progress and does not authorize an unbounded retry loop.
     *
     * An error (-1) is terminal for the session. The adapter latches it: every later write returns
     * -1 until reset(), whatever buffer and length it is called with, and never reports bytes
     * written on the strength of a record an earlier call built or partly sent. The caller writes
     * nothing more to the session and does not call shutdown() on it: what reached the peer is
     * unknown, and the engine's own contract forbids further I/O after a fatal error (KEEL's server
     * then ends the connection with no close_notify; the session is still reset or destroyed and
     * the socket closed). An adapter's shutdown() on such a session sends nothing and returns
     * KL_TLS_ERROR, for a caller that calls it anyway.
     */
    kl_ssize_t (*write)(KlTls *self, KlSocketHandle fd, const void *buf, size_t len);

    /**
     * @brief Initiate TLS shutdown (close_notify).
     * @return KlTlsResult indicating completion or need for more I/O. On a session whose write
     *         failed (write() returned -1) nothing is sent and the result is KL_TLS_ERROR; KEEL's
     *         server does not call it there.
     */
    KlTlsResult (*shutdown)(KlTls *self, KlSocketHandle fd);

    /**
     * @brief Bytes buffered inside TLS that can be read without a syscall.
     *
     * Critical for edge-triggered event loops: TLS may decrypt multiple
     * application records in one read. Without pending(), buffered plaintext
     * stalls until the next TCP segment arrives.
     *
     * Contract (readiness loops), as the count above already implies: pending() is nonzero whenever
     * a read would return data without another socket read, and zero otherwise; it should count
     * every byte the engine can yield that way.
     * The server reads one request at a time and leaves what pending() reports to a later pass of
     * its loop; input an engine holds but does not report (one that reads ahead past the current
     * record and counts only that record) is never read until more bytes arrive on the socket.
     * Completion loops do not use it: their drive reads until the engine asks for the network.
     */
    size_t (*pending)(KlTls *self);

    /**
     * @brief Reset for connection reuse (keep-alive). TLS session persists. Clears a latched write
     *        failure (write()) along with the rest of the session's state.
     */
    void (*reset)(KlTls *self);

    /**
     * @brief Free all resources.
     */
    void (*destroy)(KlTls *self);

    /**
     * @brief Negotiated ALPN protocol, or NULL.
     * Optional: set to NULL if not supported.
     */
    const char *(*alpn_protocol)(KlTls *self);

    /**
     * @brief Set the expected server hostname for SNI (client mode).
     * Optional: set to NULL if not supported by the backend.
     * Must be called before handshake().
     * @param self     TLS session.
     * @param hostname Server hostname for SNI and certificate verification.
     * @return 0 on success, -1 on error.
     */
    int (*set_hostname)(KlTls *self, const char *hostname);

    /**
     * @brief Extract the peer certificate identity.
     *
     * Fills `*out` with the certificate the peer presented during the
     * handshake: the client certificate on a server (mTLS), the server
     * certificate on a client. Check `out->verified` before trusting it (see
     * KlPeerCert). Optional: set to NULL if the backend does not support
     * certificate extraction.
     *
     * On success, `out->der` points to backend-owned bytes. Its address and
     * contents remain valid and unchanged until the next reset() or destroy()
     * on this session, including across later peer_cert() calls. Copy the
     * bytes if you need them beyond that point. If the peer certificate has
     * changed since an earlier successful call in this session, peer_cert()
     * returns -1.
     * @param self TLS session (handshake must be complete).
     * @param out  Caller-provided struct to populate.
     * @return 0 if a certificate was present and `*out` filled, -1 if none,
     *         or if the peer certificate has changed since an earlier
     *         successful call in this session.
     */
    int (*peer_cert)(KlTls *self, KlPeerCert *out);

    /**
     * @brief Completion-mode transport (optional: NULL on backends that only do
     * the synchronous socket BIO). When both feed_input and drain_output are set,
     * the caller drives the transport: it feeds received ciphertext and drains the
     * engine's outgoing ciphertext, and handshake()/read()/write() then operate on
     * those buffers instead of the socket fd (their fd argument is ignored). Used by
     * the completion event loop (IOCP); a readiness loop never calls these, so a
     * backend that leaves them NULL, and every readiness path, is unaffected.
     *
     * feed_input: hand `len` bytes of received ciphertext to the engine's input.
     *   Returns 0 on success, -1 on error (e.g. input buffer full).
     */
    int (*feed_input)(KlTls *self, const void *cipher, size_t len);

    /**
     * @brief Drain up to `cap` bytes of the engine's pending outgoing ciphertext
     * into `buf` (what handshake()/read()/write()/shutdown() produced). Returns bytes written (>= 0),
     * or -1 on error. Inspect outgoing ciphertext after reads too: either a positive
     * or zero read can produce protocol output without accepting application writes.
     * Optional: see feed_input.
     */
    kl_ssize_t (*drain_output)(KlTls *self, void *buf, size_t cap);

    /**
     * @brief Route the transport's socket I/O through a KlSocketProvider (optional).
     *
     * On the synchronous socket-BIO path (readiness loops), the backend does its
     * ciphertext send/recv on the socket `fd`. By default that uses the built-in
     * host socket ops; when this hook is set, KEEL's server/client call it before
     * the handshake with the *connection's own* provider (`KlHttpServerConfig.sockets` /
     * `KlHttpClientConfig.sockets`), so TLS I/O automatically matches the connection's
     * socket provider: e.g. a non-kernel stack (lwIP) whose descriptors are not
     * host fds. Passing NULL selects the host default.
     *
     * Optional: set to NULL if the backend only ever runs on host sockets. It has
     * no effect on the completion (memory-BIO feed_input/drain_output) path, which
     * never touches the socket fd. Idempotent; safe to call on every handshake.
     */
    void (*set_socket_provider)(KlTls *self, const struct KlSocketProvider *sp);

    /**
     * @brief Did the peer cleanly close the TLS session? (optional)
     *
     * The read() contract has no distinct EOF code: a clean close and a fatal
     * error both surface as -1 (0 means further protocol/transport progress). That is fine for a length-
     * delimited body, but a *close-delimited* response (HTTP/1.0, or `Connection:
     * close` with no `Content-Length`) is finalized precisely by the peer closing,
     * so the reader must tell a clean shutdown apart from an error.
     *
     * After read() returns -1, a caller may consult at_eof(): it returns 1 iff that
     * -1 was a clean TLS shutdown (peer sent close_notify / graceful transport EOF),
     * 0 otherwise. Lets the client treat a clean TLS EOF like a socket recv() of 0
     * (finalize an in-flight response) instead of reporting KL_ERR_IO.
     *
     * Optional: NULL if the backend cannot report it; callers must treat a NULL
     * hook as "unknown", preserving the pre-existing error behavior.
     * @return 1 if the peer cleanly closed the session, else 0.
     */
    int (*at_eof)(KlTls *self);
};

/**
 * @brief True iff every REQUIRED KlTls callback is present.
 *
 * The 7 required ops (handshake/read/write/shutdown/pending/reset/destroy) must all be
 * set; alpn_protocol/peer_cert/feed_input/drain_output/at_eof are optional. A factory that
 * returns a session missing any required op, including `destroy`, is unusable, and a
 * later cleanup path that blindly called the missing op would crash. Callers (e.g.
 * kl_http_server_init) reject such a session with KL_ERR_TLS_VTABLE and free it via its own
 * `destroy` only when that pointer is non-NULL. Header-only so hosted + freestanding share
 * one definition.
 */
static inline int kl_tls_vtable_valid(const KlTls *t) {
    return t && t->handshake && t->read && t->write &&
           t->shutdown && t->pending && t->reset && t->destroy;
}

/**
 * @brief Opaque per-server TLS context (certificates, keys, ciphers).
 * User-owned: KEEL never inspects or modifies this.
 */
typedef struct KlTlsCtx KlTlsCtx;

/**
 * @brief Factory creates a per-connection KlTls session from the shared context.
 * Called once per connection slot at server init.
 *
 * The factory signature is frozen (see docs/contracts/compatibility.md): pass new
 * construction inputs through KlTlsCtx or KlTlsConfig, never by changing it.
 *
 * @param ctx   Shared TLS context (certs/keys).
 * @param alloc Allocator for session resources.
 * @return New TLS session, or NULL on failure.
 */
typedef KlTls *(*KlTlsFactory)(KlTlsCtx *ctx, KlAllocator *alloc);

/**
 * @brief TLS configuration for KlHttpServerConfig.
 *
 * Append-only config (see docs/contracts/compatibility.md): callers
 * zero-initialize and recompile per major version; every member is optional and
 * its zero/NULL value selects the built-in default (a NULL factory leaves TLS
 * disabled). New members are appended after ctx_destroy.
 */
typedef struct {
    KlTlsCtx    *ctx;          /**< Shared context (certs/keys); user-owned */
    KlTlsFactory factory;      /**< Creates per-connection KlTls */
    void (*ctx_destroy)(KlTlsCtx *ctx);  /**< Optional cleanup at server shutdown */
} KlTlsConfig;

#ifdef __cplusplus
}
#endif

#endif
