#include <keel/clock.h>
#include <keel/http_connection.h>
#include <keel/http_body_reader.h>
#include <keel/http1_chunked.h>
#include <keel/event.h>
#include <keel/tls.h>
#include <keel/websocket_server.h>
#include "../websocket/websocket_server_internal.h"
#include <keel/http2_server.h>
#include <keel/proxy_protocol.h>
#include "http_conn_internal.h"
#include "http1_chunked_internal.h"   /* kl_internal_http1_chunked_decode_used: where a body ended */
#include "http_body_complete_internal.h"   /* kl_internal_http_request_body_complete: the parser's end */
#include "http_proto_hooks.h"        /* ws/h2 upgrade seam: core never names ws/h2 directly */
#include "http_router_internal.h"     /* post-body middleware: match at header time, run after */
#include "http_response_internal.h"   /* kl_internal_http_response_build_iovec: a buffered response's length */
#include <assert.h>
#include <string.h>
#include "internal_trace.h"
#include "kl_cstr.h"          /* kl_ascii_strncasecmp: freestanding-safe, locale-free */
#include "kl_atomic.h"        /* the server's draining flag */
/* Would-block / EINTR classified via the kl_sock_io_status seam (KlIoStatus), not
 * raw errno, so this TU carries no errno symbol into the freestanding archive. */
#include <stddef.h>   /* offsetof: a pooled connection's embedded response */
#include <stdint.h>
#include "http_internal.h"
#include "http2_internal.h"
#include "socket.h"

/* Socket provider for this connection's fd, via the raw KlStream seam. NULL (POSIX
 * default) for a standalone pool with no event ctx wired; see kl_internal_http_conn_release. */
static inline const KlSocketProvider *conn_sp(const KlHttpConn *c) {
    return kl_stream_provider(&c->stream);
}

#define KL_TLS_DRAIN_MAX 256  /* max pending drain iterations per event */

/* File I/O phase constants */
#define FILE_IO_IDLE       0
#define FILE_IO_READING    1
#define FILE_IO_WRITING    2
#define FILE_IO_CANCELLING 3

static const char kl_413_response[] =
    "HTTP/1.1 413 Payload Too Large\r\n"
    "Content-Length: 0\r\n"
    "Connection: close\r\n"
    "\r\n";

static const char kl_415_response[] =
    "HTTP/1.1 415 Unsupported Media Type\r\n"
    "Content-Length: 0\r\n"
    "Connection: close\r\n"
    "\r\n";

static const char kl_500_response[] =
    "HTTP/1.1 500 Internal Server Error\r\n"
    "Content-Length: 0\r\n"
    "Connection: close\r\n"
    "\r\n";

/* 431 response now lives as KL_HTTP_431_RESPONSE in http_internal.h (shared with the
 * completion path). */

static const char kl_100_continue[] =
    "HTTP/1.1 100 Continue\r\n"
    "\r\n";

/* The calling thread's innermost driving frame (http_conn_internal.h). */
KL_HTTP_THREAD_LOCAL struct KlHttpConn *kl_internal_http_frame_innermost;

int kl_internal_http_conn_pool_init(KlHttpConnPool *pool, int capacity, KlAllocator *alloc) {
    if (capacity <= 0) return -1;
    pool->alloc = alloc;
    pool->capacity = capacity;
    pool->active_count = 0;
    pool->free_credits = capacity;   /* admission rights: one per slot (credit layer) */
    if ((size_t)capacity > SIZE_MAX / sizeof(KlHttpConn)) return -1;
    pool->conns = kl_malloc(alloc, sizeof(KlHttpConn) * (size_t)capacity);
    if (!pool->conns) return -1;

    memset(pool->conns, 0, sizeof(KlHttpConn) * (size_t)capacity);

    /* Build free list and allocate read buffers */
    pool->free_list = &pool->conns[0];
    for (int i = 0; i < capacity; i++) {
        pool->conns[i].stream.read_buf = kl_malloc(alloc, KL_HTTP_CONN_READ_BUF_SIZE);
        if (!pool->conns[i].stream.read_buf) {
            for (int j = 0; j < i; j++)
                kl_free(alloc, pool->conns[j].stream.read_buf, KL_HTTP_CONN_READ_BUF_SIZE);
            kl_free(alloc, pool->conns, sizeof(KlHttpConn) * (size_t)capacity);
            pool->conns = NULL;
            return -1;
        }
        /* Base-init the embedded raw stream: sets read_buf/read_cap, invalid handle,
         * and clears all facet state. The read_buf was allocated just above; kl_stream_init records
         * it as the stable receive buffer. Arguments are known-valid, but check the result and
         * unwind on failure to keep initialization discipline intact against future changes. */
        pool->conns[i].pool_slot = (uint32_t)i;   /* a suspension token names its slot by this */
        char *rb = pool->conns[i].stream.read_buf;
        if (kl_stream_init(&pool->conns[i].stream, rb, KL_HTTP_CONN_READ_BUF_SIZE) < 0) {
            for (int j = 0; j <= i; j++)   /* free through i (rb for slot i was set above) */
                kl_free(alloc, pool->conns[j].stream.read_buf, KL_HTTP_CONN_READ_BUF_SIZE);
            kl_free(alloc, pool->conns, sizeof(KlHttpConn) * (size_t)capacity);
            pool->conns = NULL;
            return -1;
        }
        pool->conns[i].next_free = (i < capacity - 1) ? &pool->conns[i + 1] : NULL;
        pool->conns[i].state = KL_HTTP_CONN_CLOSED;
        pool->conns[i].stream.alloc = alloc;
        pool->conns[i].frame_anchor = &pool->conns[0];   /* the pool's innermost frame */
    }

    return 0;
}

int kl_internal_http_conn_pool_reserve(KlHttpConnPool *pool) {
    if (!pool) return -1;                     /* fail closed on a NULL pool */
    if (pool->free_credits <= 0) return 0;    /* admission full → listener backpressure */
    pool->free_credits--;
    return 1;
}

void kl_internal_http_conn_pool_return_credit(KlHttpConnPool *pool) {
    if (!pool) return;                        /* defensive no-op */
    /* Over-return means broken lease accounting (the free_credits + reserved + active == capacity
     * invariant was violated); catch it in debug/tests instead of silently hiding it. */
    assert(pool->free_credits < pool->capacity);
    if (pool->free_credits < pool->capacity) pool->free_credits++;   /* release-once safety net */
}

/* Per-request body accounting starts over with each request. The rejection drain (#278) reads these
 * to decide whether body input is still outstanding: left over from an earlier request (a reused
 * pool slot, or the previous request on a kept-alive connection), request_body_complete made the
 * drain think the new request's body was already consumed, so it closed with the body unread and
 * the reset destroyed the early response. */
/* Drop the completion-mode TLS output queue: its buffer, the in-flight bookkeeping and the actions
 * pending on it. The connection is being released (or reused): nothing it held can still be sent. */
static void conn_comp_tlsq_reset(KlHttpConn *c) {
    if (c->comp_tlsq) kl_free(c->stream.alloc, c->comp_tlsq, c->comp_tlsq_cap);
    if (c->comp_tlsq_old) kl_free(c->stream.alloc, c->comp_tlsq_old, c->comp_tlsq_old_cap);
    c->comp_tlsq_old = NULL;
    c->comp_tlsq_old_cap = 0;
    c->comp_tlsq = NULL;
    c->comp_tlsq_len = c->comp_tlsq_cap = c->comp_tlsq_inflight_len = c->comp_tlsq_head = 0;
    c->comp_tlsq_inflight = 0;
    c->comp_tlsq_appended = c->comp_tlsq_sent = c->comp_tlsq_resp_mark = 0;
    c->comp_tlsq_resp_pending = c->comp_tlsq_then_recv = 0;
    c->comp_tls_control_pending = 0;
    c->comp_tls_control_input = 0;
    c->comp_tlsq_then_shutwr = c->comp_tlsq_then_close = 0;
    c->comp_tlsq_then_send = c->comp_stream_flushing = 0;
    c->comp_ops = c->comp_closing = 0;
    c->comp_tls_driving = c->comp_tls_redrive = 0;
}

static void conn_request_body_reset(KlHttpConn *c) {
    c->request_body_received = 0;
    c->request_body_complete = 0;
    c->request_overrun       = 0;
    c->reject_discard        = 0;
    c->reject_input_done     = 0;
    c->reject_input_eof      = 0;
    c->answer_linger         = 0;
    c->answer_linger_stopped = 0;
    c->drain_discarded       = 0;
    c->drain_framing_usable  = 0;
    c->drain_unframed        = 0;
    c->body_kept             = 0;   /* kept body bytes belong to the request that read them */
    c->body_complete_owed    = 0;   /* so does an owed on_complete: its reader is destroyed */
    c->body_cut              = 0;   /* so does a cut */
    c->body_error_status     = 0;
    c->await_refused         = 0;
    c->keepalive_ended       = 0;   /* an ended keep-alive belongs to its request (never reused) */
    c->stream.read_paused    = 0;   /* a pause belongs to the request that asked for it */
}

KlHttpConn *kl_internal_http_conn_acquire(KlHttpConnPool *pool, KlSocketHandle fd) {
    if (!pool->free_list) return NULL;

    KlHttpConn *c = pool->free_list;
    pool->free_list = c->next_free;
    c->next_free = NULL;
    pool->active_count++;

    c->stream.fd = fd;
    c->state = KL_HTTP_CONN_READING;
    c->stream.read_len = 0;
    c->stream_write_watched = 0;
    c->served_request = 0;
    c->hdr_parsed = 0;
    c->hdr_sent = 0;
    c->route = NULL;
    c->num_params = 0;
    c->route_result = 0;
    c->last_active_ms = kl_monotonic_ms();
    c->ws = NULL;
    c->h2 = NULL;
#ifdef KEEL_DEBUG
    assert(c->async_op == NULL && "a free connection slot held a pending suspension");
#endif
    c->async_op = NULL;   /* never set on a free slot (kl_async_suspend refuses CLOSED); a reset */
    c->suspend_start_ms = 0;
    c->body_start_ms = 0;          /* a reused slot's stale value would fire the body deadline */
    /* The first request's header deadline runs from the accept, so it covers a TLS handshake, a
     * PROXY header and an HTTP/2 preface as well as the head itself, ciphertext included. Set here
     * rather than left to the previous connection in this slot. */
    c->hdr_start_ms = c->last_active_ms;
    c->file_io_phase = FILE_IO_IDLE;
    c->comp_recv_posted = 0;
    c->comp_in_body_drive = 0;
    c->comp_driven = 0;
    c->carry_resume_iter = 0;      /* a resume belongs to the connection it reached */
    c->carry_read = 0;
    c->carry_fired = 0;            /* so does the current pass's drive of the slot's previous one */
    c->comp_progress_seen = c->stream.send_progress;   /* the next connection starts level */
    conn_comp_tlsq_reset(c);
    memset(&c->req, 0, sizeof(c->req));
    conn_request_body_reset(c);

    return c;
}

const KlSockAddr *kl_http_conn_peer_addr(const KlHttpConn *c) {
    return &c->stream.peer_addr;
}

KlHttpResponse *kl_http_conn_response(KlHttpConn *c) {
    return c ? &c->res : NULL;
}

const KlHttpResponse *kl_http_conn_response_const(const KlHttpConn *c) {
    return c ? &c->res : NULL;
}

static void conn_cleanup_body_reader(KlHttpConn *c) {
    if (c->req.body_reader) {
        c->req.body_reader->destroy(c->req.body_reader);
        c->req.body_reader = NULL;
    }
    if (c->head_copy) {                       /* the request's head goes with the request */
        kl_free(c->stream.alloc, c->head_copy, c->head_copy_len);
        c->head_copy = NULL;
        c->head_copy_len = 0;
    }
}

/* Before a body is read into read_buf from offset 0, keep the request line and headers it would
 * overwrite: post-body middleware, the handler and the access log still read the method, path,
 * query, headers and route params through pointers into read_buf. Copy the span those pointers
 * cover (with the NUL terminators written after them) and move every pointer into the copy.
 * Returns 0, or -1 when the copy cannot be allocated. */
static int conn_preserve_head(KlHttpConn *c) {
    const char *base = c->stream.read_buf;
    const char *lim = base + c->stream.read_len;
    size_t span = 0;
#define HEAD_SPAN(p, n) do { const char *p_ = (p);                                           \
        if (p_ && p_ >= base && p_ < lim) {                                                   \
            size_t e_ = (size_t)(p_ - base) + (size_t)(n) + 1;                                \
            if (e_ > span) span = e_;                                                         \
        } } while (0)
    HEAD_SPAN(c->req.method, c->req.method_len);
    HEAD_SPAN(c->req.path, c->req.path_len);
    HEAD_SPAN(c->req.query, c->req.query_len);
    for (int i = 0; i < c->req.num_headers; i++) {
        HEAD_SPAN(c->req.headers[i].name, c->req.headers[i].name_len);
        HEAD_SPAN(c->req.headers[i].value, c->req.headers[i].value_len);
    }
    for (int i = 0; i < c->req.num_params; i++) {
        HEAD_SPAN(c->req.params[i].name, c->req.params[i].name_len);
        HEAD_SPAN(c->req.params[i].value, c->req.params[i].value_len);
    }
    for (int i = 0; i < c->num_params; i++) {
        HEAD_SPAN(c->params[i].name, c->params[i].name_len);
        HEAD_SPAN(c->params[i].value, c->params[i].value_len);
    }
#undef HEAD_SPAN
    if (span > c->stream.read_len) span = c->stream.read_len;
    if (span == 0) return 0;
    char *copy = kl_malloc(c->stream.alloc, span);
    if (!copy) return -1;
    memcpy(copy, base, span);
#define HEAD_MOVE(p) do {                                                                    \
        if ((p) && (p) >= base && (p) < base + span) (p) = copy + ((p) - base);              \
    } while (0)
    HEAD_MOVE(c->req.method);
    HEAD_MOVE(c->req.path);
    HEAD_MOVE(c->req.query);
    for (int i = 0; i < c->req.num_headers; i++) {
        HEAD_MOVE(c->req.headers[i].name);
        HEAD_MOVE(c->req.headers[i].value);
    }
    for (int i = 0; i < c->req.num_params; i++) {
        HEAD_MOVE(c->req.params[i].name);
        HEAD_MOVE(c->req.params[i].value);
    }
    for (int i = 0; i < c->num_params; i++) {
        HEAD_MOVE(c->params[i].name);
        HEAD_MOVE(c->params[i].value);
    }
#undef HEAD_MOVE
    if (c->head_copy) kl_free(c->stream.alloc, c->head_copy, c->head_copy_len);
    c->head_copy = copy;
    c->head_copy_len = span;
    return 0;
}

/* True iff every REQUIRED KlHttpBodyReader op is present. Core drives on_data,
 * on_complete, on_error, and destroy unconditionally over a request body, so a
 * factory that returns a reader missing any of them would fault a later data or
 * cleanup callback. Validated once, right after the factory returns the reader
 * (not in a hot path). */
static int body_reader_vtable_valid(const KlHttpBodyReader *br) {
    return br && br->on_data && br->on_complete && br->on_error && br->destroy;
}

void kl_internal_http_conn_release(KlHttpConnPool *pool, KlHttpConn *c) {
    /* A completion loop: nothing may be posted from here on (a cleanup callback writing, the TLS
     * close_notify). A send posted now would complete against a slot already back in the pool.
     * The posts refuse a closing connection; the queue reset below clears the mark. */
    c->comp_closing = 1;
    /* WebSocket / HTTP-2 cleanup via the per-protocol upgrade seam (no-op when the
     * module isn't linked, e.g. a freestanding HTTP/1.1 server). */
    const KlWsServerHooks *wsh = kl_internal_ws_server_hooks();
    const KlHttp2ServerHooks *h2h = kl_internal_http2_server_hooks();
    if (wsh && wsh->cleanup) wsh->cleanup(c);
    if (h2h && h2h->cleanup) h2h->cleanup(c);

    /* TLS shutdown before close(fd): best-effort close_notify.
     * Retry on WANT_WRITE to flush the close_notify record.
     * Give up on WANT_READ (can't block for peer's close_notify). */
    if (c->tls && kl_handle_valid(c->stream.fd)) {
        /* A drain sent it already, before its half-close; one a full socket refused (pending, the
         * send side still open) is retried here. */
        /* A retired control continuation is abandoned by reset, not shutdown IO. */
        if (!c->comp_tls_control_pending &&
            (!c->tls_shutdown_sent || c->tls_shutdown_pending)) {
            KlTlsResult sr = c->tls->shutdown(c->tls, c->stream.fd);
            for (int i = 0; sr == KL_TLS_WANT_WRITE && i < 4; i++)
                sr = c->tls->shutdown(c->tls, c->stream.fd);
        }
        c->tls->reset(c->tls);
    }
    c->tls_shutdown_sent = c->tls_shutdown_pending = c->tls_shutdown_tries = 0;
    c->tls_shutdown_abandoned = 0;
    c->tls_failed = 0;
    if (kl_handle_valid(c->stream.fd)) {
        kl_sock_close(conn_sp(c), c->stream.fd);
        c->stream.fd = KL_INVALID_SOCKET;
    }
    conn_cleanup_body_reader(c);
    conn_comp_tlsq_reset(c);
    c->comp_gen++;                          /* anyone holding c across a call can tell */
    if (c->parser) {
        c->parser->reset(c->parser);
    }
    c->hdr_parsed = 0;
    if (c->res.hdr_buf) {
        kl_http_response_free(&c->res);
    }
    /* Every release goes through kl_internal_http_server_conn_release, which cancels the suspension first,
     * and kl_async_suspend refuses a released (CLOSED) or closing slot: nothing can be pending here.
     * A debug build checks it; the store stays as the slot's reset. */
#ifdef KEEL_DEBUG
    assert(c->async_op == NULL && "a released connection still had a pending suspension");
#endif
    c->async_op = NULL;
    c->state = KL_HTTP_CONN_CLOSED;
    c->route = NULL;
    /* The request ends with its slot: a pointer kept past it names no connection now, so the request
     * API refuses it instead of acting on a slot that is back on the free list. */
    c->req._server_ctx = NULL;
    c->next_free = pool->free_list;
    pool->free_list = c;
    pool->active_count--;
}

