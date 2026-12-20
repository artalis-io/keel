# watcher_lifecycle: KlWatcher deletion, quarantine and dispatch

`WatcherLifecycle.tla` models the watchers of one `KlEventCtx`: watcher nodes in reusable storage
slots, the ctx watcher list, the dispatch bracket's depth (nested batches), the quarantine of nodes
deleted during a batch (`ctx->retired`), the event backend's registrations and the reports it holds,
and the drained batches whose events carry a node's tag. It checks the lifetime and dispatch
invariants the contract on `kl_watcher_del` (include/keel/event_ctx.h) states, with the backend's
part of that contract (`G_del`) kept as an explicit assumption in two modes.

The contract and its per-backend evidence are in
[docs/architecture/invariants.md](../../../docs/architecture/invariants.md), "Watcher lifecycle".
Every line number below is at the failure-atomicity change (branch `feat/watcher-failure-atomicity`
on main-candidate 4de163fa), unless a commit is named.

## Why a separate model

The watcher guard lives at the event context's level: the ctx list, the bracket depth and the
quarantine, above every backend, readiness and completion alike. `completion_retire` models posted
completion operations and their physical retirement per completion backend, with no dispatch stack
and no readiness backend. Adding the dispatch stack, nested batches and four readiness backends to it
would multiply its state space for no property it checks, and it would mix two different claims. The
two models are kept apart and composed through the table in "Composition with completion_retire".
The connect a completion backend posts on a watcher (`kl_watcher_del` cancels it) stays in
`completion_retire` (`DelImpliesCancel`, `NoDispatchToDetached`).

## Identity: lifetimes, not slots

