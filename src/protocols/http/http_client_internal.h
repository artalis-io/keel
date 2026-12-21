/*
 * http_client_internal.h: shared internals for the split HTTP/1.1 client TUs
 *
 * The HTTP/1.1 client is split into three translation units
 * so a freestanding *async* client links without dragging in the blocking /
 * hosted sync path (poll()/read()/write()/blocking DNS):
 *
 *   - http_client_common.c - shared by sync + async: CRLF guard, plain/TLS I/O
 *     abstraction, heap request formatting, header helpers, response
 *     decompression, response free.
 *   - http_client_sync.c:   the blocking hosted API only (connect_with_timeout,
 *     recv_response_sync, kl_http_client_request[_s], kl_http_client_request_pooled).
 *   - http_client_async.c:  the event-driven client (Happy Eyeballs, the state
 *     machine, completion connect, kl_http_client_start[_s], kl_http_client_start_pooled).
 *
 * This header is src/-internal (never installed). It carries only the surface
 * that now crosses a TU boundary: the KlHttpClient struct, the streaming
 * decompression wrapper, and declarations for the former-static helpers shared
 * across the split. Keep it minimal.
 */
#ifndef KEEL_HTTP_CLIENT_INTERNAL_H
#define KEEL_HTTP_CLIENT_INTERNAL_H

#include <keel/http_client.h>
#include <keel/http_client_pool.h>
#include <keel/decompress.h>
#include <keel/http1_parser.h>
#include <keel/resolver.h>
#include <keel/connect_op.h>          /* KlConnectOp: outbound-connect state machine (6C) */
#include <keel/connect_op_detail.h>   /* KlConnectOp layout (embedded by value) */
#include <keel/tls.h>
#include <keel/url.h>

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "socket.h"   /* KlSocketProvider / KlSocketHandle / KlSockAddr */

/* ── Proxy constants ─────────────────────────────────────────────── */

#define KL_PROXY_RESPONSE_MAX 4096

/* ── Streaming decompression wrapper (shared: sync + async) ──────────
 * Wraps the user's streaming callbacks so a matching Content-Encoding is
 * transparently inflated before reaching the user. Embedded by value in the
 * sync path and heap-allocated on the async path. */
typedef struct {
    /* User's original callbacks */
    KlHttpClientBodyFn     user_on_body;
    KlHttpClientHeadersFn  user_on_headers;
    void             (*user_on_complete)(void *user_data);
    void              *user_data;

    /* Decompression state */
    KlDecompressStream  ds;
    int                 active;  /* 1 if decompression is active */
    KlDecompressConfig *dcfg;
    size_t              max;     /* bound on decompressed bytes delivered (0 = none) */
    size_t              emitted; /* decompressed bytes delivered so far */
    int                 failed;  /* decompression failed (incl. the final flush): fail the request */

    /* Body backpressure (async client only; all zero = the sync path, which cannot pause).
     * A decoder that supplies KlDecompress.dfeed_stoppable is stopped at the fragment the user
     * paused on and keeps any further output inside itself (`stoppable`): nothing is held here, and
     * the input it did not take stays in pend_in. KlDecompress.dfeed cannot stop part-way through
     * its input (an emit that refuses output fails the stream), so for a decoder without the op a
     * pause is honoured at two bounded levels: compressed input is fed in slices of at most
     * KL_HTTP_CLIENT_DECOMP_SLICE bytes and no further slice is fed once the user paused; output the
     * decoder still produces for the slice in progress is kept in `stash` (capped at
     * KL_HTTP_CLIENT_DECOMP_STASH_MAX) and delivered first on resume. */
    int                 pausable;       /* the user may return KL_HTTP_CLIENT_BODY_PAUSE */
    int                 stoppable;      /* pausable and the decoder supplies dfeed_stoppable */
    int                 paused;         /* the user paused: emit nothing more to the user */
    int                 stop_asked;     /* this dfeed_stoppable call was asked to stop */
    int                 feed_more;      /* a stopped decoder holds work: call it again (even with
                                         * no input) before anything else is fed */
    int                 flush_more;     /* that stop was in the final (flush) call */
    char               *stash;          /* decoded output held back since the pause */
    size_t              stash_len, stash_off, stash_cap;
    const char         *pend_in;        /* compressed body bytes not yet fed: borrowed from the
                                         * client's receive buffer, which it neither refills nor
                                         * moves until kl_internal_http_client_decomp_resume drained this */
    size_t              pend_in_len;
    int                 complete_pending; /* message-complete happened while paused: user
                                           * on_complete deferred to kl_internal_http_client_decomp_resume */
} DecompStreamWrap;

