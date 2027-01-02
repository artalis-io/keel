/*
 * http_conn_internal.h: INTERNAL. The concrete KlHttpConn layout + the server/driver connection core.
 *
 * KlHttpConn is opaque on the public surface (a forward-declared, pool-owned borrowed handle in
 * <keel/http_connection.h>). Its concrete struct, its state enum and internal constants, the pool
 * management functions, and the readiness/completion driver entry points all live here. Include this
 * ONLY from HTTP-family implementation TUs (src/protocols/http, http2, websocket) and explicitly
 * justified white-box tests. Substrate and integrations must NOT include it: a completion backend
 * carries a KlStream pointer or a tagged pointer and never holds or dereferences a KlHttpConn.
 *
 * The model-blind protocol core below (dispatch_request/run_post_body/ingest_body/send_complete) is a
 * thin set of non-static handles onto http_connection.c's static helpers, so the completion driver can
 * reuse the core without the readiness transport wrapper and without the completion concept leaking
 * back into http_connection.c. See docs/archive/phases/phase8_iocp_design.md.
 */
#ifndef KEEL_SRC_HTTP_CONN_INTERNAL_H
#define KEEL_SRC_HTTP_CONN_INTERNAL_H

#include <keel/http_connection.h>   /* KlHttpConn forward decl + KlHttpConnPool shell + public accessors */
#include <keel/allocator.h>
#include <keel/handle.h>
#include <keel/http1_chunked.h>
#include <keel/file_io.h>
#include <keel/http_request.h>
#include <keel/http_response.h>
#include <keel/http1_parser.h>
#include <keel/http_router.h>
#include <keel/sockaddr.h>
#include <keel/drain.h>
#include <keel/stream.h>
#include <keel/stream_detail.h>   /* struct KlStream layout: KlHttpConn embeds it by value */
#include <keel/listener.h>        /* KlSlotLease */
#include <keel/http_server.h>     /* KlHttpAccessLogFn, KlHttpAccessOutcome */
#include <stddef.h>
#include <stdint.h>

/* Default read buffer size (bytes). Internal. */
#define KL_HTTP_CONN_READ_BUF_SIZE 8192

/* peer_source values (internal; callers use kl_http_conn_peer_addr()). */
/* KlHttpConn.hup_state (async.c). */
#define KL_HUP_NONE     0
#define KL_HUP_WATCHED  1
#define KL_HUP_SWEPT    2
#define KL_HUP_FIN_KEPT 3
#define KL_HUP_SWEEP_HIT 4   /* swept, and this tick's probe saw a hang-up: about to be cancelled */

#define KL_HTTP_PEER_SOCKET 0   /* Address came from the accepted socket */
#define KL_HTTP_PEER_PROXY  1   /* Address came from a trusted PROXY header */

typedef struct KlTls KlTls;
typedef struct KlWsServerConn KlWsServerConn;
typedef struct KlHttp2ServerConn KlHttp2ServerConn;
typedef struct KlHttp2ServerConfig KlHttp2ServerConfig;

typedef enum {
/* INVARIANT for every consumer of a state RETURNED by one of the kl_http_conn_* drivers: dispatch
 * it semantically. Do not collapse it into a two-way "the one state I expect, else close" test.
 * This enum grows, and such a test silently mis-handles each new member: DRAINING was added in #278
 * and four completion-axis sites treating "not READING" as "close now" closed connections on top of
 * unread request bytes (#270), destroying responses that had already been written. A fifth left the
 * connection registered for nothing at all. Either switch over the states, or route anything the
 * site does not specifically handle to a shared dispatcher (comp_after_state /
 * comp_after_send_complete on the completion axis, the `transition:` block on the readiness axis)
 * rather than to a close. */
    KL_HTTP_CONN_PROXY_HEADER,    /* Reading a PROXY protocol header (pre-TLS) */
    KL_HTTP_CONN_TLS_HANDSHAKE,   /* TLS handshake in progress */
    KL_HTTP_CONN_READING,         /* Reading request headers */
    KL_HTTP_CONN_READING_BODY,    /* Reading request body */
    KL_HTTP_CONN_PROCESSING,      /* Processing request */
    KL_HTTP_CONN_SENDING,         /* Sending response */
    KL_HTTP_CONN_WEBSOCKET,       /* WebSocket connection (upgraded) */
    KL_HTTP_CONN_HTTP2,           /* HTTP/2 connection (upgraded) */
    KL_HTTP_CONN_SUSPENDED,       /* Suspended for async operation */
    KL_HTTP_CONN_DRAINING,        /* Final response flushed; draining the unread request body
                                   * before close so the peer is not RST'd (see #278). */
    KL_HTTP_CONN_CLOSED           /* Connection closed */
} KlHttpConnState;

struct KlHttpConn {
    KlStream stream;            /* Raw-transport subset (fd, alloc, ctx, peer_addr, read_buf/len/cap) */

    KlHttpConnState state;

    uint8_t peer_source;        /* KL_HTTP_PEER_SOCKET | KL_HTTP_PEER_PROXY */