/* End every slot's protocol session (WebSocket, HTTP/2) and fire its terminal callbacks: the
 * WebSocket on_close (1006 unless a close frame was received) and each open HTTP/2 stream's close
 * notification (completed 0); and log an HTTP/1.x response still in flight (access log, FAILED). kl_http_server_free calls this while its event context is still
 * alive, so those callbacks may use the loop (see kl_http_server_free for what they may do).
 *
 * Every slot is marked closing BEFORE the first callback runs: a callback that writes to another
 * connection gets its send refused on a completion loop instead of posting one on a connection
 * that is about to be torn down; on readiness a WebSocket write goes to the still-open socket as
 * far as it takes it, and an HTTP/2 stream write is only queued, on either loop. Nothing a session
 * owns is referenced by a posted operation (receives land
 * in the slot's read_buf, sends are copied onto the slot's output queue), so a session may be
 * destroyed while its connection's operations are still posted; the slot's buffers and socket stay
 * until kl_internal_http_conn_pool_free, after the loop has reclaimed those operations. Idempotent: a slot
 * whose session already ended is skipped. */
void kl_internal_http_conn_pool_end_sessions(KlHttpConnPool *pool) {
    if (!pool || !pool->conns) return;
    const KlWsServerHooks *wsh = kl_internal_ws_server_hooks();
    const KlHttp2ServerHooks *h2h = kl_internal_http2_server_hooks();
    for (int i = 0; i < pool->capacity; i++)
        pool->conns[i].comp_closing = 1;   /* nothing is posted while it is torn down */
    for (int i = 0; i < pool->capacity; i++) {
        /* An HTTP/1.x response still in flight ends here: its access log entry (FAILED), while the
         * request, its head copy and read_buf are still allocated (kl_internal_http_conn_pool_free frees
         * them later). A free slot, an idle one and an uncommitted response log nothing. */
        kl_internal_http_conn_log_ended(&pool->conns[i]);
        if (wsh && wsh->cleanup) wsh->cleanup(&pool->conns[i]);
        if (h2h && h2h->cleanup) h2h->cleanup(&pool->conns[i]);
    }
}

void kl_internal_http_conn_pool_free(KlHttpConnPool *pool) {
    if (pool->conns) {
        /* Close any active connections. A session still open here (an init-failure unwind, or a
         * pool freed without kl_http_server_free) ends now, its callbacks running as they always
         * did; on the server's own teardown this is a no-op, kl_http_server_free having ended
         * every session before it freed the event context. */
        kl_internal_http_conn_pool_end_sessions(pool);
        for (int i = 0; i < pool->capacity; i++) {
            /* Queue reset below clears the logical owner before TLS teardown. */
            int control_pending = pool->conns[i].comp_tls_control_pending;
            conn_cleanup_body_reader(&pool->conns[i]);   /* the reader and the head copy */
            conn_comp_tlsq_reset(&pool->conns[i]);
            if (pool->conns[i].tls && pool->conns[i].tls->shutdown &&
                !control_pending &&
                (!pool->conns[i].tls_shutdown_sent ||     /* a drain sent it already, unless */
                 pool->conns[i].tls_shutdown_pending) &&  /* a full socket refused it */
                kl_handle_valid(pool->conns[i].stream.fd)) {
                KlTlsResult sr = pool->conns[i].tls->shutdown(
                    pool->conns[i].tls, pool->conns[i].stream.fd);
                for (int j = 0; sr == KL_TLS_WANT_WRITE && j < 4; j++)
                    sr = pool->conns[i].tls->shutdown(
                        pool->conns[i].tls, pool->conns[i].stream.fd);
            }
            if (kl_handle_valid(pool->conns[i].stream.fd)) {
                kl_sock_close(conn_sp(&pool->conns[i]), pool->conns[i].stream.fd);
            }
            if (pool->conns[i].parser) {
                pool->conns[i].parser->destroy(pool->conns[i].parser);
            }
            if (pool->conns[i].tls && pool->conns[i].tls->destroy) {
                pool->conns[i].tls->destroy(pool->conns[i].tls);
            }
            if (pool->conns[i].res.hdr_buf) {
                kl_http_response_free(&pool->conns[i].res);
            }
            if (pool->conns[i].stream.read_buf) {
                kl_free(pool->alloc, pool->conns[i].stream.read_buf,
                        pool->conns[i].stream.read_cap);
            }
            if (pool->conns[i].comp_cipher) {   /* interim completion TLS scratch */
                kl_free(pool->alloc, pool->conns[i].comp_cipher,
                        pool->conns[i].comp_cipher_cap);
            }
        }
        kl_free(pool->alloc, pool->conns,
                sizeof(KlHttpConn) * (size_t)pool->capacity);
        pool->conns = NULL;
        /* Clear the shape too, not just the pointer. Leaving capacity at its old value
         * describes a pool that no longer exists, and every slot walk here is bounded by
         * capacity rather than by conns: kl_internal_http_server_sweep_conn_timeouts and
         * kl_internal_http_server_drain_progress both walk 0..capacity and dereference &conns[i]
         * unconditionally, so a freed pool that still claims 256 slots turns any stray
         * sweep into a NULL dereference instead of a no-op. Zeroing makes a freed pool
         * describe itself honestly and those walks degrade to nothing. */
        pool->capacity = 0;
        pool->active_count = 0;
        pool->free_credits = 0;
        pool->free_list = NULL;
    }
}

/* The access log entry of the current response: at most one per response (access_logged, cleared by
 * conn_init_response), only for a committed one (so the status is the committed one, never one a
 * later call could have changed, and never invented for a response that has none). Callers decide
 * the outcome: conn_send_complete when the driver finishes the response, kl_internal_http_conn_log_ended when
 * the connection ends under it. body_bytes is the declared body size (KlHttpAccessLogFn), unchanged
 * from 3.x: a buffered body's length (also on HEAD, which sends none), a file's size, 0 for a stream
 * or an empty response; never the bytes that went out. */
static void conn_log_access(KlHttpConn *c, KlHttpAccessOutcome outcome) {
    if (c->access_logged || !kl_http_response_committed(&c->res)) return;
    c->access_logged = 1;
    if (!c->access_log) return;
    size_t bytes = 0;
    if (c->res.body_mode == KL_HTTP_BODY_BUFFER) bytes = c->res.body_len;
    else if (c->res.body_mode == KL_HTTP_BODY_FILE && c->res.file_size > 0)
        bytes = (size_t)c->res.file_size;
    uint64_t now = kl_monotonic_ms();
    double duration = (double)(now - c->request_start_ms);
    c->access_log(&c->req, c->res.status, outcome, bytes, duration, c->access_log_data);
}

/* The owning server is in a graceful drain (kl_http_server_stop with drain_timeout_ms). */
static int conn_server_draining(const KlHttpConn *c) {
    return c->server_draining && kl_atomic_load_int(c->server_draining);
}

/* Once any response header bytes have been transmitted, the serialized response layout must remain
 * immutable. A buffered head carries its Connection line from res.keep_alive (and res.close_notice),
 * and a partial send resumes at send_offset within that layout: changing either after the first byte
 * went out drops or duplicates bytes on the wire. So the decision to close the connection after this
 * response is the request's (req.keep_alive, which with res.close_notice decides reuse in
 * conn_send_complete: close_notice also carries a handler's own Connection: close, noted when its
 * head is assembled), and the response's representation follows it only while nothing of the head is out. headers_sent is set
 * by the first write of any part of a head (a partial buffered send included); send_offset covers a
 * buffered send by itself. */
/* Duplicated, narrower: the response's own commit test, kl_http_response_committed (http_response.c),
 * also counts head_committed (a head assembled for a send, an HTTP/2 answer submitted). This one keeps
 * headers_sent and send_offset only, for the keep-alive decisions above; unifying the two is deferred.
 * Its callers (conn_end_keepalive, conn_end_keepalive_answered, conn_note_overrun,
 * kl_internal_http_conn_stray_input), and kl_internal_http_conn_reject_final and kl_internal_http_conn_answer_refused_body, which
 * test headers_sent directly, take a head that a completion loop assembled and posted (head_committed
 * only) as not yet committed. Whether any of them can run while such a send is posted is an open
 * question (not shown either way); recorded here, not changed. */
static int conn_head_committed(const KlHttpConn *c) {
    return c->res.headers_sent || c->res.send_offset > 0;
}

/* This response is the connection's last: never reuse the connection after it. */
static void conn_end_keepalive(KlHttpConn *c) {
    c->req.keep_alive = 0;
    if (!conn_head_committed(c)) c->res.keep_alive = 0;
}

/* An answer a reader callback selected before the body was read (or before its end was delivered)
 * ends the connection after it: the head, if not yet begun, says Connection: close, so a client
 * that would reuse the connection does not race its close. */
static void conn_end_keepalive_answered(KlHttpConn *c) {
    conn_end_keepalive(c);
    if (!conn_head_committed(c)) c->res.close_notice = 1;
}

/* kl_http_request_end_keepalive's effect (http_server_core.c checks the caller first): this
 * request's response is its connection's last. The same effect an answer a reader callback selected
 * has (conn_end_keepalive_answered): conn_end_keepalive decides reuse (req.keep_alive) and, while no
 * byte of the head is out, the head's Connection line; the notice makes that line say close, and is
 * the second reuse source conn_send_complete reads (as for the handler's own Connection: close, which
 * the head's assembly notes the same way: http_response.c, res_head_app_close). Both only ever end
 * reuse, so they agree. Once the head is committed only reuse changes, never its bytes. The mark
 * makes both upgrade branches decline for this request (conn_dispatch_request, the WebSocket
 * handshake). Only stores: no I/O, no state change, no callback. Monotone: nothing here raises
 * keep-alive again. */
void kl_internal_http_conn_end_keepalive_request(KlHttpConn *c) {
    conn_end_keepalive_answered(c);
    c->keepalive_ended = 1;
}

void kl_internal_http_conn_tls_failed(KlHttpConn *c) {
    c->tls_failed = 1;                 /* no further TLS I/O by the core */
    c->tls_shutdown_sent = 1;          /* the release, a drain and the pool's teardown skip it */
    c->tls_shutdown_abandoned = 1;     /* never a clean TLS shutdown */
    c->tls_shutdown_pending = 0;       /* nothing for a drain's writable retry to finish */
}

/* http_response_internal.h: a pooled connection's own response (stream_inflight) is embedded in it,
 * as kl_internal_http_comp_owns_output finds it, and this writes to that connection. Only the embedded
 * response may carry the mark: stream_inflight is set on it by conn_init_response and kept by
 * kl_http_response_reset. A copy of a KlHttpResponse made by the application (its fields copied out
 * of the connection) is not supported by the response API at all; such a copy would carry the mark
 * and make this write into memory that is not a connection. The session check (c->tls == res->tls)
 * is a consistency guard, not a defence against that. */
void kl_internal_http_conn_res_tls_failed(KlHttpResponse *res) {
    if (!res || !res->stream_inflight) return;
    KlHttpConn *c = (KlHttpConn *)((char *)res - offsetof(KlHttpConn, res));
    if (c->tls && c->tls == res->tls) kl_internal_http_conn_tls_failed(c);
}

/*
 * Initialize response for the current request, so middleware can write headers/status before the handler runs.
 */
static int conn_init_response(KlHttpConn *c) {
    c->req._server_ctx = c;
    c->request_start_ms = kl_monotonic_ms();
    c->access_logged = 0;   /* a new response: its own one entry */
    if (c->res.hdr_buf) {
        kl_http_response_reset(&c->res);
    } else {
        if (kl_http_response_init(&c->res, c->res.alloc) < 0)
            return -1;
    }
    c->res.conn_fd = c->stream.fd;
    c->res.tls = c->tls;
    c->res.ctx = c->stream.ctx;   /* socket provider for writev/sendfile (ctx->sockets) */
    c->res.stream_inflight = 1;   /* this response is the connection's own (see the field) */
    c->res.stream_capacity = c->stream_capacity;   /* 0 = the default */
    c->res.keep_alive = c->req.keep_alive;
    /* A graceful drain ends keep-alive: this response says so, and the connection closes after it. */
    if (conn_server_draining(c)) {
        conn_end_keepalive(c);
        c->res.close_notice = 1;   /* the head says Connection: close (http_response.c) */
    }
    c->res.head_request = (c->req.method_len == 4 &&
                           memcmp(c->req.method, "HEAD", 4) == 0);
    return 0;
}

static int conn_body_framing_complete(const KlHttpConn *c);

/* A body error ends body processing where it is found (the chunked decoder or the parser refused the
 * body, or a reader's on_data did; a 100 Continue or the copy of the head failed): the reader's one
 * on_error. The body is marked as ended in an error (body_cut) before the call, as
 * kl_internal_http_conn_body_cut marks it, so kl_http_request_await_body is refused for the rest of the
 * request: nothing reads the body again, and no second on_error can follow. Body processing has
 * ended, the request has not: on a streaming route still in its body phase, that on_error (a frame
 * of the connection) may select the structured answer (kl_http_request_send_response) or suspend
 * (kl_async_suspend) to prepare one, and the caller honours the state it leaves, as it honours an
 * answer on_data selected before it refused the body. */
static void conn_body_error(KlHttpConn *c, int status) {
    c->body_cut = 1;
    c->body_error_status = status;
    if (c->req.body_reader) c->req.body_reader->on_error(c->req.body_reader);
}

/* Whether a feed of body bytes to the reader goes on is this layer's decision, not the decoder's:
 * the feed began with the connection in `state` (READING_BODY, or the head phase for a body read
 * with its head) and the read not paused; once a reader callback has changed either (it suspended,
 * selected an answer, closed, or paused the read), nothing more of the bytes in hand reaches the
 * reader. The chunked decoder asks after each on_data (KlHttp1ChunkedStopFn). */
typedef struct {
    const KlHttpConn *c;
    KlHttpConnState state;
    uint64_t resume_iter;   /* the connection's last resume when the feed began */
} ConnBodyFeed;

/* A resume of the connection during the feed, in the current loop iteration (a suspension that
 * on_data completed in its own frame): the rest of the bytes is processed in a later iteration. */
static int conn_body_feed_resumed(const ConnBodyFeed *f) {
    return f->c->carry_resume_iter != f->resume_iter && kl_internal_http_conn_resumed_this_iteration(f->c);
}

/* cppcheck-suppress constParameterCallback ; KlHttp1ChunkedStopFn's signature: the decoder passes its caller's context through */
static int conn_body_feed_stop(void *ctx) {
    const ConnBodyFeed *f = ctx;
    return f->c->state != f->state || f->c->stream.read_paused || conn_body_feed_resumed(f);
}

/* Keep `n` body bytes no reader callback has had yet (the rest of a feed that stopped, or input that
 * arrived while the read was paused) at the front of read_buf, in order, for the resume that awaits
 * the body or the un-pause (kl_internal_http_conn_resume_body): they go to the body core before anything more
 * is read. They are already accounted (request_body_received). The request head must not live in
 * read_buf any more (conn_preserve_head) when `tail` is behind it. n == 0 leaves an empty window. */
static void conn_keep_body(KlHttpConn *c, const char *tail, size_t n) {
    if (n > 0 && tail != c->stream.read_buf) memmove(c->stream.read_buf, tail, n);
    c->stream.read_len = n;
    c->body_kept = n;
}

/* The body's framing ended: the reader's on_complete, unless a reader callback has stopped body
 * delivery (the read is paused, or the connection is suspended, answering or closed): then it is
 * owed (body_complete_owed) and conn_deliver_owed runs it on the resume. 1 if it ran (or there is no
 * reader), 0 if owed. */
static int conn_body_complete(KlHttpConn *c) {
    KlHttpBodyReader *br = c->req.body_reader;
    if (!br) return 1;
    /* Also owed when the connection was resumed in this loop iteration (an on_data that completed
     * its own suspension): body processing for the resumed request runs in a later iteration, where
     * the carry pass delivers it. */
    if (c->stream.read_paused || c->state == KL_HTTP_CONN_SUSPENDED ||
        c->state == KL_HTTP_CONN_SENDING || c->state == KL_HTTP_CONN_CLOSED ||
        c->state == KL_HTTP_CONN_DRAINING || kl_internal_http_conn_resumed_this_iteration(c)) {
        c->body_complete_owed = 1;
        return 0;
    }
    br->on_complete(br);
    return 1;
}

void kl_internal_http_request_body_complete(KlHttpRequest *req) {
    KlHttpConn *c = kl_http_request_conn(req);
    if (!c) {                            /* a parser driven without a connection */
        if (req->body_reader) req->body_reader->on_complete(req->body_reader);
        return;
    }
    (void)conn_body_complete(c);
}

static KlHttpConnState conn_run_post_middleware_and_handle(KlHttpConn *c, KlHttpRouter *router);

/* Deliver an owed on_complete, once, in a frame of the connection: only while it reads its body,
 * not paused. A plain route's post-body middleware and handler, which waited for it, run then. */
static KlHttpConnState conn_deliver_owed(KlHttpConn *c) {
    if (!c->body_complete_owed || c->state != KL_HTTP_CONN_READING_BODY || c->stream.read_paused)
        return c->state;
    /* Not in the iteration of a resume of this connection: the carry pass delivers it later. */
    if (kl_internal_http_conn_resumed_this_iteration(c)) {
        kl_internal_http_conn_carry_mark(c);
        return c->state;
    }
    c->body_complete_owed = 0;
    KlHttpFrame outer = kl_http_conn_frame_enter(c);
    if (c->req.body_reader) c->req.body_reader->on_complete(c->req.body_reader);
    KlHttpConnState st = c->state;
    if (!(c->route && c->route->streaming_handler) && c->state == KL_HTTP_CONN_READING_BODY)
        st = conn_run_post_middleware_and_handle(c, c->router);
    kl_http_conn_frame_leave(c, outer);
    return st;
}

/* Kept body bytes the application will no longer have (its answer is going out without awaiting
 * them): the chunked decoder still frames them, so a drain that follows continues from where the
 * wire is. Returns the decoder's verdict (0 when nothing was kept or the body is not chunked). */
static int conn_kept_to_framing(KlHttpConn *c) {
    int rc = 0;
    if (c->body_kept) {
        if (c->req.chunked) {
            rc = kl_http1_chunked_decode(&c->chunked_dec, c->stream.read_buf, c->body_kept, NULL);
            if (rc > 0) c->request_body_complete = 1;
        }
        c->body_kept = 0;
    }
    return rc;
}

/* A request whose body the server refused, resumed (kl_async_complete) by an on_resume that asked for
 * the body (kl_http_request_await_body, refused: await_refused) and left the response as the
 * connection initialised it (status 200, no header, no body, nothing sent). Answer it with the status
 * the server sends where no suspension is involved (413, or 500 for a head copy that failed) rather
 * than with an empty 200 for a body it refused. Only that case: a resume that did not ask for the body
 * is sent as it stands (a status the application selected, a bare 200 included, or the initial
 * response), and so is any response that resume set beyond the initial one. The body was not read to
 * its end: keep-alive ends. */
