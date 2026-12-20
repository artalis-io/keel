# KEEL: Architecture Invariants

**Status:** living document (R0). These are the *enforceable* invariants of Keel's networking
architecture; the rules every increment must preserve. Each is stated once, with why it matters
and an **anchor**: a header contract, a source seam, an executable gate, or a test that pins it to
real code. If an anchor and the code disagree, the code is authoritative and the anchor is a bug to
fix; not the other way round.

This document is deliberately about the **three-axis transport core**, not the whole HTTP feature
set. For the layered internals (parsing, routing, body readers, response modes) see
[architecture.md](overview.md); for the historical audit trail see
[audits/README.md](../archive/audits/README.md).

## Vocabulary

Introductory reasoning uses three nouns (see [keel_improvement_roadmap.md](../roadmap/roadmap.md)):

| Noun | Meaning | Canonical anchor |
|---|---|---|
| **Transport** | Semantic contract: `KlListener`, `KlStream`, `KlDatagram` | [stream.h](../../include/keel/stream.h), [datagram.h](../../include/keel/datagram.h), [listener.h](../../include/keel/listener.h) |
| **Engine** | Execution model: readiness or completion | [event.h](../../include/keel/event.h), [completion.h](../../src/completion.h) |
| **Provider** | Network stack: POSIX, Winsock, lwIP, EFI | [socket.h](../../src/socket.h), [socket_posix.c](../../src/socket_posix.c) |

"Event backend", "completion backend", and provider names remain valid implementation terms.

---

## The invariants

### I1: Semantic transports do not expose readiness/completion differences

A protocol built on `KlStream`/`KlDatagram`/`KlListener` sees the *same* Keel-level behavior
regardless of whether the loop underneath is readiness or completion. The engine model is an
implementation detail of the driver, never a branch in protocol code.

- **Why:** it is what makes the event axis replaceable. If protocols could observe the model, every
  backend swap would be a protocol regression.
- **Anchor:** the transport banners in [stream.h](../../include/keel/stream.h) and
  [datagram.h](../../include/keel/datagram.h) both declare a *model-agnostic* contract; the datagram
  facade proves it by feeding two capability-selected adapter tables into one state machine
  ([datagram.c](../../src/datagram.c); `dg_comp_*` vs `dg_rdy_*`).
- **Enforced by:** the same-facade live test runs over readiness and completion via
  `kl_event_ctx_init` (`tests/test_datagram_live.c`); the axis matrix in
  [keel_axis_audit.md](../archive/audits/keel_axis_audit.md).

### I2: Readiness registers interest; completion submits owned operations

The two engine models keep their native semantics. Readiness = register interest → wait → perform
op → handle `EAGAIN` → re-arm. Completion = construct owned op → submit → track lifetime → receive
completion → retire/cancel/resubmit. No **production** backend is emulated in terms of the other
(epoll/kqueue/Windows select()/poll stay readiness; io_uring/IOCP stay completion). The one deliberate
exception is **pollcomp**; a portable *test double* that implements the completion contract over
`poll()` so the completion driver can be exercised under ASan on any POSIX host. It is explicitly a
CI/testing backend; the invariant this states is that production backends preserve their native
model, not that no adapter may ever bridge them for testing.

- **Why:** honest production models are correct and fast; a lowest-common-denominator emulation
  (shipping epoll-as-completion, or IOCP-as-readiness, in production) is both slower and a source of
  lifetime bugs. pollcomp is confined to CI precisely so production never pays that cost.
- **Anchor:** readiness interest is [event.h](../../include/keel/event.h) `kl_event_add`/`_mod`/`_del`;
  completion submission is [completion.h](../../src/completion.h) `kl_internal_comp_post_*` with by-value op
  descriptors. Selection is [event_caps.h](../../src/event_caps.h) (`KL_EVENT_CAP_COMPLETION`).
- **Enforced by:** [event_provider_design.md](../archive/designs/event_provider_design.md); the capability negotiation
  `kl_internal_event_ctx_sockets_compatible()`.

### I3: Logical close is distinct from physical retirement

