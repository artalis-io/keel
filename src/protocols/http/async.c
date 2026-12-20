/*
 * async.c: KlAsyncOp connection suspension (server-side).
 *
 * The KlEventCtx + KlWatcher API + kl_event_ctx_run live in event_ctx.c; that
 * half is client-usable and server-free. This TU
 * keeps only the connection-suspension machinery, which reaches into the server
 * connection driver (kl_internal_http_conn_on_writable / kl_internal_http_server_conn_release /
 * kl_internal_http_comp_resume) and so is not part of the freestanding client.
 */
#include <keel/clock.h>
#include <keel/async.h>
#include <keel/http_server.h>
#include <keel/http_connection.h>
#include <keel/event_ctx.h>
#include <keel/timer.h>
#include <stdint.h>
#include "http_internal.h"
#include "event_caps.h"
#include "socket.h"           /* kl_sock_recv_peek / kl_sock_io_status: the sweep's probe */
#include "completion_io.h"   /* kl_internal_comp_run (neutral generic tick, via kl_event_ctx_run) */
#include "completion_http.h" /* kl_internal_http_comp_resume: completion resume */
#include "http_response_internal.h" /* kl_internal_http_response_stream_progress: the writable edge */

/* ── Execution-context check (KEEL_DEBUG builds only) ──────────────────
 * The kl_async_* calls read and write loop-owned state with no lock. While the server's run loop is
 * running, a debug build asserts that the caller holds the loop's execution context: the run's own
 * thread, or the thread it handed control to (kl_http_server_exec_transfer_in, http_server.c). The
 * queries (kl_async_conn, kl_async_suspended) are checked too: they read the same connection records
 * the loop changes, so an off-context call is the same data race. A release build (no KEEL_DEBUG)
 * compiles this to nothing. Outside a run there is no owner to compare with, and nothing is checked. */
#ifdef KEEL_DEBUG
#include <assert.h>
#include "platform.h"     /* kl_internal_plat_thread_tag */
#include "kl_atomic.h"
static void async_assert_exec_owner(const KlHttpServer *s) {
    if (kl_atomic_load_int(&s->exec_bound))
        assert(kl_internal_plat_thread_tag() == kl_atomic_load_u64_relaxed(&s->exec_owner_tag) &&
               "kl_async_* called by a thread that does not hold the server loop's execution context");
}
#define ASYNC_ASSERT_EXEC_OWNER(s) async_assert_exec_owner(s)
#else
#define ASYNC_ASSERT_EXEC_OWNER(s) ((void)0)
#endif

static KlHttpConn *async_retire(KlHttpServer *s, KlHttpConn *conn, KlAsyncOp *op);
static int async_cancel_close(KlHttpServer *s, KlHttpConn *conn);

/* ── Client hang-up while suspended ────────────────────────────────────
 * HTTP decides what abandonment means; the event layer only reports it. While a connection is
 * suspended its fd is out of the loop for data, but on a loop with KL_EVENT_CAP_HANGUP a
 * KL_EVENT_HANGUP watcher observes the peer's FIN or a reset without reading (a pipelined request
 * or unread body stays where it is). The watch is removed on its first report, whatever the
 * policy: a level-triggered or one-shot backend would report it again. Every terminal transition
 * of the op (resume, cancel, connection death, server free) goes through async_retire, which
 * removes the watch before anything re-registers or closes the fd. */

static void async_on_hangup(KlSocketHandle fd, KlEventMask ready, void *user_data);
static void async_hup_sweep(void *user_data);

/* ── The sweep: loops without KL_EVENT_CAP_HANGUP ──
 * One timer per server, pending only while at least one suspended connection needs it; never per
 * loop iteration. Each tick peeks every swept connection once (recv_peek: never blocks, never
 * consumes) and cancels those whose client is gone. BEST EFFORT: a FIN or reset behind unread bytes
 * is invisible to a peek, so such a connection is bounded only by its op's deadline (and Keel does
 * not require one). */
#define KL_HUP_SWEEP_MS 1000

/* Can this server's sockets be peeked without risk? A provider's own recv_peek, or the built-in
 * default on a real descriptor. A provider without recv_peek whose handles are not OS descriptors
 * (lwIP raw: a tcp_pcb pointer) must never reach the default recv(). */
static int async_hup_can_peek(const KlHttpServer *s) {
    const KlSocketProvider *p = s->ev.sockets;
    return !p || (p->ops && p->ops->recv_peek) || kl_socket_provider_has_cap(p, KL_SOCK_CAP_NATIVE_FD);
}

static void async_hup_sweep_arm(KlHttpServer *s) {
    if (s->hup_sweep_armed || s->hup_sweep_conns <= 0) return;
    int64_t id = kl_timer_add(&s->ev, KL_HUP_SWEEP_MS, async_hup_sweep, s);
    if (id < 0) return;            /* no timer: the op's deadline remains the bound */
    s->hup_sweep_timer = id;
    s->hup_sweep_armed = 1;
}