void kl_internal_http_conn_answer_refused_body(KlHttpConn *c) {
    if (!c->await_refused || !c->body_cut || c->body_error_status == 0) return;
    const KlHttpResponse *r = &c->res;
    /* headers_sent, not kl_http_response_committed: see conn_head_committed (deferred). The error
     * below is refused on a committed response in any case. */
    if (r->headers_sent || r->body_mode != KL_HTTP_BODY_NONE || r->status != 200 || r->hdr_len != 0)
        return;
    (void)kl_http_response_error(&c->res, c->body_error_status,
                                 c->body_error_status == 413 ? "Payload Too Large"
                                                             : "Internal Server Error");
    conn_end_keepalive(c);
}

/* `excess` bytes past the end of the current request were read with it: the start of a pipelined
 * request. Keel does not pipeline HTTP/1.1: those bytes sit in read_buf, which the next request's
 * read starts over, so reusing the connection would drop them silently and leave the client waiting
 * for a response that never comes. Instead this response is the connection's last: its head says
 * Connection: close if it is still to be written (the handler may override with its own Connection
 * header, as for a graceful drain), it is sent in full, and the connection then ends through the
 * bounded drain (kl_internal_http_conn_begin_drain), which half-closes rather than reset the response away. */
static void conn_note_overrun(KlHttpConn *c, const char *excess, size_t len) {
    /* Empty lines between requests are not a request (RFC 9112 section 2.2: a server ignores at
     * least one before a request line; some clients send a CRLF after a body). Dropping them loses
     * nothing, so they do not end keep-alive. */
    size_t i = 0;
    while (i < len && (excess[i] == '\r' || excess[i] == '\n')) i++;
    if (i == len) return;
    c->request_overrun = 1;
    conn_end_keepalive(c);
    if (!conn_head_committed(c)) c->res.close_notice = 1;   /* the head, if not yet begun, says so */
}

/* The handler (or middleware) returned with a streamed response: the connection driver finishes it
 * the way it finishes any other response (SENDING): what the outbound buffer still holds goes out, then
 * kl_internal_http_conn_send_complete() decides: the next request on a kept-alive connection when the stream
 * was ended, or the end of the connection, through the bounded drain when request input may still be
 * unread (a pipelined request, an over-sent or unread body). Closing here instead released the slot
 * with a direct close whatever was unread, which resets the response away, and never reused the
 * connection for a stream that had ended cleanly. A stream that never got its head out, or failed,
 * has nothing to finish: it closes as before. Its access log entry (FAILED, if it was committed) is
 * written by the release (kl_internal_http_conn_log_ended). */
static KlHttpConnState conn_stream_handed_over(KlHttpConn *c) {
    if (c->res.stream_error || !c->res.headers_sent) {
        c->state = KL_HTTP_CONN_CLOSED;
        return c->state;
    }
    c->state = KL_HTTP_CONN_SENDING;
    return c->state;
}

/*
 * Process a fully parsed request: handler → response setup.
 * Response must already be initialized via conn_init_response().
 */
static KlHttpConnState conn_process(KlHttpConn *c) {
    c->state = KL_HTTP_CONN_PROCESSING;

    if (c->route_result == 200 && c->route) {
        KlHttpFrame outer = kl_http_conn_frame_enter(c);
        c->route->handler(&c->req, &c->res, c->route->user_data);
        kl_http_conn_frame_leave(c, outer);
    } else if (c->route_result == 405) {
        kl_http_response_error(&c->res, 405, "Method Not Allowed");
    } else {
        kl_http_response_error(&c->res, 404, "Not Found");
    }

    /* If handler suspended the connection for async I/O, don't transition */
    if (c->state == KL_HTTP_CONN_SUSPENDED)
        return KL_HTTP_CONN_SUSPENDED;
    /* Its op ended inside it with the connection closing: cancelled (no response), or a stream
     * that failed or never got its head out (a completed stream is SENDING, finished below). The
     * release logs a committed response (kl_internal_http_conn_log_ended). */
    if (c->state == KL_HTTP_CONN_CLOSED)
        return KL_HTTP_CONN_CLOSED;

    /* Streaming: the handler wrote it; the driver finishes it (conn_stream_handed_over). */
    if (c->res.body_mode == KL_HTTP_BODY_STREAM)
        return conn_stream_handed_over(c);

    c->state = KL_HTTP_CONN_SENDING;
    return c->state;
}

/*
 * Run post-body middleware, then invoke the handler.
 * Body has already been consumed, so keep_alive is preserved on short-circuit.
 */
static KlHttpConnState conn_run_post_middleware_and_handle(KlHttpConn *c,
                                                       KlHttpRouter *router) {
    if (kl_internal_http_router_run_post_matched(router, &c->req, &c->res, c->post_mw_matched) != 0) {
        /* Body already consumed: keep_alive preserved */
        if (c->res.body_mode == KL_HTTP_BODY_STREAM)
            return conn_stream_handed_over(c);
        c->state = KL_HTTP_CONN_SENDING;
        return c->state;
    }
    return conn_process(c);
}

/*
 * Invoke a streaming-handler route's handler. The handler is expected
 * to consume the body incrementally (e.g. via the streaming multipart
 * pull iterator) and may yield mid-stream. Post-body middleware is NOT
 * run for streaming routes (the handler runs before on_complete so a
 * post-body middleware would not see a complete body).
 *
 * Post-handler transition mirrors conn_process. The handler can:
 *   - Complete synchronously (return with response set) → SENDING
 *   - Yield waiting for more body bytes → handler sets state
 *       KL_HTTP_CONN_READING_BODY; the body reader's on_data callback
 *       resumes the handler when more bytes arrive
 *   - Yield for async I/O (db.async, http.fetch, etc.) → handler sets
 *       state KL_HTTP_CONN_SUSPENDED via kl_async_suspend
 *   - Emit a streaming response (SSE / chunked) → drain or close
 */
static KlHttpConnState conn_invoke_streaming_handler(KlHttpConn *c) {
    if (!c->route || !c->route->handler) {
        c->state = KL_HTTP_CONN_CLOSED;
        return c->state;
    }
    c->state = KL_HTTP_CONN_PROCESSING;
    KlHttpFrame outer = kl_http_conn_frame_enter(c);
    c->route->handler(&c->req, &c->res, c->route->user_data);
    kl_http_conn_frame_leave(c, outer);

    /* Yields keep the conn alive without transitioning to SENDING. */
    if (c->state == KL_HTTP_CONN_SUSPENDED) return KL_HTTP_CONN_SUSPENDED;
    if (c->state == KL_HTTP_CONN_CLOSED)   /* its op ended inside it: cancelled, or a failed stream */
        return KL_HTTP_CONN_CLOSED;          /* (the release logs a committed response) */
    if (c->state == KL_HTTP_CONN_READING_BODY) return KL_HTTP_CONN_READING_BODY;

    /* Streaming response: handler already wrote chunks; the driver finishes it. */
    if (c->res.body_mode == KL_HTTP_BODY_STREAM)
        return conn_stream_handed_over(c);

    /* Standard buffered response: send it. */
    c->state = KL_HTTP_CONN_SENDING;
    return c->state;
}

/* A streaming handler invoked once its body is already over (it all came with the headers): it may
 * park all the same, so the head is copied out of read_buf first and the body deadline runs, as for a
 * body that is still to come. The reader had its on_complete, so a failed copy owes it nothing. */
static KlHttpConnState conn_invoke_streaming_complete(KlHttpConn *c) {
    if (conn_preserve_head(c) < 0)
        return kl_internal_http_conn_reject_final(c, kl_500_response, sizeof(kl_500_response) - 1);
    c->body_start_ms = kl_monotonic_ms();
    return conn_invoke_streaming_handler(c);
}

KlHttpConnState kl_internal_http_conn_on_handshake(KlHttpConn *c) {
    if (!c->tls) {
        c->state = KL_HTTP_CONN_CLOSED;
        return c->state;
    }
    /* Route the TLS socket-BIO through the connection's own socket provider, so
     * TLS I/O matches the connection's stack (e.g. lwIP) without per-app config.
     * Idempotent: a pointer store the backend consults on the readiness path. */
    if (c->tls->set_socket_provider)
        c->tls->set_socket_provider(c->tls, conn_sp(c));
    KlTlsResult r = c->tls->handshake(c->tls, c->stream.fd);
    c->last_active_ms = kl_monotonic_ms();
    switch (r) {
        case KL_TLS_OK:
            c->tls_want = 0;
            /* Check ALPN for HTTP/2 negotiation */
            if (c->h2_config && c->tls->alpn_protocol) {
                const char *proto = c->tls->alpn_protocol(c->tls);
                const KlHttp2ServerHooks *h2h = kl_internal_http2_server_hooks();
                if (proto && proto[0] == 'h' && proto[1] == '2' &&
                    proto[2] == '\0' && h2h && h2h->upgrade) {
                    int hr = h2h->upgrade(c, c->router, c->h2_config,
                                          NULL, 0);
                    if (hr == KL_HTTP_CONN_HTTP2) {
                        c->state = KL_HTTP_CONN_HTTP2;
                        return c->state;
                    }
                }
            }
            c->state = KL_HTTP_CONN_READING;
            return c->state;
        case KL_TLS_WANT_READ:
            c->tls_want = KL_EVENT_READ;
            return KL_HTTP_CONN_TLS_HANDSHAKE;
        case KL_TLS_WANT_WRITE:
            c->tls_want = KL_EVENT_WRITE;
            return KL_HTTP_CONN_TLS_HANDSHAKE;
        case KL_TLS_ERROR:
            c->state = KL_HTTP_CONN_CLOSED;
            return c->state;
    }
    c->state = KL_HTTP_CONN_CLOSED;
    return c->state;
}

/* Receive exactly want bytes the caller already peeked (they are queued on the socket) into dst. */
static int conn_proxy_consume(KlHttpConn *c, char *dst, size_t want) {
    while (want > 0) {
        kl_ssize_t rd = kl_stream_recv(&c->stream, dst, want);
        if (rd < 0 && kl_stream_io_status(&c->stream) == KL_IO_INTERRUPTED) continue;
        if (rd <= 0 || (size_t)rd > want) return -1;
        dst += rd;
        want -= (size_t)rd;
    }
    return 0;
}

/* Readiness PROXY-header phase. read_buf[0..read_len] holds the header bytes earlier ticks
 * received; the socket holds the rest. The queued bytes are peeked onto the end of read_buf and the
 * whole run is parsed by kl_internal_http_conn_ingest_proxy (the completion path's parser), then
 * exactly the header's bytes are received off the socket:
 *   - incomplete: every peeked byte belongs to the header, so all of them are received into
 *     read_buf (the socket is left empty, and READ fires again only when more bytes arrive);
 *   - complete: only the rest of the header is received; what follows it stays queued on the
 *     socket for the TLS handshake (which reads the socket) or the HTTP read, and read_buf is
 *     emptied;
 *   - not a PROXY header: nothing more is received. Bytes received by earlier ticks (a prefix of a
 *     signature, "PRO" of "PROPFIND") stay in read_buf as the start of the HTTP head; on a TLS
 *     connection such bytes cannot begin a handshake, and the connection closes.
 * The run is bounded by KL_PROXY_HEADER_MAX (ingest_proxy rejects an incomplete header that long). */
int kl_internal_http_conn_read_proxy_header(KlHttpConn *c) {
    size_t have = c->stream.read_len;
    if (have >= KL_PROXY_HEADER_MAX || c->stream.read_cap < KL_PROXY_HEADER_MAX) return -1;
    char *tail = c->stream.read_buf + have;
    kl_ssize_t n;
    do {
        n = kl_stream_recv_peek(&c->stream, tail, KL_PROXY_HEADER_MAX - have);
    } while (n < 0 && kl_stream_io_status(&c->stream) == KL_IO_INTERRUPTED);
    if (n < 0)
        return (kl_stream_io_status(&c->stream) == KL_IO_WOULD_BLOCK) ? 0 : -1;
    if (n == 0 || (size_t)n > KL_PROXY_HEADER_MAX - have)
        return -1;   /* peer closed before completing a header */

    int r = kl_internal_http_conn_ingest_proxy(c, have + (size_t)n);
    if (r == -1)
        return -1;                                     /* malformed / oversized */
    if (r == -2) {                                     /* incomplete: take every byte queued */
        if (conn_proxy_consume(c, tail, (size_t)n) < 0) return -1;
        c->stream.read_len = have + (size_t)n;
        return 0;
    }
    if (r == 0) {                                      /* not a PROXY header */
        if (have > 0 && c->tls) return -1;
        return 1;
    }
    /* A complete header: its first `have` bytes were received already (an incomplete header is
     * longer than any run that parsed as incomplete). */
    if ((size_t)r <= have || (size_t)r > have + (size_t)n) return -1;
    if (conn_proxy_consume(c, tail, (size_t)r - have) < 0) return -1;
    c->stream.read_len = 0;
    return 1;
}

/* Model-blind PROXY-header ingest for the completion path: parse a PROXY header from bytes
 * already received into read_buf[0..len] (by an overlapped recv, or by the readiness counterpart
 * above, which receives the header's bytes into read_buf as they arrive). On a real header sets c->stream.peer_addr as
 * KL_HTTP_PEER_PROXY. Returns the number of leading header bytes to consume (0 = not a PROXY header,
 * proceed with all bytes as HTTP/TLS), -1 on malformed/oversized, or -2 if more bytes are needed
 * (the caller posts another recv). */
int kl_internal_http_conn_ingest_proxy(KlHttpConn *c, size_t len) {
    KlSockAddr peer;
    size_t consumed = 0;
    const KlProxyHooks *ph = kl_internal_proxy_hooks();
    if (!ph || !ph->parse) return 0;   /* PROXY module not linked: no header */
    KlProxyResult r = ph->parse((const uint8_t *)c->stream.read_buf, len,
                                &consumed, &peer);
    switch (r) {
        case KL_PROXY_NEED_MORE:
            /* A PROXY header can't exceed KL_PROXY_HEADER_MAX; still incomplete past that is
             * malformed (also bounds the wait against a slow/withholding sender). */
            return (len >= KL_PROXY_HEADER_MAX) ? -1 : -2;
        case KL_PROXY_INVALID:
            return -1;
        case KL_PROXY_NONE:
            return 0;   /* not a PROXY header: proceed with all buffered bytes */
        case KL_PROXY_OK:
            if (kl_sockaddr_family(&peer) != KL_AF_UNSPEC) {
                c->stream.peer_addr = peer;
                c->peer_source = KL_HTTP_PEER_PROXY;
            }
            return (int)consumed;
    }
    return -1;
}

/*
 * Null-terminate method, path, query, and all header name/value strings
 * in-place in read_buf.  The byte after each string is an HTTP syntax
 * char (\r, :, ?, space) that is never read again post-parse.
 */
static void conn_null_terminate_headers(KlHttpConn *c) {
    c->stream.read_buf[(size_t)(c->req.method - c->stream.read_buf) + c->req.method_len] = '\0';
    c->stream.read_buf[(size_t)(c->req.path - c->stream.read_buf) + c->req.path_len] = '\0';
    if (c->req.query)
        c->stream.read_buf[(size_t)(c->req.query - c->stream.read_buf) + c->req.query_len] = '\0';
    for (int i = 0; i < c->req.num_headers; i++) {
        c->stream.read_buf[(size_t)(c->req.headers[i].name - c->stream.read_buf) + c->req.headers[i].name_len] = '\0';
        c->stream.read_buf[(size_t)(c->req.headers[i].value - c->stream.read_buf) + c->req.headers[i].value_len] = '\0';
    }
}

/*
 * Unified request dispatch: route match, middleware, WS/H2 upgrade, body handling.
 * Called from both HEADERS_OK (has_leftover=true with leftover data) and
 * PARSE_OK (has_leftover=false, complete request with no body).
 */
static KlHttpConnState conn_dispatch_request_body(KlHttpConn *c, KlHttpRouter *router,
                                               const char *leftover_buf, size_t leftover_len);

/* The dispatch calls the handler and feeds the body bytes read with the headers to the reader's
 * on_data, either of which may end an async op: this frame then drives or closes the connection
 * (see dispatch_depth). */
static KlHttpConnState conn_dispatch_request(KlHttpConn *c, KlHttpRouter *router,
                                          const char *leftover_buf,
                                          size_t leftover_len) {
    KlHttpFrame outer = kl_http_conn_frame_enter(c);
    KlHttpConnState st = conn_dispatch_request_body(c, router, leftover_buf, leftover_len);
    kl_http_conn_frame_leave(c, outer);
    return st;
}

