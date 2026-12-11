#ifndef KEEL_ASYNC_H
#define KEEL_ASYNC_H

#include <keel/event_ctx.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif


typedef struct KlHttpServer KlHttpServer;
typedef struct KlHttpConn KlHttpConn;

/* ── KlAsyncOp: connection suspension ────────────────────────────── */

typedef struct KlAsyncOp KlAsyncOp;

/**
 * @brief Callback for async operation lifecycle events.
 * @param op        The async operation.
 * @param user_data Opaque pointer from op->user_data.
 */
typedef void (*KlAsyncFn)(KlAsyncOp *op, void *user_data);

/**
 * @brief The identity of one suspension: returned by kl_async_suspend(), passed to
 * kl_async_complete() / kl_async_cancel().
 *
 * A small value type: copy it into whatever state the async work carries (a thread-pool job, a
 * timer's context) when the work is started, and present that copy when the work finishes. The
 * fields are KEEL's; do not build or change one. A zero-initialised token (KL_ASYNC_TOKEN_NONE)
 * names no suspension and is always rejected.
 *
 * **Identity.** Every successful kl_async_suspend() issues a token that no earlier suspension on
 * that server had, whatever op storage or connection it used: a per-server 64-bit generation,
 * starting at 1 after kl_http_server_init(), increased by one per suspension, never 0. At one
 * suspension per nanosecond it would take centuries to wrap; should it ever wrap, 0 is skipped.
 * The token also names its server and connection slot, so a token presented to another server is
 * rejected.
 *
 * **Validation never reads the op.** KEEL checks a token against state it owns (the connection
 * slot), not against the caller's KlAsyncOp, so a stale token is rejected safely even after the op
 * storage it was issued for has been freed or reused.
 *
 * **Server lifetime.** Op storage may be freed after its terminal callback, and stale tokens are then
 * rejected; the KlHttpServer struct itself must outlive every kl_async_* call made with it. A token
 * presented after kl_http_server_free() is rejected only while the server storage is still allocated
 * and has not been initialised again.
 *
 * **Comparing tokens.** The struct may contain padding: never compare tokens with memcmp. Two tokens
 * name the same suspension when their server, slot and gen fields are equal.
 */
typedef struct KlAsyncToken {
    const struct KlHttpServer *server;   /**< issuing server (internal) */
    uint64_t gen;                        /**< suspension generation, 0 = none (internal) */
    uint32_t slot;                       /**< connection slot (internal) */
} KlAsyncToken;

/** A token that names no suspension (C; in C++ a value-initialised KlAsyncToken{}). */
#ifndef __cplusplus
#define KL_ASYNC_TOKEN_NONE ((KlAsyncToken){ NULL, 0, 0 })
#endif