/* Compressed bytes per dfeed call on a pausable wrapper; bounds the output one call can produce. */
#define KL_HTTP_CLIENT_DECOMP_SLICE      512
/* Stash cap (decoders without dfeed_stoppable only): one slice at deflate's maximum ratio (about
 * 1032:1) plus 64 KiB of slack for a decoder that holds a little output back between calls.
 * Exceeding it fails the stream: KL_ERR_PARSE mid-body, KL_ERR_COMPRESS in the final flush. */
#define KL_HTTP_CLIENT_DECOMP_STASH_MAX  ((size_t)KL_HTTP_CLIENT_DECOMP_SLICE * 1032u + 65536u)
/* Largest fragment handed to the user from the stash on resume. */
#define KL_HTTP_CLIENT_DECOMP_FRAG       16384

/* ══════════════════════════════════════════════════════════════════════
 * Async client state machine (http_client_async.c): struct exposed here so the
 * async-only helper build_connect_request (which mutates a KlHttpClient) and the
 * async TU share one definition.
 * ══════════════════════════════════════════════════════════════════════ */

typedef enum {
    KL_HTTP_CLIENT_RESOLVING,
    KL_HTTP_CLIENT_CONNECTING,
    KL_HTTP_CLIENT_PROXY_CONNECTING,   /* sending CONNECT request */
    KL_HTTP_CLIENT_PROXY_HANDSHAKE,    /* reading proxy 200 response */
    KL_HTTP_CLIENT_TLS_HANDSHAKE,
    KL_HTTP_CLIENT_SENDING,
    KL_HTTP_CLIENT_SENDING_STREAM,  /* chunked body from body_read callback */
    KL_HTTP_CLIENT_RECEIVING,
    KL_HTTP_CLIENT_DONE
} KlHttpClientState;

/* One in-flight racing connect socket (Happy Eyeballs). */
typedef struct { KlSocketHandle fd; int active; } KlHttpClientConnectAttempt;

struct KlHttpClient {
    KlSocketHandle     fd;
    KlHttpClientState      state;
    KlEventCtx        *ev_ctx;
    const KlSocketProvider *sockets; /* this client's provider, chosen at start; every kl_sock_* call
                                      * on its handles goes through it. ev_ctx->sockets is only the
                                      * default it was chosen from, and is never written. */
    KlAllocator       *alloc;

    /* Request (heap-copied, owned) */
    char              *request_buf;
    size_t             request_len;
    size_t             request_sent;

    /* Response */
    KlHttpClientResponse   resp;
    KlHttp1ResponseParser  *parser;
    KlError            error;

    /* TLS (NULL if plain HTTP) */
    KlTls             *tls;
    KlTlsConfig       *tls_cfg;
    char               host_buf[KL_HTTP_CLIENT_HOSTNAME_MAX];

    /* Async DNS resolver (NULL = blocking name resolution was used; conn_addrs holds its list) */
    KlResolver        *resolver;
    KlResolveReq      *resolve_req;
    int                owns_resolver;   /* 1 = auto-created, destroy on teardown */
    const char        *resolve_host;    /* host to resolve (borrowed; valid through the request); 6C */
    int                resolve_port;    /* port for the resolve (6C) */
    int                conn_reusable;   /* the response ended exactly at the end of a read, with no
                                         * bytes after it (socket or TLS) and not at end of stream:
                                         * only then may the pool keep the connection */
    int                eof_rule_status_only; /* end of stream: a status line means complete (a HEAD
                                               * request whose parser cannot be told), not finish */
    int                connect_start_failed; /* 6C: resolver->resolve() could not start; the setup
                                              * returns NULL with no user callback (see cli_co_on_done) */