static KlHttpConnState conn_dispatch_request_body(KlHttpConn *c, KlHttpRouter *router,
                                               const char *leftover_buf,
                                               size_t leftover_len) {
    /* Null-terminate the parsed request fields in read_buf so handlers get valid
     * C strings. Done here in the shared core (not at the call sites) so the
     * readiness and completion paths can't drift; the completion driver reaches
     * this via kl_internal_http_conn_dispatch_request. Idempotent + confined to the header
     * region (before any leftover body at read_buf + consumed). */
    conn_null_terminate_headers(c);

    /* Body bytes that arrived with the headers belong to this request's body: account them, as the
     * body phase does (kl_internal_http_conn_ingest_body), so a drain that starts later knows how much is
     * still outstanding. Every byte read counts, as in the body phase: the count is consulted only
     * by kl_internal_http_conn_begin_drain, which runs only once keep-alive is off (a rejection, or
     * Connection: close), and there bytes past the declared length are an over-send to drain
     * rather than reset away. Capping at Content-Length while keep-alive was still on hid exactly
     * that over-send when the request was then rejected early. Chunked framing is the decoder's to
     * finish (request_body_complete below). */
    if (leftover_len > 0)
        c->request_body_received += (uint64_t)leftover_len;

    /* Route match */
    c->route_result = kl_http_router_match(router,
                                       c->req.method, c->req.method_len,
                                       c->req.path, c->req.path_len,
                                       &c->route, c->params,
                                       &c->num_params);

    /* Expose route params on request for handlers */
    memcpy(c->req.params, c->params,
           sizeof(KlHttpParam) * (size_t)c->num_params);
    c->req.num_params = c->num_params;

    /* Init response and run pre-body middleware */
    if (conn_init_response(c) < 0) {
        c->state = KL_HTTP_CONN_CLOSED;
        return c->state;
    }
    if (kl_http_router_run_middleware(router, &c->req, &c->res) != 0) {
        /* Middleware short-circuited: body may be unread */
        conn_end_keepalive(c);
        if (c->res.body_mode == KL_HTTP_BODY_STREAM)
            return conn_stream_handed_over(c);   /* then the drain: the body may be unread */
        c->state = KL_HTTP_CONN_SENDING;
        return c->state;
    }

    /* Match post-body middleware now, while req->method and req->path are intact: a body read
     * reuses read_buf from offset 0 and overwrites the request line they point into. */
    c->post_mw_matched = kl_internal_http_router_post_match(router, &c->req);

    /* WebSocket upgrade: branch before body reading. A request whose keep-alive a frame ended
     * (kl_http_request_end_keepalive, from pre-body middleware) takes the branch too, and the
     * handshake refuses it there (kl_internal_ws_server_upgrade): the connection must not live on. */
    const KlWsServerHooks *wsh = kl_internal_ws_server_hooks();
    if (c->route_result == 200 && c->route &&
        c->route->ws_config && wsh && wsh->upgrade) {
        c->state = (KlHttpConnState)wsh->upgrade(
            c, leftover_buf, leftover_len);
        return c->state;
    }

    /* HTTP/2 cleartext upgrade (Upgrade: h2c). Cleartext only (RFC 7540 3.2): over TLS, HTTP/2 is
     * chosen by ALPN, and an h2c Upgrade is ignored (the request is served as HTTP/1.1). A request
     * whose keep-alive a frame ended is not upgraded either: as when the upgrade is declined, it is
     * served over HTTP/1.1, and the connection ends after its response. */
    if (c->h2_config != NULL && !c->tls && !c->keepalive_ended) {
        size_t ug_len;
        const char *ug = kl_http_request_header_len(
            &c->req, "Upgrade", &ug_len);
        const KlHttp2ServerHooks *h2h = kl_internal_http2_server_hooks();
        if (ug && ug_len == 3 &&
            kl_ascii_strncasecmp(ug, "h2c", 3) == 0 && h2h && h2h->upgrade_from_h1) {
            int st = h2h->upgrade_from_h1(c, router, c->h2_config,
                                          leftover_buf, leftover_len);
            if (st != KL_HTTP2_UPGRADE_DECLINED) {
                c->state = (KlHttpConnState)st;
                return c->state;
            }
            /* Declined: serve the request over HTTP/1.1, as if no Upgrade was asked for. */
        }
    }

    /* Determine if there's a body to read */
    int has_body = (c->req.content_length > 0 || c->req.chunked);

    /* The server's body limit (max_body_size) holds for every route, with a body reader or
     * without. A declared Content-Length past it is refused here, before a reader is made (no
     * factory, no 100 Continue, no handler): 413, then the drain. A chunked body is counted as it
     * is decoded (kl_internal_http1_chunked_decode_used), and refused when the limit is crossed. A reader
     * may enforce a tighter limit of its own. */
    if (has_body && !c->req.chunked &&
        c->max_body_size > 0 &&
        c->req.content_length > c->max_body_size) {
        return kl_internal_http_conn_reject_final(c, kl_413_response, sizeof(kl_413_response) - 1);
    }

    if (has_body && c->route && c->route->body_reader) {
        /* Create body reader: factory can inspect headers */
        KlHttpBodyReader *br = c->route->body_reader(
            c->stream.alloc, &c->req, c->route->user_data);
        if (!br) {
            /* Factory declined the request: documented 415 + close. */
            return kl_internal_http_conn_reject_final(c, kl_415_response, sizeof(kl_415_response) - 1);
        }
        if (!body_reader_vtable_valid(br)) {
            /* A non-NULL reader missing a required op is an implementation/config
             * fault, not unsupported media: 500 + close. Guard destroy (it may be
             * the missing op) before discarding the reader. */
            if (br->destroy) br->destroy(br);
            return kl_internal_http_conn_reject_final(c, kl_500_response, sizeof(kl_500_response) - 1);
        }
        c->req.body_reader = br;

        /* Send 100 Continue if client expects it */
        size_t expect_len;
        const char *expect = kl_http_request_header_len(
            &c->req, "Expect", &expect_len);
        if (expect && expect_len == 12 &&
            kl_ascii_strncasecmp(expect, "100-continue", 12) == 0 &&
            conn_write_all(c, kl_100_continue, sizeof(kl_100_continue) - 1) < 0) {
            /* Not written in full: part of it may be on the wire, or (TLS) a record the engine
             * still holds would go out ahead of the next write. The stream cannot carry a response
             * any more: close, telling the reader its body will not come. */
            conn_body_error(c, 0);
            conn_end_keepalive(c);
            c->state = KL_HTTP_CONN_CLOSED;
            return c->state;
        }

        /* v2.2.0+ ── streaming_async routes: invoke the handler BEFORE
         * feeding any leftover body bytes. The handler is expected to
         * yield on NEED_DATA (empty buffer); the body reader's on_data
         * callback will then resume it for the leftover AND subsequent
         * socket reads, giving the handler a chance to catch parser
         * errors that fire inside on_data, including caps that hit
         * on the very first byte chunk. */
        if (c->route->streaming_handler && c->route->streaming_async) {
            /* streaming_async implies streaming_handler; enforced by
             * kl_http_router_add_streaming_async. Assert here to catch
             * downstream API misuse (direct KlHttpRoute mutation) in
             * debug builds without runtime cost in release. */
            assert(c->route->streaming_handler);
            /* Keep the head first: the handler may suspend (kl_async_suspend) and, on resume, ask
             * for the body (kl_http_request_await_body), which is then read into read_buf over a
             * head its request still points at. Nothing has reached the reader yet, so a failed
             * copy can still end it the documented way. */
            if (conn_preserve_head(c) < 0) {
                conn_body_error(c, 500);
                /* No handler has run yet: the request is not being handled, so its on_error can
                 * neither answer it (kl_http_request_send_response) nor suspend it
                 * (kl_async_suspend), and the connection is still in its head phase. The server
                 * answers. */
                return kl_internal_http_conn_reject_final(c, kl_500_response, sizeof(kl_500_response) - 1);
            }
            /* The body phase starts here, for a handler that suspends as much as for one that
             * parks: a resume that awaits the body feeds this request's decoder, under this
             * request's deadline (a reused slot holds the previous request's of both). */
            if (c->req.chunked) kl_http1_chunked_init(&c->chunked_dec);
            c->body_start_ms = kl_monotonic_ms();
            KlHttpConnState s = conn_invoke_streaming_handler(c);
            if (s == KL_HTTP_CONN_READING_BODY && kl_internal_http_conn_resumed_this_iteration(c)) {
                /* The handler's own suspension was completed in its frame and the resume awaits the
                 * body: body input is processed in a subsequent iteration, as for any resume. Keep
                 * the bytes read with the headers as the suspended branch below does; the carry pass
                 * feeds them first. */
                if (leftover_len > 0) memmove(c->stream.read_buf, leftover_buf, leftover_len);
                c->stream.read_len = leftover_len;
                c->body_kept = leftover_len;
                kl_internal_http_conn_carry_mark(c);
                return s;
            }
            if (s == KL_HTTP_CONN_SUSPENDED) {
                /* Suspended before any body byte reached the reader. Keep the bytes read with the
                 * headers at the front of read_buf (the head was copied out above), so a resume
                 * that awaits the body feeds them before reading on (kl_internal_http_conn_resume_body).
                 * With none, the body window is empty: a receive the resume posts lands at
                 * read_buf[0], not behind the request head. */
                conn_keep_body(c, leftover_buf, leftover_len);
            }
            if (s != KL_HTTP_CONN_READING_BODY) {
                /* Handler completed synchronously (sent a response,
                 * suspended for async I/O, or emitted a streaming
                 * response) without parking on the body reader. The
                 * leftover bytes, and any subsequent body bytes still
                 * in the kernel buffer, are now stranded: nothing in
                 * the conn state machine will drain them. Force
                 * keep-alive off so the connection closes after the
                 * response sends, instead of bleeding stale body bytes
                 * into a re-used connection's next request. Mirror of
                 * the post-handler force-off at the READING_BODY rc<0
                 * and SENDING/CLOSED branches below. */
                conn_end_keepalive(c);
                return s;
            }
            /* Handler parked. Fall through to leftover processing
             * which will resume it via the body reader's on_data. */
        }

        /* Body bytes read with the head that no reader callback has had: the read was paused before
         * the feed (a factory or a parked handler paused it), or a callback stopped the feed. They
         * are kept behind the head until the body phase starts, then at read_buf[0]. */
        const char *kept_buf = NULL;
        size_t kept_len = 0;

        /* Parse leftover body data in-place (no memmove) */
        if (c->req.chunked) kl_http1_chunked_init(&c->chunked_dec);
        if (leftover_len > 0 && c->stream.read_paused) {
            kept_buf = leftover_buf;
            kept_len = leftover_len;
        } else if (c->req.chunked) {
            if (leftover_len > 0) {
                size_t used = leftover_len;
                ConnBodyFeed feed = { c, c->state, c->carry_resume_iter };
                int rc = kl_internal_http1_chunked_decode_used(&c->chunked_dec,
                            leftover_buf, leftover_len,
                            c->req.body_reader, &used, conn_body_feed_stop, &feed,
                            c->max_body_size);
                if (rc == 1) conn_note_overrun(c, leftover_buf + used, leftover_len - used);
                if (rc == KL_HTTP1_CHUNKED_STOPPED) {
                    kept_buf = leftover_buf + used;
                    kept_len = leftover_len - used;
                }
                if (rc < 0) {
                    conn_body_error(c, 413);
                    /* Honour the state the on_error left (or an on_data before
                     * it): a structured answer it selected (SENDING), a
                     * suspension preparing one (SUSPENDED), or a close; the
                     * rest of the body stays unread, so no keep-alive. */
                    if (c->route->streaming_handler &&
                        (c->state == KL_HTTP_CONN_SENDING ||
                         c->state == KL_HTTP_CONN_CLOSED ||
                         c->state == KL_HTTP_CONN_SUSPENDED)) {
                        conn_end_keepalive(c);
                        return c->state;
                    }
                    /* Bytes that came with the headers fail as they would in a later read: 413,
                     * then the drain (closing outright reset the client with no response). */
                    return kl_internal_http_conn_reject_final(c, kl_413_response, sizeof(kl_413_response) - 1);
                }
                if (rc == 1) {
                    c->request_body_complete = 1;   /* terminal chunk in the leftover */
                    if (conn_body_complete(c)) {
                        if (c->route->streaming_handler) {
                            /* For streaming_async: handler was invoked
                             * above and may have completed during the
                             * on_data + on_complete chain; return its
                             * state. Otherwise: invoke now (legacy). */
                            if (c->route->streaming_async)
                                return c->state;
                            return conn_invoke_streaming_complete(c);
                        }
                        return conn_run_post_middleware_and_handle(c, router);
                    }
                    /* on_complete owed: the body phase below waits for the resume that delivers it */
                }
            }
        } else if (leftover_len > 0) {
            size_t body_consumed = 0;
            c->request_body_complete = conn_body_framing_complete(c);   /* before on_complete runs */
            KlHttp1ParseResult bpr = c->parser->parse(
                c->parser, &c->req,
                leftover_buf, leftover_len,
                &body_consumed);
            if (bpr != KL_HTTP1_PARSE_OK) c->request_body_complete = 0;
            if (bpr == KL_HTTP1_PARSE_OK && body_consumed < leftover_len)
                conn_note_overrun(c, leftover_buf + body_consumed, leftover_len - body_consumed);

            if (bpr == KL_HTTP1_PARSE_ERROR) {
                conn_body_error(c, 413);
                /* Honour the state the on_error left, as the chunked
                 * path does. */
                if (c->route->streaming_handler &&
                    (c->state == KL_HTTP_CONN_SENDING ||
                     c->state == KL_HTTP_CONN_CLOSED ||
                     c->state == KL_HTTP_CONN_SUSPENDED)) {
                    conn_end_keepalive(c);
                    return c->state;
                }
                /* As in a later read: 413, then the drain. */
                return kl_internal_http_conn_reject_final(c, kl_413_response, sizeof(kl_413_response) - 1);
            }
            if (bpr == KL_HTTP1_PARSE_OK) {
                c->request_body_complete = 1;       /* the leftover held the whole body */
                if (!c->body_complete_owed) {
                    if (c->route->streaming_handler) {
                        if (c->route->streaming_async)
                            return c->state;
                        return conn_invoke_streaming_complete(c);
                    }
                    return conn_run_post_middleware_and_handle(c, router);
                }
                /* on_complete owed (the on_data that ended the body stopped delivery): the body
                 * phase below waits for the resume that delivers it */
            }
            /* INCOMPLETE: need more body data */
        }

        /* Legacy streaming-handler (not async): invoke the handler NOW
         * (after any leftover has been fed via on_data). The handler
         * will consume what's available and yield on NEED_DATA, leaving
         * the conn in KL_HTTP_CONN_READING_BODY so the event loop continues
         * pumping on_data. Async routes already invoked above. */
        if (c->route->streaming_handler && !c->route->streaming_async) {
            KlHttpConnState s = conn_invoke_streaming_handler(c);
            if (s != KL_HTTP_CONN_READING_BODY) {
                /* Answered without the kept bytes: keep them for the drain's framing. */
                if (kept_len > 0 && conn_preserve_head(c) == 0) conn_keep_body(c, kept_buf, kept_len);
                return s;
            }
        }
        /* An async handler resumed by on_data during the leftover feed chose its own state (it
         * suspended, sent, or its op was cancelled): honour it, as conn_ingest_body does for
         * later reads, rather than overwrite it with READING_BODY. */
        if (c->route->streaming_async) {
            if (c->state == KL_HTTP_CONN_SUSPENDED) {
                /* The bytes read with the headers that the reader has not had (the feed stopped
                 * when it suspended) start the body window a resume reads into (the head is
                 * preserved); with none, it starts empty. */
                conn_keep_body(c, kept_buf, kept_len);
                return c->state;
            }
            if (c->state == KL_HTTP_CONN_SENDING || c->state == KL_HTTP_CONN_CLOSED) {
                conn_keep_body(c, kept_buf, kept_len);   /* for the drain's framing */
                conn_end_keepalive_answered(c);
                return c->state;
            }
        }

        if (conn_preserve_head(c) < 0) {      /* the body is about to reuse read_buf */
            /* The reader (and a legacy streaming handler parked on it) ends with on_error, as on
             * any other failure mid-body, not with only destroy at release. */
            conn_body_error(c, 500);
            /* Honour the state the on_error left (an answer it selected, a suspension, a close), as
             * every other body-error site does, rather than write a second response after it. */
            if (c->route->streaming_handler &&
                (c->state == KL_HTTP_CONN_SENDING || c->state == KL_HTTP_CONN_CLOSED ||
                 c->state == KL_HTTP_CONN_SUSPENDED)) {
                conn_end_keepalive(c);
                return c->state;
            }
            return kl_internal_http_conn_reject_final(c, kl_500_response, sizeof(kl_500_response) - 1);
        }
        conn_keep_body(c, kept_buf, kept_len);   /* the body window: the kept bytes, or empty */
        c->body_start_ms = kl_monotonic_ms();
        c->state = KL_HTTP_CONN_READING_BODY;
        /* A legacy streaming handler that ran after the feed stopped may have un-paused the read:
         * nothing else would feed the kept bytes, or deliver an owed on_complete (no receive comes
         * for bytes already read). */
        if ((c->body_kept || c->body_complete_owed) && !c->stream.read_paused)
            return kl_internal_http_conn_resume_body(c);
        return c->state;

    } else if (!has_body) {
        /* No body: header pointers valid, process immediately.
         * Streaming routes still run the handler (with req->body_reader
         * == NULL); they're expected to detect and handle gracefully.
         * Skipping the streaming branch here would silently bypass the
         * handler for CL:0 streaming requests, degenerate but real. */
        conn_note_overrun(c, leftover_buf, leftover_len);   /* every byte after the head: the next request */
        if (c->route && c->route->streaming_handler)
            return conn_invoke_streaming_handler(c);
        return conn_run_post_middleware_and_handle(c, router);

    } else {
        /* Body present but no reader: discard body (a Content-Length past max_body_size was
         * refused above, as for a reader route) */

        if (c->req.chunked) {
            kl_http1_chunked_init(&c->chunked_dec);
            if (leftover_len > 0) {
                size_t used = leftover_len;
                /* No reader to protect: the limit is checked after the decode (below), which
                 * leaves the decoder framing the body for the drain that follows a 413. */
                int rc = kl_internal_http1_chunked_decode_used(&c->chunked_dec,
                            leftover_buf, leftover_len, NULL, &used, NULL, NULL, 0);
                if (rc == 1) conn_note_overrun(c, leftover_buf + used, leftover_len - used);
                if (rc < 0) {
                    /* Bytes that came with the headers fail as they would in a later read: 413,
                     * then the drain (closing outright reset the client with no response). */
                    return kl_internal_http_conn_reject_final(c, kl_413_response, sizeof(kl_413_response) - 1);
                }
                if (c->max_body_size > 0 &&
                    c->chunked_dec.total_body > c->max_body_size) {
                    return kl_internal_http_conn_reject_final(c, kl_413_response, sizeof(kl_413_response) - 1);
                }
                if (rc == 1) {
                    c->request_body_complete = 1;   /* terminal chunk in the leftover */
                    return conn_run_post_middleware_and_handle(c, router);
                }
            }
        } else if (leftover_len > 0) {
            size_t body_consumed = 0;
            KlHttp1ParseResult bpr = c->parser->parse(
                c->parser, &c->req,
                leftover_buf, leftover_len,
                &body_consumed);
            if (bpr == KL_HTTP1_PARSE_OK && body_consumed < leftover_len)
                conn_note_overrun(c, leftover_buf + body_consumed, leftover_len - body_consumed);

            if (bpr == KL_HTTP1_PARSE_ERROR) {
                /* As in a later read: 413, then the drain. */
                return kl_internal_http_conn_reject_final(c, kl_413_response, sizeof(kl_413_response) - 1);
            }
            if (bpr == KL_HTTP1_PARSE_OK) {
                c->request_body_complete = 1;       /* the leftover held the whole body */
                return conn_run_post_middleware_and_handle(c, router);
            }
        }

        if (conn_preserve_head(c) < 0)        /* the body is about to reuse read_buf */
            return kl_internal_http_conn_reject_final(c, kl_500_response, sizeof(kl_500_response) - 1);
        c->stream.read_len = 0;
        c->body_start_ms = kl_monotonic_ms();
        c->state = KL_HTTP_CONN_READING_BODY;
        return c->state;
    }
}

