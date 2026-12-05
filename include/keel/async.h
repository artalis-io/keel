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
 * @brief An in-flight async operation that suspends a connection.
 *
 * Three separate callbacks because deadline semantics differ per operation:
 * - Sleep:  on_deadline = success (timer fired)
 * - HTTP:   on_deadline = error (timeout)
 * - Gather: on_deadline = cancel remaining sub-ops, return partial results
 *
 * **Exactly-one-terminal contract.** An op is *pending* from kl_async_suspend()
 * until exactly one terminal transition retires it:
 *   - resume:  kl_async_complete() (fires on_resume), or
 *   - cancel:  kl_async_cancel()   (fires on_cancel).
 * on_deadline is a *trigger*, not a terminal: the deadline callback must resolve
 * the op by calling kl_async_complete() (deadline-as-success, e.g. sleep) or
 * kl_async_cancel() (deadline-as-failure, e.g. HTTP timeout). It fires at most
 * once. All three entry points are idempotent (a second call on an
 * already-retired op is a no-op), so a cancel racing a completion (or a double
 * completion) can never double-fire a callback, double-release, or use-after-free.
 */
struct KlAsyncOp {
    KlHttpConn *conn;              /**< Suspended connection */
    uint64_t deadline_ms;      /**< Absolute deadline (0 = no deadline) */
    KlAsyncFn on_resume;       /**< Called by kl_async_complete */
    KlAsyncFn on_deadline;     /**< Called when deadline_ms reached */
    KlAsyncFn on_cancel;       /**< Called if connection dies while suspended (see below) */
    void *user_data;           /**< Opaque (e.g. HlAsyncCtx*) */
    struct KlAsyncOp *next;    /**< Active ops list (server-owned) */
    int _terminal;             /**< Internal: 1 once retired (do not set). */
};

/**
 * @brief Suspend a connection for an async operation.
 *
 * Sets conn->state to KL_HTTP_CONN_SUSPENDED, removes the client FD from
 * the event loop, and adds the op to the server's active ops list.
 * The connection is exempt from idle timeouts while suspended.
 *
 * Accepted only when the innermost frame on the stack drives @p conn (since 3.6.2), the
 * same authority kl_http_request_send_response and kl_http_request_await_body need:
 * its route handler, a body reader's callback for the request it is handling, an op's
 * on_resume (kl_async_complete), or a thread one of them hands its execution to while
 * it waits for that thread. Anywhere else (a timer, a watcher, a thread pool's done_fn,
 * on_deadline, an on_cancel, a body reader's destroy when the connection is released,
 * a frame of another connection of the same server, including one entered on top of a
 * frame of @p conn, such as the on_resume of another connection's op that @p conn's
 * handler completed) the call returns -1 and changes nothing. A frame of another
 * server's connection entered on top of one of @p conn's frames is not detected; that
 * takes a completion on another server's loop thread, which the threading rules
 * (docs/contracts/async_lifecycle.md, Threading) do not allow, and a connection pointer kept past its request. The one
 * exception is kl_http_server_free: while it cancels the suspended ops, an on_cancel it
 * runs may suspend another connection of @p s without a frame of it, and the same free
 * cancels that suspension (its on_cancel runs once).
 *
 * To answer later, suspend where the request is still being handled (the handler, or
 * the body callback that decides to answer later), keep the op and end it from
 * anywhere on the loop thread (a timer, a watcher, a done_fn) with kl_async_complete or
 * kl_async_cancel, which need no frame. Up to 3.6.1 the documentation of
 * kl_http_request_send_response also described suspending from such a place and
 * completing at once; 3.6.2 withdraws that pattern for security reasons: a connection
 * pointer kept past its request may name a slot that already serves another client.
 * Mark the work's context dead where the request ends without the op (its on_cancel,
 * the reader's on_error or destroy) and do not complete it then.
 *
 * A suspension from a body reader's on_data takes hold at once (since 3.6.2): body input
 * already read with that chunk (the later chunks of a chunked body, its terminal chunk) is
 * not delivered (no on_data, no on_complete) while the suspension is pending; it is kept,
 * in order, and fed to the reader first when on_resume awaits the body. So is the end of
 * the body: an on_complete it would bring is held until then (http_body_reader.h), runs
 * after on_resume returns, and is dropped if the suspension is cancelled. An on_data that
 * suspends and also returns -1 refuses the body in that same call: the reader gets its one
 * on_error then, as a notification, and the suspension stands. The op's terminal callback
 * is still on_resume or on_cancel, and its storage must stay valid until then; on_resume is
 * the one place to answer (kl_http_request_await_body does nothing there, the body having
 * ended in an error, and a resume that asks for it and builds no answer gets the refusal's
 * status); an op never completed is ended by its deadline, a hang-up or the server's free
 * (kl_http_server_free), with on_cancel.
 *
 * Also refused (-1, nothing changed), each since 3.6.2 unless noted: an argument is NULL
 * (as before); @p conn is not one of @p s's connections; @p conn is not handling a
 * request: only the handler's frame, or, on a streaming route, a body reader's callback
 * or an on_resume while the body is being read, qualify (already suspended, between
 * requests, sending, draining or closed are refused, and so are a plain route's body
 * callbacks and post-body middleware, which run before the request is answered on
 * their own); or @p op is still pending on @p s. An op pending on another server is not
 * detected: passing a pending op to any server remains a caller error.
 *
 * @param s    Server instance.
 * @param conn Connection to suspend.
 * @param op   Caller-owned async op (must remain valid until completion).
 * @return 0 on success, -1 if refused.
 */