    size_t max_header_size;     /* Max header size (from KlHttpServerConfig) */

    KlHttpRequest req;
    /* Header bytes at the front of read_buf already fed to the (stateful) request parser in the
     * current header phase. The parser keeps its place between calls, so each call is given only
     * read_buf[hdr_parsed .. read_len). Zeroed wherever the parser is reset. */
    size_t hdr_parsed;
    KlHttpResponse res;
    KlHttp1Parser *parser;

    size_t hdr_sent;

    KlHttpRoute *route;
    KlHttpParam params[KL_HTTP_ROUTER_MAX_PARAMS];
    int num_params;
    char    *head_copy;        /* the request line + headers, kept while the body reuses read_buf */
    size_t   head_copy_len;
    int route_result;
    uint64_t post_mw_matched;   /* post-body middleware matched at header time (request line intact) */

    uint64_t last_active_ms;
    uint64_t request_start_ms;
    uint64_t body_start_ms;
    /* Header deadline: when the current request's head began (0 = none pending). The first request's
     * is the accept (kl_internal_http_conn_acquire), so it spans the TLS handshake and a PROXY header; a
     * keep-alive request's is the arrival of its first bytes (kl_internal_http_conn_note_head_bytes, or
     * kl_internal_http_conn_parse_headers for bytes already buffered). Cleared once the head is parsed and by
     * the keep-alive reset; checked by the timeout sweep against header_timeout_ms before dispatch. */
    uint64_t hdr_start_ms;
    /* Request-body framing progress. The post-rejection drain terminates on FRAMING COMPLETION, not
     * on a byte count: for chunked, wire bytes and decoded bytes differ, so only the decoder knows
     * when the request is actually finished (terminal chunk, trailers, or a malformed chunk). The
     * byte figures are an optimization for Content-Length, where remaining is knowable, so the drain
     * does not sit out its deadline waiting for bytes the client already finished sending. */
    int      request_body_complete;
    /* Bytes past the end of this request arrived with it (a pipelined request), in read_buf, which
     * the next request's read would start over. Pipelining is not supported: the connection is not
     * reused (the response says Connection: close where its head is still to be sent), and it ends
     * through the bounded drain rather than a close that could reset the response away. */
    int      request_overrun;
    /* A rejected request (413, 408, ...) whose streamed answer is still being sent: the request body
     * keeps being read and discarded meanwhile, within the drain's bounds (drain_budget and
     * drain_deadline_ms, set when it started), so a client that uploads before it reads is not left
     * blocked with the answer stuck behind it. reject_input_done: the client finished sending (EOF),
     * or the deadline passed with nothing more to read: stop reading. */
    int      reject_discard;
    int      reject_input_done;
    int      reject_input_eof;     /* ... because the client finished sending (EOF) */
    /* DRAINING after a rejected request's streamed answer: the answer may still be queued in the
     * kernel, and a close over unread input is a reset that drops it (and that a Windows client
     * answers by discarding what it has received). So the drain discards up to a cap and then, past
     * it, stops reading (answer_linger_stopped) and waits for the client's hang-up or the deadline
     * instead of closing. */
    int      answer_linger;
    int      answer_linger_stopped;
    uint64_t drain_discarded;      /* bytes the drain and the answer's discard read and dropped */
    int      comp_recv_posted;          /* completion: a recv is posted (a paused body read has none) */
    int      comp_in_body_drive;        /* completion: the body core is consuming read_buf right now */
    int      body_cut;                  /* this request's body ended in an error, cut short
                                         * (kl_internal_http_conn_body_cut) or refused as it was read
                                         * (conn_body_error): its reader had its one on_error; body
                                         * processing has ended: kl_http_request_await_body is
                                         * refused for the rest of the request (request_handling_conn) */
    int      body_error_status;         /* the status the server answers a body refused as it was
                                         * read with where no suspension is involved (413, or 500
                                         * for a head copy that failed; 0 for a cut or a lost
                                         * connection): kl_internal_http_conn_answer_refused_body */
    int      await_refused;             /* an op's on_resume asked for the body
                                         * (kl_http_request_await_body) and was refused because the
                                         * body ended in an error (body_cut). Cleared when each
                                         * on_resume starts and with the request's body state; read
                                         * only by kl_internal_http_conn_answer_refused_body. It records
                                         * that refused ask, nothing about who built the response */
    int      keepalive_ended;           /* kl_http_request_end_keepalive was accepted for this
                                         * request: the connection is not reused after it, and
                                         * neither upgrade (WebSocket, h2c) is taken. Monotone for
                                         * the request; cleared with the request's body state */
    int      drain_framing_usable;     /* DRAINING: the chunked decoder can still report completion;
                                        * cleared on decoder error, after which only the bounds apply */
    int      drain_unframed;           /* the rejection came before the head was parsed (431, a 408
                                        * mid-head): no framing is known, so the drain has no
                                        * completion signal and only peer EOF and the bounds end it */
    uint64_t request_body_received;    /* body bytes accounted so far */
    /* Body bytes no reader callback has had, kept at read_buf[0] in order: read with the headers
     * while a streaming-async handler that suspended at dispatch waits on its op, the rest of a
     * feed a reader callback stopped (it suspended, answered, closed or paused the read), or input
     * received while the read was paused. Fed to the body core before anything more is read: when
     * the connection resumes into READING_BODY, or the read is un-paused (kl_internal_http_conn_resume_body).
     * 0 = none. */
    size_t   body_kept;
    /* The body's framing ended (request_body_complete) while body delivery was stopped (a reader
     * callback suspended, answered or paused): the reader's on_complete is owed, and delivered once
     * by kl_internal_http_conn_resume_body, after any kept bytes. A body cut short while it is owed gets
     * on_error instead (kl_internal_http_conn_body_cut); a release drops it (the reader gets its destroy). */
    int      body_complete_owed;
    uint64_t drain_deadline_ms;   /* DRAINING: absolute deadline (0 = not draining) */
    uint32_t drain_window_ms;     /* DRAINING: its time bound, counted from when its output is out
                                   * (kl_internal_http_conn_drain_restart) */
    size_t   drain_budget;        /* DRAINING: remaining byte budget */
    size_t   reject_drain_max_bytes;   /* per-conn copy of the server config */
    uint32_t reject_drain_timeout_ms;
    uint32_t answer_linger_ms;          /* per-conn copy of read_timeout_ms (the drain after a
                                           rejected request's streamed answer) */
    KlHttp1ChunkedDecoder chunked_dec;

