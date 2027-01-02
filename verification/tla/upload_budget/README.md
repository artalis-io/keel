# Upload callback budget and owned continuation

This additive component model maps MAIN-based candidate `04cfcde6e9ecc688f695d447f1a089ec99293d33`
against `0cb405a3637b4daa91cd93047d72f052a6d9d3f5` for issue #682. It does not
qualify the experimental TLS duplex/facade admission work, an entire HTTP client,
a concrete OS backend, or a release candidate. Existing models, configurations,
bounds and source synchronization records are unchanged. This module is registered for maintained checks; registration is not a completed C refinement proof.

## Production correspondence

All locations refer to the candidate above.

| Projection | Production source |
| --- | --- |
| `Q = 16`, pre-operation charge, exhausted guard schedules or fails closed | `http_client_async.c:815-827`, `cli_upload_work` |
| One budget shared through SENDING to STREAM, no offset advance on zero | `:829-879`, `async_handle_upload`, `async_handle_sending` |
| Producer, header, data, CRLF and final frame spend the same budget | `:882-1023`, `async_handle_sending_stream` |
| Timer owner blocks duplicate writable dispatch | `:831`, `async_handle_upload` |
| Pop/clear owner before phase-aware callback dispatch | `:1085-1095`, `cli_recv_continue` |
| One recv_timer; allocation failure is terminal for uploading | `:1103-1108`, `cli_recv_yield`; `:822-825` |
| Remove timers on success, error, cancel and free | `:241-252`, `cli_cancel_recv_timers`; callers `:1396`, `:1453`, `:1460`, `:1907`, `:1927` |
| Ready watcher batch precedes timer pass | `src/event_ctx.c:429-441` |
| One entry watermark; pop before callback; newly re-added timer waits | `src/timer.c:145-174` |

A callback is a single `Invoke` transition. Its pure `Run` projection iterates
serializers without any interleaving by another watcher, timer or cancellation.
Thus fairness cannot preempt a monopolizing callback. `RunTable` is the eager,
finite evaluation of this pure function; it is an evaluator optimization, not a
reduced state or work bound. It returns emitted tokens and producer counts as
*deltas*, appended to the live ledger rather than replacing that ledger with an
expected answer.

The finite stream profile has two partial-positive request-header writes. Each
one-byte body chunk then has one producer call, three positive chunk-header
writes (`1\r\n`), one data write and two CRLF writes. One producer EOF and five
final-frame writes (`0\r\n\r\n`) follow. This gives `7 * Chunks + 8` logical
operations: 22 for two chunks and 36 for four. These are valid finite partial-write
segments, not a literal complete header encoding. Each write token is its unique
plan position, so `Prefix` checks identity/order/exactly-once acceptance within
this domain, including each phase boundary; it is not merely a byte count.
Producer errors and write errors terminate, and a zero write returns immediately
without spending another operation or automatically scheduling a continuation.
The zero-boundary profile returns zero on operation 16 and requires a real later
writable grant. No READ/WRITE direction inference for opaque TLS providers is
modeled. Buffered non-streaming requests use the same guarded positive-write
loop in C, but only the shared stream profile is instantiated here.

## Scheduler and fairness

The depicted batch selects the client writable watcher followed by an already
ready independent watcher; an independent timer was already due. These are
explicit eligibility/profile assumptions, not a proof of an OS selecting every
ready fd in a bounded number of polls. Stage transitions, eligible timer dispatch
and (only in the zero profile) an external writable grant are weakly fair.
No external action occurs inside `Invoke`.

The timer pass snapshots `nextID`. A zero-delay continuation created by the
watcher is below that watermark and can run at the end of the **same physical
step**. Its replacement, created inside the timer callback, is at or above the
snapshot and waits for the next step. A writable event in that next step cannot
bypass the pending owner. The two callback invocations in the selected first
step can together perform 32 operations. `ProfilePhysicalBound` checks that
selected-batch bound, not a universal bound on `event_ctx_run`, other callbacks,
callbacks on other connections or the existing receive-allocation fallback.
The C promise is 16 logical operations per upload invocation, not a wall-clock
bound or a bound on application producer execution time.

