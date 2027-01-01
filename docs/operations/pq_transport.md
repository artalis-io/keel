# Qualifying TLS key exchange and authentication

Keel delegates key exchange, authentication, certificates and record protection to a
bring-your-own provider. Applications select acceptable algorithms, trust anchors, names
and fallback policy. The core owns I/O progress, framing, lifetime and deadlines. A group
such as X25519MLKEM768 says nothing about how a peer authenticated. Record the negotiated
group, signature and verified identities independently. Consult the current
[NIST transition guidance](https://csrc.nist.gov/projects/crypto-transitions) for policy.
Interoperability results establish no regulatory approval.

See [platform support](platform_support.md) for standing commitments and
[provider observations](pq_providers.md) for provider and firmware limits.
The [release proposal](../release/artifact_authentication_proposal.md) is independent of TLS.

## Reproduction

Run in a fresh checkout with a C11 compiler, Python 3 and a private OpenSSL prefix.
The measurement target uses modern OpenSSL session inspection APIs, exercised with
3.6.3 and 4.1.1. Keep headers, link libraries and the runtime loader on the same prefix.
The library itself still builds without any of them.

```sh
make -j2
make -C integrations/tls/openssl e2e OPENSSL_DIR="$prefix"
make -C integrations/tls/openssl pq-build OPENSSL_DIR="$prefix"
python3 integrations/tls/openssl/tests/qualify.py --require combined > /tmp/keel-profiles.json
make -C integrations/tls/openssl pq-build OPENSSL_DIR="$prefix" CC=clang \
    PQ_FLAGS="-g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all"
python3 integrations/tls/openssl/tests/qualify.py --require combined > /tmp/keel-san.json
```

The ordinary e2e includes a synthetic three-drain final flight in each direction and a
real server that needs loopback permission. The optional profile executable includes
the adapter privately, so the public vtable and production defaults stay unchanged.
Each child creates fresh credentials, checks missing client authentication is rejected,
then verifies both endpoints, the verified chain, CertificateVerify scheme, group, TLS
version, ALPN, identity fields and fingerprint. A resumed connection checks ticket reuse
and retained identity. Its authentication label refers to the original full handshake.
It does not perform a fresh certificate signature exchange.

Each profile covers asymmetric socketpair send buffers (effective sizes in JSON),
memory BIO fragments of 1, 7, 31, 127, 257, 512, 1024, 4096 and 16384 bytes, bidirectional
data, shutdown, another socket connection and memory resumption. Additional probes
interrupt a fragmented ClientHello at input allocation and interleave four pairs.
The longer combined chain adds an issuing CA. The group is restricted on both peers.
X25519 and P-256 form the classical control. Compare changing only the group, only
the authentication scheme, then both. Additional group probes are independent.

* Exit 77 from the child means a capability probe produced an explicit JSON skip.
  Errors, crashes, timeouts, missing rows and unexpected negotiation fail the runner.
* The default requires the control. Use `--require hybrid` to also require X25519MLKEM768
  with P-256. Use `--require combined` to additionally require ML-DSA-65 on X25519 and
  X25519MLKEM768, including the longer hybrid chain. A required skip fails the job.
* `--repeat 5` repeats all profiles in fresh processes. Counts distinguish profiles,
  individual trials and interleaved pairs. A dirty tree needs a separate patch and
  tree identifier. The executable digest identifies the actual probe.
* The [scheduled job](../../.github/workflows/pq.yml) uses hosted runners, private
  checksum-pinned builds, an ordinary run and an instrumented run. The latter covers
  the probe and adapter. Build core with the debug flags for core instrumentation.
  Preserve the independent pull-request gates. Review and update source pins together.
* For actual pooled HTTPS, WSS and concurrent HTTP/2 streams use the
  [wire target](../../integrations/http2/nghttp2/README.md). Only its complete pass
  qualifies those exchanges. A selected h2 token or a socketpair cannot substitute.

## Reading measurements

Timing brackets the alternating handshake driver, including moving pending memory BIO
output. Wire bytes sum writes to both SSL output BIOs including tickets emitted during
that interval. A short write is a successful partial BIO write. Retry calls also count
as attempts. A memory turn gives each peer a step and transfers at most one fragment
each way. These turns are neither network round trips nor OS event notifications.

Keel and OpenSSL peaks are extra requested live bytes above separate pre-session
baselines for a client/server pair, through certificate inspection and cleanup.
The test allocator and OpenSSL memory hooks omit allocator metadata, OS queues,
pre-existing shared contexts and allocations outside their hooks. Provider caches
can change across trials. Batch measurements retain all pairs until inspection.
Static compiler frame sizes exclude callees and cannot establish firmware stack needs.
Keep raw JSON outside the source tree. No performance threshold is defined.

## Source inventory and classification

Line references use base 0cb405a3. Paths below `src/protocols/http/` are abbreviated.
Review the named functions when line numbers move.

| Surface | Classification | Evidence and consequence |
|---|---|---|
| Session ABI | No action required | `include/keel/tls.h:66-74,84-265,271` has seven required callbacks and optional extensions. DER is length-bearing. CN/issuer 256, SAN 512 and SHA-256 hex 65 are display/identity fields. No key or signature travels in a fixed core array. Use the provider's verification result. |
| Socket test driver | Confirmed test limitation | `integrations/tls/openssl/tests/tls_e2e.c:308` stopped after local success. An ML-DSA client finished while the server still needed a write at iteration 200 with SO_SNDBUF 2048. The shared fixture now services control reads, rejects unexpected application data and caps turns. |
| Completion send | Confirmed production defect | `completion_http_server.c:999-1006,1556-1562` treated a blocked flight as an input wait. A scripted bounded BIO and real connection dispatch produced one of three required steps. The send-drain retry produced all three, four capped posts, ordered ciphertext and one coalesced request prefix. No occurrence established for the measured OpenSSL flights. |
| Completion timeout | Confirmed production defect | `http_server_core.c:831-870,1072,1163` allowed a receive already successful at cancellation to feed the expired session. Both PROXY header and handshake expiry now enter deferred release before cancellation. |
| Provider staging | Compatibility limitation | `integrations/tls/{openssl/tls_openssl.c:116-175,mbedtls/tls_mbedtls.c:100-145}` cap each completion ring at 256 KiB. Input overflow fails. OpenSSL output pressure can request a retry. The OpenSSL ALPN vector at line 73 is 256 bytes, unrelated to certificate size. |
| Queued writes | Unverified concern | `completion_http_server.c:53,298-404,439` reserves in 16 KiB chunks, grows a queue, keeps in-flight storage and bounds a post by backend send_max. Idle retention threshold 32 KiB is no aggregate live-memory limit. Measure concurrency on target. |
| Readiness and clients | Unverified concern | `http_server.c:338,923`, `http_connection.c:862-904`, `http_client_sync.c:182-233,683-705`, `http_client_async.c:704-805`, `../http2/http2_client.c:368,417` and `../websocket/websocket_client.c:544-576` drive handshake wants including CONNECT. Post-handshake read/write return zero without a separate opposite-direction want. Exercise bidirectional saturation and KeyUpdate before drawing a general progress conclusion. |
| WebSocket, proxy and relay | No action required for framing | `../websocket/http_server_ws.c:359-370` and `../websocket/websocket_client.c:213` use the RFC 6455 SHA-1 accept value independently of TLS identity. `tests/protocols/http/test_http_stream_relay.c:1-20` and `Makefile:1305` cover relay with mock or mbedTLS. Hybrid relay remains unverified. |
| Providers, examples and CI | Provider limitation | `integrations/tls/` contains four adapter builds. `examples/tls_client.c`, `examples/tls_server.c` and `Makefile:315-318,587` use optional mbedTLS. The existing `.github/workflows/ci.yml:926-952` runs ALPN, adapter and relay tests. Firmware still has a separate TLS 1.2 profile. |
| Release identifiers | Compatibility limitation | `tools/release_reproduce.sh:71-109,261-265` validates pinned 40-hex OpenPGP identifiers separately from TLS fingerprints. Keep the existing gates intact. |

## Server progress and lifetime

Each row describes the successor obligation. H is the first-header deadline starting at
accept plus applicable inactivity checks. The HTTP server owns the pool slot through
the final operation. D means the selected protocol's deadlines. A live slot has no
cancellation in progress. A closing slot cannot start more work.

| Handshake and provider result | Input | Output | Interest or outstanding operation | Deadline | Cancellation and ownership | Outcome |
|---|---|---|---|---|---|---|
| Readiness WANT_READ | socket | provider | READ | H | live slot | retry on readable |
| Readiness WANT_WRITE | provider | socket blocked | WRITE | H | live slot | retry on writable |
| Completion WANT_READ | fed once | drain available bytes | post receive and any send | H | live slot | input drives next step |
| Completion WANT_WRITE | retained | queued | one send, repost short tail, retry after last send | H | live slot | next handshake step or close if no possible send |
| Local OK | retain coalesced bytes | flush final flight | protocol read, send or carry continuation | D | live slot | dispatch HTTP/1 or ALPN-selected HTTP/2 |
| Error, EOF or failed post | discard on close | no application promotion | detach or cancel remaining ops | terminal | closing slot | last op releases |
| Expired PROXY header or handshake | ignore late input | retire sends | cancel all counted ops | terminal | closing until count zero | release once |

Readiness uses the same server dispatch with epoll, kqueue, poll and Winsock select
(the wsapoll build alias). Completion uses `comp_tls_drive` and counted packets from
io_uring, IOCP or pollcomp. A send completion can synchronously reach dispatch or
release. The retry returns immediately without further slot access. The generation
guard at `completion_http_server.c:960-983` bounds re-entry and defers the next head.
The input drain budget in `http_connection.c:36,1623,1728` remains 256.
Closing callbacks at `completion_http_server.c:1328,1616` in the patched source
account for completions before slot reuse. The terminal guarantee assumes posted
operations eventually retire.

### Simultaneous writes after local completion

A constrained socketpair test on macOS ARM64 exposed a separate interoperability
limit on the readiness path. It used a test connection adapter, TLS 1.3, OpenSSL
3.6.3 and 4.1.1, required ML-DSA-65 mutual authentication and effective 2048-byte
send buffers at both ends. The pooled HTTP/1.1 client began a 131089-byte POST
after local success. The server still had session tickets to send. Both endpoints
waited for writable capacity until the five-second request deadline.
The same exchange succeeded with server ticket issuance disabled in a diagnostic
control. The completion driver can post its sends and receive independently.

Review `http_client_sync.c:239-264` together with the server handshake interest
at `http_server.c:338-344`. A generic solution must preserve early application
bytes, provider retry rules, bounded storage and the original deadline.
This result needs TCP reproduction. Neither production ticket policy nor default
buffers changed. The test driver's control reads cannot simply be copied into
an application client.

Two other scripted interface cases need provider qualification. A zero write
with no output can cause immediate retries in `comp_tls_queue_plaintext`.
A zero read can generate control output before the HTTP/1 receive is reposted.
Test actual providers for these cases separately from handshake progress.

### Evidence limits

The regressions in `test_http_connection.c` and `test_http_tls.c` exercise the
production dispatch with scripted operations. They check progress after a short
post, ordered output, exactly-once prefix delivery, a nonexpired sweep, a late
success and a single free-list return. Authentication failure, partial BIO traffic,
allocation cleanup and clean shutdown have separate component tests. Synthetic
interleaving exercises bounded progress under a cooperative schedule. It cannot
establish scheduler fairness or memory bounds across arbitrary workloads.
The existing CompConn model abstracts initial TLS messages
(`verification/tla/comp_conn/CompConn.tla:142-146`). The [handshake model](../../verification/tla/tls_handshake/README.md)
checks the preceding dispatch and cancellation transitions. Run the required
TLA tier separately from executable regressions and source synchronization.

Outstanding qualification includes real backend notification counts and fairness,
packet round trips, saturated simultaneous application writes, all async cancellation
points, peer disconnect at each stage, relay, active graceful drain, native Windows,
Linux on both architectures, lwIP and firmware. See the release gate before tagging.
