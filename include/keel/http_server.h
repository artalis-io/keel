#ifndef KEEL_HTTP_SERVER_H
#define KEEL_HTTP_SERVER_H

#include <keel/allocator.h>
#include <keel/handle.h>
#include <keel/socket.h>
#include <keel/compress.h>
#include <keel/error.h>
#include <keel/http1_parser.h>
#include <keel/http_router.h>
#include <keel/tls.h>
#include <keel/http2_server.h>
#include <keel/http_connection.h>
#include <keel/file_io.h>          /* KlFileIO (was transitive via http_connection.h before it slimmed) */
#include <keel/async.h>            /* KlAsyncOp (was transitive via http_connection.h before it slimmed) */
#include <keel/listener_detail.h>  /* struct KlListener layout: KlHttpServer embeds it */
#include <keel/event_ctx.h>
#include <keel/proxy_protocol.h>
#include <stdarg.h>
#include <stdint.h>
#include <stddef.h>   /* size_t */
#ifdef __cplusplus
extern "C" {
#endif


typedef struct KlWsServerConfig KlWsServerConfig;
/** @brief Factory function for creating request parsers. */
typedef KlHttp1Parser *(*KlHttp1ParserFactory)(KlAllocator *alloc);

/** @brief How a logged response's transmission ended (see KlHttpAccessLogFn).
 *
 * More values may be added later. An embedder must treat a value it does not recognize as
 * unsuccessful (not completed), never as KL_HTTP_ACCESS_COMPLETED. */
typedef enum {
    /** The whole response was accepted by the transport (the socket provider or the TLS session):
     *  its head and its whole body (a buffered body, a file to its size, a stream through its
     *  terminating chunk; a HEAD answer's head). Local acceptance, not peer delivery: it does not
     *  mean the client received or read it. */
    KL_HTTP_ACCESS_COMPLETED = 0,
    /** The head was committed but the response did not complete: a send failed on its transport
     *  (a TLS terminal failure included), the stream failed, was aborted or was left without its
     *  end, a file ended short, or the connection ended under it (a client hang-up, a timeout, a
     *  cancelled async op, a forced stop, kl_http_server_free). */
    KL_HTTP_ACCESS_FAILED = 1
} KlHttpAccessOutcome;

/** @brief Access log callback (HTTP/1.x). NULL = disabled.
 *
 * Called exactly once for every response whose head was committed (kl_http_response_committed()),
 * when its transmission ends, and @p outcome says how it ended: KL_HTTP_ACCESS_COMPLETED (every
 * byte of it accepted by the transport, which is not proof the peer received it) or
 * KL_HTTP_ACCESS_FAILED. Treat an @p outcome value not listed in KlHttpAccessOutcome as
 * unsuccessful.
 *
 * @p status is the status the head was committed with, which no later call can change; it is never
 * 0. A response that was never committed (the connection ended before its head was committed, a
 * begin that failed before any of its head left) is not logged: no status is invented for it. Not
 * logged either: the server's own raw answers written instead of a response (400, 408, 413, 415,
 * 431, 500 rejections of a request), HTTP/2 streams, and h2c and WebSocket upgrades.
 *
 * @p body_bytes is the body size the response declared, not the bytes transmitted, and it is the
 * same whatever the outcome: a buffered body's length (its Content-Length; for a body set with
 * kl_http_response_body_compress, the compressed length), a file's size, 0 for an empty response
 * and for a stream (chunked, its length unknown up front). A HEAD answer reports the size its body
 * would have had, though no body is sent. A FAILED entry reports the declared size, however much
 * of it went out.
 *
 * @p duration_ms runs from the start of the request's handling to the call.
 *
 * Runs on the loop thread: when the send completes or fails, when the connection is released (a
 * hang-up, a timeout, a cancelled async op, a forced stop), or from kl_http_server_free for a
 * response still in flight there (FAILED, before the event context is freed). In every case @p req
 * (its method, path, query, headers and params), the server and @p user_data are valid for the
 * whole call; @p req is not valid after it returns. The callback must not call
 * kl_http_server_run or kl_http_server_free, and must not write to the request's response.
 * For a request that was suspended, the entry may run after its op's on_cancel (a cancel that ended
 * the connection, kl_http_server_free's cancel pass). Keel-owned request storage (method, path,
 * query, headers, params, the request struct itself) is still valid then; that does not make
 * application-owned objects referenced through it (req->ctx, anything a header or the user data
 * points the application to) alive: that on_cancel may already have released them.
 *
 * Changed in 4.0: the @p outcome parameter is new, and failed responses are logged (FAILED). 3.x
 * passed no outcome, did not log a failed buffered or file response, logged some failed streams as
 * sent, and logged a stream whose begin had failed with nothing committed. */
typedef void (*KlHttpAccessLogFn)(const KlHttpRequest *req, int status,
                                  KlHttpAccessOutcome outcome, size_t body_bytes,
                                  double duration_ms, void *user_data);

/** @brief Log levels (values match rxi/log.c for zero-cost bridging). @{ */
#define KL_HTTP_SERVER_LOG_TRACE 0  /**< Trace */
#define KL_HTTP_SERVER_LOG_DEBUG 1  /**< Debug */
#define KL_HTTP_SERVER_LOG_INFO  2  /**< Info */
#define KL_HTTP_SERVER_LOG_WARN  3  /**< Warning */
#define KL_HTTP_SERVER_LOG_ERROR 4  /**< Error */
#define KL_HTTP_SERVER_LOG_FATAL 5  /**< Fatal */
/** @} */

/** @brief Diagnostic log callback. NULL = fprintf(stderr) fallback. */
typedef void (*KlHttpServerLogFn)(int level, const char *fmt, va_list ap,
                         void *user_data);

/** @brief Default max connections. */
#define KL_HTTP_SERVER_DEFAULT_MAX_CONNS      256
/** @brief Default read timeout (ms). */
#define KL_HTTP_SERVER_DEFAULT_READ_TIMEOUT   30000           /**< ms */
/** @brief Default max body size. */
#define KL_HTTP_SERVER_DEFAULT_MAX_BODY_SIZE  (1024 * 1024)   /**< 1 MB */
/* Post-rejection drain bounds (#278): caps on how much inbound request body the server will read
 * and discard, after a final rejection response, to keep the close from RST'ing that response away. */
#define KL_HTTP_SERVER_DEFAULT_REJECT_DRAIN_BYTES (64u * 1024u)
#define KL_HTTP_SERVER_DEFAULT_REJECT_DRAIN_MS    500u

typedef enum {
    KL_HTTP_SERVER_TRANSPORT_TCP = 0,   /**< TCP/IP stream socket (default) */
    KL_HTTP_SERVER_TRANSPORT_UNIX = 1   /**< UNIX domain stream socket */
} KlHttpServerTransport;

/**
 * @brief What a client's hang-up does to a connection suspended with kl_async_suspend().
 *
 * A FIN cannot be told apart from a half-close (a client that called shutdown(SHUT_WR) after its
 * request and still waits for the response): both are one FIN on the wire. The policy decides.
 *
 * Detection depends on the event backend. On a loop with KL_EVENT_CAP_HANGUP (epoll, kqueue,
 * Linux poll, io_uring, Linux pollcomp) a FIN or reset is seen promptly, even behind unread bytes,
 * without reading them. Elsewhere (the Windows readiness backend, IOCP, poll and pollcomp off
 * Linux, Cosmopolitan, lwIP, UEFI, an injected backend without the capability) the server peeks each suspended
 * connection once a second, which is BEST EFFORT: a FIN or reset behind unread bytes (a pipelined
 * request, an unread body) is invisible to the peek. Keel does not require a finite
 * KlAsyncOp.deadline_ms, so on those backends only an op deadline guarantees that such a connection
 * is eventually released (a deadline its on_deadline leaves unresolved cancels the suspension).
 *
 * Whatever the policy, a suspended streamed response with output waiting is watched for writability
 * on a readiness loop (the hang-up interest rides along but is not reported on its own), so while its
 * output is moving a half-close is not seen. A reset still ends the op, under every policy: through
 * the failed send, or (macOS poll) through the watch's report of it. The hang-up watch resumes once
 * the output has gone.
 */
typedef enum {
    KL_HTTP_SUSPEND_HANGUP_CANCEL     = 0, /**< default: a FIN or a reset cancels the suspended op
                                            *   (kl_async_cancel: on_cancel once, connection closed,
                                            *   nothing written) */
    KL_HTTP_SUSPEND_HANGUP_RESET_ONLY = 1, /**< half-close kept: only a reset cancels; after a FIN the
                                            *   op runs on and its response is still delivered. A
                                            *   reset after that FIN is not watched for, except
                                            *   while stream output waits (see above). */
    KL_HTTP_SUSPEND_HANGUP_OFF        = 2  /**< no hang-up watch (the behavior before 3.5.0); a
                                            *   streamed response with output waiting is still
                                            *   watched for writability, and a reset then ends the
                                            *   op (see above) */
} KlHttpSuspendHangup;

/*
 * HTTP/1.1 requests are served one at a time per connection; pipelining is not supported. When bytes
 * of a further request are read together with the current one, the connection is not reused: the
 * response says Connection: close (unless the handler set a Connection header or its head was
 * already sent), is sent in full, and the connection ends after it (docs/contracts/streaming.md).
 *
 * Append-only config (see docs/contracts/compatibility.md): callers
 * zero-initialize and recompile per major version; every member is optional and
 * its zero/NULL value selects the built-in default. New members are appended
 * after event_provider.
 */
typedef struct KlHttpServerConfig {
    int port;
    const char *bind_addr;      /**< default: "0.0.0.0" */
    int max_connections;        /**< default: KL_HTTP_SERVER_DEFAULT_MAX_CONNS */
    int read_timeout_ms;        /**< default: KL_HTTP_SERVER_DEFAULT_READ_TIMEOUT. HTTP/1.1: a
                                 *   connection that has received no plaintext byte of a request
                                 *   since its accept or since its previous response completed
                                 *   (one empty line before a request-line is ignored, RFC 9112
                                 *   2.2; transport bytes alone, a TLS handshake or non-application
                                 *   record or a PROXY header, do not count) is idle: its timeout,
                                 *   like the header deadline's on it, closes it without a
                                 *   response (no HTTP bytes; over TLS the close_notify is best
                                 *   effort, as on any close). A request that has started
                                 *   arriving (part of its head or body received as plaintext)
                                 *   times out with 408, then close. HTTP/2: a
                                 *   connection with no stream open is ended (GOAWAY first, then
                                 *   the drain's lingering half-close) once it has been idle this
                                 *   long; with a session that reports stream activity (the
                                 *   nghttp2 adapter does), control frames such as PING do not
                                 *   count as activity */
    int body_timeout_ms;        /**< total body deadline (time suspended in a KlAsyncOp is not
                                 *   counted); 0 = use read_timeout_ms. HTTP/2: per stream, from its
                                 *   complete request head to its END_STREAM, absolute like the
                                 *   HTTP/1.1 one: a request still arriving then is answered 408
                                 *   on its own stream (the connection and its other streams go
                                 *   on); a stream the application is answering (a streamed
                                 *   response) is not affected */
    KlAllocator *alloc;         /**< default: stdlib */
    KlHttp1ParserFactory parser;     /**< default: kl_http1_parser_llhttp */
    KlHttpAccessLogFn access_log;   /**< default: NULL (disabled) */
    void *access_log_data;      /**< passed as user_data to access_log */
    KlHttpServerLogFn log_fn;             /**< default: NULL (fprintf stderr) */
    void   *log_user_data;
    int install_signal_handlers; /**< install SIGTERM/SIGINT handlers (single instance only;
                                  * only the last server to call kl_http_server_run() receives signals).
                                  * Windows: a console control handler instead; only Ctrl-C and
                                  * Ctrl-Break leave time to drain, since for a close, logoff or
                                  * shutdown event Windows ends the process once the handler returns */
    int drain_timeout_ms;        /**< graceful shutdown drain timeout (0 = immediate) */
    KlTlsConfig *tls;           /**< TLS config: NULL = plaintext (default) */
    KlHttp2ServerConfig *h2;             /**< HTTP/2 config: NULL = disabled (default) */
    size_t max_body_size;       /**< server-wide request-body limit, on HTTP/1.1 and HTTP/2, for
                                 *   EVERY route: with a body reader (buffered, multipart,
                                 *   streaming, custom) or without one. A body over it is answered
                                 *   413. HTTP/1.1: a declared Content-Length over it is refused
                                 *   before the body reader is created (no factory call); a chunked
                                 *   body when its decoded size crosses it, before the reader
                                 *   receives a byte beyond it. HTTP/2: the reader can still be
                                 *   created (its factory runs at the head when a nonzero
                                 *   content-length is declared, one over the limit included,
                                 *   lazily at the first DATA when none is declared, and not at all
                                 *   for a content-length of 0), and the stream is refused when the
                                 *   received DATA crosses it, before the reader receives a byte
                                 *   beyond it.
                                 *   A body reader may enforce a tighter limit of its own; a looser
                                 *   one has no effect past this. Default: 1 MB
                                 *   (KL_HTTP_SERVER_DEFAULT_MAX_BODY_SIZE), and 0 selects that
                                 *   default. An application that accepts larger uploads raises it;
                                 *   SIZE_MAX removes the request-body byte limit, leaving the bound
                                 *   to the readers. It is a body limit only: it never bounds what
                                 *   the server discards after answering, which the independent
                                 *   reject_drain_max_bytes caps (below) whatever this is.
                                 *   It is an absolute ceiling, and it is server-wide: there is no
                                 *   per-route override, and raising it (for multipart uploads, say)
                                 *   raises what EVERY route may consume, ordinary buffered routes
                                 *   included; route readers can only impose lower limits. It can
                                 *   also be set after kl_http_server_init, until the server starts
                                 *   serving (kl_http_server_set_max_body_size) */
    /* Post-rejection drain (see docs: early-response teardown). When the server answers a request
     * EARLY, while the client is still uploading, the request body is left unread. Closing a socket
     * with unread received data makes TCP send RST, and the peer then discards the response it had
     * already buffered, so the client sees a reset instead of the 400/413/431/415/500/408
     * explaining why. After the response is fully flushed the connection therefore half-closes its
     * send side and drains inbound bytes, bounded BOTH ways so a slow or hostile uploader cannot
     * pin the single-threaded loop. Draining is asynchronous: one bounded read per loop
     * progression, never a blocking read-until-empty. Successful keep-alive responses never enter
     * it (their body is already consumed).
     *
     * Each field is INDEPENDENT and a zero value selects that field's default, per this struct's rule
     * that every member is optional: 0/0 is 64 KiB + 500 ms, 128 KiB/0 is 128 KiB + the default
     * timeout, 0/1000 is the default cap + 1000 ms. To turn the drain OFF use reject_drain_disable
     * below; zeroing these fields cannot do it.
     *
     * The effort is BOUNDED, and the bound wins: if the peer keeps transmitting past
     * reject_drain_max_bytes, Keel may terminate the connection even though doing so prevents
     * reliable delivery of the final response. Delivery and bounded resource consumption genuinely
     * conflict under a flooding peer, and a server must choose the bound.
     *
     * After a rejected request's STREAMED answer (its head was already out, so no rejection is
     * written), the body is discarded within these bounds while the answer is sent, and past them
     * only the reading stops. Once the answer is handed to the kernel the connection half-closes and
     * lingers: it discards up to reject_drain_max_bytes more bytes, then stops reading. That cap is
     * independent of max_body_size: raising the body limit (to SIZE_MAX included) to accept large
     * uploads does not raise how much is discarded after an answer. On readiness loops with KL_EVENT_CAP_HANGUP the client's hang-up makes it read on to
     * the client's end of stream (or the error of a reset); other loops (completion, macOS poll,
     * Windows select()) wait for the deadline. It closes after read_timeout_ms at the latest (a close over unread input is a reset
     * that would drop the answer still queued in the kernel).
     *
     * A chunked body refused on a body-reader route (max_body_size, the reader's own limit) leaves
     * the chunked decoder in its error state, so the drain after that answer has no framing to tell
     * where the body ends: it may discard past the terminal chunk (a following pipelined request
     * included). After a 413 that bound is reject_drain_max_bytes and reject_drain_timeout_ms. After
     * a committed answer (its head was out before the refusal) it is twice reject_drain_max_bytes
     * (while answering, then lingering) plus a receive window each, and what is already buffered
     * when the client's hang-up lifts the cap; the linger lasts up to read_timeout_ms.
     *
     * Over TLS every drain sends close_notify after the last record and before the half-close
     * (on readiness, once a full socket takes it), so the client sees a clean TLS end.
     *
     * An HTTP/2 connection whose session is done (its GOAWAY out and no stream left: a graceful
     * drain, the client's GOAWAY, a protocol error), or that the idle timeout ends after its GOAWAY,
     * ends the same way, with the same bounds: once its output is out it sends close_notify (TLS)
     * and half-closes, then discards what the client still sends (PING, WINDOW_UPDATE) until the
     * client's FIN, past the cap the hang-up, or read_timeout_ms (after an idle timeout's GOAWAY:
     * reject_drain_max_bytes and reject_drain_timeout_ms). reject_drain_disable makes it close at
     * once instead. On a completion loop that output can still be queued when the session ends
     * (up to about 1 MiB plus the send in flight): the time bound then counts from when it is out,
     * and a send that moves restarts it meanwhile, so a client still reading the tail is not cut
     * off. Output that stops moving is given up the bound after its last movement (on IOCP, the
     * last completed send), plus up to about a second of sweep cadence; for a client that never
     * reads, after the session ended.
     *
     * Full contract, including why the byte-cap regression test deliberately does not assert
     * delivery: docs/contracts/early_rejection_drain.md */
    size_t   reject_drain_max_bytes;   /**< cap on post-rejection drained bytes; default 64 KiB */
    uint32_t reject_drain_timeout_ms;  /**< cap on post-rejection drain time; default 500 ms */
    size_t max_header_size;     /**< max header block size; 0 = KL_HTTP_CONN_READ_BUF_SIZE (8192).
                                 *   An incomplete block that reaches it gets a 431, a value below
                                 *   8192 included */
    KlCompressConfig *compress; /**< compression config: NULL = disabled (default) */
    KlHttpServerTransport transport;      /**< default: KL_HTTP_SERVER_TRANSPORT_TCP. Setting unix_socket_path
                                 *   forces UNIX regardless of this field (TCP == 0 is
                                 *   indistinguishable from unset, so a non-NULL path wins). */
    const char *unix_socket_path; /**< AF_UNIX path when transport is KL_HTTP_SERVER_TRANSPORT_UNIX.
                                 *   PRECONDITION for automatic cleanup/ownership below: the COMPLETE
                                 *   ancestor chain of the path (every component, not just the immediate
                                 *   parent) must be within the server's trust domain (owned by the
                                 *   server uid or root, and not writable by untrusted actors unless
                                 *   sticky; on Windows: no untrusted SID may delete/replace/
                                 *   re-permission any component and no component may be a reparse
                                 *   point). An untrusted component fails bind CLOSED rather than acting
                                 *   on an ambiguous entry. Environment-default cwd/temp locations are
                                 *   NOT guaranteed to satisfy this and may be rejected (a world-writable
                                 *   /tmp-style tree, or a directory owned by a foreign uid, is correctly
                                 *   refused); place the socket in an application-owned runtime directory
                                 *   with a restrictive owner/mode or ACL (e.g. a service-owned /run
                                 *   subdirectory, or a per-user runtime directory). See
                                 *   docs/archive/designs/unix_socket_cleanup_security_design.md. */
    int unix_socket_unlink;     /**< unlink a stale, owned socket node before bind and on free after a
                                 *   successful bind. Only removes a validated socket the server owns,
                                 *   under the parent-directory precondition above; else fails closed. */
    unsigned int unix_socket_mode; /**< chmod socket node after bind; 0 = leave umask/default. Applied
                                 *   under the trusted-parent precondition above. */
    const char *unix_socket_owner; /**< chown socket node to this username; NULL = leave. Changing
                                 *   owner needs privilege (CAP_CHOWN/root). Transferring ownership to a
                                 *   DIFFERENT uid additionally requires a parent directory with no
                                 *   group/other write (a sticky shared dir such as /tmp is not accepted
                                 *   for that configuration). */
    const char *unix_socket_group; /**< chown socket node to this group name; NULL = leave.
                                    *   Applied before listen(), so no exposure window. */
    const char *proxy_trusted_cidrs; /**< accept PROXY protocol (v1/v2) headers only from
                                      *   sources in this comma-separated CIDR allowlist
                                      *   ("10.0.0.0/8,::1/128"); NULL = disabled. On a
                                      *   dual-stack (::) listener an IPv4 peer arrives
                                      *   v4-mapped (::ffff:a.b.c.d) and is matched against
                                      *   the IPv4 entries (see kl_cidr_match). */
    KlSocketHandle listen_fd;              /**< adopt this pre-bound+listening fd (socket activation);
                                 *   0 = disabled (KEEL creates its own socket). Transport is
                                 *   auto-detected from the fd; KEEL never unlinks an adopted
                                 *   UNIX socket. See kl_systemd_listen_fd(). */
    const KlSocketProvider *sockets; /**< custom socket provider (bring-your-own stack);
                                      *   NULL = built-in POSIX/Winsock default. Must advertise
                                      *   KL_SOCK_CAP_NATIVE_FD: the readiness event loop needs a
                                      *   pollable OS descriptor (rejected at init otherwise).
                                      *
                                      *   ON A COMPLETION LOOP (io_uring, IOCP) the server uses
                                      *   the backend's own (overlapped) provider, so a completion
                                      *   backend stays a drop-in: this provider is REPLACED at
                                      *   init, not used, unless it is that provider. A custom
                                      *   provider cannot take its place (the overlapped
                                      *   capability is Keel-internal; see <keel/socket.h>), so a
                                      *   readiness-shaped decorator is silently not consulted
                                      *   there. Only a pairing that cannot be repaired that way is
                                      *   rejected (kl_http_server_init returns -1). */
    const KlEventProvider *event_provider; /**< custom event backend (bring-your-own readiness
                                      *   loop, e.g. lwIP); NULL = compiled-in default. Pair it
                                      *   with a `sockets` provider whose handles it can poll. */
    int reject_drain_disable;   /**< 1 = do not drain after an early final response; 0 (default) = drain.
                                 *
                                 *   This is the ONLY way to turn the drain off. The two numeric fields
                                 *   above follow this struct's universal rule, that a zero member
                                 *   selects the built-in default, so neither of them can express
                                 *   "disabled": 0 means 64 KiB / 500 ms, not off.
                                 *
                                 *   When this is 1 the numeric fields are IGNORED, and teardown after
                                 *   an early final response behaves as it did before the drain existed:
                                 *   the connection closes immediately, which can reset away a response
                                 *   the peer had not yet read. Choose it only if you would rather reset
                                 *   than spend bounded work on a rejected request.
                                 *
                                 *   An int rather than a bool because these headers are C11 with no
                                 *   <stdbool.h> dependency, matching has_pid and unix_socket_unlink.
                                 *   Full semantics: docs/contracts/early_rejection_drain.md */
    /* Appended in 3.5.0. */
    KlHttpSuspendHangup suspended_hangup; /**< a suspended connection's client hang-up; 0 = CANCEL
                                           *   (see KlHttpSuspendHangup). Any other value is rejected
                                           *   by kl_http_server_init. It is the only thing
                                           *   that ends a suspended request whose op has no
                                           *   deadline_ms: where it acts on no hang-up (OFF, or
                                           *   RESET_ONLY and a FIN), or the client never hangs
                                           *   up, nothing in the server bounds that request
                                           *   (no timeout applies to it) until it stops. */
    /* Appended after 3.5.0. */
    size_t stream_capacity;   /**< each streamed response's bound on pending output (0 = 1 MiB; see
                               *   kl_http_response_stream_try_writev). Per response, not a
                               *   server-wide budget. */
    int header_timeout_ms;    /**< request-head deadline: how long a request may take to deliver its
                               *   complete header block, however steadily its bytes trickle in
                               *   (each fragment refreshes only the idle read_timeout_ms). The
                               *   first request's clock starts at the accept, so it also covers a
                               *   TLS handshake, a PROXY header and an HTTP/2 preface; a keep-alive
                               *   request's starts when its first bytes arrive (ciphertext
                               *   included; one empty line, CRLF or bare LF, before it is
                               *   ignored, RFC 9112 2.2). It stops once the head is parsed, so
                               *   request bodies (body_timeout_ms) and responses are not
                               *   affected. HTTP/2: each header block the session processes (a
                               *   request's head or its trailers) must be complete within it of
                               *   its first frame, or the connection is ended (GOAWAY first, then
                               *   the drain's lingering half-close), with a session that reports
                               *   it (KlHttp2ServerSession::receiving_headers; the nghttp2 adapter
                               *   does, except for a block it ignores); without it, only a
                               *   connection with no stream open bounds one, by read_timeout_ms. 0 = use read_timeout_ms; < 0 =
                               *   no header deadline (the behaviour before this field existed).
                               *   Checked by the timeout sweep, which runs on every loop iteration
                               *   (an idle loop wakes at least once a second): 408 (a bare close
                               *   during a TLS handshake or PROXY header, or on an idle
                               *   connection: see read_timeout_ms), then close. */
} KlHttpServerConfig;

/**
 * @brief Peer credentials of a UNIX-domain-socket client.
 *
 * Populated by kl_http_request_peer_cred() for a connection accepted on a
 * UNIX-domain socket (any other socket yields -1, never credentials). On Linux
 * all three fields are available (SO_PEERCRED). On macOS uid/gid come from
 * getpeereid and the pid from LOCAL_PEERPID (has_pid = 1 when it is available).
 * On the BSDs only uid/gid are available and has_pid is 0.
 */
typedef struct {
    long uid;       /**< Peer effective user id */
    long gid;       /**< Peer effective group id */
    long pid;       /**< Peer process id (valid only if has_pid) */
    int  has_pid;   /**< 1 if pid is valid (Linux), 0 otherwise */
} KlPeerCred;

typedef struct KlAsyncOp KlAsyncOp;

typedef struct KlHttpServer {
    KlHttpServerConfig config;
    KlAllocator alloc_storage;  /**< owned copy if user didn't provide one */
    KlTlsConfig tls_storage;   /**< owned copy of TLS config (if provided) */
    KlHttp2ServerConfig h2_storage;     /**< owned copy of H2 config (if provided) */
    KlCompressConfig compress_storage; /**< owned copy of compress config (if provided) */
    KlHttpRouter router;            /**< Route table */
    KlHttpConnPool pool;            /**< Connection pool */
    KlEventCtx ev;              /**< event loop + watcher list */
    /* ── Accept via KlListener (step 6B) ────────────────────────────────────────────
     * When the loop is a readiness loop (!completion_loop), the readiness accept path is driven by
     * this embedded KlListener with the split-credit pool accounting. INTERNAL/UNSTABLE. */
    KlListener accept_listener;   /**< accept driver (active when accept_via_listener); readiness or completion */
    int  accept_via_listener;     /**< 1 = the KlListener drives accepts (readiness, or a post-driven completion backend) */
    int  accept_setup_done;       /**< completion path: prime_accepts run once (window latched) */
    int  listen_registered;       /**< listen fd currently has READ interest (listener-managed) */
    int  accept_alive;            /**< liveness token for slot leases; 0'd before pool teardown */
    KlSockAddr accept_pending_peer; /**< peer addr stashed for the on_accept hook (single-threaded) */
    KlSocketHandle listen_fd;              /**< Listening socket fd */
    int bound_port;             /**< actual port once started (useful with port=0); from another
                                 *   thread, read it only with kl_http_server_bound_port() */
    int unix_socket_owned;      /**< this server bound unix_socket_path and may unlink it */
    /* Opaque, fixed lifecycle storage for the substrate AF_UNIX node-cleanup state
     * (src/unix_socket_node.h). Managed only by that module; the concrete state type stays in
     * substrate. Zeroed and set to the not-open sentinel by kl_http_server_init. Unused on non-UNIX
     * transports and on platforms without the POSIX node lifecycle. The 192 bytes match
     * KL_UNIX_NODE_STORAGE; a static_assert in http_server_plat_posix.c verifies this storage is
     * large enough, and one in unix_socket_node_posix.c bounds the state.
     *
     * The alignment members give the storage the alignment the module's state needs (that of
     * a 64-bit integer or a pointer, KL_UNIX_NODE_STORAGE_ALIGN, asserted where both are in
     * scope); long double keeps the alignment this union has always had (16 on x86-64), so
     * KlHttpServer's layout does not move. They spell out scalars rather than max_align_t,
     * which MSVC does not define in C mode (a public header must compile for every consumer),
     * and which is wider than any of them on some ABIs (16 on i386 glibc, where these are 4).
     * The union carries a tag solely so a _Static_assert in http_server_core.c can name its
     * type and pin that alignment; the tag adds no member and changes no layout.
     * Adding this is a pre-3.0 source/ABI revision; see docs/archive/designs/unix_socket_cleanup_security_design.md. */
    union KlHttpServerUnixNode {
        unsigned char opaque[192];
        long double _align_ld;
        void       *_align_p;
        long long   _align_ll;
    } unix_node;
    KlCidr *proxy_cidrs;        /**< parsed proxy_trusted_cidrs (NULL = off) */
    int proxy_cidr_count;       /**< number of trusted CIDRs */
    int listen_paused;          /**< 1 = listen fd removed from event loop (pool full) */
    int running;                /**< Server is running (accessed atomically via src/kl_atomic.h) */
    int draining;               /**< Graceful shutdown in progress (accessed atomically via src/kl_atomic.h) */
    uint64_t drain_deadline_ms; /**< Drain timeout deadline */
    /* Self-pipe/loopback wakeup so kl_http_server_stop() wakes the run loop immediately
     * instead of waiting up to KL_POLL_TIMEOUT_MS for the current wait/drain to
     * return. The two handles are a KlPlatWakeup (internal type kept out of this
     * public header); http_server.c constructs the wrapper from them. KL_INVALID_SOCKET
     * if the pair couldn't be opened (falls back to tick-timeout latency). */
    KlSocketHandle stop_wake_rd; /**< wakeup read end (registered as a run-loop watcher) */
    KlSocketHandle stop_wake_wr; /**< wakeup write end (kl_http_server_stop signals it) */
    KlAsyncOp *async_ops;       /**< active async ops list */
    KlFileIO *file_io;          /**< async file I/O (auto-created if backend supports it) */
    KlError last_error;         /**< diagnostic: set at point of return -1 */
    /* Appended after the 3.2.0 layout (fields only grow at the end within a major version). */
    uint64_t accept_backoff_until; /**< accepting paused until then (monotonic ms) after descriptor or
                                        memory exhaustion; 0 = not paused */
    /* Appended in 3.5.0: the suspended-connection hang-up sweep, for loops without
     * KL_EVENT_CAP_HANGUP (async.c). INTERNAL. */
    int64_t hup_sweep_timer;       /**< the pending sweep timer (valid while hup_sweep_armed) */
    int     hup_sweep_armed;       /**< 1 = a sweep timer is pending */
    int     hup_sweep_conns;       /**< suspended connections the sweep covers */
    /* Appended after 3.5.0. INTERNAL. */
    KlAsyncOp *deadline_sweep_next; /**< the deadline sweep's next op (async.c); NULL between sweeps */
    /* Appended after 3.5.0: graceful drain. INTERNAL. */
    int     drain_listener_closed; /**< 1 = this drain has stopped listening (http_server_core.c) */
    /* Appended after 3.5.0: run-once enforcement. INTERNAL. */
    int     run_started;           /**< 1 = kl_http_server_run (or a freestanding completion loop tick)
                                        has been entered since init: registration and the configuration
                                        setters are closed (atomic) */
    int     stop_requested;        /**< nonzero = kl_http_server_stop was called (atomic; honoured by a later run) */
    /* Suspension identity (async.c). INTERNAL. */
    uint64_t async_gen_last;       /**< the last KlAsyncToken generation issued (0 = none yet) */
    /* The loop's execution context, for the KEEL_DEBUG ownership check (async.c) and the hand-off
     * annotations (kl_http_server_exec_transfer_in/out). Present in every build so the layout does
     * not depend on it. INTERNAL. */
    /* exec_owner_tag (relaxed), exec_depth and exec_bound (the int helpers, sequentially
     * consistent) are read and written atomically so that an off-context caller's diagnostic read
     * is not itself a data race. They are diagnostic metadata only: they do
     * NOT establish execution ownership or any happens-before; the embedder's synchronization does. */
    uint64_t exec_owner_tag;       /**< identity tag of the thread holding the context (internal) */
    int      exec_bound;           /**< 1 while kl_http_server_run is in progress (atomic) */
    int      exec_depth;           /**< hand-offs in effect (0 = the run's own thread holds it) */
    /* Appended in 4.0. INTERNAL: set by kl_http_server_free before it cancels the suspended ops and
     * left set for the rest of the free. While it is set, kl_async_suspend does not require a frame
     * driving the connection (the free's terminal callbacks run outside every frame); every other
     * refusal still applies, and the free's cancel pass cancels whatever is suspended then. */
    int      freeing;              /**< 1 = kl_http_server_free is in progress (loop thread only) */
    /* Appended in 4.0. INTERNAL: the dispatch carry (http_server_core.c). The number of connections
     * marked as holding input only a carry drive reads, and whether the carry pass is running (a
     * resume made during the pass waits for the next one). Loop thread only. */
    int      carry_due_count;      /**< connections marked carry due (0 = the pass is skipped) */
    int      carry_pass_running;   /**< 1 while the carry pass runs */
    uint64_t carry_iter;           /**< the current loop iteration (advanced as each one's pre-wait block starts) */
} KlHttpServer;

/**
 * @brief The execution owner a hand-off replaced, returned by kl_http_server_exec_transfer_in() and
 * given back to kl_http_server_exec_transfer_out(). A value type; its fields are KEEL's.
 */
typedef struct KlHttpServerExecOwner {
    uint64_t tag;     /**< internal */
    int depth;        /**< internal */
    void *frame;      /**< internal: the receiving thread's innermost frame before the hand-off */
    void *installed;  /**< internal: the frame transfer_in installed on the receiving thread */
} KlHttpServerExecOwner;

/**
 * @brief Annotate that the calling thread now holds the server loop's execution context.
 *
 * The server's loop-owned state (the kl_async_* calls, and everything a callback reached from the
 * loop may touch) has exactly one execution owner at a time: the thread running kl_http_server_run,
 * or a thread that thread has handed control to through a synchronizing primitive while it stays
 * blocked until control returns (a mutex and condition variable, say). These two calls ANNOTATE such
 * a transfer; they do not establish it. The caller provides the exclusion and the happens-before in
 * both directions; KEEL adds no synchronization.
 *
 * Call transfer_in on the receiving thread once it holds control, and transfer_out on that same
 * thread, passing the value transfer_in returned, before it hands control back. The annotation also
 * carries frame authority (4.0): transfer_in installs, on the receiving thread, the innermost frame
 * the server's loop thread is blocked in (its handler, say), so kl_async_suspend and the request
 * writers act there as in that frame; transfer_out restores the receiving thread's own. A hand-off
 * thread that suspends or answers a request must therefore annotate the hand-off: without
 * transfer_in it is in no frame, and those calls return -1. A hand-off from a server that is in no
 * frame (from a timer, say) installs no frame: the receiving thread is then in no frame either.
 *
 * Balance is the caller's obligation. Every transfer_in is matched by exactly one transfer_out, on
 * the same thread, with the value that transfer_in returned; hand-offs nest (the receiver may hand
 * on again) and end in reverse order. transfer_out checks one thing cheaply: that the thread is
 * still in the frame its transfer_in installed. If it is, the thread's earlier frame is restored; if
 * not (hand-offs ended out of order, or an inner transfer_in on this thread left unmatched), the
 * thread is left in no frame rather than in a stale one (an install of no frame included: it is
 * told apart from a frame cleared by this check), and the request calls return -1 until a
 * frame of its own is entered. Not detected, and not repaired: a transfer_out that is never called
 * (the thread keeps the installed frame and acts in it until it calls one; no check inside
 * transfer_out can see a call that is not made, though a KEEL_DEBUG build in a run asserts at the
 * loop's next tick that a hand-off is still in effect); a transfer_out called on another thread, or with
 * a value another thread's transfer_in returned (the frame is per thread); and a hand-off that is
 * not synchronized, or after which the loop thread does not stay blocked. The checks add no
 * synchronization. Outside kl_http_server_run (a
 * callback reached from kl_http_server_free, from kl_thread_pool_free after the run returned, or on
 * a server driven by hand) there is no loop owner and nothing is checked, as the kl_async_* checks
 * are not then; the frame authority is still installed and restored, in every build and whether or
 * not the run is in progress. An embedder that serves several servers from one hand-off thread
 * annotates the hand-off for each server whose loop handed control to it.
 *
 * A build with KEEL_DEBUG defined records the owner while the run is in progress and asserts, in
 * kl_async_suspend / kl_async_complete / kl_async_cancel / kl_async_conn / kl_async_suspended, that the
 * caller holds the context. It also asserts a transfer_out from a thread that does not hold the
 * context, one whose saved depth is not the one below the current hand-off (hand-offs ended out of
 * order, or unmatched), and, at the top of each loop tick, that no hand-off is still in effect (the
 * loop thread went on instead of blocking). The owner record is accessed atomically (the tag
 * relaxed, the depth and bound sequentially consistent): diagnostic metadata that does NOT
 * establish ownership or happens-before.
 *
 * Not detectable: two hand-offs that overlap but happen to end in nested order; a saved owner that
 * is wrong but has the correct nesting depth; a previous owner that keeps running without calling
 * kl_async_* (or reaching the tick check); KEEL's own loop internals, which are not checked. The
 * owner record is a debug diagnostic: not an authentication mechanism, not a synchronization
 * primitive. A release build compiles the owner checks out (the functions and the layout are the
 * same in both); the frame authority is carried in every build, and is not a synchronization
 * primitive either.
 *
 * @param s Server whose loop is handing control to the calling thread.
 * @return The previous owner, to pass to kl_http_server_exec_transfer_out().
 */
KlHttpServerExecOwner kl_http_server_exec_transfer_in(KlHttpServer *s);

/**
 * @brief Annotate that the calling thread gives the loop's execution context back to the owner
 * it took it from (@p previous, as returned by the matching kl_http_server_exec_transfer_in()).
 *
 * Restores the calling thread's frame from before that transfer_in if the thread is still in the
 * frame the transfer_in installed, and otherwise leaves it in no frame (see
 * kl_http_server_exec_transfer_in for what this does and does not catch).
 */
void kl_http_server_exec_transfer_out(KlHttpServer *s, KlHttpServerExecOwner previous);

/**
 * @brief Initialize server with the given configuration.
 * @param s      Server instance.
 * @param config Configuration (defaults applied for zero fields).
 * @return 0 on success, -1 on failure.
 */
int  kl_http_server_init(KlHttpServer *s, const KlHttpServerConfig *config);

/**
 * @brief Set the server-wide request-body limit (KlHttpServerConfig.max_body_size) after init.
 *
 * A configuration step, valid only in the server's configuration phase: after a successful
 * kl_http_server_init and before the server starts serving. Serving starts when kl_http_server_run
 * is entered (a freestanding server that drives its completion loop itself: at that loop's first
 * tick), and stays started for the life of the server: after the run returns (stopped,
 * drained, or failed to start) the server is not back in its configuration phase, and the call is
 * refused. There is no live reconfiguration of a server that is serving or has served. Call it from
 * the thread that will run the server (or one that happens-before the run); it is not thread-safe.
 *
 * On success the limit takes the place of the configured one everywhere it applies: on every
 * connection the server will accept, HTTP/1.x and HTTP/2 alike, as if it had been given to
 * kl_http_server_init. @p n 0 selects the default, KL_HTTP_SERVER_DEFAULT_MAX_BODY_SIZE, as init does.
 *
 * The limit is an absolute ceiling for every route; a route's body reader may impose a lower limit
 * of its own, never a higher one, and there is no per-route override. Raising it, for example so
 * that a multipart upload route can accept large files, therefore raises the potential resource
 * consumption of EVERY route, ordinary buffered routes included. Neither reader-specific limits nor
 * the post-rejection discard cap (reject_drain_max_bytes) remove that exposure; an embedder that
 * raises the limit must account for it in its own memory and admission policy.
 *
 * @param s Server instance (initialised, not yet serving).
 * @param n The new limit in bytes; 0 = KL_HTTP_SERVER_DEFAULT_MAX_BODY_SIZE; SIZE_MAX = no byte
 *          limit of the server's own (the readers' limits still apply).
 * @return 0 on success. -1, changing nothing but last_error, when @p s is NULL, its
 *         kl_http_server_init failed, it has been freed, or it has started serving; those set last_error
 *         KL_ERR_INVALID_ARG (a NULL @p s has none), and a refusal because the server has started
 *         serving is logged at KL_HTTP_SERVER_LOG_ERROR. A failed init is detected only when the
 *         storage was zeroed (static or zero-initialised) or the init failed after clearing it: a
 *         kl_http_server_init(s, NULL) returns before it touches @p s, so on storage that was never
 *         initialised that failure is not detectable, and calling this on such storage is undefined.
 */
int  kl_http_server_set_max_body_size(KlHttpServer *s, size_t n);

/**
 * @brief Register a route on the server.
 *
 * Registration is a setup step: call it between kl_http_server_init and kl_http_server_run, from
 * the thread that will call kl_http_server_run (or one that happens-before it). Once
 * kl_http_server_run has been entered the routing table is fixed for the life of the server: the
 * call returns -1 with last_error KL_ERR_INVALID_ARG, logs at KL_HTTP_SERVER_LOG_ERROR and registers
 * nothing, whether it comes from a handler, middleware, a callback on the loop, or another thread,
 * and also after kl_http_server_run has returned (a server runs once per init). Routes and
 * middleware are matched by reference while requests are in flight, so the table cannot change
 * under them. A call from another thread is refused at best effort only: registration is not
 * thread-safe, and the refusal's last_error is meaningful only to the loop thread, or before the
 * run (it is written without synchronization). A KEEL_DEBUG build asserts instead of returning. For routing that changes at run
 * time, register before the run either a route whose pattern has a :param segment (a parameter
 * matches exactly one path segment, never the remaining segments of the path) or a pre-body
 * middleware with a prefix pattern ending in slash-star (kl_http_server_use) that answers and
 * short-circuits, and dispatch from the application's own table. In a route pattern a star is a
 * literal segment, not a wildcard; the slash-star prefix pattern is pre-body middleware syntax only.
 *
 * @return 0 on success, -1 on failure (see kl_http_router_add), or once the server has run.
 */
int  kl_http_server_route(KlHttpServer *s, const char *method, const char *pattern,
                     KlHttpHandler handler, void *user_data,
                     KlHttpBodyReaderFactory body_reader);

/**
 * @brief Register a streaming-handler route. The handler runs after
 *        the body reader is set up but BEFORE the body is fully
 *        received, so it can pull bytes incrementally (e.g. via the
 *        streaming multipart iterator) and yield mid-stream. The body
 *        reader's on_data callback is responsible for resuming the
 *        yielded handler.
 *
 *        Post-body middleware does NOT run for streaming routes.
 *        A non-NULL body_reader factory is required.
 *
 * Registration is a setup step, under the contract of kl_http_server_route: call it between
 * kl_http_server_init and kl_http_server_run, from the thread that will run the server (or one that
 * happens-before it). Once kl_http_server_run has been entered the routing table is fixed for the
 * life of the server: the call returns -1 with last_error KL_ERR_INVALID_ARG and registers nothing,
 * from a handler, middleware or a loop callback; from another thread at best effort only
 * (registration is not thread-safe, and that last_error is meaningful only to the loop thread).
 *
 * @return 0 on success, -1 on failure, or once the server has run.
 */
int  kl_http_server_route_streaming(KlHttpServer *s, const char *method, const char *pattern,
                                KlHttpHandler handler, void *user_data,
                                KlHttpBodyReaderFactory body_reader);

/**
 * @brief Register an async-streaming-handler route (v2.2.0+).
 *
 *        Like kl_http_server_route_streaming, plus the handler is invoked
 *        BEFORE any leftover body bytes are fed via on_data. The
 *        handler MUST yield on NEED_DATA by calling
 *        kl_http_request_await_body(req) instead of producing a response:
 *        the body reader's on_data callback resumes it for the leftover
 *        and subsequent reads. When resumed from on_data (not via
 *        kl_async_complete), it signals a finished response with
 *        kl_http_request_send_response(req), the send-side partner to
 *        await_body.
 *
 *        Enables the full error-path mid-stream early-exit: caps
 *        that fire during leftover processing now resume the parked
 *        handler via on_error so it can write a structured response
 *        (selected with kl_http_request_send_response), instead of
 *        clobbering with the hardcoded 413.
 *
 *        Synchronous C handlers that need the body fully buffered
 *        before they run should keep using kl_http_server_route_streaming.
 *
 *        See http_router.h::kl_http_router_add_streaming_async for the full
 *        contract.
 *
 * Registration is a setup step, under the contract of kl_http_server_route: call it between
 * kl_http_server_init and kl_http_server_run, from the thread that will run the server (or one that
 * happens-before it). Once kl_http_server_run has been entered the routing table is fixed for the
 * life of the server: the call returns -1 with last_error KL_ERR_INVALID_ARG and registers nothing,
 * from a handler, middleware or a loop callback; from another thread at best effort only
 * (registration is not thread-safe, and that last_error is meaningful only to the loop thread).
 *
 * @return 0 on success, -1 on failure, or once the server has run.
 */
int  kl_http_server_route_streaming_async(KlHttpServer *s, const char *method,
                                       const char *pattern,
                                       KlHttpHandler handler, void *user_data,
                                       KlHttpBodyReaderFactory body_reader);

/**
 * @brief Register pre-body middleware on the server.
 * @param s       Server instance.
 * @param method  HTTP method filter ("GET", "POST", "*" for any).
 * @param pattern URL pattern: exact or prefix with trailing slash-star.
 * @param fn      Middleware function. Return 0 to continue, non-zero to short-circuit.
 * @param user_data Passed to fn on each invocation.
 *
 * Registration is a setup step, under the contract of kl_http_server_route: call it between
 * kl_http_server_init and kl_http_server_run, from the thread that will run the server (or one that
 * happens-before it). Once kl_http_server_run has been entered the routing table is fixed for the
 * life of the server: the call returns -1 with last_error KL_ERR_INVALID_ARG and registers nothing,
 * from a handler, middleware or a loop callback; from another thread at best effort only
 * (registration is not thread-safe, and that last_error is meaningful only to the loop thread).
 *
 * @return 0 on success, -1 on failure, or once the server has run.
 */
int  kl_http_server_use(KlHttpServer *s, const char *method, const char *pattern,
                   KlHttpMiddleware fn, void *user_data);

/**
 * @brief Register post-body middleware on the server.
 *
 * Runs after body reading completes. Can access req->body_reader data.
 * Short-circuiting preserves keep_alive (body already consumed).
 *
 * @param s       Server instance.
 * @param method  HTTP method filter ("GET", "POST", "*" for any).
 * @param pattern URL pattern: exact or prefix with trailing slash-star.
 * @param fn      Middleware function. Return 0 to continue, non-zero to short-circuit.
 * @param user_data Passed to fn on each invocation.
 *
 * Registration is a setup step, under the contract of kl_http_server_route: call it between
 * kl_http_server_init and kl_http_server_run, from the thread that will run the server (or one that
 * happens-before it). Once kl_http_server_run has been entered the routing table is fixed for the
 * life of the server: the call returns -1 with last_error KL_ERR_INVALID_ARG and registers nothing,
 * from a handler, middleware or a loop callback; from another thread at best effort only
 * (registration is not thread-safe, and that last_error is meaningful only to the loop thread).
 *
 * @return 0 on success, -1 on failure, or once the server has run.
 */
int  kl_http_server_use_post(KlHttpServer *s, const char *method, const char *pattern,
                        KlHttpMiddleware fn, void *user_data);

/**
 * @brief Register a WebSocket endpoint. Matches GET with Upgrade: websocket.
 * @param s       Server instance.
 * @param pattern URL pattern to match.
 * @param config  WebSocket configuration (callbacks, limits). Must remain valid.
 *
 * Registration is a setup step, under the contract of kl_http_server_route: call it between
 * kl_http_server_init and kl_http_server_run, from the thread that will run the server (or one that
 * happens-before it). Once kl_http_server_run has been entered the routing table is fixed for the
 * life of the server: the call returns -1 with last_error KL_ERR_INVALID_ARG and registers nothing,
 * from a handler, middleware or a loop callback; from another thread at best effort only
 * (registration is not thread-safe, and that last_error is meaningful only to the loop thread).
 *
 * @return 0 on success, -1 on failure, or once the server has run.
 */
int  kl_http_server_ws_upgrade(KlHttpServer *s, const char *pattern, KlWsServerConfig *config);

/**
 * @brief Start the event loop (blocks until stopped).
 *
 * Runs once per kl_http_server_init: any later call, whether the first run
 * served, failed to start, or was stopped, returns -1 at once with
 * last_error KL_ERR_INVALID_ARG and touches no descriptor. (A drain closes
 * the listener, an adopted `listen_fd` included, and that number may since
 * name an unrelated socket.) To serve again, kl_http_server_free and
 * kl_http_server_init a fresh instance.
 *
 * Entering it, the first run included, fixes the routing table: every
 * kl_http_server_route* / _use* / kl_http_server_ws_upgrade call from then on,
 * also after this returns, is refused (see kl_http_server_route), and the
 * server's router is sealed (kl_http_router_seal).
 *
 * @return 0 on clean shutdown, -1 on fatal error or a repeated run.
 */
int  kl_http_server_run(KlHttpServer *s);

/**
 * @brief Request server shutdown. If drain_timeout_ms is configured,
 *        enters drain mode first; a second call stops at once.
 *
 * Exactly one call enters the drain and sets its deadline. A call that
 * overlaps that entry (it runs before the first call has established the
 * drain) leaves the drain and its deadline alone; a call made once the drain
 * is established stops the server at once.
 *
 * A graceful drain, from the run loop's next tick:
 * - **stops listening**: the listen socket is closed (an owned AF_UNIX node is
 *   removed), so a new connection is refused at connect instead of waiting in
 *   the backlog, and a load balancer or fleet fails over at once. An adopted
 *   `listen_fd` (socket activation) is closed too, but the activating manager
 *   keeps its own copy, so there new connections queue for the next instance.
 *   The autonomous completion providers (lwIP raw, UEFI) keep their listener
 *   until kl_http_server_free and close each new connection instead;
 * - **ends keep-alive**: every HTTP/1.1 response begun from then on says
 *   `Connection: close` (unless the handler set a Connection header itself),
 *   one begun before still closes its connection afterwards, and a keep-alive
 *   connection waiting for its next request, nothing of it received, is closed.
 *   A connection that has not sent its first request yet may still send it;
 * - lets in-flight requests, suspended ops and streamed responses finish;
 *   WebSocket connections get a close frame and HTTP/2 connections a GOAWAY.
 *
 * kl_http_server_run returns once nothing is active or `drain_timeout_ms` has
 * passed; kl_http_server_free then cancels what remains (on_cancel once each).
 * A server is run once per kl_http_server_init: after a drain its listener is
 * gone. A stop requested before kl_http_server_run starts (a signal during
 * startup) is honoured: that run returns 0 at once, without listening.
 * Async-signal-safe and thread-safe: it only sets flags and wakes the loop.
 */
void kl_http_server_stop(KlHttpServer *s);

/**
 * @brief Whether a graceful drain is in progress (kl_http_server_stop with a
 *        drain_timeout_ms). Safe from any thread.
 * @return 1 while draining (from the stop that begins the drain until the run
 *         loop stops), 0 otherwise, including once the drain has finished and
 *         after kl_http_server_run has returned.
 */
int  kl_http_server_draining(const KlHttpServer *s);

/**
 * @brief Free all server resources (pool, router, event loop).
 *
 * Call it after kl_http_server_run has returned (or without a run), from the thread that ran the
 * server, and not from inside a callback the server is running.
 *
 * Teardown order: it cancels every suspended op (on_cancel) and stops accepting (the listener is
 * closed and, on a completion loop, its posted accepts reaped), then ends the connections' sessions:
 * the access log entry (KL_HTTP_ACCESS_FAILED) of each HTTP/1.x response that was committed and is
 * still in flight, each WebSocket's on_close (code 1006 unless a close frame was received) and each
 * open HTTP/2 stream's close notification (`completed` 0). All of these terminal callbacks run while the
 * server's event context is still alive. Only then is the event context freed (a completion loop
 * reclaims the connections' posted operations without dispatching them), and after it the
 * connections, the router and the TLS / compression contexts.
 *
 * In every one of these terminal callbacks (on_cancel, the access log, on_close, the stream close
 * notifications):
 * - kl_timer_add / kl_timer_cancel and kl_watcher_add / _mod / _del on the server's context work.
 *   Nothing armed there is ever delivered: the context free releases it.
 * - kl_http_server_stop may be called (it sets flags and signals the stop wakeup).
 * - The callback may free its own user data. The handle it was given (the op, the
 *   KlWsServerConn, the stream's KlHttpResponse) is gone or ended when it returns.
 * - It must not call kl_http_server_run or kl_http_server_free, and must not free the event
 *   context. A KlThreadPool on the server's context is freed before kl_http_server_free (see
 *   kl_event_ctx_free); work submitted to one from here is never completed back.
 *
 * The on_cancel callbacks run first, before any connection is marked closing:
 * - kl_async_suspend on another connection that is handling a request is accepted, and the same
 *   cancel pass then cancels it (its on_cancel runs as well). The free is the one place a suspension
 *   needs no frame driving its connection (see kl_async_suspend in async.h).
 * - kl_async_complete and kl_async_cancel on another suspension that is still pending are
 *   accepted (its on_resume or on_cancel runs); a resumed connection's response is not guaranteed
 *   to reach its client, since the connection is closed by this free. An on_resume run this way is
 *   in its own connection's frame, so it may suspend that connection again; the same cancel pass
 *   then cancels that suspension (its on_cancel runs once).
 * - Writing to another connection is best effort: on a completion loop the send is posted and then
 *   reclaimed, undelivered, by the accept quiesce or the context free.
 *
 * The access log entries, the WebSocket on_close and the HTTP/2 stream close notifications run once
 * every connection is marked closing. An access log entry's request (its method, path, headers and
 * params) is valid for the whole call: the connections' buffers are freed only after the event
 * context. In these callbacks:
 * - Writing to another connection or stream is best effort. On a completion loop a posted send is
 *   refused; an HTTP/2 stream write is only queued, on either loop, and no loop tick runs to flush
 *   it. On readiness a WebSocket write goes to the still-open socket as far as the socket takes it
 *   (a drain-buffered remainder is dropped), and the socket is closed right after.
 * - Another stream of the same HTTP/2 connection is sealed before the first of its notifications
 *   runs: the stream writes on it are refused, and kl_http_response_begin_stream on one that had
 *   not begun returns -1 (kl_http_response_end_stream on one that was streaming returns 0 and
 *   changes nothing).
 * - kl_async_suspend returns -1: every connection is already closing. kl_async_complete and
 *   kl_async_cancel return -1 for a suspension that has ended, which by then every one has.
 *
 * A request body reader still attached to an HTTP/1.1 connection is destroyed later, with the
 * connections, after the event context is freed: its destroy must not use the loop (as after
 * kl_event_ctx_free, only kl_timer_cancel and kl_watcher_del / _mod are defined there).
 *
 * io_uring: closing the loop's ring makes the kernel's ring teardown queue task work, with a
 * signal notification, on every thread the ring knows, which includes the thread that created it
 * (kl_http_server_init) even if it never submitted anything. Shortly after this call, one blocking
 * socket call with a timeout (SO_RCVTIMEO / SO_SNDTIMEO) on that thread can therefore fail with
 * EINTR, as for any signal (socket(7): such calls are not restarted); calls without a timeout are
 * restarted transparently. No io_uring setup flag changes this. It is only that interruption: the
 * kernel runs no application code for it and no Keel callback fires after the free. Keel's own
 * blocking API (the sync HTTP client) is not affected: it uses non-blocking sockets and a
 * deadline-bounded poll that treats an interruption as "not ready yet".
 *
 * io_uring, posted operations: before the loop releases anything, it cancels every operation it
 * posted (receives into connection read buffers, sends, file splices, accepts) and waits until the
 * kernel has posted each one's final completion. The completions are discarded, never dispatched.
 * So when this call returns, no posted operation can read or write memory the server or the
 * backend has released, even when another process still holds the ring (a child forked without
 * exec). Closing the ring alone does not give that. Cancellation normally takes microseconds. If it
 * has not finished within one second, the loop stops waiting for operations on memory it owns: it
 * keeps that memory and the ring open for the life of the process, so they can still complete
 * safely. A posted receive is different, because it targets the connection's read buffer, which is
 * freed after this point. The call waits for every posted receive, however long that takes. A socket
 * receive always honours its cancel, so this wait ends unless the kernel fails to cancel it, the ring
 * can no longer be entered, or the kernel drops the receive's completion after a completion-queue
 * overflow it could not allocate for (reported as -EBADR). After such a drop every later drain of
 * the loop fails, so the accept shutdown in this call never waits for a lost accept completion.
 *
 * A child created with fork() (no exec) that frees a server it inherited does none of this: the ring
 * and its operations belong to the parent, which keeps them running. In the child, Keel's own
 * teardown neither queues, submits, cancels nor reaps anything on that ring. The accept shutdown
 * reports that it cannot force the accepts, so the accept reap is skipped. The free then unmaps and
 * closes the child's copy of the ring and frees the child's own memory, without waiting for any
 * operation. This free begins teardown on the loop first (kl_event_ctx_teardown_begin), before any
 * callback it runs, so in the child a post from such a callback (an on_cancel that writes to another
 * connection, sends a datagram or starts a client connect) is refused as an ordinary failure and
 * never reaches the parent's ring. Running an inherited loop from a child is unsupported. In the
 * owning process nothing queued is dropped: a response queued before the free (by a handler that
 * then stopped the server, say) is still submitted by the accept shutdown this free runs while the
 * listener is attached; if that does not run, the loop's close neuters it. Teardown never flushes a
 * full submission queue on its own otherwise.
 */
void kl_http_server_free(KlHttpServer *s);

/** @brief Server load statistics: read-only snapshot for load-shedding decisions. */
typedef struct {
    int active_connections;    /**< Currently active connection slots */
    int max_connections;       /**< Configured pool capacity */
    int async_suspended;       /**< Connections in async suspend */
    int listen_paused;         /**< 1 if listener paused (pool full) */
} KlHttpServerStats;

/**
 * @brief Populate a stats snapshot from current server state.
 *
 * Thread: loop thread only. Call it from the thread running kl_http_server_run (a handler,
 * middleware, watcher, timer or thread-pool done_fn), or when no run is in progress: before
 * kl_http_server_run starts, or after it has returned (from a thread that joined the run's
 * thread). It reads state the loop changes without synchronization and walks the
 * suspended-operation list, whose entries the loop unlinks and their owners free, so a call from
 * another thread during a run is a data race and can read freed memory. To watch the load from elsewhere, take the snapshot on the
 * loop (a timer, say) and publish it with your own synchronization.
 *
 * @param s    Server instance (may be NULL, zeroes out).
 * @param out  Output struct (may be NULL, no-op).
 */
void kl_http_server_stats(const KlHttpServer *s, KlHttpServerStats *out);

/**
 * @brief Borrowed accessor for the server's embedded event context.
 *
 * Returns the `KlEventCtx` the server drives, for registering watchers, timers, and a thread pool
 * (for example `kl_watcher_add()`, `kl_thread_pool_create()`). The field `s->ev` remains a supported
 * facet, but new code should PREFER this accessor so it does not depend on the field's name or
 * placement.
 *
 * Ownership: borrowed; the context is owned by @p s, so the caller must not free it or use it after
 * `kl_http_server_free(s)`. Lifetime: valid while @p s is initialized. Mutability: the context is
 * live; drive it through the watcher/timer/thread-pool APIs, not by re-initializing it. NULL:
 * returns NULL when @p s is NULL (deterministic).
 */
KlEventCtx       *kl_http_server_event_ctx(KlHttpServer *s);
const KlEventCtx *kl_http_server_event_ctx_const(const KlHttpServer *s);

/**
 * @brief Bound TCP port of the server's listener.
 *
 * Resolved even when the config requested an ephemeral port (port 0): once the run has started it
 * returns the actual port. Prefer this over reading `s->bound_port` directly.
 *
 * Ownership: none (returns a value). NULL: returns -1 when @p s is NULL (deterministic).
 *
 * Value: 0 from kl_http_server_init until kl_http_server_run has finished starting up (the socket
 * is bound, listening and registered with the loop, a completion loop's accept path is set up, and
 * no startup step is left that can fail), then the bound port. A run that fails to start never
 * publishes a port, so a thread polling for it must also watch the run's result (bound the poll, or
 * stop once kl_http_server_run has returned). A UNIX-socket server
 * reports 0 throughout. A nonzero value says only that startup got that far: it does not say the
 * server is still accepting, since a stop or a drain may have closed the listener since; the value
 * is not reset when that happens or when the run returns.
 *
 * Thread: safe from any thread between kl_http_server_init and kl_http_server_free (not after the
 * free, nor concurrently with either). The run publishes the port with an atomic store and this
 * function reads it with an atomic load, so another thread may poll it until it is nonzero and
 * then connect. That holds for this function only: reading the `bound_port` field directly from
 * another thread while the run starts is a data race.
 */
int kl_http_server_bound_port(const KlHttpServer *s);

/**
 * @brief Optional platform capabilities.
 *
 * A few server helpers below are only meaningful on certain platforms and
 * return -1 (or fail) elsewhere: the peer-credential and systemd socket-
 * activation calls. Rather than relying on a -1 return to discover support,
 * query kl_platform_caps() and gate the calls on the relevant bit; this makes
 * the portability contract explicit and keeps platform assumptions out of
 * application logic.
 */
typedef enum {
    KL_PLATCAP_PEER_CRED          = 1u << 0, /**< kl_http_request_peer_cred / kl_peer_cred_fd yield uid+gid (AF_UNIX; POSIX) */
    KL_PLATCAP_PEER_CRED_PID      = 1u << 1, /**< peer credentials also include the peer pid (Linux SO_PEERCRED / macOS LOCAL_PEERPID) */
    KL_PLATCAP_SYSTEMD_ACTIVATION = 1u << 2  /**< kl_systemd_listen_fd* honor the systemd LISTEN_FDS protocol (Linux/systemd) */
} KlPlatformCap;

/**
 * @brief Bitmask of KlPlatformCap values supported by this build/platform.
 *
 * Resolved by the platform slice (server_plat_*), so it reflects the actual
 * target: e.g. PEER_CRED|PEER_CRED_PID|SYSTEMD_ACTIVATION on Linux, PEER_CRED|
 * PEER_CRED_PID on macOS, 0 on Windows.
 */
unsigned kl_platform_caps(void);

/**
 * @brief Read the peer credentials of a request's connection.
 *
 * Only meaningful for connections accepted on a UNIX-domain socket, and only
 * where KL_PLATCAP_PEER_CRED is set (see kl_platform_caps()). Only a
 * connection served through the built-in platform socket provider is queried:
 * with any other KlHttpServerConfig.sockets provider (lwIP, UEFI, an injected
 * or decorating transport) the handle is not known to be a host descriptor,
 * so this fails closed with -1, even if the provider advertises
 * KL_SOCK_CAP_NATIVE_FD. `out` is left untouched on every -1.
 *
 * @param req  The request (its connection fd is queried).
 * @param out  Receives the peer credentials on success.
 * @return 0 on success, -1 if unavailable (not a UNIX socket, unsupported
 *         platform, a non-built-in socket provider, or the socket has no
 *         peer credentials).
 */
int kl_http_request_peer_cred(const KlHttpRequest *req, KlPeerCred *out);

/**
 * @brief Read peer credentials directly from a connected socket fd.
 *
 * The building block behind kl_http_request_peer_cred / kl_ws_server_peer_cred.
 * Only an AF_UNIX socket has peer credentials: for any other socket (TCP, UDP)
 * this returns -1 and leaves `out` untouched. On macOS the pid is filled via
 * LOCAL_PEERPID (has_pid = 1); Linux uses SO_PEERCRED.
 *
 * Native descriptors only: `fd` must be a host OS socket descriptor. It is
 * queried as one, and this call cannot tell a handle from another socket
 * provider (lwIP, UEFI, an injected transport) from the host descriptor with
 * the same number, so never pass such a handle; the request/WebSocket
 * wrappers above check the provider and refuse it.
 *
 * @param fd   Connected host socket descriptor.
 * @param out  Receives the peer credentials on success.
 * @return 0 on success, -1 if unavailable (not an AF_UNIX socket, unsupported
 *         platform, or no credentials).
 */
int kl_peer_cred_fd(KlSocketHandle fd, KlPeerCred *out);

/**
 * @brief Read the peer's security label (SELinux/AppArmor) of a request's
 *        connection. Linux-only (SO_PEERSEC).
 *
 * @param req     The request.
 * @param buf     Buffer to receive the NUL-terminated label.
 * @param buflen  Size of buf.
 * @return 0 on success, -1 if unavailable (non-Linux, no label, not a
 *         UNIX socket, or a non-built-in socket provider, as for
 *         kl_http_request_peer_cred).
 */
int kl_http_request_peer_label(const KlHttpRequest *req, char *buf, size_t buflen);

/**
 * @brief Format the client's IP address and port for a request.
 *
 * @param req    The request.
 * @param ip     Buffer for the NUL-terminated address ("203.0.113.7" / "2001:db8::1").
 * @param iplen  Size of @p ip (>= INET6_ADDRSTRLEN recommended).
 * @param port   Receives the client port (host byte order); may be NULL.
 * @return 0 on success, -1 if unavailable (e.g. AF_UNIX, use peer credentials).
 */
int kl_http_request_peer_addr(const KlHttpRequest *req, char *ip, size_t iplen,
                         uint16_t *port);

/**
 * @brief Client address for a request as a Keel-neutral KlSockAddr (advanced use).
 *
 * @param req  The request.
 * @return Pointer to the address (owned by the connection), or NULL if
 *         unavailable. Valid until the request completes. Format it with
 *         kl_sockaddr_format(), or read family/port via kl_sockaddr_family/port().
 */
const KlSockAddr *kl_http_request_peer_sockaddr(const KlHttpRequest *req);

/**
 * @brief Extract the verified mTLS client certificate for a request.
 *
 * Server-side mutual TLS: when the client presented a certificate during the
 * handshake, fills @p out with its parsed identity (subject/issuer CN, SANs,
 * SHA-256 fingerprint, validity window) and raw DER.
 *
 * `out->verified` reports whether the certificate passed CA-chain validation.
 * A certificate can be *present* but *unverified* when the server is configured
 * for optional client auth; always check `verified` before trusting the
 * identity. On success, `out->der` points to backend-owned bytes of the
 * connection's TLS session. Its address and contents remain valid and unchanged
 * until the request completes, including across later calls; copy the bytes if
 * you need them longer. If the peer certificate has changed since an earlier
 * successful call in this session, this returns -1.
 *
 * @param req  The request.
 * @param out  Caller-provided struct to populate (zeroed on entry).
 * @return 0 if a certificate was present and @p out filled, -1 otherwise
 *         (plaintext connection, no client certificate, a TLS backend
 *         without client-certificate support, or if the peer certificate has
 *         changed since an earlier successful call in this session).
 */
int kl_http_request_peer_cert(const KlHttpRequest *req, KlPeerCert *out);

/**
 * @brief Return an inherited listening socket fd from socket activation.
 *
 * Implements the systemd LISTEN_FDS protocol: if LISTEN_PID matches this
 * process and LISTEN_FDS >= 1, returns the first passed fd (SD_LISTEN_FDS_START
 * = 3). The relevant environment variables are unset so they are not
 * inherited by children. Pass the result to KlHttpServerConfig.listen_fd.
 *
 * @return The inherited fd (>= 3), or -1 if socket activation is not in use.
 */
int kl_systemd_listen_fd(void);

/**
 * @brief Like kl_systemd_listen_fd(), but also reports how many fds were passed.
 *
 * When socket activation is in use, the passed fds are consecutive starting at
 * SD_LISTEN_FDS_START (3): fd 3, 4, ..., 3 + *count - 1. Returns the first fd
 * (3), or -1 if socket activation is not in use (in which case *count is 0).
 *
 * @param count  Receives the number of passed fds (may be NULL).
 * @return The first inherited fd (3), or -1 if not socket-activated.
 */
int kl_systemd_listen_fds(int *count);

/**
 * @brief Return an inherited fd by its systemd socket name (FileDescriptorName).
 *
 * Matches @p name against the colon-separated LISTEN_FDNAMES list and returns
 * the corresponding fd (SD_LISTEN_FDS_START + index). Like the other
 * kl_systemd_listen_fd* helpers, this consumes (unsets) the LISTEN_* env vars,
 * so call exactly one of them once.
 *
 * @param name  The socket name from the unit's ListenStream=/FileDescriptorName=.
 * @return The matching fd (>= 3), or -1 if not socket-activated / no match.
 */
int kl_systemd_listen_fd_by_name(const char *name);

#ifdef __cplusplus
}
#endif

#endif
