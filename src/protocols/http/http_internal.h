#ifndef KEEL_PROTOCOLS_HTTP_INTERNAL_H
#define KEEL_PROTOCOLS_HTTP_INTERNAL_H

/*
 * http_internal.h - HTTP-family internal seam: TLS-aware connection I/O over the
 * embedded KlStream + HTTP-server cross-TU forward decls. Owned by src/protocols/http/;
 * the http2/websocket completion adapters include it for conn_read/conn_write
 * (permitted HTTP-family coordination seam). Substrate stream I/O lives in
 * src/stream_io.h (reached via -Isrc).
 */

#include <keel/http_connection.h>
#include "http_conn_internal.h"
#include <keel/http_server.h>
#include <keel/tls.h>
#include <errno.h>            /* freestanding: supplied by the UEFI/cross shim */
#include <assert.h>
/* No <unistd.h> or <sys/types.h>: this header reached for them only to obtain ssize_t, and the I/O
 * helpers below now use kl_ssize_t from <keel/handle.h>, which every build already has. Dropping it
 * also stops a POSIX-only header leaking into every protocol TU that includes this one, which is what
 * blocked ten of them under MSVC. */

#include "stream_io.h"        /* kl_stream_* raw I/O (substrate, -Isrc) */

/* Max retries on zero-byte write before giving up (conn_write_all, writev_all) */
#define KL_HTTP_CONN_WRITE_SPIN_MAX 256

/* Completion-mode TLS ciphertext scratch size (one TLS record + slack). The HTTP completion
 * adapter hands a per-connection buffer of this size (KlHttpConn.comp_cipher, preallocated at
 * server init for TLS+completion slots) to the raw receive; the backend does raw I/O into it
 * with no TLS knowledge. Internal, not a public API (was briefly in http_connection.h). */
#define KL_COMP_CIPHER_SIZE (17u * 1024u)

/* ── Transport helpers: TLS-aware read/write over the embedded KlStream ──────── */

/* Recover the owning KlHttpConn from its embedded stream at the HTTP adapter boundary. The stream is
 * the leading member (offset 0), but containerof keeps that an implementation detail. */
static inline KlHttpConn *kl_http_conn_from_stream(KlStream *s) {
    return (KlHttpConn *)((char *)s - offsetof(KlHttpConn, stream));
}

static inline const KlSocketProvider *conn_provider(const KlHttpConn *c) {
    return kl_stream_provider(&c->stream);
}

static inline kl_ssize_t conn_read(KlHttpConn *c, void *buf, size_t len) {
    if (c->tls) return c->tls->read(c->tls, c->stream.fd, buf, len);
    return kl_stream_recv(&c->stream, buf, len);
}

/* Append plaintext to a completion-driven connection's output queue and start sending it (one
 * overlapped send at a time, in order; completion_http_server.c). Never blocks. len, or -1. */
kl_ssize_t kl_internal_comp_queue_write(KlHttpConn *c, const void *buf, size_t len);

/* Move the TLS engine's output onto a completion-driven connection's output queue and start sending
 * it (completion_http_server.c). 0, or -1 on error. */
int kl_internal_comp_tls_flush(KlHttpConn *c);

/* A completion-driven TLS WebSocket whose output queue cannot take `add` more bytes: the write must
 * wait, as a full socket makes it wait on readiness (completion_http_server.c). */
int kl_internal_comp_ws_queue_full(const KlHttpConn *c, size_t add);

/* The same producer bound for an HTTP/2 connection's frames: streamed bodies, refilled by their
 * producers, would otherwise pile up on the queue for a client that does not read. The session
 * holds them instead and a send completion flushes again (completion_http_server.c). */
int kl_internal_comp_http2_queue_full(const KlHttpConn *c, size_t add);

