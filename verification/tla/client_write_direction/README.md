# Async application write retry direction

This companion targets production tree `ae3228c58ed8569b134d38ec059e708112199c38`,
which is qualified receive source539e plus the separate async write-zero direction
correction. The later fixture-only tree4b6ad6248a97b9a904d8c3b0c2f2a294330f6321
has identical production source. It does not replace or extend the claims of ClientReadOutput's 28
receive configurations. Its initial state is authenticated SENDING with a fully
owned immutable request/chunk source. Raw pool admission, handshake algorithms,
cryptographic policy and provider selection are outside this model.

## Production correspondence

The event-loop thread serializes each outer write and its subsequent selection;
no user/provider callback interleaves between their return and the selector.

| Model action/state | Production seam | Meaning and limit |
| --- | --- | --- |
| phase1..5, off, Args | async_handle_sending; async_handle_sending_stream phases1..4 | Request head, chunk-size, payload, CRLF and final chunk. Two abstract bytes per phase, one abstract streaming chunk. Ordinary and streamed request heads share phase1. |
| WriteNeedRead | KlTls.write zero; observed_tls_write; cli_wait_tls_write | Actual SPI receive dependency is recorded before returning zero. Input can be consumed without accepting plaintext. Need1/2 requires separate finite input epochs. |
| WriteNeedWrite | same write/selector seams | Finite output capacity can block the same exact write. Selecting READ on a prior attempt does not prevent returning to WRITE. |
| WriteOpaqueZero | observed_tls_begin then inner.write with no SPI calls | Every outer call resets its observation. An opaque zero has an empty current hint and the existing WRITE fallback, even after a prior READ-dependent zero. This fallback does not promise progress for arbitrary hidden provider state. |
| Signal | kl_watcher_mod; async_on_event SENDING/SENDING_STREAM | Only currently applicable readiness owns the next call. The initial dispatch and positive-write loop are represented by wake. No timer or unconditional polling is added. |
| WritePositive | positive KlTls.write; request_sent/chunk_*_sent | One abstract unit is accepted, cursor advances once. The phase buffer remains immutable through every zero retry. |
| PeerInput, PeerDrain | independent finite peer/transport | One outstanding input unit, wire capacity2, partial sends1unit. Output unit is an abstraction of a finite accepted-and-drained record, not a byte-accurate TLS record encoding or proof that every positive SSL_write is already on the wire. |
| PeerReply, Finish | response after finite upload | A separate peer response is needed for protocol success. Accepting local bytes or terminal timeout alone cannot satisfy Delivered. Response framing is abstracted. |
| Cancel, Deadline | existing client terminal cleanup | They do not accept pending bytes, generate a successful response or extend a deadline. One terminal callback for deadline, none for cancellation. |
| DestroyProvider, Retire | client_release_transport before request/chunk storage free | Retained exact-write source stays live through provider destruction. Exactly one storage retirement; backend kernel-op internals are outside this model. |

Args identifies phase, cursor and original attempted remaining length. Zero leaves
that tuple unchanged; a positive result clears pending ownership before advancing
it. Supplied IDs1..10 are accepted in order exactly once, and accepted output is
accounted in independent peer, finite transport or explicit terminal abandonment.
Abandoned bytes never count as peer delivery. Wire shutdown, incoming response
fragments, application callbacks during parsing and TLS read/control ownership
are outside this small upload-direction model.

## Properties and controls

Safety configs cover fresh observations, READ interest, no repeated READ-dependent
call without a new applicable epoch, immutable exact retry arguments, ordered
conservation, bounded output, terminal monotonicity, no false delivery, callback
count and retained-source lifetime. TerminalStable is a checked action property:
after terminal disposition, accepted data, peer data, phase, progress epoch and
callback count cannot advance, even during provider/storage retirement.

The original-selector mutants register WRITE after a known READ-dependent zero.
They violate both ReadHasInterest and NoSpuriousRetry: writable notification can
invoke the same blocked write again without new input. The separate
MC_OriginalSelector_Recovery configuration deliberately still proves eventual
response under finite peer-input service. It prevents misrepresenting the real
bug as inevitable deadlock or failure to recover. The source regression likewise
shows eventual recovery/deadline cleanup on the defective implementation.

The stale mutant retains READ through a no-SPI outer call and violates FreshOpaque.
ChangedRetryArgs advances a cursor on zero; RetireBeforeDestroy frees retained
plaintext before provider destruction. Named counterexamples distinguish those
ownership errors from tool failures. Witnesses reach no-SPI fallback, a second
input epoch and cancellation of an actual pending write followed by retirement.

## Bounds, fairness and execution

19 configs cover all five phases in sequence, two application units per phase,
output capacity2, one input unit, partial acceptance1, Need1/2 and optional one
opaque-zero attempt per phase. Two additional witnesses reach a full WRITE-dependent
queue after a prior READ dependency and partial delivery leaving an immutable
one-unit wire tail. Finite counters summarize actual consumed input
or positive output, not callback count. No unbounded retry count is used to hide
the old selector's cycle. Safety has no fairness assumptions.

FairSpec weakly services the independent finite peer input, actual output,
applicable readiness, enabled write, peer response and retirement actions. It
assumes no fictitious READ notification and applies the same service fairness to
the old selector, whose bad retries remain reachable. Liveness configurations
disable cancellation and deadline, and Delivered requires the independent peer's
complete ordered upload plus its response. Safety permits cancellation/deadline
at every active phase; cleanup is not protocol progress. There is no physical
latency guarantee, no proof for infinite producer streams, arbitrary opaque
providers, all combinations of simultaneous READ|WRITE SPI observations, or native
kernel completion ownership. The selector preserves a combined mask by direct
source inspection; the bounded behavioral scenarios here exercise each direction
and the empty fallback separately.

Run `sh tools/check_tla.sh --jobs 2 --model client_write_direction` using the
repository's pinned TLC1.7.4 and supported JAVA environment. Raw qualification
evidence is kept separately from source. All19 final configs matched expected
outcomes in7.2seconds on the recorded local host. This is a new bounded component
proof, not global source/model equivalence or Keel4 release approval.

The imported receive28 configurations and original repository configs are
byte-identical to their prior snapshots. Only the two directly affected existing client source records receive scoped
correspondence notes: receive scheduling remains after upload, and connect
retirement keeps its watcher-before-close ordering. Their cited function bodies
were compared exactly, and caller/operation-domain changes were reviewed; this
is not a blanket source hash refresh. Those notes require independent reviewer
acceptance. Other source-sync gates are unchanged. No existing full-tier run or source-sync failure is waived by running
this module alone.
