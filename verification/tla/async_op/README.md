# async_op: the KlAsyncOp suspension lifecycle

`KlAsyncOp.tla` models one caller-owned `KlAsyncOp` reused across suspensions of pooled connection
slots. It covers:
- the two terminals (resume, cancel) and the token each terminal names;
- the deadline sweep and what `on_deadline` may do;
- client hang-up (watch or sweep, under each `suspended_hangup` policy);
- the death of a suspended connection;
- server teardown;
- the caller freeing the op storage.

The spec's `Models:` block and action map tie each action to its source symbol.

**Layout dependency.** This directory follows the `verification/tla/<model>/` convention of the TLA+
gates `make check-tla` (`tools/check_tla.sh`) and `make check-tla-sync` (`tools/check_tla_sync.sh`):
one spec, `*.cfg` files with a leading `\* expect:` line (and a `\* trace:` line for an expected
violation), and a reviewed base in `model-sync.txt`. Those gates and `verification/tla/README.md` are
not on `main` yet. When they land, this directory needs no change, and this file's text becomes that
README's `async_op` section. Until then, run the gate from that branch against this tree (TLC v1.7.4,
SHA-256 `936a262061c914694dfd669a543be24573c45d5aa0ff20a8b96b23d01e050e88`):

```sh
KEEL_TLA_JAR=/path/to/tla2tools.jar sh /path/to/check_tla.sh   # from the repository root
```

## Switches

The **caller** switches are all FALSE in the fixed configurations, which lets the caller do anything
the API allows:
- reuse the op at once (`ReuseOnlyAfterWork`);
- try to suspend a pending op (`NoDoubleSuspend`);
- free the op after its terminal while work is still outstanding (`FreeAfterWork`);
- call a terminal late or twice without a dead mark (`DoneFnChecksDead`);
- leave a deadline unresolved, re-arm it, or resuspend from the resume (`DeadlineResolves`).

The **implementation** switches select the shipped design (`Guard = "token"`, the rest TRUE), or one
pre-fix behaviour each:

| Switch | Shipped | Pre-fix behaviour it selects |
| --- | --- | --- |
| `Guard` | `"token"`: a terminal is accepted only for the pending suspension it names, checked against the KEEL-owned slot | `"terminal"`: the op's own flag, cleared by every suspend, read from op memory; `"none"`: no guard |
| `PendingCheck` | `kl_async_suspend` refuses a pending op | accepted: the list cycles, the first connection is orphaned |
| `SweepCancels` | an unresolved deadline cancels its suspension | the sweep only fires `on_deadline` |
| `SweepByIdentity` | "unresolved" means the same generation is still pending | "the slot is still suspended" |
| `ReleaseCancelsOp` | a dying suspended connection cancels its op | released without a cancel |
| `WritersRefuseSuspended` | `request_handling_conn` refuses SUSPENDED: `kl_http_request_await_body` / `kl_http_request_send_response` change nothing while an op is pending (`ForeignAdvance` takes no step), and `kl_http_request_resume_body` acts only in READING_BODY | the writers admit SUSPENDED: a timer's call moves the connection to reading the body or sending with its op pending |

## Properties

| Property | Kind | Meaning |
| --- | --- | --- |
| `ExactlyOneTerminalAtMost` | invariant | each suspension resumes or cancels at most once, never both |
| `SentAtMostOnce` | invariant | at most one response per suspension, none after a cancel |
| `DeadlineBounded` | invariant | `on_deadline` fires at most once per (re-)armed deadline |
| `NoAccessAfterRelease` | invariant | no terminal acts on a slot released or reused since the suspension began |
| `NoStaleResume` | invariant | no complete or cancel acts on a suspension other than the one it names |
| `NoUseAfterFree` | invariant | KEEL never reads freed op memory or a freed server |
| `ListSound` | invariant | the op is linked in the active list at most once |
| `NoOrphanSuspended` | invariant | a suspended slot is always the pending op's slot |
| `PendingOwnsLifecycle` | invariant | the converse: while the op is pending its slot stays suspended; nothing but a terminal (or teardown) advances the request |
| `SweepCancelsOnlyItsOwn` | invariant | the sweep cancels only a suspension whose own deadline fired |
| `Progress` | temporal | every suspension reaches a terminal (or teardown), under the stated fairness, given every suspension has a deadline (`DeadlineAlways`) and finitely many re-arms (`MaxRearm`) |