static inline kl_ssize_t conn_write(KlHttpConn *c, const void *buf, size_t len) {
    if (c->tls) {
        /* A session that failed a write takes nothing more (a WebSocket close frame, an HTTP/2
         * GOAWAY, a rejection answer): the core does not rely on the adapter's own latch. */
        if (c->tls_failed) return -1;
        if (c->comp_driven && c->comp_tls_control_pending) return 0;
        /* A completion loop: the engine's output goes onto the queue at once (below), so it never
         * fills; a WebSocket is held to the queue's producer bound here instead. */
        if (c->comp_driven && kl_internal_comp_ws_queue_full(c, len)) {
            c->comp_ws_refused++;
            return 0;
        }
        kl_ssize_t n = c->tls->write(c->tls, c->stream.fd, buf, len);
        /* A failed session (terminal by the KlTls contract) gets no further output, close_notify
         * included. */
        if (n < 0) {
            kl_internal_http_conn_tls_failed(c);
            return n;
        }
        /* A completion loop: the record is only in the engine's ring. Queue it now, as nothing else
         * may do it soon (a frame or ping written outside a drive waited for the client to speak),
         * which also makes room in the ring for a write that was refused for lack of it. */
        if (c->comp_driven && kl_internal_comp_tls_flush(c) < 0) return -1;
        return n;
    }
    /* A completion loop: never a synchronous send on the loop thread (accepted sockets are blocking
     * on io_uring), and never one that could overtake a posted send. */
    if (c->comp_driven) return kl_internal_comp_queue_write(c, buf, len);
    return kl_stream_send(&c->stream, buf, len);
}

/* ── Connection output seam for protocol code above a KlHttpConn ─────────────────────────────────
 * Defined by the core (http_server_core.c), which knows how the connection is driven, so a protocol
 * TU (the WebSocket server) neither reads the completion adapter's output-queue fields nor arms
 * readiness interest itself. Loop thread only. */

/* 1 while output is still on the connection's completion output queue (posted, or not yet). A
 * readiness connection has no such queue: its unsent output stays with its producer. */
int kl_internal_http_conn_out_pending(const KlHttpConn *c);

/* The most of `len` a producer's flush should hand conn_write in one call. A completion output queue
 * has a bounded admission allowance, so a large buffered backlog goes in pieces that each fit it;
 * readiness takes it whole. */
size_t kl_internal_http_conn_write_window(const KlHttpConn *c, size_t len);

/* 1 when a write of `add` bytes would be refused now and nothing on the loop thread can make room
 * before the write returns: a completion-driven WebSocket whose output queue is at its producer
 * bound (room comes only from a send completion). Always 0 on readiness, where the socket decides. */
int kl_internal_http_conn_out_would_block(const KlHttpConn *c, size_t add);

/* Output a WebSocket or HTTP/2 connection holds was added outside the connection's own events (a
 * WebSocket drain that went from empty to holding bytes; HTTP/2 output the session keeps for a full
 * socket): make sure it is flushed. Readiness arms READ|WRITE, the mask of both states (the
 * connection keeps reading); any other state is refused, its mask being different.
 * A completion loop sends from its queue, so there is nothing to do. */
void kl_internal_http_conn_request_write(KlHttpConn *c);

/* Readiness: the interest of a connection in DRAINING (kl_internal_http_conn_drain_interest on this loop's
 * capabilities). Every readiness path that leaves a connection DRAINING registers it with this
 * mask (the dispatch's transition, the sweep, an async resume, a file-I/O completion): a
 * close_notify a full socket refused needs WRITE, or it waits for the deadline. */
KlEventMask kl_internal_http_server_drain_mask(const KlHttpServer *s, const KlHttpConn *c);

/* The HTTP/2 settle pass, once per loop iteration before the wait (both event models): flush
 * HTTP/2 output written outside its connection's events. The check, run after everything else
 * that precedes the wait: 1 = output became due since, and the wait must not block. */
void kl_internal_http_server_settle_h2(KlHttpServer *s);
int  kl_internal_http_server_settle_h2_due(const KlHttpServer *s);

/* ── Dispatch carry (http_server_core.c; docs/architecture/dispatch_carry.md) ──────────────────
 * A drive of a connection dispatches at most one request head. Input it leaves held where no socket
 * readiness and no posted receive will report it (the TLS engine; body bytes kept across a
 * suspension) marks the connection carry due, and so does a resume or a body resume, which never
 * dispatches or feeds the body inside its caller. Once per loop iteration, before the wait, the carry
 * pass drives each marked connection that is drivable once, in pool order; a connection marked
 * during the pass (or resumed during it) waits for the next pass. The due check, computed last before
 * the wait, keeps the wait from blocking while a drivable connection is marked. */

