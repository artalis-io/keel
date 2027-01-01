# Keel platform and compatibility support

This is the single source of truth for what Keel supports: toolchains, event backends, socket/platform
providers, integrations, and the version/compatibility policy. Other documents link here rather than
repeat a matrix. Every claim below is backed by a `make` target or a standing CI job name; where a
capability is only checked locally, that is stated explicitly.

Audited against the current Makefile and the standing CI workflows (`.github/workflows/`). Toolchain and
suite counts drift, so this document cites `make` commands and CI job names as evidence rather than
version numbers or test totals, unless the workflow pins them (it does not pin compiler versions, so no
minimum compiler version is promised beyond C11 conformance).

## Support levels

- **Standing-CI tested**: built AND exercised (tests/smokes/roundtrips) on every push by a named CI job.
- **Strict-gate supported**: not executed in CI, but held to a strict compile / static-analysis gate
  (for example a freestanding cross-compile with `-Werror`) on every push.
- **Locally tested (not standing CI)**: verified by a maintainer with a documented command, but not run
  on every push.
- **BYO with standing CI**: a bring-your-own integration (you add the adapter to your build) whose
  adapter is exercised by a named CI job.
- **BYO without standing CI**: a shipped adapter you wire in yourself; compiled by its own tests but not
  in the standing matrix.
- **Experimental or planned (not supported)**: present as a design direction or spike, with no support
  promise.

### Release qualification categories (Keel 4)

A release states each platform's category; the 4.0 classification and its evidence are in
[qualification_matrix.md](../release/qualification_matrix.md).

- **Qualified**: build, runtime and applicable regression evidence exists (standing CI, or a recorded
  local run on the release commit).
- **Best-effort**: some implementation or build evidence, but no full runtime qualification. Reports
  are welcome; nothing is promised.
- **Unsupported**: no compatibility commitment.

Source that compiles is not runtime support. For 4.0: FreeBSD, OpenBSD and NetBSD are best-effort
(an implementation basis exists: the build selects the kqueue backend on every non-Linux POSIX host,
the POSIX platform files carry their peer-credential branches, and the allocator alignment table
lists their C libraries; nothing has been built or run on them, and their `TCP_NOPUSH` cork is
unchanged); other BSDs (DragonFly BSD among them) are unsupported. Cosmopolitan is Best-effort: it
builds, and passes the example end-to-end smoke tests, on a Linux runner; no unit-suite regression coverage. It is classified by the host OS a binary runs on as well
as by the build target: Linux-host evidence does not qualify macOS or Windows hosts. A Cosmopolitan
binary run on macOS still corks with `TCP_NOPUSH` (the Apple exclusion is decided at compile time),
and on Windows reports a full anonymous pipe writable (a tracked known defect).

## C11 compiler and tested toolchains

Keel is C11. The public headers use only C11 and expose no compiler-specific type in the API. No minimum
compiler version is promised beyond C11 conformance (the workflows track the runner-provided compilers
and do not pin a version).