/* http_internal.h: how a suspension is observed for a hang-up. The rule, in one place: nothing under
 * OFF; a hang-up watch where the loop reports one; else the peek sweep where the sockets can be
 * peeked; else nothing. */
KlHupObservation kl_internal_async_hup_observation(int mode, int cap_hangup, int can_peek) {
    if (mode == KL_HTTP_SUSPEND_HANGUP_OFF) return KL_HUP_OBS_NONE;
    if (cap_hangup) return KL_HUP_OBS_WATCH;
    return can_peek ? KL_HUP_OBS_SWEEP : KL_HUP_OBS_NONE;
}

static void async_watch_hangup(KlHttpServer *s, KlHttpConn *conn) {
    conn->hup_state = KL_HUP_NONE;
    conn->hup_server = s;
    const int mode = (int)s->config.suspended_hangup;
    KlHupObservation obs = kl_internal_async_hup_observation(
        mode, (kl_internal_event_caps(&s->ev.loop) & KL_EVENT_CAP_HANGUP) != 0, async_hup_can_peek(s));
    if (obs == KL_HUP_OBS_WATCH) {
        if (kl_watcher_add(&s->ev, conn->stream.fd, KL_EVENT_HANGUP, async_on_hangup, conn) == 0) {
            conn->hup_state = KL_HUP_WATCHED;
            return;
        }
        obs = kl_internal_async_hup_observation(mode, 0, async_hup_can_peek(s));   /* no watch: the sweep */
    }
    if (obs != KL_HUP_OBS_SWEEP)
        return;
    conn->hup_state = KL_HUP_SWEPT;
    s->hup_sweep_conns++;
    async_hup_sweep_arm(s);
}

static void async_unwatch_hangup(KlHttpServer *s, KlHttpConn *conn) {
    /* One watcher carries the hang-up watch and a suspended stream's write watch (async_stream_watch_write). */
    if (conn->hup_state == KL_HUP_WATCHED || conn->stream_write_watched)
        kl_watcher_del(&s->ev, conn->stream.fd);
    conn->stream_write_watched = 0;
    if (conn->hup_state == KL_HUP_SWEPT || conn->hup_state == KL_HUP_SWEEP_HIT) {
        if (--s->hup_sweep_conns <= 0) {
            s->hup_sweep_conns = 0;
            if (s->hup_sweep_armed) {   /* nothing left to sweep: no probe after this */
                (void)kl_timer_cancel(&s->ev, s->hup_sweep_timer);
                s->hup_sweep_armed = 0;
            }
        }
    }
    conn->hup_state = KL_HUP_NONE;
}

/* One non-consuming probe: 1 = FIN seen (nothing queued ahead of it), 2 = reset, 0 = nothing
 * terminal observed or indeterminate (bytes queued, would-block, any other error). */
static int async_hup_probe(const KlHttpServer *s, const KlHttpConn *conn) {
    char b;
    kl_ssize_t r = kl_sock_recv_peek(s->ev.sockets, conn->stream.fd, &b, 1);
    if (r == 0) return 1;
    if (r < 0 && kl_sock_io_status(s->ev.sockets) == KL_IO_RESET) return 2;
    return 0;
}

/* http_internal.h: what one sweep probe means. A FIN is kept under RESET_ONLY (the op runs on, the
 * connection leaves the sweep) and cancels otherwise; a reset always cancels; anything else (bytes
 * queued ahead of a FIN, would-block, an unclassified error) is indeterminate: nothing changes. */
KlHupAction kl_internal_async_hup_on_probe(int mode, int probe) {
    if (probe == 1) return mode == KL_HTTP_SUSPEND_HANGUP_RESET_ONLY ? KL_HUP_ACT_KEEP : KL_HUP_ACT_CANCEL;
    if (probe == 2) return KL_HUP_ACT_CANCEL;
    return KL_HUP_ACT_NONE;
}

/* http_internal.h: the sweep timer's body (static before; a test drives it directly). */
void kl_internal_async_hup_sweep_run(KlHttpServer *s) {
    s->hup_sweep_armed = 0;
    /* First pass, no list changes: probe every swept connection once. */
    for (KlAsyncOp *op = s->async_ops; op; op = op->next) {
        KlHttpConn *c = op->conn;
        if (!c || c->async_op != op || c->hup_state != KL_HUP_SWEPT) continue;
        switch (kl_internal_async_hup_on_probe((int)s->config.suspended_hangup, async_hup_probe(s, c))) {
        case KL_HUP_ACT_KEEP:
            async_unwatch_hangup(s, c);     /* leaves the sweep; the op runs on */
            c->hup_state = KL_HUP_FIN_KEPT;
            break;
        case KL_HUP_ACT_CANCEL:
            c->hup_state = KL_HUP_SWEEP_HIT;
            break;
        case KL_HUP_ACT_NONE:
        case KL_HUP_ACT_STREAM:
            break;
        }
    }
    /* Second pass: cancel the hits. on_cancel is user code and may change the list, so restart from the
     * head after each cancel; each one retires its op, so this terminates. */
    for (;;) {
        KlHttpConn *hit = NULL;
        for (KlAsyncOp *op = s->async_ops; op; op = op->next)
            if (op->conn && op->conn->async_op == op && op->conn->hup_state == KL_HUP_SWEEP_HIT) {
                hit = op->conn;
                break;
            }
        if (!hit) break;
        (void)async_cancel_close(s, hit);
    }
    async_hup_sweep_arm(s);   /* again only if a swept connection remains */
}