/* The server whose pool a connection belongs to: every pooled connection's event context is the
 * server's embedded one (kl_http_server_init). NULL for a connection with no event context (a bare
 * pool built by a unit test). */
static inline KlHttpServer *kl_http_server_of_conn(const KlHttpConn *c) {
    if (!c->stream.ctx) return NULL;
    KlHttpServer *s = (KlHttpServer *)((char *)c->stream.ctx - offsetof(KlHttpServer, ev));
#ifdef KEEL_DEBUG
    /* The context is the server's own only if the connection is one of its pool's slots. */
    assert(c >= s->pool.conns && c < s->pool.conns + s->pool.capacity &&
           "a connection's event context is not its server's");
#endif
    return s;
}

/* Mark / clear carry due. The only writers of carry_due and of the server's carry_due_count. The
 * mark does nothing for a connection with no server. */
void kl_internal_http_conn_carry_mark(KlHttpConn *c);
void kl_internal_http_conn_carry_clear(KlHttpServer *s, KlHttpConn *c);

/* Readiness: mark `c` if, left in `st`, it holds input the socket will not report: body bytes kept
 * across a suspension (READING_BODY), or plaintext the TLS engine holds (KlTls.pending() > 0) in a
 * state a read drives (READING, READING_BODY, WEBSOCKET, HTTP2). Nothing on a completion-driven
 * connection (that family marks at its own sites). */
void kl_internal_http_conn_carry_mark_held(KlHttpConn *c, KlHttpConnState st);

/* A resume entry point (kl_async_complete, kl_http_request_resume_body) reached `c`: it records the
 * iteration, so the input `c` receives in the rest of it is left to the next iteration; while the
 * carry pass runs, `c` is also not eligible again in it, marked or not. */
void kl_internal_http_conn_carry_resumed(KlHttpConn *c);

/* 1 if a resume entry point reached `c` in the current loop iteration: what `c` receives now is the
 * next iteration's carry pass's to process (a readiness read event becomes a mark; a completion loop
 * posts no receive and marks instead). */
int kl_internal_http_conn_resumed_this_iteration(const KlHttpConn *c);

/* 1 if a marked connection in this state can be driven now: READING, a body being read (not paused,
 * not complete), WEBSOCKET, HTTP2; and not a completion connection being released. */
int kl_internal_http_conn_carry_drivable(const KlHttpConn *c);

/* One carry drive of a marked connection, as its family drives a read event in that state. */
typedef void (*KlHttpCarryDriveFn)(KlHttpServer *s, KlHttpConn *c);

/* The carry pass (skipped when no connection is marked) and the due check (1 = a drivable
 * connection is marked: the wait must not block). The check runs last before the wait. */
void kl_internal_http_server_carry(KlHttpServer *s, KlHttpCarryDriveFn drive);
int  kl_internal_http_server_carry_due(const KlHttpServer *s);

/* KEEL_DEBUG: carry_due_count equals the number of marked connections (a no-op otherwise). */
void kl_internal_http_server_carry_check(const KlHttpServer *s);

/* Write all bytes, retrying on short writes (TLS WANT_WRITE, etc.). A refusal nothing can clear
 * while this runs (a completion output queue at its producer bound) fails at once: retrying it
 * would only spin to the same failure. */
static inline int conn_write_all(KlHttpConn *c, const void *buf, size_t len) {
    const char *p = (const char *)buf;
    size_t remaining = len;
    int spins = 0;
    while (remaining > 0) {
        kl_ssize_t nw = conn_write(c, p, remaining);
        if (nw < 0) return -1;
        if (nw == 0) {
            if (kl_internal_http_conn_out_would_block(c, remaining)) return -1;
            if (++spins > KL_HTTP_CONN_WRITE_SPIN_MAX) {
                /* Given up on a refused TLS write: the engine may hold a record of these bytes
                 * partly out, so the session is failed as for an error. */
                if (c->tls && !c->comp_driven) kl_internal_http_conn_tls_failed(c);
                return -1;
            }
            continue;
        }
        spins = 0;
        p += nw;
        remaining -= (size_t)nw;
    }
    return 0;
}