/**
 * @brief The caller-owned description of an async operation that suspends a connection.
 *
 * Three separate callbacks because deadline semantics differ per operation:
 * - Sleep:  on_deadline = success (timer fired): it completes with the suspension's token, which the
 *           caller keeps in its own context (there is no way to get it from the op)
 * - HTTP:   on_deadline = error (timeout)
 * - Gather: on_deadline = cancel remaining sub-ops, return partial results
 *
 * **Exactly-one-terminal contract.** A suspension is *pending* from kl_async_suspend() until
 * exactly one terminal transition retires it:
 *   - resume:  kl_async_complete() (fires on_resume), or
 *   - cancel:  kl_async_cancel(), a client hang-up, the connection dying, an unresolved deadline,
 *              or kl_http_server_free() (fires on_cancel).
 * A terminal call with a token whose suspension is no longer pending (already resumed or
 * cancelled, a stale token from an earlier suspension of the same op, another server's token, a
 * zero token) is rejected: it returns -1 and changes nothing.
 *
 * **Deadline.** When deadline_ms (absolute, kl_monotonic_ms(); 0 = none) passes, on_deadline fires
 * once (NULL is allowed). It may complete or cancel the suspension with its token, or set a new,
 * future deadline_ms to keep waiting. If on return the same suspension is still pending and no
 * future deadline is set (none, or one already expired), KEEL cancels it (on_cancel, connection
 * closed): an expired deadline that is neither resolved nor re-armed cancels its suspension; a
 * suspension with no deadline, or one re-armed indefinitely, is unbounded by application choice.
 * A suspended connection is exempt from idle timeouts, so a deadline is the only bound on work that
 * may never finish.
 *
 * **The op owns the request while pending.** No other call advances the request's lifecycle while a
 * suspension of its connection is pending: kl_http_request_await_body and
 * kl_http_request_send_response are refused (they return -1 and change nothing), and kl_http_request_pause_body /
 * kl_http_request_resume_body only record the flag, with no I/O on the connection (the body is not
 * read). A response may still be built on kl_http_conn_response() (a done_fn does that before it
 * completes). kl_async_complete() returns the connection to its handler state before on_resume, so
 * on_resume may await the body or send, and the recorded pause applies there. Each guarantee above
 * (no early end, exactly one terminal callback, a resume that runs and is answered) relies on this.
 * A suspension from a body reader's on_data takes hold at once: body input already read with that
 * chunk (the later chunks of a chunked body, its terminal chunk) is not delivered (no on_data, no
 * on_complete) while the suspension is pending; it is kept, in order, and fed to the reader first
 * when on_resume awaits the body. So is the end of the body: an on_complete it would bring is held
 * until then (http_body_reader.h, "Callback order"), and dropped if the suspension is cancelled.
 * An on_data that suspends and also returns -1 refuses the body in that same call: the reader gets
 * its one on_error then, as a notification, and the suspension stands. The op's terminal callback
 * is still on_resume or on_cancel, and its storage must stay valid until then; on_resume is the one
 * place to answer (kl_http_request_await_body is refused there, the body having ended in an error);
 * an op never completed is ended by its deadline, a hang-up or the server's free
 * (kl_http_server_free), with on_cancel.
 *
 * **Three authorities** (frame, token and storage; the storage rule below is the suspended HTTP/1.x
 * case, and the other out-of-frame authorities are listed after it). Advancing a request
 * (kl_http_request_send_response, kl_http_request_await_body) and suspending it (kl_async_suspend)
 * require that the innermost frame
 * on the calling thread drives that request's connection: its handler, a body reader's callback (for
 * a suspension: a streaming route's on_data, or a refused body's on_error; see kl_async_suspend), or
 * an op's on_resume, or a thread such a frame has handed its execution context to with
 * kl_http_server_exec_transfer_in (which carries the frame; without it the thread is in no frame).
 * Elsewhere (a timer, a watcher, a done_fn, on_deadline, on_cancel, a frame of another connection
 * of this server or another, including one entered on top of a frame of this connection, such as
 * the on_resume of another connection's op that this connection's handler completes inline) the
 * call returns -1 and changes nothing; to act from there, suspend in a frame and end the op with its
 * token. The
 * one exception is a suspension started by kl_http_server_free's terminal callbacks, which the same
 * free cancels (kl_async_suspend; http_server.h). A callback that runs nested inside a
 * frame of the connection (an on_cancel run by a kl_async_cancel that frame made) is inside it.
 * Ending an op (kl_async_complete, kl_async_cancel) needs only its current token and the loop's
 * execution context, never a frame; so do kl_http_request_pause_body / kl_http_request_resume_body.
 * A request's storage (the request, its headers, its response, kl_http_conn_response) may be used
 * inside such a frame. Outside one, a suspended HTTP/1.x request's storage may be used only through
 * the connection kl_async_conn(token) returns, and only while that token is still the pending
 * suspension's and the caller holds the loop's execution context. The pointer has no lifetime of its
 * own: it must be fetched again after anything that could end the suspension or give up the
 * execution context (a terminal call, a return to the loop, an exec_transfer_out), and must not be
 * kept. An HTTP/1.x request that is not suspended (one parked with kl_http_request_await_body
 * included) has no out-of-frame access beyond the narrow authorities below. The other out-of-frame
 * authorities are separate and narrow, each with its own end (docs/contracts/streaming.md,
 * "Lifetime"): an HTTP/2 stream's producer until the stream's close notification, an HTTP/1.x
 * response's on_drain callback during the call, and a kept request pointer for
 * kl_http_request_pause_body / kl_http_request_resume_body only. No other out-of-frame access
 * exists: an HTTP/2 stream's request, and its response unless begun as a stream, are used only in
 * its handler's frame; the HTTP/2 producer authority covers its begun response only.
 *
 * **Initialisation.** Zero-initialise an op before its first suspension (`= {0}`, a designated
 * initializer, calloc or memset), then set the public fields. The fields marked internal are KEEL's
 * from then on: never write them, and never re-initialise an op while a suspension of it is pending.
 *
 * **Storage lifetime (separate from identity).** The op must stay valid from kl_async_suspend()
 * until its terminal callback (on_resume or on_cancel) is entered: KEEL reads its callbacks,
 * user_data, deadline_ms and list link while it is pending. From the moment that callback is
 * entered KEEL never touches the op again for that suspension, so the callback may free it, reuse
 * it for a new suspension (kl_async_suspend() from on_resume, for example), or leave it to the
 * work's own cleanup. Work still outstanding then holds only its token, which is harmless.
 *
 * **Reuse.** The same op storage may back any number of suspensions, one at a time: a new
 * suspension needs the previous one retired (kl_async_suspend() refuses a pending op). Each one
 * gets a new token, and only the newest can resume or cancel it.
 */