static void async_hup_sweep(void *user_data) { kl_internal_async_hup_sweep_run(user_data); }

static void async_on_hangup(KlSocketHandle fd, KlEventMask ready, void *user_data);

/* ── Suspended streams on a readiness loop ───────────────────────────────
 * A streamed response written while suspended goes through its drain: what the socket does not take at
 * once waits there. kl_async_suspend took the fd out of the loop, so nothing would move it until the
 * producer wrote again, and on_drain would never fire: a producer pacing itself on on_drain stalled for
 * good. While output waits, the suspended connection's fd is therefore also watched for writability,
 * on the same watcher as the hang-up watch (combined, the hang-up interest is not reported on its own:
 * a failed send then ends the op instead), and each writable event flushes the drain, which fires
 * on_drain once it empties. A completion loop needs none of this: its write completion moves the drain. */

static void async_stream_watch_write(KlHttpServer *s, KlHttpConn *conn, int on) {
    if (!!on == conn->stream_write_watched) return;
    const int hup = conn->hup_state == KL_HUP_WATCHED;
    int rc;
    if (on)
        rc = hup ? kl_watcher_mod(&s->ev, conn->stream.fd, (KlEventMask)(KL_EVENT_HANGUP | KL_EVENT_WRITE))
                 : kl_watcher_add(&s->ev, conn->stream.fd, KL_EVENT_WRITE, async_on_hangup, conn);
    else if (hup)
        rc = kl_watcher_mod(&s->ev, conn->stream.fd, KL_EVENT_HANGUP);
    else {
        kl_watcher_del(&s->ev, conn->stream.fd);
        rc = 0;
    }
    if (rc == 0) conn->stream_write_watched = on ? 1 : 0;
}

/* The suspended connection's streamed response has output waiting (readiness). */
static int async_stream_pending(const KlHttpConn *conn) {
    return conn->res.body_mode == KL_HTTP_BODY_STREAM && conn->res.drain_enabled &&
           kl_drain_pending(&conn->res.drain);
}

/* Writable while suspended with stream output waiting: flush it. kl_drain_flush fires on_drain when the
 * drain empties; that is user code, and may write more, end the stream, complete or cancel the op. */
static void async_stream_progress(KlHttpServer *s, KlHttpConn *conn) {
    if (!conn->async_op || conn->state != KL_HTTP_CONN_SUSPENDED) return;
    const uint64_t gen = conn->async_gen;   /* this suspension; callbacks below may end it */
#define ASYNC_SAME_SUSPENSION() (conn->async_op && conn->async_gen == gen && \
                                 conn->state == KL_HTTP_CONN_SUSPENDED)
    int r = kl_drain_flush(&conn->res.drain);
    if (!ASYNC_SAME_SUSPENSION())
        return;                                 /* on_drain completed or cancelled the op */
    if (r < 0) {
        (void)async_cancel_close(s, conn);      /* the send failed: the client is gone */
        return;
    }
    /* Output moved: a producer refused with WOULD_BLOCK may write again (bounded streaming). */
    if (conn->res.stream_writable_armed) {
        kl_internal_http_response_stream_progress(&conn->res);
        if (!ASYNC_SAME_SUSPENSION())
            return;                             /* the callback completed or cancelled the op */
    }
#undef ASYNC_SAME_SUSPENSION
    if (!async_stream_pending(conn) &&
        !(conn->res.stream_writable_armed && conn->res.stream_writable_fn))
        async_stream_watch_write(s, conn, 0);
}

/* http_internal.h: the readiness loop, once per tick just before it waits: a suspended connection whose
 * streamed response has output waiting is watched for writability, and one that has none is not. Writes
 * happen only on the loop thread, in the tick's dispatch, sweeps and timers, so whatever buffered output
 * arms the watch before the loop waits again: no wakeup is missed and nothing polls. */