/* read_buf holds only one empty line ("\r\n", a bare "\n", or a "\r" still waiting for its "\n"):
 * RFC 9112 2.2, a server SHOULD ignore at least one before a request-line, on any connection. */
static int conn_lone_empty_line(const KlHttpConn *c) {
    return ((c->stream.read_len == 1 &&
             (c->stream.read_buf[0] == '\r' || c->stream.read_buf[0] == '\n')) ||
            (c->stream.read_len == 2 &&
             c->stream.read_buf[0] == '\r' && c->stream.read_buf[1] == '\n'));
}

KlHttp1ParseResult kl_internal_http_conn_parse_headers(KlHttpConn *c, const char **rest, size_t *rest_len) {
    *rest = NULL;
    *rest_len = 0;
    if (c->state != KL_HTTP_CONN_READING) return KL_HTTP1_PARSE_ERROR;   /* no head is being read */
    /* A count larger than the buffer means read_buf was reset without the parser: never feed the
     * parser from a stale offset, start the header parse over instead. */
    if (c->hdr_parsed > c->stream.read_len) {
        c->parser->reset(c->parser);
        memset(&c->req, 0, sizeof(c->req));
        c->hdr_parsed = 0;
    }
    const char *start = c->stream.read_buf + c->hdr_parsed;
    size_t len = c->stream.read_len - c->hdr_parsed;
    size_t consumed = 0;
    KlHttp1ParseResult pr = c->parser->parse(c->parser, &c->req, start, len, &consumed);
    if (consumed > len) consumed = len;           /* a parser over-report must not walk past the data */
    if (pr == KL_HTTP1_PARSE_INCOMPLETE) {
        c->hdr_parsed += consumed;                /* the parser holds its place; feed only new bytes next */
        /* A partial head starts the header deadline (once per request) if the arrival of its bytes
         * has not already (kl_internal_http_conn_note_head_bytes): the idle timeout alone is refreshed by every
         * fragment, so a head dripped a byte at a time would never time out. */
        if (c->hdr_start_ms == 0 && c->stream.read_len > 0)
            c->hdr_start_ms = kl_monotonic_ms();
        /* RFC 9112 2.2: a server SHOULD ignore an empty line received before a request, so ONE empty
         * line ("\r\n", a bare "\n", or a "\r" still waiting for its "\n") leaves any connection
         * idle (kl_internal_http_conn_idle), and on a keep-alive connection does not start the next request's
         * deadline (a first request's runs from the accept whatever arrives). Anything else, a
         * second empty line included, counts as the start of a request. */
        if (c->served_request && conn_lone_empty_line(c)) c->hdr_start_ms = 0;
    } else {
        c->hdr_parsed = 0;                        /* header phase over (dispatched, or the conn closes) */
        c->hdr_start_ms = 0;                      /* the next request's head gets a fresh deadline */
        if (pr == KL_HTTP1_PARSE_HEADERS_OK) {
            *rest = start + consumed;
            *rest_len = len - consumed;
        }
    }
    return pr;
}

int kl_internal_http_conn_tls_body_pending(const KlHttpConn *c, KlHttpConnState st) {
    /* Paused or not: the pause takes hold at the record boundary (http_request.h), as in the body
     * read loop, which drains while pending() > 0 and then stops. */
    /* Not over kept body bytes: they go to the body core first (kl_internal_http_conn_resume_body), and a
     * read lands at read_buf[0]. */
    return st == KL_HTTP_CONN_READING_BODY && c->state == KL_HTTP_CONN_READING_BODY &&
           !kl_http_conn_body_done(c) && !c->body_kept && c->tls && c->tls->pending(c->tls) > 0;
}

void kl_internal_http_conn_note_head_bytes(KlHttpConn *c, uint64_t now) {
    if (c->state == KL_HTTP_CONN_READING && c->hdr_start_ms == 0)
        c->hdr_start_ms = now;
}

/* Idle is read from read_len, which holds exactly the plaintext of the head being read: every
 * plaintext append while READING grows it (a readiness read, a completion receive, the decrypted
 * append of comp_tls_drive), no path consumes read_buf while a head is read (the parser keeps its
 * place in hdr_parsed; a grow keeps the bytes), and no received byte is dropped from it until the
 * request ends (the keep-alive reset) or the body read takes the buffer over (no longer READING).
 * Two other writes set it to 0 on a READING connection, comp_tls_drive_once when a handshake
 * completes and kl_internal_http_comp_resume when a handler yields without a response; both find it
 * already 0, so neither discards input. Ciphertext never reaches it, and what the TLS engine holds
 * decrypted is pending() below. */
int kl_internal_http_conn_idle(const KlHttpConn *c) {
    if (c->state != KL_HTTP_CONN_READING || c->carry_due) return 0;
    if (c->stream.read_len > 0 && !conn_lone_empty_line(c)) return 0;
    if (c->tls && c->tls->pending && c->tls->pending(c->tls) > 0) return 0;
    return 1;
}

KlHttpConnState kl_internal_http_conn_on_readable(KlHttpConn *c, KlHttpRouter *router) {
    c->last_active_ms = kl_monotonic_ms();

    if (c->state == KL_HTTP_CONN_READING) {
        int hdr_drains = 0;
read_more_headers: ;
        /* Read available data */
        size_t space = c->stream.read_cap - c->stream.read_len;
        if (space == 0) {
            if (c->stream.read_cap >= c->max_header_size) {
                return kl_internal_http_conn_reject_head(c, KL_HTTP_431_RESPONSE, sizeof(KL_HTTP_431_RESPONSE) - 1);
            }
            size_t new_cap = c->stream.read_cap * 2;
            if (new_cap > c->max_header_size)
                new_cap = c->max_header_size;
            if (new_cap < c->stream.read_cap || new_cap > SIZE_MAX / 2) {
                return kl_internal_http_conn_reject_head(c, KL_HTTP_431_RESPONSE, sizeof(KL_HTTP_431_RESPONSE) - 1);
            }
            char *nb = kl_realloc(c->stream.alloc, c->stream.read_buf,
                                   c->stream.read_cap, new_cap);
            if (!nb) {
                return kl_internal_http_conn_reject_head(c, KL_HTTP_431_RESPONSE, sizeof(KL_HTTP_431_RESPONSE) - 1);
            }
            c->stream.read_buf = nb;
            c->stream.read_cap = new_cap;
            /* The realloc may have moved read_buf, so every pointer the parser handed out is stale:
             * start the header parse over on the whole (moved) buffer. */
            c->parser->reset(c->parser);
            memset(&c->req, 0, sizeof(c->req));
            c->hdr_parsed = 0;
            space = c->stream.read_cap - c->stream.read_len;
        }

        kl_ssize_t nr = conn_read(c, c->stream.read_buf + c->stream.read_len, space);
        if (nr < 0 && !c->tls) {
            KlIoStatus status = kl_stream_io_status(&c->stream);
            if (status == KL_IO_WOULD_BLOCK) return c->state;
            if (status == KL_IO_INTERRUPTED) goto read_more_headers;
        }
        /* Bytes for a new request start its header deadline as soon as they are received, before
         * any of them can be parsed: plaintext, or ciphertext the TLS engine took without yet
         * yielding a record (which a spurious wakeup cannot be told apart from). */
        if (nr == 0 && c->tls) {
            kl_internal_http_conn_note_head_bytes(c, c->last_active_ms);
            return c->state;   /* TLS WANT_READ: part of a record arrived; wait for the rest */
        }
        if (nr <= 0) {
            c->state = KL_HTTP_CONN_CLOSED;
            return c->state;
        }
        kl_internal_http_conn_note_head_bytes(c, c->last_active_ms);
        c->stream.read_len += (size_t)nr;

        /* HTTP/2 connection preface detection (before HTTP/1.1 parser) */
        if (c->h2_config != NULL) {
            /* Size deduced (25 incl. NUL) so newer compilers don't warn
             * under -Wunterminated-string-initialization; the 24-byte
             * preface is compared with explicit length 24 below. */
            static const char h2_preface[] =
                "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
            if (c->stream.read_len >= 24) {
                if (memcmp(c->stream.read_buf, h2_preface, 24) == 0) {
                    /* Hand the session the FULL preface (magic included); the
                     * session's HTTP/2 engine consumes the client connection
                     * preface itself, matching the ALPN-h2 and h2c-Upgrade paths
                     * where the magic arrives on the stream normally. */
                    const KlHttp2ServerHooks *h2hp = kl_internal_http2_server_hooks();
                    if (!h2hp || !h2hp->upgrade)
                        return c->state;   /* HTTP/2 not linked: stay HTTP/1.1 */
                    c->state = (KlHttpConnState)h2hp->upgrade(
                        c, router, c->h2_config,
                        c->stream.read_buf, c->stream.read_len);
                    return c->state;
                }
                /* Not a preface: fall through to HTTP/1.1 parser */
            } else if (memcmp(c->stream.read_buf, h2_preface, c->stream.read_len) == 0) {
                /* Partial preface match: wait for more data */
                return KL_HTTP_CONN_READING;
            }
        }

        /* Try parsing (only the bytes the parser has not seen yet) */
        const char *rest = NULL;
        size_t rest_len = 0;
        KlHttp1ParseResult pr = kl_internal_http_conn_parse_headers(c, &rest, &rest_len);

        if (pr == KL_HTTP1_PARSE_INCOMPLETE) {
            /* A max_header_size below the read buffer's size is reached before the buffer fills. */
            if (c->stream.read_len >= c->max_header_size)
                return kl_internal_http_conn_reject_head(c, KL_HTTP_431_RESPONSE, sizeof(KL_HTTP_431_RESPONSE) - 1);
            /* TLS may buffer multiple records; drain before re-arming */
            if (c->tls && c->tls->pending(c->tls) > 0
                && ++hdr_drains < KL_TLS_DRAIN_MAX)
                goto read_more_headers;
            return KL_HTTP_CONN_READING;
        }
        if (pr == KL_HTTP1_PARSE_ERROR)
            return kl_internal_http_conn_reject_head(c, KL_HTTP_400_RESPONSE, sizeof(KL_HTTP_400_RESPONSE) - 1);

        if (pr == KL_HTTP1_PARSE_HEADERS_OK) {
            KlHttpConnState st = conn_dispatch_request(c, router, rest, rest_len);
            /* The header read stopped at the free buffer, so the engine may still hold the rest
             * of the record (the body's start) decrypted. The socket will not report it again:
             * read the body on now. */
            if (kl_internal_http_conn_tls_body_pending(c, st) && !kl_internal_http_conn_resumed_this_iteration(c))
                return kl_internal_http_conn_on_readable(c, router);
            return st;
        }

        if (pr == KL_HTTP1_PARSE_OK) {
            return conn_dispatch_request(c, router, NULL, 0);
        }

        c->state = KL_HTTP_CONN_CLOSED;
        return c->state;

    } else if (c->state == KL_HTTP_CONN_READING_BODY) {
        /* The body is over and its answer pending: nothing is read. The report may be one captured
         * before that; one that is a hang-up is the dispatch's to act on (http_server.c). */
        if (kl_http_conn_body_done(c) && !c->body_kept && !c->body_complete_owed) return c->state;
        /* An owed on_complete with nothing kept (the body ended in a feed that stopped): delivered
         * by this drive, once not paused. */
        if (!c->body_kept && c->body_complete_owed)
            return c->stream.read_paused ? c->state : kl_internal_http_conn_resume_body(c);
        /* Kept body bytes go to the body core before anything is read over them. While the read is
         * paused they wait, and a report (a reset, which a registration with no interest still
         * gives, or a report captured before the pause took hold) is read behind them: received,
         * kept, delivered to no callback, so a reset is still seen at once and the body cut. (The end
         * of input, a FIN, is not reported while paused: the read deadline ends that.) */
        if (c->body_kept && !c->stream.read_paused) {
            /* Unpaused: they are the oldest body input. Every drive of the body feeds them first
             * (the carry pass, or a read event once a resume re-armed READ), and reads only after. */
            KlHttpConnState kst = kl_internal_http_conn_resume_body(c);
            if (kst != KL_HTTP_CONN_READING_BODY || kl_http_conn_body_read_stopped(c) || c->body_kept)
                return kst;
            /* A suspension of this request completed inside on_data: the rest waits for a
             * subsequent iteration (the transition marks what the engine holds). */
            if (kl_internal_http_conn_resumed_this_iteration(c)) return kst;
        } else if (c->body_kept) {
            size_t room = c->stream.read_cap - c->body_kept;
            if (room == 0) {
                /* No room behind them: look at the connection without taking anything, so a reset
                 * (which a registration with no interest still reports, on every wait) ends it now
                 * instead of being reported again and again; an end of input found here ends it too. */
                uint8_t probe;
                kl_ssize_t pk = kl_sock_recv_peek(conn_sp(c), c->stream.fd, &probe, 1);
                /* Input waiting behind them (the un-pause reads it), unless the connection has
                 * failed under it: a reset leaves its error pending with the input still queued. */
                int so_err = 0;
                if (pk > 0 && (kl_sock_get_so_error(conn_sp(c), c->stream.fd, &so_err) != 0 || so_err == 0))
                    return c->state;
                if (pk < 0) {
                    KlIoStatus ps = kl_sock_io_status(conn_sp(c));
                    if (ps == KL_IO_WOULD_BLOCK || ps == KL_IO_INTERRUPTED) return c->state;
                }
                c->state = KL_HTTP_CONN_CLOSED;       /* end of input, a reset, a failed peek */
                kl_internal_http_conn_body_cut(c);
                return c->state;
            }
            kl_ssize_t nk = conn_read(c, c->stream.read_buf + c->body_kept, room);
            if (nk < 0 && !c->tls) {
                KlIoStatus ks = kl_stream_io_status(&c->stream);
                if (ks == KL_IO_WOULD_BLOCK || ks == KL_IO_INTERRUPTED) return c->state;
            }
            if (nk == 0 && c->tls) return c->state;   /* TLS WANT_READ */
            if (nk <= 0) {
                c->state = KL_HTTP_CONN_CLOSED;       /* end of input, a reset, a failed read */
                kl_internal_http_conn_body_cut(c);
                return c->state;
            }
            c->request_body_received += (uint64_t)nk;
            c->body_kept += (size_t)nk;
            c->stream.read_len = c->body_kept;
            return c->state;
        }
        int body_drains = 0;
read_more_body: ;
        /* Transport: sliding window read into the start of the buffer, then feed
         * the model-blind body core. On TLS, drain buffered records before
         * re-arming (the socket won't signal readable again). */
        kl_ssize_t nr = conn_read(c, c->stream.read_buf, c->stream.read_cap);
        if (nr < 0 && !c->tls) {
            KlIoStatus status = kl_stream_io_status(&c->stream);
            if (status == KL_IO_WOULD_BLOCK) return c->state;
            if (status == KL_IO_INTERRUPTED) goto read_more_body;
        }
        if (nr == 0 && c->tls)
            return c->state;   /* TLS WANT_READ: part of a record arrived; wait for the rest */
        if (nr <= 0) {
            c->state = KL_HTTP_CONN_CLOSED;     /* end of input, a reset, a failed read: committed */
            kl_internal_http_conn_body_cut(c);           /* then the reader is told */
            return c->state;
        }
        KlHttpConnState bst = kl_internal_http_conn_ingest_body(c, (size_t)nr);
        /* Drain the decrypted record even when on_data paused: the socket will not signal these bytes
         * again, so the pause takes hold at the record boundary (http_request.h, pause semantics). */
        if (kl_internal_http_conn_tls_body_pending(c, bst) && !kl_internal_http_conn_resumed_this_iteration(c) &&
            ++body_drains < KL_TLS_DRAIN_MAX)
            goto read_more_body;
        return bst;
    }

    return c->state;
}

/* ── Keep-alive reset helper ─────────────────────────────────────── */

static KlHttpConnState conn_keepalive_reset(KlHttpConn *c) {
    conn_cleanup_body_reader(c);
    kl_http_response_reset(&c->res);
    /* Sealed until the next request initializes it (conn_init_response resets it again): a stale
     * producer's begin_stream between requests would otherwise put a head on the connection. Every
     * other stream call already answers CLOSED on a reset response. */
    c->res.stream_ended = 1;
    /* Unbound from the wire until then too: kl_http_response_reset keeps the transport, so a kept
     * pointer's kl_http_response_send between requests would put a whole response on the idle
     * connection, which the client reads as the answer to its next request. (end_stream already
     * refuses a reset response, whose body is not a stream, and enable_drain writes nothing.) Nothing between requests sends through the response: the next request's
     * conn_init_response binds it again, and rejections and the sweep's 408 write to the stream. */
    c->res.conn_fd = KL_INVALID_SOCKET;
    c->res.tls = NULL;
    c->parser->reset(c->parser);
    memset(&c->req, 0, sizeof(c->req));
    conn_request_body_reset(c);
    c->hdr_parsed = 0;
    c->stream.read_len = 0;
    c->served_request = 1;   /* now an idle keep-alive connection until its next request */
    /* Not under a receive still posted into it (completion). */
    if (c->stream.read_cap > KL_HTTP_CONN_READ_BUF_SIZE && !c->comp_recv_posted) {
        char *shrunk = kl_realloc(c->stream.alloc, c->stream.read_buf,
                                   c->stream.read_cap, KL_HTTP_CONN_READ_BUF_SIZE);
        if (shrunk) {
            c->stream.read_buf = shrunk;
            c->stream.read_cap = KL_HTTP_CONN_READ_BUF_SIZE;
        }
    }
    c->hdr_sent = 0;
    c->route = NULL;
    c->num_params = 0;
    c->route_result = 0;
    c->body_start_ms = 0;
    c->hdr_start_ms = 0;     /* the next request's deadline starts with its first bytes */
    c->file_io_phase = FILE_IO_IDLE;
    c->last_active_ms = kl_monotonic_ms();
    c->state = KL_HTTP_CONN_READING;
    return c->state;
}

/* A streamed response that is SENDING belongs to the connection driver alone: the handler (or the
 * resume of its async op) returned without suspending, so no producer is left to write more or to
 * end the stream. Once its outbound buffer is empty the response is over, as it is when everything
 * went out inline before the handler returned (conn_process closes it then). Waiting on for more
 * kept WRITE interest on a socket with nothing to send: a busy loop on every readiness engine, never
 * idle-timed out because each wakeup counted as activity. */