Calling close/cancel on a transport is a *logical* request. The underlying storage (op state,
buffers, the transport object) must not be reused or freed until the backend proves the operation
can no longer touch it. `on_close` fires exactly once, only after every posted op has physically
retired.

- **Why:** on a completion engine a "cancelled" op can still complete later; freeing on the logical
  close is a use-after-free.
- **Loop teardown is not retirement delivery.** Freeing the event loop reclaims posted operations
  without dispatching them, so it ends lifecycles without completing them. Objects are released and
  driven to detachment first; the rule is on `kl_event_ctx_free` in
  [event_ctx.h](../../include/keel/event_ctx.h).
- **Anchor:** the CLOSE facet in [stream.h](../../include/keel/stream.h) ("CONFIRMED DETACHMENT; on_close
  fires once, only after both the receive and send ops are physically retired") and lifetime #1 in
  [listener.h](../../include/keel/listener.h).
- **Enforced by:** [datagram_contract.md](../contracts/datagram.md) close section;
  [datagram_step7b9_efi_close_design.md](../archive/designs/datagram_step7b9_efi_close_design.md) (the hardest close case).

### I4: Callback reentrancy and synchronous completion are supported

An arm/submit may complete *synchronously*, before it returns, and a callback may run reentrantly
or earlier in the same drained completion batch than a related event. Transport state machines are
written to survive this (iterative arm trampolines, not recursive re-arm).

- **Why:** several providers (and the resolver contract) legitimately complete inline; code that
  assumes async-only delivery corrupts state under them.
- **Anchor:** the READ facet in [stream.h](../../include/keel/stream.h) ("sync-completion-safe,
  iterative arm trampoline"); the resolver sync-completion contract in [CLAUDE.md](../../CLAUDE.md).
- **Enforced by:** the pollcomp double drives synchronous/scripted completions
  (`make smoke-pollcomp-asan`); public-facade mock tests (`tests/test_datagram_public.c`).

### I5: Completion-batch targets outlive every event that can reference them

Any object a completion event references (op, buffer, transport core, life token) stays valid until
*after* every event in the drained batch that could reach it has been dispatched. Ownership of a
life reference transfers into the op on submit and releases exactly once at its terminal event.

A `KlStream` over a Windows Named Pipe is in the token class: its `KL_COMP_PIPE_READ`/`_WRITE`
completions carry the same `KlCompLife` token as datagrams and route by it
([windows_named_pipes.md](windows_named_pipes.md) §3.2). A socket stream is in the raw-`target` class
below.

For classes that carry a raw `target` instead of a life token (stream, accept, connect, watcher),
the equivalent guarantee comes from **single-shot completion**; every backend emits exactly one
completion per submitted op, with no duplicate and no post-retirement completion; combined with the
class-specific guard (stream inflight-pin, accept force-reap, connect physical-abort). **Single-shot
is therefore a load-bearing contract:** a new completion backend must uphold it or supply its own
stale-completion guard (R3a inventory; R3b decision). **Covered** by `tests/test_stream_single_shot.c`
(R3b-T1); a real-seam regression over pollcomp (deterministic oracle) + native io_uring / IOCP:
post one READ / one WRITE, drain the sole completion, then trigger more peer activity and drain again,
asserting no second completion.

The **watcher** guard is the `kl_event_dispatch` ctx-list scan **plus batch-bracketed deferred
reclamation** (R3b-W): the scan alone matched by pointer identity and had a pointer-reuse ABA hole
(a freed node's address reused within the same drained batch misdelivered the stale event; single-
shot did not prevent it; the stale event is the legitimate one completion). **Resolved** by
`kl_watcher_del` deferring a node's free while a dispatch bracket is open
(`kl_event_ctx_dispatch_begin`/`end` around all three internal loops), so the address cannot be
reused mid-batch. Regression: `tests/test_watcher_aba.c` (readiness / completion / server loops +
nested / overflow / depth-0), demonstrated to fail against the pre-fix behavior.

- **Why:** two related events in one batch, where the first frees the second's target, is the
  canonical completion UAF. A generation/lifetime token makes stale targets a safe no-op instead;
  for raw-`target` classes, single-shot + the class guard makes the freed-then-referenced sequence
  unreachable rather than merely survivable.
- **Anchor:** [completion.h](../../src/completion.h) `KlCompletionEvent.life` + `retain_life` (the
  borrowed-vs-transferred rule), released *iff* `!retain_life` at both sites,
  [completion_core.c](../../src/completion_core.c), [datagram.c](../../src/datagram.c).
- **Enforced by:** ASan/UBSan/LSan over the completion driver (`make smoke-pollcomp-asan`,
  container `make smoke-iouring-asan`); the R3 lifetime audit builds the full target table.

#### Watcher lifecycle

The contract text is on `kl_watcher_del` in [event_ctx.h](../../include/keel/event_ctx.h), on
`kl_event_del` (with the `KlEventOps.del` provider requirement) in
[event.h](../../include/keel/event.h), and on `KlCompletionOps.cancel` in
[completion.h](../../src/completion.h). In short:

- **Identity** is (ctx, fd): one watcher per handle per context.
- **Logical removal is synchronous.** `kl_watcher_del` unlinks the watcher whatever the backend
  reports; its callback is never invoked again, and events for it already drained into the current
  batch are discarded by the dispatch scan.
- **Quarantine until batch end.** A node removed during a bracketed batch (a callback dispatched by
  Keel's own loops, or within `kl_event_ctx_dispatch_begin`/`_end`) stays allocated until the
  outermost bracket closes, so no watcher added in that batch can take its address; a node is never
  dereferenced after removal. An external dispatcher calling `kl_event_dispatch` without the bracket
  gets the immediate free, as the batch contract on `kl_event_dispatch` allows.
- **Physical retirement is the backend's.** Once `del` returns, no later wait or drain reports the
  udata of the registration `add`/`mod` made (a posted connect is covered by the cancel requirement
  instead). A backend that cannot remove synchronously neutralises the registration and
  retires it itself (io_uring: poll remove, the removed watch's completion freed unreported; IOCP:
  `CancelIoEx`, the aborted probe freed unreported).
- **A posted connect is the substrate's to cancel.** `kl_internal_comp_post_connect` marks the watcher its
  tag names (`connect_posted`, only when the backend accepted the post); the completion tick clears
  the mark when the connect reports, before the watcher's callback runs; `kl_watcher_del` that finds
  the mark cancels the connect (`kl_internal_comp_cancel`), once, before it unlinks the watcher. After the
  cancel no `KL_COMP_CONNECT` for it is surfaced, so it never reaches a later watcher at the freed
  node's address, and the descriptor may be closed right after the delete. No caller cancels a
  connect itself; the async client does not. On lwIP raw the cancel also clears a connect result the
  slot already owes (`kl_lwr_client_drop_connect`, live slot or dead); before that it did not, and a
  later drain could still report it (`raw_connect_cancel_test`).
- **A failed backend removal** that can leave a registration behind comes, through the public API,
  only from a caller breach (close before delete; on epoll, the open file kept alive elsewhere). Logical removal and quarantine still
  hold. A registration that survives may report: its reports are dropped until a later watcher
  reuses the storage, then arrive as spurious readiness for that watcher's own handle and user_data.
  Only epoll can keep a registration after a refusal (while the open file lives on elsewhere);
  kqueue drops it on close. There is no recovery mechanism; a `KEEL_DEBUG` build reports each
  refusal the backend reports (epoll, kqueue). poll, Windows select() and the completion backends
  return 0 for a close before delete, so the report is not a general breach detector.

Per-backend evidence for the stale-event cases (a deleted watcher's event later in the same batch, a
reused node address, a reused descriptor number), from a review probe run on the real backends with
a LIFO allocator that forces address reuse, and from mutants that remove the quarantine or a
backend's retirement step:

Three kinds of assurance, kept apart: VERIFIED (checked by TLC in the `watcher_lifecycle` model:
`NoStaleWatcherDispatch`, `NoDispatchAfterDel`, `NoUseAfterFree`, `QuarantineSound`, for the
ctx-level mechanism, under the backend's assumed mode), ASSUMED (the backend's removal guarantee, in
one of two modes the model takes as given: confirmed detachment, or suppression of late reports by a
removed flag) and SUPPORTED (runtime evidence from the probe and mutants, or source reading only). An
assumed guarantee is never verified by the model.

| Backend | ASSUMED (model mode) | SUPPORTED: status | SUPPORTED: evidence |
|---|---|---|---|
| epoll | detachment | CONFIRMED (runtime) | probe, Linux; quarantine mutant killed |
| kqueue | detachment | CONFIRMED (runtime) | probe, macOS; quarantine mutant killed |
| poll | detachment | CONFIRMED (runtime) | probe, Linux and macOS |
| pollcomp | detachment | CONFIRMED (runtime) | probe, Linux and macOS |
| io_uring | suppression (`removed`) | CONFIRMED (runtime) | probe, Linux; quarantine mutant and removed-watch retirement mutant killed |
| Windows select() | detachment | CONFIRMED (runtime) | probe (sockets), Windows; quarantine mutant killed |
| IOCP | suppression (`watcher_removed`) | CONFIRMED (runtime) | probe (sockets), Windows; quarantine mutant and aborted-probe retirement mutant killed |
| lwIP raw, lwIP sockets | detachment | source only | not probed: a qualification limitation |
| UEFI EFI_TCP4 | detachment | source only | not probed: a qualification limitation |

The deterministic regression in the suite is `tests/test_watcher_aba.c` (it fails with the
quarantine removed).

The TLA+ model [`verification/tla/watcher_lifecycle`](../../verification/tla/watcher_lifecycle/README.md) checks the deletion, quarantine and dispatch invariants, with the backend removal kept as an assumption in two modes (detachment, suppression) and the review mutants as its controls.

A connect posted on a watcher that is then deleted, with no cancel by the caller, while another
watcher takes the freed node's address (`connect_posted_on_a_deleted_watcher_is_cancelled_by_the_delete`
in `tests/test_watcher_aba.c`; the G4 case of `raw_connect_cancel_test` on lwIP raw): no report to
either watcher, and the backend surfaces no `KL_COMP_CONNECT`. Which deletes cancel is pinned in
`tests/test_unix_socket.c` (after the report, from its own callback, after `kl_watcher_mod`, through a
pool's release: none; while posted: exactly one) and in `tests/test_watcher_aba.c` (after a
refused post: none). With the cancel removed from `kl_watcher_del` the connect reports to the new
watcher:

| Backend | Status | Evidence |
|---|---|---|
| pollcomp | CONFIRMED | test, Linux and macOS; mutant without the cancel killed |
| io_uring | CONFIRMED | test, Linux; mutant without the cancel killed |
| IOCP | CONFIRMED | test, Windows; mutant without the cancel killed |
| lwIP raw | CONFIRMED | test (raw harness), Linux; mutant without the cancel killed |
| UEFI EFI_TCP4 | CONFIRMED | mock harness (`mock_efi_test`, the deleted-watcher case and its control), Linux; mutant without the cancel killed |
| readiness backends | not applicable | they post no connect: the mark is never set |

#### Provider assumptions (assume-guarantee)

What the substrate's connect cancel assumes of a completion provider, and what it guarantees in
return (A-d1-1 to A-d1-4; the TLA+ model `verification/tla/completion_retire` carries the same
entries in its assume-guarantee table), and what `kl_watcher_add` assumes of every event provider
when an add is refused (A-W7; carried by `verification/tla/watcher_lifecycle`).

| # | Assumption | Relied on by | Per backend |
|---|---|---|---|
| A-d1-1 | `KlCompletionOps.cancel` invokes no callback and does not re-enter the event context | `kl_watcher_del` calls it with the watcher still linked and goes on unlinking it | pollcomp frees or marks ops; io_uring marks, neuters and queues a cancel SQE; IOCP marks and calls `CancelIoEx`; lwIP raw aborts the connection with its callbacks detached first; EFI drops the queued op: none calls back |
| A-d1-2 | While a connect is posted on a handle, it is the only op posted on that handle | the cancel ends every op on the handle, so nothing else is cancelled with the connect | the async client posts nothing else on a connecting socket and arms its readiness watch only after the connect has reported |
| A-d1-3 | The connect cancel is strict: once it returns, no `KL_COMP_CONNECT` for the connect is surfaced by a later drain, a queued completion included | the guarantee below | pollcomp frees the op; io_uring and IOCP mark it aborted and drop its completion; lwIP raw aborts and clears an owed result; EFI drops the queued op |
| A-d1-4 | `KlCompletionOps.cancel` is idempotent: a second cancel of the same handle changes nothing the first did not | `kl_internal_comp_cancel` does not clear the watcher's mark, so a delete after an explicit cancel cancels again | io_uring skips an op already aborted; pollcomp has nothing left (the connect was freed by the first); IOCP sets the same mark again and a second `CancelIoEx` finds nothing or the same op; lwIP raw: the abort is a no-op on a dead slot and the drop of the owed result is idempotent; EFI: the queued op is already dropped |
| A-W7 | A refused `kl_event_add` leaves no registration that can report (the provider requirement on `kl_event_add`, event.h) | `kl_watcher_add` frees the node of a refused add at once, also inside a dispatch bracket, without the quarantine | epoll: one syscall; kqueue: `EV_RECEIPT` and the created filters deleted again; poll, Windows select(), lwIP sockets: arrays grown first; pollcomp, EFI: one record, allocated or refused first; io_uring: a new watch with no SQE freed before anything is queued; IOCP: a probe already posted is cancelled with `watcher_removed` and retired unreported; lwIP raw: never refuses. TLA+: `watcher_lifecycle` (`AddFail`, control `MC_Buggy_AddFailLeak`) |

Guarantee: under these, once `kl_watcher_del` returns, no `KL_COMP_CONNECT` for a connect posted on
the handle is surfaced, to any watcher (A-d1-3 is the cancel requirement stated on
`KlCompletionOps.cancel` in [completion.h](../../src/completion.h)). The model checks it on io_uring,
IOCP and pollcomp (`DelImpliesCancel`, `NoDispatchToDetached`).

One window is not a cancel's: a connect's completion drained in a batch but not yet dispatched
(Happy Eyeballs losers deleted by the winner's callback in the same batch, say). The mark is still
set, so the delete cancels, and the cancel finds nothing on io_uring, pollcomp, IOCP and EFI (the
op was freed or untracked at the drain); on lwIP raw it aborts a connected loser, as the client's
own cancel did before. The drained event itself is discarded by the dispatch's liveness scan (the
node is quarantined until the batch ends).

#### Failure atomicity of `kl_watcher_add` / `kl_watcher_mod`

The contract text is on `kl_watcher_add` and `kl_watcher_mod` in
[event_ctx.h](../../include/keel/event_ctx.h), with the provider requirements on `kl_event_add` and
`kl_event_mod` in [event.h](../../include/keel/event.h). In short:

| Operation | Guarantee on failure (-1) |
|---|---|
| Add of a new watcher | No watcher remains, and no registration made by the call can report (A-W7). |
| Modify, and add on an already watched FD (upsert) | The previous registration is kept: the node's callback, user_data and mask unchanged, and the backend in its previous state. |
| Ownership | The user_data passed to a failed call is not retained; the caller may free it at once. |
| Dispatch | No callback observes a partly applied change: the node is written only after the backend accepted the change, and the dispatch re-arm re-installs the node's mask. |

Success means accepted, not that the backend can report on the FD. A descriptor that is not open
is reported nothing for on poll, io_uring (its poll request fails when processed) and lwIP sockets,
and with an empty ready mask on pollcomp; Windows select() accepts any valid handle value, and lwIP
raw and UEFI record any handle. On io_uring a change may be accepted and armed later (a DEFERRED
arm, distinct from success and from a terminal failure), and an interest change on a watch whose
poll is in flight is applied asynchronously (kernel 5.13 and later; an older kernel keeps the old
interest until the poll fires). See `kl_watcher_mod`.

Per backend (the runtime evidence is the analysis probe at f97bcc95, its rerun at this change, and
`tests/test_watcher_failure.c` plus the io_uring cases in `tests/test_iouring_sqe_fail.c`):

| Backend | Add | Modify / upsert | Residual |
|---|---|---|---|
| epoll | atomic syscall | atomic syscall | none |
| kqueue | change list with `EV_RECEIPT`, created filters deleted again | two phases: create the missing filters disabled (refused: deleted again), then enable/disable (no allocation); hang-up mark set only after success | breach only. FD closed DURING the call: no filter of the closed file survives, but an upsert or change fails with the registration gone. FD closed EARLIER without a delete and its number reused: the per-descriptor record is stale, and a refused change may leave a filter on the new file reporting to the previous binding |
| poll, lwIP sockets | arrays grown before any change | no allocation; refused only for an unregistered FD | phantom success for a descriptor that is not open (nothing reported) |
| Windows select() | arrays grown before any change | no allocation; refused only for an unregistered handle | any valid handle value accepted |
| pollcomp | one allocation | no allocation (an unwatched FD is added) | a descriptor that is not open is reported with an empty ready mask |
| io_uring | a new watch with no SQE is freed | idle: armed, or DEFERRED (0) to the first drain that obtains an SQE, posted once before that drain waits; poll in flight: the poll update (applied asynchronously) or -1 with nothing changed | after `kl_event_ctx_teardown_begin` an idle arm with no SQE fails, and a deferred arm still pending is dropped (the watch reports nothing until deleted); a poll update an older kernel refuses leaves the old interest until the poll fires; in a fork()ed child an add fails and a change or re-arm returns 0 with no effect |
| IOCP | a probe already posted is cancelled and retired unreported | pending: a new probe or -1 with the old probe and udata kept; idle: re-armed | an idle re-arm returns 0 also when its post is retried by a later drain, when the handle names no socket (orphaned: a breach), or when the socket is in error (reported on every drain); a handle this loop cannot show is still its socket is refused and its watch orphaned |
| lwIP raw | never refuses | never refuses | phantom success for an unknown handle |
| UEFI | a full table refuses before recording | the same | any handle recorded |

Before this contract a refused upsert left the old registration delivering to the new callback and
user_data, a refused mod's mask was installed by the next dispatch re-arm, a refused kqueue
READ|WRITE add kept its read filter under a freed node's tag, a refused kqueue mod could leave
nothing armed, and an io_uring re-arm with no SQE left the watch silently dead.

### I6: Platform backends are transport-mechanical, not protocol-aware

Event/completion backends and socket providers move bytes and deliver ops. They contain no HTTP,
TLS, WebSocket, HTTP/2, or PROXY knowledge, and no host socket-address types leak up into protocol
TUs. The backend receives operation kind, opaque target/lifetime, buffers, lengths, and mechanical
flags; never protocol-state enums.

- **Why:** protocol knowledge in a backend duplicates decisions per engine and couples the axes.
- **Anchor:** completion ops are neutral by-value descriptors (`KlDgramSendOp`/`KlDgramRecvOp` in
  [completion_io.h](../../src/completion_io.h), surfaced via completion.h); the address seam is
  [socket.h](../../src/socket.h) (`KlSockAddr`).
- **Enforced by:** `make check-sockaddr-neutral` ([Makefile](../../Makefile)) + the protocol-header grep
  in [keel_axis_audit.md](../archive/audits/keel_axis_audit.md) Goal 4. (R4 extends this to a protocol-state check.)
  For the one non-socket transport, `make check-pipe-seam` keeps Windows Named Pipe I/O inside its two
  mechanics TUs, overlapped only, off the socket axis, and free of consumer-protocol knowledge
  ([windows_named_pipes.md](windows_named_pipes.md) §6).

### I7: Integration-owned types do not enter `include/keel/*.h`

Optional third-party/platform implementations (nghttp2, mbedtls, lwIP, EFI) live under
`integrations/` and implement Keel-owned seams. Their dependency headers and types never appear in
the installed public API.

- **Why:** the core `libkeel` must build and install without any integration's dependency present.
- **Anchor:** `include/keel/*.h` references no `nghttp2_*`/`mbedtls_*`/`lwip`/`efi` type;
  integrations sit in `integrations/` (see [event_provider_design.md](../archive/designs/event_provider_design.md)).
- **Enforced by:** the freestanding-header gate `make freestanding-headers` ([Makefile](../../Makefile)),
  the public subset compiles with no hosted libc and no integration present.

### I8: Hot transport paths allocate no memory

Steady-state send/recv/accept allocate nothing. Buffers and op slots are preallocated at init;
backpressure is a bounded, fixed-capacity queue, not a growing one.

- **Why:** allocation on the data path is a latency and failure-mode hazard; bounded queues are also
  the backpressure mechanism.
- **Anchor:** the datagram fixed-slot send queue ([datagram.h](../../include/keel/datagram.h),
  "packet-slot bounded send queue"); the pre-allocated connection pool and inline `read_buf`
  ([architecture.md](overview.md), "No `malloc` during request handling"). All allocation goes
  through [allocator.h](../../include/keel/allocator.h).
- **Enforced by:** ASan/LSan smokes show no per-request allocation churn; the fixed-slot admission
  tests in [datagram_contract.md](../contracts/datagram.md).

### I9: Uncertain retirement quarantines storage rather than guessing

When a backend cannot prove an operation has retired (an abandoned firmware token that may still
write an inbound buffer), it *quarantines* the storage, retains the reference fail-closed, instead
of releasing and risking a UAF.

- **Why:** on exotic providers (EFI) physical retirement is genuinely unprovable at close; leaking a
  bounded amount of storage is strictly safer than a use-after-free.
- **Anchor:** the borrowed-ref path in [completion.h](../../src/completion.h) (`retain_life=1`) and the
  `KL_DGRAM_RETIRE_QUARANTINED` classifier; design in
  [datagram_step7b9_efi_close_design.md](../archive/designs/datagram_step7b9_efi_close_design.md).
- **Enforced by:** the EFI host-mock quarantine tests (`integrations/platform/uefi/tests/mock_efi_test.c`); the
  release invariant in I5 honors `retain_life` uniformly.

### I10: Protocols depend downward only through the Tier-1 transports

`KlListener`, `KlStream`, and `KlDatagram` are the **canonical Tier-1 semantic transports**. A
protocol-layer TU (HTTP/1.1, HTTP/2, WebSocket, SSE, client, redirect, …) reaches the network *only*
through them plus the socket/event abstractions; the dependency direction is
**`protocol → transport → driver/adapter → engine + provider`, one way**. A protocol TU includes no
platform networking/event system header and no raw completion seam (`completion.h`); it uses a lower
seam only when a missing semantic is documented and reviewed.

- **Why:** a protocol that reached `epoll_ctl`/`WSARecv`/the completion vtable directly would be
  pinned to one engine; the whole point of the three-axis split is that a protocol is written once,
  above the transport, and runs over every backend unchanged.
- **Anchor:** `make check-tier1-boundary` ([Makefile](../../Makefile)); the complement of
  `make check-sockaddr-neutral` (host socket-*address* types, I6). It is **default-deny**: *every*
  `src/*.c` + `src/protocols/*/*.c` is governed (no platform networking/event header, no `completion.h`
  / `completion_io.h` / `completion_http.h`) **except** the allowlisted `TIER1_INFRA`; the engine/provider/bridge layer (event
  backends, socket providers, platform glue, the completion driver/adapters, the transport state
  machines, and the run-loop / async-connect drivers). This is the **mechanical classification rule**:
  a newly added protocol TU is governed automatically, so the whole protocol layer; including the
  pure-byte TUs `http_router.c`/`http_cors.c`/`http1_chunked.c`/`http_body_reader_*.c`/`http1_parser_llhttp.c`; is covered, not just
  the network-facing subset. Include-based, so robust against the `WSA*`/overlapped mentions that
  appear only in explanatory comments (`http_connection.c`/`http_response.c`/`http_client_sync.c`).
- **`TIER1_INFRA` allowlist (with reason):** the bridge layer legitimately includes these headers.
  Notably `http_server.c` and `http_client_async.c` sit there because they drive the run loop / async connect
  via the Keel completion **tick** (`completion_io.h`: `kl_internal_comp_run` / `kl_internal_comp_post_connect`); a Keel
  orchestration seam, not a backend internal. A new infrastructure TU that needs the headers is added
  to `TIER1_INFRA` with a reason; nothing else may include them.
- **Address exceptions (separate, I6):** `dns_resolver.c` (the freestanding DNS-over-TCP fallback)
  carries a deliberate, documented *address* exception; which is why it sits outside the
  address-neutral set; and is governed by the Tier-1 boundary (it includes no platform/backend header).
- **Enforced by:** `make check-tier1-boundary` (found zero defects); the protocol-independence
  inventory in [keel_axis_audit.md](../archive/audits/keel_axis_audit.md) (Goal 4).

### I11: Files own their axis: substrate, protocols, and integrations do not cross

The tree is three disjoint homes, and code only depends *inward*. Generic substrate lives directly
under `src/`; protocol implementations under `src/protocols/<family>/` (http, http2, websocket, dns,
proxy_protocol); optional providers/adapters under `integrations/<role>/<backend>/` (tls, http2,
codec, platform). A substrate TU never includes a protocol header; a protocol TU never includes an
integration adapter header; an integration reaches core only through the public `include/keel/*.h`
surface or a **frozen, exactly-enumerated allowlist** of substrate seam headers (`socket.h`,
`platform.h`, `completion.h`, `completion_io.h`, `event_caps.h`, `event_builtin.h`,
`sockaddr_native.h`, `sockcompat.h`, `watcher_internal.h`, `resolve_sync.h`, `completion_life.h`,
`datagram_open.h`, `udp_cmsg.h`, `udp_cmsg_win.h`); never a protocol header. The deleted layouts
(the interim top-level `protocols/…` tree, the old flat `parsers/` backend directory, and bare
`src/<proto>.c` protocol modules) cannot return.

- **Enforced by:** five default-deny, self-canaried gates ([Makefile](../../Makefile)), all run in the
  CI Static-Analysis job. **G1** `make check-substrate-purity`, **G2** `make check-protocol-no-integration`,
  and **G3** `make check-integration-seam` classify *every* `#include` token; both `<...>` and
  `"..."`; against inventories derived from the tree (`tools/check_boundaries.sh`), so neither an
  include-search-path escape nor a newly named header slips past. **G4** `make check-protocol-home`
  is a committed ownership manifest (`src/substrate-tus.manifest`): a new bare-`src/` `.c` fails until
  it is declared substrate there or moved under `src/protocols/<fam>/`; the case dynamic derivation
  cannot decide. **G5** `make check-old-layout` (`tools/check_old_layout.sh`) is the single authoritative
  resurrection gate: it rejects re-introduction of the deleted layouts; a top-level `protocols`
  directory, old flat integration homes (structural role allowlist), the `spikes` tree, a `parsers`
  directory, and any unclassified integration file at a backend root (exact ownership via
  `integrations/non-test-files.manifest`);
  protocol test placement inside `tests/` stays owned by `check-test-layout`. A new
  integration→substrate seam is authorized by adding its exact header name to the G3 allowlist (in
  `tools/check_boundaries.sh`) with a rationale, never a wildcard.

---

## Enforcement summary

| Invariant | Primary mechanical gate |
|---|---|
| I1 model-agnostic transports | `tests/test_datagram_live.c` over both engines |
| I2 honest engine models | capability negotiation + `event_provider_design.md` |
| I3 close ≠ retirement | contract close sections + close-design note |
| I4 sync/reentrant completion | `make smoke-pollcomp-asan`, public mock |
| I5 target lifetime | ASan/UBSan/LSan smokes; R3 audit table |
| I6 transport-mechanical backends | `make check-sockaddr-neutral` + Goal-4 grep |
| I7 no integration types in public API | `make freestanding-headers` |
| I8 allocation-free hot path | fixed-slot design + sanitizer smokes |
| I9 quarantine on uncertain retirement | EFI host-mock quarantine tests |
| I10 protocols depend only through Tier-1 | `make check-tier1-boundary` |
| I11 substrate/protocol/integration ownership | `make check-substrate-purity` / `-protocol-no-integration` / `-integration-seam` / `-protocol-home` / `-old-layout` (G1–G5) |

Every markdown link above to an in-repo path is checked by `make check-doc-refs`; a claim that
points at a file which no longer exists fails the gate.