/* Suppress warn_unused_result on best-effort error writes */
static inline void best_effort_conn_write(KlHttpConn *c, const void *buf, size_t len) {
    kl_ssize_t r = conn_write(c, buf, len);
    (void)r;
}

/* 431 Request Header Fields Too Large: sent best-effort before closing a header read that
 * grew to max_header_size, on both the readiness path (kl_internal_http_conn_on_readable) and the
 * completion path (completion_http_server.c). A macro, not a header static const, so each
 * use site can sizeof() it without a per-TU unused-const-variable warning under -Werror. */
#define KL_HTTP_431_RESPONSE \
    "HTTP/1.1 431 Request Header Fields Too Large\r\n" \
    "Content-Length: 0\r\n" \
    "Connection: close\r\n" \
    "\r\n"

/* 400 Bad Request: sent best-effort before closing a connection whose request head the parser
 * refused (malformed, or framing it cannot determine: RFC 9112 6.3 requires the 400 and the
 * close), on both the readiness and the completion path. */
#define KL_HTTP_400_RESPONSE \
    "HTTP/1.1 400 Bad Request\r\n" \
    "Content-Length: 0\r\n" \
    "Connection: close\r\n" \
    "\r\n"

/* Release a connection and resume listening if paused (defined in http_server.c) */
void kl_internal_http_server_conn_release(KlHttpServer *s, KlHttpConn *c);

/* Peer credentials of a server connection (kl_http_request_peer_cred / kl_ws_server_peer_cred):
 * -1, `out` untouched, unless the connection's socket provider hands out host OS descriptors
 * (kl_internal_http_server_plat_peer_cred_readable); otherwise kl_peer_cred_fd on its handle. */
int  kl_internal_http_conn_peer_cred(const KlHttpConn *c, KlPeerCred *out);

/* Cancel the suspension pending on `conn`, if any (on_cancel, the op leaves the list), without
 * releasing the connection: for the server's own teardown paths, which release it themselves
 * (async.c). */
void kl_internal_async_cancel_detached(KlHttpServer *s, KlHttpConn *conn);
/* kl_http_server_free: cancel every pending suspension that way, until the list is empty. */
void kl_internal_async_cancel_all(KlHttpServer *s);

/* The suspended-connection hang-up rule (async.c), as pure functions so the whole table is testable.
 * Observation: how a suspension is watched. Action: what one report or probe does. */
typedef enum { KL_HUP_OBS_NONE, KL_HUP_OBS_WATCH, KL_HUP_OBS_SWEEP } KlHupObservation;
typedef enum { KL_HUP_ACT_NONE, KL_HUP_ACT_STREAM, KL_HUP_ACT_KEEP, KL_HUP_ACT_CANCEL } KlHupAction;
KlHupObservation kl_internal_async_hup_observation(int mode, int cap_hangup, int can_peek);
/* A report on the suspended connection's watcher (`write_watched`: its stream write watch is armed). */
KlHupAction kl_internal_async_hup_on_report(int mode, int write_watched, KlEventMask ready);
/* One sweep probe: 0 = indeterminate, 1 = FIN with nothing queued ahead, 2 = reset. */
KlHupAction kl_internal_async_hup_on_probe(int mode, int probe);
/* The hang-up sweep's timer body: probe every swept connection once, cancel the hits, re-arm. */
void kl_internal_async_hup_sweep_run(KlHttpServer *s);
/* Readiness: the drive of kl_async_complete (its only caller) for a resumed connection that no frame
 * drives: the answer the resume selected is sent, what the connection holds (kept body bytes, an
 * owed on_complete, engine-held records) is marked for the carry pass, and the fd is registered for
 * what the resulting state needs (async_rearm: an add, then a modify), or the connection is
 * released. */
void kl_internal_async_drive_readiness(KlHttpServer *s, KlHttpConn *conn);

/* The completion run-loop tick lives in the freestanding-safe
 * server core (http_server_core.c); the idle/drain sweeps stay in http_server.c (they own
 * kl_408_response). One completion iteration; returns 0 to continue, -1 to break. */
int  kl_internal_http_server_run_completion_loop(KlHttpServer *s);
/* The same tick without the registration check (http_server_core.c): kl_http_server_run's, which
 * closed registration before its loop. */