| Toolchain | Level | Evidence |
|-----------|-------|----------|
| GCC (Linux) | Standing-CI tested | jobs `Linux (epoll)`, `Linux (poll fallback)`, `Linux (no completion)` (`make`, `make BACKEND=poll`, `make KEEL_NO_COMPLETION=1`) |
| GCC (musl / Alpine) | Standing-CI tested | job `Linux (musl/Alpine)` |
| AppleClang (macOS) | Standing-CI tested | job `macOS (kqueue)` (`make`) |
| MinGW-w64 GCC (Windows) | Standing-CI tested | job `Windows (MinGW, full core)` (`make OS=windows CC=gcc`) |
| MSVC `cl.exe` (Windows) | Standing-CI tested | job `Windows (native MSVC, cl.exe)` (`source scripts/msvc-env.sh` then `make CC=cl`). Builds the library on both Windows backends and runs `make CC=cl test-msvc` on each: a suite set DERIVED from the Windows set minus one documented exclusion (an MSVC 19.44 ICE), gated by `make check-msvc-parity` so it stays derived. Also links a public-API-only consumer, asserts no MinGW runtime import, and compiles every public header standalone under `cl`. Examples stay MinGW-only (they call `pthread_create` in the example code). See [msvc_build.md](../msvc_build.md). |
| Cosmopolitan `cosmocc` | Standing-CI build and smoke (release category: Best-effort) | job `Cosmopolitan (APE)` (`make CC=cosmocc`, `make smoke CC=cosmocc`): builds, and passes the example end-to-end smoke tests, on a Linux runner; no unit-suite regression coverage |
| Clang (Linux) | Standing-CI for fuzz + static analysis; full build+test is locally tested | `make fuzz CC=clang` (job `Fuzz Testing`), `make analyze` / `make cppcheck` (job `Static Analysis`); a full `make test CC=clang` is a documented local run, not a standing job |

## C++11 consumer linkage

The installed C headers are consumable from C++11: every `keel/*.h` compiles standalone under C11 and
C++11 with strict flags and guards its declarations with `extern "C"`, so a C++11 translation unit can
include them and link `libkeel.a`. Evidence: `make check-public-headers` (standalone C11/C++11 compile
of every installed header, the opacity probe, and a C++-links-the-C-archive canary), run in the
`Static Analysis` job.

Limits: there is no C++ wrapper API, no templates or exceptions in the surface, and no C++ (name-mangled)
ABI promise. C++ is a consumption guarantee for the C API only. Opt-in `*_detail.h` layouts are not
ABI-stable in either language.

## Event backends

| Backend | Axis | Level | Evidence |
|---------|------|-------|----------|
| epoll (Linux default) | readiness | Standing-CI tested | job `Linux (epoll)` (`make`) |
| kqueue (macOS default) | readiness | Standing-CI tested | job `macOS (kqueue)` |
| poll (universal fallback) | readiness | Standing-CI tested | job `Linux (poll fallback)` (`make BACKEND=poll`) |
| Winsock `select()` (Windows default) | readiness | Standing-CI tested | job `Windows (MinGW, full core)` (`make OS=windows CC=gcc`) |
| io_uring (Linux) | completion | Standing-CI tested | jobs `Completion (io_uring)`, `Completion (io_uring) unit suite` (`make BACKEND=iouring`) |
| IOCP (Windows) | completion | Standing-CI tested | job `Windows (IOCP)` (`make OS=windows BACKEND=iocp CC=gcc`) |
| pollcomp (portable poll()-based completion double) | completion (test) | Standing-CI tested | job `Completion (poll)` (`make BACKEND=pollcomp`); a CI/ASan double, never a production backend |

### io_uring: EINTR on an application thread after a loop is freed