`expired` can become true during the atomic callback; it does not preempt it.
`Timeout` is a distinct committed terminal action between callbacks, clearing
ownership before logical retirement. The expiry witness intentionally shows
active work after the abstract clock expiry but before commitment. No operation
is permitted after terminal commitment. The deadline profile checks terminal
convergence (retirement **or upload completion**); it does not prove a hard
preemption policy or that an expired timer always wins a race against a finite
upload. Upload completion means transition toward RECEIVING, not successful
response parsing or application transaction completion. Timeout/cancellation are
never classified as successful upload progress.

Cancellation/free is a same-event-loop aggregate that cancels the owned timer
before storage retirement. The error/OOM path has a separate `Finalize`, covering
terminal callback/free without further upload work. The model does not prove the
concrete deferred on_done timer or allocation implementation. `heap` represents
physical continuation entries and `owner` the client's recv_timer ID; they are
separate so an omitted cancellation can produce an actual modeled stale callback.
The remaining `wire` sequence in terminal states is a conservation ledger, not
live transport storage or a proof of physical heap reclamation.

## Configurations and controls

Seven fixed profiles check typed state, ordered acceptance, bounded callback
work, one timer, no post-terminal advancement, no timer bypass/watermark violation,
and conditional upload/terminal progress: 22 operations, 36 operations, a zero on
the 16th operation, a write error, continuation-allocation failure, cancellation,
and deadline commitment.

Five negative controls retain the same bounds and explicit named obligations:

- `NoQuantum`: finite positive upload completes 36 operations atomically before
  the ready watcher or due timer can run; violates `BoundedLogicalWork`.
- `NoContinuation`: exhausted callback lacks an owned timer; violates the local
  `BudgetExhaustionOwner` obligation. A later real writable event can rescue it;
  the model does **not** manufacture a permanent stall by withholding that event.
- `NoCancel`: timer remains after cancellation/free and actually fires; violates
  `NoStaleCallback`. This configuration checks that named later violation rather
  than stopping at the earlier dangling-owner invariant.
- `Bypass`: a real writable event ignores the pending timer fence; violates
  `NoTimerBypass` on the next step.
- `NoWatermark`: replacement timer fires in its creation pass; violates
  `TimerWatermark`.

Five deliberately false witness invariants retain concrete traces: same-step
watcher continuation, deferred replacement, zero-at-budget with no new timer,
expired-but-active callback return, and committed timeout retirement. Their
expected counterexamples are reachability witnesses, not production bugs.

## Reproduction and limits

Use the repository-pinned unmodified TLC jar, one worker, seed 1 and fingerprint
index 0, with `-Xmx768m`. For example:

```sh
java -Xmx768m -XX:+UseParallelGC -cp "$TLA2TOOLS_JAR" tlc2.TLC \
  -workers 1 -seed 1 -fp 0 -config MC_Stream36.cfg UploadBudget.tla
```

`cases.json` names all 17 expected outcomes. Run every configuration; do not
classify an unexpected failure or a timeout as success. The companion evidence
packet retains command lines, jar/runtime hashes, complete TLC outputs, explored
state counts/depths and ordered trace checks. No Lean finite production-rule table
is claimed: this is a bounded temporal scheduler composition with a mathematical
serializer projection, not a generated C decision table. No concrete TCP/TLS
conservation, allocator bytes, OS completion ownership, public ABI qualification
or global S2 closure follows from these checks.

## Repository registration

`tools/check_tla.sh --tier full --model upload_budget --jobs 1` runs all17
configurations through the pinned repository runner. All17 belong to subset and
full: the complete campaign is small, so no negative or witness is deferred.
`Models:` names only the audited upload helpers, callback/cancel/free callers,
ready-batch order and timer operations. The initial reviewed record is generated
by `tools/check_tla_sync.sh --record upload_budget`; the additive coverage rows
and tier matrix are generated by `tools/check_tla.sh --record`. No older model
record, config or tier is refreshed.

The original unregistered model and raw17 outcomes remain frozen separately.
`cases.json` maps every new repository configuration to its original name and
expected property. Control names follow MC_Buggy_ conventions; five W_* aliases
name unchanged reachability predicates for the runner witness conventions.
Those aliases and comment annotations alter no transition or state bound. The
repository runner uses seed0 and final-only temporal checks; compare exact state
counts and exits with the original seed1 run rather than assuming equivalence.