int  kl_async_suspend(KlHttpServer *s, KlHttpConn *conn, KlAsyncOp *op);

/**
 * @brief Complete an async operation and resume the connection.
 *
 * Calls op->on_resume, re-registers the client FD in the event loop,
 * and drives the connection state machine forward (try immediate send,
 * transition to SENDING/READING/CLOSED as appropriate).
 *
 * If on_resume triggers another suspension (e.g. handler yields again),
 * the new suspension takes effect and this function is a no-op after
 * the on_resume call.
 *
 * May be called from inside the handler that suspended the connection (the work
 * could not be started, say), a body reader's on_data, or another op's on_resume:
 * on_resume runs, and the response is sent once that callback returns.
 *
 * @param s  Server instance.
 * @param op Async op to complete (removed from active list).
 */
void kl_async_complete(KlHttpServer *s, KlAsyncOp *op);

/*
 * **When on_cancel runs.** From kl_async_cancel (a deadline the caller fails, say), from
 * kl_http_server_free for every op still pending, and when the suspended connection dies: on a
 * completion loop a send posted meanwhile (a stream chunk) can fail because the client went, and
 * the connection is released and its op cancelled from inside the loop's I/O processing. And, by
 * default, when the client hangs up while the connection is suspended (a FIN or a reset; see
 * KlHttpServerConfig.suspended_hangup): from the loop's I/O processing or the hang-up sweep's timer. Work the
 * caller started for the op (a thread-pool job, a timer) may then still be outstanding: on_cancel
 * must not free what that work will still touch. Mark the context dead and free it once the work
 * has finished (its done_fn sees the mark and does not complete the op). on_cancel must not write
 * to the connection's response: the connection is being torn down. Nor can it suspend a
 * connection (kl_async_suspend refuses it: an on_cancel drives no connection), except while
 * kl_http_server_free cancels the suspended ops.
 */

/**
 * @brief Cancel an async operation without resuming the connection.
 *
 * The abnormal-termination terminal: fires op->on_cancel (so the caller can free
 * its async context), removes the op from the active list, clears the
 * connection's async_op, and closes the connection (no response is sent). Called
 * from inside the handler that suspended it, a body reader's on_data, or another
 * op's on_resume, the connection closes when that callback returns. Idempotent: a
 * no-op if the op was already retired by kl_async_complete() or a prior cancel.
 *
 * Use for deadline-as-failure (HTTP timeout) and connection-death paths.
 *
 * @param s  Server instance.
 * @param op Async op to cancel.
 */
void kl_async_cancel(KlHttpServer *s, KlAsyncOp *op);

#ifdef __cplusplus
}
#endif

#endif