void kl_internal_async_sync_stream_interest(KlHttpServer *s) {
    for (KlAsyncOp *op = s->async_ops; op; op = op->next) {
        KlHttpConn *c = op->conn;
        if (!c || c->async_op != op || c->state != KL_HTTP_CONN_SUSPENDED) continue;
        /* Also while the writable edge is armed with nothing pending: a WOULD_BLOCK followed by a
         * write through the legacy writer can empty the drain, and with no watch no progress point
         * would come to fire the edge. A writable socket then reports at once. Only with a callback
         * to fire: an armed edge nobody listens for would hold a watch on an always-writable socket. */
        async_stream_watch_write(s, c, async_stream_pending(c) ||
                                       (c->res.stream_writable_armed && c->res.stream_writable_fn));
    }
}

/* http_internal.h: what one report on a suspended connection's watcher means. The rule, in one place:
 *   - WRITE while the stream's write watch is armed: move the stream's output, whatever else the report
 *     carries and whatever the policy (a dead client then fails the send, which cancels);
 *   - neither HANGUP nor READ: nothing (the watch stays);
 *   - otherwise a hang-up. A READ report (a hang-up registration has no READ interest, so only a
 *     backend's legacy HUP/ERR mapping produces one) or one carrying ERROR is a failure and cancels;
 *     an orderly FIN is kept under RESET_ONLY and cancels otherwise. Under OFF no hang-up interest is
 *     registered: a hang-up can arrive only on the stream's write watch, where it means the stream can
 *     no longer be delivered, and it cancels. */
KlHupAction kl_internal_async_hup_on_report(int mode, int write_watched, KlEventMask ready) {
    if (write_watched && (ready & KL_EVENT_WRITE)) return KL_HUP_ACT_STREAM;
    if (!(ready & (KL_EVENT_HANGUP | KL_EVENT_READ))) return KL_HUP_ACT_NONE;
    const int failure = !(ready & KL_EVENT_HANGUP) || (ready & KL_EVENT_ERROR);
    if (!failure && mode == KL_HTTP_SUSPEND_HANGUP_RESET_ONLY) return KL_HUP_ACT_KEEP;
    return KL_HUP_ACT_CANCEL;
}

/* The client hung up (or the connection failed) while suspended. Runs from the loop's I/O
 * processing, outside any frame driving the connection. */
static void async_on_hangup(KlSocketHandle fd, KlEventMask ready, void *user_data) {
    KlHttpConn *conn = user_data;
    KlHttpServer *s = conn->hup_server;
    (void)fd;
    const KlHupAction act = kl_internal_async_hup_on_report((int)s->config.suspended_hangup,
                                                   conn->stream_write_watched, ready);
    if (act == KL_HUP_ACT_STREAM) {
        async_stream_progress(s, conn);   /* writable: move the suspended stream's output */
        return;
    }
    if (act == KL_HUP_ACT_NONE)
        return;
    /* First report: stop watching, whatever follows. The watcher carries the write watch too, and a
     * connection on the sweep (a write watch with no hang-up registration) leaves the sweep here, so
     * its count stays right. The next tick's kl_internal_async_sync_stream_interest re-arms the write watch
     * while output waits. */
    async_unwatch_hangup(s, conn);
    if (!conn->async_op || conn->state != KL_HTTP_CONN_SUSPENDED)
        return;
    if (act == KL_HUP_ACT_KEEP) {
        /* An orderly FIN, which may be a half-close: the op runs on and its response is delivered.
         * No hang-up is watched after it: a reset after this FIN ends the op only while stream
         * output waits (the write watch, re-armed next tick, sees it); otherwise it is bounded by
         * the op's own deadline. */
        conn->hup_state = KL_HUP_FIN_KEPT;
        return;
    }
    (void)async_cancel_close(s, conn); /* on_cancel once, the connection closed, nothing written */
}

/* ── Suspension identity ────────────────────────────────────────────────
 * A suspension is named by (server, connection slot, generation). The generation lives in the
 * KEEL-owned connection (conn->async_gen, valid while conn->async_op is set) and in the op
 * (op->_gen, nonzero exactly while the op is pending), so a token is checked without reading the
 * caller's op: a stale token is rejected even when its op storage is gone. */

/* The connection a token names, if that suspension is still pending; NULL otherwise. Reads only the
 * server and its pool (a freed pool has conns NULL and capacity 0). */
static KlHttpConn *async_lookup(const KlHttpServer *s, KlAsyncToken t) {
    if (!s || t.server != s || t.gen == 0 || !s->pool.conns || s->pool.capacity <= 0 ||
        t.slot >= (uint32_t)s->pool.capacity)
        return NULL;
    KlHttpConn *c = &s->pool.conns[t.slot];
    if (!c->async_op || c->async_gen != t.gen) return NULL;
    return c;
}

/* The connection is pending in exactly this suspension (both records agree). */
static int async_pending_on(const KlHttpConn *conn, const KlAsyncOp *op) {
    return conn && op && conn->async_op == op && op->_gen != 0 && op->_gen == conn->async_gen;
}

/* ── Deadline sweep ─────────────────────────────────────────────────── */