    KlTls *tls;
    int tls_shutdown_sent;      /* close_notify attempted by a drain, before its half-close (the
                                 * release does not repeat it); delivered unless abandoned. Also
                                 * set, with abandoned, when a write on the session failed
                                 * (kl_internal_http_conn_tls_failed): then it was never attempted */
    int tls_shutdown_abandoned; /* ... but not delivered: the engine refused it for good or
                                 * returned KL_TLS_ERROR, or a write failed before it and it was
                                 * never attempted; the FIN went without it (never a clean TLS
                                 * shutdown). The shipped OpenSSL and mbedTLS adapters map a
                                 * shutdown error on a working session to KL_TLS_OK, so with them
                                 * this records a refusal given up on or a failed session. */
    int tls_shutdown_pending;   /* readiness: close_notify refused by a full socket; the half-close
                                 * waits for it (kl_internal_http_conn_drain_on_writable) */
    int tls_shutdown_tries;     /* writable events that close_notify was refused on (capped) */
    int tls_failed;             /* a write on the session failed (kl_internal_http_conn_tls_failed): no
                                 * further TLS I/O, read or write, by the core; cleared at release */
    int tls_want;               /* KL_EVENT_READ or KL_EVENT_WRITE during handshake */
    char *comp_cipher;          /* Completion-mode TLS ciphertext scratch (driver-owned) */
    size_t comp_cipher_cap;
    /* Completion-mode output queue (completion_http_server.c): every TLS ciphertext byte, and every
     * plaintext byte written through conn_write or a streamed response, leaves through it, in order,
     * as at most one overlapped send at a time, so the loop never blocks on a slow reader. The tail
     * holds bytes not yet posted; the counters are cumulative. */
    int            comp_driven;            /* driven by a completion loop (set at accept) */
    uint64_t       comp_progress_seen;     /* stream.send_progress at the last idle sweep */
    unsigned char *comp_tlsq;              /* output waiting to be posted */
    size_t         comp_tlsq_len, comp_tlsq_cap;
    size_t         comp_tlsq_head;         /* start of the posted (in flight) or unposted bytes */
    unsigned char *comp_tlsq_old;          /* the previous buffer, kept while its bytes are in flight */
    size_t         comp_tlsq_old_cap;
    int            comp_tlsq_inflight;     /* a queue send is posted */
    size_t         comp_tlsq_inflight_len;
    uint64_t       comp_tlsq_appended, comp_tlsq_sent;
    uint64_t       comp_tlsq_resp_mark;    /* the response is fully out once this many bytes are sent */
    int            comp_tlsq_resp_pending;
    int            comp_tls_control_pending; /* a zero read paused its output drain at the queue bound */
    size_t         comp_tls_control_input;   /* last real receive size, for drain short-input accounting */
    int            comp_tlsq_then_recv;    /* post the next recv once the queue drains (h2 backpressure) */
    int            comp_tlsq_then_shutwr;  /* half-close once the queue drains (the rejection drain) */
    int            comp_tlsq_then_close;   /* close once the queue drains */
    int            comp_tlsq_then_send;    /* post the plaintext response once the queue drains */
    int            comp_stream_flushing;   /* the driver is moving a streamed response onto the queue */
    unsigned       comp_ws_refused;        /* WebSocket writes refused at the queue bound (only grows) */
    int            comp_ops;               /* completion: posted recv/send ops not yet completed */
    int            comp_closing;           /* released with ops outstanding: the last completion releases */
    int            comp_edge_fired;        /* its writable edge fired in the current kl_internal_http_comp_stream_edges pass */
    unsigned       comp_gen;               /* bumped at every release (a caller can tell it was released; the
                                            * readiness dispatch drops a batched event of a released conn) */
    int            comp_tls_driving;       /* comp_tls_drive is running for this connection */
    int            comp_tls_redrive;       /* asked to drive again while it ran: the running drive loops */
    int            comp_drive_head;        /* the running comp_tls_drive call has dispatched a request head */
    /* Dispatch carry (http_server_core.c; docs/architecture/dispatch_carry.md). carry_due: the
     * connection may hold input (in its TLS engine, or body bytes kept across a suspension) that no
     * socket readiness and no posted receive will report; the carry pass drives it once it is
     * drivable. Written only by kl_internal_http_conn_carry_mark / kl_internal_http_conn_carry_clear, which keep the
     * server's carry_due_count with it. carry_fired: not eligible again in the current carry pass (it
     * was carried in it, or resumed during it); cleared for every slot at each pass's start, and when
     * the slot is acquired (kl_internal_http_conn_acquire). */
    int            carry_due;
    int            carry_fired;
    /* The loop iteration in which a resume entry point last reached this connection (the server's
     * carry_iter then; 0 = none). Input the connection receives in that same iteration is left to the
     * next iteration's carry pass: a read event is turned into a mark (carry_read), and on a
     * completion loop no receive is posted for it. carry_read: the carry drive reads the socket even
     * with nothing held in the engine (the read event it stands for was not acted on). */
    uint64_t       carry_resume_iter;
    int            carry_read;

