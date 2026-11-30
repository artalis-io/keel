# server_teardown: stop, drain and kl_http_server_free

`ServerTeardown.tla` models the end of a server's life on both event models: readiness
(`Model = "R"`) and completion (`Model = "C"`). The spec's `Models:` block and action map tie each
action to its source symbol. It covers:
- `kl_http_server_stop`: a plain stop, and the drain's claim and publish
  (`kl_http_server_stop_claim`, `kl_http_server_stop_publish`, `stop_requested`);
- the run: its startup store and re-read of `stop_requested` (`server_run`), the loop, and
  `kl_http_server_drain_progress` at the end of each tick;
- `kl_http_server_free`, step by step:
  1. `accept_alive = 0`;
  2. `kl_async_cancel_all`, with one `on_cancel` per step;
  3. on a completion loop, the accept quiesce (`kl_http_comp_quiesce_accepts`);
  4. `kl_http_conn_pool_end_sessions`: every slot is marked `comp_closing` first, then per slot
     `kl_ws_server_cleanup` and `kl_http2_server_cleanup` (`h2_streams_release_all` seals, notifies,
     destroys);
  5. the stop wakeup closes;
  6. `kl_event_ctx_free`;
  7. `kl_http_conn_pool_free`, including its own `end_sessions` call.