struct KlAsyncOp {
    KlHttpConn *conn;          /**< Suspended connection (set by kl_async_suspend) */
    uint64_t deadline_ms;      /**< Absolute deadline (0 = no deadline) */
    KlAsyncFn on_resume;       /**< Called by kl_async_complete */
    KlAsyncFn on_deadline;     /**< Called when deadline_ms is reached (may be NULL) */
    KlAsyncFn on_cancel;       /**< Called when the suspension is cancelled (see below) */
    void *user_data;           /**< Opaque (e.g. HlAsyncCtx*) */
    struct KlAsyncOp *next;    /**< Internal: active ops list (server-owned) */
    uint64_t _gen;             /**< Internal: the pending suspension's generation, 0 when none */
};

/**
 * @brief Suspend a connection for an async operation.
 *
 * Sets the connection to KL_HTTP_CONN_SUSPENDED, removes the client FD from the event loop, and
 * adds the op to the server's active ops list. The connection is exempt from idle timeouts while
 * suspended.
 *
 * Refused (-1, nothing changed, *token untouched) when an argument is NULL, the connection does not
 * belong to @p s, @p op is still pending (on this or any other connection or server), or the
 * connection is not handling a request: it must be in the frame of the handler, of an op's on_resume
 * (kl_async_complete), or, on a streaming route only, of a body reader's on_data (or of the
 * on_error of a body refused as it is read; already suspended,
 * between requests, released or being closed are all refused). The frame is required, not only the
 * state, and the innermost frame must be one driving THIS connection, the same authority the request
 * writers need ("Three authorities" above); a frame of another connection (of this server or another) does
 * not count, even when it runs on top of a frame of this one. Refused, even while
 * the connection waits for the rest of its body: a call from a timer, a watcher, a thread-pool
 * done_fn other than through on_resume, an on_deadline, or an on_cancel outside kl_http_server_free;
 * and a call from the handler, on_data or on_resume of another connection. A body cut short by the
 * transport has its connection committed out of request handling before its reader's on_error
 * runs, so the state rule refuses a suspension there; the on_error of a body refused as it is read
 * (a frame, the request still in its body phase on a streaming route) may suspend, and the op's
 * on_resume answers, kl_http_request_await_body staying refused for that request
 * (http_body_reader.h). A thread the frame's thread has handed its execution context to (see
 * kl_async_cancel) is inside that frame. The one exception is
 * kl_http_server_free: its terminal callbacks (on_cancel, and what they run) may suspend a
 * connection that is handling a request without a frame of it, and the same free cancels that
 * suspension (http_server.h). Every other refusal still applies there.
 * On a plain (non-streaming) route the body reader's on_data and on_complete and the post-body
 * middleware must not suspend: the request is answered after them, so the suspension is refused. A
 * KlHttpConn pointer kept past its request names a slot that may already serve another client.
 *
 * @param s     Server instance.
 * @param conn  Connection to suspend.
 * @param op    Caller-owned async op (zero-initialised before first use; see KlAsyncOp).
 * @param token Receives this suspension's identity. May be NULL only for a suspension that needs
 *              no token-based resolution: one that ends by a cancel KEEL makes itself (a hang-up,
 *              the connection dying, server teardown, or a deadline that cancels it). A suspension
 *              that is to resume successfully, a deadline-driven sleep included, must keep its token
 *              in the caller's context for kl_async_complete. Store it before control can reach
 *              anything that completes the work.
 * @return 0 on success, -1 on failure.
 */
