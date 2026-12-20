# Keel async operation lifecycle

Authoritative contract for `KlAsyncOp`, the primitive that suspends a connection
while a handler waits on out-of-band work (a thread-pool job, a timer, an async
resolve, a completion from another fd). Companion to `docs/contracts/streaming.md`
and `docs/operations/capability_matrix.md`; identical across the readiness and completion
axes (only the resume mechanism differs).

## States

A **suspension** is pending from `kl_async_suspend()` until exactly one **terminal**
transition retires it. There are exactly two terminals:

- **resume**: `kl_async_complete()` fires `on_resume`, re-arms the fd (readiness)
  or re-drives the completion send path, and advances the connection state
  machine. The success path.
- **cancel**: `kl_async_cancel()` fires `on_cancel` and closes the connection
  without a response. The abnormal-termination path. A connection the server itself tears down (it died,
  or the server is freed) has its suspension cancelled the same way, minus the close the
  server does anyway. A client hang-up and an unresolved deadline cancel it as well.

Either terminal may be reached from inside a callback that is already driving the
connection (the handler that suspended it, a body reader's `on_data`, another op's
`on_resume`): a completion then sends the response once that callback returns, a
cancel closes the connection then, so it is driven and released once.

`on_deadline` is **not** a terminal; it is a *trigger*. When `deadline_ms` is
reached the loop fires `on_deadline` once. It may complete the suspension (deadline-as-success, e.g.
a sleep), cancel it (deadline-as-failure, e.g. an HTTP timeout), or set a new, future `deadline_ms`
to keep waiting. If it does none of these (a re-arm to now or earlier counts as none), or is NULL,
the sweep cancels that suspension when the callback returns. This split lets one mechanism serve opposite semantics (see the `KlAsyncOp` doc in
`async.h`).

## Identity

Each successful `kl_async_suspend()` issues a `KlAsyncToken`: the server, the connection's pool slot,
and a per-server 64-bit generation. The generation is 0 for no suspension. It starts at 1 after
`kl_http_server_init()`, increases by one per suspension, and skips 0 should it ever wrap. The
connection slot records the generation of its pending suspension. A terminal call names a
suspension by its token, and KEEL accepts it only if that slot's pending suspension has that
generation. The check reads only KEEL-owned state (the server and its pool), never the caller's op.

The caller copies the token into the state of the work it starts (a thread-pool job, a timer's
context) and presents that copy when the work finishes. A token re-read later from storage that a
newer suspension has overwritten names the newer suspension, so the copy must be per work item.

## Guarantees (exactly one terminal result)

1. **At most one terminal callback per suspension.** `on_resume` XOR `on_cancel` fires, never
   both, never twice. `kl_async_complete()` and `kl_async_cancel()` return -1 and change nothing
   for a token whose suspension is not pending: already resumed or cancelled, a stale token from
   an earlier suspension of the same op, another server's token, or a zero token.
2. **A stale terminal cannot affect a later suspension.** A reused op and a reused connection slot
   both get new generations, so an earlier suspension's late complete or cancel is rejected.
3. **Validation never reads op storage.** A rejected call does not touch the op, so it is harmless
   after the caller freed or reused it. Op storage may be freed after its terminal callback, and
   stale tokens are then rejected; the `KlHttpServer` struct itself must outlive every `kl_async_*`
   call made with it. A token presented after `kl_http_server_free()` is rejected only while the
   server storage is still allocated and has not been initialised again. Tokens may contain padding:
   compare their `server`, `slot` and `gen` fields, never their bytes.
