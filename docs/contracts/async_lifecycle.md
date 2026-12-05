# Keel async operation lifecycle (Phase 4)

Authoritative contract for `KlAsyncOp`, the primitive that suspends a connection
while a handler waits on out-of-band work (a thread-pool job, a timer, an async
resolve, a completion from another fd). Companion to `docs/contracts/streaming.md`
and `docs/operations/capability_matrix.md`; identical across the readiness and completion
axes (only the resume mechanism differs).

## States

An op is **pending** from `kl_async_suspend()` until exactly one **terminal**
transition retires it. There are exactly two terminals:

- **resume**: `kl_async_complete()` fires `on_resume`, re-arms the fd (readiness)
  or re-drives the completion send path, and advances the connection state
  machine. The success path.
- **cancel**: `kl_async_cancel()` fires `on_cancel` and closes the connection
  without a response. The abnormal-termination path. A connection the server itself tears down (it died,
  or the server is freed) has its op cancelled the same way, minus the close the
  server does anyway.

Either terminal may be reached from inside a callback that is already driving the
connection (the handler that suspended it, a body reader's `on_data`, another op's
`on_resume`): a completion then sends the response once that callback returns, a
cancel closes the connection then, so it is driven and released once.

`on_deadline` is **not** a terminal; it is a *trigger*. When `deadline_ms` is
reached the loop fires `on_deadline` exactly once; that callback must resolve the
op by calling either `kl_async_complete()` (deadline-as-success, e.g. a sleep) or
`kl_async_cancel()` (deadline-as-failure, e.g. an HTTP timeout). This split lets
one mechanism serve opposite semantics (see the `KlAsyncOp` doc in `async.h`).

## Guarantees (exactly one terminal result)

1. **At most one terminal callback.** `on_resume` XOR `on_cancel` fires, never
   both, never twice. Enforced by an internal `_terminal` flag flipped by the
   shared `async_retire()` helper; `kl_async_complete()` and `kl_async_cancel()`
   both no-op on an already-retired op.
2. **`on_deadline` fires at most once.** The deadline sweeps clear `deadline_ms`
   before invoking it, so a callback that fails to retire the op cannot cause a
   re-fire on the next tick.
3. **A cancel racing a completion is safe.** Whichever runs first retires the op;
   the other is a no-op. No double release, no use-after-free, no callback after
   the owner has torn down.
4. **No silent loss.** `kl_http_server_free()` cancels every still-pending op
   (`kl_async_cancel` on each), so `on_cancel` runs and the caller's async
   context is always cleaned up. This guarantee is specific to `KlAsyncOp`, which the server
   cancels explicitly **before** it frees its own loop. Freeing an event loop by itself delivers no
   callbacks to anything still attached (see `kl_event_ctx_free` in `event_ctx.h`).
5. **A connection that dies cancels its op.** When a suspended connection is released because it
   died (on a completion loop, a send posted while it was suspended, such as a stream chunk, failed
   because the client went), its op is cancelled then: `on_cancel` runs from inside the loop's I/O
   processing, and a later `kl_async_complete()` is a no-op. Work the caller started for the op (a
   thread-pool job, a timer) may still be outstanding at that point, so `on_cancel` marks the
   caller's context dead and frees it only once that work has finished; it does not write to the
   response.
6. **A client hang-up cancels its op** (`KlHttpServerConfig.suspended_hangup`, 3.5.0). While
   suspended, the connection is watched for its client's FIN or a reset without reading it (a
   pipelined request or unread body stays put). Under the default `KL_HTTP_SUSPEND_HANGUP_CANCEL` a FIN
   or a reset cancels the op exactly as `kl_async_cancel` does: `on_cancel` once, from the loop's I/O
   processing (or the hang-up sweep's timer), the connection closed, nothing written.
   `KL_HTTP_SUSPEND_HANGUP_RESET_ONLY` keeps a half-closed client's op (only a reset cancels; after
   the FIN nothing more is watched), and `KL_HTTP_SUSPEND_HANGUP_OFF` watches nothing. Detection is
   prompt on a loop with `KL_EVENT_CAP_HANGUP`, even behind unread bytes. Elsewhere it is **best
   effort**: a once-a-second peek cannot see a FIN or reset behind unread bytes, and since
   `deadline_ms` is optional, only a deadline whose `on_deadline` actually ends the op guarantees
   that such a connection is eventually released. See
   `docs/architecture/suspended_hangup_detection.md`.
7. **Op reuse.** `kl_async_suspend()` re-arms the op (clears `_terminal`), so the
   same `KlAsyncOp` struct may back a fresh suspension after a prior terminal
   (e.g. a handler that yields repeatedly).

## Who may suspend

`kl_async_suspend()` is accepted only when the innermost frame on the stack drives the connection it
suspends, the same authority `kl_http_request_send_response` / `kl_http_request_await_body` need:
the route handler, a body reader's callback for the request being handled, an op's `on_resume`, or a
thread one of them hands its execution to while it waits. Anywhere else (a timer, a watcher, a thread
pool's `done_fn`, `on_deadline`, `on_cancel`, a frame of another connection of the same server,
including one entered on top of a frame of this connection, such as the `on_resume` of another
connection's op that this connection's handler completes inline) it returns -1 and changes nothing;
a frame of another server's connection entered on top of one of this connection's frames is not
detected (it takes a completion on another server's loop thread, which the threading rules of
`docs/contracts/async_lifecycle.md` do not allow, and a connection pointer kept past its request).
The one exception is `kl_http_server_free()`: an `on_cancel` its cancel pass runs
may suspend another connection of the server, and the same pass cancels that suspension once. The
connection must also be handling a request (the handler, or on a streaming route a body callback or
a resume while the body is read: not between requests, sending, draining or closed, and not a plain
route's body callbacks), belong to the server, and the op must not be pending on this server already
(an op pending on another server is not detected; passing a pending op to any server remains a
caller error).

The pattern for an answer produced elsewhere: suspend in the handler (or the body callback that
decides to answer later), keep the op, and end it later from anywhere on the loop thread with
`kl_async_complete()` or `kl_async_cancel()`, which need no frame. Mark the work's context dead in
`on_cancel` (and in the reader's `on_error` / `destroy` where the request can end without the op)
and do not complete it after that. Up to 3.6.1, `kl_http_request_send_response`'s documentation
described suspending from the timer, watcher or `done_fn` itself and completing at once; 3.6.2
withdraws that pattern for security reasons (see `docs/migrations/3.6.1-to-3.6.2.md`).

## Threading

`kl_async_complete()` / `kl_async_cancel()` are **not** thread-safe; they
mutate the server's active-ops list. Call them only on the event-loop thread:
from a watcher callback, a timer callback, or the thread pool's `done_fn` (which
runs on the loop thread), never from a worker thread. See the thread-pool section
in `CLAUDE.md`.

## Tests

`tests/protocols/http/test_http_async.c` covers the guarantees directly: double `kl_async_complete`
fires `on_resume` once; `kl_async_cancel` is idempotent; cancel-after-complete
and complete-after-cancel are both no-ops; and a re-suspend after a terminal makes
the op pending again. `tests/protocols/http/test_http_suspend_hangup.c` covers guarantee 6 per policy
and per backend (including the sweep), and `tests/test_event_hangup.c` the event-layer guarantee
it rests on. The completion-axis resume path is exercised by
`smoke-pollcomp-async` and the io_uring `/astream` case.
