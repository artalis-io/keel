# comp_conn: the completion driver's connection lifecycle

[`CompConn.tla`](CompConn.tla) models one pooled `KlHttpConn` slot of the completion-axis HTTP server
(io_uring, IOCP, pollcomp, and the freestanding completion loop that shares
`kl_internal_http_server_run_completion_loop`) from its acquire to its release, for several connections in
turn: the posts of its receive and its send (a send, a sendfile or splice, or a run of the output
queue: one op to this model), their completions, the dispatch carry (`carry_due`, the resume, the
carry pass's deferred drive), suspension and resume, keep-alive reuse, the close, drain and linger
paths, the cancels, and the slot's return to its pool. Its `Models:` block and action map tie each
action to its source symbol; every line number below is at `1ea68028` unless its section names another tree.

It builds on [`completion_retire`](../completion_retire/README.md) (M1): the backends are **not**
modelled again. Each op of the slot is an abstract record that does what completion_retire proves of
every backend (its guarantees G1 to G6, consumed here as the assumptions listed in
[Assume-guarantee](#assume-guarantee)). completion_retire's open question F4 is answered in
[F4](#f4-the-cancel-only-sites).

## Structure

One module, three variables:

| Variable | Code |
| --- | --- |
| `phase` | the server loop's iteration (`kl_internal_http_server_run_completion_loop`): the carry pass, the batch (`kl_internal_http_comp_run` -> `kl_internal_comp_run`), the timeout sweep |
| `draining` | `s->draining` (a graceful stop) |
| `c` | the slot: `state` (`c->state`, with `FREE` for the pool's free list), `served` (`served_request`), `driven` (`comp_driven`), `ops` (`comp_ops`), `rposted` (`comp_recv_posted`), `closing` (`comp_closing`), `carry` (`carry_due`), `resumed` (`kl_internal_http_conn_resumed_this_iteration`), `held` (the TLS engine holds the client's next request), `part` (plaintext of the next request was received: `read_len > 0` beyond the one ignored empty line; transport bytes such as a record's ciphertext, a handshake or non-application record are not a receive of this model), `thenClose` / `thenRecv` (`comp_tlsq_then_close` / `_then_recv`), `expired` (the slot's current deadline passed), `op` (the provider's op of each kind: `none`, `live`, `canc`, or its completion waiting to be reaped), the tenant count, the client, and ghosts |

Loop actions are one step of the loop thread each, atomic because the loop owns the connection:
`Accept` (`comp_setup_accepted`), `CarryPass` (`kl_internal_http_server_carry` + `kl_internal_http_comp_carry_drive`),
`ReapRecv` / `ReapSend` (`comp_on_read` / `comp_on_write`), `Resume` (`kl_async_complete` ->
`kl_internal_http_comp_resume`), `EndRun` (the batch is drained), and the slot's part of
`kl_internal_http_server_sweep_conn_timeouts`, split into `SweepSite1` (:977), `SweepSite2` (:1041-1045) and
`SweepRest` (which holds the idle close: an expired slot that `kl_internal_http_conn_idle` finds idle is
released with no 408; a slot holding part of its request, or a body, gets the 408). A receive on a
READING slot completes with a whole head (the dispatch) or only part of one (`part`, the receive
posted again). Environment actions interleave anywhere: the provider's completions (`CompleteLive`,
`CompleteCancelled`), the client (`ClientSend`, `ClientFin`, `ClientReset`), time (`Tick`), the drain (`Stop`), a
suspension's cancel (`Hangup`: the hang-up watch, its deadline, `kl_async_cancel`), and a producer that
writes to a connection being released (`AppWrite`).

`Bugs = {}` is the code at `d15a0b23`. Every other value selects one or two mutations (the controls).

## Properties

| Property | Kind | Meaning | Control (fails for it) | Witness |
| --- | --- | --- | --- | --- |
| `TypeOK` | invariant | types | | |
| `OpsAccounted` | invariant | `comp_ops` is exactly the number of ops posted and not yet dispatched, and `comp_recv_posted` says whether a receive is (so one receive at a time: a second would count two against one record); a deferred receive is no op and is not counted | `MC_Buggy_CountDeferred` | |
| `NoReleaseWithOp` | invariant | the slot returns to the pool only once no op of its connection can complete | `MC_Buggy_Site2FreesSlot` | `MC_Witness_ClosingWaits` |
| `NoStaleDispatch` | invariant | no completion is dispatched to a slot on the free list | `MC_Buggy_ReleaseIgnoresOps` | `MC_Witness_SlotReused` |
| `NoPostWhileClosing` | invariant | nothing is posted for a closing connection (`comp_closing`). A released slot is not covered: `conn_comp_tlsq_reset` clears `comp_closing` at the release, so no code check refuses a stale producer there; see A2 below | `MC_Buggy_PostIgnoresClosing` | |
| `NoOrphanRead` | invariant | a driven connection waiting for input (a head or a body), not closing, has a receive posted or the carry mark. A paused body read (not modelled) has neither by design: its resume posts it (`kl_internal_http_comp_post_read`), and the sweep releases it at its timeout (http_server_core.c:1080-1093) | `MC_Buggy_DeferNoMark` | `MC_Witness_Site2Deferred` |
| `CancelOnlyHasOp` | invariant | no cancel-only site (:977, :1045) runs on a connection with no op outstanding | `MC_Buggy_NoCarryGuard` (site 2), `MC_Buggy_UndrivenWsNoRecv` (site 1) | `MC_Witness_Site2Op` |
| `QuietCloseHoldsNothing` | invariant | the drain's quiet keep-alive close never cancels (and so ends) a connection whose TLS engine holds a request | `MC_Buggy_TlsKeepAliveNoMark` | `MC_Witness_HeldCarried` |
| `IdleNo408` | invariant | an expired idle slot (no byte of a request received since the accept or the previous response, not marked) is closed with no 408 | `MC_Buggy_IdleSends408` | `MC_Witness_IdleQuiet` |
| `PartialAnswered` | invariant | a slot holding part of its request (plaintext in `read_buf`) is never released by the idle close or by the drain's keep-alive close; its timeout takes the 408 path (queued, best effort) | `MC_Buggy_PartialQuiet` (idle close), `MC_Buggy_DrainPartQuiet` (drain) | `MC_Witness_Part408` |
| `IdleCloseHoldsNothing` | invariant | the idle close never ends a connection whose TLS engine holds a request (its carry mark keeps it from being idle) | `MC_Buggy_IdleTlsKeepAliveNoMark` | `MC_Witness_HeldCarried` |
| `DrivenOnCompletion` | invariant | every connection a completion loop holds is driven by it (`comp_driven`) | `MC_Buggy_UndrivenAccept` | |
| `WsHasOp` | invariant | a WebSocket connection that is not closing always has an op posted | `MC_Buggy_WsNoThenRecv` | |
| `FinKeepsOutput` | invariant | the client's orderly end of input (its FIN, no reset) never cuts off, through the read path, the output still queued for it: `comp_on_read` closes once that output is out (`kl_internal_comp_close_after_output`); only a reset (`rfail`) or a cancel (`rcanc`) closes at once | `MC_Buggy_EofAsFail` (the provider reports the FIN as a failure), `MC_Buggy_EofClosesNow` (the driver closes at once on it) | `MC_Witness_FinDelivers` |
| `Ends` | temporal | every connection the slot takes is released (`FairSpec`) | `MC_Buggy_ClosingNeverReleases`; Limits below | |
| `DrainEndsIdle` | temporal | in a drain, an idle kept-alive connection (holding no part of a request) leaves READING (released, or its next request arrived, whole or in part) with no deadline ever passing (`DrainSpec`); one holding part of a request is not idle and is left to its deadline | `MC_Buggy_DeferNoMarkDrain`; Limit below | |

The witnesses' invariants (`W_*`) are expected to fail: the situation is reachable. Each control's
trace check names the steps of its counterexample (the `\* trace:` line); each config's comment line
says what it shows.

## F4: the cancel-only sites

completion_retire's open question: `kl_internal_comp_post_recv` returns 0 both when a receive was posted and
when it was deferred to the carry pass with nothing posted (completion_http_server.c:105-109), and two
sweep sites call `kl_internal_comp_cancel` without a release and without checking `comp_ops`
(http_server_core.c:977, the WebSocket close timeout of a connection the completion driver does not
drive; :1045, the drain's keep-alive close). Can such a cancel leave a connection waiting for a
completion that never comes (liveness), or release a slot under an outstanding op (safety, against
completion_retire)?

**Conclusion: REFUTED as a defect. Both sites are benign, under the stated assumptions.**

| Site | Case | Reachable at `d15a0b23` | What it relies on | Witness | Control (the guard removed) |
| --- | --- | --- | --- | --- | --- |
| 2 (:1045) | a: an op outstanding | yes | the cancel retires nothing and the site releases nothing (`NoReleaseWithOp`); the cancelled receive completes (completion_retire L2, `CancelledRetires`: this model's `CancelFair`), and `comp_on_read` ends the connection on the failed read (:1321-1334), or, when the cancel lost the race, dispatches the bytes as the next request (`DrainEndsIdle`) | `MC_Witness_Site2Op` (trace `Stop SweepSite2`) | `MC_Buggy_Site2FreesSlot` (the cancel taken as the op's end: `NoReleaseWithOp`); `MC_Limit_CancelNeverRetires` (L2 dropped: `DrainEndsIdle`) |
| 2 | b: deferred, no op | the deferral reaches the sweep, the site does not run | the deferral is visible to the closer: `kl_internal_comp_post_recv` marks it (:107) and site 2 requires `!tc->carry_due` (:1042), so the site is skipped (`CancelOnlyHasOp`); the carry pass then posts the receive (`kl_internal_http_comp_carry_drive`, :1752) and a later sweep cancels it as in case a (`NoOrphanRead`, `DrainEndsIdle`) | `MC_Witness_Site2Deferred` (trace `Resume ReapSend Stop SweepRest`) | `MC_Buggy_NoCarryGuard` (no `!carry_due`: the cancel finds no op, `CancelOnlyHasOp`); `MC_Buggy_DeferNoMark` / `MC_Buggy_DeferNoMarkDrain` (a deferral without the mark: `NoOrphanRead`, and in a drain the connection is never ended, `DrainEndsIdle`) |
| 1 (:977) | a: an op outstanding | **no** | every connection on a completion loop is driven (`DrivenOnCompletion`): `comp_setup_accepted` sets `comp_driven` (completion_http_server.c:1097) before any post, both for the counted listener and the autonomous accept path, and the readiness accept (`server_accept_on_accept`, which does not) is started only when `!completion_loop` (http_server.c:670). The branch above the site (`completion_loop && tc->comp_driven`, http_server_core.c:970) takes every WebSocket connection | `MC_Witness_Site1OpUndriven`, in the hypothetical variant only (trace `Tick SweepSite1`) | `MC_Buggy_UndrivenAccept` (`DrivenOnCompletion`) |
| 1 | b: deferred, no op | **no**, not even in the variant | no deferral in WEBSOCKET (`kl_internal_comp_post_recv` defers only READING and READING_BODY, :105), and a WebSocket connection always has an op posted (`WsHasOp`: the 101's send, then the receive the queue asks for once it is out, `kl_internal_comp_recv_after_output` :604, then the receive each frame's drive posts). `MC_Hyp_UndrivenWs` (ok) runs site 1 and holds `CancelOnlyHasOp`, `NoReleaseWithOp` and `Ends` | none: unreachable | `MC_Buggy_UndrivenWsNoRecv` (site 1 reachable and a WebSocket left with no op: `CancelOnlyHasOp`); `MC_Buggy_WsNoThenRecv` (`WsHasOp`) |

The two traces that decide F4:

- **Site 2, case b** (`MC_Witness_Site2Deferred`): accept; the request arrives and its handler suspends
  (`ReapRecv`); a done_fn completes the suspension and the answer is posted (`Resume`, which marks the
  slot resumed in this iteration); the answer's send completes in the same batch (`ReapSend`):
  `comp_after_send_complete` keeps the connection alive and `kl_internal_comp_post_recv` defers the receive
  (marked, `comp_ops == 0`); the drain starts (`Stop`); the sweep (`SweepRest`) finds the idle kept-alive
  connection with `carry_due` set and does not cancel it. The next carry pass posts the receive; the
  next sweep runs site 2 with that receive outstanding (case a).
- **Site 2 without its guard** (`MC_Buggy_NoCarryGuard`): the same order, and the sweep runs site 2 on
  the deferred connection: `kl_internal_comp_cancel` finds no op (`CancelOnlyHasOp` fails). Nothing else does:
  the mark survives the empty cancel, the next carry pass posts the receive (or, with TLS, reads the
  request the engine holds), and a later sweep cancels the receive as in case a. With the guard
  removed, `DrainEndsIdle`, `QuietCloseHoldsNothing`, `NoReleaseWithOp` and `NoOrphanRead` still hold
  (`MC_Hyp_NoCarryGuard`, ok, TLS, `DrainSpec`). So case b is benign even without the guard: the
  guard keeps the cancel from being issued for nothing.
  What keeps the quiet close off a request the TLS engine holds is the kept-alive TLS connection's mark
  instead of a posted receive (completion_http_server.c:231): its control,
  `MC_Buggy_TlsKeepAliveNoMark`, posts the receive, and site 2's cancel then ends the connection over
  the held request.

What a regression would cost: with a deferral that is not marked (`MC_Buggy_DeferNoMarkDrain`), the
drain's site 2 runs on every sweep, cancels nothing and `continue`s past the idle timeout, so nothing
ends the connection (the lasso `SweepSite2 CarryPass EndRun SweepSite2`); in the server that holds the
drain until its deadline instead of letting it end when the work is done.

Native evidence for site 2 case a: `server_integration.a_drain_closes_idle_keep_alive_connections`
(tests/protocols/http/test_http_server_integration.c) drives a kept-alive connection into a drain and
requires the server to close it and the run to return well before the drain deadline; it ran on the
pollcomp and io_uring completion lanes for this model (see [Evidence](#evidence)). Case b has no
native test of its own: its order (a resume and the answer's completion in one batch, the drain's
start before that iteration's sweep) is the dispatch carry's, whose tests are in
`tests/protocols/http/test_http_dispatch_carry.c`; the model shows the site is skipped there.

**The hypothetical variant.** `Bugs = {"UndrivenAccept"}` accepts connections without `comp_driven`,
which no completion loop does; it exists only to run site 1. It changes nothing else of the completion
machinery, so it says what site 1's cancel would meet, not how an undriven connection would really be
served. With every dispatch outcome it also shows why the variant is not the code:
`kl_internal_http_comp_carry_drive` returns at once for an undriven connection, so a deferred receive would
never be posted and site 2 would then cancel nothing. Its configs are therefore WebSocket only.

## Liveness

Both results are conditional. The fairness and provider-progress assumptions, each on its own:

| Assumption | Formula | Why | Limit (what fails without it) |
| --- | --- | --- | --- |
| the loop runs: the carry pass, the batch's end, the sweep, the dispatch of a completion that arrived | `LoopFair` (weak) | `kl_http_server_run` keeps ticking | `MC_Limit_LoopStops` (`Ends`) |
| a cancelled op completes | `CancelFair` (weak) | completion_retire L2 `CancelledRetires`: pollcomp unconditionally; IOCP under K8; io_uring under K3, K11, K17 (see its Liveness table) | `MC_Limit_CancelNeverRetires` (`DrainEndsIdle`) |
| time passes the slot's deadline | `TickFair` (weak) | the idle, header, body, drain and close-after-output timeouts | `MC_Limit_NoTick` (`Ends`) |
| the application ends a suspension it started | `ResumeFair` (strong: a resume is enabled only during the batch) | `kl_async_complete`, `kl_async_cancel` or the op's deadline; a suspension with none is unbounded by the application's choice (include/keel/async.h:87) | `MC_Limit_NeverResumed` (`Ends`) |

There is **no** fairness for the client: it may never send, never read, never close. Nor for `Hangup`:
`suspended_hangup = CANCEL` is the server's default, but `RESET_ONLY` and `OFF` exist, and where the
loop lacks `KL_EVENT_CAP_HANGUP` the detection is a best-effort sweep. So `MC_Limit_NeverResumed`'s
lasso includes a `ClientFin` after which `Hangup` is enabled and never taken: with the default policy
and a prompt hang-up report the server itself would end that suspension, and the Limit shows only the
case in which neither the application nor the hang-up ends it. A posted
receive completes only when the client sends or ends; a posted send only when it reads. `Ends`
(`FairSpec`: all four) holds because every state that waits on the client has a deadline that ends it
through a cancel (L2). `DrainEndsIdle` (`DrainSpec`: no `TickFair`) holds without any deadline: in a
drain, the idle kept-alive connection is ended by site 2 and the cancel's completion, or by its next
request, never by a timeout. The Limit configs are expected to fail; they are not passing liveness.

## Configs

| Class | Configs | Expected |
| --- | --- | --- |
| the code at `d15a0b23`, safety | `MC_Main_Safety`, `MC_Main_Safety_Tls` (subset); `MC_Main_Deep`, `MC_Main_Deep_Tls` (full) | ok, every safety property |
| liveness | `MC_Live_Ends`, `MC_Live_Ends_Tls`, `MC_Live_DrainEndsIdle`, `MC_Live_DrainEndsIdle_Tls` (subset); `MC_Live_EndsDeep_Tls`, `MC_Live_DrainDeep_Tls` (full) | ok |
| the variants (not production) | `MC_Hyp_UndrivenWs` (site 1 reachable), `MC_Hyp_NoCarryGuard` (site 2 without `!carry_due`) | ok |
| controls | `MC_Buggy_*` (one mutation each, two for `MC_Buggy_UndrivenWsNoRecv`) | the named property fails |
| limits | `MC_Limit_*` (the code at `d15a0b23`, one assumption dropped) | the named property fails |
| witnesses | `MC_Witness_*` | the situation is reachable |

## Correspondence at d15a0b23

Every file the `Models:` block names was reviewed against the spec at `d15a0b23`; the notes are in
`model-sync.txt`. The decisions that carry the model:

| Source | Spec |
| --- | --- |
| `kl_internal_comp_post_recv` (completion_http_server.c:100-115): `comp_closing` refuses; a READING or READING_BODY connection resumed in this iteration is marked and 0 is returned before `comp_ops++`; else `comp_ops++`, the raw post, `comp_recv_posted = 1`, rolled back on failure | `KlPostRecv` |
| `kl_internal_comp_post_send` / `_sendfile` (:117-143), `comp_tlsq_kick` (:375, one send in flight), `kl_internal_comp_queue_write` (:479, refuses `comp_closing`) | `QueueSend` |
| `comp_setup_accepted` (:1084): the acquire, `kl_internal_http_conn_carry_clear` (:1096), `comp_driven = 1` (:1097), the first receive (:1137) | `Accept` |
| `comp_on_read` (:1306): `comp_recv_posted = 0`, `comp_ops--`, a closing connection released by its last completion (:1310-1312), the peer's end (:1321-1334), CLOSED (:1339-1342), the DRAINING branches (:1376-1420), the dispatch of READING (:1460) and READING_BODY (:1458), WebSocket's drive (:1454) | `OnRead`, `DoneClosing` |
| `comp_on_write` (:1584), `comp_tls_on_write` (:1470): `comp_ops--`, the closing release (:1587-1589), a failed send closes (:1591), `comp_after_send_complete` (:225), `comp_tlsq_settle` (:412: then_close, then_recv) | `OnWrite`, `AfterSendComplete` |
| `comp_after_send_complete`'s READING arm (:227-233): TLS marks, plaintext posts (or defers) unless a receive is posted; the drain forces keep-alive off (`conn_send_complete`, http_connection.c:1742) | `AfterSendComplete` |
| `kl_internal_http_comp_resume` (:1636-1658) after `kl_async_complete` marked the slot resumed (async.c:487) | `Resume`, `DoResume` |
| `kl_internal_http_server_carry` (http_server_core.c:720-734): `carry_iter++`, a marked drivable slot cleared and driven once; `kl_internal_http_comp_carry_drive` (completion_http_server.c:1747-1776) | `CarryPass`, `CarryDrive`, `Drivable` |
| `kl_internal_http_server_conn_release` (http_server_core.c:818-854): the mark cleared (:821), a closing connection returns (:825), the suspension cancelled (:831), `comp_ops > 0` sets `comp_closing` and cancels (:833-836), else `kl_internal_http_conn_release` (http_connection.c:314; `conn_comp_tlsq_reset` zeroes `comp_ops` and `comp_closing`, :150) | `Release`, `FreeSlot` |
| the sweep (:881-1139), in its order for one slot: close-after-output's timeout (:907), CLOSED / SUSPENDED skipped (:912-916), DRAINING's deadline (:930-933), WebSocket (:952-972), the drain's keep-alive close (:1028-1038), the 408 (:1083-1117), the body release (:1077-1080), the guarded cancel (:1130-1133) | `SweepSite1`, `SweepSite2`, `SweepRest` (`SweepConn`, `Timeout408`) |
| `kl_internal_comp_cancel` (completion_dispatch.c:87): every op of the descriptor; it retires nothing | `Cancel` |

### Guards and what enforces them

| Action | Guard (a transition the spec prohibits) | Enforced by, or assumed |
| --- | --- | --- |
| `Release` | the slot returns only with `comp_ops == 0` | http_server_core.c:833-837 (`MC_Buggy_ReleaseIgnoresOps`) |
| `ReapRecv`, `ReapSend` | a closing connection is released by its last completion, not before | completion_http_server.c:1310-1312, :1587-1589 (`MC_Buggy_ClosingNeverReleases` for the release) |
| `KlPostRecv` | a deferred receive is marked and not counted | :105-110 (`MC_Buggy_DeferNoMark`, `MC_Buggy_CountDeferred`) |
| `SweepSite2` | not on a marked connection | :1029 (`MC_Buggy_NoCarryGuard`: an empty cancel; liveness and held input are kept by the mark, see F4) |
| `SweepSite2` | cancel only: never releases | :1031-1032 (`MC_Buggy_Site2FreesSlot`) |
| `SweepSite2` | not on a slot holding part of its next request | `kl_internal_http_conn_idle` (http_connection.c): `read_len`, which every plaintext append of a READING connection grows (readiness: a read that returned bytes; completion: a plaintext receive, or `comp_tls_drive`'s decrypted append) and from which no received byte is dropped while READING but by the keep-alive reset (`comp_tls_drive_once` at a completed handshake and `kl_internal_http_comp_resume` in READING also set it to 0, but find it already 0) (`MC_Buggy_DrainPartQuiet`) |
| `SweepRest` (`IdleClose`) | an expired idle slot is released, never sent a 408 | the sweep's `timed_out` branch tests `kl_internal_http_conn_idle` before the 408 (`MC_Buggy_IdleSends408`) |
| `SweepRest` (`IdleClose`) | a slot holding part of its request is not idle (its timeout is the 408) | `kl_internal_http_conn_idle`'s `read_len` test (`MC_Buggy_PartialQuiet`) |
| `SweepRest` (`IdleClose`) | a slot whose TLS engine holds a request is not idle | its carry mark (`kl_internal_http_conn_idle` tests `carry_due`), as for site 2 (`MC_Buggy_IdleTlsKeepAliveNoMark`) |
| `AfterSendComplete` | a kept-alive TLS connection is marked, not posted | :231 (`MC_Buggy_TlsKeepAliveNoMark`) |
| `Accept` | `comp_driven` set before any post; no other acquire on a completion loop | :1097; http_server.c:669 (`MC_Buggy_UndrivenAccept`) |
| `Dispatch` (`ws`) | the receive after the 101 is asked for | `kl_internal_comp_recv_after_output` (:604) (`MC_Buggy_WsNoThenRecv`) |
| `QueueSend`, `KlPostRecv` | nothing posted while `comp_closing` | :101, :118, :138, :481 (`MC_Buggy_PostIgnoresClosing`) |
| `QueueSend` | one send in flight | `comp_tlsq_kick` (:376); a direct response waits for an idle queue (`comp_tlsq_then_send`, :776) |
| `CarryPass` | a new iteration ends "resumed in this iteration"; a closing, SENDING, SUSPENDED, DRAINING or CLOSED slot is not driven | :721 (`carry_iter++`), `kl_internal_http_conn_carry_drivable` (:690); dispatch_carry's `SubsequentIteration` |
| `EndRun` | the batch dispatches every completion queued before it ends | `kl_internal_comp_run` dispatches all `kl_internal_comp_drain` returned (up to 64; one slot here) |
| `CompleteLive`, `CompleteCancelled` | one completion per op, after its post; a cancel completes nothing by itself | **assumed**: completion_retire G1, G3 |
| `Accept` | a slot is reused only with no op of its last connection outstanding | `NoReleaseWithOp`, and completion_retire G2 / G6 |

## Assume-guarantee

Three kinds of evidence, kept apart: this model (safety at its bounds, liveness conditional on its
stated assumptions), the native tests, and code review (the guard table). The model does not show
that the C code implements the mechanism.

### What this model assumes (from completion_retire)

| # | Assumption | completion_retire's property, and the configs that discharge it | Used by |
| --- | --- | --- | --- |
| A-M1-G1 | One terminal completion per op, and only for an op that was posted: `comp_on_read` / `comp_on_write` run once per counted op | `RetireAtMostOnce`, `RetireOnTermination` through `CoreRefinement`: `MC_IOU_Recv`, `MC_IOU_Send`, `MC_IOU_RecvSend`, `MC_IOCP_RecvSend`, `MC_PC` (and every backend safety config) | `CompleteLive`, `CompleteCancelled` happen once per op; `OpsAccounted` |
| A-M1-G2 | No completion after the slot returned to the pool while its count is respected, nor after `kl_event_ctx_free` began | `NoStaleDispatch`, `NoDispatchAfterClose`: `MC_IOU_ReuseSlot`, `MC_IOCP_ReuseSlot`, `MC_PC_ReuseSlot`, `MC_Buggy_DispatchToReleasedSlot` (its control) | `NoStaleDispatch` holds given `NoReleaseWithOp` |
| A-M1-G3 | A cancel completes nothing: the op's own completion still comes | `AckWithoutRetirement`: every backend safety config; controls `MC_Buggy_ReclaimOnEnoent`, `MC_Buggy_ReclaimOnAck` | `Cancel` only marks; the sites never release on it (`MC_Buggy_Site2FreesSlot` is what treating it as the end does) |
| A-M1-G4 | A cancelled op is eventually completed, conditionally | `CancelledRetires` (L2): `MC_Live_IOU_CancelRecv`, `MC_Live_IOU_CancelSend`, `MC_Live_IOCP_CancelRecv`, `MC_Live_IOCP_CancelPartial`, `MC_Live_PC_CancelRun`; under io_uring K3, K11, K17 and IOCP K8 (its Limits: `MC_Limit_IOU_CancelIgnoredRun`, `MC_Limit_IOU_RingUnenterableRun`, `MC_Limit_LaterBatchMiss`, `MC_Limit_IOCP_NoPacketRun`) | `CancelFair`; both liveness results inherit its conditions (`MC_Limit_CancelNeverRetires`) |
| A-M1-G6 | A completion names the slot's stream of the connection that posted it | `IdentityAcrossReuse`: `MC_IOU_ReuseToken`, `MC_IOCP_ReuseToken`, `MC_PC_ReuseToken`, `MC_Witness_RecordAddressReused` | the op record belongs to the slot |
| A-M1-EOF | A receive reports how its input ended per the completion.h `KL_COMP_READ` contract: the client's FIN (with nothing unread) as an orderly end (ok=1, no bytes: `reof`), a reset or any other error as a failure (ok=0: `rfail`), a cancel as a failure (`rcanc`) | not modelled by completion_retire (it models op lifetime, not results): each backend's normalisation and its tests, `src/event_iouring.c` (`iou_complete`), `src/event_pollcomp.c` (`pc_complete`), `src/event_iocp.c` (the READ status), `integrations/platform/lwip/lwip_raw_glue.c` (`kl_lwr_next_readable`, `raw_eof_test`), `integrations/platform/uefi/event_efi.c` (the mock harness's FIN and reset cases); end to end, `test_completion_output` (`completion_output.a_half_close_while_*`) on the pollcomp, io_uring and IOCP lanes | `CompleteLive`'s `EndResult` (control `MC_Buggy_EofAsFail`); `FinKeepsOutput` |
| A-M1-RACE | A cancelled op may still complete with what it did before the cancel took (io_uring: -EALREADY, then the op's own result; IOCP: a read that completed before `CancelIoEx` reports success, completion_http_server.c:1336-1338); pollcomp's abort pass reports a cancelled op as failed | completion_retire's K2 and the IOCP cancel semantics; `MC_Witness_CancelRace`, `MC_Witness_EalreadyFirst` (io_uring) | `CompleteCancelled` may return the bytes, or the client's end when the cancel lost the race to it (`reof` after a FIN, `rfail` after a reset); `DrainEndsIdle` then leaves READING by the dispatch |

completion_retire's G5 (the pool is freed only after `kl_event_ctx_free`) is `server_teardown`'s and is
not used here: this model has no server free.

### What this model guarantees

To completion_retire (its A1 to A3, which it lists as comp_conn's to show; A4 is `server_teardown`'s):

| # | completion_retire's assumption | Shown here by |
| --- | --- | --- |
| A1 | `comp_ops` equals the ops posted and not yet complete; a slot returns to the pool only with `comp_ops == 0`; a deferred receive is not counted and is not an op | `OpsAccounted` (control `MC_Buggy_CountDeferred`), `NoReleaseWithOp` (control `MC_Buggy_Site2FreesSlot`) |
| A2 | a closing connection posts nothing; the release clears a carry mark; no completion lands on a released slot | **Closing only**: `NoPostWhileClosing` (control `MC_Buggy_PostIgnoresClosing`). `Release` and `FreeSlot` clear `carry`, and `Accept` clears it again (:1096); the driver itself posts nothing for a released slot (the carry pass skips a CLOSED slot, `kl_internal_http_conn_carry_drivable`; a completion of a released slot does not exist, `NoStaleDispatch`, which is completion_retire's `NoLateCallback` from this side). **Not shown here: a stale producer** (a timer or a done_fn of an ended suspension) writing to the response of a released or re-acquired slot. `comp_closing` is 0 again after the release, so no code check refuses it; it is excluded by the caller's contract: the slot's response is used outside a frame only through `kl_async_conn(token)`, which is NULL once the suspension ended, and the pointer must not be kept (include/keel/async.h:129-135, :280-284); `on_cancel` runs before the slot returns (http_server_core.c:831) and must not write to the response (async.h:251-252); the request API refuses a released slot (`req._server_ctx = NULL`, http_connection.c:366). A caller obligation, not a model result |
| A3 | one receive at a time into `read_buf[0]` | **Over the modelled paths only**: `OpsAccounted`'s count (a second receive would count two against the one record). The model never has a receive posted while SENDING, so the `comp_recv_posted` checks that guard it on the way back to READING (completion_http_server.c:232 `comp_after_send_complete`, :1646 `kl_internal_http_comp_resume`, :1752 `kl_internal_http_comp_carry_drive`) are never exercised: a mutation that drops them survives. The path that makes them matter, the rejected request's discarding receive posted while the answer is sent (`reject_discard`, :765-768, :1365), is not modelled. A-SC1 (sends from backend copies) stays a backend fact |

To `slot_pool` (M7):

| # | Guarantee | Property and configs |
| --- | --- | --- |
| G-SP1 | A slot goes back to the pool (`kl_internal_http_conn_release` through `kl_internal_http_server_conn_release`) only when no op of its connection is outstanding; a release requested earlier waits for the last completion (`comp_closing`) | `NoReleaseWithOp` (`MC_Main_*`; control `MC_Buggy_Site2FreesSlot`; witness `MC_Witness_ClosingWaits`) |
| G-SP2 | No completion is dispatched to a slot on the free list, so the next acquire of the slot never sees its previous connection's completion | `NoStaleDispatch` (control `MC_Buggy_ReleaseIgnoresOps`; witness `MC_Witness_SlotReused`) |
| G-SP3 | A released slot is clean for its next acquire: `comp_ops == 0`, not closing, no carry mark | `FreeSlot`, `OpsAccounted` on the next tenant, `MC_Witness_SlotReused` |
| G-SP4 | Every slot taken is eventually returned (the lease's credit comes back), under the four assumptions of [Liveness](#liveness); in a drain, an idle kept-alive slot is returned without its timeout | `Ends`, `DrainEndsIdle` (Limits as listed) |
| G-SP5 | Every slot a completion loop holds is driven by it, so the sweep's undriven branches (the WebSocket and HTTP/2 cancels and releases for `!comp_driven`) do not run there | `DrivenOnCompletion` (control `MC_Buggy_UndrivenAccept`) |

What slot_pool must still show itself: the pool's free list and credits, the lease's single release,
and that `kl_internal_http_conn_acquire` hands out only a slot on the free list.

## Bounds and abstraction

- One slot, `MaxTenants` connections through it (2; 3 in the deep configs).
- `MaxReq` client sends per connection (2; 3 deep): a request head, a body, a frame, a drain's chunk.
  TLS may send two requests at once; the engine then holds the second (`held`).
- One op of each kind at a time (`comp_recv_posted`, the queue's one send in flight); sends, sendfile,
  splice and the output queue's runs are one kind.
- Time is one boolean per slot: the deadline that applies in its state has passed. Progress, the
  keep-alive reset, the resume, a close-after-output and a drain's start restart it.
- `pending()` of the TLS engine is taken as reporting nothing (it cannot see whole records held as
  ciphertext), so site 2's `pending()` condition never protects held input: only the mark does.
- A resume is modelled during the batch. One after the sweep (a timer, an async deadline) leaves the
  carry pass the same marked slot as a resume during the batch whose sweep did nothing to it.
- A handler that completes its own suspension inside its frame, or one run by the carry pass, is a
  suspension resumed in the same iteration: the same mark.
- **Over-approximation:** `Accept` is not gated on the drain. The code refuses a connection whose
  accept completes during a drain (completion_http_server.c:1236-1240 on the counted listener,
  :1248-1251 on the autonomous path), so the model has more behaviours than the code: a connection
  taken while draining. Every property still holds over them.
- **The TLS 408 into DRAINING with no receive posted.** A body whose receive was deferred (marked) and
  that times out is answered 408 into DRAINING through `kl_internal_http_comp_tls_finish(s, tc, 1)`, which
  sends and settles but posts no receive (`Timeout408`). Nothing then reads the client: the drain ends
  at its deadline (the sweep's DRAINING branch, `Release`). The model matches the code here; it is a
  drain that only waits, not a lost connection (`Ends` covers it through `TickFair`).

## Not modelled

- More than one slot, the listener and its credits, pool exhaustion (`slot_pool`'s).
- The backends (completion_retire's), the server free and `kl_event_ctx_free` (`server_teardown`'s).
- HTTP/2 (its own sweep branch and its `kl_internal_comp_recv_alongside_output`), the PROXY header, the TLS
  handshake, the TLS close_notify and half-close (`h2_linger`'s), the read-side pause and
  `kl_internal_http_comp_post_read`, the rejected request's discarding receive while it is answered
  (`reject_discard`), the bytes of a partial request head (only that part arrived, `part`, is
  modelled, not how much, nor the one ignored empty line), the paused or parked body that the
  sweep releases with nothing posted, the 408 on a streamed answer (`kl_internal_http_comp_resume` from the
  sweep).
- WebSocket frames and their output backpressure beyond one send at a time; the close timeout is the
  slot's deadline.
- The io_uring hang-up watch of a suspended connection (completion_retire's A-CC1 caveat 3: not
  counted in `comp_ops`, removed before any release).
- A SUSPENDED connection with a send in flight: a suspended streamed response whose producer writes
  (the writable edge, `comp_stream_edge_idle`, completion_http_server.c:1663, and `comp_tls_on_write`'s
  SUSPENDED branch). Here a suspension holds no op; only a closing connection's producer writes
  (`AppWrite`, refused).
- A stale producer writing to a released or re-acquired slot (a caller obligation; see A2).
- The drain's own progress (`kl_internal_http_server_drain_progress`, http_server_core.c:1205-1223): the
  WebSocket `drain_close`, the listener's close, and the run's stop once no connection is active
  (`active == 0`, :1218-1222) or at the drain deadline. `draining` here is only the flag the sweep and
  `conn_send_complete` read; the run never stops.
- The rejected request's discarding receive while its answer is sent (`reject_discard`), and with it a
  receive posted while SENDING (see A3).

## Evidence

See [Tiers and timing](#tiers-and-timing) for the runs. The native test named in F4 ran on an x86-64
Linux host in a private network namespace, built with `BACKEND=pollcomp` and with `BACKEND=iouring`:
the `server_integration.a_drain*` cases passed on both (5 of 5 each).

## Tiers and timing

See [`tiers.txt`](tiers.txt): 39 configs in the subset, 4 more in the full tier (the deep bounds).
The end-of-input configs (two controls, one witness) and the client's reset as an action of its own
(`ClientReset`) were added after the timings below.
The idle-close configs (four controls, two witnesses) and the `part` outcome of a READING receive
were added after the timings below; the full tier then ran in about 49 s on an Apple M-series host
at 6 jobs (JDK 27), so the timings below are a lower bound.
Every claim a full-only config makes is made by a subset config under the same `Tls` setting.

**This model's own cost: about 21 s for its full tier (34 configs) and about 16 s for its subset (30
configs), at 4 jobs.** Measured CI-like (`tools/check_tla.sh` on an x86-64 Linux host, pinned to 4
CPUs, `TLC_JOBS=4`, `TLC_HEAP_MB=2558`, TLC 1.7.4, JDK 21, one run at a time):

| Run | Configs | Wall |
| --- | --- | --- |
| this model, subset | 30 | 16.1 s |
| this model, full | 34 | 21.1 s |
| whole tree, subset, `d15a0b23` | 358 | 748.2 s |
| whole tree, subset, with this model | 388 | 775.5 s (+27.3 s) |
| whole tree, full, `d15a0b23` | 439 | 1030.0 s |
| whole tree, full, with this model | 473 | 1040.1 s (+10.1 s) |

The whole-tree deltas are within run-to-run noise: the runs ran one after the other on the same
CPUs, and an earlier draft of this model measured +26.2 s and +25.1 s for the same two tiers. Both
whole-tree tiers stay far inside `tla.yml`'s step limits (50 minutes for the subset, 70 for the
full tier). The
slowest config is `MC_Live_EndsDeep_Tls` (about 8 s); none needs a `\* timeout:` allowance.

## Regression tests

- `MC_Witness_Site2Op`, `MC_Buggy_Site2FreesSlot`, `MC_Limit_CancelNeverRetires`:
  `server_integration.a_drain_closes_idle_keep_alive_connections` (a drain closes an idle kept-alive
  connection, and the run returns, well before the drain deadline).
- The carry's deferral and its mark: `tests/protocols/http/test_http_dispatch_carry.c` and
  dispatch_carry's TLA+ model.
- `MC_Buggy_IdleSends408`, `MC_Buggy_PartialQuiet`, `MC_Witness_IdleQuiet`, `MC_Witness_Part408`:
  `tests/protocols/http/test_timeout.c` (`idle_connection`, `keepalive_idle_timeout`,
  `idle_closes_quietly_partial_head_gets_408`, `keepalive_partial_next_head_gets_408`,
  `keepalive_lone_empty_line_is_still_idle`) and `tests/protocols/http/test_tls_integration.c`
  (`idle_keepalive_closes_without_a_response`, `a_partly_received_record_is_not_idle`), run on every
  loop (the completion loops through `BACKEND=pollcomp`, `iouring`, `iocp`).
- `MC_Buggy_EofAsFail`, `MC_Buggy_EofClosesNow`, `MC_Witness_FinDelivers`:
  `tests/protocols/http/test_completion_output.c`
  (`a_half_close_while_the_answer_is_queued_delivers_it`,
  `a_half_close_while_a_rejected_body_is_discarded_delivers_the_answer`), on the pollcomp, io_uring
  and IOCP lanes; reverting a backend's end-of-input encoding (the FIN as ok=0) fails both.
- The other controls have no dedicated test.