    KlWsServerConn *ws;

    KlHttp2ServerConn *h2;
    KlHttp2ServerConfig *h2_config;
    KlHttpRouter *router;
    size_t max_body_size;
    size_t stream_capacity;   /* KlHttpServerConfig.stream_capacity, copied to each response */

    struct KlAsyncOp *async_op;   /* the pending suspension's op, NULL when not suspended */
    /* The pending suspension's identity (KlAsyncToken.gen), meaningful only while async_op is set.
     * KEEL-owned, so a token is checked against it without reading the caller's op. */
    uint64_t async_gen;
    uint32_t pool_slot;           /* this connection's index in its pool (KlAsyncToken.slot) */
    uint64_t suspend_start_ms;
    /* Hang-up observation while suspended (async.c): set by kl_async_suspend, cleared when the op is
     * retired. KL_HUP_NONE: nothing watched; KL_HUP_WATCHED: a KL_EVENT_HANGUP watcher is registered on
     * the fd; KL_HUP_SWEPT: the server's sweep peeks it (no KL_EVENT_CAP_HANGUP); KL_HUP_FIN_KEPT: a FIN
     * was seen under RESET_ONLY and the op runs on. */
    int hup_state;
    /* Readiness: 1 while the suspended connection's fd is also watched for writability, because its
     * streamed response has output waiting in the drain (async.c). The same watcher as the hang-up
     * watch, so it goes with it when the op retires. */
    int stream_write_watched;
    struct KlHttpServer *hup_server;   /* the server that owns the watch or the sweep entry */
    /* The owning server's draining flag (read atomically): a drain ends keep-alive, so a response
     * started while it is set says Connection: close. NULL for a connection with no server. */
    const int *server_draining;
    /* 1 once a request on this connection has been answered and it waits for the next (a keep-alive
     * reset); 0 for a connection accepted but not yet sent a request. A drain closes only the first. */
    int served_request;
    /* Frames on the stack that drive this connection (the route handler, a body reader's on_data,
     * kl_async_complete's on_resume). An op ended inside one is left to that frame to drive or close,
     * so the connection is never driven or released twice. Entered and left only through
     * kl_http_conn_frame_enter / kl_http_conn_frame_leave. */
    int dispatch_depth;
    /* This server's innermost driving frame, on the pool's first slot only (frame_anchor of every
     * slot points there): the connection of this server whose frame was entered last and not yet
     * left, on whichever thread holds the server's execution context. Not the authority (that is the
     * calling thread's kl_internal_http_frame_innermost); it is what kl_http_server_exec_transfer_in installs
     * on a thread the loop hands its execution context to. */
    struct KlHttpConn *frame_top;
    struct KlHttpConn *frame_anchor;   /* the pool's first slot (frame_top); NULL outside a pool */

    KlFileIO *file_io;
    int file_io_phase;
    size_t file_io_len;
    size_t file_io_sent;

    KlHttpAccessLogFn access_log;
    void *access_log_data;
    /* 1 once the current response's access-log entry is decided (written, or the callback is NULL):
     * every response is logged at most once, whichever ending comes first (the send completing or
     * failing, the release, kl_http_server_free), and the completion driver's second release finds
     * it set. Cleared where the response is initialised for a request (conn_init_response). */
    int access_logged;

    KlSlotLease slot_lease;     /* Admission credit handed off by KlListener at accept (step 6B) */