static int conn_stream_given_up(const KlHttpConn *c) {
    return c->res.body_mode == KL_HTTP_BODY_STREAM && c->res.drain_enabled &&
           !c->res.stream_ended && !kl_drain_pending(&c->res.drain);
}

/* The driver finished the response. COMPLETED unless it is a stream that failed, was left without
 * its terminating chunk (given up; a HEAD answer has none to give) or still holds output the reset
 * below discards: those did not complete, and the same three tests end keep-alive below.
 *
 * The last test (output pending in the drain) is defensive: no caller reaches it, and no test does.
 * It can only change the outcome of an ENDED stream (an unended one is FAILED by the test before it),
 * and no driver finishes an ended stream with output pending:
 *   - readiness (kl_internal_http_conn_on_writable): kl_internal_http_response_send_driven returned 0, which for a
 *     stream with a drain means kl_drain_flush emptied it and, after the drain's on_drain ran, the
 *     drain is still empty and the stream ended; or conn_stream_given_up, which requires an empty
 *     drain (and an unended stream);
 *   - completion: comp_send_stream runs only for a stream with no drain; the queue's completion
 *     (comp_tls_on_write) finishes only when a streamed response's drain is empty (its own test);
 *     comp_tls_send_stream finishes only with the queue idle, after moving the drain onto the queue
 *     with its bound lifted (comp_stream_flushing, so the move empties it or fails and closes), and
 *     a producer's on_drain that then ends the stream gets one more such move, so an ended stream
 *     leaves no backlog; a write an on_drain makes without ending the stream may stay in the drain,
 *     but that stream is unended (FAILED already);
 *   - a directly posted plaintext response (comp_on_write) is buffered or a file, never a stream.
 * It keeps an unknown from reading as delivered should a later driver path change that. */
static KlHttpAccessOutcome conn_finished_outcome(const KlHttpConn *c) {
    if (c->res.stream_error) return KL_HTTP_ACCESS_FAILED;
    if (c->res.body_mode != KL_HTTP_BODY_STREAM) return KL_HTTP_ACCESS_COMPLETED;
    if (!c->res.stream_ended && !c->res.head_request) return KL_HTTP_ACCESS_FAILED;
    if (c->res.drain_enabled && kl_drain_pending(&c->res.drain)) return KL_HTTP_ACCESS_FAILED;
    return KL_HTTP_ACCESS_COMPLETED;
}

static KlHttpConnState conn_send_complete(KlHttpConn *c) {
    conn_log_access(c, conn_finished_outcome(c));
    /* A chunked body that never got its terminating chunk has no end the client can see but the
     * connection's: never reuse it for another request. HEAD carries no body, so it is complete. */
    if (c->res.body_mode == KL_HTTP_BODY_STREAM && !c->res.stream_ended && !c->res.head_request) {
        conn_end_keepalive(c);
    }
    /* A streamed response carries no keep-alive signal in its head (kl_http_response_begin_stream
     * writes none), so an HTTP/1.0 client, for which keep-alive must be announced, reads it to the
     * end of the connection: close after it, as before streams were finished by the connection. */
    if (c->res.body_mode == KL_HTTP_BODY_STREAM &&
        c->req.version_major == 1 && c->req.version_minor == 0) {
        conn_end_keepalive(c);
    }
    /* Nor one whose response still holds output: whatever a driver's path missed (bytes written into
     * the outbound buffer after it was judged empty) would be discarded by the reset, and a cut-short
     * response must never be followed by another on the same connection. */
    if (c->res.body_mode == KL_HTTP_BODY_STREAM && c->res.drain_enabled &&
        kl_drain_pending(&c->res.drain)) {
        conn_end_keepalive(c);
    }
    /* Another request only once this one's body has ended: a request answered before all of its
     * body was read (a suspended request answered without awaiting the rest) ends with its
     * connection, through the drain below. */
    if (!kl_http_conn_body_done(c))
        conn_end_keepalive(c);
    /* Its head said the connection closes: a server reason, or the handler's own Connection: close,
     * which the head's assembly turned into close_notice (http_response.c, res_head_app_close). */
    if (c->res.close_notice)
        conn_end_keepalive(c);
    /* A response begun before a graceful drain started still ends its connection. */
    if (conn_server_draining(c))
        c->req.keep_alive = 0;
    if (c->req.keep_alive)
        return conn_keepalive_reset(c);
    /* Response fully flushed and the connection is ending. If request input may still be unread
     * (a handler that answered without consuming the body, an early rejection, a declared
     * Content-Length the client is still sending) then closing now would RST the response away, so
     * drain first (#278). kl_internal_http_conn_begin_drain returns CLOSED when nothing is outstanding, so
     * the ordinary case where the body was fully consumed is unchanged: this is gated on remaining
     * input, not on the call site. Every completion-axis caller reaches here only after the write
     * is physically retired, which is the ordering requirement for not racing teardown. */
    return kl_internal_http_conn_begin_drain(c);
}

/* ── Async file I/O state machine ────────────────────────────────── */

static KlHttpConnState conn_file_flush(KlHttpConn *c);

static KlHttpConnState conn_file_submit_read(KlHttpConn *c) {
    if (c->res.file_offset >= c->res.file_size)
        return conn_send_complete(c);

    size_t remaining = (size_t)(c->res.file_size - c->res.file_offset);
    size_t to_read = remaining < c->stream.read_cap ? remaining : c->stream.read_cap;

    /* Try zero-copy splice first (non-TLS only, buf=NULL) */
    if (!c->tls &&
        c->file_io->submit(c->file_io, c->res.file_fd, NULL,
                            to_read, c->res.file_offset,
                            c->stream.fd, c) == 0) {
        c->file_io_phase = FILE_IO_READING;
        c->state = KL_HTTP_CONN_SENDING;
        return c->state;
    }

    /* Fallback: async read into buffer */
    if (c->file_io->submit(c->file_io, c->res.file_fd, c->stream.read_buf,
                            to_read, c->res.file_offset,
                            c->stream.fd, c) < 0) {
        c->file_io_phase = FILE_IO_IDLE;
        c->state = KL_HTTP_CONN_CLOSED;
        return c->state;
    }

    c->file_io_phase = FILE_IO_READING;
    c->state = KL_HTTP_CONN_SENDING;
    return c->state;
}

static KlHttpConnState conn_file_flush(KlHttpConn *c) {
    while (c->file_io_sent < c->file_io_len) {
        kl_ssize_t nw = kl_stream_send(&c->stream, c->stream.read_buf + c->file_io_sent,
                                    c->file_io_len - c->file_io_sent);
        if (nw < 0) {
            KlIoStatus st = kl_stream_io_status(&c->stream);
            if (st == KL_IO_WOULD_BLOCK) {
                c->state = KL_HTTP_CONN_SENDING;
                return c->state;  /* wait for WRITE event */
            }
            if (st == KL_IO_INTERRUPTED) continue;
            c->file_io_phase = FILE_IO_IDLE;
            c->state = KL_HTTP_CONN_CLOSED;
            return c->state;
        }
        c->file_io_sent += (size_t)nw;
    }

    /* Buffer fully sent */
    c->res.file_offset += (uint64_t)c->file_io_len;
    c->file_io_phase = FILE_IO_IDLE;
    return conn_file_submit_read(c);  /* next chunk or finish */
}

KlHttpConnState kl_internal_http_conn_on_file_complete(KlHttpConn *c, kl_ssize_t result, int zero_copy) {
    c->last_active_ms = kl_monotonic_ms();

    if (c->file_io_phase == FILE_IO_CANCELLING) {
        c->file_io_phase = FILE_IO_IDLE;
        c->state = KL_HTTP_CONN_CLOSED;
        return c->state;
    }

    if (result <= 0) {
        c->file_io_phase = FILE_IO_IDLE;
        c->state = KL_HTTP_CONN_CLOSED;
        return c->state;
    }

    if (zero_copy) {
        /* Data already sent to socket via splice: advance offset, next chunk */
        c->res.file_offset += (uint64_t)result;
        c->file_io_phase = FILE_IO_IDLE;
        return conn_file_submit_read(c);
    }

    c->file_io_len = (size_t)result;
    c->file_io_sent = 0;
    c->file_io_phase = FILE_IO_WRITING;
    return conn_file_flush(c);
}

/* ── Writable event handler ──────────────────────────────────────── */

KlHttpConnState kl_internal_http_conn_on_writable(KlHttpConn *c) {
    c->last_active_ms = kl_monotonic_ms();

    if (c->state != KL_HTTP_CONN_SENDING) return c->state;

    /* Resume io_uring file write after EAGAIN */
    if (c->file_io_phase == FILE_IO_WRITING)
        return conn_file_flush(c);

    /* Start io_uring async file send (non-TLS only) */
    if (c->res.body_mode == KL_HTTP_BODY_FILE && !c->tls && c->file_io) {
        if (!c->res.headers_sent) {
            int r = kl_http_response_send(&c->res);
            if (r < 0) { c->state = KL_HTTP_CONN_CLOSED; return c->state; }
            if (!c->res.headers_sent) return KL_HTTP_CONN_SENDING;
        }
        if (c->res.head_request)
            return conn_send_complete(c);
        return conn_file_submit_read(c);
    }

    int r = kl_http_response_send(&c->res);
    if (r < 0) {
        c->state = KL_HTTP_CONN_CLOSED;
    } else if (r == 0 || conn_stream_given_up(c)) {
        return conn_send_complete(c);
    }
    /* r > 0: more to send, stay in SENDING state */

    return c->state;
}

/* ── Model-blind protocol core ─────────────────────────
 * Thin non-static handles onto the static helpers above, so the IOCP completion
 * driver can reuse the exact parse→route→handle→lifecycle core after a completed
 * WSARecv, without the readiness transport wrapper and without http_connection.c
 * learning which event model produced the bytes. kl_internal_http_conn_on_readable is unchanged
 * (still calls the statics directly), so the readiness path stays byte-identical.
 * See http_conn_internal.h / docs/archive/phases/phase8_iocp_design.md §4. */
KlHttpConnState kl_internal_http_conn_dispatch_request(KlHttpConn *c, KlHttpRouter *router,
                                     const char *leftover, size_t leftover_len) {
    return conn_dispatch_request(c, router, leftover, leftover_len);
}

KlHttpConnState kl_internal_http_conn_run_post_body(KlHttpConn *c, KlHttpRouter *router) {
    return conn_run_post_middleware_and_handle(c, router);
}

/* The model-blind request-body core. Feed `nread` freshly-received
 * bytes (already in read_buf[0..nread]) to the chunked decoder / body reader, apply
 * limits, honor streaming-handler transitions. Returns the next state
 * (KL_HTTP_CONN_READING_BODY = need more bytes). kl_internal_http_conn_on_readable calls this inline
 * after a recv (byte-identical); the completion driver calls it after a WSARecv:
 * same core, no event model leaked in. */
/* ── Post-rejection drain teardown (#278) ─────────────────────────────────────
 * A final response that intentionally terminates a request leaves the rest of the request body
 * unread. Closing a socket with unread received data makes TCP send RST, and the peer discards the
 * response it had already buffered, so the client sees a reset instead of the 413/431/415/500/408
 * explaining why. The invariant this restores: once Keel has committed to a final response,
 * teardown must not invalidate it merely because unread request bytes remain.
 *
 * The remedy is a half-close plus a BOUNDED, NON-BLOCKING drain. It is deliberately not applied to
 * connection closes in general: an ordinary keep-alive completion has already consumed its body,
 * and an idle/error close has no committed response to protect. */

/* Is the request framing finished? This, not a byte count, is what ends the drain: for chunked the
 * wire bytes and the decoded body differ, so only the decoder can say when the request is complete
 * (terminal chunk and trailers), and a malformed chunk is also terminal for our purposes. */
static int conn_body_framing_complete(const KlHttpConn *c) {
    if (c->request_body_complete) return 1;
    if (c->req.chunked) return 0;                   /* only the decoder can say; see conn_drain_feed */
    return (uint64_t)c->req.content_length <= c->request_body_received;
}

/* How much is still outstanding, when that is knowable. Content-Length only: an OPTIMIZATION that
 * keeps the drain from sitting out its deadline for bytes the client already finished sending.
 * Chunked reports 'unknown', so only the cap and the decoder bound it. */
static size_t conn_body_remaining_hint(const KlHttpConn *c) {
    if (c->req.chunked) return SIZE_MAX;
    if ((uint64_t)c->req.content_length <= c->request_body_received) return 0;
    uint64_t rem = (uint64_t)c->req.content_length - c->request_body_received;
    return (rem > (uint64_t)SIZE_MAX) ? SIZE_MAX : (size_t)rem;
}

/* Feed drained bytes through the REAL framing, so completion is the parser's verdict rather than a
 * byte tally. Chunked goes through the decoder with a NULL reader (decode + discard); Content-Length
 * has no encoding, so counting against the declared length IS its framing. Returns 1 when the
 * request is complete or irrecoverably malformed (both mean stop draining), 0 to keep going. */
static int conn_drain_feed(KlHttpConn *c, const char *data, size_t len) {
    c->request_body_received += (uint64_t)len;
    if (c->drain_unframed) return 0;   /* no framing to finish: bounds and EOF only */
    if (c->req.chunked) {
        /* A chunked rejection is OFTEN the decoder itself reporting an error (malformed framing, or a
         * body reader refusing), so the decoder can already be dead when the drain starts. Error is
         * therefore NOT a stop signal: broken framing yields no completion signal at all, so the byte
         * budget and deadline become the only bounds, and we must keep draining under them rather
         * than closing at once with data still unread, which is the very RST this fix exists to
         * avoid. Only a TERMINAL CHUNK (rc == 1) means the request is genuinely finished. */
        if (c->drain_framing_usable) {
            int rc = kl_http1_chunked_decode(&c->chunked_dec, data, len, NULL);
            if (rc > 0) { c->request_body_complete = 1; return 1; }
            if (rc < 0) c->drain_framing_usable = 0;   /* no oracle from here on; bounds only */
        }
        return 0;
    }
    if ((uint64_t)c->req.content_length <= c->request_body_received) {
        c->request_body_complete = 1;
        return 1;
    }
    return 0;
}

/* Drain tracing (#281). Compiled out unless -DKEEL_INTERNAL_TRACE; see src/internal_trace.h for why
 * this records rather than prints. Legend for the six slots:
 *   fd, content_length, request_body_received, drain_budget, ms_until_deadline, flags
 * where flags packs chunked | complete<<1 | framing_usable<<2. */
#define DRAIN_TRACE(c, why)                                                          \
    KL_TRACE("drain", (why), (c)->stream.fd, (c)->req.content_length,                 \
             (c)->request_body_received, (c)->drain_budget,                          \
             (int64_t)(c)->drain_deadline_ms - (int64_t)kl_monotonic_ms(),           \
             ((c)->req.chunked ? 1 : 0) | ((c)->request_body_complete ? 2 : 0)       \
                 | ((c)->drain_framing_usable ? 4 : 0))

/* The graceful end of the server's sending side, for every drain (a rejected request's, the
 * linger after an answer, a protocol that finished its connection): once the protocol's last output
 * is out, TLS close_notify after it, then the TCP half-close, while the receive side stays up for the
 * drain's bounded reads. In that order on both models:
 *   - completion: the engine writes close_notify into its ring, behind the last record; the caller's
 *     flush puts the ring on the output queue, and the half-close waits until the queue has sent it
 *     all (comp_tlsq_then_shutwr);
 *   - readiness: the engine writes close_notify to the socket. A full send buffer refuses it
 *     (WANT_WRITE): the half-close then waits too (tls_shutdown_pending), and the drain watches for
 *     writability to finish it (kl_internal_http_conn_drain_on_writable). A client that never reads leaves it
 *     pending until the drain's deadline, which then closes.
 * close_notify is sent once: the release does not send it again on a socket whose send side is shut.
 * Best effort, as the half-close is: a provider without half-close, or an engine that fails the
 * alert, still drains. */
static void conn_graceful_half_close(KlHttpConn *c) {
    if (c->tls && !c->tls_shutdown_sent) {
        KlTlsResult r = c->tls->shutdown(c->tls, c->stream.fd);
        c->tls_shutdown_sent = 1;              /* attempted: the release does not repeat it */
        if (!c->comp_driven && r == KL_TLS_WANT_WRITE) {
            c->tls_shutdown_pending = 1;       /* half-close once the alert is out */
            return;
        }
        /* Not taken (a completion engine's ring refused it, or the engine failed it): the FIN
         * follows without it, and nothing may take this end for a clean TLS shutdown. */
        if (r == KL_TLS_WANT_WRITE || r == KL_TLS_ERROR) {
            c->tls_shutdown_abandoned = 1;
            DRAIN_TRACE(c, "close-notify-not-taken");
        }
    }
    if (c->comp_driven)
        c->comp_tlsq_then_shutwr = 1;          /* once the queued output is out */
    else
        (void)kl_sock_shutdown(conn_sp(c), c->stream.fd, KL_SHUT_WR);
}

/* Writable events a refused close_notify gets before the drain gives up on it. KlTls reports no
 * partial progress on an alert, so this counts events, and is safe because of what is pending when
 * it counts: the alert is attempted only once the protocol's output is out of the engine (an HTTP/2
 * session is done only when tls->write took every frame whole; an HTTP/1.1 answer only once it is
 * retired), so the engine holds the alert alone (a record of a few dozen bytes), or behind it at most
 * the tail of a best-effort rejection answer (a few hundred). A writable report means the socket
 * takes at least its low-water mark (a kilobyte or more on Linux and BSD; Winsock reports writable
 * only when a send would not block), so a working engine finishes on the first or second event.
 * Eight in a row without the alert going is an engine that does not make progress, which would
 * otherwise make the loop spin on writability until the deadline. */
#define KL_HTTP_TLS_SHUTDOWN_TRIES 8

KlHttpConnState kl_internal_http_conn_drain_on_writable(KlHttpConn *c) {
    if (c->state != KL_HTTP_CONN_DRAINING || !c->tls_shutdown_pending) return c->state;
    KlTlsResult r = c->tls->shutdown(c->tls, c->stream.fd);
    if (r == KL_TLS_WANT_WRITE && ++c->tls_shutdown_tries < KL_HTTP_TLS_SHUTDOWN_TRIES)
        return c->state;
    /* Out, or given up on: half-close either way; the drain and its deadline go on. Given up, it is
     * recorded as such (tls_shutdown_abandoned), never as a clean TLS shutdown: the release does not
     * retry it on a socket whose send side is shut, and nothing reports this end as clean. */
    if (r == KL_TLS_WANT_WRITE || r == KL_TLS_ERROR) {
        c->tls_shutdown_abandoned = 1;
        DRAIN_TRACE(c, "close-notify-abandoned");
    }
    c->tls_shutdown_pending = 0;
    (void)kl_sock_shutdown(conn_sp(c), c->stream.fd, KL_SHUT_WR);
    return c->state;
}