A watcher **lifetime** is one `kl_watcher_add` that allocates a node, up to its `kl_watcher_del`. The
model numbers lifetimes (`nextLife`, `occupant`, each event's `life`) as a **ghost** identity for
verification only. A lifetime occupies a **slot** (the node's storage block). A slot freed and taken
again by a later `Add` starts a new lifetime: slot reuse never implies continuity of identity.

The properties are stated over lifetimes (`NoStaleWatcherDispatch`: the delivered lifetime is the
one whose registration produced the event; `NoDispatchAfterDel`: an ended lifetime is never called).
The mechanisms the code uses are stated over slots: the membership scan compares the event's tag (a
slot address) with the linked nodes' addresses, and the quarantine keeps a deleted slot allocated.

The ghost lifetime **does not imply a production generation field**, and the model does not propose
one. Production names a watcher by its slot address alone (`watcher_tag`, event_ctx.c:30-32): the tag
a backend reports cannot carry anything else, and a generation checked at dispatch time is not the
design (it was rejected). The model shows that address identity is enough under the quarantine and
`G_del`. The `gen` field of `KlWatcher` (event_ctx.c:196) is used only by the re-arm decision after a
callback (event_ctx.c:484), which this model does not cover ("Not modelled").

## Nested batches

A callback may run its own tick: `kl_event_ctx_dispatch_begin` at depth > 0, its own wait, dispatch
and `kl_event_ctx_dispatch_end`. The quarantine holds until the **outermost** `End`
(event_ctx.c:387: reclaim only when the depth returns to 0); an inner `End` reclaims nothing, because
the outer batch may still hold events that carry the deleted slot's tag. The model has a stack of
batches (`stack`, `depth`), and:

- `QuarantineSound` (a slot deleted while any bracket is open stays quarantined until the outermost
  `End`) holds at nesting 2 and 3;
- `MC_Witness_NestedHeld` reaches depth 2, deletes a watcher in the inner batch, and shows the inner
  `End` leaving it quarantined;
- `MC_Witness_NestedHeld2` reaches depth 3, deletes a watcher in the innermost batch, and shows it
  still quarantined when the second inner `End` (depth 2 to 1) closes: held across two inner `End`s;
- control `MC_Buggy_InnerReclaim` (every `End` reclaims) violates `QuarantineSound`, and
  `MC_Buggy_InnerReclaimABA` violates `NoStaleWatcherDispatch`: the slot an inner `End` freed is
  taken by a new lifetime, and an outer-batch event of the ended lifetime reaches it.

## Backend assumption modes

`G_del` (the provider requirement on `kl_event_del`, include/keel/event.h:168-180): once `del`
returns, no later wait or drain reports the registration's udata. Two ways to meet it, modelled as
two separate modes (`Backend`), both satisfying the dispatch contract:

| Mode | What `del` does | What the drain does | Extra claim checked |
| --- | --- | --- | --- |
| `Detach`: confirmed detachment | the registration is gone, with any report it held; no later report can be produced | reports only registrations it still holds | `DetachConfirmed`: an ended lifetime keeps no registration and no held report |
| `Suppress`: suppression of late reports | the registration is marked removed; a report may still be produced or queued for it (a poll that fires, an aborted probe's completion); with nothing in flight it is retired at once | drops a removed registration's report unreported and retires the registration | none: `DetachConfirmed` does not hold, and need not |

Both modes keep `GDel` (no drained event belongs to a lifetime whose delete returned before the
drain), and with it every ctx-level property. A mode is an **assumption**: `GDel` and
`DetachConfirmed` holding in a config check only that the abstraction encodes it. The model does not
and cannot show that a real backend meets it; that rests on the source and on the probe and mutant
evidence below. What the model does show is what the ctx-level properties need from it: the controls
that drop it (`IgnoreRemoved`, the breach) violate `NoStaleWatcherDispatch`.

`IgnoreRemoved` is a regression of the `Suppress` mode (the drain returns a removed registration's
report): it violates `GDel` (`MC_Buggy_IgnoreRemovedGDel`) and, across batches, once a later
lifetime has taken the slot, `NoStaleWatcherDispatch` (`MC_Buggy_IgnoreRemoved`). The quarantine
cannot help there: the delete happened at depth 0, so the slot was freed at once, legitimately.

## Assume-guarantee

Three kinds of assurance, kept apart in every table below. They are complementary, not
interchangeable; an assumed guarantee is never marked verified.

- **VERIFIED**: checked by TLC in this model, within its assumptions and bounds. A property of the
  ctx-level mechanism as modelled; not a proof that the C code implements the model.
- **ASSUMED**: taken as given by the model (encoded into the backend abstraction); TLC checking it in
  an ok config shows only that the encoding is faithful, never that a backend meets it.
- **SUPPORTED**: backed by evidence outside the model, either **runtime** (the review probe and the
  mutants M1, M2, M3, on the backends named) or **source only** (read in the code, not run).

### What this model verifies (VERIFIED, under A-W1 or A-W2, A-W3, A-W4, A-W6, A-W7, its bounds)

| Property | Meaning | Verified | Runtime support |
| --- | --- | --- | --- |
| `NoStaleWatcherDispatch` | a delivered event goes to the lifetime whose registration produced it; no report of an ended lifetime reaches a later lifetime in the same slot | TLC: every ok config, both modes; controls `NoQuarantineABA` (+`_Suppress`), `InnerReclaimABA`, `IgnoreRemoved`, `Limit_CloseBeforeDelABA` | probe `same_batch`, `same_batch_nested`, `cross_batch`, `cross_batch_reuse_fd` PASS on epoll, kqueue, poll, Windows select(), pollcomp, io_uring, IOCP; M1 FAIL on epoll, kqueue, Windows select(), io_uring, IOCP; M2 (io_uring), M3 (IOCP) FAIL |
| `NoDispatchAfterDel` | an ended lifetime's callback is never invoked again, also for events of the batch being dispatched that were drained before the delete | TLC: every ok config; control `NoMembershipCheck` | probe `victim_called_after_del=0` on every probed backend; no mutant of the scan run |
| `NoUseAfterFree` | a dispatch never reads a freed slot | TLC: every ok config; control `NoCheckNoQuarantine` | no runtime evidence specific to it (ASan builds of `test_watcher_aba` are the suite's check) |
| `QuarantineSound` | a slot deleted while a bracket is open stays allocated until the OUTERMOST bracket closes | TLC: every ok config, nesting 2 and 3; controls `NoQuarantine`, `InnerReclaim`; witnesses `NestedHeld`, `NestedHeld2` | M1 (no quarantine) FAIL on five backends, as above; the inner-End mutation was not run natively (`watcher_aba.nested_reclaim_at_outermost` is the suite's check) |

In the ok configs `NoDispatchAfterDel`, `NoUseAfterFree` and `QuarantineSound` are close to
restatements of the mechanism (the scan, the scan with the quarantine, the quarantine itself); their
non-vacuity rests on their controls (`NoMembershipCheck`, `NoCheckNoQuarantine`, `NoQuarantine`,
`InnerReclaim`). `NoStaleWatcherDispatch` is the property with real compositional content: it holds
only when the quarantine, the outermost-only reclaim, the membership scan and the backend's `G_del`
hold together, and each of its controls drops one of them.

### What this model assumes (ASSUMED)

| # | Assumption | Mode / config | Checked in the model as | Not verified by the model |
| --- | --- | --- | --- | --- |
| A-W1 | `G_del` by confirmed detachment | `Backend = "Detach"` | `GDel`, `DetachConfirmed` (hold by construction); dropped by the breach (`MC_Limit_CloseBeforeDel*`) | that any backend detaches: see the per-backend table |
| A-W2 | `G_del` by suppression of late reports | `Backend = "Suppress"` | `GDel` (holds by construction); dropped by `IgnoreRemoved` (= M2, M3) | that io_uring and IOCP suppress: see the per-backend table |
| A-W3 | The caller deletes a watcher before closing its handle (the caller's side of `kl_watcher_del`) | every config but `MC_Limit_*` | `Breach = FALSE`; `MC_Limit_CloseBeforeDel` violates `DetachConfirmed`, `MC_Limit_CloseBeforeDelABA` shows the survivor's report reaching a later lifetime as spurious readiness, as the contract says | out of contract; the probe's `breach_close_before_del` observed the survivor on epoll only (OBS) |
| A-W4 | A batch drained from more than one event is dispatched inside a bracket | every config | the model's loops always bracket; an unbracketed multi-event dispatch is the `NoQuarantine` control | Keel's three loops bracket (event_ctx.c:420/435, completion_core.c:41/101, http_server.c:755/1016: source); an external dispatcher must (the batch contract at `kl_event_dispatch`) |
| A-W5 | A connect posted on a watcher is not reported after its delete | not modelled here | nothing | `completion_retire` (`DelImpliesCancel`, `NoDispatchToDetached`, under A-d1-1 to A-d1-4) |
| A-W6 | One loop thread: each step is atomic, no concurrent `kl_watcher_*` | every config | atomic steps | the single-threaded event loop (CLAUDE.md) |
| A-W7 | A refused `kl_event_add` leaves no registration that reports: none, or (Suppress) one already marked removed | every config with `AddFails = TRUE` | `AddFail` adds a registration only as `removed` (Suppress); dropped by `AddFailLeak` (`MC_Buggy_AddFailLeak`) | that each backend's refused add leaves nothing: see "A refused add" below |

### Per backend: the assumed mode and its support

| Backend | ASSUMED mode | Basis in source | SUPPORTED by |
| --- | --- | --- | --- |
| epoll | Detach (A-W1) | `kl_event_del_builtin` (event_epoll.c:58-61): `EPOLL_CTL_DEL`, which also drops a ready-list entry not yet returned | runtime: probe PASS (Linux); M1 FAIL |
| kqueue | Detach (A-W1) | `kl_event_del_builtin` (event_kqueue.c:222-242): `EV_DELETE` of both filters with `EV_RECEIPT` | runtime: probe PASS (macOS); M1 FAIL |
| poll | Detach (A-W1) | `kl_event_del_builtin` (event_poll.c:201-223): the entry leaves the arrays; each wait polls the arrays afresh | runtime: probe PASS (Linux, macOS); no mutant run |
| Windows select() | Detach (A-W1) | `kl_event_del_builtin` (event_winselect.c:194-212): the entry leaves the arrays (`find_slot`) | runtime: probe PASS (sockets, Windows); M1 FAIL |
| pollcomp (watches) | Detach (A-W1) | `kl_internal_pollcomp_ev_del` (event_pollcomp.c:163-173) frees the watch; each drain builds its poll set from the watch list and surfaces `KL_COMP_WATCHER` from it (:819-847) | runtime: probe PASS (Linux, macOS); no mutant run |
| io_uring | Suppress (A-W2) | `kl_event_del_builtin` (event_iouring.c:482-522) sets `removed`, queues a poll remove for an armed watch (or frees an unarmed one at once); the drain frees a removed watch's CQE unreported, whatever its result (:1650-1654) | runtime: probe PASS (Linux); M1 FAIL; M2 (`removed && res <= 0`: a removed watch's fired poll reported) FAIL in the cross-batch cases |
| IOCP | Suppress (A-W2) | `kl_event_del_builtin` (event_iocp.c:658-681) frees a watch with no I/O in flight (`watch_rearm`) at once, else sets `watcher_removed` and calls `CancelIoEx`; the drain frees the aborted probe unreported (:1805) | runtime: probe PASS (sockets, Windows); M1 FAIL; M3 (the `watcher_removed` drop removed) FAIL in the cross-batch cases |
| lwIP sockets | Detach (A-W1) | `lwev_del` (event_lwip.c:149-164): the entry leaves the poll arrays | source only: not probed (a qualification limitation) |
| lwIP raw | Detach (A-W1) | `lwr_ev_del` (event_lwip_raw.c:173-178) -> `kl_lwr_client_unwatch` clears `watcher_mask` (lwip_raw_glue.c:1036-1039); the drain's relay `kl_lwr_next_client_ready` skips a zero mask (:1049-1054), so no report is produced | source only: not probed |
| UEFI EFI_TCP4 | Detach (A-W1) | `el_del` (event_efi.c:209-215) clears `in_use`; the drain relays only `in_use` watches (:597-607) | source only: not probed |

"probe PASS" means the four stale-event cases (`same_batch`, `same_batch_nested`, `cross_batch`,
`cross_batch_reuse_fd`) passed on the unmutated tree; "M1 FAIL" means the quarantine mutant failed
the two same-batch cases there; M2 and M3 failed the two cross-batch cases. The probe and mutants are
review evidence, not part of the suite: `keel4/work-20261207/watchergen-oBL6SS` (export `6bfb60b7`,
tree `11e3e479`; logs under `logs/`, `logs/core/`, `logs/edge/logs/`). It ran at `6bfb60b7`, an
ancestor of main e0270ea7 (the integrated d1 change), and transfers: every backend `src/event_*.c` is unchanged since;
`event_ctx.c` gains only the connect cancel in `kl_watcher_del` (dead for a plain watcher, which never
has `connect_posted` set), the `KEEL_DEBUG` failed-removal counter, `dispatch_watcher` factored
out of `keel__event_dispatch_watcher` with a connect flag (the plain watcher path passes 0 and is
unchanged), and `const` on the connect helpers' `watcher_udata`; `completion_core.c` gains only the `KL_COMP_CONNECT` routing; lwIP raw gains only the
connect drop (`kl_lwr_client_drop_connect`), and lwIP was not probed in any case. The suite's deterministic
regression is `tests/test_watcher_aba.c` (it fails with the quarantine removed).

## A refused add (AddFail, A-W7)

`kl_watcher_add` of a handle not yet watched links a new node and calls `kl_event_add`; when the
backend refuses, the node is unlinked and freed in the same call, also inside a dispatch bracket
(event_ctx.c:200-207). That is safe only if no event can name the node afterwards: nothing drained
before the call can (the node is new), so what matters is what the refused backend call leaves
(A-W7, the provider requirement on `kl_event_add` in include/keel/event.h). `AddFail(s)` models the
call: a lifetime that begins and ends in one step, its slot free again at once at any depth, and in
the `Suppress` mode optionally a registration already marked removed.

| Backend | What a refused add leaves (source) | SUPPORTED by |
| --- | --- | --- |
| epoll | nothing: one `EPOLL_CTL_ADD` (event_epoll.c:40) | source only |
| kqueue | nothing: every change list with `EV_RECEIPT`, and the filters the refused call created deleted again (`kq_rollback`, event_kqueue.c:85, :156); before this change a READ\|WRITE add of a descriptor without a write filter kept the read filter (probe N4). Which filters a call "created" is read from the backend's per-descriptor record, so A-W7 holds on kqueue only while that record matches the kernel: under A-W3 (delete before close). A descriptor closed during the call loses all its filters with the close (nothing survives); one closed earlier without a delete and its number reused leaves the record stale, and a refused add may then leave a filter on the new file (out of contract, like `MC_Limit_*`) | runtime: `watcher_failure.kqueue_refused_add_rolls_back`, `kqueue_refused_add_leaves_the_record_unchanged` (macOS); mutants MC (no rollback) and ML (record written before the kernel accepted) fail them; the review's breach observation K3 saw the stale-record case report to the previous binding |
| poll | nothing: its arrays grow before any entry changes (event_poll.c:153) | source; probe N1 (an fd >= 64 whose map growth fails: nothing reported) |
| Windows select() | nothing: `resize` before any entry changes (event_winselect.c:143) | source only |
| pollcomp | nothing: the watch record is its only allocation (event_pollcomp.c:140) | source; probe N1 |
| io_uring | nothing: a new watch whose first arm finds no SQE is freed again before anything is queued (event_iouring.c:433) | runtime: probe N6a; `watcher_failure.refused_add_leaves_nothing` (Linux) |
| IOCP | Suppress: a probe posted before the watch record's allocation failed is cancelled with `watcher_removed` set and retired by the drain unreported (event_iocp.c:603) | source; probe N1 (nothing reported) |
| lwIP sockets | nothing: its arrays grow before any entry changes (event_lwip.c:117) | source only |
| lwIP raw | never refuses (`lwr_ev_add` records the handle and returns 0) | source only |
| UEFI | nothing: a full watch table refuses before recording (event_efi.c:182) | source only |

The model's finding: with A-W7, `AddFail` reaches no state that `Add` followed by `Del` at depth 0
does not (the ok configs' distinct state counts are unchanged by it: 2789, 23229, 974119, 2780741,
505295, as before), because the failed call touches neither the stack nor the held reports, so it
commutes with the bracket. A refused add is therefore exactly as safe as an add deleted outside any
batch, which is why it needs no quarantine. Without A-W7 (`AddFailLeak`) the leftover registration's
report reaches the next lifetime in the freed slot (`MC_Buggy_AddFailLeak`); in the `Suppress` mode
A-W7 rests on the same removed drop as `G_del` (`MC_Buggy_IgnoreRemovedAddFail`). The witnesses
show the step reachable inside a bracket (`MC_Witness_AddFail`) and with a removed registration
left (`MC_Witness_AddFailSuppress`).

`AddFails = FALSE` in the five configs whose recorded counterexample pins the delete path
(`MC_Buggy_IgnoreRemoved`, `MC_Buggy_IgnoreRemovedGDel`, `MC_Witness_LateSuppressed`,
`MC_Witness_LegitOnReuse`, `MC_Witness_LegitOnReuse_Suppress`): with it, TLC's shortest trace goes
through `AddFail` instead, which would change their recorded identity; the same violation through
`AddFail` is the new control `MC_Buggy_IgnoreRemovedAddFail`. Every other config has `AddFails =
TRUE`, the ok configs included.

### The rest of the failure contract (not modelled)

A refused `kl_watcher_mod`, and a refused upsert through `kl_watcher_add`, allocate and free no node
and change no lifetime: they keep the previous registration whole (node fields and backend state,
include/keel/event_ctx.h). That is a property of single calls on one registration, not of the
storage and batch interleavings this model explores, so it is pinned by tests instead:
`watcher_failure.refused_upsert_keeps_the_old_binding` (T2), `refused_mod_keeps_the_old_interest`
(T3), `kqueue_refused_mod_keeps_read` (T5), `kqueue_refused_mod_keeps_the_hangup_mark` (T6),
`mod_with_a_backend_allocation_failure` (T9, IOCP), and in `test_iouring_sqe_fail.c`
`mod_in_the_callback_without_an_sqe_is_deferred`, `dispatch_rearm_without_an_sqe_is_deferred`,
`idle_arm_without_an_sqe_fails_after_teardown_begins` (T7) and
`armed_mod_without_an_sqe_keeps_the_old_mask` (T8).

### Compatibility with the existing contracts

- **Quarantine.** Unchanged. A refused add frees its node at once inside a bracket; the model shows
  that is safe under A-W7 (above). Del, Begin, Dispatch and End are unchanged, and every ok config
  checks `QuarantineSound` and `NoStaleWatcherDispatch` with `AddFail` enabled.
- **Connect retirement (d1).** Unchanged. `kl_watcher_del` still cancels a posted connect
  (`connect_posted`) before it unlinks; a refused add creates a node with `connect_posted = 0`
  that nothing can mark (`keel__watcher_connect_posted` finds only linked nodes, and the node is
  never linked after the call). A refused upsert or mod keeps the node, and with it a posted
  connect's mark, so a later delete still cancels it. The detached watcher's first arm (a
  `kl_watcher_mod` after the connect reported) is an ordinary mod: refused, the node keeps its
  stored mask and no relay is armed, as before.
- **Watcher lifecycle (`kl_watcher_del`).** Unchanged: logical removal at once, quarantine to the
  outermost bracket, `G_del` by detachment or suppression. On io_uring a deferred arm (a registered
  watch, no poll in flight, `arm_unsent`) is freed with the watch by `kl_event_del` like any idle
  watch, and the drain skips a removed watch's deferred arm, so a deferred arm cannot outlive a
  delete or report after it.

## Composition with completion_retire

| This model | completion_retire |
| --- | --- |
| dispatch and storage-lifetime safety: which lifetime an event reaches, and that a slot is not freed or reused while an event may still name it | operation and resource retirement: every posted op reaches one retirement, and its record, buffers and token are reclaimed only after it |
| **logical** removal: `kl_watcher_del` unlinks at once and quarantines the node; the callback is never called again | **physical** retirement of posted ops and, for watches, only at the loop's close: `kl_event_ctx_free` deletes every watcher before the close, and an armed watch is retired by the close like any armed op. Runtime watch removal (`kl_event_del_builtin`'s poll remove and its `remove_unsent` retry) is in its "Not modelled" list |
| assumes `G_del` (A-W1, A-W2): the backend reports nothing of an ended lifetime after del. In the `Suppress` mode the drain's drop of a removed registration's report, and that registration's retirement, are part of the ASSUMED abstraction, not verified here | nothing: the runtime retirement of a removed io_uring watch or IOCP probe is not modelled there either. Its K18 (a poll remove in the same submission batch as its poll add, unmeasured) stays the open item; it bears on whether that retirement happens, not on `G_del`, since the drain checks `removed` before the result (event_iouring.c:1698) |
| assumes A-W5 for a posted connect | guarantees it: `DelImpliesCancel`, `NoDispatchToDetached` |

Neither model assumes that logical cancellation or removal is physical retirement. Here, a
`Suppress` registration stays in `regs` after its delete until its final report is drained (or is
retired at once only when nothing is in flight), and the quarantined node is freed only at the
outermost `End`, independently of the backend. completion_retire keeps "cancellation requested",
"cancellation acknowledged" and "physical reclamation" as separate facts.

**The runtime retirement of a removed io_uring watch or IOCP probe is in NEITHER model.** Here it is
part of the ASSUMED `Suppress` abstraction (A-W2); completion_retire retires watches only at the
loop's close. What supports it is the source (event_iouring.c:482-522 and :1698-1702,
event_iocp.c:658-681 and :1805) and the tests and review evidence named in the per-backend table;
completion_retire's K18 remains the open item for io_uring.

## Action to code

| Action | Code (at the failure-atomicity change) |
| --- | --- |
| `Add(s)` | `kl_watcher_add` for a handle not yet watched (event_ctx.c:160-207): `kl_malloc`, `gen`, push on `ctx->watchers` (:196-198), `kl_event_add` with `watcher_tag(w)` (:200). The upsert of a watched handle (:170-185) changes no node's identity and is not modelled |
| `AddFail(s)` | the same with `kl_event_add` refused: the node is unlinked and freed in the same call (:200-207), at any depth, with no quarantine; the backend keeps what A-W7 allows (nothing; or, Suppress, a registration already marked removed: IOCP, event_iocp.c:603) |
| `Del(s)` | `kl_watcher_del` (event_ctx.c:326-361): the connect cancel (:334-342, completion_retire), unlink (:343), `kl_event_del` whatever it returns (:344), quarantine on `ctx->retired` at `dispatch_depth > 0` (:346-353) else `kl_free` (:355) |
| `BackendDel(l)` | per backend, the table above (`Detach`: the registration gone; `Suppress`: marked removed, or freed at once with nothing in flight) |
| `Fire` | the kernel or provider notes readiness (not Keel code); in `Suppress`, also a late report of a removed registration |
| `Begin` | `kl_event_ctx_dispatch_begin` (event_ctx.c:378-383), called by `kl_event_ctx_run` (:420), `kl_internal_comp_run` (completion_core.c:41) and the server loop (http_server.c:755); nested: a callback that runs its own tick, once the outer batch is drained |
| `Drain` | `kl_event_wait` (event_ctx.c:426; http_server.c:761) or `kl_internal_comp_drain` (completion_core.c:43): any subset of the held reports; in `Suppress`, a removed registration's report is dropped and the registration retired (event_iouring.c:1698-1702, event_iocp.c:1805) |
| `Dispatch(e)` | `kl_event_dispatch` (event_ctx.h:371-379) -> `keel__event_dispatch_watcher` -> `dispatch_watcher` (event_ctx.c:453-486): the membership scan by address, no dereference (:457-461), then `on_ready` (:470); called from event_ctx.c:429, completion_core.c:96 (`KL_COMP_WATCHER`), http_server.c:812 |
| `End` | `kl_event_ctx_dispatch_end` (event_ctx.c:385-389): depth - 1, and at 0 `kl_ctx_reclaim_retired` (:367-373); at event_ctx.c:435, completion_core.c:101, http_server.c:1016 |

## Configs

`Slots = {1, 2}`, `MaxLife = 3`, `MaxDepth = 2` unless stated; `AddFails = TRUE` except in the five
configs named in "A refused add". Each control lists only the invariant
it is expected to violate.

| Config | Tier | Expect | Shows | Native counterpart |
| --- | --- | --- | --- | --- |
| `MC_Detach` | subset | ok: the four VERIFIED properties, `TypeOK`, and the ASSUMED encodings `GDel`, `DetachConfirmed` | detachment mode | probe, every Detach backend |
| `MC_Suppress` | subset | ok: the four VERIFIED properties, `TypeOK`, the ASSUMED encoding `GDel` | suppression mode | probe, io_uring and IOCP |
| `MC_Detach_Full` | full | ok | 3 slots, 4 lifetimes, nesting 3 | |
| `MC_Suppress_Slots3` | full | ok | suppression: 3 slots, 4 lifetimes, nesting 2 | |
| `MC_Suppress_Nest3` | full | ok | suppression: 2 slots, 4 lifetimes, nesting 3 | |
| `MC_Buggy_NoQuarantine` | subset | `QuarantineSound` | delete frees at once inside a batch (M1, event_ctx.c:346) | M1 |
| `MC_Buggy_NoQuarantineABA` | subset | `NoStaleWatcherDispatch` | M1: the freed slot taken in the same batch, the stale event delivered | M1 killed `same_batch`, `same_batch_nested` on every probed backend |
| `MC_Buggy_NoQuarantineABA_Suppress` | subset | `NoStaleWatcherDispatch` | the same in suppression mode: the removed flag does not help an event already drained | M1 on io_uring and IOCP |
| `MC_Buggy_InnerReclaim` | subset | `QuarantineSound` | every `End` reclaims (the depth test at event_ctx.c:387 dropped) | none run (model-only control) |
| `MC_Buggy_InnerReclaimABA` | subset | `NoStaleWatcherDispatch` | the same: an outer-batch event reaches the lifetime that took the slot an inner `End` freed | none run |
| `MC_Buggy_IgnoreRemoved` | subset | `NoStaleWatcherDispatch` | suppression mode without the removed drop: a late report reaches the next lifetime, across batches | M2 (io_uring), M3 (IOCP) killed `cross_batch`, `cross_batch_reuse_fd` |
| `MC_Buggy_IgnoreRemovedAddFail` | subset | `NoStaleWatcherDispatch` | the same mutation through a refused add: the removed registration a refused add leaves (IOCP) reports to the next lifetime in its slot | none run (model-only control) |
| `MC_Buggy_AddFailLeak` | subset | `NoStaleWatcherDispatch` | A-W7 dropped: a refused add keeps its registration (kqueue before its rollback) | probe N4 at f97bcc95; mutant MC fails `watcher_failure.kqueue_refused_add_rolls_back` |
| `MC_Buggy_IgnoreRemovedGDel` | subset | `GDel` | the same mutation against the assumption | M2, M3 |
| `MC_Buggy_NoMembershipCheck` | subset | `NoDispatchAfterDel` | `dispatch_watcher` without its scan (event_ctx.c:457-461) | none run (model-only control) |
| `MC_Buggy_NoCheckNoQuarantine` | subset | `NoUseAfterFree` | no scan and no quarantine: the dispatch reads a freed slot | none run |
| `MC_Limit_CloseBeforeDel` | subset | `DetachConfirmed` | out of contract (A-W3): an epoll registration survives a close-before-delete | probe `breach_close_before_del` (OBS) |
| `MC_Limit_CloseBeforeDelABA` | subset | `NoStaleWatcherDispatch` | the survivor's report reaches a later lifetime as spurious readiness | probe `breach_close_before_del` on epoll: `c_calls_from_old_file=1` |
| `MC_Witness_AddFail` | subset | `W_AddFail` | a refused add inside a bracket: the node freed at once, no registration | `watcher_failure.refused_add_leaves_nothing` |
| `MC_Witness_AddFailSuppress` | subset | `W_AddFailSuppress` | suppression: a refused add leaves a registration already marked removed | none run (IOCP source) |
| `MC_Witness_DelInBatchReuse` | subset | `W_DelInBatchReuse` | deletion inside a batch, held, then the slot reused after the outermost `End` | `watcher_aba.nested_reclaim_at_outermost`, `depth_zero_immediate_free` |
| `MC_Witness_NestedHeld` | subset | `W_NestedHeld` | depth 2: the inner `End` reclaims nothing | `watcher_aba.nested_reclaim_at_outermost` |
| `MC_Witness_NestedHeld2` | subset | `W_NestedHeld2` | depth 3: a quarantine held across two inner `End`s | `watcher_aba.nested_reclaim_at_outermost` (depth 2 only) |
| `MC_Witness_StaleDropped` | subset | `W_StaleDropped` | the scan consumes an event of a lifetime deleted earlier in the batch | probe `same_batch` (`victim_called_after_del=0`) |
| `MC_Witness_LateSuppressed` | subset | `W_LateSuppressed` | suppression: a late report of an ended lifetime dropped after its slot was reused | probe `cross_batch` on io_uring, IOCP |
| `MC_Witness_LegitOnReuse` | subset | `W_LegitOnReuse` | detachment: legitimate dispatch to its own lifetime in a reused slot | probe `c_live=1` |
| `MC_Witness_LegitOnReuse_Suppress` | subset | `W_LegitOnReuse` | the same in suppression mode | probe `c_live=1` on io_uring, IOCP |

The non-vacuity of the ok configs rests on the witnesses (deletion, reuse in both modes, legitimate
dispatch in both modes, nested quarantine, a stale event consumed, a late report suppressed, a
refused add inside a bracket, a refused add leaving a removed registration) and on
each control violating exactly its named invariant under one dropped mechanism.

Measured (TLC 1.7.4, JDK 21, x86-64 Linux, one worker, `-fp 0 -seed 0`): `MC_Detach` 2789 distinct
states, `MC_Suppress` 23229, `MC_Detach_Full` 974119, `MC_Suppress_Slots3` 2780741,
`MC_Suppress_Nest3` 505295 (the same with `AddFail` as before it: see "A refused add"); the controls
and witnesses well under a second of search each.
`tiers.txt` has the wall times. The suppression mode at three slots, four lifetimes and nesting 3
together (16917391 distinct states, no error, 5 min 13 s on that host; log
`rtx-85b4:~/keel-c-wlmodel-72344700/tmp/run.kw4fsu/tlc.log`, rerun by the review:
`keel4/work-20261207/wlreview-SdBCXl/logs/rtx/wl-MC_Suppress_Full-adhoc.log`) was run once and is
not a config: it is split into `MC_Suppress_Slots3` and `MC_Suppress_Nest3` to stay inside
the CI per-config budget.

## Not modelled

- The re-arm after a callback (event_ctx.c:471-485): the `gen` and mask check that re-arms only the
  registration that was dispatched, on one-shot backends (io_uring's poll). Covered by tests, not by
  this model.
- `kl_watcher_mod`, the upsert through `kl_watcher_add`, and an interest change on IOCP that retires
  the old probe (`watcher_removed` at event_iocp.c:639): no node is allocated or freed, and no
  lifetime begins or ends. Their failure atomicity is pinned by tests ("The rest of the failure
  contract" above).
- io_uring's deferred arm (`arm_unsent`, posted once by the first drain that obtains an SQE, before
  it waits): a registration that is accepted and armed later, not a new lifetime or a removal.
- Handle values and their reuse by the OS (the probe's `cross_batch_reuse_fd`): registrations are
  keyed by lifetime here; with A-W3 a reused handle value is a new registration.
- The detached watcher of a completion connect (`kl_internal_watcher_add_detached`) and the connect's cancel:
  `completion_retire`.
- `kl_event_ctx_free` (refused at depth > 0, event_ctx.c:98-101) and the loop's close.
- The overflow refusal of `kl_event_ctx_dispatch_begin` at `INT_MAX` (tests
  `watcher_aba.overflow_refusal*`).
- Liveness: nothing here needs a removed registration ever to retire (io_uring's K18 in
  `completion_retire`).
