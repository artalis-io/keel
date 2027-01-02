# completion_retire: retiring posted completion operations

What a completion backend owes every operation (op) it posts, from the post to the release of every
byte the op can reach, and how each of the three completion backends (io_uring, IOCP, pollcomp)
meets it, or where it does not. Five modules:

| Module | Role |
| --- | --- |
| [`CompletionCore.tla`](CompletionCore.tla) | **The obligations**, stated once, with no backend mechanism: the per-op lifecycle facts, the identity facts, and the safety properties S1 to S8 over them. Its `Next` is a relation every backend step must satisfy |
| [`CR_Common.tla`](CR_Common.tla) | What the backends share: the op layouts, the user-space record of an op, the `KlCompLife` tokens, the loop's phase, the HTTP slot, the record addresses, and the actions no backend owns (the owner's token release and re-creation, the HTTP sweep's release, the pool free, the teardown entry points) |
| [`CR_IoUring.tla`](CR_IoUring.tla) | io_uring: SQEs, the kernel's consumption at `io_uring_enter`, the cancel's neuter of its op's queued SQE (#565), `ASYNC_CANCEL` and its answers, the same-batch miss, -EBADR, the close's neuter / cancel rounds / bound / retention, a fork()ed child |
| [`CR_Iocp.tla`](CR_Iocp.tla) | IOCP: overlapped ops and their packets, `CancelIoEx`, #563's send mark, the quiescing drop set, probes whose packets go to another port, pipe ops that queue their own packet, the close's stall budget and probe retention |
| [`CR_Pollcomp.tla`](CR_Pollcomp.tla) | pollcomp: user-space ops completed inside the drain's step, the abort pass, the close's one-step free |

