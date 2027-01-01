# Completion TLS handshake

Run `sh tools/check_tla.sh --tier full --model tls_handshake`. Use the
repository's pinned TLC. The two positive configurations bound provider
steps, bytes per flight and post size at (3,3,2) and (5,5,2). Units are
abstract. A flight can also contain zero bytes.

This is a one-slot prelude to [CompConn](../comp_conn/README.md).
The boundaries are the first posted receive and either application handoff
or return to the pool. Reuse is covered separately by CompConn.

| Transition | Implementation | Obligation |
|---|---|---|
| Init, ReapRead | comp_on_read, comp_drive_proxy | A completed optional PROXY prelude may feed TLS immediately. |
| Drive | comp_tls_drive_once, kl_internal_http_conn_on_handshake | One step per dispatch. Read posts receive. Write requires pending output. Success transfers ownership once, including any queued output. |
| PostSend, ReapWrite | comp_tlsq_kick, comp_on_write, comp_tls_on_write | Consume the posted length, even if a read appended bytes. Repost a tail. Only the last send in write state retries handshake. |
| Expire | kl_internal_http_server_sweep_conn_timeouts | The sweep owns the deadline. Close before cancellation in both prelude and handshake. |
| NotifyRead, NotifyWrite | completion backend contract | A post yields one success or failure, possibly queued before cancellation. Dispatch is deferred. |
| Close, Return | kl_internal_http_server_conn_release, kl_internal_http_conn_release | Closing handlers only retire operations. Return immediately at zero, otherwise after the last callback. |

TypeOK and Ownership constrain counters, slot return and outstanding operations.
Conserved counts queued bytes, including in-flight bytes, and classifies
unconfirmed bytes at retirement as discarded, regardless of physical transmission.
ProgressSource requires an applicable post. NoLateDrive and Terminal exclude
post-expiry provider work and promotion. SingleDispatch bounds provider calls
and completions and checks one handoff. Ends requires eventual handoff or return.
Weak fairness of the combined IO action assumes eventual progress by peer and
backend whenever needed. The finite provider bound forces success or failure
by the last call. Expiry is optional. This cannot prove a timer fires or a
stalled peer eventually sends data.

AwaitInput must lose its progress source. CancelOnly and ProxyGap must advance
after expiry. Retry, Cross and Append deliberately falsify witness invariants
to reach repeated write retries, two successes during retirement and an append
behind a short post. Check the expected diagnostic for each control.

The model abstracts physical short sends inside a backend, repeated partial
PROXY parsing, error alert delivery, plaintext contents and application reads.
It assumes serialized callbacks and excludes duplicate packets. It does not
prove scheduling fairness between slots or API conformance of native backends.