/* on_deadline is a trigger. It may complete or cancel its own suspension, or set a new deadline to
 * keep waiting; it may also complete, cancel or free any other op, release op storage once its own
 * suspension has ended, and start other suspensions. If, when it returns, the same suspension is
 * still pending (same generation on the same connection) with no future deadline set, it is
 * cancelled: an expired deadline that is neither resolved nor re-armed cancels its suspension (a
 * re-arm to the clock's now or earlier, read after the callback, counts as not re-armed: a slow
 * callback's re-arm can already be due). Nothing reads the op after the callback unless that check
 * shows its suspension still pending, which by the storage contract keeps it valid.
 *
 * The scan keeps its place in s->deadline_sweep_next rather than in a local: async_retire advances
 * that cursor past an op it unlinks, before the op's on_cancel can free it, so the scan never follows
 * a freed pointer. Ops are visited in list order, each at most once per sweep: an op suspended during
 * the sweep (added at the head) or a deadline set again from a callback waits for the next tick. */
void kl_internal_async_sweep_deadlines(KlHttpServer *s, uint64_t now) {
    s->deadline_sweep_next = s->async_ops;
    while (s->deadline_sweep_next) {
        KlAsyncOp *op = s->deadline_sweep_next;
        s->deadline_sweep_next = op->next;
        KlHttpConn *conn = op->conn;
        if (!async_pending_on(conn, op) || op->deadline_ms == 0 || now < op->deadline_ms)
            continue;
        const uint64_t gen = op->_gen;
        KlAsyncFn fn = op->on_deadline;
        void *ud = op->user_data;
        op->deadline_ms = 0;   /* fire on_deadline at most once per deadline */
        if (fn)
            fn(op, ud);   /* may retire or free any op; the cursor follows */
        /* From here only the KEEL-owned connection decides. */
        if (!conn->async_op || conn->async_gen != gen)
            continue;                              /* resolved (and maybe suspended again) */
        if (conn->async_op->deadline_ms > kl_monotonic_ms())
            continue;                              /* a new deadline, still in the future: waiting */
        /* Unresolved: no new deadline, or one already expired (re-arming into the past would make
         * the loop wait 0 and fire again every tick, spinning). */
        (void)async_cancel_close(s, conn);         /* unresolved: cancel that suspension only */
    }
}

/* ── KlAsyncOp ─────────────────────────────────────────────────────── */

int kl_async_suspend(KlHttpServer *s, KlHttpConn *conn, KlAsyncOp *op, KlAsyncToken *token) {
    /* Every refusal comes before any state changes. */
    if (!s || !conn || !op) return -1;
    ASYNC_ASSERT_EXEC_OWNER(s);
    if (!s->pool.conns || s->pool.capacity <= 0 || conn->pool_slot >= (uint32_t)s->pool.capacity ||
        &s->pool.conns[conn->pool_slot] != conn)
        return -1;                                   /* not one of this server's connections */
    /* Only from a frame that is handling a request on a live connection: the handler (PROCESSING),
     * or, on a streaming route, a body reader's on_data or a resume awaiting the body (READING_BODY).
     * Only the streaming body paths look for a suspension after on_data; on a plain route the dispatch
     * goes on to the handler and answers the request while the op stays pending, and its later
     * complete would act on the next request. A released slot (CLOSED, on the free list) or one being
     * torn down on a completion loop must not be parked either: its next acquire or release would
     * drop the suspension without a terminal. */
    if (conn->state != KL_HTTP_CONN_PROCESSING &&
        !(conn->state == KL_HTTP_CONN_READING_BODY && conn->route && conn->route->streaming_handler))
        return -1;
    /* And only from inside a frame that drives this connection: the same authority as the request
     * writers (kl_http_conn_in_driving_frame, read by request_handling_conn too). The state alone
     * does not show one: a streaming route waiting for its body is READING_BODY between reads too,
     * when timers, watchers, done_fns and other connections' frames run, and outside every driving
     * frame nothing that drives the connection sees the suspension or the resume, on a readiness loop
     * as on a completion loop. The one exception is kl_http_server_free (s->freeing): its terminal
     * callbacks run outside every frame, the loop runs no further tick, and its cancel pass cancels a
     * suspension still pending. The writers have no such exception: a suspension started there is
     * only ever cancelled. */
    if (!kl_http_conn_in_driving_frame(conn) && !s->freeing) return -1;
    if (conn->comp_closing || conn->async_op) return -1;
    if (op->_gen != 0) return -1;                    /* still pending: on this or another conn */

    uint64_t gen = ++s->async_gen_last;
    if (gen == 0) gen = ++s->async_gen_last;         /* 0 names no suspension: skipped on wrap */

    /* Remove client FD from event loop */
    kl_event_del(&s->ev.loop, conn->stream.fd);

    /* Park the connection */
    conn->state = KL_HTTP_CONN_SUSPENDED;
    conn->async_op = op;
    conn->async_gen = gen;
    conn->suspend_start_ms = kl_monotonic_ms();
    op->conn = conn;
    op->_gen = gen;

    /* Add to server's active ops list */
    op->next = s->async_ops;
    s->async_ops = op;

    async_watch_hangup(s, conn);
    if (token) {
        token->server = s;
        token->gen = gen;
        token->slot = conn->pool_slot;
    }
    return 0;
}

