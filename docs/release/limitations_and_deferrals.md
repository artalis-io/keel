# Accepted limitations and deferred work for 4.0

One register of what Keel 4.0 knowingly does not do, or does with a documented limit. Each entry
names where it is documented normatively, its disposition, and whether it blocks the first release
candidate. "Blocks the RC" items are tracked in [rc_gate.md](rc_gate.md); everything else is
accepted for 4.0 as stated.

Final for 4.0.0-rc.2 (2026-12-22): no entry blocks this candidate except the hosted CI run on its
signed head, an RC gate in [rc_gate.md](rc_gate.md); the candidate's release notes
([notes/4.0.0-rc.2.md](notes/4.0.0-rc.2.md)) summarise the accepted limitations, including the three
findings of the rc.1 audits deferred to 4.0.x below. A later candidate revises this register only
with the change that resolves, adds or reclassifies an entry.

Dispositions: **accepted** (documented, no change planned for 4.0); **deferred to 4.x** (additive,
can land in a minor version); **deferred by maintainer decision** (a decision is recorded);
**resolved** (fixed on main, with the commit).

## Response and header policy

Source: [streaming.md](../contracts/streaming.md) ("Header ownership", "Deferred, outside this
contract"; "A committed response refuses every change").

| Item | Disposition | Blocks the RC |
|------|-------------|---------------|
| HTTP/2 dropped response fields past the 64th line | resolved on main (90395c8e): `KL_HTTP_RESPONSE_MAX_HEADERS` (64) application fields on HTTP/1.x and HTTP/2, the 65th refused, nothing dropped | no |
| A byte bound on a response's header block: none on HTTP/1.x; on HTTP/2 only nghttp2's own send limit (64 KiB of encoded block by default), applied after the submit | accepted (documented) | no |
| The access-log outcome | resolved on main (20ed8514): `KlHttpAccessLogFn` takes a `KlHttpAccessOutcome` (COMPLETED / FAILED); HTTP/2 streams, uncommitted responses, raw rejection answers and upgrades are not logged (documented) | no |
| Headers of framework-generated rejections (413, 408, 404, 405): no single policy across HTTP/1.x and HTTP/2 | deferred to 4.x | no |
| Status-specific framing: a Content-Length on a 1xx, 204 or 304 answer is not policed | deferred to 4.x (a refusal added later is a behaviour change; consider it for the 4.0 window) | no |
| General field-name validation and normalisation beyond the empty-name and ':' refusals | deferred by documentation (a later refusal would be breaking; consider it for the 4.0 window) | no |
| Public calls that replace or remove a header | deferred to 4.x (additive) | no |
| Duplicate commitment checks: the connection's keep-alive guard `conn_head_committed` is a narrower duplicate of `kl_http_response_committed` | deferred to 4.x (internal refactor; no known wrong outcome) | no |

## Connection and lifecycle behaviour

| Item | Source | Disposition | Blocks the RC |
|------|--------|-------------|---------------|
| Unsolicited idle 408: an idle kept-alive connection that sent nothing got `408` with `Connection: close` at `read_timeout_ms` instead of a quiet close | `src/protocols/http/http_server_core.c` (idle sweep) | resolved on main (b7500ef8): an idle connection closes without a 408 | no |
| NULL handling: `kl_http_response_begin_stream` with NULL out-pointers, `kl_http_response_end_stream(NULL)` | `<keel/http_response.h>` | resolved on main (5c978996): refused before any change | no |
| A peer that resumes sending after the drain observed an empty queue may still see an abortive close | [early_rejection_drain.md](../contracts/early_rejection_drain.md) ("The residual") | accepted (not decidable from HTTP state) | no |
| Pipelined HTTP/1.1 requests are not served: the current response says `Connection: close` and the connection ends after it, so the client resends the rest on a new connection; a stop answers none still queued, a drain at most one more | [streaming.md](../contracts/streaming.md) ("Pipelined requests are not supported"); CHANGELOG, Changed, execution order | accepted | no |
| Suspended-connection hang-up: sweep interval fixed at 1 s; IOCP sweep-only (a FIN behind unread bytes is not seen); lwIP and UEFI reasoned, not exercised | [suspended_hangup_detection.md](../architecture/suspended_hangup_detection.md) ("Open questions") | accepted; deferred to 4.x | no |
| A `KlHttpServer` must outlive every `kl_async_*` call made with it; a token after free is rejected only while the storage is still allocated and not re-initialised | `<keel/async.h>`; [async_lifecycle.md](../contracts/async_lifecycle.md) | accepted (caller obligation) | no |
| Exec hand-off annotations: an unmatched or cross-thread `transfer_out` is not detected | [async_lifecycle.md](../contracts/async_lifecycle.md) ("Threading") | accepted (caller obligation) | no |
| A `KlHttpConn *` or request pointer kept past its request may reach a later request on the same slot | `<keel/async.h>` ("Three authorities"); `slot_pool` Limit configs | accepted (caller obligation) | no |

### HTTP/2 abandoned response stream

Source: [streaming.md](../contracts/streaming.md) ("A begun stream is the producer's to end").
Disposition: accepted, documented limitation. Blocks the RC: no.

A producer that begins a streamed response is responsible for eventually ending or failing it. Keel
does not impose a response-production deadline. On HTTP/2, an abandoned response stream may remain
open until the producer terminates it or the connection closes. Request-body and connection-idle
timeouts do not provide a response-production deadline.

Existing resource limits (the per-connection stream limit, `max_connections`) bound the number of
retained streams, but abandoned streams can still consume that capacity indefinitely: bounded
resource consumption does not imply bounded resource retention.

## Event backends and watchers

Source: [invariants.md](../architecture/invariants.md) ("Failure atomicity of `kl_watcher_add` /
`kl_watcher_mod`", "Watcher lifecycle", "Provider assumptions"), `<keel/event_ctx.h>`.

| Item | Disposition | Blocks the RC |
|------|-------------|---------------|
| Success means accepted, not reportable: poll, io_uring and lwIP sockets accept a descriptor that is not open; pollcomp reports it with an empty mask; Windows select() accepts any handle value | accepted (documented) | no |
| kqueue: a descriptor closed earlier without a delete and its number reused can leave a filter reporting to the previous binding | accepted (caller breach) | no |
| io_uring: an arm deferred to the first drain with a submission slot; deferred arms dropped at teardown; in a fork()ed child an add fails and a change is ignored; an older kernel keeps the old interest until the poll fires | accepted (documented) | no |
| IOCP: an idle re-arm reports success when its post is retried later, finds no socket, or hits a socket in error; probe records retained for the process's life after a 2 s idle close | accepted (documented) | no |
| lwIP raw: watcher add and mod never refuse an unknown handle (phantom success) | deferred to 4.x (bring-your-own integration) | no |
| UEFI: any handle is recorded | accepted (bring-your-own integration) | no |
| io_uring: a thread that created or freed a loop can see `EINTR` from its own blocking calls after the ring closes | [platform_support.md](../operations/platform_support.md) (io_uring EINTR) | accepted (applications retry) | no |
| Windows select(): the zero-length send repair for a lost writability wakeup is not adopted | [windows_readiness_backend.md](../architecture/windows_readiness_backend.md) | deferred to 4.x | no |

## Socket providers and platforms

| Item | Source | Disposition | Blocks the RC |
|------|--------|-------------|---------------|
| Global cork: the POSIX provider still exposes `set_cork` and corks a file body on Linux (`TCP_CORK`) and on `TCP_NOPUSH` systems other than Apple | `include/keel/socket.h` (`set_cork`), CHANGELOG Fixed (macOS file tail) | deferred by maintainer decision | no |
| A Cosmopolitan binary run on macOS still corks with `TCP_NOPUSH` (the Apple exclusion is compile-time) | CHANGELOG, Fixed, macOS file tail | accepted (documented in the release notes) | no |
| Cosmopolitan on Windows reports a full anonymous pipe writable | [process_pipe_streams.md](../architecture/process_pipe_streams.md) | accepted (tracked known defect) | no |
| FreeBSD, OpenBSD, NetBSD: never built or run | [qualification_matrix.md](qualification_matrix.md) | accepted: Best-effort (implementation basis only); other BSDs Unsupported | no |
| Cosmopolitan: builds, and passes the example end-to-end smoke tests, on a Linux runner; no unit-suite regression coverage; binaries on macOS and Windows hosts not run (Linux-host evidence does not qualify them) | [qualification_matrix.md](qualification_matrix.md) | accepted: Best-effort | no |
| An allocator environment the build cannot classify must state its alignment | `<keel/allocator.h>`, `mk/alloc_alignment.mk` | accepted (build stops with instructions) | no |
| Windows AF_UNIX node lifecycle only on local NTFS | [platform_support.md](../operations/platform_support.md) | accepted (fail-closed elsewhere) | no |
| Windows Named Pipes on IOCP only | [windows_named_pipes.md](../architecture/windows_named_pipes.md) | accepted (by design) | no |

## Gateway and client deferrals

Source: [gateway_readiness.md](../architecture/gateway_readiness.md) ("Deferred (no consumer)").

| Item | Disposition | Blocks the RC |
|------|-------------|---------------|
| Two-phase GOAWAY | deferred to 4.x | no |
| Hang-up detection while a request body is paused | deferred to 4.x | no |
| Egress interface selection | deferred to 4.x | no |
| A socket-backed raw `KlStream` adapter | deferred to 4.x (compose `KlConnectOp` and `KlStream`) | no |
| Pooling and redirects for streaming client requests | deferred to 4.x | no |
| QUIC / HTTP-3, MQTT, AF_XDP, DPDK | not supported ([platform_support.md](../operations/platform_support.md)) | no |

## Found by the audits of 4.0.0-rc.1

Source: the C and architecture audits of the first candidate (2026-12-22). The corrections that block
the next candidate are listed in its CHANGELOG section; these are the findings accepted for 4.0.x.

| Item | Disposition | Blocks the RC |
|------|-------------|---------------|
| The async WebSocket and HTTP/2 clients do not apply `timeout_ms` (no connect, handshake, request or close-handshake bound; a silent server holds the connection until the application cancels it) | deferred to 4.0.x | no |
| `KL_SOCK_CAP_NATIVE_FD` / `KL_EVENT_CAP_NATIVE_FD` carry no handle domain: the lwIP providers advertise them for lwIP descriptors, so an lwIP loop with the POSIX socket provider (or a kernel loop with the lwIP provider) negotiates as compatible; configure the matching `sockets` provider explicitly with `event_provider` (the lwIP README's automatic pairing is not done) | deferred to 4.0.x | no |
| Send progress is observed per completed operation on lwIP raw (one operation per buffered or file response) and per WSASend / TransmitFile chunk on IOCP, so a steadily moving slow download can reach `read_timeout_ms` there; the 256 KiB window applies only to queued output | deferred to 4.0.x | no |

## Candidates for 4.1

Feature candidates, not committed deliverables. No design work is scheduled before 4.0.0.

| Candidate | Notes |
|-----------|-------|
| Optional response-production deadline | Addresses the abandoned response stream above. A design must distinguish producer inactivity from transport backpressure and HTTP/2 flow-control stalls (a stalled client is not an idle producer), and leave to application policy whether a long-running response, such as an inference stream, is legitimate. |
| A way to tell a Content-Encoding refusal apart from the field-limit refusal | Keel refuses an application Content-Encoding only on a compressed body, and the public API cannot report whether the body is compression-encoded, so an integration cannot distinguish that refusal from the 65th-field refusal. Options: a public query for the body's compression encoding, or a distinct refusal code. Reported by the Hull integration on b3e909f0; not a contract defect. |

## Qualification items

| Item | Disposition | Blocks the RC |
|------|-------------|---------------|
| `Archive build (macOS (kqueue))` failed in the push run of 271234e5 (50493487103) at `file_tail.large_body_on_a_reused_connection` (`test_http_file_tail.c:422`, "holds 3, missed 1") | EXPLAINED and FIXED: a test-fixture defect (the macOS retransmit accounting of the test's bytes-in-flight formula), fixed in b3e909f0 ("test(file_tail): count each transmitted byte once on macOS"); no implementation change; 100 consecutive kqueue runs pass on the candidate ([qualification_matrix.md](qualification_matrix.md)) | no |
| macOS ASan toolchain hang: the Apple CLT clang ASan runtime deadlocks in its initialiser on macOS 26.6 (stack saved) | accepted: environment qualification limitation; ASan targets run on Linux in the local record | no |
| Freestanding DNS harness timeout on the Mac | cause unestablished (not attributed to the ASan hang; no sample taken); passed on Linux | no |
| Linux fuzz build needed `--gcc-install-dir` (GCC 13) on rtx; the canonical `make fuzz CC=clang` fails there (clang cannot link libstdc++ on that host) | accepted local environment adjustment, provided `make fuzz CC=clang` passes in hosted CI on the signed candidate (maintainer decision, 2026-12-22) | no |
| The i386 objects-only build failed on rtx for rc.2 (no 32-bit multilib on that host) | host limitation; the i386 lane is required from hosted CI on the signed candidate (maintainer decision, 2026-12-22) | no |
| Windows (MinGW select() and IOCP), MSVC (both backends), the TLS adapters (mbedTLS, OpenSSL, BoringSSL), HTTP/2 (nghttp2), compression (miniz) and lwIP | run in the candidate's local record (Windows and MSVC on a Windows host; the rest on Linux x86-64), with the 7 known `unix_node_win` failures on Windows | no |
| Cosmopolitan, musl and i386 runtime; h2spec, h2load and the curl and nghttpd interop | hosted CI only (no local host has the toolchain or the tools); green for rc.1's implementation on b3e909f0 (PR #646); for rc.2 they run on the signed head | no |
| Every standing CI lane and CodeQL on the signed head, with zero non-success jobs | open until the maintainer signs the candidate and its CI runs | yes (an RC gate) |

## Investigations resolved

| Item | Disposition | Blocks the RC |
|------|-------------|---------------|
| The sanitized io_uring test failure (`http_split_request.max_header_size_below_the_read_buffer`) | resolved on main (30ac3309): a test fixture misread `EINTR` from io_uring ring teardown; the helpers retry it | no |
| TLS head cut off part way | resolved on main: a failed send is terminal ([streaming.md](../contracts/streaming.md), "A send that fails on its transport is terminal") | no |