    struct KlHttpConn *next_free;   /* Free list linkage */
};

/* Pool management (server-internal) -------------------------------------------------------------- */

/* Initialize a pre-allocated connection pool. Returns 0 on success, -1 on failure. */
int     kl_internal_http_conn_pool_init(KlHttpConnPool *pool, int capacity, KlAllocator *alloc);

/* Reserve one admission credit before posting/arming an accept (step 6B). Returns 1 (taken), 0 (none
 * -> listener backpressure), -1 on NULL pool. */
int     kl_internal_http_conn_pool_reserve(KlHttpConnPool *pool);

/* Return one admission credit to the pool (capped at capacity). No-op on NULL pool. */
void    kl_internal_http_conn_pool_return_credit(KlHttpConnPool *pool);

/* Acquire a connection slot from the pool. Returns NULL if full. */
KlHttpConn *kl_internal_http_conn_acquire(KlHttpConnPool *pool, KlSocketHandle fd);

/* Release a connection back to the pool (closes fd). */
void    kl_internal_http_conn_release(KlHttpConnPool *pool, KlHttpConn *c);

/* End every slot's WebSocket / HTTP-2 session, firing their terminal callbacks; marks every slot
 * closing first. Idempotent. kl_http_server_free runs it before the event context is freed. */
void    kl_internal_http_conn_pool_end_sessions(KlHttpConnPool *pool);

/* The access log of a response that ends with its connection: FAILED for a committed response not
 * logged yet (KL_HTTP_ACCESS_COMPLETED when it was in fact transmitted in full), nothing for an
 * uncommitted one or an upgraded (WebSocket, HTTP/2) connection. Called on the first release
 * (kl_internal_http_server_conn_release) and from kl_internal_http_conn_pool_end_sessions, while the request, its
 * head copy and read_buf are still allocated. Idempotent (access_logged). */
void    kl_internal_http_conn_log_ended(KlHttpConn *c);

/* Free all pool resources (ends any session still open first). */
void    kl_internal_http_conn_pool_free(KlHttpConnPool *pool);

/* Readiness/completion driver entry points (server-internal) ------------------------------------- */

/* Process TLS handshake on a connection. Returns the new connection state. */
KlHttpConnState kl_internal_http_conn_on_handshake(KlHttpConn *c);

/* Read/parse a PROXY protocol header (readiness path): receives the header's bytes into read_buf as they
 * arrive, leaving what follows it on the socket. 1 = done, 0 = need more, -1 = close. */
int kl_internal_http_conn_read_proxy_header(KlHttpConn *c);

/* Ingest a PROXY header from bytes already in read_buf (completion path). Header bytes to consume
 * (0 = not a PROXY header), -1 = malformed/close, -2 = need more. */
int kl_internal_http_conn_ingest_proxy(KlHttpConn *c, size_t len);

/* Process readable data on a connection (parse headers/body, invoke handler). Returns the new state. */
KlHttpConnState kl_internal_http_conn_on_readable(KlHttpConn *c, KlHttpRouter *router);

/* Process a writable event (send response data). Returns the new state. */
KlHttpConnState kl_internal_http_conn_on_writable(KlHttpConn *c);

/* Handle async file I/O completion (called from the server tick loop). Returns the new state. */
KlHttpConnState kl_internal_http_conn_on_file_complete(KlHttpConn *c, kl_ssize_t result, int zero_copy);

/* Model-blind protocol core (shared by readiness + completion) ----------------------------------- */

/* Headers fully parsed in read_buf: null-terminate, run pre-body path, set up the body reader, and
 * dispatch. `leftover`/`leftover_len` is any body-bytes tail in the same buffer. Returns the next state. */
/* Parse the request headers accumulated in read_buf, feeding the parser only the bytes it has not
 * seen (see hdr_parsed). Both event models call this after appending a read; it is the one place the
 * header parser runs. On KL_HTTP1_PARSE_HEADERS_OK, *rest / *rest_len are the bytes after the header
 * block (the start of the body, if any). */
KlHttp1ParseResult kl_internal_http_conn_parse_headers(KlHttpConn *c, const char **rest, size_t *rest_len);
/* Bytes arrived on a READING connection (any transport, before decryption): start the header
 * deadline of the request they begin, if it has not started. Ciphertext counts here, so a dripped
 * record is bounded by the deadline; it does not make the connection busy (kl_internal_http_conn_idle reads
 * the plaintext in read_buf). */
void kl_internal_http_conn_note_head_bytes(KlHttpConn *c, uint64_t now);
/* 1 if the connection is idle: READING with no plaintext of a request received since the accept or
 * the previous response's completion (nothing in read_buf but the one empty line RFC 9112 2.2 lets
 * a client send before a request-line, no plaintext pending in the TLS engine, no input held for the
 * carry pass). Transport bytes alone (a TLS handshake or non-application record, ciphertext of a
 * record not yet complete, PROXY metadata) do not make it busy. Nothing is outstanding, so nothing
 * is owed: its read timeout (or header deadline) and a graceful drain close it without a response.
 * A byte of a request in plaintext makes it not idle, and its timeout is a request timing out
 * (408). */