## Configs

| Config | Expect | What it shows | Implementation regression test |
| --- | --- | --- | --- |
| `MC_Safety_CANCEL`, `_RESET_ONLY`, `_OFF` | ok, every invariant | the shipped design under an unrestricted caller | |
| `MC_Progress` | ok, `Progress` | workers may never answer; every suspension has a deadline; `on_deadline` may do nothing or re-arm | `async_deadline.*` |
| `MC_Buggy_StaleReuse` | `NoStaleResume` | the earlier op flag: a stale terminal after reuse acts on the new suspension | `async_identity.stale_complete_after_op_reuse_is_rejected`, `_cancel_`, the e2e thread-pool case |
| `MC_Buggy_DoubleSuspend` | `NoOrphanSuspended` | suspend accepts a pending op | `async_identity.a_pending_op_is_refused_for_a_second_suspension` |
| `MC_Buggy_NoGuard` | `ExactlyOneTerminalAtMost` | no guard: a duplicate terminal acts twice | `async_identity.duplicate_terminals_are_rejected` |
| `MC_Buggy_FreeInOnCancel` | `NoUseAfterFree` | the earlier op flag is read from freed op memory by a late terminal | `async_identity.tokens_are_rejected_after_teardown`, `async_deadline.on_deadline_*_and_frees_its_op` (ASan) |
| `MC_Buggy_ReleaseSkipsCancel` | `NoAccessAfterRelease` | a dying connection is released without cancelling its op | (existing completion-loop tests) |
| `MC_Buggy_ForeignAdvance` | `PendingOwnsLifecycle` | a request-API state writer moves a suspended connection out of SUSPENDED with its op pending (then the idle sweep ends it early, an answer goes out behind the op, or the body is read and answered while pending) | `async.await_body_while_suspended_is_refused`, `async.send_response_while_suspended_is_refused`, `async.await_and_resume_body_while_suspended_do_no_io`; `async.send_response_from_on_resume_still_sends` and `async.suspend_at_dispatch_then_await_body_reads_the_whole_body` keep the resume's own writers working |
| `MC_Buggy_SweepBySlot` | `SweepCancelsOnlyItsOwn` | the sweep cancels the suspension the resume just started | `async_deadline.a_suspension_started_by_the_resume_is_not_cancelled` |
| `MC_Buggy_Progress` | temporal `Progress` | an unresolved deadline leaves its suspension pending for good | `async_deadline.a_null_on_deadline_cancels`, `_that_resolves_nothing_cancels` |
| `MC_Witness_*` | the named `W_*` | reachability: a refused terminal, a refusal while a later suspension of the same op is pending, a sweep cancel, a resuspension from the deadline's resume, op storage freed with work outstanding, a hang-up cancel, a FIN kept, a slot reused | |

## Bounds, fairness, abstraction

Bounds:
- `Slots = {1, 2}`, `MaxSusp = 2` suspensions of the one op (enough for reuse, a stale terminal and a
  resuspension; `MC_Witness_W_SlotReused` uses 3, since two releases must come first), `MaxGen = 3`
  releases per slot.
- `MaxRearm = 1` re-arm per suspension.

Fairness:
- Weak fairness for each done_fn, the deadline sweep and the hang-up dispatch.
- None for workers (`WorkMayBeLost`), clients, or server teardown.

Abstraction:
- The token is modeled by the suspension's index (`from`): a terminal carries the index of the
  suspension its work was started for.
- `Guard = "token"` accepts it only when it equals the bound suspension and that suspension is
  pending, and then reads no op memory. That is the shipped check: the connection slot's generation,
  compared against the token, never reads the op.

## Not modelled

- Deferred release on a completion loop. `ConnDeath` frees the slot at once, whereas a completion
  loop defers the release until `comp_ops` reaches 0. This only removes behaviours (the slot cannot be
  reused while ops are posted), so the model stays sound.
- The deadline sweep's cursor across several ops when an `on_cancel` frees other ops. That is
  unit-tested only (`async.deadline_sweep_survives_a_callback_that_releases_the_next_op`).
