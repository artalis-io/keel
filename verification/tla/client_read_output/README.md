# Read0 output-owned receive continuation

This bounded companion targets production and tests identical to qualified source tree
`539e56107f45de21a8f64ffcf880455271082ff1`, specifically the public scripted
small-output-window case. It does not replace the archived 17 DuplexComposed
configs or their upload/early-response/write-retry checks. No production source
is changed. The starting phase is an authenticated session after request upload,
with **no pending application SSL_write retry** and a valid already-owned buffer
transport. Raw external TLS admission is outside that initial state: an unowned raw session
with a setter is retired before a fresh connection installs its observer before
handshake. Admission policy and arbitrary provider compatibility are not modeled.

## Source transitions

- `observed_tls_begin` (http_client_common.c:793) resets actual input/output
  counters before every outer operation; `tls_observe_result` counts positive
  stream sends, not staged bytes or WOULD_BLOCK. `observer_output:934` reports
  zero for permanently unobserved routing. The model's lastOutput resets on each
  Read and is only the bytes accepted by finite outgoing transport in that call.
- `sync_tls_read:288` performs bounded demand-driven input/output steps.
  Generate, Stage and Pump separate a finite provider output window, wrapper
  staging and transport capacity. A zero result can follow completely sending K;
  J and ready plaintext then require another engine call. The model's Read folds
  a successful input feed and its single permitted retry into that one bounded
  outer read; it is not an exact count of internal SSL_read calls.
- `async_handle_receiving:1124–1150` keeps READ/WRITE interest and requests the
  existing recv_timer only after positive observed transport output. No extra
  WRITE is fabricated when only READ remains blocked. Schedule is idempotent
  while a timer already exists; timerEvidence records its original positive
  output epoch even if another readiness callback runs before the timer fires.
- `cli_recv_continue:1057` removes its one-shot ownership before dispatching
  another receive; `cli_recv_yield:1072` owns at most one timer and scheduling
  failure becomes terminal ALLOC in this path. Cancel/free/final completion call
  cli_cancel_recv_timers:239 before retiring client storage.

Each zero-read callback returns after the scheduling decision. TimerFire and
Read are separate loop actions, never recursive same-stack retry. This is the
one-operation zero branch, within the existing 16-read callback budget; the model
does not independently reprove all positive-body budget cases. Deliver is an
internal parser/application step; no deadline/cancel transition interrupts
between Read handing it bytes and Deliver. Independent kernel peer activity may
interleave; timer readiness may be cleared but cannot run another engine read
while clientApp is being delivered. No callback after Free is allowed.

## Composed transport and conservation

An independent peer supplies one response record and drains client control.
Both transport directions have finite capacity. The incoming response record is
one abstract unit, not a byte-fragmentation proof. K/J are ordered finite control
units; provider window, staging capacity and partial-send chunk are separate.
No peer sends an extra X wake byte. StartFed=TRUE configurations begin with the
response inside the provider and invariant NoFutureInput proves **no future
peer input at all**. Those configs still deliver under fair output/timer service;
the corresponding lost-continuation mutant fails.

ControlConserved preserves exact generated IDs in peerSeen, transport, staging,
provider queue or explicit terminal abandonment. ApplicationConserved preserves
the one response through peer, input transport, provider, client delivery and
abandonment. Accepted outgoing transport bytes are not silently credited as
peer-received at terminal close: any unconfirmed tail is explicitly abandoned.
This matches the bounded/nonreusable disposition, not a guarantee of successful
TLS close_notify/control delivery. No timeout or abandoned byte counts as a
successful HTTP response. ExactlyOnce, bounded queues, one timer owner, terminal
monotonicity and no callback after retired client storage are separate checks.

## Fairness and negative controls

FairSpec assumes a fair already-posted peer response (unless StartFed, where
that action is disabled), drain of actual outgoing bytes, dispatch of actual
readiness, and dispatch of an owned timer/receive continuation. It assumes no
second input notification or generated hidden readiness. Cancel/deadline and
timer-allocation failure are disabled for Delivered. They have separate safety
and reachability cases; success always requires delivered=1, never terminal
expiry or cleanup. Fair timer service does not imply a bound on physical delay.

The lost_timer mutant leaves no owner after K fully drains; ProgressOwner fails
and Delivered fails under the same fairness, including the pre-fed configuration.
The fake_output mutant schedules after an all-WOULD_BLOCK/no-output result:
NoFalseScheduling fails and Quiesces has an infinite fair TimerFire/Read lasso
with no transport progress. Deadlines are disabled in that no-progress-loop
control, so eventual timeout cannot conceal an invented retry loop. The correct
quiet configuration quiesces while continuing to own READ readiness. The calls
counter saturates for finite-state exploration; it does not bound the fake loop.

The cancel_timer/deadline_timer mutants retain a one-shot after terminal and
Free; TimerFire then records access to retired callback storage and violates
NoCallbackAfterRetirement with named traces. This is specifically the receive
timer lifetime, not a proof of every unrelated event backend callback. Normal
cancellation clears timer ownership before Free. Forced timer allocation failure
terminates ALLOC once and releases owners; no fallback retry is modeled.

## Limits

28 maintained configs exercise capacity 1/2, provider windows 1/2, stage 2,
partial-send chunk 1, flight 0/2/3/4, ordinary/pre-fed input, quiet zeros,
allocation failure, cancellation and deadline. This is a bounded component-level
composition, not full TLS, HTTP framing, real network, arbitrary provider or
platform equivalence. Actual provider/ABI/late-setter compatibility, native
backend lifecycle and server-side transport correspondence require independent
evidence. This companion does not assert whole-program or release readiness.

## Correspondence at the qualified client tree

The model and all 28 configurations are unchanged from their output-continuation
review at 0f6d3176. The sole subsequent production change is the cold raw-pool
admission decision in kl_http_client_start_pooled, before watcher/connect setup.
It lies outside Init's authenticated RECEIVING state. The cited receive, timer,
observer-counter, private transport and cancellation functions are unchanged.
The dedicated input-credit test callback correction changes no production code.
The source checksum update records this scoped argument rather than asserting
that an unchanged model proves provider selection or authentication.
