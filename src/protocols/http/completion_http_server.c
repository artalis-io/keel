/*
 * completion_http_server.c: the server + TLS leg of the completion driver.
 *
 * The KlHttpConn/HTTP-1 connection state machine over *completion* events, PLUS the
 * server-side memory-BIO TLS path (comp_tls_*). The generic tick (kl_internal_comp_run) lives in
 * completion_core.c and the h2/ws drives in completion_http2.c / completion_ws.c.
 *
 * TLS is folded into this TU rather than a separate completion_tls.c: comp_tls_drive ↔
 * comp_after_state ↔ comp_h2_drive mutually recurse, so a separate TLS TU would need a
 * bidirectional forward-declaration web with no real decoupling; the load-bearing split
 * is core (generic, client-linkable) vs server (server-only), which this achieves.
 *
 * This TU installs comp_server_conn_dispatch on the ctx's comp_conn_dispatch hook (in
 * kl_internal_http_comp_run, the single always-hit server-completion-init point,
 * before any accept is primed), so completion_core.c's kl_internal_comp_run routes
 * ACCEPT/READ/WRITE here without a static reference; a client-only build links neither.
 *
 * Contains NO platform (Win32/IOCP) type or symbol; a future io_uring-completion /
 * POSIX-AIO backend reuses it verbatim. See docs/archive/phases/phase8b_iocp_breadth_design.md.
 */
#include <keel/http_server.h>
#include <keel/http_connection.h>
#include <keel/tls.h>            /* KlTls vtable ops: TLS-over-completion */
#include <keel/event_ctx.h>      /* KlEventCtx (comp_conn_dispatch hook) */
#include "http_internal.h"            /* kl_internal_http_server_conn_release */
#include "http_conn_internal.h"       /* kl_internal_http_conn_dispatch_request / kl_internal_http_conn_send_complete */
#include "http_response_internal.h"   /* kl_internal_http_response_build_iovec */
#include "completion.h"          /* the neutral completion axis (kl_internal_comp_*_raw + kl_internal_comp_drain) */
#include "completion_http.h"     /* the HTTP completion seam this TU DEFINES (wrappers + kl_internal_http_comp_*) */
#include "completion_internal.h" /* the cross-TU h2/ws drives + exported server helpers */
#include "completion_io.h"           /* kl_internal_comp_run (the neutral generic tick) */
#include "socket.h"              /* kl_sock_* (close / tcp_nodelay via the seam) */
#include "event_caps.h"          /* kl_internal_event_caps: a response's loop drive model */
#include <keel/sockaddr.h>       /* kl_sockaddr_family: neutral accept addrs from the event */
#include "platform.h"            /* kl_plat_file_pread: TLS file body chunks */
#include <keel/proxy_protocol.h> /* kl_cidr_match: PROXY-over-completion accept gate */
#include "http_proto_hooks.h"         /* ws/h2 upgrade + completion-drive seams */
#include "kl_atomic.h"         /* the draining flag */
#include <string.h>
#include <stddef.h>              /* offsetof (server_of_ctx containerof) */
#include <assert.h>
#include <stdint.h>              /* SIZE_MAX */

/* Max events the generic tick drains per call (matches completion_core.c's clamp). */
#define KL_COMP_MAX_EVENTS 64

/* Blocking per-drain timeout (ms) while teardown quiescence waits for the forced accept completions
 * during teardown quiescence. Blocking so the pending completions are actually reaped; they arrive at once
 * (already forced), so this rarely elapses. */
#define KL_ACCEPT_QUIESCE_TIMEOUT_MS 1000

/* Stack chunk for draining the TLS engine's outgoing ciphertext to the socket. */
#define KL_TLS_FLUSH_CHUNK 16384
#define KL_COMP_STREAM_QUEUE_MAX (1u << 20)

/* Plaintext file bytes read + encrypted per overlapped send for a TLS file body. */
#define KL_COMP_TLS_FILE_CHUNK 16384

/* Exported (completion_internal.h): release the connection. Called by the h2/ws drives. */
void kl_internal_comp_close(struct KlHttpServer *s, KlHttpConn *c) {
    kl_internal_http_server_conn_release(s, c);   /* closes the socket + returns the pool slot */
}

/* Recover the containing KlHttpConn from a completion event's KlStream target. KlStream is the
 * leading member of KlHttpConn, so this is address-preserving; offsetof keeps it robust
 * to any future reordering. Only the HTTP adapter does this; a backend never holds a KlHttpConn. */
static inline KlHttpConn *conn_of_stream(KlStream *st) {
    return (KlHttpConn *)((char *)st - offsetof(KlHttpConn, stream));
}

/* The TLS output queue (defined below, with kl_internal_comp_tls_flush). */
static int comp_tlsq_idle(const KlHttpConn *c);
static int comp_tlsq_settle(struct KlHttpServer *s, KlHttpConn *c);
static void comp_tls_drive(struct KlHttpServer *s, KlHttpConn *c);

/* ── HTTP-adapter completion helpers (KlHttpConn form) ────────────────────────
 * These own ALL the TLS/PROXY/connection-state knowledge for posting transport I/O; the
 * raw backend (kl_internal_comp_post_*_raw → the vtable) sees only (stream, buffer). */

/* Choose the receive buffer for the connection's current phase, then post the raw recv:
 *   - PROXY header phase → plaintext read_buf (even on a TLS conn, the header is pre-TLS);
 *   - TLS phase          → the per-conn ciphertext scratch (preallocated at server init, stable until
 *                          the recv completes; comp_on_read feeds it to the engine);
 *   - ordinary plaintext → the read_buf sliding window. */
static int comp_post_recv_buf(KlHttpConn *c) {
    if (c->tls && c->state != KL_HTTP_CONN_PROXY_HEADER) {
        /* comp_cipher is preallocated at server init for TLS+completion slots (kl_http_server_init);
         * a NULL here is a misconfiguration, not a runtime allocation; fail the recv. */
        if (!c->comp_cipher) return -1;
        return kl_internal_comp_post_recv_raw(&c->stream, c->comp_cipher, c->comp_cipher_cap);
    }
    size_t space = c->stream.read_cap - c->stream.read_len;
    if (space == 0) return -1;   /* headers overflowed */
    return kl_internal_comp_post_recv_raw(&c->stream, c->stream.read_buf + c->stream.read_len, space);
}

/* Every op posted on a connection is counted (comp_ops) until its completion arrives: a connection can
 * hold a receive and a send at once (TLS output drains while the next input is read), and it may only
 * go back to the pool once no completion can still arrive for it (kl_internal_http_server_conn_release defers
 * to the last one). A closing connection posts nothing new. */
int kl_internal_comp_post_recv(KlHttpConn *c) {
    if (c->comp_closing) return -1;
    if (c->comp_tls_control_pending) return 0; /* its send completion owns the continuation */
    /* A request or body resumed in this iteration: a receive posted now could complete in this
     * iteration's batch and feed it there. Its input is the next iteration's: mark it, and the carry
     * drive posts the receive. */
    if ((c->state == KL_HTTP_CONN_READING || c->state == KL_HTTP_CONN_READING_BODY) &&
        kl_internal_http_conn_resumed_this_iteration(c)) {
        kl_internal_http_conn_carry_mark(c);
        return 0;
    }
    c->comp_ops++;
    int r = comp_post_recv_buf(c);
    if (r == 0) c->comp_recv_posted = 1;   /* the timeout sweep needs to know whether one is posted */
    else c->comp_ops--;
    return r;
}

int kl_internal_comp_post_send(KlHttpConn *c, const KlIoVec *iov, int iovcnt, size_t total) {
    if (c->comp_closing) return -1;
    c->comp_ops++;
    int r = kl_internal_comp_post_send_raw(&c->stream, iov, iovcnt, total);
    if (r < 0) c->comp_ops--;
    return r;
}

/* Accept/sendfile HTTP wrappers: each forwards the neutral arg (&s->ev, s->listen_fd, &c->stream)
 * to the neutral kl_internal_comp_*_raw entry point. The backend never sees an HTTP type. */
int kl_internal_comp_prime_accepts(struct KlHttpServer *s) {
    return kl_internal_comp_prime_accepts_raw(&s->ev, s->listen_fd);
}
int kl_internal_comp_post_accept(struct KlHttpServer *s) {
    return kl_internal_comp_post_accept_raw(&s->ev);
}
int kl_internal_comp_shutdown_accepts(struct KlHttpServer *s) {
    return kl_internal_comp_shutdown_accepts_raw(&s->ev);
}
int kl_internal_comp_post_sendfile(KlHttpConn *c, const KlIoVec *head_iov, int head_n,
                          size_t head_total, int file_fd, uint64_t count) {
    if (c->comp_closing) return -1;
    c->comp_ops++;
    int r = kl_internal_comp_post_sendfile_raw(&c->stream, head_iov, head_n, head_total, file_fd, count);
    if (r < 0) c->comp_ops--;
    return r;
}

static int comp_queue_response(KlHttpConn *c, const KlIoVec *iov, int n, size_t total);

/* Serialize the response head and post it: buffered body inline via WSASend, or a
 * file body via the backend's zero-copy file send (TransmitFile) after the head.
 * The backend copies + owns the head bytes for the op's lifetime. A buffered response larger than
 * the backend takes in one send (send_max, a hard limit on EFI) goes out through the output queue
 * instead, which posts it in pieces the backend accepts. */
static int comp_send_response(KlHttpConn *c) {
    char cl_buf[48];
    KlIoVec iov[7];
    size_t total = 0;
    int n = kl_internal_http_response_build_iovec(&c->res, iov, 7, cl_buf, sizeof(cl_buf), &total);
    if (n < 0) return -1;
    /* FILE mode: the iovec is head-only; append the file bytes with sendfile. A HEAD
     * request has no body, so it falls through to the plain head send. */
    if (c->res.body_mode == KL_HTTP_BODY_FILE && !c->res.head_request)
        return kl_internal_comp_post_sendfile(c, iov, n, total,
                                     c->res.file_fd, (uint64_t)c->res.file_size);
    size_t smax = kl_internal_comp_send_max_raw(&c->stream);
    if (smax && total > smax)
        return comp_queue_response(c, iov, n, total);
    return kl_internal_comp_post_send(c, iov, n, total);
}

/* Start (or continue) a request-body read: reset the sliding-window buffer and post
 * the next receive. The body core (kl_internal_http_conn_ingest_body) feeds read_buf[0..nread].
 * Read-side flow control (kl_http_request_pause_body): while paused, do NOT post the next recv;
 * the conn parks with no outstanding op until kl_http_request_resume_body re-posts it. */
static void comp_start_body_read(struct KlHttpServer *s, KlHttpConn *c) {
    /* Send what dispatch wrote before the body (a 100 Continue): a client may wait for it before it
     * sends the body. With TLS it is still in the engine's output. */
    if (kl_internal_comp_tls_flush(c) < 0) { kl_internal_comp_close(s, c); return; }
    if (c->comp_recv_posted) return;     /* one receive at a time: it lands at read_buf[0] */
    /* Body bytes kept at read_buf[0..] are fed before anything is read: by the carry pass when the
     * read is not paused (a drive that stopped feeding them, a suspension completed in its own
     * frame), by the un-pause otherwise (kl_internal_http_comp_post_read marks then). No receive is posted
     * over them. */
    if (c->body_kept) {
        if (!c->stream.read_paused) kl_internal_http_conn_carry_mark(c);
        return;
    }
    c->stream.read_len = 0;
    /* Paused: the resume re-posts via kl_internal_http_comp_post_read. Over: its answer drives on, unless its
     * on_complete is owed and the read not paused, which the carry pass delivers. */
    if (kl_http_conn_body_read_stopped(c)) {
        if (c->body_complete_owed && !c->stream.read_paused) kl_internal_http_conn_carry_mark(c);
        return;
    }
    /* TLS: body records that came with the headers may already be in the engine; read those first
     * (the drive posts the receive once the engine wants the network). */
    if (c->tls) { comp_tls_drive(s, c); return; }
    if (kl_internal_comp_post_recv(c) < 0) kl_internal_comp_close(s, c);
}

/* A connection in the drain (DRAINING), its last output possibly still queued (with TLS, possibly
 * still in the engine's ring: a 408 the sweep wrote, the linger's close_notify): send it, half-close
 * once it is out (comp_tlsq_then_shutwr, left to the queue), and keep one receive posted, whose
 * completion discards one bounded chunk (comp_on_read); the idle sweep enforces the byte and time
 * bounds. A receive already posted (the one that discarded the body while a streamed answer went
 * out, an HTTP/2 connection's read alongside its output) is that receive. */
static void comp_drain_receive(struct KlHttpServer *s, KlHttpConn *c) {
    if (kl_internal_comp_tls_flush(c) < 0) { kl_internal_comp_close(s, c); return; }
    if (comp_tlsq_settle(s, c)) return;
    c->comp_tlsq_then_recv = 0;
    if (c->comp_recv_posted) return;
    c->stream.read_len = 0;
    if (kl_internal_comp_post_recv(c) < 0) kl_internal_comp_close(s, c);
}

/* Act on what kl_internal_http_conn_send_complete() decided once a response is fully out. Shared by the
 * buffered/file path (comp_on_write) and the streaming path (comp_tls_on_write) so the two cannot
 * drift: both previously treated anything that was not READING as "close now", which silently
 * swallowed the post-rejection DRAINING state and closed on top of unread request bytes, the exact
 * abortive close the drain exists to prevent.
 *
 * This helper exists to hold the invariant in ONE place: every state kl_internal_http_conn_send_complete()
 * can return is dispatched on its own terms, never collapsed into READING-vs-close. The bug was
 * possible because the return type grew while four call sites encoded an implicit two-state
 * assumption, so the fix is a single owner rather than four corrected branches. Add the arm here
 * when a new state becomes reachable from send_complete; see the note at KlHttpConnState. */
static void comp_after_send_complete(struct KlHttpServer *s, KlHttpConn *c, KlHttpConnState st) {
    switch (st) {
    case KL_HTTP_CONN_READING:            /* keep-alive: next request */
        /* A pipelined request may be in the engine (pending() cannot tell whole records still held
         * as ciphertext): the carry pass reads it on, one head per drive, and posts the receive once
         * the engine wants the network. Never read on here, inside the drive that answered. */
        if (c->tls) { kl_internal_http_conn_carry_mark(c); break; }
        if (!c->comp_recv_posted && kl_internal_comp_post_recv(c) < 0) kl_internal_comp_close(s, c);
        break;
    case KL_HTTP_CONN_DRAINING:
        /* Final response physically retired: the half-close left to the output queue (empty by
         * now) happens here, then the discarding receive. */
        comp_drain_receive(s, c);
        break;
    case KL_HTTP_CONN_CLOSED:             /* response was final and nothing is outstanding */
        kl_internal_comp_close(s, c);
        break;
    /* send_complete() decides only between those three. Reaching any other state here means the
     * state machine moved under us, which is not recoverable on a connection whose response is
     * already out, so close rather than guess. Listed individually and with no default: so that a
     * new member is a compile error here instead of a silent close. */
    case KL_HTTP_CONN_PROXY_HEADER:
    case KL_HTTP_CONN_TLS_HANDSHAKE:
    case KL_HTTP_CONN_READING_BODY:
    case KL_HTTP_CONN_PROCESSING:
    case KL_HTTP_CONN_SENDING:
    case KL_HTTP_CONN_WEBSOCKET:
    case KL_HTTP_CONN_HTTP2:
    case KL_HTTP_CONN_SUSPENDED:
        kl_internal_comp_close(s, c);
        break;
    }
}

