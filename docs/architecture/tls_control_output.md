# Completion TLS read-generated output

A successful application read, including a read returning zero application bytes,
may generate outbound TLS protocol data. Application-byte progress, provider
state progress and transport progress are separate observations. Completion TLS
must retain that output and give it a counted SEND continuation before advancing
an application response or releasing its connection storage.

This mechanism concerns completion-mode server transport. It adds no mandatory
TLS provider or public vtable entry. Applications and providers continue to select
and enforce cryptographic policy. It does not establish post-quantum production
readiness or progress for every possible provider implementation.

## Admission and memory bound

`kl_internal_comp_tls_control_flush` admits ciphertext through the existing TLS
send queue. Let L = 1,048,576 bytes, D = 16,384 bytes and Q be ciphertext admitted
but not yet acknowledged by completed SEND operations. Each drain request has
capacity at most min(D, L - Q). At Q >= L, no additional control ciphertext is
admitted. The remainder stays in the provider until a transport completion permits
another bounded drain. A negative drain result, an oversized result, allocation
failure or failed SEND submission closes the connection through normal retirement;
protocol output is never silently treated as successfully sent.

If Q0 is the queued ciphertext on entry to this read-control episode, the bound is
Q <= max(Q0, L). Existing application paths can enter with Q0 > L. This mechanism
does not retroactively shrink that queue, and L is not a universal bound on all
application response buffering. Application response limits and provider resource
limits remain separate responsibilities.

The queue grows in powers of two. It retains a posted buffer until its SEND
completes; if growth is necessary, only the unposted suffix moves to a replacement
buffer. At most one old posted buffer is retained. If C0 is the larger backing
capacity already retained at episode entry, the live queue backing between allocator
calls is at most 2 * max(C0, L). This bound excludes allocator overhead and transient
storage inside realloc, other connection allocations and provider-owned memory.
The OpenSSL adapter separately caps each completion ciphertext ring at 256 KiB;
these ring limits do not bound libssl/libcrypto allocations or a generic provider's
internal flight. Providers must supply their own finite resource policy.

This uses the existing queue allocator and ownership conventions. It does not add
an application plaintext queue or enlarge default socket buffers. A queue idle at
response completion follows the existing shrink policy.

## Scheduling and transport ownership

One helper invocation performs at most 16 drain calls, admitting at most 256 KiB.
It yields behind an actual SEND when this budget or the admission bound is reached.
The helper may be invoked more than once in a physical completion callback; the
16-call limit is per helper invocation, not a whole-callback limit. A pure control
continuation can perform two such bounded drives. Ordinary receive processing can
also consume multiple positive plaintext reads, each with its own output check;
two is not a universal bound on helper invocations in a physical callback. There
is no recursive retry loop whose only justification is a zero-byte provider result.

A posted SEND covers at most 256 KiB and respects a smaller backend send maximum.
The completion backend owns partial transport sends until that operation completes.
The queue advances its sent counter exactly once for the completed region; the
posted region remains stable throughout. At a live, yielded continuation boundary, a pending control owner has a SEND
continuation, or the operation fails into terminal cleanup. This assertion does
not describe transient states inside the helper. Backend cancellation
and completion accounting govern when the buffer and connection can be retired.

The bounded output admission and SEND owner are established before passing the
current positive plaintext to HTTP/1, HTTP/2 or WebSocket application callbacks.
That plaintext is delivered once even if the remaining control flight is still
backpressured. The next provider read waits behind that control owner. A paused
HTTP body consumer does not have to resume to make the SEND progress. A rejection
body at its discard limit does not acquire another application read during output
continuation. No application callback or provider read is replayed merely to
rediscover output already owned by a send.

## Response and close fences

Control output is not application response completion. A response deferred behind
it re-enters the TLS-aware response path after the queue settles. It must not be
posted as raw plaintext or reset the request early. Response completion markers
remain gated while control output is pending.

A healthy TLS WebSocket terminal output fence retains its existing WebSocket
reply drain until that reply and preceding protocol output have been sent. This
is not ordinary WebSocket Close-handshake waiting. Fatal TLS, shutdown already
sent and retirement paths do not acquire a new healthy-output fence. Ordinary
WebSocket close-handshake expiry must not discard the retained terminal reply.

The terminal fence uses the existing output-idle policy: actual outbound progress
can renew the clock; late inbound bytes alone cannot. A previously posted receive
may complete and be accounted for without extending that clock. Cancellation,
idle expiry and server shutdown remain terminal alternatives, not evidence of
successful application delivery. Pending TLS operations abandoned on terminal
cleanup are not reported as clean TLS shutdown.

## Request-timeout policy review

The current correction commits expiry while a read-generated control owner is
pending and retires the connection without attempting a new HTTP 408 write.
This prevents a late successful completion from resuming expired provider work.
The public read_timeout_ms comment currently promises 408 then close for a
started HTTP/1 request. The control-owned exception needs explicit API-policy
review before this correction is merge-eligible; it is not an unchanged 408
contract. No timeout or cancellation is counted as successful protocol progress.

## Remaining qualification boundary

The focused fixtures use finite scripted providers to expose zero and positive
read-generated output, constrained sends, protocol replies and terminal ownership.
The HTTP/2 fixture validates the specified SETTINGS/PING/GOAWAY exchange; it is not
a general HTTP/2 implementation or cryptographic interoperability test. Real
OpenSSL, application protocol and native backend runs are separate evidence.

Generic zero-byte WebSocket writes needing fresh transport input require a
separate exact-prefix write owner. That coordinated correction and its memory,
queue admission, cancellation and fairness qualification must not be inferred
from the read-control mechanism described here. Finite TLA+ checks establish only
their stated model properties under their recorded scheduling assumptions; source
synchronization and composition review remain required.