int kl_internal_http_conn_idle(const KlHttpConn *c);

KlHttpConnState kl_internal_http_conn_dispatch_request(KlHttpConn *c, KlHttpRouter *router,
                                     const char *leftover, size_t leftover_len);

/* Body fully consumed: run post-body middleware and the handler. Returns the next state. */
KlHttpConnState kl_internal_http_conn_run_post_body(KlHttpConn *c, KlHttpRouter *router);

/* Feed `nread` freshly-received request-body bytes (in read_buf[0..nread]) to the chunked decoder /
 * body reader. Returns the next state (KL_HTTP_CONN_READING_BODY = need more). */
KlHttpConnState kl_internal_http_conn_ingest_body(KlHttpConn *c, size_t nread);

/* The request's body has ended: all of it was read, or the request has none (no Content-Length and
 * not chunked). Whatever the client sends next is not this request's. */
static inline int kl_http_conn_body_done(const KlHttpConn *c) {
    return c->request_body_complete || (!c->req.chunked && c->req.content_length == 0);
}

/* Completion: a plaintext receive of `n` bytes (the last n of read_buf[0..read_len]) completed while
 * the connection reads neither a head nor its body (suspended, or sending): never parsed. Keep-alive
 * ends. Bytes of a body that is not over are kept for a resume that awaits it (body_kept); anything
 * else is accounted as an overrun. */
void kl_internal_http_conn_stray_input(KlHttpConn *c, size_t n);

/* kl_http_request_end_keepalive's effect, once the caller is accepted: the request's response is
 * the connection's last (req.keep_alive 0; while the head is uncommitted, res.keep_alive 0 and the
 * Connection: close notice), and neither upgrade is taken for the request (keepalive_ended). */
void kl_internal_http_conn_end_keepalive_request(KlHttpConn *c);

/* A write on the connection's TLS session failed: tls->write returned an error (-1, KL_TLS_ERROR),
 * terminal for the session by the KlTls contract, or a WANT_WRITE spin was given up with a record
 * possibly left partly out. The core does no further TLS I/O on the session (tls_failed): conn_write
 * refuses (a WebSocket close frame, an HTTP/2 GOAWAY, a rejection answer), a completion loop's
 * encryption refuses, a drain or linger is not entered (it would read the session), and close_notify
 * is recorded as never sent (tls_shutdown_sent and tls_shutdown_abandoned set, nothing pending), so
 * neither a drain's half-close, its writable retry, the release nor the pool's teardown calls
 * tls->shutdown on it. The session is still reset and destroyed and the socket closed as usual.
 * Only stores; idempotent. */
void kl_internal_http_conn_tls_failed(KlHttpConn *c);

/* READING_BODY, but no input may be read for the body: it is paused (kl_http_request_pause_body), or
 * it is over and the connection only waits for the application's answer. What the client sends
 * next is then not this request's: the pipelined request stays where it is (the socket, the TLS
 * engine) until the answer is out, as it does while a connection is suspended. Readiness registers no
 * interest, completion posts no receive, and the idle and body deadlines bound the wait on both. */
static inline int kl_http_conn_body_read_stopped(const KlHttpConn *c) {
    return c->stream.read_paused || kl_http_conn_body_done(c);
}

/* The innermost driving frame on the calling thread's stack, whatever server it belongs to: the
 * authority kl_http_conn_in_driving_frame reads. Per thread, so a frame of another server's
 * connection entered on top of a frame of this one takes the authority over as well. A thread the
 * loop hands its execution context to gets the loop's (kl_http_server_exec_transfer_in). A
 * freestanding build is single-threaded: a plain static. */
#if defined(KEEL_FREESTANDING)
#define KL_HTTP_THREAD_LOCAL
#elif defined(_MSC_VER)
#define KL_HTTP_THREAD_LOCAL __declspec(thread)
#else
#define KL_HTTP_THREAD_LOCAL _Thread_local
#endif
extern KL_HTTP_THREAD_LOCAL struct KlHttpConn *kl_internal_http_frame_innermost;

/* What a frame entry replaced: the thread's innermost frame and the server's published one. */
typedef struct KlHttpFrame {
    struct KlHttpConn *outer;       /* kl_internal_http_frame_innermost before */
    struct KlHttpConn *outer_pub;   /* the pool's frame_top before */
} KlHttpFrame;

/* Enter / leave a frame that drives @p c (its route handler, a body reader's callback, an op's
 * on_resume): the connection's depth, the calling thread's innermost frame, and the server's
 * published innermost frame, each restored on the way out. */
static inline KlHttpFrame kl_http_conn_frame_enter(KlHttpConn *c) {
    KlHttpFrame f;
    f.outer = kl_internal_http_frame_innermost;
    f.outer_pub = c->frame_anchor ? c->frame_anchor->frame_top : NULL;
    kl_internal_http_frame_innermost = c;
    if (c->frame_anchor) c->frame_anchor->frame_top = c;
    c->dispatch_depth++;
    return f;
}
static inline void kl_http_conn_frame_leave(KlHttpConn *c, KlHttpFrame f) {
    c->dispatch_depth--;
    kl_internal_http_frame_innermost = f.outer;
    if (c->frame_anchor) c->frame_anchor->frame_top = f.outer_pub;
}