/* A plaintext stream with no outbound buffer (no allocator at begin_stream): the legacy synchronous
 * spin-write. Only reachable when kl_http_response_enable_drain was skipped, so a fully-produced
 * stream; every other streamed response goes through the output queue (comp_tls_send_stream). */
static void comp_send_stream(struct KlHttpServer *s, KlHttpConn *c) {
    int r;
    do { r = kl_internal_http_response_send_driven(&c->res); } while (r == 1 && c->res.stream_ended);
    if (r < 0) { kl_internal_comp_close(s, c); return; }
    comp_after_send_complete(s, c, kl_internal_http_conn_send_complete(c));
}

/* ── TLS output queue ──────────────────────────────────────────────────────────────────────────
 * In completion mode the TLS engine writes outgoing ciphertext into an in-memory ring
 * (drain_output), not the socket. Every byte of it leaves through ONE per-connection queue, in
 * order, as at most one overlapped send at a time (the backend copies the bytes and reports a single
 * WRITE once all of them are out). Nothing is ever sent synchronously on the loop thread, so a client
 * that stops reading stalls only its own connection: it used to stall the whole loop (a blocking
 * send on IOCP / io_uring accepted sockets, a bounded poll on pollcomp).
 *
 * What waits for the queue: the end of a response (comp_tlsq_resp_mark: the response's bytes are
 * all out, so the next file chunk, keep-alive, drain or close may follow), the next recv on h2
 * (backpressure), the rejection drain's half-close, and a close. See comp_tlsq_settle. */

/* Make room for `add` more queued bytes. 0, or -1 on overflow / allocation failure. */
/* The queue buffer holds [head, len): when a send is in flight from it, its first inflight_len bytes
 * are that send's, then the unposted bytes. A backend may read a posted region in place until the
 * send completes (completion.h permits it), so while it is in flight the region must not move: no
 * compaction, no realloc, no reuse. Growing then moves only the unposted bytes to a new buffer and
 * keeps the old one (comp_tlsq_old) until the send completes. */
static int comp_tlsq_pinned(const KlHttpConn *c) {
    return c->comp_tlsq_inflight && c->comp_tlsq_old == NULL;
}

/* Bytes queued and not yet posted. */
static size_t comp_tlsq_unposted(const KlHttpConn *c) {
    size_t n = c->comp_tlsq_len - c->comp_tlsq_head;
    return comp_tlsq_pinned(c) ? n - c->comp_tlsq_inflight_len : n;
}

static size_t comp_tlsq_grow_cap(size_t cur, size_t need) {
    size_t ncap = cur ? cur : KL_TLS_FLUSH_CHUNK;
    while (ncap < need) ncap *= 2;
    return ncap;
}

static int comp_tlsq_reserve(KlHttpConn *c, size_t add) {
    if (add > SIZE_MAX / 4 || c->comp_tlsq_len > SIZE_MAX / 4) return -1;
    if (c->comp_tlsq_len + add <= c->comp_tlsq_cap) return 0;
    if (comp_tlsq_pinned(c)) {
        /* Move the unposted bytes to a new buffer; the posted ones stay put until their send
         * completes (comp_tls_on_write frees the old buffer then). */
        size_t from = c->comp_tlsq_head + c->comp_tlsq_inflight_len;
        size_t keep = c->comp_tlsq_len - from;
        size_t ncap = comp_tlsq_grow_cap(c->comp_tlsq_cap, keep + add);
        unsigned char *nb = kl_malloc(c->stream.alloc, ncap);
        if (!nb) return -1;
        if (keep) memcpy(nb, c->comp_tlsq + from, keep);
        c->comp_tlsq_old = c->comp_tlsq;
        c->comp_tlsq_old_cap = c->comp_tlsq_cap;
        c->comp_tlsq = nb;
        c->comp_tlsq_cap = ncap;
        c->comp_tlsq_head = 0;
        c->comp_tlsq_len = keep;
        return 0;
    }
    if (c->comp_tlsq_head > 0) {   /* nothing of this buffer is in flight: drop the sent front */
        memmove(c->comp_tlsq, c->comp_tlsq + c->comp_tlsq_head, c->comp_tlsq_len - c->comp_tlsq_head);
        c->comp_tlsq_len -= c->comp_tlsq_head;
        c->comp_tlsq_head = 0;
    }
    size_t need = c->comp_tlsq_len + add;
    if (need <= c->comp_tlsq_cap) return 0;
    size_t ncap = comp_tlsq_grow_cap(c->comp_tlsq_cap, need);
    unsigned char *nb = kl_realloc(c->stream.alloc, c->comp_tlsq, c->comp_tlsq_cap, ncap);
    if (!nb) return -1;
    c->comp_tlsq = nb;
    c->comp_tlsq_cap = ncap;
    return 0;
}

/* The send in flight completed: release its region (or the old buffer it lived in). */
static void comp_tlsq_retire(KlHttpConn *c) {
    if (c->comp_tlsq_old) {
        kl_free(c->stream.alloc, c->comp_tlsq_old, c->comp_tlsq_old_cap);
        c->comp_tlsq_old = NULL;
        c->comp_tlsq_old_cap = 0;
    } else {
        c->comp_tlsq_head += c->comp_tlsq_inflight_len;
        if (c->comp_tlsq_head == c->comp_tlsq_len)          /* all sent: start over at the front */
            c->comp_tlsq_head = c->comp_tlsq_len = 0;
    }
    c->comp_tlsq_inflight = 0;
    c->comp_tlsq_inflight_len = 0;
}

/* Move everything in the engine's output ring onto the queue. 0, or -1 on error. */
static int comp_tlsq_absorb_ring(KlHttpConn *c) {
    for (;;) {
        if (comp_tlsq_reserve(c, KL_TLS_FLUSH_CHUNK) < 0) return -1;
        kl_ssize_t d = c->tls->drain_output(c->tls, c->comp_tlsq + c->comp_tlsq_len,
                                            c->comp_tlsq_cap - c->comp_tlsq_len);
        if (d < 0) return -1;
        if (d == 0) return 0;
        c->comp_tlsq_len += (size_t)d;
        c->comp_tlsq_appended += (uint64_t)d;
    }
}

/* One send carries at most this much of the queue (and never more than the backend takes). A long
 * transfer then completes, and so shows progress, every so often on every backend (an overlapped
 * send is otherwise reported only once all of it is out), and a backend's copy of a send stays
 * small however long the queue grows. */
#define KL_COMP_QUEUE_POST_MAX (256u * 1024u)

/* Post the next part of the queue as one send, unless one is already in flight (its completion
 * posts the rest). The posted region stays where it is until that completion. 0, or -1 if the post
 * failed (nothing changed then). */
static int comp_tlsq_kick(KlHttpConn *c) {
    if (c->comp_tlsq_inflight) return 0;
    size_t n = comp_tlsq_unposted(c);
    if (n == 0) return 0;
    size_t cap = KL_COMP_QUEUE_POST_MAX;
    size_t bmax = kl_internal_comp_send_max_raw(&c->stream);
    if (bmax && bmax < cap) cap = bmax;
    if (n > cap) n = cap;
    KlIoVec iov = { c->comp_tlsq + c->comp_tlsq_head, n };
    if (kl_internal_comp_post_send(c, &iov, 1, n) < 0) return -1;
    c->comp_tlsq_inflight = 1;
    c->comp_tlsq_inflight_len = n;
    return 0;
}

/* A read may owe a control flight. Drain a bounded amount and leave the
 * remainder in the provider. Existing application output may already exceed the
 * admission bound; it continues unchanged while this read waits for send progress.
 * Returns 1 while backpressured, 0 when drained, -1 on allocation/provider/post error. */
int kl_internal_comp_tls_control_flush(KlHttpConn *c) {
    c->comp_tls_control_pending = 1;
    /* At most one normal send's worth of full-size drain calls per continuation.
     * Even a provider yielding tiny fragments must yield after actual send progress. */
    for (unsigned calls = 0; calls < KL_COMP_QUEUE_POST_MAX / KL_TLS_FLUSH_CHUNK; calls++) {
        uint64_t queued = c->comp_tlsq_appended - c->comp_tlsq_sent;
        if (queued >= KL_COMP_STREAM_QUEUE_MAX) {
            if (comp_tlsq_kick(c) < 0) return -1;
            return 1;
        }
        size_t cap = KL_COMP_STREAM_QUEUE_MAX - (size_t)queued;
        if (cap > KL_TLS_FLUSH_CHUNK) cap = KL_TLS_FLUSH_CHUNK;
        if (comp_tlsq_reserve(c, cap) < 0) return -1;
        kl_ssize_t n = c->tls->drain_output(c->tls, c->comp_tlsq + c->comp_tlsq_len, cap);
        if (n < 0 || (size_t)n > cap) return -1;
        if (n == 0) {
            c->comp_tls_control_pending = 0;
            return comp_tlsq_kick(c);
        }
        c->comp_tlsq_len += (size_t)n;
        c->comp_tlsq_appended += (uint64_t)n;
    }
    if (comp_tlsq_kick(c) < 0) return -1;
    return 1;
}

static int comp_tlsq_idle(const KlHttpConn *c) {
    return !c->comp_tlsq_inflight && comp_tlsq_unposted(c) == 0;
}

/* A queue buffer up to this size is kept between responses (what the TLS engine's output normally
 * needs: one absorbed chunk beside what is still queued); a larger one was grown for one large
 * response (a buffered body above the backend's send_max, a big TLS record run). */
#define KL_COMP_TLSQ_KEEP (2u * KL_TLS_FLUSH_CHUNK)

/* A response is fully out: give back a buffer grown past the normal size, so a kept-alive
 * connection does not hold a copy of its largest response until its slot is released. Only when
 * the queue is idle (no send in flight reads it in place, nothing unposted). */
static void comp_tlsq_shrink_idle(KlHttpConn *c) {
    if (!comp_tlsq_idle(c) || c->comp_tlsq_old || c->comp_tlsq_cap <= KL_COMP_TLSQ_KEEP) return;
    kl_free(c->stream.alloc, c->comp_tlsq, c->comp_tlsq_cap);
    c->comp_tlsq = NULL;
    c->comp_tlsq_cap = c->comp_tlsq_len = c->comp_tlsq_head = 0;
}

/* Run what waits for an empty queue: the drain's half-close, the deferred recv, a close, a plaintext
 * response held back behind interim output. Returns 1 if the connection was closed (the caller must
 * not touch it), else 0. */
static void comp_after_state(struct KlHttpServer *s, KlHttpConn *c, KlHttpConnState st);

static int comp_tlsq_settle(struct KlHttpServer *s, KlHttpConn *c) {
    if (!comp_tlsq_idle(c) || c->comp_tls_control_pending) return 0;
    if (c->comp_tlsq_then_close) {
        /* A parsed WS Close may still hold its reply behind read-generated
         * control. Its protocol fence flushes that drain before final close. */
        if (c->state == KL_HTTP_CONN_WEBSOCKET) {
            const KlWsServerHooks *ws = kl_internal_ws_server_hooks();
            if (ws && ws->drain_pending && ws->drain_pending(c)) return 0;
        }
        kl_internal_comp_close(s, c);
        return 1;
    }
    if (c->comp_tlsq_then_send) {
        /* Posted directly (a file body goes out zero-copy), so only once the queue is idle: two
         * sends in flight could reorder, and their completions could not be told apart. */
        c->comp_tlsq_then_send = 0;
        if (c->tls) {
            /* A control flight deferred this response before encryption. Keep it
             * on the TLS path rather than posting application bytes directly. */
            unsigned gen = c->comp_gen;
            comp_after_state(s, c, KL_HTTP_CONN_SENDING);
            return c->comp_gen != gen || c->comp_closing;
        }
        if (comp_send_response(c) < 0) { kl_internal_comp_close(s, c); return 1; }
        return 0;
    }
    if (c->comp_tlsq_then_shutwr) {
        c->comp_tlsq_then_shutwr = 0;
        const KlSocketProvider *sp = c->stream.ctx ? c->stream.ctx->sockets : NULL;
        (void)kl_sock_shutdown(sp, c->stream.fd, KL_SHUT_WR);
        /* The drain's output is out now: its time bound starts here, not when the drain began
         * with the output still queued. */
        kl_internal_http_conn_drain_restart(c, kl_monotonic_ms());
    }
    if (c->comp_tlsq_then_recv) {
        c->comp_tlsq_then_recv = 0;
        if (!c->comp_recv_posted && kl_internal_comp_post_recv(c) < 0) { kl_internal_comp_close(s, c); return 1; }
    }
    return 0;
}

/* Queue whatever the TLS engine has produced and start sending it. Never blocks. Exported
 * (completion_internal.h): the h2/ws drives call it after feeding their session. 0 or -1. */
int kl_internal_comp_tls_flush(KlHttpConn *c) {
    if (c->comp_tls_control_pending) return comp_tlsq_kick(c); /* its send completion owns the provider */
    if (c->tls && comp_tlsq_absorb_ring(c) < 0) return -1;
    return comp_tlsq_kick(c);
}

/* Queued plaintext a producer may add to before its writes are refused as would-block: an async
 * stream producer (outside the handler; its writes then stay in the response's outbound buffer,
 * which bounds them) and a WebSocket connection (its frames, sent at any time, would otherwise pile
 * up for a client that stops reading: the connection is exempt from the idle sweep). */
/* A producer write must fit in the remaining allowance. Checking only whether the queue is already
 * full lets one large write jump arbitrarily far past the bound before backpressure starts. */
static int comp_stream_queue_full(const KlHttpConn *c, size_t add) {
    size_t queued = comp_tlsq_unposted(c);
    return queued >= KL_COMP_STREAM_QUEUE_MAX ||
           add > KL_COMP_STREAM_QUEUE_MAX - queued;
}

/* http_internal.h: a TLS WebSocket write of `add` bytes on a completion loop must wait (the producer
 * bound a plaintext WebSocket has in kl_internal_comp_queue_write). Checked before the engine encrypts it:
 * the engine's output goes onto the queue at once, so the engine itself never refuses. */