Each terminal callback (`on_cancel`, WebSocket `on_close`, an HTTP/2 stream's close notification)
then takes one step (`CbBody`). In that step it does nothing, arms a timer or watcher, tries
`kl_async_suspend` on an HTTP/1.1 connection still reading a streamed body, or writes to an HTTP/2
stream.

**The drain deadline bounds `kl_http_server_run`, not each connection.** When the deadline passes, or
a second stop arrives, the run returns. The connections and suspensions still open are released only
by `kl_http_server_free`. The model asserts exactly that: the run stops at the deadline
(`RunStopsAtDeadline`) and every stop ends the run (`StopEndsRun`). It does **not** assert that
connections end at the deadline, and `MC_Witness_OpenAtReturn` shows the run returning with one still
open.

## Properties

| Property | Kind | Meaning |
| --- | --- | --- |
| `TerminalAtMostOnce` | invariant | per connection: WebSocket `on_close` at most once, each stream's close notification at most once, the async op's `on_resume` / `on_cancel` at most once |
| `TerminalsComplete` | invariant | once the free is done, each of those terminals fired: every WebSocket heard `on_close`, every streamed response its close, every suspension its resume or cancel |
| `CallbacksWhileLoopAlive` | invariant | every terminal callback, and every timer or watcher it arms, runs while the event context is alive |
| `NothingDeliveredInFree` | invariant | once the free began, no timer, watcher or connection completion is dispatched |
| `NoSuspensionOutlivesCancel` | invariant | after `kl_async_cancel_all`, no suspension is pending (a later one would never hear `on_cancel`) |
| `NoBufferUnderPostedOp` | invariant | the pool's buffers are never freed while a completion loop still has an operation posted on them |
| `SiblingWriteRefused` | invariant | a producer told its stream closed finds every sibling stream of its connection sealed: a write there is refused, not queued |
| `DeadlineOneWriter` | invariant | the drain deadline is written once |
| `RunStopsAtDeadline` | invariant | once the drain deadline passed, the loop starts no further tick: the run returns |
| `StopEndsRun` | temporal | every stop ends the run (a drain by its deadline at the latest), whether or not any connection ends |

## Configs

| Config | Expect | What it selects | States | Time on core |
| --- | --- | --- | --- | --- |
| `MC_R` | ok, every invariant | readiness: a WebSocket, an HTTP/1.1 and an HTTP/2 connection with two streamed responses | 5,451 | 0.9 s |
| `MC_C` | ok, every invariant | the same on a completion loop: deferred releases, posted ops, the quiesce, the reclaim | 91,010 | 2.4 s |
| `MC_Stop` | ok, every invariant | two stoppers racing the run's startup, the drain and its deadline | 1,199 | 0.8 s |
| `MC_Live_Drain`, `MC_Live_Plain` | ok, `StopEndsRun` | with a drain, and with a plain stop (`drain_timeout_ms` 0) | 1,199 / 574 | 0.9 / 0.8 s |
| `MC_Buggy_SessionsAfterCtxFree` | `CallbacksWhileLoopAlive` | the order before #557: the sessions end inside the pool free, after `kl_event_ctx_free` | 1,285 | 0.8 s |
| `MC_Buggy_WsIgnoresCloseReceived` | `TerminalAtMostOnce` | the WebSocket cleanup does not check `close_received`: a closed connection's deferred release (or the free) fires `on_close` again | 48 | 0.7 s |
| `MC_Buggy_SessionNotCleared` | `TerminalAtMostOnce` | the cleanup leaves `c->ws` set: a later session-end pass fires `on_close` again | 1,648 | 0.8 s |
| `MC_Buggy_SkipClosing` | `TerminalsComplete` | the session-end pass skips a completion slot whose release is in progress: its ops are reclaimed undispatched, so its `on_close` never fires | 57,848 | 1.8 s |
| `MC_Buggy_QuiesceLiveTick` | `NothingDeliveredInFree` | the accept quiesce runs a live tick (a timer, a body completion whose handler suspends) | 1,064 | 0.8 s |
| `MC_Buggy_NoClosingMarkFirst` | `NoSuspensionOutlivesCancel` | a slot is marked closing only as its own cleanup runs: an `on_close` suspends a later slot | 1,091 | 0.8 s |
| `MC_Buggy_PoolBeforeCtx` | `NoBufferUnderPostedOp` | the pool is freed before the event context reclaims the posted ops | 56,378 | 1.8 s |
| `MC_Buggy_NoSealFirst` | `SiblingWriteRefused` | `h2_streams_release_all` seals each stream only as its own notification runs | 2,880 | 0.8 s |
| `MC_Buggy_StopNoClaim` | `DeadlineOneWriter` | no claim: every stop that does not see the drain established publishes it | 40 | 0.7 s |
| `MC_Buggy_DeadlineIgnored` | `RunStopsAtDeadline` | the drain stops only when nothing is active | 119 | 0.7 s |
| `MC_Buggy_NoStartupRecheck` | temporal `StopEndsRun` | the run does not re-read `stop_requested` after its `running = 1` store: a stop during startup is lost | 1,373 | 0.9 s |
| `MC_Witness_OpenAtReturn` | `W_OpenAtReturn` | the deadline ends the run with a connection open | 364 | 0.7 s |
| `MC_Witness_TimerDroppedInFree` | `W_TimerDroppedInFree` | a terminal callback arms a timer during the free; the ctx free drops it undelivered | 4,064 | 0.9 s |
| `MC_Witness_LateDoneFn` | `W_LateDoneFn` | a worker's done_fn arrives after the free and is refused (`async_lookup`: no pool) | 5,239 | 0.9 s |
| `MC_Witness_SuspendInOnCancel` | `W_SuspendInOnCancel` | an `on_cancel` suspends another connection (no slot is closing yet); the same `kl_async_cancel_all` cancels it | 481 | 0.7 s |
| `MC_Witness_H2WriteLostInFree` | `W_H2WriteLostInFree` | a WebSocket `on_close` writes to another connection's HTTP/2 stream: queued, never sent, since no tick runs | 1,091 | 0.8 s |
| `MC_Witness_ClosingAtFree` | `W_ClosingAtFree` | completion: a WebSocket whose close frame came is still releasing when the free runs | 16,252 | 1.2 s |
| `MC_Witness_SecondStopForces` | `W_SecondStopForces` | a second stop ends an established drain before its deadline | 288 | 0.7 s |

States are TLC's distinct states. Times are one JVM per config on `core` (`-workers 1`), about 24 s for
the whole set, mostly JVM startup.

## Bounds, fairness, abstraction

- **Slots** (`Layout`): `"ws_h1_h2"` (a WebSocket, an HTTP/1.1 and an HTTP/2 connection, in that pool
  order, so the session-end pass meets a WebSocket callback before the HTTP/2 connection's streams are
  sealed). `"h1"` is used for the stop and liveness configs, and `"h1_h1"` for the `on_cancel`
  witness. `Streams = {1, 2}` on the HTTP/2 connection.
- **Stoppers**: two in the stop, liveness and drain-race configs, and one elsewhere (the teardown
  properties do not read the stop state).
- **Time** is one boolean, "the drain deadline has passed". A publish sets it back. The deadline
  value is not modeled.
- **Independent dimensions.** Output queued (`outQ`) and input closed (`inFin`) are separate per
  connection, and a completion slot has ops posted while either holds. They change only on a
  completion loop's HTTP/1.1 slot (on readiness no teardown step reads them). The WebSocket and
  HTTP/2 slots keep their output queued and input open, so their ops stay posted, which is the case
  that stresses `NoBufferUnderPostedOp`.
- **Async op**: one suspension per HTTP/1.1 connection, abstracted to pending / terminal count / work
  outstanding. Its identity guard (token, generation) is `async_op`'s model; here a terminal is just
  refused once the suspension is no longer pending.
- **Fairness**: weak fairness for the run (startup store, re-read, loop test, end of tick) and for
  each stopper's second store, and strong fairness for time passing the deadline (it can happen only
  during a tick). There is none for clients (a connection may never end), for new stop calls, or for
  the free.