4. **A pending op cannot be suspended twice, nor a connection outside a request or outside a frame
   that drives it.**
   `kl_async_suspend()` refuses (-1, nothing changed) an op that is still pending, on this or any
   connection or server, a connection that is not the server's, and a connection that is not handling
   a request. Only `PROCESSING` (the handler's frame) is accepted, and `READING_BODY` only on a
   streaming route (a body reader's `on_data` or a body-awaiting resume). Only the streaming body paths
   look for a suspension after `on_data`. On a plain route the body reader's `on_data` and
   `on_complete` and the post-body middleware must not suspend: the request is answered after them,
   and the op's later complete used to answer the connection's next request too. Pre-body middleware
   (`READING`) is refused as well; it never worked. A released slot used to be accepted, and its next
   acquire dropped the suspension without a terminal.
   The state is not enough: the innermost frame on the calling thread must also drive that same
   connection (its handler, a streaming route's `on_data`, an op's `on_resume`, or a thread one of
   them handed its execution context to with `kl_http_server_exec_transfer_in`, which carries the
   frame); a frame of another connection, of this server or another, does not count, even one
   running on top of a frame of this connection (the `on_resume` of another connection's op that
   this connection's handler completes inline). This is the authority the request writers need too
   (`async.h`, "Three authorities"). A timer, a watcher, a thread pool's `done_fn`, `on_deadline`, an `on_cancel`, or a
   frame of another connection is refused, even while the connection waits for its body. The one
   exception is `kl_http_server_free`'s cancel pass: an `on_cancel` it runs (and what that runs) may
   suspend a connection that is handling a request without a frame of it, and the same pass cancels
   that suspension exactly once; every other refusal still applies there. The free's later
   session-end callbacks (a WebSocket's `on_close`, an HTTP/2 stream's close notification) are
   refused: every connection is marked closing (`comp_closing`) before the first of them runs.
   A body that ended in an error changes which callers can reach this: a body cut short by the
   transport has its connection committed out of request handling before its reader's `on_error`
   runs, so the state rule refuses a suspension from it (-1, no `on_cancel`); a body refused as it
   is read leaves the request in its body phase, and on a streaming route its `on_error` may
   suspend to prepare the answer, while `kl_http_request_await_body` stays refused for the rest of
   the request (body processing has ended; the request has not).
5. **`on_deadline` fires at most once per deadline**, and an expired deadline that is neither
   resolved nor re-armed cancels its suspension; a suspension with no deadline, or one re-armed
   indefinitely, is unbounded by application choice. A re-arm to now or earlier, judged on the clock
   read after the callback returns, counts as not re-armed (it would otherwise fire on every loop
   tick). The sweep judges "unresolved" by the suspension's generation
   on its slot after the callback. A callback that completed and started a new suspension on the same
   connection (a handler that sleeps and then awaits more work) is left alone, and nothing reads the
   op unless that check shows its own suspension still pending.
6. **No silent loss.** `kl_http_server_free()` cancels every still-pending suspension, so `on_cancel`
   runs and the caller's async context is always cleaned up. This guarantee is specific to `KlAsyncOp`,
   which the server cancels explicitly **before** it frees its own loop, as it does the WebSocket
   `on_close` and the HTTP/2 stream close notifications (what those callbacks may do there is listed
   on `kl_http_server_free` in `http_server.h`; a suspension started from one of them is refused).
   A suspension an `on_cancel` starts there, on another connection still handling a request, is
   cancelled by the same pass, so it too ends before the loop is freed. Freeing an event loop by itself delivers no callbacks to anything still attached (see
   `kl_event_ctx_free` in `event_ctx.h`).
7. **A connection that dies cancels its suspension.** When a suspended connection is released because
   it died (on a completion loop, a send posted while it was suspended, such as a stream chunk, failed
   because the client went), its suspension is cancelled then: `on_cancel` runs from inside the loop's
   I/O processing, and a later `kl_async_complete()` returns -1. Work the caller started may still be
   outstanding at that point: `on_cancel` must not free what that work will still touch (the work's
   own token copy is safe to present).
8. **A client hang-up cancels its suspension** (`KlHttpServerConfig.suspended_hangup`, 3.5.0). While
   suspended, the connection is watched for its client's FIN or a reset without reading it (a
   pipelined request or unread body stays put). Under the default `KL_HTTP_SUSPEND_HANGUP_CANCEL` a FIN
   or a reset cancels the suspension exactly as `kl_async_cancel` does: `on_cancel` once, from the
   loop's I/O processing (or the hang-up sweep's timer), the connection closed, nothing written.
   `KL_HTTP_SUSPEND_HANGUP_RESET_ONLY` keeps a half-closed client's suspension (only a reset cancels;
   after the FIN nothing more is watched), and `KL_HTTP_SUSPEND_HANGUP_OFF` watches nothing. Detection
   is prompt on a loop with `KL_EVENT_CAP_HANGUP`, even behind unread bytes. Elsewhere it is **best
   effort**: a once-a-second peek cannot see a FIN or reset behind unread bytes. Only a deadline
   guarantees that such a connection is eventually released. See
   `docs/architecture/suspended_hangup_detection.md`; the whole rule is three pure functions in
   `async.c` (`kl_internal_async_hup_observation`, `kl_internal_async_hup_on_report`, `kl_internal_async_hup_on_probe`).