int  kl_async_suspend(KlHttpServer *s, KlHttpConn *conn, KlAsyncOp *op, KlAsyncToken *token);

/**
 * @brief Complete a pending suspension and resume the connection.
 *
 * Calls op->on_resume, re-registers the client FD in the event loop, and drives the connection
 * state machine forward (try immediate send, transition to SENDING/READING/CLOSED as appropriate).
 *
 * If on_resume suspends the connection again (with this op or another), the new suspension takes
 * effect and this function does nothing more after the on_resume call.
 *
 * May be called from inside the handler that suspended the connection (the work could not be
 * started, say), a body reader's on_data, or another op's on_resume: on_resume runs, and the
 * response is sent once that callback returns.
 *
 * Completing a suspension may invoke its resume callback within this call. Further request
 * dispatch and processing of body input awaiting the resumed request are deferred to a subsequent
 * server-loop iteration.
 *
 * Requires the server loop's execution context (see kl_async_cancel).
 *
 * @param s     Server instance.
 * @param token The suspension's token, from kl_async_suspend().
 * @return 0 if the suspension was pending and is now resumed; -1 (nothing done) for a token whose
 *         suspension is not pending: already resumed or cancelled, stale, foreign or zero.
 */
int  kl_async_complete(KlHttpServer *s, KlAsyncToken token);

/*
 * **When on_cancel runs.** From kl_async_cancel, from a deadline left unresolved by on_deadline,
 * from kl_http_server_free for every suspension still pending, and when the suspended connection
 * dies: on a completion loop a send posted meanwhile (a stream chunk) can fail because the client
 * went, and the connection is released and its suspension cancelled from inside the loop's I/O
 * processing. And, by default, when the client hangs up while the connection is suspended (a FIN or
 * a reset; see KlHttpServerConfig.suspended_hangup): from the loop's I/O processing or the hang-up
 * sweep's timer. Work the caller started for the op (a thread-pool job, a timer) may then still be
 * outstanding: on_cancel must not free what that work will still touch. The work's later
 * kl_async_complete() with its token is rejected, so it needs no dead mark for KEEL's sake; it needs
 * one only for its own state. on_cancel must not write to the connection's response: the connection
 * is being torn down.
 */

/**
 * @brief Cancel a pending suspension without resuming the connection.
 *
 * The abnormal-termination terminal: fires op->on_cancel (so the caller can free its async
 * context), removes the op from the active list, and closes the connection (no response is sent).
 * Called from inside the handler that suspended it, a body reader's on_data, or another op's
 * on_resume, the connection closes when that callback returns.
 *
 * **Execution context.** Every kl_async_* call (suspend, complete, cancel, and the queries
 * kl_async_conn and kl_async_suspended) needs the server loop's execution context: the caller is the
 * thread running kl_http_server_run (a watcher, a timer, the thread pool's done_fn, an op callback),
 * or a thread that thread has handed control to through a synchronizing primitive, annotated with
 * kl_http_server_exec_transfer_in/out (http_server.h), while the loop thread is blocked until control
 * returns. They take no lock. A build with KEEL_DEBUG defined asserts this while the run loop is
 * running; a release build compiles the check out.
 *
 * @param s     Server instance.
 * @param token The suspension's token.
 * @return 0 if the suspension was pending and is now cancelled; -1 (nothing done) otherwise.
 */
int  kl_async_cancel(KlHttpServer *s, KlAsyncToken token);

/**
 * @brief The connection of a still-pending suspension, or NULL.
 *
 * For work that finishes before it completes: a done_fn that builds the response on the
 * connection (kl_http_conn_response) first checks that its suspension is still the one pending,
 * because after a cancel the connection slot may already serve another client. Never NULL for a
 * token kl_async_complete() would accept. The pointer grants no lifetime: it is valid only while
 * the token is still pending and the caller keeps the execution context ("Three authorities" above).
 */
KlHttpConn *kl_async_conn(const KlHttpServer *s, KlAsyncToken token);   /* execution context: see kl_async_cancel */

/**
 * @brief 1 if @p conn is suspended (by any op) on @p s, else 0. Requires the loop's execution context.
 */
int  kl_async_suspended(const KlHttpServer *s, const KlHttpConn *conn);

#ifdef __cplusplus
}
#endif

#endif