- **Readiness versus completion.** The free's order is the same on both. They differ in the accept
  quiesce (completion only; a no-op step on readiness), in the deferred release (a completion
  connection that ends stays `closing` until its posted ops retire), and in the reclaim (the ctx free
  reclaims posted ops on completion).
- **Stream close exactly-once is structural.** `h2_stream_closed` clears `streaming`, and
  `kl_http_response_stream_closed` clears its fn, before the producer runs. A stream reset notifies
  and destroys in one step, and nothing a producer can call re-enters the notification:
  `kl_http_response_stream_abort` only schedules a flush. The model keeps the once-guard (`stOwed`),
  but no single plausible regression breaks it, so `TerminalAtMostOnce`'s Buggy configs are the
  WebSocket ones.

## Not modelled

- `kl_http_server_free` called from inside a callback. That is a contract violation:
  `kl_event_ctx_free` fails closed while `dispatch_depth != 0`, and the pool free goes on anyway.
- The io_uring ring close. On a completion loop the model takes "the ctx free reclaims every posted
  op" as given. For io_uring that rests on the kernel never writing a user buffer after the ring fd
  is closed, and that is not verified. IOCP quiesces its port (`iocp_quiesce_port_for_close`), and
  pollcomp's ops live in user space.
- `kl_http_server_stop` from a terminal callback during the free. It only sets flags (the run has
  returned) and signals the stop wakeup, which is closed only after the session-end pass, and
  `kl_http_server_stop` checks the handle first.
- A WebSocket write from a terminal callback (best effort to the socket on readiness, refused on a
  completion loop). Only HTTP/2 stream writes are modeled, which are queued and never flushed during
  the free.
- Accepting new connections, the listener's detachment, the file I/O backend, the PROXY CIDRs, the
  router and the TLS and compression contexts.
- The drain's per-connection work (GOAWAY, WebSocket close frames, keep-alive closes, lingering). A
  connection's end is one nondeterministic, unfair `ConnEnd`. The linger itself is `h2_linger`'s
  model.
- Run failures (`run_failed`). The run here returns only after a stop.

## Follow-ups (Lean)

The audit proposed two finite, pure decision rules for Lean 4, both not yet written:
- **The stop arbitration table** (`kl_http_server_stop` over `stop_requested` NONE / CLAIMED /
  ESTABLISHED and `drain_timeout_ms`). The theorem: every input has exactly one action, and only the
  claimer writes the deadline.
- **What a terminal callback may call during `kl_http_server_free`**, per phase (`on_cancel`,
  session end): suspend, timer and watcher, stop, writes. An exported table would catch a contract
  text that disagrees with `comp_closing`, as the audit's F2 did.