int kl_internal_comp_ws_queue_full(const KlHttpConn *c, size_t add) {
    return c->state == KL_HTTP_CONN_WEBSOCKET && comp_stream_queue_full(c, add);
}

/* http_internal.h: an HTTP/2 connection's frames, under the same producer bound. The session hands
 * over a frame whole and keeps a refused one, so a single frame larger than the bound itself would
 * never fit and the connection would stall for good: an idle queue (nothing unposted) takes it, and
 * everything after it waits for it as usual. (The bundled nghttp2 session writes at most one 16 KiB
 * DATA frame or one header block at a time; a custom session may write more.) */
int kl_internal_comp_http2_queue_full(const KlHttpConn *c, size_t add) {
    if (c->state != KL_HTTP_CONN_HTTP2) return 0;
    if (add > KL_COMP_STREAM_QUEUE_MAX && comp_tlsq_unposted(c) == 0) return 0;
    return comp_stream_queue_full(c, add);
}

/* http_internal.h: conn_write on a plaintext completion-driven connection. Queue the bytes and start
 * sending them; the queue takes everything (as the TLS engine's ring does once absorbed), so a frame
 * or a response is never cut short. len, or -1 on allocation failure or a closing connection. */
kl_ssize_t kl_internal_comp_queue_write(KlHttpConn *c, const void *buf, size_t len) {
    if (len == 0) return 0;
    if (c->comp_closing || len > (size_t)INTPTR_MAX) return -1;
    /* A WebSocket client that does not read its frames: would-block, as a full socket is on
     * readiness. The drain (if enabled) keeps the frame, bounded by its own size; without one the
     * frame fails and the connection closes. */
    if (c->state == KL_HTTP_CONN_WEBSOCKET && comp_stream_queue_full(c, len)) {
        c->comp_ws_refused++;
        return 0;
    }
    if (comp_tlsq_reserve(c, len) < 0) return -1;
    memcpy(c->comp_tlsq + c->comp_tlsq_len, buf, len);
    c->comp_tlsq_len += len;
    c->comp_tlsq_appended += (uint64_t)len;
    if (comp_tlsq_kick(c) < 0) {
        /* Not taken after all: undo the append, so a caller that retries does not send it twice. */
        c->comp_tlsq_len -= len;
        c->comp_tlsq_appended -= (uint64_t)len;
        return -1;
    }
    return (kl_ssize_t)len;
}

/* http_response_internal.h: the response's loop drives its connections by completion. */
int kl_internal_http_comp_stream_driven(const KlHttpResponse *res) {
    return res->ctx && (kl_internal_event_caps(&res->ctx->loop) & KL_EVENT_CAP_COMPLETION) != 0;
}

/* http_response_internal.h: the streamed response's outbound-buffer writer on a completion loop. Only
 * the response embedded in a pooled connection has a queue to go to (the server marks it: the
 * stream_inflight field); any other response on a completion loop (an HTTP/2 stream's, a
 * standalone one) is refused rather than taken for a connection it is not part of. While the handler
 * runs, or while the driver itself moves the buffer onto the queue, everything is taken: nothing can
 * drain meanwhile. */
kl_ssize_t kl_internal_http_comp_stream_write(KlHttpResponse *res, const char *data, size_t len) {
    if (!res->stream_inflight) return -1;
    KlHttpConn *c = (KlHttpConn *)((char *)res - offsetof(KlHttpConn, res));
    if (!c->comp_driven) return -1;
    if (!c->comp_stream_flushing && c->state != KL_HTTP_CONN_PROCESSING &&
        comp_stream_queue_full(c, len))
        return 0;
    return kl_internal_comp_queue_write(c, data, len);
}

/* http_response_internal.h: whether the completion machinery owns this response's transmission. Only
 * the response embedded in a pooled connection has a driver here (the stream_inflight mark), and only
 * a connection accepted on a completion loop is driven by it (comp_driven). */
int kl_internal_http_comp_owns_output(const KlHttpResponse *res) {
    if (!res || !res->stream_inflight) return 0;
    const KlHttpConn *c = (const KlHttpConn *)((const char *)res - offsetof(KlHttpConn, res));
    return c->comp_driven;
}

/* http_response_internal.h: what the connection's output queue holds of a pooled, completion-driven
 * response and has not seen completed. While the response streams, the queue carries only its
 * output (the head, the chunks; ciphertext with TLS), so the appended-but-not-sent count is it. */
size_t kl_internal_http_comp_stream_queued(const KlHttpResponse *res) {
    if (!res->stream_inflight) return 0;
    const KlHttpConn *c = (const KlHttpConn *)((const char *)res - offsetof(KlHttpConn, res));
    if (!c->comp_driven) return 0;
    uint64_t q = c->comp_tlsq_appended - c->comp_tlsq_sent;
    return q > (uint64_t)SIZE_MAX ? SIZE_MAX : (size_t)q;
}

/* The completion-driven TLS connection a streamed response belongs to, when its writes are the
 * producer's own (not the driver moving them: comp_stream_flushing), else NULL. */
static KlHttpConn *comp_stream_tls_conn(KlHttpResponse *res) {
    if (!res->stream_inflight) return NULL;
    KlHttpConn *c = (KlHttpConn *)((char *)res - offsetof(KlHttpConn, res));
    if (!c->comp_driven || c->comp_stream_flushing || !c->tls) return NULL;
    return c;
}

/* http_response_internal.h: before a streamed TLS write. The producer gets the bound a plaintext one
 * has (kl_internal_http_comp_stream_write): past it the write is refused as would-block before it reaches the
 * engine (whose ring is bounded and fails the connection when full), so the response's drain
 * buffers it, itself bounded, and then the producer is told. Each send that completes moves the
 * drain on (comp_tls_on_write). */
int kl_internal_http_comp_stream_tls_full(KlHttpResponse *res) {
    if (res->stream_inflight) {
        const KlHttpConn *owner = (const KlHttpConn *)((const char *)res - offsetof(KlHttpConn, res));
        if (owner->comp_driven && owner->comp_tls_control_pending) return 1;
    }
    const KlHttpConn *c = comp_stream_tls_conn(res);
    return c && c->state != KL_HTTP_CONN_PROCESSING &&
           comp_tlsq_unposted(c) >= KL_COMP_STREAM_QUEUE_MAX;
}

/* http_response_internal.h: after a streamed TLS write the engine took. The driver moves the output
 * itself while it sends the stream; anywhere else (the handler, a timer while suspended) it goes
 * onto the queue now. */
int kl_internal_http_comp_stream_tls_flush(KlHttpResponse *res) {
    KlHttpConn *c = comp_stream_tls_conn(res);
    return c ? kl_internal_comp_tls_flush(c) : 0;
}

/* Close once the queued output is out (a Close frame, an alert, a final response), or now when
 * nothing is queued. Exported (completion_internal.h). */
void kl_internal_comp_close_after_output(struct KlHttpServer *s, KlHttpConn *c) {
    /* A WS Close held in the protocol drain is still accepted output. Keep
     * only its output driver alive, never a failed or shut-down TLS session. */
    int ws_fence = c->state == KL_HTTP_CONN_WEBSOCKET && c->comp_tlsq_then_close;
    if (c->tls && c->state == KL_HTTP_CONN_WEBSOCKET && !c->tls_failed &&
        !c->tls_shutdown_sent && !c->comp_closing) {
        const KlWsServerHooks *ws = kl_internal_ws_server_hooks();
        if (ws && ws->drain_pending && ws->drain_pending(c)) {
            if (!c->comp_tlsq_then_close) c->last_active_ms = kl_monotonic_ms();
            c->comp_tlsq_then_close = 1;
            return;
        }
    }
    if (!comp_tlsq_idle(c)) {
        /* CLOSED, so the idle sweep times it out if the client never reads; and the idle clock starts
         * now, so output just queued (after a long suspension, say) gets its full timeout. */
        c->state = KL_HTTP_CONN_CLOSED;
        c->comp_tlsq_then_close = 1;
        if (!ws_fence) c->last_active_ms = kl_monotonic_ms();
        return;
    }
    kl_internal_comp_close(s, c);
}

/* completion_internal.h: a TLS read failed. If it is the client's clean end (its close_notify,
 * at_eof), the client sends nothing more, as with its FIN: what is queued for it still goes, then the
 * server's own close_notify, then the close once that is out (a close over nothing unread is a FIN,
 * not a reset). The release cannot send the alert itself on a completion loop (nothing is posted on
 * a closing connection), so it is written here, once. Any other failure closes now. */
void kl_internal_comp_tls_read_failed(struct KlHttpServer *s, KlHttpConn *c) {
    if (!(c->tls->at_eof && c->tls->at_eof(c->tls))) { kl_internal_comp_close(s, c); return; }
    if (!c->tls_shutdown_sent) {
        KlTlsResult r = c->tls->shutdown(c->tls, c->stream.fd);
        c->tls_shutdown_sent = 1;
        if (r == KL_TLS_WANT_WRITE || r == KL_TLS_ERROR) c->tls_shutdown_abandoned = 1;
    }
    if (kl_internal_comp_tls_flush(c) < 0) { kl_internal_comp_close(s, c); return; }
    kl_internal_comp_close_after_output(s, c);
}

/* Read the next recv once the queued output is out (h2: no new input while output is pending), or
 * now when nothing is queued. Exported (completion_internal.h). */
void kl_internal_comp_recv_after_output(struct KlHttpServer *s, KlHttpConn *c) {
    if (!comp_tlsq_idle(c)) { c->comp_tlsq_then_recv = 1; return; }
    if (kl_internal_comp_post_recv(c) < 0) kl_internal_comp_close(s, c);
}

/* An HTTP/2 connection reads while its output is queued, as a readiness loop does (READ stays
 * armed): one stream's output can keep the queue busy indefinitely (a streamed response), and the
 * client's frames for its other streams (RST_STREAM, WINDOW_UPDATE, new requests) must not wait
 * behind it. What the input can make the server hold is bounded by the session (concurrent streams,
 * queued control-frame acknowledgements) and the output queue's producer bound
 * (kl_internal_comp_http2_queue_full). One receive at a time: it lands at read_buf[0] (the ciphertext
 * scratch with TLS). */
void kl_internal_comp_recv_alongside_output(struct KlHttpServer *s, KlHttpConn *c) {
    c->comp_tlsq_then_recv = 0;
    if (c->comp_recv_posted) return;
    if (kl_internal_comp_post_recv(c) < 0) kl_internal_comp_close(s, c);
}

/* completion_http.h: send a final response the engine holds (the sweep's 408), then half-close for
 * the drain or close, each once it is out. A receive still posted completes on its own: a closing
 * connection is released by the last of its completions. */
void kl_internal_http_comp_tls_finish(struct KlHttpServer *s, KlHttpConn *c, int draining) {
    if (kl_internal_comp_tls_flush(c) < 0) { kl_internal_comp_close(s, c); return; }
    if (draining) { (void)comp_tlsq_settle(s, c); return; }
    kl_internal_comp_close_after_output(s, c);
}

/* completion_http.h: a connection that entered the lingering half-close (kl_internal_http_conn_begin_linger)
 * with output possibly still queued, or still in its TLS engine (the close_notify among it): send
 * it, half-close once it is out (comp_tlsq_then_shutwr), and keep one receive posted, whose
 * completion discards (the DRAINING branch of comp_on_read). A receive already posted (an HTTP/2
 * connection reads alongside its output) is that receive. */
void kl_internal_http_comp_linger(struct KlHttpServer *s, KlHttpConn *c) {
    comp_drain_receive(s, c);
}

/* Copy a plaintext response onto the (idle) output queue and mark its end: the queue posts it in
 * pieces no larger than the backend takes, and comp_on_write completes the response once every byte
 * up to the mark is out (comp_tls_on_write). 0, or -1 on allocation or post failure (caller closes). */
static int comp_queue_response(KlHttpConn *c, const KlIoVec *iov, int n, size_t total) {
    if (comp_tlsq_reserve(c, total) < 0) return -1;
    for (int i = 0; i < n; i++) {
        if (iov[i].len == 0) continue;
        memcpy(c->comp_tlsq + c->comp_tlsq_len, iov[i].base, iov[i].len);
        c->comp_tlsq_len += iov[i].len;
        c->comp_tlsq_appended += (uint64_t)iov[i].len;
    }
    c->comp_tlsq_resp_mark = c->comp_tlsq_appended;
    c->comp_tlsq_resp_pending = 1;
    return comp_tlsq_kick(c);
}

/* Encrypt plaintext through the TLS engine onto the output queue, absorbing the engine's ring as it
 * fills (so a response larger than the ring cap is handled). 0, or -1 on error. */
static int comp_tls_queue_plaintext(KlHttpConn *c, const KlIoVec *iov, int n) {
    /* The session failed a write: nothing more to it. A defensive second guard: a marked
     * connection closes before it queues another response on every path a test reaches. */
    if (c->tls_failed) return -1;
    for (int i = 0; i < n; i++) {
        size_t off = 0;
        while (off < iov[i].len) {
            kl_ssize_t w = c->tls->write(c->tls, c->stream.fd,
                                         (const char *)iov[i].base + off, iov[i].len - off);
            if (w < 0) {                   /* the session failed: nothing more to it */
                kl_internal_http_conn_tls_failed(c);
                return -1;
            }
            off += (size_t)w;
            /* Absorb what this write produced; that also frees ring space, so a WANT_WRITE (w == 0,
             * ring at cap) makes progress on the next iteration. */
            if (comp_tlsq_absorb_ring(c) < 0) return -1;
        }
    }
    return 0;
}

/* Queue an already-materialised plaintext response part (head, buffered body, a file chunk) and mark
 * its end: comp_on_write continues the response once every byte up to here is out. 0, or -1 on error
 * (caller closes). */
static int comp_tls_post_encrypted(KlHttpConn *c, const KlIoVec *iov, int n) {
    if (comp_tls_queue_plaintext(c, iov, n) < 0) return -1;
    c->comp_tlsq_resp_mark = c->comp_tlsq_appended;
    c->comp_tlsq_resp_pending = 1;
    return comp_tlsq_kick(c);
}

/* Read the next file chunk (kl_plat_file_pread, the portable file seam, not IOCP),
 * encrypt it and post it overlapped, advancing res->file_offset. Returns 1 if a chunk
 * was posted, 0 if the file is fully sent, -1 on error. Sequenced by comp_on_write so
 * memory stays bounded to one chunk regardless of file size. */
static int comp_tls_send_file_chunk(KlHttpConn *c) {
    if (c->res.file_offset >= c->res.file_size) return 0;
    size_t remaining = (size_t)(c->res.file_size - c->res.file_offset);
    char fbuf[KL_COMP_TLS_FILE_CHUNK];
    size_t to_read = remaining < sizeof(fbuf) ? remaining : sizeof(fbuf);
    kl_ssize_t nr = kl_plat_file_pread(c->res.file_fd, fbuf, to_read,
                                    (long long)c->res.file_offset);
    if (nr <= 0) return -1;
    KlIoVec seg = { fbuf, (size_t)nr };
    if (comp_tls_post_encrypted(c, &seg, 1) < 0) return -1;
    c->res.file_offset += (uint64_t)nr;
    return 1;
}