void kl_internal_http_conn_drain_restart(KlHttpConn *c, uint64_t now_ms) {
    if (c->state != KL_HTTP_CONN_DRAINING) return;
    c->drain_deadline_ms = now_ms + (uint64_t)c->drain_window_ms;
    DRAIN_TRACE(c, "deadline-restart");
}

int kl_internal_http_conn_comp_note_progress(KlHttpConn *c, uint64_t now_ms) {
    if (c->stream.send_progress == c->comp_progress_seen) return 0;
    c->comp_progress_seen = c->stream.send_progress;
    c->last_active_ms = now_ms;                /* a send that moves is not idle */
    if (c->comp_tlsq_then_shutwr)              /* a drain's output still queued: not out yet */
        kl_internal_http_conn_drain_restart(c, now_ms);
    return 1;
}

KlEventMask kl_internal_http_conn_drain_interest(const KlHttpConn *c, int can_hangup) {
    /* Past the linger's cap it reads no more: only the hang-up is watched (where the loop can), else
     * nothing until the deadline. A close_notify still to finish needs writability. */
    KlEventMask m = KL_EVENT_READ;
    if (c->answer_linger_stopped) m = can_hangup ? KL_EVENT_HANGUP : (KlEventMask)0;
    if (c->tls_shutdown_pending) m = (KlEventMask)(m | KL_EVENT_WRITE);
    return m;
}

/* The lingering half-close, shared by a rejected request's streamed answer and a protocol that
 * finished its connection (kl_internal_http_conn_begin_linger). Bounded: at most `linger_cap` more bytes are
 * read (plus one receive window on a completion loop, whose receive is posted whole), then none; the
 * slot is held until the client hangs up or `linger_ms` passes. A client that only stalled (it
 * neither reads, sends nor closes) is held to that deadline too. The caller chooses the bounds; this
 * only applies them. Readiness half-closes now; a completion loop once the queued output is out. */
static KlHttpConnState conn_enter_linger(KlHttpConn *c, size_t linger_cap, uint32_t linger_ms,
                                         const char *why) {
    c->answer_linger = 1;
    c->answer_linger_stopped = 0;
    c->drain_budget = linger_cap;
    c->drain_window_ms = linger_ms;
    c->drain_deadline_ms = kl_monotonic_ms() + (uint64_t)linger_ms;
    conn_graceful_half_close(c);
    c->state = KL_HTTP_CONN_DRAINING;
    DRAIN_TRACE(c, why);
    (void)why;                                 /* the trace is compiled out by default */
    return c->state;
}

KlHttpConnState kl_internal_http_conn_begin_drain(KlHttpConn *c) {
    /* Terminating the request: the connection cannot be reused either way. */
    conn_end_keepalive(c);

    /* A TLS session that failed a write takes no further I/O from the core: a completion loop's drain
     * would decrypt what arrives through it (the readiness drain reads the socket's bytes raw, but
     * would still wait on the failed connection). Close instead. A failed rejection answer reaches
     * this (it is what closes that connection). The linger below, the completion loop's
     * rejected-body discard and its encryption (completion_http_server.c) refuse a marked session
     * too, as defensive second guards: no tested path reaches them with a marked connection, which
     * closes first. */
    if (c->tls && c->tls_failed) {
        DRAIN_TRACE(c, "skip-tls-failed");
        c->state = KL_HTTP_CONN_CLOSED;
        return c->state;
    }

    /* Body bytes kept across a suspend that the resume never fed (it answered without awaiting the
     * body) are already accounted, but the chunked decoder has not seen them: feed them first, so
     * the drain's framing oracle continues from where the wire is rather than from a chunk-size
     * line it never read. */
    int kept_rc = conn_kept_to_framing(c);

    size_t cap = c->reject_drain_max_bytes;
    uint32_t ms = c->reject_drain_timeout_ms;
    size_t remaining = conn_body_remaining_hint(c);

    /* The answer to a rejected request was sent while the body was being discarded (reject_discard).
     * "Sent" means handed to the kernel, not delivered: the answer can still be queued there, and a
     * close over unread input is a reset, which drops the server's send queue (and which a Windows
     * client answers by discarding what it has received but not read). So when the client may still
     * be sending, the connection half-closes and lingers: it reads and discards up to a cap
     * (reject_drain_max_bytes), then stops reading, and closes once the client hangs up or
     * read_timeout_ms passes. The client gets the whole answer and the FIN after it. The cap is the
     * drain's own and never max_body_size: that limit says how large a body the application accepts,
     * not how much it discards after answering, so accepting large uploads (SIZE_MAX included) does
     * not raise it. It closes at once when the client already finished sending (EOF) or the
     * body's framing completed with nothing over-sent: nothing is left unread, so no reset. */
    if (c->reject_discard) {
        c->reject_discard = 0;
        int over_sent = (!c->req.chunked && c->req.content_length > 0 &&
                         c->request_body_received > (uint64_t)c->req.content_length);
        if (c->reject_input_eof || !kl_handle_valid(c->stream.fd) ||
            (c->request_body_complete && !over_sent && !c->request_overrun)) {
            c->state = KL_HTTP_CONN_CLOSED;
            return c->state;
        }
        return conn_enter_linger(c, cap, c->answer_linger_ms ? c->answer_linger_ms : ms,
                                 "enter-after-answer");
    }

    /* Drain disabled, or the fd is already gone: close directly, exactly as before #278. A zero cap or
     * timeout reaching a connection means reject_drain_disable was set: kl_http_server_init normalises
     * every other zero to its default, so these cannot be "unset" here (#293). */
    if (cap == 0 || ms == 0 || !kl_handle_valid(c->stream.fd)) {
        DRAIN_TRACE(c, (cap == 0 || ms == 0) ? "skip-disabled" : "skip-bad-fd");
        c->state = KL_HTTP_CONN_CLOSED;
        return c->state;
    }

    /* The declared framing says nothing more is coming. That is a statement about the PROTOCOL, not
     * about the socket: a peer that over-sends its Content-Length satisfies the framing while leaving
     * bytes in the receive queue, and closing on those is the abortive teardown this exists to
     * prevent. So ask the transport rather than trusting the declaration, with one non-destructive
     * peek. Nothing queued means the ordinary case, and the drain is skipped exactly as before: this
     * does NOT route every close through the drain. (#281: declaring 4096, sending 40960 and being
     * rejected on the first read reproduced the lost response 8 times out of 8 before this.) */
    if (!c->drain_unframed && (conn_body_framing_complete(c) || remaining == 0)) {
        /* The declared framing says nothing more is coming. That is a statement about the PROTOCOL,
         * not about the socket: a peer that over-sends its Content-Length satisfies the framing while
         * leaving bytes queued, and closing on those is the abortive teardown this exists to prevent.
         *
         * Detect it from what has ALREADY been accounted, with no syscall: reading more than the
         * declared length is proof of over-send. A peek on the socket would be more thorough, and was
         * tried and reverted: on the completion axis a synchronous peek on a socket the driver owns
         * hung test_http_integration under io_uring, and it also parked timed-out slowloris
         * connections in the drain (content_length 0 makes framing vacuously complete). This test
         * cannot fire for a request with no declared body, and in practice the read that triggers a
         * rejection already overshoots, which is the case that matters.
         *
         * Known limit: excess that arrives in a LATER packet, after a read that landed exactly on the
         * declared length, is not seen here. Tracked on #281 with the rest of the residual. */
        int over_sent = (!c->req.chunked && c->req.content_length > 0 &&
                         c->request_body_received > (uint64_t)c->req.content_length);
        /* A pipelined request read with this one is the same condition: the client sent past this
         * request, and may still be sending; drain it rather than close on top of it. */
        if (!over_sent && !c->request_overrun) {
            DRAIN_TRACE(c, conn_body_framing_complete(c) ? "skip-complete" : "skip-no-remaining");
            c->state = KL_HTTP_CONN_CLOSED;
            return c->state;
        }
        DRAIN_TRACE(c, "over-sent-past-framing");   /* drain the excess rather than reset it away */
    }

    /* Half-close SEND (after close_notify, with TLS) so the peer sees orderly end-of-response while
     * we keep receiving. Best-effort: a provider without half-close returns -1 and the drain still
     * removes the unread-data condition. On a completion loop the final response reaches the socket
     * through the driver's output queue (with TLS it may still be ciphertext in the engine's ring):
     * half-closing now would cut it off, so the driver half-closes once that output is out. */
    conn_graceful_half_close(c);

    /* The configured cap is the ONLY byte bound (#281). This used to be min(remaining, cap), where
     * `remaining` came from the declared Content-Length, to avoid sitting out the deadline waiting
     * for bytes the client had already finished sending. That reason is now covered by the
     * termination rule below: framing complete plus a read that would block means the receive queue
     * is empty, so close. The clamp was therefore redundant, and harmful whenever a peer OVER-SENDS
     * its declared length: the excess bytes fell outside the budget by construction, so the drain
     * stopped with them still queued and the close reset the response away. A recorded trace showed
     * the drain ending on budget-exhausted with 16 KiB unread and the full 500 ms deadline still
     * unused, identically on passing and failing runs. reject_drain_max_bytes stays the real bound,
     * so the normative guarantee in docs/contracts/early_rejection_drain.md is unchanged. */
    c->drain_budget = cap;
    c->drain_window_ms = ms;
    c->drain_deadline_ms = kl_monotonic_ms() + (uint64_t)ms;
    /* Assume the framing oracle is usable; the first decoder error clears this and the bounds take
     * over. Non-chunked framing needs no oracle: the declared length is the framing. */
    c->drain_framing_usable = (kept_rc >= 0);   /* kept bytes that broke the framing leave no oracle */
    c->state = KL_HTTP_CONN_DRAINING;
    DRAIN_TRACE(c, "enter");
    return c->state;
}

KlHttpConnState kl_internal_http_conn_begin_linger(KlHttpConn *c, KlHttpLingerKind kind) {
    size_t cap = c->reject_drain_max_bytes;
    uint32_t ms = c->reject_drain_timeout_ms;
    /* The drain disabled (reject_drain_disable zeroes both), or the fd already gone: close as
     * before the linger existed. */
    if (cap == 0 || ms == 0 || !kl_handle_valid(c->stream.fd) || (c->tls && c->tls_failed)) {
        c->state = KL_HTTP_CONN_CLOSED;    /* a failed TLS session: no linger read on it (a second
                                            * guard: no tested path lingers a marked connection) */
        return c->state;
    }
    /* What follows on the wire is no request: no framing, no completion signal (a request's
     * framing state left from before, an h2c upgrade's, must not end it). Only the client's FIN,
     * the bounds and a read error end it. */
    c->drain_unframed = 1;
    c->drain_framing_usable = 0;
    c->request_body_complete = 0;
    c->reject_discard = 0;
    /* After output the client is owed, the answer's time bound: it may still be reading that
     * output. After a timeout's notice (a GOAWAY), the drain's own short one: there is no answer to
     * wait for, and a client that timed out is not given another read_timeout_ms. The byte cap is
     * reject_drain_max_bytes either way (never max_body_size, as after a rejected request's answer). */
    if (kind == KL_HTTP_LINGER_NOTICE)
        return conn_enter_linger(c, cap, ms, "enter-linger-notice");
    return conn_enter_linger(c, cap, c->answer_linger_ms ? c->answer_linger_ms : ms,
                             "enter-linger");
}

/* Account bytes already received into read_buf[0..nread] and decide whether to keep draining. The
 * single place both axes share: readiness reads then calls this; the completion driver calls it from
 * the recv completion. Framing decides completion; budget and deadline only bound the effort. */
static KlHttpConnState conn_drain_ingest(KlHttpConn *c, size_t nread, uint64_t now_ms, int framing);

KlHttpConnState kl_internal_http_conn_drain_ingest(KlHttpConn *c, size_t nread, uint64_t now_ms) {
    return conn_drain_ingest(c, nread, now_ms, 1);   /* plaintext: the completion path decrypts */
}

static KlHttpConnState conn_drain_ingest(KlHttpConn *c, size_t nread, uint64_t now_ms, int framing) {
    if (c->state != KL_HTTP_CONN_DRAINING) return c->state;
    c->drain_budget = (c->drain_budget > nread) ? c->drain_budget - nread : 0;
    c->drain_discarded += (uint64_t)nread;
    /* Raw TLS reads (readiness) are ciphertext: they count toward the bounds, not the framing. */
    if (framing) (void)conn_drain_feed(c, c->stream.read_buf, nread);
    /* Framing completion stops us REQUIRING more input, but it does not by itself mean the socket is
     * empty: a client that over-sends its declared Content-Length (or pipelines into a connection we
     * are about to close) leaves readable bytes behind, and closing on top of those is the very RST
     * this fix exists to avoid. So after completion we keep draining only while bytes are ALREADY
     * there, and stop the moment a read would block (see kl_internal_http_conn_drain_step). Nothing waits:
     * the budget and deadline still bound everything. */
    if (now_ms >= c->drain_deadline_ms) {
        DRAIN_TRACE(c, "deadline-ingest");
        c->state = KL_HTTP_CONN_CLOSED;
    } else if (c->drain_budget == 0) {
        DRAIN_TRACE(c, "budget-exhausted");
        if (c->answer_linger) c->answer_linger_stopped = 1;   /* stop reading; wait (above) */
        else c->state = KL_HTTP_CONN_CLOSED;
    }
    return c->state;
}

KlHttpConnState kl_internal_http_conn_drain_step(KlHttpConn *c, uint64_t now_ms) {
    if (c->state != KL_HTTP_CONN_DRAINING) return c->state;
    if (now_ms >= c->drain_deadline_ms) {                    /* deadline: stop babysitting */
        DRAIN_TRACE(c, "deadline-step");
        c->state = KL_HTTP_CONN_CLOSED;
        return c->state;
    }
    /* Past the linger's cap: not reading any more, only waiting for the hang-up (reported to the
     * dispatch, kl_internal_http_conn_drain_hangup) or the deadline above. */
    if (c->answer_linger_stopped) return c->state;
    /* ONE bounded read per loop progression: never a read-until-empty loop, which a slow uploader
     * could use to pin the single-threaded loop. Reads into read_buf so the framing feed below sees
     * the bytes in the same place the completion path leaves them. */
    size_t room = c->stream.read_cap;
    size_t want = (c->drain_budget < room) ? c->drain_budget : room;
    if (want == 0) { DRAIN_TRACE(c, "budget-zero-preread"); c->state = KL_HTTP_CONN_CLOSED; return c->state; }

    kl_ssize_t n = kl_sock_recv(conn_sp(c), c->stream.fd, c->stream.read_buf, want);
    if (n > 0)
        return conn_drain_ingest(c, (size_t)n, now_ms, !c->tls);
    if (n == 0) { DRAIN_TRACE(c, "peer-eof"); c->state = KL_HTTP_CONN_CLOSED; return c->state; }
    /* peer EOF */
    /* n < 0: would-block keeps draining (the loop re-arms READ); a real error closes. */
    { KlIoStatus st = kl_sock_io_status(conn_sp(c));
      if (st == KL_IO_WOULD_BLOCK || st == KL_IO_INTERRUPTED) {
          /* Nothing pending right now. If the framing is already complete there is nothing further to
           * wait for and the socket is drained, so close; otherwise keep the drain armed and let the
           * deadline decide. */
          /* Not while a close_notify a full socket refused is still to go: closing now would drop
           * it (the drain stays open for its writable events, bounded by those and the deadline). */
          if (c->request_body_complete && !c->tls_shutdown_pending) {
              DRAIN_TRACE(c, "wouldblock-complete");
              c->state = KL_HTTP_CONN_CLOSED;
          }
          return c->state;
      } }
    c->state = KL_HTTP_CONN_CLOSED;
    return c->state;
}

/* A buffered or file-backed response whose head is out (a streaming handler's direct
 * kl_http_response_send) but whose readiness send has not finished: send_offset short of its wire
 * length, or the file short of its size. Only the readiness driver's own progress counts: a completion
 * loop refuses that direct send (one output driver per response), so its response has no head out
 * here. HEAD carries no body, so its file is not owed. */
static int conn_committed_unsent(KlHttpConn *c) {
    if (!c->res.headers_sent || c->res.stream_error || c->comp_driven) return 0;
    if (c->res.body_mode == KL_HTTP_BODY_BUFFER || c->res.body_mode == KL_HTTP_BODY_NONE) {
        char cl_buf[48];
        KlIoVec iov[7];
        size_t total = 0;
        if (kl_internal_http_response_build_iovec(&c->res, iov, 7, cl_buf, sizeof cl_buf, &total) < 0)
            return 0;
        return c->res.send_offset < total;
    }
    if (c->res.body_mode == KL_HTTP_BODY_FILE)
        return !c->res.head_request && c->res.file_offset < c->res.file_size;
    return 0;
}

/* A committed response whose connection ends before the driver finished it (conn_send_complete):
 * it did not complete, unless all of it was in fact accepted by the transport. That happens on a
 * readiness loop only: a handler's own kl_http_response_send (or an ended stream it wrote inline)
 * got everything out, and the connection then ended without the driver's finish (a body error's
 * drain, a hang-up). A completion loop's output is the driver's alone (one output driver per
 * response), and every response it finished went through conn_send_complete: anything it did not
 * finish is FAILED. */
static int conn_response_transmitted(KlHttpConn *c) {
    if (!c->res.headers_sent || c->res.stream_error || c->comp_driven) return 0;
    if (c->res.body_mode == KL_HTTP_BODY_STREAM)
        return (c->res.stream_ended || c->res.head_request) &&
               !(c->res.drain_enabled && kl_drain_pending(&c->res.drain));
    /* Fail closed: a buffered response whose wire length cannot be assembled again is not known to
     * be out, and an unknown must not read as delivered (conn_committed_unsent answers 0 there, for
     * the rejection path, which then finishes nothing). */
    if (c->res.body_mode == KL_HTTP_BODY_BUFFER || c->res.body_mode == KL_HTTP_BODY_NONE) {
        char cl_buf[48];
        KlIoVec iov[7];
        size_t total = 0;
        if (kl_internal_http_response_build_iovec(&c->res, iov, 7, cl_buf, sizeof cl_buf, &total) < 0)
            return 0;
    }
    return !conn_committed_unsent(c);
}