## Op storage (separate from identity)

The op is zero-initialised before its first suspension; its internal fields (`next`, `_gen`) are
KEEL's from then on. It must stay valid from `kl_async_suspend()` until its terminal callback is
entered. From then on KEEL does not touch it again for that suspension, so `on_resume` / `on_cancel`
may free it or reuse it (`kl_async_suspend()` from `on_resume` is supported). Any number of
suspensions may use the same storage, one at a time.

## Threading

Every `kl_async_*` call (`kl_async_suspend`, `kl_async_complete`, `kl_async_cancel`, and the
queries `kl_async_conn` and `kl_async_suspended`) requires the **server loop's execution context**.
They take no lock. The caller is either:
- the thread running `kl_http_server_run`: a watcher, a timer, the thread pool's `done_fn` (which
  runs on the loop thread), or an op callback; or
- a thread that thread has handed control to through a synchronizing primitive (a mutex and
  condition variable, say), while the loop thread is blocked until control returns.

The hand-off is annotated with `kl_http_server_exec_transfer_in()` on the receiving thread and
`kl_http_server_exec_transfer_out()` (with the value `transfer_in` returned) before it gives control
back. Hand-offs nest and end in reverse order. The annotations do not synchronize anything: the
caller's primitive provides the exclusion and the happens-before in both directions. A worker thread
that has not been handed control never calls them. It signals the loop instead (`KlWakeup`, the
thread pool's done queue).

The annotations also carry **frame authority**, in every build. `transfer_in` installs on the
receiving thread the innermost frame the server's loop thread is blocked in, so `kl_async_suspend`,
`kl_http_request_send_response` and `kl_http_request_await_body` act there as in that frame.
`transfer_out` restores the receiving thread's own frame. A hand-off thread that does not call
`transfer_in` is in no frame, and those three calls return -1 there. A hand-off from a server that
is in no frame (from a timer, say) installs no frame, so the receiving thread is in no frame either.

Balancing the annotations is the caller's obligation: every `transfer_in` is matched by exactly one
`transfer_out`, on the same thread, with the value that `transfer_in` returned, and nested hand-offs
end in reverse order. `transfer_out` makes one cheap check: that the thread is still in the frame its
`transfer_in` installed.
- What the check closes: hand-offs ended out of order, and an inner `transfer_in` on the same thread
  left unmatched. The thread is left in no frame, or in its own earlier frame (when both hand-offs
  came from the thread's own server); never in a stale one (restoring each saved frame in that order
  would leave the first server's frame installed after both hand-offs ended). In no frame, the
  three calls return -1 until the thread enters a frame of its own. This holds when either hand-off
  installed no frame too: `transfer_in` then installs a value that is no connection rather than
  NULL, so the check can tell it from a frame the check cleared. Every ordering of two nested
  hand-offs (from a server in a frame, from one in no frame, from the thread's own server, or from
  the same server twice; the thread first in no frame or in its own) is tested.
- What it cannot close, and stays the caller's obligation:
  - a `transfer_out` that is never called: the thread keeps the installed frame and can act in it
    until it calls one. No check inside `transfer_out` can see a call that is not made. (A
    `KEEL_DEBUG` build asserts at the loop's next tick, while the run is in progress, that a
    hand-off is still in effect; a release build has no such check.)
  - a `transfer_out` called on a thread other than the receiving one, or with a value another
    thread's `transfer_in` returned: the frame is per thread, and only the calling thread's value is
    compared;
  - a hand-off that is not synchronized, or after which the loop thread does not stay blocked.
- Nothing is synchronized and nothing is recovered: the check only declines to restore.

Outside `kl_http_server_run` there is no loop owner and the owner checks below do not apply. This
covers a callback reached from `kl_http_server_free`, from `kl_thread_pool_free` after the run
returned, or on a server driven by hand. The frame authority is still installed and restored there.
A response completed in such a callback is not guaranteed to reach the client. Once
`kl_http_server_run` has returned, no further event-loop progress is guaranteed. Some backends may
initiate or perform writes synchronously, but subsequent completion handling, connection reuse,
drain and close processing are not guaranteed. An embedder requiring response delivery must
complete the response while the server loop is still being driven, for example during graceful
drain. This does not guarantee delivery to the peer.
An embedder that serves several servers from one hand-off thread annotates the hand-off for each
server whose loop handed control to it.

A build with `KEEL_DEBUG` defined (`make debug`) records the owner while the run loop is running.
It asserts four things:
- in every `kl_async_*` call, that the caller holds the context;
- that `transfer_out` comes from the thread that holds the context;
- that `transfer_out`'s saved owner has the depth just below the current hand-off (so hand-offs
  ended out of order, and unmatched releases, are caught);
- at the top of each loop tick, readiness and completion, that no hand-off is still in effect (the
  loop thread did not block).

The owner record is accessed atomically: the owner tag with relaxed ordering, the depth and the
bound flag through the existing (sequentially consistent) int helpers. It is diagnostic metadata
that does not establish ownership or happens-before, whatever the ordering of those accesses. In a
release build the owner checks compile out; the frame authority is carried in both builds, and the
functions and the struct layout are the same in both.

Not detectable:
- two hand-offs that overlap but happen to end in nested order;
- a saved owner that is wrong but carries the correct nesting depth;
- a previous owner that keeps running without calling `kl_async_*` or reaching a tick check;
- KEEL's own loop internals, which are not checked.

The owner record is a debug diagnostic. It is not an authentication mechanism and not a
synchronization primitive, and neither is the frame authority the annotations carry.

## Omitting the token

`kl_async_suspend()` takes a NULL token only for a suspension that needs no token-based resolution:
one that ends by a cancel KEEL makes itself (a hang-up, the connection dying, server teardown, or a
deadline left unresolved). A suspension that is to resume successfully must keep its token in the
caller's context, a deadline-driven sleep included: its `on_deadline` completes with that token. There
is no way to get a token from the op.

## Tests

`tests/protocols/http/test_http_async.c` covers the guarantees directly. The `async_identity` cases
cover the following:
- a stale complete and a stale cancel after op and slot reuse;
- duplicate terminals;
- zero, foreign and out-of-range tokens;
- tokens after teardown;
- the generation's start and its wrap;
- the refusal of a pending op;
- resuspension from `on_resume` and `on_cancel`;
- a real-server case where a thread-pool job outlives a deadline-driven resume on a keep-alive
  connection whose next request reuses the op;
- (`async_exec`) a synchronized cross-thread hand-off on a real server, nested, with the owner
  restored, plus the `KEEL_DEBUG` death tests: a thread without the context in each call, an owner not
  restored, a release by a non-owner, hand-offs out of order, a made-up saved owner with the wrong depth, a loop tick
  while handed off; a transfer outside a run still carries the frame
  (`the_transfer_carries_the_frame_outside_a_run`), and balanced transfers restore it, round after
  round, from an empty context and across two servers, while hand-offs ended out of order leave no
  frame (`balanced_transfers_restore_the_frame_every_time`), and every ordering of two nested
  transfers ends in the right frame, in none, or in the thread's own earlier frame, never in a stale
  one
  (`every_ordering_of_two_nested_transfers_ends_in_the_right_frame_or_none`);
- a plain route's body reader that tries to suspend in `on_data`, on a keep-alive connection: refused,
  one response per request;
- (`async_deadline`) a deadline-driven sleep that resumes with its kept token, and a suspension without
  a token that ends by the deadline's cancel.

The `async_deadline` cases cover these:
- an unresolved and a NULL `on_deadline`;
- a re-armed deadline;
- callbacks that free the op;
- a resume that starts a new suspension.

`tests/protocols/http/test_http_suspend_hangup.c` covers guarantee 8 per policy and per backend
(including the sweep). Its `suspend_hangup_rule` cases drive every policy x observation x report
combination through a fake event provider and a fake socket provider, against the rule stated in the
test. `tests/test_event_hangup.c` covers the event-layer guarantee the rule rests on. The model is
`verification/tla/async_op/` (TLC). The completion-axis resume path is exercised by
`smoke-pollcomp-async` and the io_uring `/astream` case.