/* The innermost frame on the stack drives this connection: its route handler, a body reader's
 * callback, an op's on_resume (kl_async_complete), or a thread one of those handed its execution
 * context to and that annotated it (kl_http_server_exec_transfer_in/out). The one authority both for
 * advancing the connection's request (the request writers, request_handling_conn) and for suspending it
 * (kl_async_suspend): what such a frame leaves in the connection's state is read when it returns.
 * Outside every one (a timer, a watcher, a done_fn, on_deadline, on_cancel) and inside a frame of
 * another connection, of this server or another, even one entered on top of a frame of this
 * connection (an on_resume run by a kl_async_complete the handler made), no frame acts on this
 * connection when it returns. The innermost frame is the calling thread's (kl_internal_http_frame_innermost). */
static inline int kl_http_conn_in_driving_frame(const KlHttpConn *c) {
    return c->dispatch_depth > 0 && kl_internal_http_frame_innermost == c;
}

/* The request body was cut short (the client's end of input or reset, a failed read, the body
 * deadline) and the connection is ALREADY committed to its terminal outcome, out of READING_BODY
 * (CLOSED; or the 408 and the drain, or the close). Tell the body reader with its one on_error: a
 * notification only. A body that has ended (kl_http_conn_body_done: its reader had on_complete) is
 * not cut: the call does nothing. The body is marked cut (body_cut) before the call, so nothing
 * delivers a second one; no further receive is posted for it (the on_error is a frame of the
 * connection, and after it the state is not READING_BODY); keep-alive is ended; unless
 * the outcome is SENDING (an answer whose head was out before the cut), the response is unbound from
 * the wire. Nothing called from the on_error chain changes the committed state: kl_async_suspend,
 * kl_http_request_await_body and kl_http_request_send_response are refused, kl_http_request_resume_body
 * posts nothing, and the response cannot be sent or streamed. The request, the reader and its data,
 * the response and the read buffer stay valid during the call: the caller releases the connection
 * afterwards, and outstanding I/O retires through its own completion. The destroy follows at
 * release. A second call for the same request does nothing. */
void kl_internal_http_conn_body_cut(KlHttpConn *c);
/* After an on_resume: answer a refused body that the resume asked for and did not answer. */
void kl_internal_http_conn_answer_refused_body(KlHttpConn *c);

/* A suspended connection resumed (kl_async_complete) into READING_BODY, or its paused body read was
 * resumed: refresh its idle clock and feed the body bytes kept across the suspend or the pause
 * (body_kept) to the body core before either axis reads or posts, then deliver an owed on_complete
 * (body_complete_owed). Returns the next state; READING_BODY means read on (unless the bytes were
 * kept again, or the read is still paused). Any other entry state is returned unchanged. */
KlHttpConnState kl_internal_http_conn_resume_body(KlHttpConn *c);

/* Readiness: 1 if `st` (just returned by a dispatch or a resume) leaves a TLS connection reading a
 * body whose engine already holds decrypted input (pending() > 0). The socket will not report
 * those bytes, so the caller reads on (kl_internal_http_conn_on_readable) instead of waiting for readiness.
 * A paused read too: the pause takes hold at the record boundary, where that read stops. */
int kl_internal_http_conn_tls_body_pending(const KlHttpConn *c, KlHttpConnState st);

/* Post-rejection teardown (#278). ONE ownership point for a final response that intentionally
 * terminates a request: writes the response, then chooses between DRAINING (request input may
 * still be unread, so closing now would RST the response away) and CLOSED. Ordinary keep-alive
 * completions never come through here. */
KlHttpConnState kl_internal_http_conn_reject_final(KlHttpConn *c, const char *resp, size_t len);
/* kl_internal_http_conn_reject_final for a rejection before the request head was parsed (a 431, a 408 on a
 * partial head). There is no framing yet, so the zero Content-Length must not read as "nothing more
 * is coming": the request's remaining bytes are unknown and may still be in flight. The drain runs
 * on its bounds alone, and the peer's EOF, so a client still sending gets the response rather than
 * a reset that discards it. */
KlHttpConnState kl_internal_http_conn_reject_head(KlHttpConn *c, const char *resp, size_t len);

/* Begin drain teardown for a connection whose final response is ALREADY fully flushed (the
 * send path's counterpart to kl_internal_http_conn_reject_final). On a completion backend the caller must
 * only call this once the write is physically retired. Returns DRAINING or CLOSED. */
KlHttpConnState kl_internal_http_conn_begin_drain(KlHttpConn *c);