/* Encrypt a buffered/file response and post it overlapped, so a slow client never
 * blocks the loop. Buffered bodies go in one send. A file body sends the head here; its
 * bytes stream as overlapped chunks on subsequent WRITE completions (comp_on_write →
 * send_file_chunk). Streaming is handled by comp_tls_send_stream. */
static void comp_tls_send_response(struct KlHttpServer *s, KlHttpConn *c) {
    char cl_buf[48];
    KlIoVec iov[7];
    size_t total = 0;
    /* For FILE mode this is head-only; the file bytes follow (comp_on_write). */
    int n = kl_internal_http_response_build_iovec(&c->res, iov, 7, cl_buf, sizeof(cl_buf), &total);
    if (n < 0) { kl_internal_comp_close(s, c); return; }
    if (comp_tls_post_encrypted(c, iov, n) < 0) kl_internal_comp_close(s, c);
}

/* Chunked/streaming response (KL_HTTP_BODY_STREAM) through the output queue. The streaming write
 * path (kl_internal_http_response_send_driven → response_drain_writer) puts it there: with TLS by encrypting
 * into the engine's out ring, which is moved onto the queue after each send (making room in the
 * ring); in plaintext directly (kl_internal_http_comp_stream_write). Then mark the end. The response
 * completes (comp_on_write) once the queue has sent up to the mark, so a client that reads slowly
 * holds only its own connection. */
static void comp_tls_send_stream(struct KlHttpServer *s, KlHttpConn *c) {
    int r;
    for (int pass = 0; ; pass++) {
        /* The producer's on_drain is held back while the driver moves the buffer past the queue's
         * bound (comp_stream_flushing), and fired once the bound applies again, so its writes are
         * bounded like any other (as in comp_tls_on_write). It fires when it always has: the drain
         * held bytes and the move emptied it. */
        const int was_ended = c->res.stream_ended;
        const int had_pending = c->res.drain_enabled && kl_drain_pending(&c->res.drain);
        KlDrainCb cb = c->res.drain_enabled ? c->res.drain.on_drain : NULL;
        void *cb_ctx = c->res.drain.drain_ctx;
        if (cb) c->res.drain.on_drain = NULL;
        c->comp_stream_flushing = 1;                /* the outbound buffer goes onto the queue whole */
        do {
            r = kl_internal_http_response_send_driven(&c->res);
            if (r < 0) break;
            if (kl_internal_comp_tls_flush(c) < 0) { r = -1; break; }   /* ring → queue (TLS), then send */
        } while (r == 1 && c->res.stream_ended);
        c->comp_stream_flushing = 0;
        if (cb) c->res.drain.on_drain = cb;
        if (r < 0) { kl_internal_comp_close(s, c); return; }
        if (!cb || !had_pending || kl_drain_pending(&c->res.drain)) break;
        const unsigned gen = c->comp_gen;
        cb(cb_ctx);                                 /* may write (bounded), end or cancel */
        /* The callback may release c (comp_gen bumped), which cppcheck cannot see through it. */
        /* cppcheck-suppress knownConditionTrueFalse */
        if (c->comp_gen != gen || c->comp_closing) return;   /* it ended the connection */
        /* It ended the stream: move the terminator (and what it wrote) on, as the loop above does
         * for a stream that was already ended. At most once more. */
        if (pass > 0 || was_ended || !c->res.stream_ended) break;
    }
    c->comp_tlsq_resp_mark = c->comp_tlsq_appended;
    c->comp_tlsq_resp_pending = 1;
    if (comp_tlsq_idle(c)) {                        /* nothing to send: complete now */
        c->comp_tlsq_resp_pending = 0;
        comp_after_send_complete(s, c, kl_internal_http_conn_send_complete(c));
    }
}

/* Act on the state a completed request produced. */
static void comp_after_state(struct KlHttpServer *s, KlHttpConn *c, KlHttpConnState st) {
    switch (st) {
    case KL_HTTP_CONN_SENDING:
        if (c->tls && c->comp_tls_control_pending) {
            /* The bounded control drain owns the provider until its flight has
             * been admitted. Its SEND continuation resumes this response. */
            c->comp_tlsq_then_send = 1;
            return;
        }
        /* The answer to a rejected request: discard the rest of its body meanwhile (one receive). */
        if (c->reject_discard && !c->reject_input_done && !c->comp_recv_posted) {
            c->stream.read_len = 0;
            if (kl_internal_comp_post_recv(c) < 0) { kl_internal_comp_close(s, c); return; }
        }
        if (c->res.body_mode == KL_HTTP_BODY_STREAM && (c->tls || c->res.drain_enabled)) {
            comp_tls_send_stream(s, c);        /* through the output queue */
        } else if (c->tls) {
            comp_tls_send_response(s, c);      /* buffered/file: encrypt + overlapped */
        } else if (c->res.body_mode == KL_HTTP_BODY_STREAM) {
            comp_send_stream(s, c);
        } else if (!comp_tlsq_idle(c)) {
            c->comp_tlsq_then_send = 1;        /* after the interim output still going out */
        } else if (comp_send_response(c) < 0) {
            kl_internal_comp_close(s, c);
        }
        break;
    case KL_HTTP_CONN_DRAINING:
        /* Post-rejection drain (#278): the final response is out (and on this axis physically
         * retired before we got here) and SEND is half-closed. Post a recv so each completion
         * discards one bounded chunk; the idle sweep enforces the deadline. With TLS the final
         * response is still in the engine's ring: queue it; the half-close waits for it to go. */
        comp_drain_receive(s, c);
        break;
    case KL_HTTP_CONN_READING_BODY:
        comp_start_body_read(s, c);
        break;
    case KL_HTTP_CONN_HTTP2:
        /* Entered h2 via an h2c Upgrade (plaintext): upgrade_from_h1 already sent the
         * 101 + initial SETTINGS through conn_write and consumed the leftover. Reset the
         * read window so the next recv starts a fresh h2 frame buffer (the HTTP/1.1
         * upgrade request must not be re-fed), then read h2 frames. */
        c->stream.read_len = 0;
        if (kl_internal_comp_tls_flush(c) < 0) { kl_internal_comp_close(s, c); break; }
        kl_internal_comp_recv_alongside_output(s, c);
        break;
    case KL_HTTP_CONN_WEBSOCKET:
        /* WS upgrade done during dispatch: kl_internal_ws_server_upgrade wrote the 101 handshake
         * (and processed any leftover frames) through conn_write; for TLS that ciphertext
         * is in the out ring. Flush it, reset the read window, then read WS frames once it is out
         * (no new input while output is pending: a client that does not read stops being read). */
        c->stream.read_len = 0;
        if (kl_internal_comp_tls_flush(c) < 0) { kl_internal_comp_close(s, c); break; }
        kl_internal_comp_recv_after_output(s, c);
        break;
    case KL_HTTP_CONN_SUSPENDED:
        /* Handler suspended for async I/O: leave the connection parked; it holds
         * no pending op and is exempt from the idle sweep. kl_async_complete resumes it
         * (via kl_internal_http_comp_resume) once the async op finishes. Do nothing. */
        break;
    /* The old if-chain's final `else` caught all of these, and they keep its exact behaviour: a TLS
     * streaming flush, then close. READING belongs here because a dispatch result of READING means
     * the request was answered and the connection is being reused by the caller's own path, not that
     * this helper should post anything; PROCESSING is transient inside dispatch, and a connection
     * cannot still be reading a PROXY header or handshaking once a request has been acted on.
     * Spelled out with no default: so a new member is a compile error rather than a silent close. */
    case KL_HTTP_CONN_READING:
    case KL_HTTP_CONN_PROXY_HEADER:
    case KL_HTTP_CONN_TLS_HANDSHAKE:
    case KL_HTTP_CONN_PROCESSING:
    case KL_HTTP_CONN_CLOSED:
        /* Whatever was written during dispatch (a rejection's final response) is on the output queue
         * (with TLS, possibly still ciphertext in the engine's ring): send it and close once it is
         * out, so the response is delivered. Nothing queued closes now. */
        if (kl_internal_comp_tls_flush(c) < 0) { kl_internal_comp_close(s, c); break; }
        kl_internal_comp_close_after_output(s, c);
        break;

    }
}

/* Run the model-blind headers core on bytes already in read_buf and act. Returns 1
 * if more header bytes are needed (caller posts the next read, per its transport), 0
 * if the request was dispatched/acted-on (or the connection was closed). The TLS read loop reuses it across coalesced records
 * via pending(). */
static int comp_try_reading(struct KlHttpServer *s, KlHttpConn *c) {
    /* HTTP/2 prior-knowledge connection preface (before the HTTP/1.1 parser):
     * mirrors the readiness read loop. A client with prior knowledge opens straight
     * into h2 by sending the 24-byte preface; upgrade and feed the leftover. */
    if (c->h2_config != NULL) {
        static const char h2_preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
        const KlHttp2ServerHooks *h2h = kl_internal_http2_server_hooks();
        if (c->stream.read_len >= 24 && h2h && h2h->upgrade) {
            if (memcmp(c->stream.read_buf, h2_preface, 24) == 0) {
                /* Hand the session the FULL preface, magic included, as the readiness path does:
                 * the session's HTTP/2 engine consumes the connection preface itself. */
                KlHttpConnState st = (KlHttpConnState)h2h->upgrade(
                    c, &s->router, c->h2_config, c->stream.read_buf, c->stream.read_len);
                comp_after_state(s, c, st);
                return 0;
            }
            /* not a preface: fall through to the HTTP/1.1 parser */
        } else if (c->stream.read_len < 24 &&
                   memcmp(c->stream.read_buf, h2_preface, c->stream.read_len) == 0) {
            return 1;   /* partial preface: need more bytes (never compares past the preface) */
        }
    }

    /* Only the bytes the parser has not seen yet: it holds its place across reads. */
    const char *rest = NULL;
    size_t rest_len = 0;
    KlHttp1ParseResult pr = kl_internal_http_conn_parse_headers(c, &rest, &rest_len);
    if (pr == KL_HTTP1_PARSE_INCOMPLETE) {
        /* A max_header_size below the read buffer's size is reached before the buffer fills. */
        if (c->stream.read_len >= c->max_header_size) {
            comp_after_state(s, c, kl_internal_http_conn_reject_head(c, KL_HTTP_431_RESPONSE, sizeof(KL_HTTP_431_RESPONSE) - 1));
            return 0;
        }
        return 1;
    }
    if (pr == KL_HTTP1_PARSE_ERROR) {
        if (c->state != KL_HTTP_CONN_READING) { kl_internal_comp_close(s, c); return 0; }
        comp_after_state(s, c, kl_internal_http_conn_reject_head(c, KL_HTTP_400_RESPONSE, sizeof(KL_HTTP_400_RESPONSE) - 1));
        return 0;
    }

    c->comp_drive_head = 1;      /* this drive's one head (comp_tls_drive) */
    KlHttpConnState st = (pr == KL_HTTP1_PARSE_HEADERS_OK)
        ? kl_internal_http_conn_dispatch_request(c, &s->router, rest, rest_len)
        : kl_internal_http_conn_dispatch_request(c, &s->router, NULL, 0);
    comp_after_state(s, c, st);
    return 0;
}

/* Honor max_header_size on the completion path, mirroring the readiness path
 * (kl_internal_http_conn_on_readable): when the read buffer is full but the request headers are
 * still incomplete, grow it (doubling, capped at max_header_size); once it has reached
 * max_header_size, best-effort a 431 Request Header Fields Too Large and close. This keeps
 * the two event models observably equivalent for over-limit headers (a configured
 * max_header_size above the base read buffer is honored, and an over-limit header set gets a
 * 431 rather than a bare close). Returns 0 (room remains, no growth needed), 1 (grew), or
 * -1 (431 sent + connection closed; caller must return). */
static int comp_grow_headers_or_431(struct KlHttpServer *s, KlHttpConn *c) {
    if (c->stream.read_len < c->stream.read_cap)
        return 0;                                   /* room remains: read into it as-is */
    if (c->stream.read_cap >= c->max_header_size) {
        comp_after_state(s, c, kl_internal_http_conn_reject_head(c, KL_HTTP_431_RESPONSE, sizeof(KL_HTTP_431_RESPONSE) - 1));
        return -1;
    }
    size_t new_cap = c->stream.read_cap * 2;
    if (new_cap > c->max_header_size) new_cap = c->max_header_size;
    if (new_cap <= c->stream.read_cap || new_cap > SIZE_MAX / 2) {
        comp_after_state(s, c, kl_internal_http_conn_reject_head(c, KL_HTTP_431_RESPONSE, sizeof(KL_HTTP_431_RESPONSE) - 1));
        return -1;
    }
    char *nb = kl_realloc(c->stream.alloc, c->stream.read_buf, c->stream.read_cap, new_cap);
    if (!nb) {
        comp_after_state(s, c, kl_internal_http_conn_reject_head(c, KL_HTTP_431_RESPONSE, sizeof(KL_HTTP_431_RESPONSE) - 1));
        return -1;
    }
    c->stream.read_buf = nb;
    c->stream.read_cap = new_cap;
    /* The realloc may have moved read_buf, so every pointer the parser handed out is stale: start
     * the header parse over on the whole (moved) buffer, as the readiness path does. */
    c->parser->reset(c->parser);
    memset(&c->req, 0, sizeof(c->req));
    c->hdr_parsed = 0;
    return 1;
}

/* Plaintext headers path: parse what's in read_buf; on need-more, grow (or 431) then read. */
static void comp_drive_reading(struct KlHttpServer *s, KlHttpConn *c) {
    if (comp_try_reading(s, c) == 1) {
        if (comp_grow_headers_or_431(s, c) < 0) return;   /* over-limit: 431 sent + closed */
        if (kl_internal_comp_post_recv(c) < 0) kl_internal_comp_close(s, c);
    }
}

/* Feed a completed body read through the model-blind body core, then act. */
static void comp_drive_body(struct KlHttpServer *s, KlHttpConn *c) {
#ifdef KEEL_DEBUG
    /* No receive is in flight while body bytes are kept (kl_internal_http_comp_post_read refuses, the resume
     * and the carry drive feed them first): this receive's bytes are the only ones in read_buf. */
    assert(c->body_kept == 0 && "a body receive completed while kept body bytes were unfed");
#endif
    /* While the body core consumes read_buf, a resume from on_data must not post a receive into
     * it; comp_after_state below posts the next one (the pause is already cleared). */
    c->comp_in_body_drive = 1;
    KlHttpConnState st = kl_internal_http_conn_ingest_body(c, c->stream.read_len);
    c->comp_in_body_drive = 0;
    comp_after_state(s, c, st);
}