    /* Happy Eyeballs: racing connect over the resolved address list (RFC 8305), driven by the
     * KlConnectOp state machine (6C). Active on every TCP path (conn_racing=1), whether the list
     * came from a resolver or from blocking name resolution; only the UNIX path stays single-fd.
     * The client owns the idx->fd map (conn_attempts) + the idx->addr map (conn_addrs); KlConnectOp
     * owns the cursor / pending / per-attempt-active / terminal-once / detachment state, and the
     * error of an all-fail. The overall request deadline stays CLIENT-owned (it must
     * outlive the connect terminal to bound TLS/send/recv), so it is NOT a KlConnectOp timer. */
    KlConnectOp        connect_op;      /* outbound-connect state machine (async HE path) */
    KlHttpClientConnectAttempt      conn_attempts[KL_RESOLVE_MAX_ADDRS];  /* idx -> racing fd */
    KlResolveResult    conn_addrs;      /* full list, copied from the resolver (idx -> addr) */
    int                conn_racing;     /* 1 = HE attempts in conn_attempts[] */
    int64_t            conn_delay_timer;/* Connection Attempt Delay timer (KlConnectOp-armed) (-1) */
    int64_t            deadline_timer;  /* overall request deadline timer (-1) */
    int64_t            done_timer;      /* error completion deferred out of the connect op (-1) */
    int                done_deferred;   /* the deferred completion is running: do not defer again */
    int                timeout_ms;      /* overall deadline (0 = none) */
    int                connect_delay_ms;/* Connection Attempt Delay */

    /* Completion callback */
    KlHttpClientDoneFn     on_done;
    void              *user_data;

    /* Request streaming (chunked body send) */
    KlHttpClientReadFn     body_read;
    void              *stream_user_data;
    char               chunk_buf[KL_HTTP_CLIENT_CHUNK_BUF_SIZE];
    size_t             chunk_len;    /* bytes in chunk_buf to send */
    size_t             chunk_sent;   /* bytes of chunk_buf already sent */
    int                chunk_phase;  /* 0=read, 1=send hdr, 2=send data, 3=send crlf, 4=eof */
    char               chunk_hdr[KL_HTTP_CLIENT_CHUNK_HDR_SIZE];
    size_t             chunk_hdr_len;
    size_t             chunk_hdr_sent;

    /* Pool integration (NULL = legacy close-on-complete) */
    KlHttpClientPool      *pool;
    KlHttpClientPoolConn   pool_conn;
    int                pool_port;
    int                pool_is_tls;

    /* Response-body backpressure (streaming clients). The parser reads from rbuf, which outlives
     * one receive so a pause can leave its unparsed rest there: rbuf[rbuf_off..rbuf_len). While
     * paused the watcher is removed (the connection is not read, so TCP flow control holds the peer
     * back) and nothing is delivered; kl_http_client_resume schedules resume_timer, whose
     * continuation drains the decompressor, then the parser residual, then reads again. */
    KlHttpClientBodyFn  user_on_body;      /* the caller's callbacks, reached through trampolines */
    KlHttpClientHeadersFn user_on_headers;
    void              (*user_on_complete)(void *user_data);
    char               *rbuf;              /* KL_HTTP_CLIENT_RECV_BUF_SIZE bytes (streaming only) */
    size_t              rbuf_off, rbuf_len;
    int                 paused;            /* body delivery paused by the caller */
    int                 parse_pending;     /* parse rbuf (even zero bytes) before reading again */
    int                 complete_pending;  /* response complete; success waits for the resume */
    int                 watch_parked;      /* the watcher was removed for the pause */
    int                 in_delivery;       /* a streaming callback is on the stack */
    int                 resume_req;        /* resume called from the callback that then paused */
    int64_t             resume_timer;      /* scheduled continuation (-1) */
    int64_t             recv_timer;        /* receive continuation after a spent read budget (-1) */

    /* Response decompression */
    KlDecompressConfig *decompress_cfg;
    DecompStreamWrap   *decomp_wrap;     /* heap-allocated for streaming */
    size_t              max_resp;        /* max_response_size: also bounds a decompressed body */

    /* Proxy state */
    int             is_proxied;     /* connected via proxy */
    int             is_tunnel;      /* CONNECT tunnel (HTTPS through proxy) */
    char           *connect_buf;    /* CONNECT request buffer (heap) */
    size_t          connect_len;
    size_t          connect_sent;
    char           *proxy_recv;     /* CONNECT response buffer (heap) */
    size_t          proxy_recv_len;
    const char     *proxy_auth;     /* borrowed from config */
    uint16_t        target_port;    /* original target port for CONNECT */
};

/* ══════════════════════════════════════════════════════════════════════
 * Shared helpers (http_client_common.c): used by both sync + async TUs.
 * ══════════════════════════════════════════════════════════════════════ */

/* CRLF injection guard: 1 if s[0..len) contains CR or LF. */
int kl_internal_http_client_has_crlf(const char *s, size_t len);