int  kl_internal_http_server_completion_tick(KlHttpServer *s);
/* Registration closes when the server's run starts (http_server.h, kl_http_server_route); both in
 * http_server_core.c. kl_internal_http_server_open_run claims the run (run_started 0 -> 1, an atomic
 * compare-and-swap) and seals the router; it returns 0 if this call claimed it, -1 if a run had
 * already started (kl_http_server_run's repeated-run refusal). Every run entry calls it before the
 * server is observable from another thread: kl_http_server_run, and
 * kl_internal_http_server_run_completion_loop on a tick that finds run_started still 0 (the whole loop of a
 * freestanding server; kl_http_server_run's own loop calls kl_internal_http_server_completion_tick). kl_internal_http_server_registration_closed is each
 * registration's check: 0 while registration is open, else it sets last_error KL_ERR_INVALID_ARG,
 * logs `fn` at ERROR (hosted builds), asserts in a KEEL_DEBUG build, and returns 1. */
int  kl_internal_http_server_open_run(KlHttpServer *s);
int  kl_internal_http_server_registration_closed(KlHttpServer *s, const char *fn);
/* Close the listen socket (+ unlink an owned AF_UNIX path, hosted). Non-static so the
 * freestanding kl_http_server_free (http_server_core.c) reaches it on the hosted path. */
void kl_internal_http_server_close_listener(KlHttpServer *s);
void kl_internal_http_server_sweep_conn_timeouts(KlHttpServer *s, uint64_t now, int completion_loop);
/* Fire on_deadline for every pending op whose deadline has passed (async.c), in list order, each at
 * most once per sweep. Safe against a callback that completes, cancels or frees any op, including the
 * next one in the list (async_retire advances the sweep's cursor). Both hosted run loops call it. */
void kl_internal_async_sweep_deadlines(KlHttpServer *s, uint64_t now);
/* KEEL_DEBUG: assert, at the top of a loop tick, that no execution-context hand-off is in effect
 * (http_server.c). A no-op in a release build. */
void kl_internal_http_server_exec_tick_check(const KlHttpServer *s);
void kl_internal_http_server_drain_progress(KlHttpServer *s, uint64_t now);
/* Readiness loop, once per tick just before the wait: watch a suspended stream's fd for writability
 * while its output waits (async.c). */
void kl_internal_async_sync_stream_interest(KlHttpServer *s);

/* kl_http_server_stop's drain entry, in its two steps (http_server.c). stop_requested moves
 * NONE -> CLAIMED (kl_internal_http_server_stop_claim: 1 for the one caller that wins) -> ESTABLISHED
 * (kl_internal_http_server_stop_publish: the winner writes the deadline, then publishes draining). Separate so a
 * test can hold a claimer between the two steps; kl_http_server_stop is their only production caller. */
#define KL_HTTP_STOP_NONE        0
#define KL_HTTP_STOP_CLAIMED     1
#define KL_HTTP_STOP_ESTABLISHED 2
int  kl_internal_http_server_stop_claim(KlHttpServer *s);
void kl_internal_http_server_stop_publish(KlHttpServer *s);

/* Bound a loop wait by the remaining graceful-drain time, so the drain ends on time (http_server_core.c). */
int  kl_internal_http_server_drain_wait(const KlHttpServer *s, uint64_t now, int wait_ms);

/* How long accepting pauses after an accept fails for lack of a descriptor or kernel memory. The
 * connection stays queued in the kernel, so retrying at once fails the same way and spins the loop;
 * retrying ten times a second costs nothing and resumes promptly once a descriptor frees. The pause
 * is KlHttpServer.accept_backoff_until: the completion arm hook reports KL_LISTENER_ARM_RETRY until
 * then (the sweep's per-tick notify resumes it), and the readiness loop restores the listen interest
 * it dropped once it has passed. */
#define KL_HTTP_ACCEPT_RETRY_MS 100

/* Server logging helpers (defined in http_server.c; used by the per-platform
 * http_server_plat_*.c TUs too). */
KL_PRINTF_FMT(3, 4)
void kl_internal_http_server_log(KlHttpServer *s, int level, const char *fmt, ...);
void kl_internal_http_server_log_errno(KlHttpServer *s, int level, const char *msg);

#endif /* KEEL_PROTOCOLS_HTTP_INTERNAL_H */