/* Drive a TLS connection after the backend has fed newly-received ciphertext to the
 * engine (kl_internal_comp_drain → tls->feed_input). Handshake, then decrypt into read_buf and
 * run the model-blind core: reusing kl_internal_http_conn_on_handshake / comp_try_reading /
 * kl_internal_http_conn_ingest_body verbatim. Because TLS records can arrive coalesced in one recv,
 * each decrypt phase loops on pending() so buffered plaintext isn't stranded waiting
 * for the next network read. Ciphertext output is flushed synchronously. */
static void comp_tls_drive_once(struct KlHttpServer *s, KlHttpConn *c);

/* Drive a TLS connection, never re-entrantly: a drive can lead (through a dispatch, a send that
 * completes at once, a resumed body read) to a request to drive the same connection again, which the
 * running drive then honours by looping, on the state it left, instead of a nested drive working on
 * state the outer one still holds. Stops once the connection was released or is closing. */
static void comp_tls_drive(struct KlHttpServer *s, KlHttpConn *c) {
    if (c->comp_tls_control_pending) return; /* its send completion drains before provider retry */
    if (c->comp_tls_driving) { c->comp_tls_redrive = 1; return; }
    unsigned gen = c->comp_gen;
    c->comp_tls_driving = 1;
    c->comp_drive_head = 0;
    for (;;) {
        c->comp_tls_redrive = 0;
        comp_tls_drive_once(s, c);
        if (c->comp_gen != gen || c->comp_closing || !c->comp_tls_redrive) break;
        /* One request head per drive: a request to drive again once this call dispatched a head,
         * with the connection waiting for its next one, is left to the carry pass. The body of the
         * request it dispatched is still this drive's to continue. */
        if (c->comp_drive_head && c->state == KL_HTTP_CONN_READING) {
            kl_internal_http_conn_carry_mark(c);
            break;
        }
    }
    if (c->comp_gen == gen) c->comp_tls_driving = 0;   /* a release already cleared it */
}

static void comp_tls_drive_once(struct KlHttpServer *s, KlHttpConn *c) {
    /* Upgraded connections drive through the completion-drive seam (NULL in a
     * freestanding HTTP/1.1 build, which never reaches these states). */
    if (c->state == KL_HTTP_CONN_HTTP2) {
        const KlHttp2CompHooks *h2c = kl_internal_http2_comp_hooks();
        if (h2c && h2c->drive) h2c->drive(s, c);       /* ALPN h2 */
        return;
    }
    if (c->state == KL_HTTP_CONN_WEBSOCKET) {
        const KlWsCompHooks *wsc = kl_internal_ws_comp_hooks();
        if (wsc && wsc->drive) wsc->drive(s, c);       /* WS/TLS */
        return;
    }

    if (c->state == KL_HTTP_CONN_TLS_HANDSHAKE) {
        KlHttpConnState st = kl_internal_http_conn_on_handshake(c);      /* reads fed ciphertext */
        if (kl_internal_comp_tls_flush(c) < 0) { kl_internal_comp_close(s, c); return; }   /* push HS records */
        if (st == KL_HTTP_CONN_TLS_HANDSHAKE) {
            /* A full memory BIO can block halfway through a flight. The peer may need the
             * remainder before it can reply. Let the send completion retry the handshake,
             * without feeding another receive. An empty queue has no writable event to wait
             * for, so fail a provider that cannot make progress instead of spinning. */
            if (c->tls_want == KL_EVENT_WRITE) {
                if (comp_tlsq_idle(c)) kl_internal_comp_close(s, c);
                return;
            }
            if (kl_internal_comp_post_recv(c) < 0) kl_internal_comp_close(s, c);
            return;
        }
        if (st == KL_HTTP_CONN_HTTP2) {                     /* ALPN h2: SETTINGS flushed above */
            c->stream.read_len = 0;
            const KlHttp2CompHooks *h2c = kl_internal_http2_comp_hooks();
            if (h2c && h2c->drive) h2c->drive(s, c);   /* process any buffered h2 frames */
            return;
        }
        if (st != KL_HTTP_CONN_READING) { kl_internal_comp_close_after_output(s, c); return; }   /* an alert */
        /* Handshake complete. Fall through to the read logic below to process any
         * application data already buffered with the handshake (TLS 1.3 0-RTT / a
         * client's Finished coalesced with its first request) rather than blindly
         * waiting for another network read; a plain WANT_READ still posts a recv. */
        c->stream.read_len = 0;
    }

    if (c->state == KL_HTTP_CONN_READING_BODY) {
        for (;;) {
            /* Paused (kl_http_request_pause_body), or complete with its answer pending: stop here,
             * with no receive posted and any records the engine holds left in it; the resume, or the
             * next request once the answer is out, drives them. A pause marks the connection
             * unconditionally (this drive cannot see whether the engine holds whole records): the
             * carry pass skips it while paused and drives it once it is resumed. A body over with its
             * on_complete owed is marked too: the carry pass delivers it (a paused one is not
             * drivable until it is resumed). */
            if (kl_http_conn_body_read_stopped(c)) {
                if (c->stream.read_paused || c->body_complete_owed) kl_internal_http_conn_carry_mark(c);
                return;
            }
            if (c->comp_recv_posted) return;           /* one receive at a time */
            if (c->body_kept) { kl_internal_http_conn_carry_mark(c); return; }   /* never over kept body bytes */
            /* A suspension of this request completed in this iteration (inside its own frame): the
             * records the engine holds wait for the carry pass of a subsequent iteration. */
            if (kl_internal_http_conn_resumed_this_iteration(c)) { kl_internal_http_conn_carry_mark(c); return; }
            kl_ssize_t p = c->tls->read(c->tls, c->stream.fd, c->stream.read_buf, c->stream.read_cap);
            if (p < 0) {                               /* its close_notify, or a failure */
                c->state = KL_HTTP_CONN_CLOSED;        /* committed first: the body ends short */
                kl_internal_http_conn_body_cut(c);              /* then its reader is told, as on readiness */
                kl_internal_comp_tls_read_failed(s, c);
                return;
            }
            if (p == 0) {
                int output = kl_internal_comp_tls_control_flush(c);
                if (output < 0) { kl_internal_comp_close(s, c); return; }
                if (output > 0) return;                              /* WANT_READ: need the network */
                if (kl_internal_comp_post_recv(c) < 0) kl_internal_comp_close(s, c);
                return;
            }
            /* A successful read can also generate a control flight. Give its
             * output a bounded transport owner before on_data can pause or
             * suspend application delivery. The plaintext is still delivered
             * exactly once, even when that owner prevents the next TLS read. */
            unsigned gen = c->comp_gen;
            size_t plaintext = (size_t)p;
            c->stream.read_len = plaintext;
            int output = kl_internal_comp_tls_control_flush(c);
            if (output < 0) { kl_internal_comp_close(s, c); return; }
            if (c->comp_gen != gen || c->comp_closing) return;
#ifdef KEEL_DEBUG
            assert(c->body_kept == 0 && "a TLS body read over kept body bytes still unfed");
#endif
            c->stream.read_len = plaintext;
            c->comp_in_body_drive = 1;
            KlHttpConnState st = kl_internal_http_conn_ingest_body(c, plaintext);
            if (c->comp_gen != gen || c->comp_closing) return;
            c->comp_in_body_drive = 0;
            if (st != KL_HTTP_CONN_READING_BODY) { comp_after_state(s, c, st); return; }
            if (c->comp_tls_control_pending) return;
            /* paused by on_data, or complete: the loop's head stops, posting nothing */
            /* Read again rather than ask pending(), which misses whole records still held as
             * ciphertext: the read decrypts the next one, or says WANT_READ (posting the recv). */
        }
    }

    /* Reading request headers: accumulate decrypted plaintext, parse, dispatch. Only in that state: a
     * repeated drive (comp_tls_drive) may find the connection sending, draining or suspended, and
     * reading the next request then would interleave it with the response still going out. */
    if (c->state != KL_HTTP_CONN_READING) return;
    for (;;) {
        size_t off = c->stream.read_len;
        if (off >= c->stream.read_cap) {   /* buffer full: grow to max_header_size, else 431 + close */
            if (comp_grow_headers_or_431(s, c) < 0) return;
            /* grew: read_cap increased, off (== read_len) unchanged, so space is now available */
        }
        kl_ssize_t p = c->tls->read(c->tls, c->stream.fd, c->stream.read_buf + off, c->stream.read_cap - off);
        if (p < 0) { kl_internal_comp_tls_read_failed(s, c); return; }   /* its close_notify, or a failure */
        if (p == 0) {
            int output = kl_internal_comp_tls_control_flush(c);
            if (output < 0) { kl_internal_comp_close(s, c); return; }
            if (output > 0) return;                                  /* WANT_READ: need the network */
            if (c->comp_recv_posted) return;           /* one receive at a time */
            if (kl_internal_comp_post_recv(c) < 0) kl_internal_comp_close(s, c);
            return;
        }
        /* Preserve the decrypted head while admitting read-generated control
         * output, before dispatch can suspend its application. */
        unsigned gen = c->comp_gen;
        size_t plaintext = off + (size_t)p;
        c->stream.read_len = plaintext;
        int output = kl_internal_comp_tls_control_flush(c);
        if (output < 0) { kl_internal_comp_close(s, c); return; }
        if (c->comp_gen != gen || c->comp_closing) return;
        c->stream.read_len = plaintext;
        if (comp_try_reading(s, c) == 0) return;       /* dispatched / acted / closed */
        if (c->comp_gen != gen || c->comp_closing || c->comp_tls_control_pending) return;
        /* More headers needed: read again (as above, not pending(), which misses whole records
         * held as ciphertext); WANT_READ posts the recv. */
    }
}

/* Set up an accepted connection on the completion loop: acquire a pooled KlHttpConn for `fd`, wire the
 * peer address + response allocator, choose the initial state (PROXY header / TLS handshake / HTTP
 * read), register the socket with the loop (identity = the raw KlStream), and post the first recv.
 * `lease` is the pool-owned release capability committed to this conn (consumed exactly once on
 * close via kl_internal_http_server_conn_release); on the legacy autonomous path it is a zero lease (no credit
 * accounting). On ANY failure the fd is closed and the lease consumed; the caller must not touch
 * `fd` afterward. Shared by the post-driven listener hook and the autonomous accept path. */
static void comp_setup_accepted(struct KlHttpServer *s, KlSocketHandle fd,
                                const KlSockAddr *peer, KlSlotLease lease) {
    KlHttpConn *nc = kl_internal_http_conn_acquire(&s->pool, fd);
    if (!nc) {
        /* Post-driven path: a credit was reserved, so a free slot is guaranteed; reaching here is
         * an invariant failure. Autonomous path: the pool is full (accept-and-drop). Either way,
         * never leak the fd or the credit: close the descriptor and consume the lease. */
        kl_sock_close(s->ev.sockets, fd);
        kl_slot_lease_release(&lease);             /* zero lease → no-op */
        return;
    }
    nc->slot_lease = lease;                        /* consumed once on close (zero lease → no-op) */
    kl_internal_http_conn_carry_clear(s, nc);                   /* a slot never starts marked */
    nc->comp_driven = 1;                           /* TLS output goes through the output queue */
    nc->peer_source = KL_HTTP_PEER_SOCKET;
    /* The backend already converted the native accept peer to the neutral KlSockAddr
     * once at its seam; copy it straight in. KL_AF_UNSPEC = unavailable. */
    nc->stream.peer_addr = *peer;
    nc->res.alloc = &s->alloc_storage;
    (void)kl_sock_set_tcp_nodelay(nc->stream.ctx ? nc->stream.ctx->sockets : NULL, nc->stream.fd, 1);

    /* HTTP/2 over the completion loop is supported: h2_config is left intact, so
     * kl_internal_http_conn_on_handshake may run the ALPN-h2 upgrade and comp_tls_drive / comp_after_
     * state route KL_HTTP_CONN_HTTP2 to kl_internal_comp_http2_drive. */

    /* TLS needs the backend's memory-BIO ops (feed_input/drain_output) on a completion loop:
     * reject a backend that lacks them before doing anything else. */
    if (nc->tls && (!nc->tls->feed_input || !nc->tls->drain_output)) {
        kl_internal_comp_close(s, nc);   /* backend can't do completion-mode TLS (releases conn + lease) */
        return;
    }

    /* PROXY protocol: a trusted-source connection sends a plaintext PROXY header
     * before any TLS/HTTP. Reached only through the PROXY seam: NULL in a
     * freestanding firmware server (proxy_protocol.c not linked; proxy_trusted_cidrs
     * never set), so this is skipped and the archive omits the hosted PROXY parser.
     * Mirrors the readiness accept gate (http_server.c). */
    const KlProxyHooks *ph = kl_internal_proxy_hooks();
    if (s->proxy_cidr_count > 0 && ph && ph->cidr_match &&
        kl_sockaddr_family(&nc->stream.peer_addr) != KL_AF_UNSPEC &&
        ph->cidr_match(s->proxy_cidrs, s->proxy_cidr_count, &nc->stream.peer_addr)) {
        nc->state = KL_HTTP_CONN_PROXY_HEADER;   /* TLS memory-BIO enabled later, after the header */
    } else if (nc->tls) {
        /* TLS: enter the handshake state and switch the backend into completion (memory BIO)
         * mode so handshake()/read()/write() operate on fed/drained buffers, not the socket. */
        nc->state = KL_HTTP_CONN_TLS_HANDSHAKE;
        nc->tls->feed_input(nc->tls, NULL, 0);   /* enable memory-BIO mode */
    }

    /* Register the accepted socket with the loop (associate) + post the first read. Event identity
     * is the raw KlStream, matching the READ/WRITE completion target and the readiness
     * path; the owning KlHttpConn is recovered at the HTTP adapter boundary. */
    if (kl_event_add(&s->ev.loop, nc->stream.fd, KL_EVENT_READ, &nc->stream) < 0 ||
        kl_internal_comp_post_recv(nc) < 0) {
        kl_internal_comp_close(s, nc);
    }
}

/* ── Completion accept adapter: drive the shared KlListener over the completion accept
 * ops + the split-credit pool, for POST-DRIVEN backends (io_uring/IOCP/pollcomp). The listener
 * reserves one pool credit per posted accept and PAUSES (stops posting; the kernel TCP backlog
 * queues the rest) instead of accept-and-dropping when the pool is full. Autonomous backends
 * (EFI/lwip, prime_accepts → 0) keep their own capacity gate and never install this. ───────────── */