void kl_internal_http_conn_log_ended(KlHttpConn *c) {
    if (!c || c->access_logged) return;
    /* An upgraded connection's 101 is not a response of this layer, and its traffic is not logged. */
    if (c->state == KL_HTTP_CONN_WEBSOCKET || c->state == KL_HTTP_CONN_HTTP2) return;
    conn_log_access(c, conn_response_transmitted(c) ? KL_HTTP_ACCESS_COMPLETED
                                                    : KL_HTTP_ACCESS_FAILED);
}

KlHttpConnState kl_internal_http_conn_reject_final(KlHttpConn *c, const char *resp, size_t len) {
    /* Once a response head has been committed, a subsequent request-body rejection must not inject
     * another response or discard pending response output merely because the response is buffered,
     * file-backed or streamed. A response whose head already went out (a streaming handler that
     * began, or ended, its stream, or sent a buffered or file response directly, before the body
     * failed) cannot be followed by another: the raw rejection would land after its terminating
     * chunk, inside its body, or ahead of bytes still owed to it. Nor may the connection end under
     * it: the half-close would cut off what it still owes (a connection reading the body watches
     * only READ, so nothing flushes it). Finish it first (SENDING, through the same output driver
     * that began it), never kept alive: once it is out, kl_internal_http_conn_send_complete() ends the
     * connection through the drain (kl_internal_http_conn_begin_drain), whichever caller rejected it (a body
     * error, or the idle sweep's 408). Finishing is attempted within the existing bounds (the
     * discard caps below, the idle timeout of a client that does not read), not guaranteed. A
     * response already sent in full has nothing to finish: the connection just ends, as before. */
    int streamed = c->res.body_mode == KL_HTTP_BODY_STREAM && c->res.headers_sent &&
                   !c->res.stream_error;
    if (streamed || conn_committed_unsent(c)) {
        conn_end_keepalive(c);   /* the head is out: its layout stays as committed */
        /* Meanwhile keep reading and discarding the rest of the body, within the drain's bounds: a
         * client that uploads before it reads would otherwise block on its send with the answer
         * stuck behind it, until the idle timeout reset both. The reads reuse read_buf, so the
         * request's head is copied out first (the access log still reads it); if it cannot be, or
         * the drain is disabled, nothing is read, as before. */
        if (c->reject_drain_max_bytes > 0 && c->reject_drain_timeout_ms > 0 &&
            kl_handle_valid(c->stream.fd) && conn_preserve_head(c) == 0) {
            /* Kept body bytes are framed first: the reads below reuse read_buf. */
            int kept_rc = conn_kept_to_framing(c);
            c->reject_discard = 1;
            c->reject_input_done = 0;
            c->drain_budget = c->reject_drain_max_bytes;
            c->drain_deadline_ms = kl_monotonic_ms() + (uint64_t)c->reject_drain_timeout_ms;
            c->drain_framing_usable = (kept_rc >= 0);
            c->stream.read_len = 0;
        }
        c->state = KL_HTTP_CONN_SENDING;
        return c->state;
    }
    /* headers_sent, not kl_http_response_committed: see conn_head_committed (deferred). */
    if (!c->res.headers_sent && c->res.body_mode != KL_HTTP_BODY_STREAM)
        best_effort_conn_write(c, resp, len);
    return kl_internal_http_conn_begin_drain(c);
}

KlHttpConnState kl_internal_http_conn_reject_head(KlHttpConn *c, const char *resp, size_t len) {
    c->drain_unframed = 1;
    return kl_internal_http_conn_reject_final(c, resp, len);
}

static KlHttpConnState conn_ingest_body(KlHttpConn *c, size_t nread);

/* The body reader's on_data may resume a streaming-async handler, which may end an op: this frame
 * then drives or closes the connection (see dispatch_depth). */
KlHttpConnState kl_internal_http_conn_ingest_body(KlHttpConn *c, size_t nread) {
    KlHttpFrame outer = kl_http_conn_frame_enter(c);
    KlHttpConnState st = conn_ingest_body(c, nread);
    kl_http_conn_frame_leave(c, outer);
    return st;
}

void kl_internal_http_conn_stray_input(KlHttpConn *c, size_t n) {
    c->request_body_received += (uint64_t)n;
    conn_end_keepalive(c);
    if (!conn_head_committed(c)) c->res.close_notice = 1;   /* the head, if not yet begun, says so */
    if (c->state == KL_HTTP_CONN_SUSPENDED && !kl_http_conn_body_done(c)) {
        c->body_kept = c->stream.read_len;      /* the resume that awaits the body feeds them */
        return;
    }
    conn_note_overrun(c, c->stream.read_buf + (c->stream.read_len - n), n);
    c->stream.read_len = 0;
}

void kl_internal_http_conn_body_cut(KlHttpConn *c) {
    if (c->body_cut) return;
    /* A body that has ended (on_complete ran, or the request has none) is not cut: a request parked
     * for its answer whose client leaves closes, and its reader, which had on_complete, is told
     * nothing more (the same rule as the readiness dispatch's parked close). */
    if (kl_http_conn_body_done(c) && !c->body_complete_owed) return;
    c->body_cut = 1;                     /* before the call: nothing can deliver a second one */
    c->body_complete_owed = 0;           /* its reader never had on_complete: on_error instead */
#ifdef KEEL_DEBUG
    assert(c->state != KL_HTTP_CONN_READING_BODY && "on_error before the cut body's outcome is committed");
    const KlHttpConnState committed = c->state;
#endif
    conn_end_keepalive(c);               /* the body is unread: never reused */
    /* Committed to a close or a rejection (not SENDING, where the driver finishes a response whose
     * head is already out): the response is unbound from the wire, so nothing on_error builds can
     * reach the client. A readiness drain has half-closed already, but a completion loop's
     * half-close waits behind its queued output, and a close without the drain has none. */
    if (c->state != KL_HTTP_CONN_SENDING) {
        c->res.stream_ended = 1;              /* kl_http_response_begin_stream refuses */
        c->res.conn_fd = KL_INVALID_SOCKET;   /* ... and so does kl_http_response_send */
        c->res.tls = NULL;
    }
    if (!c->req.body_reader) return;
    KlHttpFrame outer = kl_http_conn_frame_enter(c);   /* a frame on the stack drives it */
    c->req.body_reader->on_error(c->req.body_reader);
    kl_http_conn_frame_leave(c, outer);
#ifdef KEEL_DEBUG
    assert(c->state == committed && "on_error changed a cut body's committed outcome");
#endif
}

KlHttpConnState kl_internal_http_conn_resume_body(KlHttpConn *c) {
    if (c->state != KL_HTTP_CONN_READING_BODY) return c->state;
    /* In the iteration of a resume of this connection (a suspension completed in its own frame),
     * kept bytes and an owed on_complete wait for the carry pass of a later iteration. */
    if ((c->body_kept || c->body_complete_owed) && kl_internal_http_conn_resumed_this_iteration(c)) {
        kl_internal_http_conn_carry_mark(c);
        return c->state;
    }
    c->last_active_ms = kl_monotonic_ms();   /* a suspension is exempt from the idle timeout */
    size_t n = c->body_kept;
    if (n == 0) return conn_deliver_owed(c);   /* an owed on_complete, if any */
    c->body_kept = 0;
    /* The dispatch already accounted these bytes; the body core accounts what it is fed. */
    c->request_body_received -= (c->request_body_received >= n) ? (uint64_t)n : c->request_body_received;
    c->stream.read_len = n;
    KlHttpConnState st = kl_internal_http_conn_ingest_body(c, n);
    if (st == KL_HTTP_CONN_READING_BODY && !c->body_kept) st = conn_deliver_owed(c);   /* after them */
    return st;
}

static KlHttpConnState conn_ingest_body(KlHttpConn *c, size_t nread) {
    /* Nothing after the body's end is this body's. Only a completion loop's receive that was already
     * posted when the body completed gets here; what it brought is off the connection, so keep-alive
     * ends, as when more than the body comes in the read that ends it. The answer that the request
     * still waits for is sent, and says Connection: close unless its head is already out; what
     * follows on the connection is then drained within the post-response bounds. */
    if (kl_http_conn_body_done(c)) {
        conn_note_overrun(c, c->stream.read_buf, nread);
        return c->state;
    }
    /* Account the bytes entering the body phase, so a drain that starts later (#278) knows where the
     * framing already is. For Content-Length this is the framing; for chunked the decoder below is,
     * and request_body_complete is set from ITS verdict, not from this tally. */
    c->request_body_received += (uint64_t)nread;
    /* Paused: what was received anyway (the rest of a TLS record, a receive already posted, kept
     * bytes fed by a resume) is kept for the un-pause, in order, and no reader callback runs. */
    if (c->stream.read_paused) {
        conn_keep_body(c, c->stream.read_buf, nread);
        return c->state;
    }
    if (c->req.chunked) {
        size_t used = nread;
        ConnBodyFeed feed = { c, KL_HTTP_CONN_READING_BODY, c->carry_resume_iter };
        /* With a reader, the decoder enforces max_body_size before the reader sees a byte past
         * it (a -1, answered below as any refused body is); without one, the check after the
         * decode does, leaving the decoder framing the body for the drain. */
        int rc = kl_internal_http1_chunked_decode_used(&c->chunked_dec, c->stream.read_buf, nread,
                                              c->req.body_reader, &used, conn_body_feed_stop, &feed,
                                              c->req.body_reader ? c->max_body_size : 0);
        if (rc == 1) conn_note_overrun(c, c->stream.read_buf + used, nread - used);
        /* A reader callback stopped the feed: the rest waits, in order, for the resume. */
        if (rc == KL_HTTP1_CHUNKED_STOPPED)
            conn_keep_body(c, c->stream.read_buf + used, nread - used);
        if (rc < 0) {
            conn_body_error(c, 413);
            /* Streaming routes: honour the state the on_error left (an answer it
             * selected with kl_http_request_send_response, a suspension preparing
             * one, a close) instead of clobbering it with 413. Force keep-alive off
             * (unread body would bleed into the next request). */
            if (c->route && c->route->streaming_handler &&
                (c->state == KL_HTTP_CONN_SENDING || c->state == KL_HTTP_CONN_CLOSED ||
                 c->state == KL_HTTP_CONN_SUSPENDED)) {
                conn_end_keepalive(c);
                return c->state;
            }
            return kl_internal_http_conn_reject_final(c, kl_413_response, sizeof(kl_413_response) - 1);
        }
        /* The chunked limit without a reader (with one, the decoder enforced it above) */
        if (!c->req.body_reader && c->max_body_size > 0 &&
            c->chunked_dec.total_body > c->max_body_size) {
            return kl_internal_http_conn_reject_final(c, kl_413_response, sizeof(kl_413_response) - 1);
        }
        if (rc == 1) {
            c->request_body_complete = 1;   /* terminal chunk: framing done (#278) */
            if (!conn_body_complete(c)) {   /* owed: delivered on the resume */
                if (c->state == KL_HTTP_CONN_SENDING || c->state == KL_HTTP_CONN_CLOSED)
                    conn_end_keepalive_answered(c);
                return c->state;
            }
            /* c->router (not a param): READING_BODY is a continuation of the
             * request whose router was saved during the headers phase. */
            if (c->route && c->route->streaming_handler)
                return c->state;
            return conn_run_post_middleware_and_handle(c, c->router);
        }
        /* Mid-stream transitions from streaming handlers: honor the chosen state. */
        if (c->route && c->route->streaming_handler) {
            if (c->state == KL_HTTP_CONN_SUSPENDED)
                return c->state;
            if (c->state == KL_HTTP_CONN_SENDING || c->state == KL_HTTP_CONN_CLOSED) {
                conn_end_keepalive_answered(c);
                return c->state;
            }
        }
        return KL_HTTP_CONN_READING_BODY;
    }

    /* Content-Length body: parser path */
    size_t consumed = 0;
    KlHttp1ParseResult pr = c->parser->parse(c->parser, &c->req,
                                        c->stream.read_buf, nread, &consumed);
    if (pr == KL_HTTP1_PARSE_ERROR) {
        conn_body_error(c, 413);
        if (c->route && c->route->streaming_handler &&
            (c->state == KL_HTTP_CONN_SENDING || c->state == KL_HTTP_CONN_CLOSED ||
             c->state == KL_HTTP_CONN_SUSPENDED)) {
            conn_end_keepalive(c);
            return c->state;
        }
        return kl_internal_http_conn_reject_final(c, kl_413_response, sizeof(kl_413_response) - 1);
    }
    if (pr == KL_HTTP1_PARSE_OK) {
        if (consumed < nread) conn_note_overrun(c, c->stream.read_buf + consumed, nread - consumed);
        c->request_body_complete = 1;   /* declared length reached: framing done (#278) */
        if (c->body_complete_owed) {   /* delivered (and handled) on the resume */
            /* An answer selected by the on_data that ended the body ends body processing: the
             * connection is not reused, as for every other framing (the dispatch path above). */
            if (c->state == KL_HTTP_CONN_SENDING || c->state == KL_HTTP_CONN_CLOSED)
                conn_end_keepalive_answered(c);
            return c->state;
        }
        if (c->route && c->route->streaming_handler)
            return c->state;
        return conn_run_post_middleware_and_handle(c, c->router);
    }
    if (c->route && c->route->streaming_handler) {
        if (c->state == KL_HTTP_CONN_SUSPENDED)
            return c->state;
        if (c->state == KL_HTTP_CONN_SENDING || c->state == KL_HTTP_CONN_CLOSED) {
            conn_end_keepalive_answered(c);
            return c->state;
        }
    }
    return KL_HTTP_CONN_READING_BODY;
}

KlHttpConnState kl_internal_http_conn_send_complete(KlHttpConn *c) {
    return conn_send_complete(c);
}

/* Account `n` bytes of request body read (into read_buf) while the answer to a rejected request is
 * still being sent, as the drain does: the same budget, deadline and framing oracle. 1 to go on, 0
 * when the client sends past the bounds (the connection ends). */
static int conn_discard_account(KlHttpConn *c, size_t n, uint64_t now_ms, int framing) {
    c->last_active_ms = now_ms;
    c->drain_discarded += (uint64_t)n;
    c->drain_budget = (c->drain_budget > n) ? c->drain_budget - n : 0;
    if (framing) (void)conn_drain_feed(c, c->stream.read_buf, n);
    return c->drain_budget > 0 && now_ms < c->drain_deadline_ms;
}

/* A bound reached while the answer is still going out stops the reading, never the answer: the
 * response must reach the client whole. The connection then ends once the answer is out
 * (kl_internal_http_conn_begin_drain then lingers, discarding, so the answer is not reset away). A client
 * that will not read until its upload is taken then waits, as before this read existed, until the
 * idle timeout. */
static KlHttpConnState conn_discard(KlHttpConn *c, size_t n, uint64_t now_ms, int framing) {
    if (c->state != KL_HTTP_CONN_SENDING || !c->reject_discard) return c->state;
    if (!conn_discard_account(c, n, now_ms, framing)) {
        DRAIN_TRACE(c, "discard-past-bounds");
        c->reject_input_done = 1;
    }
    return c->state;
}

KlHttpConnState kl_internal_http_conn_discard_ingest(KlHttpConn *c, size_t n, uint64_t now_ms) {
    return conn_discard(c, n, now_ms, 1);   /* completion: plaintext (TLS decrypted) */
}

KlHttpConnState kl_internal_http_conn_discard_step(KlHttpConn *c, uint64_t now_ms) {
    if (c->state != KL_HTTP_CONN_SENDING || !c->reject_discard || c->reject_input_done)
        return c->state;
    size_t want = (c->drain_budget < c->stream.read_cap) ? c->drain_budget : c->stream.read_cap;
    if (want == 0) { c->reject_input_done = 1; return c->state; }
    /* Raw bytes, as the drain reads them (kl_internal_http_conn_drain_step): they are discarded. With TLS they
     * are ciphertext, so only the bounds count them, never the body's framing. */
    kl_ssize_t n = kl_sock_recv(conn_sp(c), c->stream.fd, c->stream.read_buf, want);
    if (n > 0) return conn_discard(c, (size_t)n, now_ms, !c->tls);
    if (n == 0) {                                     /* the client finished sending */
        c->reject_input_done = 1;
        c->reject_input_eof = 1;
        return c->state;
    }
    KlIoStatus st = kl_sock_io_status(conn_sp(c));
    if (st == KL_IO_WOULD_BLOCK || st == KL_IO_INTERRUPTED) {
        if (now_ms >= c->drain_deadline_ms) c->reject_input_done = 1;   /* stop waiting for it */
        return c->state;
    }
    c->state = KL_HTTP_CONN_CLOSED;   /* the connection failed */
    return c->state;
}

KlHttpConnState kl_internal_http_conn_drain_hangup(KlHttpConn *c, KlEventMask ready) {
    /* A lingering connection past its cap watches only for the hang-up (KL_EVENT_HANGUP where the
     * loop has it; elsewhere no interest is registered, and a report is a backend's hang-up or error
     * mapping at most: macOS poll and Windows select() report nothing, and close at the deadline). */
    if (c->state != KL_HTTP_CONN_DRAINING || !c->answer_linger_stopped) return c->state;
    /* Any report means the client's sending side is done: an orderly FIN (which HANGUP reports even
     * behind unread bytes) or a failure. The two cannot be told apart from `ready`: KL_EVENT_ERROR
     * is also set for a plain FIN here, since this side already half-closed and the peer's FIN then
     * ends both directions (epoll and poll report that as HUP, which they class as a failure). A
     * client that finished its upload may still be reading the answer; closing now would be over
     * unread input, a reset that drops the answer still queued. So read on, to the end of stream
     * (then close cleanly) or to the read error a real reset gives (kl_internal_http_conn_drain_step).
     * Bounded either way: after its FIN or a reset the client can add nothing beyond what is already
     * buffered, and the deadline still applies. */
    (void)ready;
    DRAIN_TRACE(c, "linger-hangup");
    c->answer_linger_stopped = 0;
    c->answer_linger = 0;                         /* the cap no longer stops it: nothing new comes */
    c->drain_budget = SIZE_MAX;
    return c->state;
}

/* Every object type this file places in memory obtained from a KlAllocator. */
KL_STATIC_ASSERT_ALLOC_ALIGN(KlHttpConn);