A thread that creates or frees an io_uring-backed loop (a `KlEventCtx`, or a `KlHttpServer`, whose
init creates the ring and whose free submits the ring's final cancels) becomes known to that ring in
the kernel. After the ring is closed, the kernel finishes tearing it down asynchronously and notifies
each such thread with task_work. Observed on Linux `7.2.15-76070215-generic` (x86_64): that
notification, arriving later while the thread was blocked in `recv()` on its own socket with
`SO_RCVTIMEO` set, made the call fail with `EINTR` instead of restarting it. No signal was delivered.
The same test failure was also seen once on a GitHub Actions `ubuntu-latest` runner, whose kernel
version was not recorded. Other kernels and configurations were not examined.

Applications that make blocking socket calls on such a thread should handle `EINTR` (retry, keeping
their own deadline). Keel does not conceal interruptions of calls the application owns.

## Socket and platform providers

| Provider | Level | Evidence |
|----------|-------|----------|
| POSIX sockets | Standing-CI tested | the Linux/macOS jobs above |
| Winsock | Standing-CI tested | `Windows (MinGW, full core)` and `Windows (IOCP)` |
| lwIP (BSD sockets + raw NO_SYS completion provider) | BYO with standing CI | job `Integration (lwIP)` (`make -C integrations/platform/lwip loopback` / `loopback-raw` / `loopback-raw-asan`, with a bring-your-own lwIP checkout) |
| UEFI EFI_TCP4 / EFI_UDP4 | Strict-gate supported (compile); execution locally tested | see UEFI below |

### Windows AF_UNIX capability boundary

The AF_UNIX filesystem-node lifecycle on Windows is an identity-anchored, fail-closed capability. It is
supported on modern Windows on a local NTFS volume (open-by-file-id + reparse handling + POSIX-semantics
delete), the boundary verified in a maintainer spike on Windows 10 build 26100 / local NTFS
(`src/unix_socket_node_win.c`, `docs/archive/designs/unix_socket_cleanup_windows_spike.md`). On any other
surface (non-NTFS, SMB, ReFS, FAT, or unknown volumes, or a system missing the required file APIs) the
provider returns `KL_UNIX_NODE_ERR_UNSUPPORTED` and refuses rather than offering a weaker guarantee.

Support is claimed only for local NTFS. ReFS, SMB, and FAT are explicitly NOT supported for AF_UNIX node
lifecycle; the fail-closed behavior is the contract there. The provider itself is compiled in the
standing Windows build; the filesystem-behavior verification is the local spike, not a standing job.

### Windows Named Pipes

A named-pipe client, and each connection a named-pipe listener accepts, is a `KlStream` (`<keel/pipe.h>`, `kl_pipe_connect` / `kl_pipe_listen`). It is the Windows local-IPC
counterpart of an `AF_UNIX` stream and deliberately does **not** go through `KlSocketProvider`.

| | Level | Evidence |
|---|---|---|
| Client (`KlStream`) on IOCP, MinGW + MSVC | Standing-CI tested | `test_pipe_stream` in `WIN_IOCP_TEST_SUITES` (job `Windows (IOCP)`) and in the derived MSVC IOCP set (job `Windows (native MSVC, cl.exe)`) |
| Client on Windows select() / any readiness engine | Not supported, by design | `kl_pipe_connect` returns `KL_PIPE_UNSUPPORTED` before any OS call; asserted by `test_pipe_stream` in `WIN_TEST_SUITES` |
| Client on POSIX, io_uring, pollcomp | Not applicable | same refusal (POSIX local IPC is `AF_UNIX`) |
| Listener (`kl_pipe_listen`) on IOCP, MinGW + MSVC | Standing-CI tested | the same `test_pipe_stream` enrolment; built on `KlListener`'s object handoff family ([listener_accept_handoff.md](../architecture/listener_accept_handoff.md)) |

Pipes run only on the IOCP engine because they are completion-native: there is no readiness emulation.
Local only (`\\.\pipe\` names; a remote `\\host\pipe\` is refused), identification-level impersonation
only. Design and security notes: [windows_named_pipes.md](../architecture/windows_named_pipes.md).

### UEFI

UEFI is a freestanding target: the EFI_TCP4/EFI_UDP4 providers and the freestanding library subset are
held to strict PE cross-compile gates on every push (both x86_64 and aarch64, `-Werror`):
`make uefi-dgram-gate UEFI_GATE_STRICT=1`, `make freestanding-lib-selfcontained`,
`make freestanding-lib-server-selfcontained`, `make freestanding-lib-dns-selfcontained`, plus the
freestanding header/DNS gates, all in the `Static Analysis` job. Actual firmware EXECUTION under
QEMU/OVMF is locally tested only (`integrations/platform/uefi/tests/run_dgram_dns.sh`,
`integrations/platform/uefi/tests/run_dgram_public.sh`); it is not a standing CI job.

Running a freestanding HTTP **server** has no supported entry point in 4.0. The freestanding server
archive (`make freestanding-lib-server-selfcontained`) is built in CI and its undefined symbols are
gated there, but it is not linked in CI, and executing it is a local self-test only
(`integrations/platform/uefi/tests/run_s4.sh`, `run_s6.sh`, `run_s7.sh`), which drives the server
through a private completion-loop function that may change in any release. A public execution API
for a freestanding server is deferred.

## Protocol integrations: built-in contract vs bring-your-own

Keel defines the protocol/transport contract in core (a vtable); concrete backends are bring-your-own
adapters under `integrations/`, selected at build time or passed in by the caller. Nothing is
dynamically loaded.

| Area | Core contract (built in) | Adapter | Level |
|------|--------------------------|---------|-------|
| TLS | `KlTls` vtable (`keel/tls.h`), mTLS peer-cert hook | mbedTLS (`integrations/tls/mbedtls/`) | BYO with standing CI (job `Integrations (mbedTLS + nghttp2)`: peer-cert unit tests, real handshake, ALPN e2e) |
| TLS | same | OpenSSL (`integrations/tls/openssl/`) | BYO with standing CI (adapter e2e under ASan+UBSan). See [provider and firmware qualification](pq_providers.md). |
| TLS | same | BoringSSL, LibreSSL (`integrations/tls/{boringssl,libressl}/`) | BYO without standing CI |
| HTTP/2 | `KlHttp2ClientSession` / `KlHttp2ServerSession` vtables | nghttp2 (`integrations/http2/nghttp2/`) | BYO with standing CI (h2spec conformance, h2load, curl/nghttpd interop) |
| Compression | `KlCompress` / `KlDecompress` vtables (`keel/http_compress.h`, `keel/decompress.h`) | miniz (`integrations/codec/miniz/`) | BYO with standing CI (gzip-trailer integrity regression under ASan+UBSan) |
| DNS resolution | `KlResolver` vtable (`keel/resolver.h`) plus a built-in async resolver over `KlDatagram` (`keel/dns_resolver.h`) | caller-supplied resolvers | Built-in resolver: Standing-CI tested (unit suites; the freestanding DNS truncation harness under ASan+UBSan+LSan). Custom resolvers: BYO |

## Sanitizer, fuzz, static-analysis, and CodeQL coverage

- **ASan + UBSan**: standing, on both axes. Job `ASan + UBSan` covers the readiness default
  (`make debug-test`, epoll on Linux). Jobs `Sanitized completion (pollcomp)` and
  `Sanitized completion (io_uring)` cover the completion axis with the UNIT SUITES
  (`make debug-pollcomp` / `make debug-iouring`), and the `Completion (poll)` / `Completion (io_uring)`
  jobs additionally run sanitized end-to-end ROUNDTRIPS (`smoke-pollcomp-asan`,
  `smoke-completion-inject-asan`, `smoke-iouring-asan`). The distinction matters: a smoke exercises the
  happy path, while the unit suites abort, cancel, reset and tear down mid-flight, which is where
  completion-lifetime bugs surface. LeakSanitizer runs in the freestanding DNS harness and the lwIP raw
  ASan run.
- **Standing guarantee**: at least one completion backend runs under ASan+UBSan on every PR. The
  portable double carries that guarantee because it is deterministic and depends on no kernel feature;
  io_uring runs sanitized alongside it as a separate job, so a kernel or runner problem there cannot
  take the guarantee down with it.
- **Fuzzing**: standing. Job `Fuzz Testing` builds libFuzzer targets with `make fuzz CC=clang` and runs
  the HTTP request parser, multipart parser, WebSocket frame parser, response parser, DNS response
  parser, PROXY protocol parser, and URL parser (a decompression-bomb fuzzer builds on demand with the
  miniz backend).
- **Static analysis**: standing. Job `Static Analysis` runs `make analyze` (Clang scan-build) and
  `make cppcheck`, alongside the structural/seam/version gates.
- **CodeQL**: standing. Workflow `CodeQL`, job `Analyze`, language `cpp`.

An OpenSSF Scorecard workflow and a Benchmark workflow also run; this document makes no performance
claim (benchmark numbers are environment-specific and are not a support guarantee).

## Distribution and ABI

Keel ships a static library `libkeel.a` plus a pkg-config module named `keel`
(`pkg-config --cflags --libs keel`). There is no shared object and no soname: consumers link statically
and there is no cross-version binary ABI promise.

Because the link is static, `Libs.private` has to be right: it is what a consumer actually links
against. It is derived from what the Makefile links for the platform and toolchain that produced the
install, not hardcoded. Off Windows that is `LD_THREAD`; on Windows it is `LD_WIN_PLATFORM`
(`ws2_32`, `mswsock`, `bcrypt`, `iphlpapi`, `advapi32`, `shell32`), spelled as `.lib` names from an
MSVC build and as `-l` flags from MinGW; `BACKEND=iouring` adds `-luring`. Before 3.1.1 this field was
the literal `-lpthread` on every platform, so no Windows consumer could statically link an installed
Keel and io_uring consumers were missing `-luring`.

Release bundles are source-first (a deterministic source archive plus a SHA-256 manifest and the
SBOM); how they are built and verified is in [releasing.md](releasing.md). The installed header set
is exactly a reviewed manifest
(`make check-public-headers` / `make check-install`), and the pkg-config `Version` is single-sourced from
the root `VERSION` file and always matches the compiled `kl_version()` and `keel/version.h`
(`make check-version-drift`).

The installed-artifact gates run on Windows as well as Linux: job `Windows (MinGW, full core)` runs
`check-install` and `check-installed-consumer`. `check-public-headers` is Linux-only, because half of
it compares a committed inventory against a freshly generated one and that generation is locale- and
coreutils-sensitive on MSYS; its header-self-containment half is platform-independent and proven in the
`Static Analysis` job.

## Version compatibility and maintenance

- Within the 3.x major version: source compatibility plus recompile / static-relink; not cross-version
  binary ABI. Public configs and vtables evolve append-only with zero-default optional tails; callbacks
  and factories are frozen; `*_detail.h` layouts are not ABI-stable. Full contract:
  `docs/contracts/compatibility.md`. Migration from 2.x: `docs/migrations/2.x-to-3.0.md`.
- Keel 4: the version policy for the 3.6.x line, the 4.0.0 release candidates, 4.0.x and 4.1 onward
  is [version_policy.md](../release/version_policy.md); the platforms a 4.0 candidate is qualified
  on, and those it is not, are in [qualification_matrix.md](../release/qualification_matrix.md).
- 3.6.x maintenance: 3.6.x is the current stable line until 4.0.0 is released, and is maintained for
  12 months after the stable 4.0.0 release, then end-of-life. It receives fixes for security
  vulnerabilities, memory-safety and resource-lifetime defects, and significant correctness and
  interoperability defects; minor correctness issues at the maintainer's discretion. It does not
  receive performance changes (except fixes for significant regressions), new features, or breaking
  API or ABI changes. After end-of-life an exceptional correction remains at the maintainer's
  discretion; no extension is promised.
- 2.x: end-of-life since 2026-12-11; it receives no fixes. (After 3.0.0 it received critical
  security and correctness fixes for 90 days, as `docs/release/v3_release_version_policy_freeze.md`,
  historical, set out.)

## Unsupported or planned surfaces

- **QUIC / HTTP-3**: not supported. The `KlDatagram` primitive is designed to be a base for future
  portable message protocols (see `docs/archive/designs/udp_design.md`), but no QUIC/HTTP-3 support is
  implemented or promised.
- **MQTT**: not supported, not in-tree.
- **AF_XDP, DPDK**: not supported. These are kernel-bypass data planes with no in-tree provider; the
  socket-provider seam could host such an adapter in principle, but none exists and none is promised.