static int comp_accept_reserve(void *ctx) {
    KlHttpServer *s = ctx;
    return kl_internal_http_conn_pool_reserve(&s->pool);
}
static void comp_accept_release(void *ctx) {
    KlHttpServer *s = ctx;
    kl_internal_http_conn_pool_return_credit(&s->pool);               /* free_credits++ ... */
    if (!kl_atomic_load_int(&s->draining))              /* a drain accepts nothing new */
        kl_listener_notify_slot_free(&s->accept_listener);   /* ...then resume the accept if paused */
}
static int comp_accept_arm(void *ctx) {
    KlHttpServer *s = ctx;
    /* A graceful drain accepts nothing new (readiness leaves new connections in the backlog):
     * pause, and the drain's end closes the listener. */
    if (kl_atomic_load_int(&s->draining)) return KL_LISTENER_ARM_RETRY;
    /* Out of descriptors or memory a moment ago: the connection is still queued, so an accept posted
     * now fails the same way at once (a busy loop). Pause until the back-off has passed; the sweep's
     * per-tick notify posts again then. */
    if (s->accept_backoff_until) {
        if (kl_monotonic_ms() < s->accept_backoff_until) return KL_LISTENER_ARM_RETRY;
        s->accept_backoff_until = 0;
    }
    /* Post ONE accept op. A backend fails a post only for a moment (no memory for the op, a full
     * submission queue, a socket or AcceptEx that failed now): never close the listener over it.
     * It pauses, and the sweep tries again (kl_internal_http_server_sweep_conn_timeouts). */
    return kl_internal_comp_post_accept(s) < 0 ? KL_LISTENER_ARM_RETRY : 0;
}
static void comp_accept_cancel(void *ctx) {
    KlHttpServer *s = ctx;
    /* Batch-cancel every posted accept on the listen fd; each completes as failed
     * (kl_listener_on_accept_failed → returns its credit + decrements inflight), so the
     * listener detaches only once every posted accept has retired (confirmed detachment). */
    kl_internal_comp_cancel(&s->ev, s->listen_fd);
}
static void comp_accept_dispose(void *ctx, KlSocketHandle fd) {
    kl_sock_close(((KlHttpServer *)ctx)->ev.sockets, fd);   /* no local var: read-only, keep ctx void* */
}
static void comp_accept_on_accept(void *ctx, KlSocketHandle fd, KlSlotLease lease) {
    KlHttpServer *s = ctx;
    /* Commit the reserved credit to a KlHttpConn. The peer was stashed on the server just before
     * kl_listener_on_accepted (single-threaded, consumed immediately); mirrors http_server.c. */
    comp_setup_accepted(s, fd, &s->accept_pending_peer, lease);
}

/* Init + start the completion-mode KlListener with the backend's accept window. The reserve/release
 * hooks are the split-credit pool ops (same accounting as readiness); arm posts one accept, cancel
 * batch-cancels the whole window. Returns 0 on success, -1 on a listener setup failure. */
static int comp_accept_listener_start(KlHttpServer *s, int window) {
    s->accept_alive = 1;                                /* liveness token live before any lease issues */
    KlListenerHooks h = {
        .reserve = comp_accept_reserve, .release = comp_accept_release, .credit_ctx = s,
        .liveness = &s->accept_alive,
        .arm_accept = comp_accept_arm, .cancel_accept = comp_accept_cancel,
        .on_accept = comp_accept_on_accept, .dispose_fd = comp_accept_dispose,
    };
    if (kl_listener_init(&s->accept_listener, /*completion_mode=*/1, &h, s) < 0) return -1;
    if (window > 1 && kl_listener_set_accept_window(&s->accept_listener, window) < 0) return -1;
    return kl_listener_start(&s->accept_listener);
}

static void comp_on_accept(struct KlHttpServer *s, const KlCompletionEvent *ev) {
#ifndef KEEL_FREESTANDING
    /* Register the completion-mode ws/h2 drive tables idempotently, and (the reason this is
     * an explicit installer call, not a constructor) pull completion_ws.o /
     * completion_h2.o out of the static archive; the seam's function-pointer
     * dispatch above references no completion-TU symbol, so nothing else would.
     * Guarded because a freestanding HTTP/1.1 archive links neither completion TU
     * (nor their installers); it never upgrades, so the dispatch sees NULL hooks.
     * This is the one irreducible build-axis line the pure seam can't absorb. */
    kl_internal_ws_comp_hooks_install();
    kl_internal_http2_comp_hooks_install();
#endif

    if (s->accept_via_listener) {
        /* Post-driven backend: route the accept through the counted KlListener. A failed/cancelled
         * accept retires one posted accept and returns its reserved credit; a good one commits that
         * credit to a KlHttpConn (comp_accept_on_accept) and the listener tops the window back up, or
         * PAUSEs if the pool is now full (the kernel backlog queues; no accept-and-drop). */
        if (!ev->ok || !kl_handle_valid(ev->accepted_fd)) {
            /* Out of descriptors or kernel memory: the connection is still queued, so the accept the
             * listener posts next would fail again at once, a busy loop. Start the back-off first:
             * the arm hook then pauses the listener until it has passed (comp_accept_arm). */
            if (ev->resource_exhausted)
                s->accept_backoff_until = kl_monotonic_ms() + KL_HTTP_ACCEPT_RETRY_MS;
            kl_listener_on_accept_failed(&s->accept_listener, -1);
            return;
        }
        /* An accept posted before the drain began and completing during it: a drain serves no new
         * connection (readiness never accepts it), so close it and retire the accept. */
        if (kl_atomic_load_int(&s->draining)) {
            kl_sock_close(s->ev.sockets, ev->accepted_fd);
            kl_listener_on_accept_failed(&s->accept_listener, -1);
            return;
        }
        s->accept_pending_peer = ev->peer;   /* stashed for the on_accept hook (single-threaded) */
        kl_listener_on_accepted(&s->accept_listener, ev->accepted_fd);
        return;
    }

    /* Autonomous backend (EFI/lwip): the backend gates capacity itself (it does not accept into a
     * full pool), so commit directly with a zero lease and top the backlog up with one post. */
    if (kl_atomic_load_int(&s->draining)) {   /* a drain serves no new connection, posts no more */
        if (ev->ok && kl_handle_valid(ev->accepted_fd)) kl_sock_close(s->ev.sockets, ev->accepted_fd);
        return;
    }
    if (ev->ok && kl_handle_valid(ev->accepted_fd)) {
        KlSlotLease none = {0};
        comp_setup_accepted(s, ev->accepted_fd, &ev->peer, none);
    }
    (void)kl_internal_comp_post_accept(s);   /* keep the accept backlog topped up */
}

/* PROXY protocol header phase over the completion loop: the plaintext header arrived in
 * read_buf via an overlapped recv. Parse it (kl_internal_http_conn_ingest_proxy), then enter the real
 * initial state: TLS handshake (enable the memory-BIO, feed the buffered ClientHello) or HTTP
 * read, processing any bytes that followed the header this tick. The header recv is plaintext
 * even for a TLS conn (post_recv skips the TLS branch while state == KL_HTTP_CONN_PROXY_HEADER). */
static void comp_drive_proxy(struct KlHttpServer *s, KlHttpConn *c) {
    int consumed = kl_internal_http_conn_ingest_proxy(c, c->stream.read_len);
    if (consumed == -1) { kl_internal_comp_close(s, c); return; }       /* malformed / oversized */
    if (consumed == -2) {                                    /* need more header bytes */
        if (kl_internal_comp_post_recv(c) < 0) kl_internal_comp_close(s, c);
        return;
    }
    if (consumed > 0) {                                      /* drop the header, keep remainder */
        c->stream.read_len -= (size_t)consumed;
        if (c->stream.read_len > 0)
            memmove(c->stream.read_buf, c->stream.read_buf + consumed, c->stream.read_len);
    }

    if (c->tls) {
        c->state = KL_HTTP_CONN_TLS_HANDSHAKE;
        c->tls->feed_input(c->tls, NULL, 0);                /* enable memory-BIO mode */
        if (c->stream.read_len > 0) {                              /* buffered ClientHello ciphertext */
            if (c->tls->feed_input(c->tls, c->stream.read_buf, c->stream.read_len) < 0) {
                kl_internal_comp_close(s, c); return;
            }
            c->stream.read_len = 0;
        }
        comp_tls_drive(s, c);
    } else {
        c->state = KL_HTTP_CONN_READING;
        if (c->stream.read_len > 0)
            comp_drive_reading(s, c);                       /* parse buffered HTTP bytes */
        else if (kl_internal_comp_post_recv(c) < 0)
            kl_internal_comp_close(s, c);
    }
}

/* The drain's receive ended it (kl_internal_http_conn_drain_ingest returned CLOSED). At its deadline the drain
 * is over: the progress was counted first (kl_internal_http_conn_comp_note_progress), so a deadline that still
 * passed means the output did not move for a whole window, and the release (cancelling what is
 * queued) is due now, as the sweep's would be. Any other end (the budget past a rejection) closes once
 * the queued output is out. */
static void comp_drain_ingest_closed(struct KlHttpServer *s, KlHttpConn *c, uint64_t now) {
    if (now >= c->drain_deadline_ms) kl_internal_comp_close(s, c);
    else kl_internal_comp_close_after_output(s, c);
}

static void comp_on_read_data(struct KlHttpServer *s, KlHttpConn *c, const KlCompletionEvent *ev);

static void comp_on_read(struct KlHttpServer *s, const KlCompletionEvent *ev) {
    KlHttpConn *c = conn_of_stream(ev->target);
    c->comp_recv_posted = 0;
    c->comp_ops--;
    if (c->comp_closing) {                     /* being released: the last completion does it */
        if (c->comp_ops == 0) { c->comp_closing = 0; kl_internal_http_server_conn_release(s, c); }
        return;
    }
    /* The client finished sending (its FIN: ok=1 with no bytes, on every backend, completion.h
     * KL_COMP_READ) while the answer to its rejected request is still going out: stop reading,
     * keep sending (the drain after it then has nothing left to read). */
    if (ev->ok && ev->bytes == 0 && c->state == KL_HTTP_CONN_SENDING && c->reject_discard) {
        c->reject_input_done = 1;
        c->reject_input_eof = 1;
        return;
    }
    if (!ev->ok || ev->bytes == 0) {                           /* input ended or failed */
        /* A body cut short by the client's end of input (ok=1, no bytes) or by a failed receive (a
         * reset, an error, a cancel: ok=0): its reader ends with on_error, as on a readiness loop,
         * once the connection is committed to closing (the destroy follows at release). */
        if (c->state == KL_HTTP_CONN_READING_BODY) {
            c->state = KL_HTTP_CONN_CLOSED;
            kl_internal_http_conn_body_cut(c);
        }
        /* An orderly end (the client's FIN, a half-close) while output is still queued (a TLS 408
         * or 413, a streamed answer, a linger's tail and close_notify, a GOAWAY, a Close frame):
         * send it first. A failed receive closes now. */
        if (ev->ok && !comp_tlsq_idle(c)) { kl_internal_comp_close_after_output(s, c); return; }
        kl_internal_comp_close(s, c);
        return;
    }
    /* CLOSED: either closing once its queued output is out (the input is not wanted), or set CLOSED
     * by a path that only cancelled, whose cancel lost the race with this read (IOCP reports such a
     * read as a success): then nothing else will close it. */
    if (c->state == KL_HTTP_CONN_CLOSED) {
        if (!c->comp_tlsq_then_close) kl_internal_comp_close(s, c);
        return;
    }
    /* A terminal WS output fence has the CLOSED-path idle policy: late input
     * may unblock its retained write, but only output progress renews its clock. */
    if (!(c->state == KL_HTTP_CONN_WEBSOCKET && c->comp_tlsq_then_close))
        c->last_active_ms = kl_monotonic_ms();
    kl_internal_http_conn_note_head_bytes(c, c->last_active_ms);   /* a new request's bytes start its deadline */
    c->comp_tls_control_input = ev->bytes;
    /* PROXY input is plaintext until that prelude transitions to TLS. */
    if (c->tls && c->state != KL_HTTP_CONN_PROXY_HEADER) {
        if (c->tls_failed) { kl_internal_comp_close(s, c); return; }
        if (c->tls->feed_input(c->tls, c->comp_cipher, ev->bytes) < 0) {
            if (c->state == KL_HTTP_CONN_READING_BODY) {
                c->state = KL_HTTP_CONN_CLOSED;
                kl_internal_http_conn_body_cut(c);
            }
            kl_internal_comp_close(s, c);
            return;
        }
        if (c->comp_tls_control_pending) return;
    }
    comp_on_read_data(s, c, ev);
}

/* The ciphertext has already been fed by its receive, or this is a provider retry
 * after output progress. Neither case submits or retires a receive here. */