/* Write url's authority as a Host header value or absolute-form needs it (RFC 9110 7.2): the host,
 * bracketed when it is an IPv6 literal, then ":port" unless the port is the scheme's default.
 * Returns the length written (NUL-terminated), or -1 if it does not fit. */
int kl_internal_http_client_authority(const KlUrl *url, char *out, size_t cap);

/* Plain-or-TLS I/O abstraction over the socket provider. Returns kl_ssize_t
 * (pointer-width, freestanding) so the async client's I/O locals stay errno-free. */
/* Provider-aware pool access for the clients (http_client_pool.c). A pooled connection keeps the
 * provider it was made through: it is closed through it, and acquired only by a request on the same
 * provider. The public acquire/release/discard use the pool ctx's provider. */
int  kl_internal_http_client_pool_acquire_sp(KlHttpClientPool *pool, const KlSocketProvider *sp,
                                    const char *host, int port, const KlTlsConfig *tls,
                                    const char *proxy_host, int proxy_port,
                                    KlHttpClientPoolConn *conn);
int  kl_internal_http_client_pool_release_sp(KlHttpClientPool *pool, const KlSocketProvider *sp,
                                    KlHttpClientPoolConn *conn, const char *host, int port,
                                    const KlTlsConfig *tls, const char *proxy_host, int proxy_port);
void kl_internal_http_client_pool_discard_sp(const KlSocketProvider *sp, KlHttpClientPoolConn *conn);

kl_ssize_t kl_internal_http_client_io_write(const KlSocketProvider *p, KlSocketHandle fd,
                              KlTls *tls, const void *buf, size_t len);
kl_ssize_t kl_internal_http_client_io_read(const KlSocketProvider *p, KlSocketHandle fd,
                             KlTls *tls, void *buf, size_t len);

/* Heap request formatting (buffered + chunked-headers-only forms). */
char *kl_internal_http_client_build_request(KlAllocator *alloc,
                              const char *method, const KlUrl *url,
                              const KlHttpClientHeader *headers, int num_headers,
                              const char *body, size_t body_len,
                              size_t *out_len, int keep_alive,
                              const char *absolute_url);
/* headers + "Proxy-Authorization: <auth>" for a plain-HTTP request through a proxy; see
 * http_client_common.c. */
const KlHttpClientHeader *kl_internal_http_client_with_proxy_auth(KlAllocator *alloc,
                                                         const KlHttpClientHeader *headers,
                                                         int num_headers, const char *auth,
                                                         KlHttpClientHeader **owned, int *out_n);

char *kl_internal_http_client_build_request_headers_only(KlAllocator *alloc,
                                           const char *method, const KlUrl *url,
                                           const KlHttpClientHeader *headers,
                                           int num_headers, size_t *out_len,
                                           int keep_alive,
                                           const char *absolute_url);

/* Response header helpers. */
const char *kl_internal_http_client_find_header_value(const KlHttpClientResponse *resp,
                                        const char *name);
void kl_internal_http_client_remove_header(KlHttpClientResponse *resp, const char *name);

/* 1 if the response's Connection header carries the "close" token. */
int kl_internal_http_client_server_wants_close(const KlHttpClientResponse *resp);

/* Post-process a buffered response: inflate the body if Content-Encoding matches the decompressor.
 * Returns 0 on success / no-op, -1 if decompression failed, -2 if the decompressed body exceeds
 * max (0 = no bound). */
int kl_internal_http_client_decompress_response_body(KlHttpClientResponse *resp,
                                            KlDecompressConfig *dcfg, size_t max);

/* Streaming decompression wrapper callbacks (installed on the response parser
 * so a matching Content-Encoding is inflated transparently). */
int  kl_internal_http_client_decomp_on_body(const char *data, size_t len, void *user_data);
int  kl_internal_http_client_decomp_on_headers(int status, const KlHttpClientHeader *headers,
                                 int num_headers, void *user_data);
void kl_internal_http_client_decomp_on_complete(void *user_data);
/* Continue a paused wrapper: deliver the stash, feed the pending compressed input, then run a
 * deferred user on_complete. Returns 0 when all of that is done, 1 if the user paused again, -1 on a
 * decode failure (w->failed set) or a user abort. */
int  kl_internal_http_client_decomp_resume(DecompStreamWrap *w);
/* Release what a wrapper owns (decoder session, stash); the struct itself stays. */
void kl_internal_http_client_decomp_release(DecompStreamWrap *w);

#endif /* KEEL_HTTP_CLIENT_INTERNAL_H */