/* Retire the suspension pending on `conn` with `op`: remove the op from the active list, clear the
 * connection's record, and mark the op not pending. Returns conn, or NULL (nothing changed) unless
 * conn->async_op == op for the same generation: the one exactly-one-terminal guard, shared by
 * complete and every cancel path. */
static KlHttpConn *async_retire(KlHttpServer *s, KlHttpConn *conn, KlAsyncOp *op) {
    if (!async_pending_on(conn, op)) return NULL;
    op->_gen = 0;

    if (s->deadline_sweep_next == op)   /* a deadline sweep's next op: keep its place */
        s->deadline_sweep_next = op->next;
    KlAsyncOp **pp = &s->async_ops;
    while (*pp) {
        if (*pp == op) { *pp = op->next; break; }
        pp = &(*pp)->next;
    }
    conn->async_op = NULL;
    async_unwatch_hangup(s, conn);   /* before anything re-registers or closes the fd */
    return conn;
}

/* Register a resumed connection's fd for exactly `mask`: an add, then a modify. The add may land on
 * a registration made while the op ran: a nested complete inside on_resume, or an on_resume that
 * resumed the body read, registers the fd again. epoll refuses that second add; kqueue takes it in
 * place without enabling a filter the earlier registration disabled (WRITE, after a READ-only
 * registration), and an add for no interest (a paused body read) is an empty change list there,
 * leaving READ enabled. The modify enables and disables each filter as asked. poll and select
 * update in place either way. One extra call per re-arm on a readiness loop, never per I/O; a
 * completion loop does not come here. 0, or -1 if the modify failed. */
static int async_rearm(KlHttpServer *s, KlHttpConn *conn, KlEventMask mask) {
    (void)kl_event_add(&s->ev.loop, conn->stream.fd, mask, &conn->stream);
    return kl_event_mod(&s->ev.loop, conn->stream.fd, mask, &conn->stream);
}

/* Release a resumed connection on a readiness loop. Its fd is not necessarily out of the loop: a
 * nested complete inside on_resume registered it again. Deleting an fd that is not registered is
 * harmless; leaving a closed one registered is not (poll and the Windows select() backend keep its entry, and poll
 * reports it on every wait). */
static void async_release(KlHttpServer *s, KlHttpConn *conn) {
    kl_event_del(&s->ev.loop, conn->stream.fd);
    kl_internal_http_server_conn_release(s, conn);
}