static void comp_on_read_data(struct KlHttpServer *s, KlHttpConn *c, const KlCompletionEvent *ev) {
    /* The rest of a rejected request's body, read while its streamed answer is sent: discard it
     * within the drain's bounds, then read on. TLS: ciphertext in comp_cipher, decrypted to read_buf
     * as the drain below does. */
    if (c->state == KL_HTTP_CONN_SENDING && c->reject_discard) {
        /* A control SEND can resume this drive after the discard reached its
         * cap. Its remaining input belongs to the later linger, not this pass. */
        if (c->reject_input_done) return;
        KlHttpConnState st = KL_HTTP_CONN_SENDING;
        /* No read on a failed session. A defensive second guard: a marked connection is closed
         * before it discards a rejected body on every path a test reaches. */
        if (c->tls && c->tls_failed) { kl_internal_comp_close(s, c); return; }
        if (c->tls) {
            for (;;) {
                kl_ssize_t p = c->tls->read(c->tls, c->stream.fd, c->stream.read_buf, c->stream.read_cap);
                if (p < 0) { kl_internal_comp_close(s, c); return; }
                if (p == 0) {
                    int output = kl_internal_comp_tls_control_flush(c);
                    if (output < 0) { kl_internal_comp_close(s, c); return; }
                    if (output > 0) return;
                    break;
                }                     /* WANT_READ */
                unsigned gen = c->comp_gen;
                int output = kl_internal_comp_tls_control_flush(c);
                if (output < 0) { kl_internal_comp_close(s, c); return; }
                if (c->comp_gen != gen || c->comp_closing) return;
                st = kl_internal_http_conn_discard_ingest(c, (size_t)p, kl_monotonic_ms());
                if (st != KL_HTTP_CONN_SENDING || c->reject_input_done) break;
                if (c->comp_tls_control_pending) return;
            }
        } else {
            st = kl_internal_http_conn_discard_ingest(c, ev->bytes, kl_monotonic_ms());
        }
        c->stream.read_len = 0;
        (void)st;   /* SENDING: a bound reached only stops the reading (reject_input_done) */
        if (c->reject_input_done) return;              /* the answer goes on; no more receives */
        if (!c->comp_recv_posted && kl_internal_comp_post_recv(c) < 0) kl_internal_comp_close(s, c);
        return;
    }
    /* Post-rejection drain (#278): the bytes that just arrived are leftover request body after a
     * final response, so account for them and discard, never parse them as a new request. One
     * bounded recv was posted per completion, so this is the non-blocking drain progression. */
    /* The drain's deadline is checked below as well as by the sweep: count a send that moved since
     * the sweep last looked first, as the sweep would (kl_internal_http_conn_comp_note_progress restarts the
     * deadline while the drain's output is still queued), so a receive that lands between sweeps
     * does not end a drain whose tail is still going out. */
    if (c->state == KL_HTTP_CONN_DRAINING) (void)kl_internal_http_conn_comp_note_progress(c, c->last_active_ms);
    if (c->state == KL_HTTP_CONN_DRAINING && c->tls) {
        /* TLS: the bytes are ciphertext in comp_cipher. Decrypt into read_buf and drain the
         * plaintext, so the framing (a terminal chunk) is seen as on any other transport. */
        for (;;) {
            kl_ssize_t p = c->tls->read(c->tls, c->stream.fd, c->stream.read_buf, c->stream.read_cap);
            if (p < 0) { kl_internal_comp_tls_read_failed(s, c); return; }   /* its close_notify, or a failure */
            if (p == 0) {
                int output = kl_internal_comp_tls_control_flush(c);
                if (output < 0) { kl_internal_comp_close(s, c); return; }
                if (output > 0) return;
                break;
            }
            uint64_t now = kl_monotonic_ms();
            KlHttpConnState st = kl_internal_http_conn_drain_ingest(c, (size_t)p, now);
            c->stream.read_len = 0;
            if (st == KL_HTTP_CONN_CLOSED) { comp_drain_ingest_closed(s, c, now); return; }
            if (c->answer_linger_stopped) break;   /* past the linger's cap */
        }
        if (comp_tlsq_settle(s, c)) return;
        /* Past the linger's cap: no more receives; the idle sweep closes it at the deadline. */
        if (c->answer_linger_stopped) return;
        /* The framing is complete and this receive did not fill its buffer: nothing more was queued,
         * the completion-side "would block". Close (after the queued response) instead of holding the
         * slot to the deadline; a client that over-sends fills the buffer and keeps being drained. */
        if (c->request_body_complete && ev->bytes < c->comp_cipher_cap) {
            kl_internal_comp_close_after_output(s, c);
            return;
        }
        if (!c->comp_recv_posted && kl_internal_comp_post_recv(c) < 0) kl_internal_comp_close(s, c);
        return;
    }
    if (c->state == KL_HTTP_CONN_DRAINING) {
        /* The bytes are in read_buf; hand them to the SAME framing-aware step the readiness path
         * uses, so completion terminates on the terminal chunk exactly as readiness does rather than
         * counting bytes. Never parsed as a new request. */
        uint64_t now = kl_monotonic_ms();
        KlHttpConnState st = kl_internal_http_conn_drain_ingest(c, ev->bytes, now);
        c->stream.read_len = 0;
        if (st == KL_HTTP_CONN_CLOSED) { comp_drain_ingest_closed(s, c, now); return; }
        if (c->answer_linger_stopped) return;   /* past the linger's cap: held to the deadline */
        /* As for TLS above: framing complete and a short receive means nothing more is queued. */
        if (c->request_body_complete && ev->bytes < c->stream.read_cap) {
            kl_internal_comp_close_after_output(s, c);
            return;
        }
        if (!c->comp_recv_posted && kl_internal_comp_post_recv(c) < 0) kl_internal_comp_close(s, c);
        return;
    }

    /* PROXY header phase (plaintext, before TLS/HTTP): must run before the TLS branch since a
     * PROXY+TLS conn has c->tls set but hasn't started the handshake yet. The recv used the
     * plaintext read_buf (kl_internal_comp_post_recv picks it while state == PROXY_HEADER). */
    if (c->state == KL_HTTP_CONN_PROXY_HEADER) {
        c->stream.read_len += ev->bytes;
        comp_drive_proxy(s, c);
        return;
    }
    /* TLS: this recv's ciphertext landed in c->comp_cipher (ev->bytes counts ciphertext). Feed
     * it to the engine HERE (the backend does raw I/O only and no longer knows about TLS) then
     * handshake / decrypt. read_buf holds plaintext and is written by comp_tls_drive, not here. */
    if (c->tls) {
        comp_tls_drive(s, c);
        return;
    }
    c->stream.read_len += ev->bytes;
    /* Body reads use a fresh sliding window (read_len was reset to 0 before the
     * post), so read_len == the bytes just received. Headers accumulate. */
    if (c->state == KL_HTTP_CONN_HTTP2) {
        const KlHttp2CompHooks *h2c = kl_internal_http2_comp_hooks();
        if (h2c && h2c->drive) h2c->drive(s, c);   /* plaintext h2 (h2c) frames */
    }
    else if (c->state == KL_HTTP_CONN_WEBSOCKET) {
        const KlWsCompHooks *wsc = kl_internal_ws_comp_hooks();
        if (wsc && wsc->drive) wsc->drive(s, c);   /* plaintext WebSocket frames */
    }
    else if (c->state == KL_HTTP_CONN_READING_BODY)
        comp_drive_body(s, c);
    else if (c->state == KL_HTTP_CONN_READING)
        comp_drive_reading(s, c);
    else
        kl_internal_http_conn_stray_input(c, ev->bytes);      /* neither a head nor the body is being read */
}

/* A TLS connection's write completion: the output queue's in-flight send is out. Once the queue has
 * sent everything up to the response's end mark, the response continues (the next file chunk, or
 * keep-alive / drain / close); otherwise post what queued up meanwhile and run what waits for an
 * empty queue (a deferred h2 recv, the drain's half-close, a close). */
static void comp_tls_on_write(struct KlHttpServer *s, KlHttpConn *c) {
    c->comp_tlsq_sent += c->comp_tlsq_inflight_len;
    comp_tlsq_retire(c);
    if (c->comp_tls_control_pending) {
        int output = kl_internal_comp_tls_control_flush(c);
        if (output < 0) { kl_internal_comp_close(s, c); return; }
        if (output > 0) return; /* a posted send owns the next bounded drain */
        {
            unsigned gen = c->comp_gen;
            KlCompletionEvent input = { .bytes = c->comp_tls_control_input };
            comp_on_read_data(s, c, &input);
            if (c->comp_gen != gen || c->comp_closing) return;
            if (c->comp_tls_control_pending) return;
        }
    }
    /* A streamed response's backlog (what an async producer wrote while the queue was full, in the
     * response's drain and, with TLS, in the engine's ring): move it onto the queue now there is
     * room, which also tells the producer it may write more. */
    if (c->res.body_mode == KL_HTTP_BODY_STREAM) {
        int fr = 0;
        KlDrainCb drained = NULL;
        void *drained_ctx = NULL;
        if (c->res.drain_enabled && kl_drain_pending(&c->res.drain)) {
            /* comp_stream_flushing lets the DRIVER's own movement of the backlog past the queue
             * bound; it must not extend to the producer. So the producer's on_drain is held back
             * while the flag is set, and fired below, once it is clear: a write from it is then
             * bounded like any other (it used to be accepted without limit on completion loops).
             * fr == 0 means the drain is empty. A low-water on_writable refill that emptied it
             * would also fire on_drain here, unlike inside kl_drain_flush; the response drain
             * never sets on_writable (drain_reserve.h is not used for HTTP output). */
            KlDrainCb cb = c->res.drain.on_drain;
            void *cb_ctx = c->res.drain.drain_ctx;
            c->res.drain.on_drain = NULL;
            c->comp_stream_flushing = 1;
            fr = kl_drain_flush(&c->res.drain);
            c->comp_stream_flushing = 0;
            c->res.drain.on_drain = cb;
            c->res.drain.drain_ctx = cb_ctx;
            if (fr == 0) { drained = cb; drained_ctx = cb_ctx; }
        }
        if (fr < 0 || (c->tls && comp_tlsq_absorb_ring(c) < 0)) { kl_internal_comp_close(s, c); return; }
        if (drained) {
            const unsigned gen = c->comp_gen;
            drained(drained_ctx);          /* may write (bounded), end, complete or cancel */
            /* The callback may release c (comp_gen bumped), which cppcheck cannot see through it. */
            /* cppcheck-suppress knownConditionTrueFalse */
            if (c->comp_gen != gen || c->comp_closing)
                return;                    /* the callback ended the connection: nothing more here */
        }
        /* A send completed: a suspended producer refused with WOULD_BLOCK may write again. Fired
         * here, with the queue's bound in force again (comp_stream_flushing clear). */
        if (c->state == KL_HTTP_CONN_SUSPENDED && c->res.stream_writable_armed) {
            const unsigned gen = c->comp_gen;
            kl_internal_http_response_stream_progress(&c->res);
            /* cppcheck-suppress knownConditionTrueFalse */
            if (c->comp_gen != gen || c->comp_closing)
                return;                    /* the callback ended the connection */
        }
    }
    /* A WebSocket's frames held back while the queue was full: move them on now there is room. */
    if (c->state == KL_HTTP_CONN_WEBSOCKET) {
        const KlWsServerHooks *wsh = kl_internal_ws_server_hooks();
        if (wsh && wsh->drain_pending && wsh->on_writable && wsh->drain_pending(c) &&
            wsh->on_writable(c) != KL_HTTP_CONN_WEBSOCKET) {
            if (c->tls && kl_internal_comp_tls_flush(c) < 0) { kl_internal_comp_close(s, c); return; }
            kl_internal_comp_close_after_output(s, c);
            return;
        }
        if (c->tls && comp_tlsq_absorb_ring(c) < 0) { kl_internal_comp_close(s, c); return; }
    }
    /* HTTP/2 frames the session held back while the queue was at its bound: send them now. */
    if (c->state == KL_HTTP_CONN_HTTP2) {
        const KlHttp2CompHooks *h2 = kl_internal_http2_comp_hooks();
        if (h2 && h2->sent) {
            const unsigned gen = c->comp_gen;
            KlHttpConnState st = h2->sent(c);   /* may fire a producer's writable edge */
            /* cppcheck-suppress knownConditionTrueFalse */
            if (c->comp_gen != gen || c->comp_closing) return;
            if (st != KL_HTTP_CONN_HTTP2) {
                if (c->tls && kl_internal_comp_tls_flush(c) < 0) { kl_internal_comp_close(s, c); return; }
                kl_internal_comp_close_after_output(s, c);
                return;
            }
        }
        if (c->tls && comp_tlsq_absorb_ring(c) < 0) { kl_internal_comp_close(s, c); return; }
    }
    if (comp_tlsq_kick(c) < 0) { kl_internal_comp_close(s, c); return; }   /* anything queued since */
    /* One retry per drained flight. A short backend post leaves the next send in flight.
     * comp_tls_drive can close or dispatch the connection, so do not touch it afterwards. */
    if (c->state == KL_HTTP_CONN_TLS_HANDSHAKE && c->tls_want == KL_EVENT_WRITE &&
        comp_tlsq_idle(c)) {
        comp_tls_drive(s, c);
        return;
    }
    /* A streamed response that is SENDING: what its producer wrote since the end mark was set (from
     * the on_drain above, which may also have ended the stream) is this response's too. Its end is
     * everything appended so far, and while the outbound buffer still holds bytes it is not over:
     * completing it then would reset the response with its tail (the terminating chunk among it)
     * still unsent, and keep the connection alive behind a truncated body. */
    if (c->comp_tlsq_resp_pending && c->res.body_mode == KL_HTTP_BODY_STREAM) {
        if (comp_tlsq_idle(c) && c->res.drain_enabled && kl_drain_pending(&c->res.drain)) {
            /* Nothing in flight to bring a later completion: move the backlog now, as the driver
             * does above (the producer's on_drain held back, the bound lifted for the move). */
            KlDrainCb cb = c->res.drain.on_drain;
            void *cb_ctx = c->res.drain.drain_ctx;
            c->res.drain.on_drain = NULL;
            c->comp_stream_flushing = 1;
            int fr = kl_drain_flush(&c->res.drain);
            c->comp_stream_flushing = 0;
            c->res.drain.on_drain = cb;
            c->res.drain.drain_ctx = cb_ctx;
            if (fr < 0 || kl_internal_comp_tls_flush(c) < 0) { kl_internal_comp_close(s, c); return; }
        }
        c->comp_tlsq_resp_mark = c->comp_tlsq_appended;
    }
    if (!c->comp_tls_control_pending && c->comp_tlsq_resp_pending &&
        c->comp_tlsq_sent >= c->comp_tlsq_resp_mark &&
        !(c->res.body_mode == KL_HTTP_BODY_STREAM && c->res.drain_enabled &&
          kl_drain_pending(&c->res.drain))) {
        c->comp_tlsq_resp_pending = 0;
        /* A file body: the head (or the previous chunk) is out; queue the next encrypted chunk.
         * HEAD requests carry no body. */
        if (c->tls && c->res.body_mode == KL_HTTP_BODY_FILE && !c->res.head_request) {
            int r = comp_tls_send_file_chunk(c);
            if (r < 0) { kl_internal_comp_close(s, c); return; }
            if (r == 1) return;                /* another chunk queued, with its own mark */
        }
        comp_tlsq_shrink_idle(c);
        comp_after_send_complete(s, c, kl_internal_http_conn_send_complete(c));
        return;
    }
    (void)comp_tlsq_settle(s, c);
}

static void comp_on_write(struct KlHttpServer *s, const KlCompletionEvent *ev) {
    KlHttpConn *c = conn_of_stream(ev->target);
    c->comp_ops--;
    if (c->comp_closing) {                     /* being released: the last completion does it */
        if (c->comp_ops == 0) { c->comp_closing = 0; kl_internal_http_server_conn_release(s, c); }
        return;
    }
    if (!ev->ok || ev->bytes == 0) { kl_internal_comp_close(s, c); return; }
    c->last_active_ms = kl_monotonic_ms();      /* progress: an active transfer is not idle */
    /* Every send on a TLS connection is the output queue's; in plaintext, the queue's send is the only
     * one in flight while it is (a direct response waits for the queue to be idle). */
    if (c->tls || c->comp_tlsq_inflight) { comp_tls_on_write(s, c); return; }
    /* A directly-posted plaintext response (buffered, or a file zero-copy). The backend only reports a
     * WRITE once the whole response is out (it handles partial sends internally). Response fully
     * sent: keep-alive reset, bounded drain, or close. */
    comp_after_send_complete(s, c, kl_internal_http_conn_send_complete(c));
}

/* Recover the server from its embedded event ctx. Every pooled connection's ctx is
 * &server->ev, and conn/accept completions only occur on a server's loop, so this
 * containerof is valid wherever it is used, without a public KlHttpConn/KlHttpServer field. */
static inline struct KlHttpServer *server_of_ctx(struct KlEventCtx *ctx) {
    return (struct KlHttpServer *)((char *)ctx - offsetof(struct KlHttpServer, ev));
}