Each backend module has **its own transitions** (no transition is forced to look like another
backend's) and maps its state onto the core's variables with an `INSTANCE CompletionCore WITH ...`
(`C` in each module). A backend config checks `PROPERTY CoreRefinement` (`C!Spec`): every reachable
backend step is a step the obligations allow. The safety properties are checked through the same
mapping as invariants (`NoReclaimWhileAccessible == C!NoReclaimWhileAccessible`, ...), each with its
own negative control. The spec's `Models:` blocks (one per module) and action maps tie each action to
its source; every line number below is at `1ea68028` unless its section or row names another tree.

The MAIN-based async upload continuation has a separate
[scoped owner-correspondence review](upload-owner-review.md). It preserves this model's connect
retirement seams; this model does not verify the new upload scheduling or producer-work budget.

## What `Bug = "none"` is

`Bug = "none"` is the code at `26a31684`. Every other `Bug` value selects one regression (the
controls, below). Every io_uring config states in a `\* variant:` line the code it starts from:
current production, or the historical cancel below (a mutation starts from current production).

**io_uring's cancel neuter (#565, `8fa2620e`) is on main**: `iou_comp_cancel` and
`iou_comp_cancel_dgram` first rewrite the cancelled op's own unconsumed SQE as a NOP keeping its
user_data (`iou_neuter_unconsumed(st, o, 0)`), and only then queue the `ASYNC_CANCEL`. Its guard is
unconditional in `CR_IoUring`'s `Cancel`, and `Bug = "NoCancelNeuter"` removes it: the cancel as it
was before #565 (`9f64a984`), a historical mutation, never current production. Before #565 a cancel
could share its submission batch with its op's still-queued SQE: that request then started after its
cancellation was requested (`CancelNoRenewal`), the cancel could be answered -ENOENT while the op ran
on, never retired at run time (`CancelledRetires`, the environment's same-batch miss, K16), and a
queued request whose owner closed its descriptor right after the cancel, with the loop running on,
could still run (`QueuedStayInert`). The configs that showed those failures on the earlier code are now the
`MC_Buggy_NoCancelNeuter*` controls. On current production the safety claims hold through the
refinement, and `CancelledRetires` (liveness L2, not part of the refinement) holds under its stated
assumptions K3, K11 and K17 (see "io_uring: the refinement on current production" and "Liveness").

IOCP's #563 (`send_cancelled`) is on main the same way: its guard is unconditional (`IocpSendMark`),
and `Bug = "IocpNoSendCancelled"` removes it.

## The lifecycle facts

Per op, five facts, kept apart and each a separate core variable:

| Fact | Core variable | io_uring | IOCP | pollcomp |
| --- | --- | --- | --- | --- |
| cancellation requested | `creq` | `kl_internal_comp_cancel` / `_dgram` marked it (`aborted`), the accept shutdown or the close's cancel / neuter pass reached it (`creqg`) | `iocp_comp_cancel` / `_dgram` / `kl_internal_comp_pipe_cancel`, the accept shutdown, the close's `CancelIoEx` pass | `pc_comp_cancel` marked it, the accept shutdown |
| cancellation acknowledged | `cack` | the kernel answered its `ASYNC_CANCEL` (0, -EALREADY, -ENOENT, the same-batch miss included: `cans`) | `CancelIoEx` returned (its answer is not consulted by the code) | the synchronous cancel returned |
| original operation completion | `ocomp` | its own terminal CQE reaped (a NOP's included), a watch's arm fired | its own packet dequeued (a self-queued one included) | `pc_complete` delivered its result |
| logical retirement | `nret` | the op left `st->ops` with a terminal outcome (event, drop, quiet retire, free) | left the registry the same way | left `st->ops` the same way |
| physical reclamation | `recl` | the op record, send copy, msghdr, buffer block, watch record freed | the op record freed | the op record freed |

Around them: `posted`, `exposed` (ever handed to the provider), `acc` (provider-accessible now: the
provider may read or write the op's storage, or deliver a completion naming its record), `kept`
(retained: the backend gave up establishing retirement and keeps the storage for the life of the
process; **retained is not retired**), `cfree` (the caller storage the op targets, a stream's
`read_buf` or a token-pinned receive buffer, was released), `href` (it holds a `KlCompLife`
reference).

`acc` per backend:

| | io_uring | IOCP | pollcomp |
| --- | --- | --- | --- |
| accessible | an SQE queued in a live ring (it will be consumed, as itself or as a NOP naming the record), a request in the kernel, a CQE not yet reaped | an issued op, a probe whose packet went to another loop's port (that port's drain reads the record), a packet on this port not yet dequeued | never: the I/O runs inside the drain's own step |

**Identity**, limited to what retirement needs (the slot pool is `slot_pool`'s):

- **physical addresses**: the op record address a completion carries (io_uring user_data, IOCP
  `OVERLAPPED`), and the address of a `KlCompLife` token. Both are reused: a later op takes a
  reclaimed record's address (`NAddr` smaller than the number of ops), a new token is created at the
  address of one `on_final` freed (`OwnerRecreate`);
- **logical op identity**: the model's op index, never reused;
- **slot tenancy**: the HTTP connection slot's tenant (`Gen`): after the sweep's release the slot,
  and its `read_buf`, belong to the next tenant, whose receive is a different logical op.

`rid` says a tracked op's record address still names it; `tid` says the token address an op holds a
reference through still names the token it retained; `sdisp` records a completion dispatched to a
released or reused slot; `uar` a use of reclaimed storage.

## The obligations (safety)

Each is a state invariant of the core, implied by its transitions (checked on the core itself:
`MC_Core_One`, `MC_Core_Two`), and checked on each backend through its mapping.

| # | Property | Meaning | Controls (Buggy) | Witnesses |
| --- | --- | --- | --- | --- |
| S1 | `RetireAtMostOnce` | at most one retirement per op, unconditionally | `MC_Buggy_RetireNoUnlink` (pollcomp: the abort pass frees without unlinking; the close frees again) | |
| S1 | `RetireOnTermination` | a retirement only on confirmed termination of the provider's access: the op's own completion observed (or a legitimate synchronous one, IOCP's self-queued packet, pollcomp's `pc_complete`), or the op never reached the provider (a pollcomp cancel). An op that never became accessible needs no completion | `MC_Buggy_RetireOnCancelCqe` (retired on its cancel's CQE), `MC_Buggy_FreeBeforeRetire` (freed with its CQE queued) | `MC_Witness_PcRetiredUnexposed`, `MC_Witness_PipeSelfQueuedRetired` |
| S2 | `NoReclaimWhileAccessible` | nothing the provider can reach is reclaimed or released: backend storage or caller storage | `MC_Buggy_PreFixClose` (kept), `ReleaseOnDrop`, `FreePastBound`, `RetainLetsCallerFree`, `RetainReleasesLife`, `SweepReleasePosted`, `IocpGiveUpAny` | `MC_Witness_RetainedPastBound`, `MC_Witness_LifePinned` |
| S3 | `AckWithoutRetirement` | an acknowledged cancel of an op that reached the provider and whose own completion was not observed neither retires it nor lets its storage go: **an acknowledgement alone authorizes nothing**. Checked on its own, though S1 and the core's reclamation rule imply it | `MC_Buggy_ReclaimOnEnoent` (io_uring, **S3 alone**: an -ENOENT answer for a request whose CQE was dropped taken as the op's end and its record freed; the op is acknowledged, not accessible and its completion never observed, so S2 holds on that trace); `MC_Buggy_ReclaimOnAck` (IOCP: the record freed once `CancelIoEx` reports the I/O found; it breaks S2 on the same trace too) | `MC_Witness_AckWhileAccessible` (io_uring), `MC_Witness_IocpAckWhileAccessible`, `MC_Witness_Cancel0First`, `MC_Witness_EalreadyFirst`, `MC_Witness_SameBatchMiss` |
| S4 | `NoUseAfterReclaim` | the provider never touches reclaimed storage, no reaper reads a completion through a freed record | `MC_Buggy_PreFixCloseAccess` (the PreFixClose mutation: the kernel then writes the freed storage), `MC_Buggy_PcSweepReleasePosted` (pollcomp: the drain's read lands in the next tenant's buffer) | |
| S4 | `NoStaleDispatch` | no completion is dispatched to a released or reused target (the slot's next tenant) | `MC_Buggy_DispatchToReleasedSlot` (the SweepReleasePosted mutation) | `MC_Witness_SlotReusedAfterRetire`, `MC_Witness_SweepReleaseRetired` |
| S5 | `RetentionNotRetirement` | a retained op is not retired, keeps all its storage and its token reference, and only a backend-owned op may be retained (io_uring: not a stream receive; IOCP: only a probe; pollcomp: none) | `MC_Buggy_RecvRetainedAtBound` (the RetainLetsCallerFree mutation: a stream receive retained) | `MC_Witness_RetainedPastBound`, `MC_Witness_ProbeLeaked`, `MC_Witness_StallRetained` |
| S6 | `IdentityAcrossReuse` | a tracked or retained op is the one its record address names; a reference an op holds names the token it retained | `MC_Buggy_TokenNoRefAtPost` (the post takes no reference: `on_final` frees the token under the op) | `MC_Witness_RecordAddressReused`, `MC_Witness_TokenAddressReused`, `MC_Witness_SlotReusedAfterRetire` |
| S7 | `CancelNoRenewal` | once its cancellation is requested, no request of the op starts in the provider again | `MC_Buggy_RepostAfterAbort`, `MC_Buggy_IocpNoSendCancelledRenewal`, `MC_Buggy_NoCancelNeuter` (io_uring, the cancel before #565) | |
| S7 (io_uring parts) | `NoCancelBehindLiveSqe`, `NoSameBatchMiss` | no cancel is queued behind a live SQE of its own op (`\A o : csq[o] # "sqb"`), and no cancel is answered by the same-batch miss (`\A o : cans[o] # "miss"`): the cancel's neuter (#565). Backend-level invariants of `CR_IoUring`, checked in every `MC_IOU_*` safety config | `MC_Buggy_NoCancelNeuterSqb`, `MC_Buggy_NoCancelNeuterMiss` (the cancel before #565) | `MC_Witness_SameBatchMiss` (before #565) |
| S8 | `NoDispatchAfterClose` | no event is dispatched once the close began | `MC_Buggy_DrainInClose`, `MC_Buggy_RetireDispatches` | |
| S8 | `QueuedStayInert` | a request queued before its descriptor was closed never runs (io_uring parts: `NoStaleExec`, `NoStaleListenAccept`, `NoStaleFlush`, `NoStaleOwnerClose`) | `MC_Buggy_NoCancelNeuterDelClose` (the obligation; io_uring, the cancel before #565); the parts: `MC_Buggy_NoNeuter`, `MC_Buggy_ShutdownNoNeuter`, `MC_Buggy_NoTeardownFence`, `MC_Buggy_NoCancelNeuterStaleDelClose`, `MC_Buggy_CloseUncancelledConnect` (the client's close of a connecting descriptor with no delete and no cancel, before 297b8c1a) | `MC_Witness_QueuedAtTeardown`, `MC_Witness_NeuterNop` |
| S8 | `ChildNoInterference` | a fork()ed child's teardown neither cancels a parent request nor takes a parent completion | `MC_Buggy_ChildNoGuard`, `MC_Buggy_ChildRetiresAsOwner`, `MC_Buggy_ChildPostsShared` | `MC_Witness_ChildPostRefused`, `MC_Witness_ChildFreeParentLive` |
| | `ClosedOutcome` | a returned close left every posted op retired or retained, never freed unretired and never left behind | `MC_Buggy_CloseAbandons` (past the bound the close returns with a stream receive still tracked, neither retired nor retained) | `MC_Witness_ProbeLeaked` |

**Design notes.** The S4, S7 and S8 ghosts (`uar`, `sdisp`, `renew`, `dac`, `sexec`, `intf`) are
raised by the backends' steps where the bad thing happens; on the core they never change, so there
those properties are definitional, and their content is in where each backend raises them (the
controls show each raise is reachable under its mutation). pollcomp's `acc` is always FALSE (the I/O
runs inside the drain's own step), so S2 and S3 hold trivially there; pollcomp's S4 is not trivial
(`MC_Buggy_PcSweepReleasePosted`). `Cancel` acts on one op, while `kl_internal_comp_cancel` cancels every op
of the descriptor: each layout has one op per descriptor (K13), so the per-op cancel is the same
behaviour there, and a cancel of several ops at once is the same steps in some order (a sound
over-approximation). io_uring's `Submit` ignores the -EBADR latch (`cqd`): a drain that fails after
it no longer submits in the code; letting the model submit anyway only adds behaviours.

Backend-level properties, outside the core: `LifeBalance` (`KlCompLife` reference counts and
`on_final` once per token; `MC_Buggy_NoLifeNull`), `NoDispatchToDetached` (a connect's completion
is never dispatched to the watcher deleted under it, whose node a later watcher may take;
`MC_Buggy_ConnAbortDispatchedDel`: the aborted connect dispatched anyway; `MC_Buggy_DelNoCancelDispatch`,
`MC_Buggy_IocpDelNoCancel`, `MC_Buggy_PcDelNoCancel`: the delete without its cancel, on each backend),
`DelImpliesCancel` (a delete of a connect's watcher while the connect is posted cancels it:
`kl_watcher_del` cancels when it finds the watcher's `connect_posted` mark; `MC_Buggy_DelNoCancel`),
`OwnershipBeforeCallbacks` (the teardown hook precedes every teardown callback;
`MC_Buggy_HookAfterCallbacks`), `NoBogusFdClose` (`MC_Buggy_AccNopClosesFd`), `NeutOnlyCancelled`
(the cancel's neuter touches only the cancelled op; `MC_Buggy_NeuterAll`).

**The refinement itself** (`CoreRefinement`) is a property too, with its own controls: a step of the
mutation that the obligations do not allow (`expect: action CoreRefinement`):
`MC_Buggy_PreFixCloseRefinement` (io_uring), `MC_Buggy_ReclaimOnAckRefinement` (IOCP),
`MC_Buggy_RetireNoUnlinkRefinement` (pollcomp), `MC_Buggy_TokenNoRefRefinement` (io_uring).

**Safety does not depend on completion.** No safety config assumes any fairness, so every
behaviour in which the provider stops at any point (never consumes, never completes, never answers)
is checked. The `Stall` constant makes that explicit: `MC_IOU_Stall`, `MC_IOCP_Stall`, `MC_PC_Stall`
check every safety property and the refinement with a provider that never makes progress at all
(io_uring: no SQE consumed, no request ends, no cancel answered; IOCP: no packet; pollcomp: poll
never reports ready), and `MC_Witness_StallRetained` reaches the io_uring close retaining past its
bound under a stalled kernel. Retention keeps everything; it is never turned into a free to make the
close return (no forced reclamation).

### io_uring: the refinement on current production

`CoreRefinement`, the full map, holds on current production with nothing masked: every
`MC_IOU_*` config checks it, with every safety obligation and every io_uring part
(`CancelNoRenewal`, `QueuedStayInert` and `NoStaleOwnerClose` included). The refinement is safety
only: `CancelledRetires` is liveness (L2), checked separately under `FairRunSpec` and conditional on
K3, K11 and K17. The cancel's neuter is what makes the cancel obligations hold: `Cancel` neuters its op's SQE while it is still queued, so no
cancel is ever queued behind a live SQE of its own op (`csq = "sqb"` arises only under a regression:
`NoCancelNeuter`, `ShutdownNoNeuter`, `NoNeuter`), the same-batch miss (K16) has no target, and a
neutered request runs as a NOP whatever its descriptor has become. The first two are checked directly
as invariants of current production, `NoCancelBehindLiveSqe` (`\A o : csq[o] # "sqb"`) and
`NoSameBatchMiss` (`\A o : cans[o] # "miss"`), in every `MC_IOU_*` safety config, and each fails under
the neuter-removed mutant (`MC_Buggy_NoCancelNeuterSqb`, `MC_Buggy_NoCancelNeuterMiss`). Each former open-defect config has
a passing counterpart on the same layout and specification: `MC_IOU_QueuedAfterOwnerClose` (`conn`,
the full map), `MC_Live_IOU_CancelSend` (`ssend`, `CancelledRetires` under `FairRunSpec`), and every
`MC_IOU_*` config for `CancelNoRenewal` (`MC_IOU_Send` and `MC_IOU_RecvSend` with a send that may be
re-posted). The earlier code's failures stay checked as controls, with `Bug = "NoCancelNeuter"`:
`MC_Buggy_NoCancelNeuter` (`CancelNoRenewal`), `MC_Buggy_NoCancelNeuterSameBatch`
(`CancelledRetires`), `MC_Buggy_NoCancelNeuterDelClose` (`QueuedStayInert`),
`MC_Buggy_NoCancelNeuterStaleDelClose` (`NoStaleOwnerClose`), and `MC_Witness_SameBatchMiss`
reaches the same-batch miss there (a partial send's tail and its cancel in one batch). On current
production that state is unreachable: `MC_IOU_NoSameBatchMiss` checks the same layout with
`Bug = "none"` and the witness's invariant holds.

## Liveness

Three results, each conditional. For each: the provider-progress assumption (what the kernel or OS
must do), the fairness (what the loop must do), why they suffice, and the `MC_Limit_*` configs that
drop one assumption and show the violation. **The Limit configs are expected to fail; they are not
passing liveness.** Safety is unaffected in every one of them.

| | L1 `CompletedRetires` | L2 `CancelledRetires` | L3 `CloseEnds` |
| --- | --- | --- | --- |
| Statement | a delivered completion is consumed: the op retires (or the close retains it), or its next part goes back to the provider; unless the loop stops draining for a close that has not begun | a cancelled op is retired by its own completion, unless the loop stops running | a close that began returns, with every op retired or retained |
| io_uring, provider | no CQ drop (once a drain reports -EBADR every later drain fails) | K11 the ring accepts submissions; K3 a found cancel is honoured (a socket op); K17 a cancel in a later batch finds its target; K16 (the same-batch miss) has no target: the cancel's neuter (#565) | K11; K3 for a stream receive; no CQ drop of a stream receive's CQE (every other op is retained past the bound) |
| io_uring, fairness | the drain runs (`RunFair`), the close's steps (`CloseFair`), the ring (`RingFair`), an op the kernel agreed to end ends (`EndFair`) | `RunFair`, `RingFair`, `EndFair` | `CloseFair` (time passes the 1 s bound: `Tick`), `RingFair`, `EndFair` |
| io_uring, holds | `MC_Live_IOU_Completed` | `MC_Live_IOU_CancelRecv`, `MC_Live_IOU_CancelSend` (before #565 L2 failed on the same layout: `MC_Buggy_NoCancelNeuterSameBatch`, a control) | `MC_Live_IOU` (receive), `MC_Live_IOU_RecvWatch` (receive and watch), `MC_Live_IOU_Acc` (accept, through the accept shutdown), `MC_Live_IOU_ConnWatch` (connect and watch), `MC_Live_IOU_Fork` (accept, with a fork()ed child tearing down its copy), `MC_Live_IOU_Dgram`, `MC_Live_IOU_DropOwned` (drops on, backend storage only) |
| io_uring, Limit | `MC_Limit_IOU_DropStopsDrains` (a reported drop stops every later drain) | `MC_Limit_LaterBatchMiss` (K17), `MC_Limit_IOU_CancelIgnoredRun` (K3), `MC_Limit_IOU_RingUnenterableRun` (K11) | the three documented wait-forever cases: `MC_Limit_IOU_CancelIgnored` (cancel not honoured), `MC_Limit_IOU_RingUnenterable` (ring unenterable), `MC_Limit_EbadrRecvWait` (CQE drop, -EBADR) |
| IOCP, provider | none beyond delivery: the packet is on this port | K8 every op's packet arrives on its port once the op is aborted | K8 for every non-probe op; K14 foreign packets stop |
| IOCP, fairness | `RunFair`, `CloseFair`, `EndFair` | `RunFair`, `EndFair` | `CloseFair` (the 2 s stall budget passes: `Tick`), `EndFair` |
| IOCP, holds | `MC_Live_IOCP_Completed` | `MC_Live_IOCP_CancelPartial`, `MC_Live_IOCP_CancelRecv` | `MC_Live_IOCP`, `MC_Live_IOCP_AccSend`; with a probe, under K14: `MC_Live_IOCP_Probe` (`CloseEndsK14 == (<>[][~ForeignReset]_vars) => CloseEnds`: K14 is the hypothesis, no fairness is assumed for it) |
| IOCP, Limit | (no provider condition to drop) | `MC_Limit_IOCP_NoPacketRun` (K8) | `MC_Limit_IOCP_NoPacket` (a non-probe op whose packet never arrives: the close waits forever), `MC_Limit_IocpForeignTraffic` (K14) |
| pollcomp, provider | poll reports the descriptor ready | none: the abort pass needs no provider | none (the close is one step; vacuous) |
| pollcomp, fairness | `ReadyFair`, `AbortFair` | `AbortFair` | n/a |
| pollcomp, holds | `MC_Live_PC` | `MC_Live_PC_CancelRun` | none needed: the close is one step, checked as the safety invariant `PcCloseOneStep` (`lp # "closing"`) in every pollcomp safety config instead of a vacuous `CloseEnds` |
| pollcomp, Limit | `MC_Limit_PC_NoReady` | (none needed) | (none) |

**Why they suffice.** L1: a delivered completion enables the reap (`ReapRun` while running unless
the -EBADR latch is set, `CloseReap` in the close), and weak fairness takes it; the reap either
retires or re-posts (bounded by `MaxParts`); a loop in `prefree` drains no more until the close
begins, and nothing forces the close to begin (the application decides), hence the disjunct. L2: an
op whose SQE is still queued is neutered by its cancel, and its NOP ends at once and is reaped as
cancelled; for an op the kernel already holds, the cancel is queued in a later batch, `RingFair` gets
it to the kernel and answered, K3/K17 make the answer end the request (`kill`), `EndFair` ends it,
and `RunFair` reaps it as terminal (an aborted op is never re-posted). Before #565 the answer could be
the same-batch miss, which sets nothing, so no fairness obliged a completion
(`MC_Buggy_NoCancelNeuterSameBatch`). No fairness ties the acknowledgement to retirement. L3: the close neuters, cancels and reaps under
`CloseFair`; the bound passes (`Tick`); past it, everything but a stream receive is retained, and a
stream receive is waited for, which needs the receive's request to end and its CQE to arrive.

**IOCP retention after the stall (F1, by design).** (The finding labels F1, F4 and F5 keep their
numbers; the gaps are retired findings.) After 2 s without a dequeue and with only probes
left, `iocp_quiesce_port_for_close` returns and the probe records are retained (leaked), never freed
(event_iocp.c:1976). That is safe (S2, S5) and keeps L3 for a close left with lost probes, at the cost
of leaked records: `MC_Limit_IOCP_ProbeRetained` is expected to violate `ClosedReclaimsAll` (a
returned close reclaimed everything), and `MC_Witness_ProbeLeaked` reaches it. For any non-probe op
the close waits without bound (`MC_Limit_IOCP_NoPacket`). `include/keel/event_ctx.h:122-148` states
both: the probe records are retained for memory safety (no caller memory is involved), any dequeue
(another loop's packet included) restarts the 2 s budget (K14, `MC_Limit_IocpForeignTraffic`), and
every other op is waited for with no time limit.

No liveness result is obtained by reclaiming: no backend frees an op it cannot show retired, and the
Limit configs show the waits and the retention instead.

## Configs

All configs state `\* module:` (the root module), the io_uring ones `\* variant:`. Counts: 137.

| Class | Configs | Expected |
| --- | --- | --- |
| core | `MC_Core_One`, `MC_Core_Two` (every safety property on the obligations alone, explored one fact at a time: `GenSpec`), `MC_Witness_Core_*` (4) | ok / the witness |
| io_uring safety (`CoreRefinement`) | `MC_IOU_Recv`, `_Send`, `_RecvSend`, `_Conn`, `_QueuedAfterOwnerClose`, `_Dgram`, `_AccShutdown`, `_Stall`, `_Drops`, `_AccDgram`, `_Fork`, `_ReuseSlot`, `_ReuseToken`; `MC_IOU_NoSameBatchMiss` (the same-batch miss unreachable) | ok |
| IOCP safety (`CoreRefinement`) | `MC_IOCP_RecvSend`, `_Acc`, `_AccSend`, `_Conn`, `_DgramProbe`, `_Pipe`, `_Stall`, `_ReuseSlot`, `_ReuseToken` | ok |
| pollcomp safety (`CoreRefinement`) | `MC_PC`, `MC_PC_Acc`, `MC_PC_Stall`, `MC_PC_ReuseSlot`, `MC_PC_ReuseToken` | ok |
| liveness | see "Liveness" | ok |
| open production defects (`MC_Defect_*`, `Bug = "none"`) | none: the three of io_uring's earlier cancel were fixed by #565 and are the `MC_Buggy_NoCancelNeuter*` controls now | |
| accepted limits (`MC_Limit_*`, `Bug = "none"`) | see "Liveness"; `MC_Limit_IOCP_ProbeRetained` | the property fails, by design or outside its assumption |
| mutations (`MC_Buggy_*`) | see the obligations table and the refinement controls; `MC_Buggy_NoCancelNeuter*` are the io_uring cancel before #565 (a historical variant, labelled so in their `\* variant:` line) | the named property fails |
| witnesses (`MC_Witness_*`) | see the obligations table; also `MC_Witness_CancelRace`, `MC_Witness_WaitAfterDrop`, `MC_Witness_AcceptFdClosed`, `MC_Witness_AccNop`, `MC_Witness_CallbackAfterHook`, `MC_Witness_DropEndsQuiesce`, `MC_Witness_IocpQuiesceDrops`, `MC_Witness_PcConnectDropped` | the situation is reachable |

Each config's own comment line says what it shows. The identity-reuse configs (`*_Reuse*`, one
record address: `NAddr = 1`) are the full tier's; their claims are made in the subset by smaller
configs, and the reuse witnesses and controls are in the subset (see `tiers.txt`).

## Correspondence at 26a31684

Every modeled file was reviewed against the spec at `26a31684` (the notes are in `model-sync.txt`).
Two changed since `9f64a984`; the others are byte-identical to `9f64a984`'s:

| File | Change since `9f64a984` | Decision |
| --- | --- | --- |
| `src/event_iouring.c` | #565 (`8fa2620e`): `iou_neuter_unconsumed` gains an op filter (`only`, :687-689 in the function at :681); `iou_comp_cancel` (:1347) and `iou_comp_cancel_dgram` (:1270) call it on the cancelled op before `iou_sqe` takes the cancel's SQE (:1348, :1271), which may submit a full queue; the close (:797) and the accept shutdown (:1733) pass no op, as before; a comment at the ring setup (:362-365) states why rewriting an unconsumed SQE keeps its descriptor from being resolved (K5); a test-only count of unconsumed SQEs (:289-303, test hooks only) | **spec updated**: `Cancel` neuters its op's queued SQE unconditionally (`Bug = "NoCancelNeuter"` is the earlier cancel); the masked current-production map is removed and every obligation is claimed through `CoreRefinement`. `iou_complete` reads a neutered op's NOP as cancelled (:1367, `res = -ECANCELED; op->aborted = 1`), unchanged since #561: `Result = "nop"`. The action map's lines are re-cited at `26a31684` |
| `include/keel/http_server.h` | documentation only: `max_body_size` (every route, both protocols) and the post-rejection drain's bounds (#591) | **model unchanged**: no retirement behaviour, no declaration or layout change |

The dispatch carry (`completion_http_server.c`, `http_server_core.c`) was reviewed at `9f64a984`,
and both files are unchanged since:

**`completion_http_server.c`.**
- `kl_internal_comp_post_recv` (:100-114): a connection reading a head or a body that was resumed in this
  iteration is marked for the carry pass and the call returns 0 **before** `comp_ops++`: no op, no
  record, no `comp_ops` count, `comp_recv_posted` stays 0. For this model that is no `Post`: nothing
  is accessible, nothing to retire. The carry pass posts the receive later through the same function
  (`kl_internal_http_comp_carry_drive`, :1747-1776), as an ordinary `Post`. A release clears the mark
  (`kl_internal_http_server_conn_release`, http_server_core.c:821) before it returns the slot, so no deferred
  receive is ever posted for a released tenant: `PostAllowed`'s "a released tenant posts nothing" is
  kept. Whether every caller may read 0 as "a receive is posted" is a liveness question about the
  slot (who will end the connection), which is `comp_conn`'s: see "Open question F4".
- `comp_start_body_read` (:173-197), `kl_internal_http_comp_post_read` (:1711-1739), `kl_internal_http_comp_resume`
  (:1636-1658), `comp_after_send_complete` (:225-257): no receive is posted over kept body bytes, TLS
  drives move to the carry pass. Fewer or later posts, each still one request per op through
  `kl_internal_comp_post_recv` with `comp_recv_posted` (one receive at a time): `Post`'s guards unchanged.
- `comp_on_read` (:1321-1335, :1434-1443) and `comp_tls_drive_once` (:1028-1035): a body cut short by
  the peer's end or a refused TLS input is committed CLOSED and its reader told, after the
  completion was reaped and counted down (`comp_ops--` at :1309): no new retirement path.
- `comp_tls_drive` (:955-973): one request head per drive, the rest left to the carry pass:
  drive-level, posts nothing new.
- `kl_internal_http_comp_quiesce_accepts` (:1836-1850): unchanged in content (moved): it reaps until the
  listener detaches (:1838), returns on a failed drain (:1841), dispatches only accepts (:1843) and
  releases a dropped event's token reference (:1846): `QuiesceEnd`, `ReapRun` during `squiesce`.

**`http_server_core.c`.**
- `kl_http_server_free` (:476-600): the hook first (:481), then `s->freeing = 1` (:489), then
  `kl_internal_async_cancel_all` (:494); the listener close (:526-528), `kl_internal_comp_shutdown_accepts` and the
  quiesce (:535), the session end (:570), `kl_event_ctx_free` (:580), `kl_internal_http_conn_pool_free`
  (:587), then the carry counters reset (:591-592). `FreeBegin`, `FreeCallback`, `ShutdownAccepts`,
  `CloseBegin` and `PoolFree` keep their order.
- The carry pass (:636-756), run in the completion tick's pre-wait block (:773): it drives marked
  connections through `kl_internal_http_comp_carry_drive`, which posts only through the usual seams (`Post`)
  and never cancels, retires or releases.
- The sweep (:1028-1032, :1071-1085): the drain-mode keep-alive close and the paused-body release now
  also require `!carry_due` (a marked body is answered 408 instead, which clears the mark). Both
  still release only through `kl_internal_http_server_conn_release` (:818), which returns the slot only with
  `comp_ops == 0` and otherwise cancels and leaves the release to the last completion (:833-837):
  `SweepRelease`'s guard (no op of the tenant tracked) is exact, and the new conditions only narrow
  when the release happens.
- The cancel-only sites (:964, a WebSocket close timeout on a connection the completion driver does
  not drive; :1032, the drain-mode keep-alive close) call `kl_internal_comp_cancel` without a release. With
  nothing posted they cancel nothing and no completion will release the slot: that is a liveness
  question for `comp_conn` (F4), not a retirement path (no op is retired, reclaimed or dispatched by
  them).

## Guards and what enforces them

Every condition that excludes behaviour, with the code that enforces it, or the assumption it rests
on. Lines are at `1ea68028`.

| Action | Guard | Enforced by, or assumed |
| --- | --- | --- |
| `FreeBegin` | the free's first step is the teardown hook | http_server_core.c:483 before :496 (`kl_internal_async_cancel_all`) |
| `TeardownBegin` | an embedder calls it before tearing objects down; `kl_event_ctx_free` calls it again | event_ctx.c:84 (the free calls it before its watcher dels and the close); the embedder's side is K12 |
| `FreeCallback` | a teardown callback runs only after the hook | http_server_core.c:483 before :496 and :572 |
| `ChildHook`, `ChildCallbackPost` | the child latches non-ownership; a later post is refused | `iou_teardown_begin` (event_iouring.c:221) via `iou_forked_copy` (:208); `iou_sqe` (:229) |
| `Post` (all) | `lp = "run"`; one request per op; a token-pinned receive only while its owner holds its token; a released tenant posts nothing, the next tenant only after the release | the quiesce reaper dispatches only accepts (completion_http_server.c:1843); a fresh op per post; datagram.c:138, :160, pipe_stream.c:137 (K15); `conn_release` clears a carry mark (http_server_core.c:834) and the slot's ops are counted (A-CC1) |
| `Post` (io_uring) | a watch arms once; one accept at a time | event_iouring.c:388, :1158 |
| `Post` (IOCP) | a probe re-arms only while not quiescing; a pipe issue the OS fails queues its own packet | event_iocp.c:445; :1206-1211 |
| `Post` (pollcomp) | no watch op | watches are a level-triggered list |
| `Submit` | consumed only while running, or in the close after the neuter | event_iouring.c:797 before :800; the free does not drain after the quiesce |
| `Cancel` (io_uring) | the op's own unconsumed SQE is neutered before the cancel takes an SQE, so no cancel shares a batch with a live SQE of its op (`"sqb"` only under `NoCancelNeuter`) | event_iouring.c:1347 before :1348 (`iou_comp_cancel`), :1270 before :1271 (`iou_comp_cancel_dgram`); the filter at :687-689 (#565) |
| `Cancel` (IOCP) | sends marked `send_cancelled`; `CancelIoEx(fd, NULL)`, result unused | event_iocp.c:1494-1498 |
| `Cancel` (pollcomp) | a connect freed at once; others marked | event_pollcomp.c:472-485 |
| `Cancel` (all) | no longer frees a connect's watcher (`wdead`): only the delete does | `kl_internal_comp_cancel` touches no watcher (completion_dispatch.c); the async client no longer calls it |
| `WatcherDel` | a connect's watcher deleted while the connect is posted (tracked, not yet dispatched); the delete cancels it first unless already cancelled (`DelImpliesCancel`) | `kl_watcher_del` (event_ctx.c:293) calls `kl_internal_comp_cancel` (:308) when the node has `connect_posted` (:306), before the unlink and `kl_event_del`; the mark is set only by a successful `kl_internal_comp_post_connect` (completion_dispatch.c:132, :139, `keel__watcher_connect_posted` event_ctx.c:464) and cleared by the connect's dispatch before its callback (`keel__event_dispatch_connect` event_ctx.c:457 via completion_core.c:88; `dispatch_watcher` :430), so a delete after the report cancels nothing (no op left in the model). A completion drained but not yet dispatched (Happy Eyeballs losers deleted by the winner's callback in the same batch) still has the mark: the delete cancels and finds nothing on io_uring, pollcomp, IOCP and EFI (the op was freed or untracked at the drain), and on lwIP raw aborts a connected loser, as the client's own cancel did before; the drained event is discarded by the dispatch's liveness scan. Provider assumptions A-d1-1, A-d1-2, A-d1-4 (below) |
| `KCancel` | -ENOENT for a target in flight only when the cancel shared its batch (`"sqb"`) | **environment**: K16, K17; the cancel CQE is sentinel-tagged (:1351, :1274) and skipped (:1644); an aborted op is not cancelled again (:1340, :1265) |
| `ReapRun` | no drain after a reported -EBADR | event_iouring.c:1628, :1602 |
| `ReapRun` | partial re-post only without an abort (io_uring, pollcomp), without `send_cancelled` or quiescing (IOCP) | event_iouring.c:1400-1401, :1430; event_pollcomp.c:731-740 (abort pass first); event_iocp.c:1672, :1680-1681, :1880 |
| `ReapRun` | an aborted connect is dropped, not dispatched | event_iouring.c:1684-1688; event_iocp.c (`watcher_removed`); pollcomp frees it at the cancel |
| `ReapRun` (IOCP) | the quiescing drop set | event_iocp.c:1229, :1672, :1712, :1809, :1880 |
| `Submit` (neutered) | a NOP's request ends at once and reads as cancelled | event_iouring.c:1367 |
| `FdInvalidate` | an owner after the hook (only the free follows), or an owner that closes a connect's descriptor with the loop running on after deleting its watcher | K12 (first branch); the second branch is `http_client_async.c` closing a connecting descriptor, after the delete of its watcher cancelled the connect and so neutered its queued SQE (:1347, #565). Its guard `wdead[o]` is enforced by `client_release_transport` (http_client_async.c:126, the request's own connect: `kl_watcher_del` :129 before `kl_sock_close` :147, on success, error and cancel) and `client_drop_connect_fd` (:111, a racing attempt: `kl_watcher_del` :113 before `kl_sock_close` :114); the delete cancels (`WatcherDel`, `DelImpliesCancel`). Without the guard (`Bug = "CloseUncancelledConnect"`: a connecting descriptor closed with no delete and no cancel, the client's error path before 297b8c1a) the connect's queued SQE runs on the closed descriptor: `MC_Buggy_CloseUncancelledConnect` (`NoStaleOwnerClose`, trace Post, FdInvalidate, Submit); with the delete but not its cancel (`Bug = "DelNoCancel"`), `MC_Buggy_DelNoCancel` (`DelImpliesCancel`) |
| `ShutdownAccepts` (io_uring) | neuters queued accepts before the flush | event_iouring.c:1733 before :1750 |
| `Prep`, `CloseMark`, `CloseReap` | after the neuter / cancel-all; reap of a tracked op's own completion | event_iouring.c:789-800, :710-755; event_iocp.c:1943-1953, :1983-1997 |
| `CloseReap` of an accept | closes a descriptor only on its own normal result | event_iouring.c:748 |
| `CloseRelease` / `CloseRetain` | nothing tracked / the bound passed and only retainable ops | event_iouring.c:801, :804; event_iocp.c:1976 |
| `Tick`, `ForeignReset` | IOCP: any dequeue restarts the stall budget | event_iocp.c:1981 |
| `PoolFree` | only after the context free | http_server_core.c:582 before :589 |
| `SweepRelease` | an HTTP slot, the loop running, nothing of the tenant tracked | http_server_core.c:1090-1094 through :831, :846-850 |
| `OwnerRecreate` | a new token only after `on_final` freed the previous one | the datagram (or pipe) reopened: a fresh `kl_internal_comp_life_create` (completion_life.c) |
| `ForkChild` | io_uring only, before the free | Windows has no fork; a fork during the free is not modelled (K10) |
| `StaleReap` | only under a regression | an op is freed only at its own completion (event_iouring.c:1696); the close skips unknown user_data (:740); IOCP frees after the dequeue (event_iocp.c:1996) |

## Bounds and abstraction

- **Ops**: one to three, by `Layout`, each posted at most once; one re-post per op (`MaxParts`).
- **Record addresses**: `NAddr` (3: no reuse; 1 in the reuse configs, the lowest free address).
- **Tokens**: one `KlCompLife` address; a second token at it only in `drecv_drecv2`.
- **Slot**: one HTTP slot, two tenants at most (`recv_recv2`).
- **Time**: one boolean per close (`past`).
- **The cancel's kernel side** is one step (`KCancel`); submission batches are one flag per queued
  cancel (`"sqb"`), an over-approximation on the failing side.
- **The core's own configs** explore `GenSpec`, one fact at a time; a backend step that changes many
  facts at once is checked against `Next` itself (the refinement).

## Assume-guarantee

Three kinds of evidence, kept apart: implementation review (the guard table), native tests and
mutations (`tests/test_iouring_retire.c`, the `iocp_cancel.*` suite, #565's tests), and this model
(modeled safety, and liveness conditional on its stated assumptions, at its bounds). None substitutes
for another; the model does not show that the C code implements the mechanism.

### What this model guarantees

| Consumer | What this model shows (within K1 to K18, A-CC1, A-d1-1 to A-d1-4, its bounds) |
| --- | --- |
| `kl_watcher_del`, the async client | a delete of a connect's watcher while the connect is posted cancels it (`DelImpliesCancel`), so its completion is never dispatched to that watcher or to one at its node (`NoDispatchToDetached`), and a connecting descriptor closed right after the delete runs nothing (`NoStaleOwnerClose`) |
| `h2_linger`, `comp_conn` | every posted op reaches at most one retirement, on confirmed termination (S1), never on a cancel's acknowledgement (S3); a cancelled op is retired (L2) on IOCP, pollcomp and io_uring |
| every consumer of `kl_internal_comp_cancel` / `_dgram` | cancellation prevents renewed execution (S7) and preserves the retirement obligation (S1, S3, L2) |
| `comp_conn`, `slot_pool` | the sweep's release without a cancel never hands a `read_buf` an op can still reach to the next tenant (S2), never dispatches an old tenant's completion to the new one (S4), and a reused record or token address never names the wrong op or token (S6) |
| `server_teardown` | `kl_event_ctx_free` returns only with every op retired or retained (`ClosedOutcome`), retaining only backend-owned storage (S5), dispatches nothing after the close began (S8), and the accept quiesce releases a dropped event's reference (`LifeBalance`); the close's return is L3, conditional as stated |

### What this model assumes

| # | Assumption | Source | Confidence |
| --- | --- | --- | --- |
| K1 | A submitted io_uring request posts exactly one terminal CQE (none of our requests is multishot), unless the kernel drops it after a CQ overflow it could not allocate for | io_uring(7), `io_uring_enter(2)`; the code's `IORING_CQE_F_MORE` check is unused today | high |
| K2 | `IORING_OP_ASYNC_CANCEL` keyed by user_data answers 0 (cancelled: the target posts -ECANCELED), -EALREADY (running; will complete) or -ENOENT (not found); its own CQE carries the cancel's user_data (0 here) | `io_uring_prep_cancel(3)` | high |
| K3 | A socket receive or send (poll-armed or on io-wq) honours a cancel that finds it promptly; a splice or an uninterruptible wait may not. `Layout = "ssend"` is a socket send; `"send"` may be a splice | the comment block above `KL_IOU_RETIRE_BOUND_MS`; kernel io-wq signalling; for a socket send, the maintainer's later-batch runs (-EALREADY, then -EINTR at once) | medium |
| K4 | The kernel stops accessing an op's buffers once it posts its terminal CQE, or once the request is otherwise ended (a dropped CQE included) | io_uring request lifecycle | high |
| K5 | Without SQPOLL (Keel sets no setup flags), SQEs between the kernel head and the local tail are not read until the next `io_uring_enter`, and are consumed in order; with no `IOSQE_ASYNC`, link or drain, each request is issued by the enter that submits it, which is when its descriptor is resolved, so an SQE rewritten as a NOP before that enter never resolves its descriptor (the cancel's neuter and the close's rest on it) | liburing `io_uring_submit`, `__io_uring_flush_sq`; the comment at the ring setup (event_iouring.c:362-365) | high |
| K6 | `IOSQE_CQE_SKIP_SUCCESS` suppresses only a successful cancel's CQE (5.17+) | io_uring(7) | high |
| K7 | A fork()ed child shares the SQ and CQ rings and the parent's requests; a child's `io_uring_enter` would submit and reap the parent's | fork(2) with a MAP_SHARED ring mapping; the fix's comment on `iou_forked_copy` | high |
| K8 | Every IOCP overlapped op posts exactly one packet, to the port its handle is associated with, including after `CancelIoEx` or `closesocket`; a probe on a reused handle value may post to another port | Windows I/O completion port documentation; the "Watch ownership" block in `event_iocp.c` | high |
| K9 | A CQ drop sets a sticky flag in the kernel (`IO_CHECK_CQ_DROPPED_BIT`): every later wait that checks it returns -EBADR, so the drop is reported to some drain. Keel latches it too (`st->cq_dropped`, event_iouring.c:1628): every later drain returns -1. In the close the wait error only paces the loop; CQEs on the kernel's overflow list may then never reach the ring, so more ops than the dropped one can stay unretired. That only adds liveness failures; safety is checked for any number of drops | the reviewer's reading of the kernel; event_iouring.c:1602, :1628 | medium |
| K10 | The allocator outlives retained memory; the caller releases every object before freeing a bare `KlEventCtx`; a child posts into an inherited loop only after a teardown entry point ran (the documented remaining gap: a child that frees objects one by one without calling `kl_event_ctx_teardown_begin` first and posts from their callbacks); no fork during the free | the `kl_event_ctx_free`, `kl_event_ctx_teardown_begin` and `kl_http_server_free` docs | documented contract |
| K11 | The ring eventually accepts submissions: -EBUSY and -EAGAIN (CQ backlog, resources) are transient, so a queued SQE is consumed and a cancel answered eventually. `WF Submit` and `SF KCancel` rest on it | `iou_comp_drain`'s and `iou_retire_all`'s handling of a refused submit (retry on the next pass) | medium |
| K12 | **Assumption, not a documented contract.** An owner that closes a descriptor while its op's SQE is still queued does so while tearing objects down, after `kl_event_ctx_teardown_begin`, and runs no further drain before `kl_event_ctx_free`. Scope: `FdInvalidate`'s first branch only. The header does not state this: event_ctx.h:198-205 says that after `kl_event_ctx_teardown_begin` a request queued but not yet handed to the kernel is **still submitted by the next drain**, that teardown never flushes the queue on its own, and that what is still queued when the loop closes is never submitted; event_ctx.h:166-172 orders the caller's releases before the free. Nothing there forbids closing a descriptor with its op queued and then driving the loop. Where the assumption fails, a queued request may run after its owner's close. The one in-tree owner that does not follow it, `http_client_async.c` closing a connecting descriptor with the loop running on, is the second branch of `FdInvalidate`, and every such close goes through `client_release_transport` or `client_drop_connect_fd`, which delete the connect's watcher before closing its descriptor, and the delete cancels the connect (`WatcherDel`); since #565 the cancel has neutered that op's queued SQE first, so it stays inert (`NoStaleOwnerClose`; before #565: `MC_Buggy_NoCancelNeuterDelClose`) | event_ctx.h:166-172, :198-205 (what they say and do not say); the in-tree teardown paths reviewed; for the second branch, `client_release_transport` and `client_drop_connect_fd` (http_client_async.c:126, :111) and `kl_watcher_del` (event_ctx.c:293) | assumption; its one in-tree exception is a cancelled op, made inert by the cancel's neuter |
| K13 | Each op runs on its own descriptor; in particular no IOCP watch probe shares a socket with an op that `kl_internal_comp_cancel` cancels (`CancelIoEx(fd, NULL)` would end the probe too) | the "Watch ownership" block in `event_iocp.c`; review of the probe's sockets | medium |
| K14 | Foreign packets on an IOCP port stop eventually, so a close left with only a lost probe gives up. Checked as the hypothesis of `CloseEndsK14` (`MC_Live_IOCP_Probe`), not assumed as fairness; `MC_Limit_IocpForeignTraffic` drops it | `iocp_quiesce_port_for_close` (event_iocp.c:1936) | medium |
| K15 | A datagram or pipe owner posts only while it is alive (it holds the token reference) | datagram.c:138, :160; pipe_stream.c:137 | high |
| K16 | **Environment behaviour, the same-batch miss.** An ASYNC_CANCEL submitted in the same `io_uring_enter` as its target may be answered -ENOENT while the target is in flight (its -EAGAIN poll arm or io-wq hand-off not finished when the cancel looks it up); the target then runs on uncancelled. The spec allows it for a cancel queued while its op's live SQE was queued (`csq = "sqb"`) and also lets such a cancel find its target. Since #565 the cancel's neuter leaves no such cancel on current production (`MC_IOU_NoSameBatchMiss`); the earlier cancel reaches it (`MC_Witness_SameBatchMiss`, `MC_Buggy_NoCancelNeuterSameBatch`) | measured on an x86-64 Linux kernel: -ENOENT 20/20, the target never completes; an empirical result plus a reading of the kernel paths, the kernel source not read | high that it happens; the exact conditions medium |
| K17 | **Residual assumption.** An ASYNC_CANCEL submitted in a later `io_uring_enter` than its target finds the target while it is in flight: 0 (then -ECANCELED) or -EALREADY (then -EINTR at once for a socket op), never -ENOENT. The cancel CQE stays sentinel-tagged and unretried, so a kernel that broke this would pin the op exactly as the same-batch miss does. Not a guarantee of this model | measured: 200/200 found, never -ENOENT; same caveat as K16 | medium |
| A-CC1 | **From comp_conn.** `comp_ops` equals the number of ops the connection has posted and not yet seen complete (`OpsAccounted`), and a released tenant posts nothing more (`NoLateCallback`, `NoPostWhileClosing`). `SweepRelease`'s guard and `PostAllowed`'s tenant guards rest on it. Three caveats: (1) the edge is circular: comp_conn takes this model's `RetireAtMostOnce` (each op completes once) to establish `OpsAccounted`, which this model takes back; for safety that is acceptable (each side's invariant is checked against the other's as an environment step, and neither's induction needs the other's liveness), but neither model proves the pair alone; (2) the code fact behind it is the post wrappers (`comp_ops++` before the raw post and `--` on its failure, completion_http_server.c:100-140 (a carry-deferred receive returns before the increment)) plus the single `comp_ops--` at the top of `comp_on_read` and `comp_on_write`; (3) on io_uring a suspended connection's hang-up watch (`kl_watcher_add(..., KL_EVENT_HANGUP, ...)`, async.c:100, a POLL_ADD) is not counted in `comp_ops`. It owns no slot buffer and is removed before any release (`async_retire` -> `async_unwatch_hangup`, async.c:448), but its POLL_REMOVE can share a batch with the POLL_ADD (K18, unmeasured) | comp_conn (TLA+, at its bounds), the post wrappers' rollback | as comp_conn's |
| A-SC1 | **Backends copy send data.** A send's bytes are copied at the post (pollcomp: `op->sendbuf`, event_pollcomp.c:286-290; io_uring and IOCP: `op->sendbuf`), so a send reaches only backend-owned storage and `CallerBuf` excludes sends; `SweepRelease` releases only receive buffers. `completion.h`'s contract would allow a backend to send in place from the caller's buffer; such a backend would need sends in `CallerBuf` (the review's mutation CR2, releasing only the receive's buffer, survives for this reason) | the three backends' post code | high for the shipped backends; a contract gap for a new one |
| A-d1-1 | **A cancel calls nothing back.** `KlCompletionOps.cancel` invokes no callback and does not re-enter the event context. `kl_watcher_del` calls it with the watcher still linked and goes on unlinking it, so `WatcherDel` is one step | the cancel of each backend reviewed: pollcomp frees or marks (event_pollcomp.c:472), io_uring marks, neuters and queues a cancel SQE (`iou_comp_cancel`), IOCP marks and calls `CancelIoEx` (`iocp_comp_cancel`), lwIP raw aborts with its callbacks detached first (`lwr_comp_cancel`), EFI drops the queued op (`el_cancel`); stated on `KlCompletionOps.cancel` (completion.h) | high (review) |
| A-d1-2 | **A posted connect is alone on its descriptor.** While a connect is posted on a handle, no other op is posted on it, so the delete's cancel (which ends every op on the handle) ends only the connect. The model has one op per descriptor (K13); this states it for the connect | the async client posts nothing else on a connecting socket and arms its readiness watch (`kl_watcher_mod`) only after the connect has reported; stated on `KlCompletionOps.cancel` | high (review) |
| A-d1-3 | **The connect cancel is strict, per backend.** Once cancel returns, no `KL_COMP_CONNECT` for a connect posted on the handle is surfaced by a later drain, queued completions included: pollcomp frees the op (`Cancel` retires it at once), io_uring and IOCP mark it aborted and drop its completion (`ReapRun`'s `connDrop`), lwIP raw aborts and clears an owed result (`kl_lwr_client_drop_connect`), EFI drops the queued op. lwIP raw and EFI are not modeled | the three modeled backends: `Cancel`, `ReapRun`; lwIP raw: `raw_connect_cancel_test` (G1 to G4); EFI: review, and the mock harness's deleted-watcher case | high for the modeled backends; tested for lwIP raw |
| A-d1-4 | **The cancel is idempotent.** A second `KlCompletionOps.cancel` of the same handle changes nothing the first did not. `kl_internal_comp_cancel` does not clear the watcher's `connect_posted` mark, so a delete after an explicit cancel cancels again; `WatcherDel` then has no cancel effect (`IF ~abort[o]`), which is sound only under this | io_uring: `iou_comp_cancel` skips an op already aborted; pollcomp: the first cancel freed the connect, nothing is left; IOCP: the same `watcher_removed` mark again, and a second `CancelIoEx` finds nothing or the same op; lwIP raw: `kl_lwr_tcp_abort` is a no-op on a dead slot and `kl_lwr_client_drop_connect` is idempotent; EFI: `el_cancel` finds the op already dropped | high (review) |
| K18 | **Unmeasured, unmodelled: a watch's POLL_REMOVE in the same batch as its POLL_ADD.** `kl_event_del_builtin` queues a POLL_REMOVE behind a POLL_ADD that may still be queued from the same tick (event_iouring.c:469-472). That is the same-batch shape as K16; whether the remove can miss the add is not measured. `Cancel` excludes watches and #565 does not neuter a watch's SQE, and run-time watch removal is not modelled ("Not modelled") | none; noted from the review of this model | unknown |

### Assume-guarantee with comp_conn

The interface between this model and `comp_conn`. G are this model's guarantees to `comp_conn`; A are
what this model assumes of it. A `comp_conn` model states the converse entries.

| # | Entry | Here | What `comp_conn` must show or may use |
| --- | --- | --- | --- |
| G1 | **One terminal completion per op.** Each op posted for a connection is retired at most once (S1), and every retirement that dispatches (`emit`) delivers exactly one `KL_COMP_READ` / `KL_COMP_WRITE` for it; a drop (accept quiesce, quiescing IOCP) delivers none, and then the connection is being freed | `RetireAtMostOnce`, `RetireOnTermination`; `ReapRun`'s `emit`/`drop` | may use: `comp_ops--` at the top of `comp_on_read` / `comp_on_write` runs once per op it counted |
| G2 | **No completion after the close began** and none to a released slot while the slot's count is respected | `NoDispatchAfterClose`, `NoStaleDispatch` (given A1) | may use: no `comp_on_*` runs for a slot after `kl_event_ctx_free` began or after the slot returned to the pool |
| G3 | **A cancel does not complete an op.** `kl_internal_comp_cancel` returning, or its acknowledgement, retires nothing; the op's own completion still comes (G1), or the loop closes | `AckWithoutRetirement`, `RetireOnTermination` | must not: treat `kl_internal_comp_cancel` as having ended a posted op (decrement `comp_ops` or release on it) |
| G4 | **A cancelled op is eventually retired** (L2), under the stated provider assumptions: IOCP, pollcomp and io_uring (on io_uring since #565: `MC_Buggy_NoCancelNeuterSameBatch` is the earlier cancel); **not** where K3/K11/K17 fail | `CancelledRetires` and its Limits | may use only conditionally: a slot released with `comp_closing` waits for G4, so its liveness inherits these conditions |
| G5 | **No reclamation of caller storage under an accessible op**, and the close never returns with a stream receive unretired (it waits instead) | `NoReclaimWhileAccessible`, `RetentionNotRetirement`, `ClosedOutcome` | may use: `kl_internal_http_conn_pool_free` after `kl_event_ctx_free` frees no `read_buf` an op can reach |
| G6 | **Identity across reuse.** A completion's record address names the op that posted it; a token reference names the token it retained | `IdentityAcrossReuse` | may use: `ev->target` of a completion is the slot's stream of the tenant that posted it (given A1) |
| A1 | **The count.** `comp_ops` equals the ops the connection posted and has not seen complete (`OpsAccounted`), and a slot returns to the pool only with `comp_ops == 0` (`kl_internal_http_server_conn_release`, :846-850) | `SweepRelease`'s and `PostAllowed`'s guards | must show (A-CC1); with the carry, a deferred receive (`kl_internal_comp_post_recv` returning 0 without posting) is not counted and is not an op |
| A2 | **A released tenant posts nothing**: no post for a slot after its release, a carry-deferred receive included (the release clears the mark, :834) | `PostAllowed` | must show (`NoLateCallback`, `NoPostWhileClosing`) |
| A3 | **One receive at a time into `read_buf[0]`** (`comp_recv_posted`), and sends from backend-owned copies (A-SC1) | one recv op per tenant in the layouts | must show the first; A-SC1 is a backend fact |
| A4 | **The close order.** The HTTP free calls the teardown hook first and frees the pool only after `kl_event_ctx_free` (http_server_core.c:483, :582, :589) | `FreeBegin`, `PoolFree` | `server_teardown`'s |

**Open question F4 (for `comp_conn`).** `kl_internal_comp_post_recv` returns 0 both for "a receive was posted" and for
"a receive was deferred to the carry pass, nothing is posted" (completion_http_server.c:102-109). For
this model both are safe: a deferred receive is no op (A1, A2). The open question is `comp_conn`'s: does
every caller that reads 0 as success (`comp_after_send_complete`, `kl_internal_http_comp_resume`,
`kl_internal_http_comp_carry_drive`, `comp_tls_drive_once`) remain correct when nothing is posted, and can a
connection be left with `comp_ops == 0`, no receive posted, and only a cancel-only path to end it
(http_server_core.c:977 and :1045 call `kl_internal_comp_cancel` without a release and without a `comp_ops` or
`carry_due` check)? A successful submission and a successful deferral with no posted op are different
facts, which `comp_conn` should model as such.

**Answered by [comp_conn](../comp_conn/README.md#f4-the-cancel-only-sites):** refuted as a defect. A
deferral is marked for the carry pass and :1045 requires `!carry_due`, so that site never runs on a
deferred receive (`CancelOnlyHasOp`, `NoOrphanRead`); with a receive posted it relies on this model's
L2 (`DrainEndsIdle`, `MC_Limit_CancelNeverRetires`); :977 is unreachable on a completion loop, whose
every connection is driven (`DrivenOnCompletion`).

### With watcher_lifecycle

[watcher_lifecycle](../watcher_lifecycle/README.md) covers watcher dispatch and storage-lifetime
safety (which watcher lifetime an event reaches, the quarantine to the outermost dispatch bracket);
this model covers operation and resource retirement. That model assumes the backend half of
`kl_watcher_del` (no report of a deleted watcher after `kl_event_del` returns), and for a connect
posted on a watcher it relies on this model's `DelImpliesCancel` and `NoDispatchToDetached`. Neither
model treats logical cancellation or removal as physical retirement: here a cancel requested or
acknowledged retires nothing (G3), and there a removed io_uring or IOCP watch stays a backend record
until its final completion is reaped, as an assumption of that model. The runtime retirement of a
removed watch is in neither model: here watches are retired only at the close ("Not modelled"; K18
stays open). The correspondence table is in its README, "Composition with completion_retire".

## Tiers and timing

See [`tiers.txt`](tiers.txt): 122 configs in the subset, 14 more in the full tier (the
identity-reuse configs, the io_uring two-op drop and accept-with-datagram layouts, the connect with a
watch, the receive with a send, the fork, the io_uring L3 runs with a watch, the core's two-op run).
Every claim a full-only config makes is made by a subset config under the same module.

Measured CI-like (`tools/check_tla.sh` on an x86-64 Linux host, pinned to 4 CPUs, `TLC_JOBS=4`,
`TLC_HEAP_MB=2558`, TLC 1.7.4, JDK 21):

| Run | Configs | Wall |
| --- | --- | --- |
| this model, subset | 122 | 44.5 s |
| this model, full | 136 | 102.5 s |
| whole tree, subset, `26a31684` | 236 | 866.5 s |
| whole tree, subset, with this model | 356 | 896.7 s (+30.2 s) |
| whole tree, full, `26a31684` | 303 | 1245.2 s |
| whole tree, full, with this model | 437 | 1349.0 s (+103.8 s) |

The two whole-tree runs of each tier ran at the same time on disjoint CPUs of one host, before the
two controls of `NoCancelBehindLiveSqe` and `NoSameBatchMiss` were added (about 1 s each).

The slowest configs are `MC_IOU_AccDgram` and `MC_IOU_Drops` (about 47 s each, over half a million
states: the refinement is checked on every transition, and the mapping reads the acknowledgement, so
no `VIEW` may merge states on it), then `MC_Live_IOU_ConnWatch`, `MC_IOU_RecvSend` and
`MC_Live_IOU_RecvWatch` (about 30 s, 25 s and 24 s; the liveness ones over the whole state space).
No config needs a `\* timeout:` allowance (600 s default).

## Regression tests

The mutations map to these tests on the io_uring lane (`tests/test_iouring_retire.c`):
- `PreFixClose`: `fork_holder_recv_and_blocked_send`, `server_free_with_fork_holder`;
- `RetireOnCancelCqe`: `fork_holder_recv_and_blocked_send` with the no-skip hook, which counts
  retirements on a -EALREADY or -ENOENT result; `cancel_races_normal_completion`;
- `FreePastBound`: `unestablished_retirement_retains_backend_storage`;
- `RetainLetsCallerFree`: `caller_storage_receive_is_retired_past_the_bound`;
- `NoNeuter`: the close's unsubmitted-SQE test (`unsubmitted_sqes_never_*`);
- `ShutdownNoNeuter`: `queued_accept_never_runs_on_a_reused_listen_descriptor`;
- `NoTeardownFence`: `full_sq_watch_delete_never_submits_stale_sqes`, `teardown_begin_in_the_owner`;
- `AccNopClosesFd`: `neutered_accept_does_not_close_fd_0`;
- `ChildRetiresAsOwner`: `forked_child_free_leaves_parent_ops_live`;
- `ChildNoGuard`: `forked_child_accept_teardown_leaves_parent_accept`;
- `ChildPostsShared`, `HookAfterCallbacks`: `forked_child_server_free_callback_cannot_post`;
- the -EBADR latch: `dropped_cqe_fails_every_later_drain`;
- kept cancels at the neuter: `teardown_begin_keeps_queued_cancels`; the owner's queued last
  response: `final_response_survives_server_free`;
- the lost-cancel rounds: `lost_cancels_eintr_and_refused_submits`; a full SQ:
  `more_ops_than_the_submission_queue`.

The cancellation guarantee's fixes carry their own tests:
- #565 (`8fa2620e` and the test commits after it), in `tests/test_iouring_retire.c`: `NoCancelNeuter`
  and `NoCancelNeuterDelClose` / `NoCancelNeuterStaleDelClose` (a cancelled op's queued request
  is never submitted, also after its descriptor is closed and reused: 8fa2620e's tests,
  `cancel_never_submits_the_ops_queued_request`, and
  `queued_request_stays_unsubmitted_in_every_cancel_ordering`, a cancel that finds an SQE, finds
  none, or finds the queue full); `NoCancelNeuterSameBatch` (the cancelled op still completes, as
  cancelled, with nothing done: `cancelled_unsubmitted_ops_complete_as_failed`);
- #563 (`ca15963f`): the `iocp_cancel.*` suite in `tests/test_iocp_engine.c`, for
  `MC_Buggy_IocpNoSendCancelled` and `MC_Buggy_IocpNoSendCancelledRenewal`.

`CloseUncancelledConnect` (the client's error path before 297b8c1a, `MC_Buggy_CloseUncancelledConnect`)
has `unix_socket.request_failing_while_connecting_leaves_next_request_its_own_server` in
`tests/test_unix_socket.c` (the io_uring lane): a request whose deadline passes while it connects, then
a second request that must reach its own server, not the first request's connect.

`DelNoCancel` (`MC_Buggy_DelNoCancel`, `MC_Buggy_DelNoCancelDispatch`, `MC_Buggy_IocpDelNoCancel`,
`MC_Buggy_PcDelNoCancel`) has
`watcher_aba.connect_posted_on_a_deleted_watcher_is_cancelled_by_the_delete` in
`tests/test_watcher_aba.c` (pollcomp, io_uring, IOCP: a connect posted, its watcher deleted with no
cancel by the caller, a new watcher at the freed node; without the delete's cancel the connect reports
to the new watcher), the G4 case of `raw_connect_cancel_test` (lwIP raw), and the two
`*_cancels_its_connect_before_closing_the_descriptor` tests in `tests/test_unix_socket.c` (the client
no longer cancels: without the delete's cancel there is none). The mark's clearing (a delete after the
report cancels nothing), which the model leaves out with the op, has
`unix_socket.posted_connect_is_cancelled_only_by_a_delete_before_its_report` and
`unix_socket.pooled_request_released_to_its_pool_cancels_no_connect`; that a refused post marks nothing has
`watcher_aba.refused_connect_post_leaves_nothing_for_the_delete_to_cancel`.

`RepostAfterAbort`, `NeuterAll` and `NeuterLosesUserData` have no dedicated test.

Mutations tried in review that survive, and why: CR2 (the sweep releases only the receive's
buffer) is equivalent under A-SC1, since a send never reaches caller storage; CR3 (`ReapRun`'s partial
branch without `~quiescing`) is an equivalent mutant. `quiescing` is set at run time only by IOCP's
accept quiesce, and during the close `ReapRun` is disabled (`lp # "run"`). With an accept and a send
(`MC_IOCP_AccSend`, `MC_Live_IOCP_AccSend`: 3,521 states with and without the mutation) it changes no checked property: a send re-posted while quiescing is not aborted (the
quiesce aborts accepts only, so `CancelNoRenewal` does not apply), it completes on this port, and the
quiescing drain then drops its completion undispatched like any send's (`dropKind`), releasing its
record. Nothing the properties track distinguishes a dropped re-posted send from a dropped first part,
so the `~quiescing` guard (event_iocp.c:1672, `if (st->quiescing) { iocp_op_free(op); continue; }`
before the re-post) is defensive in the model.
The client mutation that moves `client_release_transport`'s `kl_watcher_del` (whose cancel ends the
connect) after its `kl_sock_close` (with the descriptor saved) is equivalent in this model: with
`Bug = "CloseUncancelledConnect"` a `WatcherDel` that follows `FdInvalidate` before the next `Submit`
still neuters the queued SQE, so `NoStaleOwnerClose` holds on that ordering (the control's trace
takes `Submit` before any delete). An implementation note, not model evidence: on io_uring
`iou_comp_cancel` neuters the connect's queued SQE before the next submit whichever order the
client uses. The delete-before-close order is the contract stated in `client_release_transport`'s
comment (no connect operation may outlive the descriptor it names); the reordering is not known to
be observable on any shipped provider today.
`ReleaseOnDrop`, `RetainReleasesLife`, `FreeQueuedCqe`, `RetireNoUnlink` (pollcomp), `NoLifeNull`,
`RetireDispatches`, `DrainInClose`, `ConnAbortDispatched` (`MC_Buggy_ConnAbortDispatchedDel`) and `IocpGiveUpAny` have no dedicated
test. A real -EBADR cannot be provoked from a test, so the drop case rests on this model, on review
and on the latch test.

These controls (`ReclaimOnAck`, `TokenNoRefAtPost`, the PreFixClose, SweepReleasePosted and
RetainLetsCallerFree mutations against S4 and S5, the refinement controls) have no dedicated test:
`ReclaimOnAck` and `TokenNoRefAtPost` describe regressions no in-tree code path contains (the IOCP
record is freed only after its dequeue, event_iocp.c:1996; every datagram and pipe post retains its
token reference before the post, datagram.c:138, :160, pipe_stream.c:137).

## Not modelled

- More than two `KlCompLife` tokens (two only in `drecv_drecv2`, at one address), the datagram send
  op's reference, and the `retain_life` quarantine of the EFI integration.
- io_uring watch removal during the run (`kl_event_del_builtin`'s POLL_REMOVE and its
  `remove_unsent` retry) and POLL_UPDATE. A watch here is armed, fires, goes idle or is retired by
  the close. `kl_event_ctx_free` deletes every watcher before the close; a removed but armed watch is
  retired like any armed one.
- SQ capacity. A post either queues its SQE or fails with nothing queued, so the model's posts
  always succeed; `more_ops_than_the_submission_queue` tests the full SQ at the close. The full-SQ
  flush in the free is over-approximated (`FreeFlush`).
- The cancel key's identity across op reuse at run time (a cancel SQE queued for an op that is freed
  and reallocated before the submit). Record addresses are reused here (`NAddr`), but a cancel is
  keyed by the logical op: every drain submits before it reaps, and the close allocates nothing, so
  a queued cancel never outlives its op's record.
- A descriptor closed with its op still queued, followed by a further drain, other than a
  cancelled connect's (`FdInvalidate`'s second branch; K12).
- An accept retained past the bound that completes later: its descriptor is never closed (a leak,
  not a memory-safety issue).
- IOCP association records, owner-tag filtering of foreign packets, and the probe's IDLE sub-states
  (`watcher_relay`'s subject). A foreign packet here is only the reason a probe record must be kept,
  and the reason the stall budget restarts.
- The SIGPIPE handling, EINTR, the 20 ms slices, partial or refused submissions inside the close:
  they make the loop go round again, which `CloseMark` and `LoseCancel` already allow.
- The registered-buffer unregister failure at the end of a successful retirement
  (`iou_retained_push` keeps the block): retention, like `CloseRetain`.
- A child posting before any teardown entry point of the loop ran (K10).
- The callback order is checked in the one-op layouts only (`FreeCallback` is bounded to them).
- Readiness backends: they post nothing.
- More than one HTTP slot, or more than two tenants of it; the slot pool itself (`slot_pool`'s).
- IOCP pipe partial writes and zero-byte read re-issues (the same "re-post, no event" step as a
  partial send), and the IOCP READ completion's `ok` normalization (F5: a question for review, not a
  retirement path).