/* End a connection whose protocol finished it (a done HTTP/2 session: its GOAWAY out, no stream
 * left) without a reset: a close over unread input (the client's frames that crossed the GOAWAY) is
 * a reset, which drops what the server's send queue still holds. So it half-closes once its output
 * is out (TLS: close_notify first) and lingers in DRAINING, reading and discarding unframed, until
 * the client's FIN, past the linger's cap only the hang-up, or the deadline. The caller's `kind`
 * picks the bounds (KlHttpLingerKind), and
 * reject_drain_disable turns it off: CLOSED then, as for a fd already gone. Readiness half-closes
 * here; a completion-driven connection marks it for its output queue (comp_tlsq_then_shutwr), and
 * the caller puts the queued output (and a TLS engine's) on its way and keeps a receive posted
 * (kl_internal_http_comp_linger). */
typedef enum {
    /* The protocol's last output is something the client is owed (the end of responses): the
     * answer's bounds, reject_drain_max_bytes and read_timeout_ms. */
    KL_HTTP_LINGER_AFTER_OUTPUT = 0,
    /* A timeout's notice (an idle connection's GOAWAY): the drain's short bounds,
     * reject_drain_max_bytes and reject_drain_timeout_ms. */
    KL_HTTP_LINGER_NOTICE
} KlHttpLingerKind;
KlHttpConnState kl_internal_http_conn_begin_linger(KlHttpConn *c, KlHttpLingerKind kind);

/* Readiness, DRAINING: the socket is writable. A close_notify the full socket refused when the drain
 * began is sent now, and the half-close follows it. Returns the state (DRAINING). */
KlHttpConnState kl_internal_http_conn_drain_on_writable(KlHttpConn *c);

/* Readiness, DRAINING: the interest to register. READ while it reads; past the linger's cap the
 * hang-up only (`can_hangup`: the loop has KL_EVENT_CAP_HANGUP) or nothing; WRITE as well while a
 * close_notify is still to go out. */
KlEventMask kl_internal_http_conn_drain_interest(const KlHttpConn *c, int can_hangup);
/* The drain's time bound counts from when its output is out. A completion loop's output can still be
 * queued when the drain starts (a done HTTP/2 session's last frames, a 408 in the queue): the driver
 * restarts the bound once that output is out and the half-close behind it done (comp_tlsq_settle),
 * and the sweep restarts it while that output still moves (a send that made progress since the last
 * sweep). Output that does not move leaves the bound set when the drain started, so a client that
 * never reads is released at that deadline. No-op unless DRAINING. */
void kl_internal_http_conn_drain_restart(KlHttpConn *c, uint64_t now_ms);
/* Completion: a posted send that moved since the last look (stream.send_progress past
 * comp_progress_seen) is activity: last_active_ms is now, and a drain whose output is still queued
 * ahead of its half-close (comp_tlsq_then_shutwr) restarts its deadline. The one rule for the sweep
 * and for the drain's receive, both of which check the deadline. 1 if it moved. */
int kl_internal_http_conn_comp_note_progress(KlHttpConn *c, uint64_t now_ms);

/* One bounded, non-blocking drain read. Returns DRAINING to stay, or CLOSED on body consumed,
 * peer EOF, budget exhaustion, deadline expiry or socket error. */
/* Account nread bytes already sitting in read_buf and decide whether to keep draining: the single
 * framing-aware step both axes share (the completion driver calls this from its recv completion). */
KlHttpConnState kl_internal_http_conn_drain_ingest(KlHttpConn *c, size_t nread, uint64_t now_ms);

KlHttpConnState kl_internal_http_conn_drain_step(KlHttpConn *c, uint64_t now_ms);

/* Response fully sent: log access, then keep-alive reset (-> READING) or close (-> CLOSED). */
KlHttpConnState kl_internal_http_conn_send_complete(KlHttpConn *c);
/* Readiness: a connection left READING with the next request's plaintext already in its TLS engine
 * (no socket readiness will report it) is read on at once. Returns the state to register. */
/* SENDING the streamed answer to a rejected request (reject_discard): readiness reads and discards one
 * bounded chunk of the request body (kl_internal_http_conn_discard_step); completion accounts a receive's
 * `n` discarded bytes in read_buf (kl_internal_http_conn_discard_ingest). Past the drain's byte budget or
 * deadline the reading stops (reject_input_done), never the answer: it is sent whole, and the
 * connection ends after it. CLOSED only when the connection itself failed. */
KlHttpConnState kl_internal_http_conn_discard_step(KlHttpConn *c, uint64_t now_ms);
/* A lingering drain past its cap (answer_linger_stopped) got an event (`ready`): the client's FIN
 * or a failure. It reads on (DRAINING, READ again, no byte cap: nothing new can arrive) to the end
 * of stream or the read error, then closes. Any other connection is returned as it is. */
KlHttpConnState kl_internal_http_conn_drain_hangup(KlHttpConn *c, KlEventMask ready);
KlHttpConnState kl_internal_http_conn_discard_ingest(KlHttpConn *c, size_t n, uint64_t now_ms);


#endif /* KEEL_SRC_HTTP_CONN_INTERNAL_H */