int kl_async_complete(KlHttpServer *s, KlAsyncToken token) {
    if (!s) return -1;
    ASYNC_ASSERT_EXEC_OWNER(s);

    /* Exactly one terminal per suspension: a stale, foreign, duplicate or post-cancel token names
     * no pending suspension and is rejected here, without reading any op. */
    KlHttpConn *conn = async_lookup(s, token);
    if (!conn) return -1;
    KlAsyncOp *op = conn->async_op;
    if (!async_retire(s, conn, op)) return -1;
    /* During the carry pass (a handler the pass runs completes another connection's suspension):
     * the connection is not carried in this pass, marked or not, so the work this completion leaves
     * to the loop runs in a subsequent iteration. */
    kl_internal_http_conn_carry_resumed(conn);

    /* The absolute body deadline measures the client's upload, not the server's own work: move its
     * start past the time spent suspended, so a resume that awaits the body is not 408'd for it. */
    if (conn->body_start_ms > 0) {
        uint64_t now = kl_monotonic_ms();
        if (now > conn->suspend_start_ms) conn->body_start_ms += now - conn->suspend_start_ms;
        if (conn->body_start_ms > now) conn->body_start_ms = now;
    }

    /* Transition back from SUSPENDED so on_resume can set the final state */
    conn->state = KL_HTTP_CONN_PROCESSING;

    /* Call the resume callback. It is a frame driving this connection: an op it starts and ends
     * at once (a cancel because the work could not be started) is left to this function. It may
     * free or reuse the op: nothing below reads it. */
    KlAsyncFn on_resume = op->on_resume;
    conn->await_refused = 0;   /* what this resume asks for (kl_internal_http_conn_answer_refused_body) */
    if (on_resume) {
        KlHttpFrame outer = kl_http_conn_frame_enter(conn);
        on_resume(op, op->user_data);
        kl_http_conn_frame_leave(conn, outer);
    }

    /* If the handler suspended again, a new op is active, nothing to do */
    if (conn->state == KL_HTTP_CONN_SUSPENDED)
        return 0;

    /* A body the server refused while the request was suspended, or before: a resume that asked for
     * it (refused) and built no answer gets the refusal's own status, not an empty 200. */
    if (conn->state == KL_HTTP_CONN_PROCESSING)
        kl_internal_http_conn_answer_refused_body(conn);

    /* Default the post-resume state the same way conn_process() defaults it after a
     * synchronous handler returns: a resume that only built the response (the common
     * shape, where done_fn writes it and on_resume has nothing left to do) leaves the
     * connection in PROCESSING, which neither drive path acts on. The readiness path
     * below would re-register no fd (silent hang) and the completion path's
     * comp_after_state() would take its CLOSED arm (socket closed, no response). A
     * streaming response follows the same transition as after a handler
     * (http_connection.c, conn_stream_handed_over): SENDING, so the driver sends what is
     * still buffered and then keeps the connection (an ended stream) or ends it through
     * the bounded drain; only a stream whose head never went out, or that failed, closes. */
    if (conn->state == KL_HTTP_CONN_PROCESSING) {
        if (conn->res.body_mode == KL_HTTP_BODY_STREAM &&
            (conn->res.stream_error || !conn->res.headers_sent))
            conn->state = KL_HTTP_CONN_CLOSED;
        else
            conn->state = KL_HTTP_CONN_SENDING;
    }

    /* Completed inside a frame that is already driving this connection (the handler that
     * suspended it, a body reader's on_data, an outer resume): that frame sends or closes it when
     * it returns, exactly as if the op had never been started. Driving it here as well sent the
     * response twice, or released the slot twice. Readiness: the suspend took the fd out of the
     * loop, and the frame's transition modifies the registration, so put it back. */
    if (conn->dispatch_depth > 0) {
        if (conn->state != KL_HTTP_CONN_CLOSED &&
            !(kl_internal_event_caps(&s->ev.loop) & KL_EVENT_CAP_COMPLETION))
            (void)kl_event_add(&s->ev.loop, conn->stream.fd, KL_EVENT_READ, &conn->stream);
        return 0;
    }

    /* On a completion loop, drive the completion send path instead of re-arming the fd;
     * the readiness re-register + kl_internal_http_conn_on_writable below is a no-op there (kl_event_add
     * is inert, kl_internal_http_conn_on_writable does readiness socket writes). Branch on the abstract
     * event axis (not the backend); the completion send lives behind the completion seam so
     * async.c stays free of completion internals. */
    if (kl_internal_event_caps(&s->ev.loop) & KL_EVENT_CAP_COMPLETION) {
        kl_internal_http_comp_resume(s, conn);
        return 0;
    }

    /* Handler completed: re-register FD and drive state machine */
    kl_internal_async_drive_readiness(s, conn);
    return 0;
}

void kl_internal_async_drive_readiness(KlHttpServer *s, KlHttpConn *conn) {
    /* A suspension is exempt from the idle timeout; what follows it starts a fresh one. */
    conn->last_active_ms = kl_monotonic_ms();
    KlHttpConnState new_state = conn->state;

    /* The answer the resume selected goes out now. Nothing else of the connection runs
     * inside this call: body input awaiting the resumed request (the bytes kept across the suspend,
     * an owed on_complete, engine-held records) and a next request already held in the TLS engine
     * are marked, and the server loop's carry pass drives them in a subsequent iteration (every drive
     * of the body feeds the kept bytes first). */
    if (new_state == KL_HTTP_CONN_SENDING)
        new_state = kl_internal_http_conn_on_writable(conn);

    kl_internal_http_conn_carry_mark_held(conn, new_state);

    /* Re-register FD with appropriate mask. Exhaustive over KlHttpConnState with no default: a new
     * member must be a compile error here, not a connection that matches no arm (which is precisely
     * what DRAINING did before it was added). */
    switch (new_state) {
    case KL_HTTP_CONN_SENDING:
        if (async_rearm(s, conn, KL_EVENT_WRITE) < 0)
            async_release(s, conn);
        break;
    case KL_HTTP_CONN_DRAINING:
        /* The handler answered without consuming the request body, so the response is flushed with
         * input still unread (#278). The drain's interest, as the main readiness transition sets
         * it: READ so each readable tick discards one bounded chunk, and WRITE while a close_notify
         * a full socket refused is still to go; the idle sweep enforces the byte and time bounds
         * and releases. */
        if (async_rearm(s, conn, kl_internal_http_server_drain_mask(s, conn)) < 0)
            async_release(s, conn);
        break;
    case KL_HTTP_CONN_READING:
        if (async_rearm(s, conn, KL_EVENT_READ) < 0)
            async_release(s, conn);
        break;
    case KL_HTTP_CONN_READING_BODY:
        /* The resume awaits (more of) the body: read on, as the main readiness transition does.
         * A paused body read (kl_http_request_pause_body) is registered with no interest, so the
         * resume's kl_event_mod finds it; so is a body that is already complete. */
        if (async_rearm(s, conn, kl_http_conn_body_read_stopped(conn) ? 0 : KL_EVENT_READ) < 0)
            async_release(s, conn);
        break;
    case KL_HTTP_CONN_SUSPENDED:
        /* Suspended again by the resume callback (a handler chaining a second async op): it holds
         * its own op and is exempt from the idle sweep, so leave it parked and unregistered. */
        break;
    case KL_HTTP_CONN_PROCESSING:
        /* Normalised to SENDING or CLOSED a few lines above, precisely because no drive path acts
         * on it, so this is unreachable. */
        break;
    /* No resume leaves a connection in these (they precede a request, or are entered only from the
     * dispatch), so nothing is registered; named so the no-arm case is deliberate rather than an
     * accident of an if-chain. */
    case KL_HTTP_CONN_PROXY_HEADER:
    case KL_HTTP_CONN_TLS_HANDSHAKE:
    case KL_HTTP_CONN_WEBSOCKET:
    case KL_HTTP_CONN_HTTP2:
        break;
    case KL_HTTP_CONN_CLOSED:
        async_release(s, conn);
        break;
    }
}