- The deadline value. A re-arm is a future deadline (`rearm`), and a re-arm to now or earlier is the
  "nothing" branch, as `kl_internal_async_sweep_deadlines` treats it. "Now" is the clock read after the
  callback, so a slow callback's re-arm that is already due is the "nothing" branch too.
- `kl_async_suspend`'s eligibility rule. Only a connection handling a request is accepted:
  PROCESSING, or READING_BODY on a streaming route, and only from inside a frame driving it (the
  handler, the body core's on_data, an op's on_resume: `kl_http_conn_in_driving_frame`, the request
  writers' authority too), except while
  `kl_http_server_free` runs (`s->freeing`), whose callbacks are the server_teardown model's. The model's
  `Suspend` acts on an "active" slot, which abstracts the accepted states, and has no frames (each
  action is one atomic loop callback), so the refused cases (released, idle, closing, a plain route's
  body phase, and a call from a timer, watcher or done_fn outside every frame) are steps the model
  never takes. That is sound: refusal changes nothing. What a suspension outside a frame breaks (how
  the connection then goes on with its request) is a property of the connection drivers, readiness and
  completion alike, that this model does not have. The refusals are unit-tested
  (`async_identity.only_a_connection_handling_a_request_can_be_suspended`,
  `async_identity.a_plain_routes_body_reader_cannot_suspend_and_no_response_is_doubled`,
  `async.a_suspend_from_a_timer_is_refused_and_the_body_is_read_as_body`).

- The states an advanced connection goes through (reading the body, sending, the idle sweep). The
  model has one abstraction, "active", and checks only that a pending op's slot never reaches it:
  what an advanced connection then does to the op (an early end, a lost or replaced answer, a read
  while pending) is the C tests' subject.

- More than one op struct, so a pending op cannot be checked across two servers. The code refuses
  it through the op's own generation, and `async_identity.a_pending_op_is_refused_for_a_second_suspension`
  tests it.
- A stale token presented after the server storage is re-initialised. This is documented as outside
  the guarantee.
- The hang-up rule's report masks. The model has one FIN/reset abstraction; the full table is the
  unit test `suspend_hangup_rule.*` over the three pure functions.
- The execution-context hand-off annotations, their `KEEL_DEBUG` check, and the frame authority
  they carry. The model does not verify the thread-local frame or its transfer. Four things are kept
  apart here:
  - **Model-verified lifecycle properties.** This model's properties (`NoStaleResume`,
    `PendingOwnsLifecycle`, `ExactlyOneTerminalAtMost`, ...) hold for steps taken in the loop's one
    execution context. The model is single-threaded by construction and has no hand-off thread: it
    assumes the hand-off, it does not check it.
  - **Native-tested execution-transfer properties.** That `kl_http_server_exec_transfer_in`
    installs the server's innermost frame on the receiving thread, that `_out` restores the thread's
    own (an empty context included, round after round, across two servers), that an unannotated
    hand-off thread is refused, and that hand-offs ended out of order leave the thread in no frame,
    or in its own earlier frame; never a stale one, for every ordering of two nested hand-offs (one
    from a server in no frame, and both from the thread's own server, included):
    `test_http_async` (`async_exec.*`, `async.a_handler_regains_its_authority_after_a_nested_frame_returns`).
  - **Mutation-qualified authority restoration.** Removing the restore in `transfer_out`, or the
    check before it, or the install in `transfer_in`, installing NULL for a server in no frame, or
    removing the restore on a frame's exit, makes those
    tests fail; this was checked by mutation when the mechanism changed (there is no in-tree
    mutation harness, so it is not re-checked automatically).
  - **Caller obligations.** Balanced calls (one `transfer_out` per `transfer_in`, on the same thread,
    with its value, in reverse order) and a synchronized hand-off after which the loop thread stays
    blocked. They are assumed, not checked: `transfer_out` catches only a thread no longer in the
    frame its `transfer_in` installed, and cannot see a `transfer_out` that is never made. Recorded as
    an assumption in `http1_reuse/README.md` ("Assumed from other models") and as a formal-coverage
    gap in [`../README.md`](../README.md#formal-coverage-gaps).
