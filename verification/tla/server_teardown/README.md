# server_teardown: stop, drain and kl_http_server_free

`ServerTeardown.tla` models the end of a server's life on both event models: readiness
(`Model = "R"`) and completion (`Model = "C"`). The spec's `Models:` block and action map tie each
action to its source symbol. It covers:
- `kl_http_server_stop`: a plain stop, and the drain's claim and publish
  (`kl_internal_http_server_stop_claim`, `kl_internal_http_server_stop_publish`, `stop_requested`);
- the run: its startup store and re-read of `stop_requested` (`server_run`), the loop, and
  `kl_internal_http_server_drain_progress` at the end of each tick;
- with `Commit` other than `"off"`, each HTTP/2 stream's response commit over its response lifetimes
  (see [HTTP/2 stream response commit](#http2-stream-response-commit));
- with `Alog` other than `"off"`, the access log of each HTTP/1.1 slot's committed response (see
  [HTTP/1.1 access log](#http11-access-log));
- `kl_http_server_free`, step by step:
  1. `accept_alive = 0`;
  2. `kl_internal_async_cancel_all`, with one `on_cancel` per step, until the list is empty;
  3. on a completion loop, the accept quiesce (`kl_internal_http_comp_quiesce_accepts`), while an accept is
     still posted: `kl_internal_comp_drain` reaps raw completions, a `KL_COMP_ACCEPT` goes to the listener,
     and every other kind is dropped undispatched;
  4. `kl_internal_http_conn_pool_end_sessions`: every slot is marked `comp_closing` first, then per slot
     `kl_internal_ws_server_cleanup` and `kl_http2_server_cleanup` (`h2_streams_release_all` seals, notifies,
     destroys);
  5. the stop wakeup closes;
  6. `kl_event_ctx_free`;
  7. `kl_internal_http_conn_pool_free`, including its own `end_sessions` call.

Each terminal callback then takes one step (`CbBody`). It may do nothing, arm a timer or watcher, try
`kl_async_suspend` on an HTTP/1.1 connection still reading a streamed body, or write to an HTTP/2
stream (queued). On a completion loop it may also write to another connection (post a send). No act
begins a stream; for a close notification and another stream of its connection that is what the code
enforces, since the release seals every stream of the connection first ("Not modelled"). The two
callback windows differ, as the `kl_http_server_free` header says:
- **`on_cancel`** runs before any slot is marked closing. A suspend of another connection that is
  handling a request is accepted, and the same `kl_internal_async_cancel_all` cancels it. No frame of that
  connection is on the stack (`dispatch_depth` 0), which `kl_async_suspend` refuses everywhere else;
  the free sets `s->freeing` before its cancel pass, and while it is set that one check is waived
  (`Freeing`; every state refusal still applies). An `on_cancel` that completes another pending
  suspension also runs that suspension's `on_resume` in its own connection's frame
  (`kl_async_complete`), which may suspend its own connection again: accepted, and the same pass
  cancels it (`resusp`, witness `ResuspendInFree`). `kl_async_complete` or `kl_async_cancel`
  of another pending suspension is accepted, and its own `on_resume` or `on_cancel` runs next. A
  completion send is posted, and the context free later reclaims it undelivered.
- **The session-end callbacks** (`on_close`, stream close) run once every slot is closing: a suspend
  and a posted send are refused.

**The drain deadline bounds `kl_http_server_run`, not each connection.** When the deadline passes, or
a second stop arrives, the run returns. The connections and suspensions still open are released only
by `kl_http_server_free`. The model checks that the run stops at the deadline (`RunStopsAtDeadline`)
and that every stop ends the run (`StopEndsRun`). It does **not** assert that connections end at the
deadline, and `MC_Witness_OpenAtReturn` shows the run returning with one still open.

## Properties

| Property | Kind | Meaning | Broken by |
| --- | --- | --- | --- |
| `TerminalAtMostOnce` | invariant | per connection: WebSocket `on_close` at most once, each stream's close notification at most once, the async op's `on_resume` / `on_cancel` at most once | `WsIgnoresCloseReceived`, `SessionNotCleared` |
| `TerminalsComplete` | invariant | once the free is done, every WebSocket heard `on_close`, every streamed response its close, every suspension its resume or cancel | `SkipClosing` |
| `CallbacksWhileLoopAlive` | invariant | every terminal callback, anything it arms, and the quiesce run while the event context is alive | `SessionsAfterCtxFree` |
| `NothingDeliveredInFree` | invariant | once the free began, no timer, watcher or connection completion is dispatched; the quiesce dispatches only accepts | `QuiesceLiveTick` |
| `NoSuspensionOutlivesCancel` | invariant | after `kl_internal_async_cancel_all`, no suspension is pending, including every one a callback started during the free (a later one would never hear `on_cancel`) | `CancelSinglePass`, `NoClosingMarkFirst` |
| `NoBufferUnderPostedOp` | invariant | the pool's buffers are never freed while a completion loop still has an operation posted on them | `PoolBeforeCtx` |
| `SiblingWriteRefused` | invariant | a producer told its stream closed finds every sibling stream of its connection sealed: a write there is refused, not queued | `NoSealFirst` |
| `StopWakeupOpenInCallbacks` | invariant | while a terminal callback runs, the stop wakeup (which `kl_http_server_stop` signals) is still open | `WakeFirst` |
| `DeadlineOneWriter` | invariant | the drain deadline is written once | `StopNoClaim` |
| `RunStopsAtDeadline` | invariant | once the drain deadline passed, the loop starts no further tick: the run returns | `DeadlineIgnored` |
| `DrainWaitsForClosing` | invariant | a drain that ends before its deadline, and not by a second stop, leaves no slot with a release in progress (ops posted) | `ActiveOpenOnly` |
| `TeardownSuspendAdmitted` | invariant | an `on_cancel` that suspends another connection handling a request is accepted (the documented teardown contract), though no frame of it is on the stack | `FreeingAfterCancel` |
| `StopEndsRun` | temporal | every stop ends the run (a drain by its deadline at the latest), whether or not any connection ends | `NoStartupRecheck` |
| `ConfigFrozen` | invariant | an HTTP/2 stream's response configuration is immutable once committed | `CommitNoGate` |
| `CommitMonotone` | invariant | a stream response's commit is monotonic within its lifetime: a failure, a reset, the release and the free keep it | `CommitFailUnmark` |
| `OwnershipKept` | invariant | a setter refused on a committed stream response transfers and releases no descriptor | `CommitRelease`, `CommitTransfer` |
| `HandoffCommitted` | invariant | whatever is handed to the session (a sink begin, `h2_submit_response`: the answer, a 500 in its place, a 408) is committed when it is handed | `CommitNoMark` |
| `FailureFinal` | invariant | a stream lifetime that failed is never reported delivered (`h2_cb_on_stream_reset`'s `completed` needs no failure, no reset owed or submitted: see the guard-to-code table) | `CommitOkAfterFail` |
| `AccessLogOnce` | invariant | an HTTP/1.1 slot's committed response has at most one access log entry, across the driver's finish, the release's first and deferred last call, and the free | `AlogDouble` |
| `AccessLogCommitted` | invariant | only a committed response has an entry | none here: it holds by the guard (`Logs`); its control is `http1_reuse`'s `MC_Buggy_LogUncommitted_LogCommitted` |
| `AccessLogComplete` | invariant | once the free is done, every committed response has its entry, one still in flight at the free included | `AlogSkipFree` |
| `AccessLogRequestLive` | invariant | an entry the free writes reads the request while the slot buffers it points into are allocated (`CallbacksWhileLoopAlive` covers the event context) | `AlogAfterPool` |

**Suspensions started during the free, and why none escapes.** `kl_async_suspend` needs a frame
driving the connection (`kl_http_conn_in_driving_frame`: `dispatch_depth > 0`, the same authority as
the request writers) except while `s->freeing` is set, which
`kl_http_server_free` does before its cancel pass. So during the free a callback may start a
suspension two ways: an `on_cancel` suspends another connection handling a request (`susp`), or it
completes another pending suspension whose `on_resume` suspends its own connection again in its own
frame (`resusp`). `kl_internal_async_cancel_all` takes the head of the list until it is empty, and a new
suspension is linked at the head, so whichever slot it is on, the same pass cancels it next. A slot
the pass has cancelled stays suspended with no op: `kl_async_suspend` refuses it by state (`hph` is
"susp"), so no suspension can target a visited slot. The pass is bounded: each iteration leaves one
slot in that state for good (nothing runs the loop during the free), so it ends within the pool's
capacity, however the callbacks re-suspend. **Both claims rely on #566** (the request writers refuse
a SUSPENDED or CLOSED connection): without it, an `on_cancel` that calls
`kl_http_request_await_body` on its own cancelled slot (or a released one) moves it back to
READING_BODY, and with `freeing` set it can be suspended again, without bound (the native test
`async.an_on_cancel_cannot_revive_its_cancelled_slot_in_the_free`). The model does not have that
writer: its cancelled slot stays "susp", which is #566's behaviour. A resumed slot is different and
legitimate: its `on_resume` may await the body, leaving it READING_BODY at depth 0, and a later callback of the same free may suspend it; the complete arm
chooses "idle" or "body" for that. A PROCESSING slot at depth 0 is not modelled because none exists
during the free: `kl_async_complete` turns PROCESSING into SENDING or CLOSED before it returns. How
far `kl_async_complete` then drives a connection resumed inside the free, past its response, is not
modelled. `NoSuspensionOutlivesCancel` checks that every
suspension, including those started during the free, is cancelled before the pass ends
(`FCancelDone`); `MC_Buggy_CancelSinglePass` (one walk over the list as it was at the start) breaks
it. The closing mark (`NoClosingMarkFirst`) keeps the session-end callbacks from suspending: with
`freeing` set they get no frame check either, so the mark is what refuses them.

**Guard to code (suspensions during the free).**

| Spec guard | Code |
| --- | --- |
| `susp` arm: `Freeing(pc)` waives the frame check | `kl_async_suspend`: `if (!kl_http_conn_in_driving_frame(conn) && !s->freeing) return -1;` (async.c), the predicate (`dispatch_depth > 0`, http_conn_internal.h) the request writers' `request_handling_conn` reads too, which has no `freeing` exception; `s->freeing = 1` before `kl_internal_async_cancel_all` (`kl_http_server_free`, http_server_core.c) |
| `susp` arm: `hph[j] = "body"`, `~opPend[j]`, `~closing[j]` | `kl_async_suspend`'s state check (PROCESSING, or READING_BODY on a streaming route), `conn->async_op`, `comp_closing` |
| `susp` arm: a cancelled slot stays "susp" | `async_cancel_conn` leaves the connection SUSPENDED; that it cannot be moved back to READING_BODY is #566's request-writer refusal (`request_handling_conn`), an assumption here |
| complete arm: `hph'` in {"idle", "body"} | `kl_async_complete` sets PROCESSING; `on_resume` may call `kl_http_request_await_body` (READING_BODY), otherwise PROCESSING becomes SENDING or CLOSED |
| `resusp` arm: accepted whatever `Freeing` | `on_resume` runs with `dispatch_depth` 1 (`kl_async_complete`) |
| `FCancel` enabled on any pending slot until none is left | `kl_internal_async_cancel_all`: `while (s->async_ops)`, head first |

**What a Buggy config shows.** The harness checks each Buggy config against its named property only,
and requires a violation of exactly that one with the trace steps it names. Several regressions break
more than one property. The full matrix, every Buggy config against every invariant, is:
- `NoClosingMarkFirst` also breaks `TerminalsComplete`;
- `QuiesceLiveTick` also breaks `NoSuspensionOutlivesCancel` and `TerminalsComplete`;
- `CancelSinglePass` also breaks `TerminalsComplete`;
- `SessionNotCleared` also breaks `CallbacksWhileLoopAlive` (the second `on_close` runs in the pool
  free, after the context free);
- `SessionsAfterCtxFree` also breaks `StopWakeupOpenInCallbacks` (the wakeup closes before the
  callbacks in that order).

Each other Buggy config breaks only its named property; for the six `MC_Buggy_Commit*` configs that was
checked against every invariant of the spec (each control's constants, one TLC run per invariant).

## Configs

| Config | Expect | What it selects |
| --- | --- | --- |
| `MC_R`, `MC_C` | ok, every invariant | a WebSocket, an HTTP/1.1 and an HTTP/2 connection with two streamed responses |
| `MC_R_h1h1`, `MC_C_h1h1` | ok, every invariant | two HTTP/1.1 connections: an `on_cancel` suspends (admitted while `freeing` is set), completes (whose `on_resume` may suspend its own connection again), cancels or posts to the other one inside `kl_internal_async_cancel_all` |
| `MC_Stop` | ok, every invariant | two stoppers racing the run's startup, the drain and its deadline |
| `MC_Live_Drain`, `MC_Live_Plain`, `MC_Live_C` | ok, `StopEndsRun` | a drain, a plain stop (`drain_timeout_ms` 0), and a drain on a completion loop (a release in progress counts as active) |
| `MC_Buggy_SessionsAfterCtxFree` | `CallbacksWhileLoopAlive` | the order before #557: the sessions end inside the pool free, after `kl_event_ctx_free` |
| `MC_Buggy_WsIgnoresCloseReceived` | `TerminalAtMostOnce` | the WebSocket cleanup does not check `close_received`: a closed connection's deferred release, or the free, fires `on_close` again |
| `MC_Buggy_SessionNotCleared` | `TerminalAtMostOnce` | the cleanup leaves `c->ws` set: a later session-end pass fires `on_close` again |
| `MC_Buggy_SkipClosing` | `TerminalsComplete` | the session-end pass skips a completion slot whose release is in progress: its ops are reclaimed undispatched, so its `on_close` never fires |
| `MC_Buggy_QuiesceLiveTick` | `NothingDeliveredInFree` | the accept quiesce dispatches every completion kind it reaps (and fires timers), not only `KL_COMP_ACCEPT` |
| `MC_Buggy_NoClosingMarkFirst` | `NoSuspensionOutlivesCancel` | a slot is marked closing only as its own cleanup runs: an `on_close` suspends a later slot |
| `MC_Buggy_CancelSinglePass` | `NoSuspensionOutlivesCancel` | `kl_internal_async_cancel_all` walks the list once, as it was at the start: a suspension an `on_cancel` starts (`susp` or `resusp`) is never cancelled |
| `MC_Buggy_FreeingAfterCancel` | `TeardownSuspendAdmitted` | `freeing` is set only after the cancel pass: an `on_cancel` suspending another connection is refused |
| `MC_Buggy_PoolBeforeCtx` | `NoBufferUnderPostedOp` | the pool is freed before the event context reclaims the posted ops |
| `MC_Buggy_NoSealFirst` | `SiblingWriteRefused` | `h2_streams_release_all` seals each stream only as its own notification runs |
| `MC_Buggy_WakeFirst` | `StopWakeupOpenInCallbacks` | the stop wakeup is closed before the terminal callbacks |
| `MC_Buggy_StopNoClaim` | `DeadlineOneWriter` | no claim: every stop that does not see the drain established publishes it |
| `MC_Buggy_DeadlineIgnored` | `RunStopsAtDeadline` | the drain stops only when nothing is active |
| `MC_Buggy_ActiveOpenOnly` | `DrainWaitsForClosing` | the drain counts only open connections, not a release whose ops are still posted |
| `MC_Buggy_NoStartupRecheck` | temporal `StopEndsRun` | the run does not re-read `stop_requested` after its `running = 1` store: a stop during startup is lost |
| `MC_Commit_R`, `MC_Commit_C` | ok, every invariant | one HTTP/2 connection (`Layout = "h2"`) with two stream slots, each reused once, with the response commit (`Commit = "main"`): setters from any caller, begins (accepted and refused), answers, request deadlines, failures and closes, then the free |
| `MC_Commit_Mixed_R` | ok, every invariant | the commit beside a WebSocket and an HTTP/1.1 connection on readiness (`Layout = "ws_h1_h2"`, one stream slot reused once): their terminal callbacks write to the stream, suspend, cancel and post while it is handling, streaming or reused |
| `MC_Buggy_CommitNoGate` | `ConfigFrozen` | the configuration setters ignore the commit |
| `MC_Buggy_CommitFailUnmark` | `CommitMonotone` | a stream's failure clears its commit |
| `MC_Buggy_CommitRelease` | `OwnershipKept` | a refused `kl_http_response_file` closes the descriptor the committed response holds |
| `MC_Buggy_CommitTransfer` | `OwnershipKept` | a refused `kl_http_response_file` takes the offered descriptor |
| `MC_Buggy_CommitNoMark` | `HandoffCommitted` | `h2_submit_response` hands the head to the session without `head_committed` (the code before the commit contract): a request deadline's `on_error` could still change the submitted 408 |
| `MC_Buggy_CommitOkAfterFail` | `FailureFinal` | the close reports a failed stream completed (the failure test dropped: `eof_sent && error_code == 0` alone) |
| `MC_Alog_R`, `MC_Alog_C` | ok, every invariant | two HTTP/1.1 connections (`Layout = "h1_h1"`), each with or without a committed response in flight, with the access log (`Alog = "main"`): the driver's finish, the release (deferred on completion), the cancel pass, then the free's session-end pass |
| `MC_Alog_Mixed_R` | ok, every invariant | the access log beside a WebSocket and an HTTP/2 connection: the HTTP/1.1 entry among the other session-end callbacks, in pool order |
| `MC_Buggy_AlogDouble` | `AccessLogOnce` | the release's deferred last call ignores `access_logged` and logs the response again |
| `MC_Buggy_AlogSkipFree` | `AccessLogComplete` | the session-end pass writes no entry: a response in flight at the free is never logged |
| `MC_Buggy_AlogLate` | `CallbacksWhileLoopAlive` | the entry is written by `kl_internal_http_conn_pool_free`'s own `end_sessions` call, after `kl_event_ctx_free` |
| `MC_Buggy_AlogAfterPool` | `AccessLogRequestLive` | the entry is written after the pool free released the slot buffers the request points into |
| `MC_Witness_*` | the named `W_*` | reachability of the situations below |

The witnesses show:
- the deadline ends the run with a connection still open (`OpenAtReturn`);
- a timer armed in a terminal callback is dropped by the context free (`TimerDroppedInFree`);
- a done_fn after the free is refused (`LateDoneFn`);
- a done_fn run by `kl_thread_pool_free` after the run returned resumes its suspension
  (`ResumeAfterReturn`);
- an `on_cancel` suspends another connection (`SuspendInOnCancel`), completes or cancels another
  suspension (`TermInOnCancel`), whose `on_resume` suspends its own connection again
  (`ResuspendInFree`), or posts a send on a completion loop (`PostInOnCancel`);
- the quiesce drops a connection's completion undispatched (`DroppedInQuiesce`);
- an HTTP/2 write from a WebSocket `on_close` is queued and never sent (`H2WriteLostInFree`);
- a WebSocket whose close frame came is still releasing when the free runs (`ClosingAtFree`);
- a second stop ends an established drain before its deadline (`SecondStopForces`);
- a setter on a committed stream response is refused (`CommitRefused`);
- a stream slot reused after a committed lifetime takes a setter: a fresh lifetime (`FreshStream`);
- a committed stream fails and stays committed while it is still open (`CommittedFailed`);
- a refused begin commits nothing, and the stream's later answer commits it
  (`BeginRefusedThenAnswered`);
- the free's session-end pass logs a committed HTTP/1.1 response still in flight (`AccessLogInFree`).

The access log adds seven configs: `MC_Alog_C` (982,150 distinct states, about 25 s on an Apple M1
Max), `MC_Alog_R` and `MC_Alog_Mixed_R` (21,834 and 12,394), and five small ones. Before them, the
whole set, 48 configs, took about 166 s of TLC time on `core` (one config at a time would take
that long; the tier runner overlaps them). The 35 configs without the commit take about 38 s, mostly JVM
startup, the largest being `MC_C` at 205,828 distinct states; the commit adds `MC_Commit_C` (5,245,792
distinct states, about 82 s), `MC_Commit_R` (1,927,912, about 32 s) and `MC_Commit_Mixed_R` (301,366,
about 7 s), and ten small configs.

## HTTP/1.1 access log

`KlHttpAccessLogFn` (`include/keel/http_server.h`, `docs/contracts/streaming.md`) is called exactly
once for every HTTP/1.x response whose head was committed. This model checks where that call sits in
the server's teardown; what the entry says (its outcome and the lifetime rules within a connection) is
`http1_reuse`'s (its "The access log" section). With `Alog = "off"` every log field is constant and no
log step is enabled, so the other configs' state spaces are unchanged.

An HTTP/1.1 slot's response (`hres`) starts `"none"` (not committed) or `"com"` (committed and in
flight: a streaming handler's begun stream while the request body is read), chosen in `Init`;
`alog` counts its entries and `aflag` is `access_logged`.

| Step | Code |
| --- | --- |
| `H1Sent`: the entry (COMPLETED), `hres` "sent" | `conn_send_complete` -> `conn_log_access` |
| `ConnEnd`: the entry of a committed response not yet logged (FAILED) | `kl_internal_http_server_conn_release`, first call -> `kl_internal_http_conn_log_ended` |
| `OpsRetire`: no entry (`aflag` set) | the deferred release's last call (`comp_closing` cleared, `comp_ops` 0) -> `kl_internal_http_conn_log_ended` returns on `access_logged` |
| `SessLog`, per slot after `FMark` and before `SessWs`: the entry (FAILED), a terminal callback (`CbBody`) | `kl_internal_http_conn_pool_end_sessions`: every slot `comp_closing`, then per slot `kl_internal_http_conn_log_ended` before the WebSocket and HTTP/2 cleanup |
| `FPool`: no entry | `kl_internal_http_conn_pool_free`'s own `end_sessions` call finds every entry written (`access_logged`) |

The free's cancel pass (`FCancel`) leaves a suspended slot open, as `async_cancel_conn` leaves it
SUSPENDED, so its response is logged by `SessLog`, after its `on_cancel`. A suspended slot is never
released during the run here (`ConnEnd` is not enabled on it: its ends are the async model's).
The entry runs while the event context is alive (`LoopErr` on it: `CallbacksWhileLoopAlive`) and
before the slot buffers are freed (`AccessLogRequestLive`): in the code `read_buf` and the request's
head copy, which the request points into, are freed by `kl_internal_http_conn_pool_free` after
`kl_event_ctx_free`. Inside the entry the callback may do what the other session-end callbacks may
(`Acts`): a posted send and a suspension are refused, every slot being closing.

Not modelled here: the outcome (COMPLETED or FAILED, `http1_reuse`), a response committed during the
run after `Init` (the begin is `http1_reuse`'s), keep-alive reuse of a slot (`http1_reuse`), and the
readiness release's COMPLETED for a response a handler's own send had put out whole (the tests').

## Bounds, fairness, abstraction

- **Slots** (`Layout`): `"ws_h1_h2"` (a WebSocket, an HTTP/1.1 and an HTTP/2 connection, in that pool
  order, so the session-end pass meets a WebSocket callback before the HTTP/2 connection's streams are
  sealed). `"h1_h1"` is two HTTP/1.1 connections, for the cancel pass. `"h1"` is used for the stop and
  liveness configs. `Streams = {1, 2}` on the HTTP/2 connection.
- **Stoppers**: two in the stop, liveness and drain-race configs, and one elsewhere (the teardown
  properties do not read the stop state).
- **Time** is one boolean, "the drain deadline has passed". A publish sets it back. The deadline
  value is not modeled.
- **Independent dimensions.** Output queued (`outQ`) and input closed (`inFin`) are separate per
  connection, and a completion slot has ops posted while either holds. They change only on a
  completion loop's HTTP/1.1 slot (on readiness no teardown step reads them); a send posted from
  `on_cancel` sets `outQ` on any slot. The WebSocket and HTTP/2 slots keep their output queued and
  input open, so their ops stay posted, which is the case that stresses `NoBufferUnderPostedOp`.
- **Async op**: one suspension at a time per HTTP/1.1 connection, abstracted to pending / terminal
  count / work outstanding. The count is the latest suspension's: every suspension started inside the free
  (`susp` on a resumed slot, or `resusp`) starts it at 0, so `TerminalAtMostOnce` and
  `TerminalsComplete` judge each suspension on its own. That arm also keeps the I/O the resume
  posted on a completion loop, which the code skips when `on_resume` suspends again: one send more
  than the code, an over-approximation. Its identity guard (token, generation) is `async_op`'s model; here a terminal is just
  refused once the suspension is no longer pending.
- **The stop's decision is one step.** `kl_http_server_stop` does a compare-and-swap
  (`kl_internal_http_server_stop_claim`) and, when that fails, a separate load of `stop_requested`.
  `StopCall` takes both as one step at the load. This is sound for two reasons:
  - `stop_requested` only moves forward (NONE, CLAIMED, ESTABLISHED), and a failed compare-and-swap
    writes nothing;
  - so the outcome is a function of that one load (ESTABLISHED: force the stop; CLAIMED: only wake),
    and every value the load can return is a value the merged step can read.

  A split version (separate CAS and load steps), checked by the independent review, passed every
  config and kept `W_SecondStopForces` reachable.
- **Fairness**: weak fairness for the run (startup store, re-read, loop test, end of tick) and for
  each stopper's second store, and strong fairness for time passing the deadline (it can happen only
  during a tick). There is none for clients (a connection may never end), for new stop calls, or for
  the free.
- **Liveness assumptions.** `StopEndsRun` assumes every loop wait returns. The wait is bounded by
  `KL_POLL_TIMEOUT_MS` and by `kl_internal_http_server_drain_wait`, which the model takes as given (`EndTick`
  is weakly fair). No property assumes that the embedder ever calls `kl_http_server_free`: the free
  has no fairness, and its guarantees are safety properties about the steps it takes when called.
- **Readiness versus completion.** The free's order is the same on both. They differ in four places:
  - the accept quiesce: completion only, and only while an accept is posted (`acc`); on readiness it
    is a no-op step;
  - the deferred release: `ConnEnd` on a completion loop always defers until `OpsRetire`, which is an
    over-approximation (a slot with nothing posted is released at once in the code);
  - the reclaim: the context free reclaims posted ops on completion;
  - the send posted from `on_cancel`, which exists only on completion.
- **`ConnEnd` is disabled while a connection is suspended.** A suspended connection's ends (hang-up,
  deadline, death) are `kl_async_*` terminals, the `async_op` model's subject.
- **`SessWs` is one step.** It sets `close_sent`, fires `on_close` and clears `c->ws` together, and
  the callback body (`CbBody`) follows it. On a completion loop the code also relies on `close_sent`
  against re-entry: a frame `on_close` tries to send on its own connection fails. The model has no
  such action, since a write to the connection's own WebSocket is not modeled.
- **Stream close exactly-once is structural.** `h2_stream_closed` clears `streaming`, and
  `kl_internal_http_response_stream_closed` clears its fn, before the producer runs. A stream reset notifies
  and destroys in one step, and nothing a producer can call re-enters the notification:
  `kl_http_response_stream_abort` only schedules a flush. The model keeps the once-guard (`stOwed`),
  but no single plausible regression breaks it, so `TerminalAtMostOnce`'s Buggy configs are the
  WebSocket ones.

## HTTP/2 stream response commit

The response-commit contract (`kl_http_response_committed`, `docs/contracts/streaming.md`, "A
committed response refuses every change") on HTTP/2 streams. `Commit = "off"` (every config but the
commit ones) leaves it out: `rsp` is constant, no commit step is enabled and no close chooses an
outcome. The two formulas that now read `rsp` read constants there that make them what they were
(`TerminalsComplete`'s `str` is TRUE; the write arm's `queued` adds `str` TRUE and `out` "none"), so
those configs' verdicts and distinct state counts are unchanged.

**A stream response lifetime** runs from `h2_stream_create` (a free stream slot, `memset`) and
`kl_http_response_init` in `h2_cb_on_request` to `h2_stream_destroy`, whose `kl_http_response_free`
releases the response. The slot may then host a later stream: a new lifetime, uncommitted
(`H2Open`). `rsp[i][s]` keeps the lifetime's facts: the commit (`com`, and `wasc`: it was committed in
this lifetime), the configuration (`cv`, a bounded version; `cs` at the commit), the descriptors
(`fo`, `rel`, `tk`; `os` at the commit), the head handed to the session (`sub`), a begun stream
(`str`), a refused begin (`bf`) and the outcome (`out`). Three facts are kept apart:

- **commitment** (`com`): `kl_http_response_committed` answers 1;
- **delivery** (`out = "ok"`): the session reports the stream closed with its ended body sent, no
  error and no failure (`h2_cb_on_stream_reset`'s `completed`: `eof_sent && error_code == 0 &&
  !res.stream_error && !reset_due`, which `CanOk` and the choice of `ok` in `StreamReset` model; see
  "Guard to code"). A buffered answer's delivery is
  not observed: the stream is destroyed once the answer is submitted, so its outcome stays "none"
  unless the submit is refused;
- **terminal failure** (`out = "fail"`): a failure the stream's transport acts on, a reset by the peer,
  a refused submit, the connection's release or the free. A failure keeps the commit.

| Code | Model step | Commit and outcome |
| --- | --- | --- |
| `h2_stream_create`, `kl_http_response_init` (`h2_cb_on_request`) | `H2Open` (the first lifetime: `Init`, a stream already begun) | a fresh lifetime: nothing committed; `pc` records how the slot's previous lifetime ended |
| `kl_http_response_begin_stream` through the sink: `h2_sink_begin` submits the HEADERS, then `headers_sent` | `H2Begin`, accepted | the status set, then committed; handed (`sub`), a stream (`str`, `stOwed`) |
| `h2_sink_begin` refused (a failed session, a refused submit) | `H2Begin`, refused | nothing committed (`bf`; the code puts the status back): still mutable; answered later by `H2Answer`, with a 500 in place of the stream unless a setter (`AppSet`) set a fallback body after the refusal, which is then the answer |
| `h2_answer_and_release`: `h2_submit_response` (`head_committed` first; the buffered answer, a file read, or a 500 in its place), `h2_stream_destroy` | `H2Answer` | committed and handed; a refused submit fails; destroyed |
| `h2_request_timeout`: `kl_http_response_error` (408), `h2_submit_response` or a reset, the seal, the reader's `on_error`, `h2_stream_destroy` | `H2Timeout` | the 408 built: committed, submitted or (refused) reset and failed; not built: reset, failed uncommitted; then one setter from `on_error`; destroyed |
| `kl_http_response_stream_fail`, `_stream_error`, `_stream_abort`, a refused sink write: `h2_stream_fail`, `h2_sink_fail`, `h2_sink_abort` (`reset_due`, `stream_error`); the abort is refused after `eof_sent`; a request body refused after the response began: `h2_refuse_begun` (`reset_due`, then `stream_error` at the flush), before or after `eof_sent` | `H2Fail` | failed, commit kept; the stream stays open until its close |
| `h2_cb_on_stream_reset`: `h2_stream_closed(completed)`, `h2_stream_destroy` | `StreamReset` | a begun stream whose head went out and that did not fail: delivered or failed; anything else: failed |
| `h2_streams_release_all` (the connection's release; the free's session-end pass) | `CleanupH2`, `SessNotify`, `SessDestroy` | failed (`completed` 0); destroyed |
| any setter (`kl_http_response_status`, `_header`, a body setter, `_file`, `_error`, `_enable_drain`) on a live stream's response, from any caller (the handler, a reader, a producer, a terminal callback of the free) | `AppSet` | refused once committed (`rf`) |

**The commit point matches the code's.** The code has two HTTP/2 commit points, and the model commits
in the same step as each: the sink's begin (`headers_sent`, set by `kl_http_response_begin_stream` as
soon as `h2_sink_begin` returns 0, with no application code between) and `h2_submit_response`
(`head_committed`, its first store after its once-guard `response_submitted`, before any branch that
submits). A stream's response has no HTTP/1.1 wire (`conn_fd` invalid, `tls` NULL, so `res_has_wire`
is 0): `kl_http_response_send` and the HTTP/1.x head assembly refuse it before they mark anything, so
no other commit point exists on a stream. `h2_answer_and_release` runs no application code between
the submit and the destroy, so `H2Answer` is one step; `h2_request_timeout` runs the reader's
`on_error` after the commit and before the destroy, which `H2Timeout` keeps in that order.

**Guard to code** (each transition the spec forbids, and what enforces it):

| Forbidden | Enforced by |
| --- | --- |
| a setter changes a committed response (`ConfigFrozen`), or moves a descriptor (`OwnershipKept`) | `kl_http_response_committed` at the top of `kl_http_response_status`, `_header`, `_body_borrow`, `_body_copy`, `_file`, `_json`, `_error`, `kl_http_response_body_compress` (`http_compress.c`), `_enable_drain` and `kl_internal_http_response_stream_can_begin` (every begin), each before it changes anything |
| the commit is cleared within a lifetime (`CommitMonotone`) | nothing clears `headers_sent`, `send_offset` or `head_committed` but `kl_http_response_reset`, `kl_http_response_free` and `kl_http_response_init`; on a stream these run only at `h2_cb_on_request` (init) and `h2_stream_destroy` (free). The failure paths (`h2_stream_fail`, `h2_sink_fail`, `h2_sink_abort`, `kl_http_response_stream_fail` / `_error` / `_abort`, `h2_stream_closed`) set only `reset_due`, `stream_error` and `stream_ended` |
| a head handed to the session uncommitted (`HandoffCommitted`) | `res->head_committed = 1` in `h2_submit_response` before any submit (the 500s included); `res->headers_sent = 1` in `kl_http_response_begin_stream` right after the sink's begin succeeds |
| a failed lifetime reported delivered (`FailureFinal`) | `h2_cb_on_stream_reset` passes `completed` as `eof_sent && error_code == 0 && !res.stream_error && !reset_due` (`h2_stream_closed`; the release passes 0): a stream that failed, its reset still owed (`reset_due`, set by `h2_stream_fail`, `h2_sink_abort` and `h2_refuse_begun`) or submitted (`res.stream_error`, set by the flush that submits it and by the response layer for every failure it records), closes with `completed` 0 whatever error code the session reports, also when the failure came after `eof_sent` (`h2_refuse_begun`: a request body refused by its reader or `max_body_size` after the end was handed over). Before that, the response layer's failures are also bounded: `kl_http_response_stream_fail` and the stream writes refuse an ended stream (`stream_ended`), and `h2_sink_abort` refuses one whose end was handed over (`eof_sent`). Tests: `test_http2` `h2.abort_is_refused_once_the_ended_body_went_out`, `h2.a_body_*_after_the_end_went_out_*closes_not_completed`, `h2.head_refused_body_after_reset_went_out_closes_not_completed`, `h2.a_reset_after_the_end_went_out_closes_not_completed`, `h2.a_clean_close_after_the_end_went_out_still_reports_completed` |

Header ownership (which header lines a body setter derived, their replacement with the body, the
application's precedence; docs/contracts/streaming.md, "Header ownership") is not modelled: `AppSet`
stands for any setter on a stream's response and the configuration has no header lines. It is left
to `tests/protocols/http2/test_http2_response_headers.c` and the HTTP/1.x suite
`tests/protocols/http/test_http_response_headers.c`; the HTTP/2 answer is built from the same lines.

A failure the response layer records without telling the sink (`kl_internal_http_response_stream_error` on a
stream already ended: `stream_error` is set, the sink's fail op is not called, no reset is owed) is
`H2Fail` too: the close's failure test reads `res.stream_error`, so such a stream also closes with
`completed` 0.

**`completed` in the commit configs.** `FailureFinal` covers it there, largely by construction (`StreamReset` applies the outcome rule itself); its content is the correspondence. `CanOk` is the code's test term by term:
`x.str /\ x.sub` a begun stream whose head went out, `x.out = "none"` the failure test
(`!res.stream_error && !reset_due`: every step that fails a stream sets `out` to "fail" where the code
sets `reset_due` or `stream_error`), and the free choice of `ok` in `StreamReset` stands for
`eof_sent && error_code == 0`. `FailureFinal` (a failed lifetime is never reported delivered) holds
in `MC_Commit_R`, `MC_Commit_C` and `MC_Commit_Mixed_R`, and `MC_Buggy_CommitOkAfterFail` (the failure
test dropped, the code before the test was added) violates it; `MC_Witness_CommittedFailed` reaches a
committed stream that failed. What stays outside the model: `eof_sent` and the error code (left free),
and the split between a reset still owed (`reset_due`) and one submitted (`res.stream_error`), which
the mock-session tests cover (each term dropped is caught: verification/tla/README.md, gap table).

The correspondence `out = "none"` with `!res.stream_error && !reset_due` holds in one direction only.
A failure always sets one of the two flags, but `h2_cb_read_body` clears `reset_due` when it answers
-1 for a failed stream (the session then resets the stream itself) and does not set
`res.stream_error`, so such a stream can reach its close with neither flag set. Assumed, not
enforced by this model (an assume-guarantee on the HTTP/2 session vtable): the session does not pull
a stream's body after the pull that answered its end, so `reset_due` is cleared there only while
`eof_sent` is 0, and the close then reports `completed` 0 from `eof_sent` alone; and the session's own
reset of that stream closes it with a nonzero error code, which reports 0 as well. The bundled
nghttp2 adapter meets both (nghttp2 stops pulling a data source once it signalled EOF, and resets the
stream with INTERNAL_ERROR on `NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE`).
With `Commit = "off"` the close carries no value.

**What the five invariants check.** `ConfigFrozen`, `CommitMonotone`, `OwnershipKept`,
`HandoffCommitted` and `FailureFinal` hold largely by construction: each step applies the refusal
(`Set` refuses once `com`), the mark (`Hand` marks what it hands) and the outcome rule (`StreamReset`
delivers only a begun stream that did not fail) itself, so a run that passes says little on its own,
and the controls show only that each property reads the field it is about. Their real content is three
things the model fixes and a reviewer can check against the code: the step-to-code mapping (the table
above: which code is each step, and that the code's commit points and refusals are exactly the
steps'), the order inside the composite steps (`H2Answer`: the commit before the submit, then the
destroy, no application code between; `H2Timeout`: the 408's commit before the reader's `on_error`,
then the destroy), and that no teardown step clears the commit (`CleanupH2`, `SessNotify`,
`SessDestroy`, the free's cancel and callback steps leave `com` as it is; only `H2Open`, the slot's
next lifetime, starts uncommitted). A change to any of the three in the code, not a TLC run, is what
should send a reviewer back to this model.

**What the model does not cover of it**: the bytes (that accepted output is not disturbed) and
field-level immutability (the configuration is a version), both left to `test_http2.c` and
`test_http_response_commit.c`; a HEAD stream (its begin submits the whole response, the same commit
point); TLS (the sink and the submit do not depend on it); stream 1 of an h2c upgrade (the same commit
points; before the upgrade the connection is `http1_reuse`'s); a setter through a pointer kept past
`h2_stream_destroy` (the released response refuses it; a pointer that reaches the slot's next stream
is the caller obligation `slot_pool` states for connection slots, and `AppSet` on the new lifetime);
and a begin started from a terminal callback of the free on a sibling stream of the same connection
that has not begun (no callback act begins a stream; the code refuses such a begin from a close
notification, since the release seals every stream first: "Not modelled").

**Bounds.** `Layout = "h2"`: one HTTP/2 connection (the WebSocket and HTTP/1.1 slots' steps do not read
`rsp`). `Streams = {1, 2}` in `MC_Commit_R` and `MC_Commit_C`, `{1}` in `MC_Commit_Mixed_R` (`Layout =
"ws_h1_h2"`: with two streams it passed 7.4 million distinct states before it was stopped), the controls
and the witnesses;
`Lives = 2` (each slot hosts its first stream and one more); the configuration version and the
descriptor counts are capped at 2.

## Not modelled

- A stream that begins during the release. `CbBody` has no begin step, and `SessSeal` seals the
  open streams that owe a notification. The code enforces the omission: the first loop of
  `h2_streams_release_all` sets `stream_ended` on every in-use stream, begun or not, and
  `kl_internal_http_response_stream_can_begin` refuses a sealed response, so a notification cannot begin a
  sibling that `SessNotify` has already passed (in slot order) and `SessDestroy` would release
  without its notification. Test: `test_http2` `h2.release_refuses_a_begin_on_an_unbegun_sibling_*`.
- The close notification's `completed` value outside the commit configs. With `Commit = "off"` (the
  teardown configs) `StreamReset` and `SessNotify` fire a stream's notification once but carry no
  value; the commit configs model it ("HTTP/2 stream response commit", `completed` is model-checked):
  the release (`h2_streams_release_all`, `SessNotify`) always passes 0, and `h2_cb_on_stream_reset`
  passes 1 only when the end of the body was handed to the session (`eof_sent`), the close has error 0
  and the stream has not failed (no reset submitted, `res.stream_error`, or still owed, `reset_due`),
  so a failed stream is never reported completed, also when the session reports a clean close before
  the reset goes out. `eof_sent`, the error code and the owed/submitted split are not modelled. Tests: `test_http2`
  `h2.a_body_*_after_the_end_went_out_*closes_not_completed`,
  `h2.head_refused_body_after_reset_went_out_closes_not_completed`,
  `h2.a_reset_after_the_end_went_out_closes_not_completed`,
  `h2.a_clean_close_before_the_end_went_out_closes_not_completed`,
  `h2.a_clean_close_after_the_end_went_out_still_reports_completed`.
- `kl_http_server_free` called from inside a callback. That is a contract violation:
  `kl_event_ctx_free` fails closed while `dispatch_depth != 0`, and the pool free goes on anyway.
- The completion loop's ring close. On a completion loop this model takes "the ctx free reclaims
  every posted op" as given (`FCtx`). IOCP establishes it by quiescing its port
  (`iocp_quiesce_port_for_close`), and pollcomp's ops live in user space. For io_uring, the
  composition with `completion_retire` is:

  **io_uring retirement.** `kl_event_ctx_free` returns only when one of these holds for each op the
  loop posted:
  1. it is retired: its own terminal CQE was reaped (never a cancel's CQE), and only then were its
     backend-owned storage and its `KlCompLife` reference released; or
  2. its retirement was not established within 1 s, the op is not a stream receive, and the backend
     retained (never freed) its record, send copy, msghdr, registered buffer block, watch and ring,
     and kept its `KlCompLife` reference, so a datagram receive buffer stays allocated too.

  A posted stream receive targets the caller's `read_buf`, which the backend cannot retain, so the
  close does not return while one is unretired. Consequently `kl_internal_http_conn_pool_free` never frees a
  `read_buf` a request can still reach (`NoBufferUnderPostedOp` here). The cost is liveness: if the
  kernel drops a stream receive's terminal CQE (-EBADR), the close waits forever. Retaining backend
  records alone would not be enough for a caller-owned buffer.

  Teardown begins first: `kl_http_server_free` calls `kl_event_ctx_teardown_begin` before
  `kl_internal_async_cancel_all`, and `kl_event_ctx_free` calls it again. In the owner it only stops the
  teardown from flushing a full submission queue to make room, an SQE still queued at the close is
  rewritten as a NOP, and the accept shutdown neuters its queued accepts before it flushes. A
  cancel neuters its op's queued SQE the same way (#565), so an owner that closes a cancelled op's
  descriptor with the loop running on leaves nothing to run on it. In a fork()ed child it latches
  the child as a non-owner: every later submission is refused (an `on_cancel` that writes
  included), the child's teardown
  neither cancels nor reaps on the shared ring, and its close drops only its own mapping and copies,
  leaving the parent's requests, buffers and completions untouched.

  Three kinds of evidence back this entry, and none substitutes for the others:
  - implementation review establishes that the C code enforces the mechanism (PR #561's reviews);
  - native tests and mutations establish observed behaviour on a real kernel and that regressions
    are detected (`tests/test_iouring_retire.c` on the io_uring lane, and #561's mutation runs);
  - TLA+ establishes modeled safety, and liveness conditional on its fairness, within its bounds and
    under its assumptions K1 to K18: the `completion_retire` model checks `NoReclaimWhileAccessible`,
    `RetireOnTermination`, `AckWithoutRetirement`, `RetentionNotRetirement`,
    `OwnershipBeforeCallbacks`, `ChildNoInterference` and `ClosedOutcome` (as a refinement of its
    `CompletionCore` obligations), and `QueuedStayInert` (failing only for the cancel before
    #565, a control). `ChildNoInterference` holds largely by construction there (the child's
    guarded paths are disabled steps), so it rests mainly on review of the guards and on the fork
    tests ([completion_retire/README.md](../completion_retire/README.md)). It does not show that
    the C code implements the mechanism.
- The TLS shutdown `kl_internal_http_conn_pool_free` sends after `kl_event_ctx_free`. `FPool` is one step and
  does not model that I/O. It does not depend on the freed context (established by source review
  and a probe): the shutdown touches only the adapter's memory and, on readiness, a plain socket
  send through the stream's provider; the OpenSSL adapter (also built for BoringSSL and LibreSSL),
  the mbedTLS adapter and the test KlTls implementations reference no `kl_event_*`, `kl_timer_*`,
  `kl_watcher_*`, `kl_internal_comp_*` or `KlEventCtx`. Three residuals: a third-party socket provider whose send
  uses event-context state would be called after the free on readiness; a third-party `KlTls` whose
  shutdown uses the event loop (a timer, a watcher, a completion post) would use it after the free;
  and on a completion loop the close_notify it produces is never sent (behaviour, not memory).
- `kl_http_server_stop` from a terminal callback. The model checks only that its wakeup is still open
  (`StopWakeupOpenInCallbacks`); its flag stores have no effect once the run returned.
- A WebSocket write from a terminal callback (on readiness, best effort to the still-open socket).
  Only HTTP/2 stream writes (queued, never flushed during the free) and completion sends (posted
  from `on_cancel`, refused from the session-end callbacks) are modeled.
- A resumed connection's response after `on_cancel` completes it, and a `KlThreadPool` on the
  server's context. The header says the response is not guaranteed and the pool must be freed first.
- Accepting new connections, the file I/O backend, the PROXY CIDRs, the router and the TLS and
  compression contexts. A completion released by a dropped quiesce completion's life reference
  (`kl_internal_comp_life_release`) is not modeled either.
- The drain's per-connection work (GOAWAY, WebSocket close frames, keep-alive closes, lingering). A
  connection's end is one nondeterministic, unfair `ConnEnd`. The linger itself is `h2_linger`'s
  model.
- Run failures (`run_failed`). The run here returns only after a stop.

## Follow-ups (Lean)

The audit proposed two finite, pure decision rules for Lean 4, both not yet written:
- **The stop arbitration table** (`kl_http_server_stop` over `stop_requested` NONE / CLAIMED /
  ESTABLISHED and `drain_timeout_ms`). The theorem: every input has exactly one action, and only the
  claimer writes the deadline.
- **What a terminal callback may call during `kl_http_server_free`**, per window (`on_cancel`,
  session end): suspend, complete and cancel, timer and watcher, stop, and writes. An exported table
  would catch a contract text that disagrees with `comp_closing`, as the audit's F2 did.