/* The comp_conn_dispatch hook (completion_core.c → here): route a TCP conn completion
 * (ACCEPT/READ/WRITE) to its server handler. Registered on the ctx in
 * kl_internal_http_comp_run, so completion_core.c's kl_internal_comp_run reaches the server
 * without a static reference; a client-only build links neither this TU nor these
 * handlers. The event is a const KlCompletionEvent* (opaque const void* at the hook seam,
 * exactly as KlEventOps.completion). */
static void comp_server_conn_dispatch(struct KlEventCtx *ctx, const void *evp) {
    const KlCompletionEvent *ev = evp;
    switch (ev->kind) {
    case KL_COMP_ACCEPT:
        /* ACCEPT recovers the server from the event ctx, exactly
         * like READ/WRITE below: server_of_ctx is a containerof over &server->ev and is always
         * valid on a server loop (see its contract), so it needs no NULL guard. */
        comp_on_accept(server_of_ctx(ctx), ev);
        break;
    /* READ/WRITE recover the server from the ctx (their target is the KlStream, which
     * comp_on_read/write resolve to a conn). */
    case KL_COMP_READ:   comp_on_read(server_of_ctx(ctx), ev);   break;
    case KL_COMP_WRITE:  comp_on_write(server_of_ctx(ctx), ev);  break;
    default: break;   /* core routes only ACCEPT/READ/WRITE here */
    }
}

/* Resume a suspended connection on a completion loop after an async op completed:
 * drive the completion send path for the state on_resume produced: the same path a
 * normal request's dispatch takes. The completion seam kl_async_complete calls (only on a
 * completion loop). Keeps the async runtime free of completion knowledge. */
void kl_internal_http_comp_resume(struct KlHttpServer *s, struct KlHttpConn *conn) {
    /* A suspension is exempt from the idle timeout; the response it produces starts a fresh one. */
    conn->last_active_ms = kl_monotonic_ms();
    /* The answer the resume selected is sent from here; nothing else of the connection
     * runs inside the resume. Input it may hold (a next request in the TLS engine, the body bytes
     * kept across the suspend, engine-held body records) is marked, and the carry pass drives it in
     * a subsequent iteration (kl_internal_http_comp_carry_drive feeds the kept bytes first). */
    if (conn->state == KL_HTTP_CONN_READING) {   /* handler yielded without a response: read on */
        conn->stream.read_len = 0;
        if (conn->tls) { kl_internal_http_conn_carry_mark(conn); return; }   /* input may be held in the engine */
        if (!conn->comp_recv_posted && kl_internal_comp_post_recv(conn) < 0) kl_internal_comp_close(s, conn);
        return;
    }
    if (conn->state == KL_HTTP_CONN_READING_BODY) {
        /* Resumed into the body phase. Held body input (kept bytes, an owed on_complete, a TLS
         * engine) is the carry pass's; with none, the next receive is posted now, which runs no
         * callback (a paused body posts nothing: kl_http_request_resume_body posts it). */
        if (conn->tls || conn->body_kept > 0 || conn->body_complete_owed) { kl_internal_http_conn_carry_mark(conn); return; }
        comp_after_state(s, conn, conn->state);
        return;
    }
    comp_after_state(s, conn, conn->state);
}

/* A suspended streamed response whose writable edge is armed, has a callback, and has no send in flight
 * to fire it: the edge was refused (WOULD_BLOCK) while no callback was installed, every completion since
 * found nobody to call, and the queue went idle. Only this tick pass can fire it now. */
static int comp_stream_edge_idle(const KlAsyncOp *op) {
    const KlHttpConn *c = op->conn;
    return c && c->async_op == op && c->comp_driven && !c->comp_closing &&
           c->state == KL_HTTP_CONN_SUSPENDED && c->res.body_mode == KL_HTTP_BODY_STREAM &&
           c->res.stream_writable_armed && c->res.stream_writable_fn && !c->comp_tlsq_inflight &&
           kl_http_response_stream_pending(&c->res) < kl_http_response_stream_capacity(&c->res);
}

/* completion_http.h: the completion loop's counterpart of kl_internal_async_sync_stream_interest, run by the
 * server's tick just before it waits. A send completion is the usual progress point (comp_tls_on_write);
 * this one covers an edge whose callback was installed after the last completion. Everything that can
 * install a callback ran in the previous tick (dispatch, sweeps, deadlines, timers), so the edge fires
 * before the loop waits: no completion is needed and nothing polls. Callbacks are user code and may
 * complete or cancel ops (changing the list), so restart from the head after each.
 *
 * Each connection fires at most once per pass (comp_edge_fired, cleared only here, at the pass's
 * start, so an op re-suspended from its own callback cannot fire again in the same pass), and one that
 * fired never by itself makes the pass ask for a zero wait. A callback refused again normally has a send in flight: a refusal
 * means bytes are pending, and pending output on a completion connection is always posted (the queue
 * kicks a send whenever it holds unposted bytes and none is in flight), so the connection is no longer
 * eligible here and its completion fires the next edge. Were that invariant ever broken, the re-armed
 * edge would still be eligible: firing it again in this pass, or forcing a zero wait for it, would spin
 * the loop. Instead it waits for the next tick's pass. Only an edge that became due during the pass
 * without having fired in it (a callback that installed another connection's) forces a zero wait. */
int kl_internal_http_comp_stream_edges(struct KlHttpServer *s) {
    unsigned budget = 0;
    for (KlAsyncOp *op = s->async_ops; op; op = op->next) {
        budget++;
        if (op->conn) op->conn->comp_edge_fired = 0;
    }
    while (budget-- > 0) {
        KlAsyncOp *hit = NULL;
        for (KlAsyncOp *op = s->async_ops; op; op = op->next)
            if (comp_stream_edge_idle(op) && !op->conn->comp_edge_fired) { hit = op; break; }
        if (!hit) return 0;
        hit->conn->comp_edge_fired = 1;
        kl_internal_http_response_stream_progress(&hit->conn->res);   /* disarms, then calls */
    }
    for (const KlAsyncOp *op = s->async_ops; op; op = op->next)
        if (comp_stream_edge_idle(op) && !op->conn->comp_edge_fired)
            return 1;                                 /* due meanwhile: the wait must not block */
    return 0;
}

/* Re-arm a body read after read-side flow control resumes (kl_http_request_resume_body → the
 * completion seam on a completion loop): feed the body bytes kept while it was paused, else post a
 * fresh recv; on failure release via the normal completion path. Mirrors comp_start_body_read's
 * post, window reset included. */
void kl_internal_http_comp_post_read(struct KlHttpConn *c) {
    /* Only a body read that is waiting for its next receive takes one. Not while the body core is
     * consuming read_buf (a resume from on_data: the drive posts once it is done), not when a
     * receive is already posted, and not in any other state (a resume after the body completed). */
    if (c->state != KL_HTTP_CONN_READING_BODY || c->comp_recv_posted || c->comp_in_body_drive)
        return;
    /* Not inside a frame that drives the connection (its handler, a body callback, an op's
     * on_resume): that frame posts the receive, or drives TLS, once it returns. A drive from here
     * would run nested inside it, and a receive posted from it would land in read_buf while the
     * frame may still be consuming or keeping bytes there. */
    if (c->dispatch_depth > 0)
        return;
    /* Body input the connection holds (bytes kept at read_buf[0], an owed on_complete, records that
     * arrived in the TLS engine while paused) is driven by the carry pass, never inside this call
     * (its caller is a timer, a done_fn or another connection's callback). A receive posted now would
     * land behind kept bytes, and a TLS drive here would run the body's callbacks nested. */
    if (c->tls || c->body_kept > 0 || c->body_complete_owed) {
        kl_internal_http_conn_carry_mark(c);
        return;
    }
    /* Nothing in read_buf is waiting for the body core (kept bytes are marked above, everything else
     * was fed when it arrived), so the body window starts empty: the receive lands at read_buf[0],
     * not behind whatever the buffer last held (the request head of a handler that suspended before
     * the body). */
    c->stream.read_len = 0;
    struct KlHttpServer *s = server_of_ctx(c->stream.ctx);
    if (kl_internal_comp_post_recv(c) < 0)
        kl_internal_comp_close(s, c);
}

/* The completion family's carry drive (kl_internal_http_server_carry): drive a marked connection as a READ
 * completion in its state would, from no frame of its own. A request head is read on through
 * comp_tls_drive (one head per drive; it posts the receive once the engine wants the network). A
 * body resumed or holding input feeds the bytes kept across its suspension first (as the resume used
 * to, before anything is posted or read), then the engine or the next receive (comp_after_state).
 * WebSocket and HTTP/2 connections read their engine through the same drive. */
void kl_internal_http_comp_carry_drive(struct KlHttpServer *s, struct KlHttpConn *c) {
    if (!c->comp_driven || c->comp_closing) return;
    switch (c->state) {
    case KL_HTTP_CONN_READING:
        if (c->tls) { comp_tls_drive(s, c); return; }
        if (!c->comp_recv_posted && kl_internal_comp_post_recv(c) < 0) kl_internal_comp_close(s, c);
        return;
    case KL_HTTP_CONN_READING_BODY: {
        /* As in comp_drive_body, a resume from on_data must not post a receive into read_buf while
         * the body core consumes it. */
        c->comp_in_body_drive = 1;
        KlHttpConnState st = kl_internal_http_conn_resume_body(c);
        c->comp_in_body_drive = 0;
        comp_after_state(s, c, st);
        return;
    }
    case KL_HTTP_CONN_WEBSOCKET:
    case KL_HTTP_CONN_HTTP2:
        if (c->tls) comp_tls_drive(s, c);
        return;
    case KL_HTTP_CONN_PROXY_HEADER:
    case KL_HTTP_CONN_TLS_HANDSHAKE:
    case KL_HTTP_CONN_PROCESSING:
    case KL_HTTP_CONN_SENDING:
    case KL_HTTP_CONN_DRAINING:
    case KL_HTTP_CONN_SUSPENDED:
    case KL_HTTP_CONN_CLOSED:
        return;   /* not drivable: the pass never calls this for these */
    }
}

/* The server's completion seam entry: install the conn-dispatch hook (idempotent, the single
 * always-hit server-completion-init point), set up the accept path once from the backend's window,
 * then run one generic tick over its shared event ctx.
 *
 * One-time accept setup: prime_accepts returns the backend's accept window. window>=1
 * is a POST-DRIVEN backend: start the completion KlListener, which reserves one pool credit per
 * posted accept and PAUSEs (kernel backlog queues) when the pool is full instead of accept-and-
 * dropping. window==0 is an AUTONOMOUS backend (EFI/lwip) that gates capacity in its own drain; it
 * gets no listener and is re-primed each tick so a freed slot re-opens its gate (EFI top-up). */
int kl_internal_http_comp_accept_setup(struct KlHttpServer *s) {
    s->ev.comp_conn_dispatch = comp_server_conn_dispatch;
    if (s->accept_setup_done) return 0;
    int window = kl_internal_comp_prime_accepts(s);       /* one-time setup; returns the accept window */
    if (window < 0) return -1;                   /* setup NOT latched; a retry re-attempts */
    if (window >= 1) {
        /* Post-driven: start the listener BEFORE latching setup_done, so a start failure
         * leaves setup unlatched (honest retry / error cleanup). prime_accepts is idempotent
         * (returns the same window), so the retry re-primes cheaply then re-starts. */
        if (comp_accept_listener_start(s, window) < 0) return -1;
        s->accept_via_listener = 1;
    }
    /* window == 0: autonomous backend; prime already armed its own gate. */
    s->accept_setup_done = 1;                    /* latch only after setup fully succeeded */
    return 0;
}

int kl_internal_http_comp_run(struct KlHttpServer *s, int timeout_ms) {
    if (!s->accept_setup_done) {
        if (kl_internal_http_comp_accept_setup(s) < 0) return -1;
    } else {
        s->ev.comp_conn_dispatch = comp_server_conn_dispatch;
        if (!s->accept_via_listener && kl_internal_comp_prime_accepts(s) < 0)
            return -1;                           /* autonomous: re-arm the gate each tick */
    }
    return kl_internal_comp_run(&s->ev, KL_COMP_MAX_EVENTS, timeout_ms) < 0 ? -1 : 0;
}

/* Teardown accept quiescence: force every posted accept to completion, then reap
 * to CONFIRMED DETACHMENT with a TEARDOWN-SPECIFIC dispatcher: NOT the live kl_internal_comp_run tick.
 *
 * Called from kl_http_server_free() AFTER higher-level consumers (async ops, file_io) are torn down, so
 * the live tick is unsafe here: kl_internal_comp_run would advance the HTTP state machine on READ/WRITE, run
 * watcher/connect/UDP callbacks, and fire timers, invoking application/consumer code against
 * logically destroyed state. Instead this drains raw completions (kl_internal_comp_drain, no dispatch) and:
 *   - routes ONLY KL_COMP_ACCEPT to the server dispatcher, so the KlListener retires each posted
 *     accept (a shutdown-race ok=1 fd is disposed by the CLOSING listener) and reaches detachment;
 *   - DROPS every other completion (READ/WRITE/UDP/WATCHER/CONNECT) without dispatch: the backend
 *     drain already freed each op record, and the owning conn/udp/watcher is freed by its own
 *     teardown, so no callback, HTTP step, or timer runs;
 *   - but still releases a dropped completion's transferred life reference, as kl_internal_comp_run does
 *     for one with no handler. A datagram abandoned during teardown (the DNS resolver of an HTTP
 *     client freed from an async op's on_cancel) leaves its posted recv owning the inbound buffer
 *     through that reference; dropping it without the release leaked the buffer and the token;
 *   - never calls kl_timer_fire.
 * Terminating: kl_internal_comp_shutdown_accepts guaranteed every posted accept will complete, and each
 * blocking kl_internal_comp_drain reaps the pending completions. Returns 0, or -1 if the force could not be
 * guaranteed (caller leaves the backend close as the physical backstop). The listen socket must be
 * closed by the caller first (forces IOCP AcceptEx completion). */
int kl_internal_http_comp_quiesce_accepts(struct KlHttpServer *s) {
    if (kl_internal_comp_shutdown_accepts(s) < 0) return -1;
    while (!kl_listener_is_detached(&s->accept_listener)) {
        KlCompletionEvent evs[KL_COMP_MAX_EVENTS];
        int n = kl_internal_comp_drain(&s->ev, evs, KL_COMP_MAX_EVENTS, KL_ACCEPT_QUIESCE_TIMEOUT_MS);
        if (n < 0) return -1;
        for (int i = 0; i < n; i++) {
            if (evs[i].kind == KL_COMP_ACCEPT)
                comp_server_conn_dispatch(&s->ev, &evs[i]);   /* accept → listener retire only */
            else if (evs[i].life && !evs[i].retain_life)
                kl_internal_comp_life_release(evs[i].life);           /* dropped, but its reference is not */
        }
    }
    return 0;
}