/* Retire the suspension pending on `conn` and fire on_cancel. The connection (still SUSPENDED: the
 * connection cannot be suspended again from on_cancel), or NULL if nothing was pending. on_cancel may
 * free the op: nothing reads it afterwards. */
static KlHttpConn *async_cancel_conn(KlHttpServer *s, KlHttpConn *conn) {
    KlAsyncOp *op = conn ? conn->async_op : NULL;
    if (!op || !async_retire(s, conn, op)) return NULL;
    KlAsyncFn on_cancel = op->on_cancel;
    if (on_cancel)
        on_cancel(op, op->user_data);
    return conn;
}

/* Cancel and close: the connection was waiting on the op and nothing else will end it (it is out of
 * the readiness loop, has nothing posted on a completion loop, and the sweep exempts a suspended
 * connection). Inside a frame already driving the connection (the handler, on_data, a resume), that
 * frame closes it when it returns, so it is released once. */
static int async_cancel_close(KlHttpServer *s, KlHttpConn *conn) {
    conn = async_cancel_conn(s, conn);
    if (!conn) return -1;                      /* nothing was pending */
    if (conn->state != KL_HTTP_CONN_SUSPENDED) return 0;
    conn->state = KL_HTTP_CONN_CLOSED;
    if (conn->dispatch_depth == 0)
        kl_internal_http_server_conn_release(s, conn);
    return 0;
}

void kl_internal_async_cancel_detached(KlHttpServer *s, KlHttpConn *conn) {
    if (!s || !conn) return;
    (void)async_cancel_conn(s, conn);
}

/* The free's cancel pass. It takes the head of the list each time, until the list is empty, never a
 * pointer kept across a callback: a suspension an on_cancel starts (allowed during the free, see
 * kl_async_suspend) is linked at the head and cancelled next, whichever slot it is on, so none
 * escapes. A slot the pass has cancelled stays SUSPENDED with no op, which kl_async_suspend refuses
 * and kl_async_complete cannot reach, and no loop tick runs during the free to change that: each
 * iteration retires one slot for good, so the pass ends after at most the pool's capacity of them,
 * however its callbacks re-suspend. Both rely on the request writers (kl_http_request_await_body,
 * kl_http_request_send_response) refusing a SUSPENDED or CLOSED connection: without that, an
 * on_cancel could move its cancelled slot back to READING_BODY and suspend it again, and this loop
 * would not end. */
void kl_internal_async_cancel_all(KlHttpServer *s) {
    while (s->async_ops) {
        KlAsyncOp *op = s->async_ops;
        if (async_pending_on(op->conn, op)) {
            (void)async_cancel_conn(s, op->conn);
        } else {   /* cannot happen (every listed op is pending); unlink so the loop ends */
            s->async_ops = op->next;
            op->_gen = 0;
        }
    }
}

int kl_async_cancel(KlHttpServer *s, KlAsyncToken token) {
    if (!s) return -1;
    ASYNC_ASSERT_EXEC_OWNER(s);
    return async_cancel_close(s, async_lookup(s, token));
}

KlHttpConn *kl_async_conn(const KlHttpServer *s, KlAsyncToken token) {
    if (s) ASYNC_ASSERT_EXEC_OWNER(s);
    return async_lookup(s, token);
}

int kl_async_suspended(const KlHttpServer *s, const KlHttpConn *conn) {
    if (s) ASYNC_ASSERT_EXEC_OWNER(s);
    return s && conn && conn->async_op && conn->state == KL_HTTP_CONN_SUSPENDED &&
           async_pending_on(conn, conn->async_op);
}
