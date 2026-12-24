# Keel 4.0 platform and backend qualification matrix

What runs where, and the last commit for which each lane's qualification is recorded. The support
levels and the evidence each lane stands on are defined in
[platform_support.md](../operations/platform_support.md); this page adds the release view: which lanes
a 4.0 candidate must pass, which are local, and which platforms are not qualified at all.

**State recorded:** the 4.0.0-rc.2 candidate (2026-12-22): 4.0.0-rc.1 (published 2026-12-21,
f9d1598b) plus the audit corrections A1 to A7 ([rc_gate.md](rc_gate.md), section 1b), whose head is
34a85fde (tree c8a060fb). The candidate's preparation branch changes only version metadata and
release documentation on top of it: its compiled objects are 34a85fde's but for the version string
in `kl_version()` (on macOS, 85 of the 86 library objects are byte-identical; `version.o` differs).
The local lanes below ran on 34a85fde itself, on 2026-12-22. The hosted lanes in the first table are
still those recorded for rc.1, on b3e909f0 (PR #646): they qualify rc.1's implementation, not
rc.2's, and no hosted run on rc.2's implementation is recorded here. A release candidate is
qualified only by runs on its own exact signed commit: the hosted lanes and CodeQL must pass on the
signed rc.2 head, with zero non-success jobs, before it is tagged.

Legend for "last qualified":

- **PR checks**: the lane ran in the pull-request checks of the change that produced the commit, and
  the change merged with them passing. The hosted results on the merged commit itself (a push to
  main) are not recorded here.
- **local (PR tree)**: run by a maintainer on the exact tree of that change, before the merge.
- **candidate (local)**: run by a maintainer on 34a85fde, the head of the rc.2 corrections (tree
  c8a060fb), whose implementation the candidate's preparation commits do not change.
- **not recorded**: no run on or near the recorded commit is on record.

## Standing CI lanes (`.github/workflows/ci.yml`, every pull request and push to main or a `release/**` branch)

| Lane (CI job) | Platform / backend | Last qualified |
|---------------|--------------------|----------------|
| `Linux (epoll)` | Linux x86-64, GCC, epoll | b3e909f0 PR checks (#646) |
| `Linux (poll fallback)` | Linux, poll | b3e909f0 PR checks (#646) |
| `Linux (no completion)` | Linux, `KEEL_NO_COMPLETION=1` | b3e909f0 PR checks (#646) |
| `macOS (kqueue)` | macOS arm64, AppleClang, kqueue | b3e909f0 PR checks (#646) |
| `Completion (poll)` | Ubuntu and macOS, pollcomp, plus sanitized roundtrips | b3e909f0 PR checks (#646) |
| `Completion (io_uring)`, `Completion (io_uring) unit suite` | Linux, io_uring | b3e909f0 PR checks (#646) |
| `Windows (MinGW, full core)` | Windows, MinGW-w64, select(); install gates | b3e909f0 PR checks (#646) |
| `Windows (native MSVC, cl.exe)` | Windows, MSVC, both Windows backends, derived suite set | b3e909f0 PR checks (#646) |
| `Windows (IOCP)` | Windows, MinGW-w64, IOCP | b3e909f0 PR checks (#646) |
| `ASan + UBSan` | Linux, epoll | b3e909f0 PR checks (#646) |
| `Linux 32-bit (i386, epoll, ASan + UBSan)` | Linux i386, plus fuzz corpus replay | b3e909f0 PR checks (#646) |
| `Sanitized completion (pollcomp)` | Linux, pollcomp unit suites under ASan + UBSan | b3e909f0 PR checks (#646) |
| `Sanitized completion (io_uring)` | Linux, io_uring unit suites under ASan + UBSan | b3e909f0 PR checks (#646); an earlier failure explained and fixed, see below |
| `Fuzz Testing` | libFuzzer, seven targets | b3e909f0 PR checks (#646) |
| `Static Analysis` | scan-build, cppcheck, every structural gate, freestanding and UEFI PE gates, public headers, install, installed consumer, version drift, W^X | b3e909f0 PR checks (#646) |
| `Linux (musl/Alpine)` | musl | b3e909f0 PR checks (#646) |
| `Cosmopolitan (APE)` | `cosmocc` build and the example end-to-end smoke tests on a Linux runner (no unit suites) | b3e909f0 PR checks (#646) |
| `Integrations (mbedTLS + nghttp2)` | TLS and HTTP/2 adapters, h2spec, interop | b3e909f0 PR checks (#646) |
| `Integration (lwIP)` | lwIP BSD sockets and raw NO_SYS (with ASan) | b3e909f0 PR checks (#646) |
| `Release archive (verify + upload)`, `Archive build (Ubuntu (epoll))`, `Archive build (macOS (kqueue))`, `Archive build (Windows select)` | the deterministic archive, built and tested from its extract on each hosted OS | b3e909f0 PR checks (#646; `Archive build (macOS (kqueue))` was cancelled before a runner was acquired and passed on rerun); the push run on 271234e5 (50493487103) failed `Archive build (macOS (kqueue))`: explained (a test-fixture defect) and fixed in b3e909f0, see below |

Other workflows: `CodeQL` (every pull request and push to main, weekly), `TLA+ models`
(`tla.yml`: gates and the subset on every change, the full tier when the scope requires it, nightly,
on every `release/**` push and on dispatch), `soak.yml` (weekly), `benchmark.yml`, `scorecard.yml`.
The TLA+ full tier (every config, negative controls included: 616) passed locally for the
candidate, on 2c5a9e40, whose specifications and configs are byte-identical to 34a85fde's; for rc.1
(613 configs) it also passed in hosted CI on PR #646 (b3e909f0). The hosted full tier on the signed
rc.2 head runs on its `release/**` push, or by a dispatch of `tla.yml` (tier `full`) on that
commit. CodeQL passed on PR #646 (rc.1's implementation) and is open for rc.2.

## Local lanes (maintainer hosts, not standing CI)

| Lane | Host | Last qualified |
|------|------|----------------|
| macOS kqueue, poll, pollcomp (unit suites, smokes); analyze; cppcheck; every structural gate; freestanding and UEFI PE gates; public headers and public coverage; install and installed consumer; docs, site, bench; release artifacts and the `release_reproduce.sh` self-test; `file_tail` 100 consecutive runs on kqueue | macOS arm64 (macOS 26.6.2, Apple clang 17) | candidate (local): 76 of 76 lanes rc=0, tracked tree clean after the run; ASan targets on Linux (see below) |
| Linux epoll, poll, `KEEL_NO_COMPLETION`, pollcomp, io_uring (unit suites, smokes); ASan + UBSan: `debug-test`, `debug-pollcomp`, `debug-iouring`, the ASan smokes; libFuzzer build (with the local compiler adjustment below) and a 60 s run of each target; fuzz corpus replay; every structural gate; `rc-validate`; `make release` and release artifacts; `file_tail` 100 consecutive runs on epoll | Linux x86-64 (kernel 7.2.15, GCC 13.3) | candidate (local): 108 lanes, 106 rc=0, tracked tree clean after the run; the 2 others are host-harness failures, `build-i386-objects` (no 32-bit multilib on the host) and `fuzz-canonical` (`make fuzz CC=clang`: clang cannot link libstdc++ on the host), both required from hosted CI on the signed candidate (maintainer decision, 2026-12-22) |
| TLS adapters with real libraries: mbedTLS 3.6.2 (e2e, `cn-canon`, `smoke-tls`, `relay-tls`), OpenSSL 3.0 (e2e), BoringSSL (e2e) | Linux x86-64 | candidate (local); LibreSSL (macOS) 271234e5 local (PR tree) |
| nghttp2 1.70 (adapter test, the stream-control, stream-error, stream-fail and TLS e2e, ALPN interop); miniz 3.0.2 gzip-trailer test | Linux x86-64 | candidate (local); h2spec, h2load and the curl and nghttpd interop are hosted CI only |
| lwIP 2.2.0: BSD sockets loopback, TLS loopback, raw NO_SYS (and ASan) | Linux x86-64 | candidate (local) |
| UEFI mock-firmware harness, freestanding DNS harness (ASan, UBSan, LSan) | Linux x86-64 | candidate (local) |
| Windows MinGW-w64 select() and IOCP (unit suites, smokes, install, symbol namespace, real-TLS nghttp2 e2e) | Windows (MSYS2, GCC 16.2) | candidate (local): 32 MinGW and MSVC lanes, 30 rc=0; `test-win` (166 suites) fails only the 7 known `unix_node_win` tests (`aa_native_trusted_chain_available`, `inherit_only_ace_does_not_reject`, `parent_pin_or_identity_keeps_teardown_safe`, `repeated_bind_rejected`, `safe_create_and_teardown`, `teardown_after_external_deletion`, `teardown_refuses_identity_mismatch`), the same set as rc.1; `test-win-iocp` passes |
| MSVC (`make CC=cl`, `test-msvc`, `check-msvc-consumer`, `check-msvc-no-mingw`, `check-msvc-headers`, both backends) | Windows | candidate (local), with the same 7 `unix_node_win` failures in the select() `test-msvc` set (165 suites); the IOCP `test-msvc` passes; the opt-in `audit-msvc-exclusions` has not been run |
| TLA+ full tier, `check-tla-sync`, `check-tla-manifest`, `check-tla-selftest` | Linux x86-64; macOS | candidate (local): the full tier 616 of 616 configs, COMPLETE-PASS, on 2c5a9e40 (specifications and configs byte-identical to 34a85fde's); `check-tla-sync`, its self-test and `check-tla-manifest` on 34a85fde on macOS and Linux, `check-tla-selftest` on Linux |
| i386 | Linux x86-64 | not built locally for rc.2: the objects-only build failed on the host (no 32-bit multilib); the i386 lane is hosted CI only and required on the signed candidate |
| aarch64 Linux (native) | Linux aarch64 hosts | not recorded for 4.0; not in CI and not listed in platform_support.md |
| UEFI execution under QEMU/OVMF (`integrations/platform/uefi/tests/run_dgram_*.sh`) | Linux | not recorded for 4.0 |

## Platform categories

Every platform is stated in one of three categories (defined in
[platform_support.md](../operations/platform_support.md), "Release qualification categories"):

- **Qualified**: build, runtime and applicable regression evidence exists.
- **Best-effort**: some implementation or build evidence, but no full runtime qualification.
- **Unsupported**: no compatibility commitment.

Source that compiles is never counted as runtime support. The categories are not release blockers;
a candidate states them.

| Platform | Category | Basis |
|----------|----------|-------|
| Linux x86-64: glibc (epoll, poll, io_uring, pollcomp), musl | Qualified | the standing CI lanes above |
| Linux i386 (epoll) | Qualified | `Linux 32-bit (i386, epoll, ASan + UBSan)` |
| Linux aarch64 | Best-effort | local runs on aarch64 hosts only; not in CI and none recorded for 4.0 |
| macOS arm64 (kqueue, poll, pollcomp) | Qualified | `macOS (kqueue)`, `Completion (poll)`, local lanes. The push run on 271234e5 failed `Archive build (macOS (kqueue))` at `file_tail.large_body_on_a_reused_connection`: explained (a test-fixture defect in retransmit accounting) and fixed in b3e909f0 ("test(file_tail): count each transmitted byte once on macOS"); production behaviour was intact (see below) |
| Windows: MinGW-w64 (select(), IOCP), MSVC (both backends) | Qualified | the Windows CI lanes and the local Windows and MSVC lanes |
| FreeBSD, OpenBSD, NetBSD | Best-effort | implementation basis only: the build selects the kqueue backend on every non-Linux POSIX host (`Makefile`), the POSIX platform files carry their peer-credential branches (`src/protocols/http/http_server_plat_posix.c`, `src/platform_posix.c`), and the allocator alignment table lists their C libraries (`mk/alloc_alignment.mk`). Nothing has been built or run on them. Their `TCP_NOPUSH` cork is unchanged (the Apple fix does not cover them). |
| Other BSDs (DragonFly BSD and others) | Unsupported | no platform-specific code; the allocator environment is not classified (the build asks for an explicit alignment) |
| Cosmopolitan (`cosmocc`) build target, run on a Linux host | Best-effort | builds, and passes the example end-to-end smoke tests, on a Linux runner; no unit-suite regression coverage (`Cosmopolitan (APE)`) |
| Cosmopolitan binary run on a macOS host | Best-effort | the same build target; no run on a macOS host. It still corks with `TCP_NOPUSH`: the Apple exclusion is decided at compile time, so the macOS file-tail fix does not reach it |
| Cosmopolitan binary run on a Windows host | Best-effort | the same build target; no run on a Windows host. A full anonymous pipe is reported writable there (a tracked known defect) |
| lwIP (BSD sockets, raw NO_SYS) | Qualified (bring-your-own) | `Integration (lwIP)` |
| UEFI EFI_TCP4 / EFI_UDP4 | Best-effort | strict PE cross-compile gates in CI; firmware execution under QEMU/OVMF is local only and not recorded for 4.0 |

Linux-host evidence for the Cosmopolitan build target does not qualify macOS or Windows hosts.

## Qualification items explained

- **macOS archive build failure: EXPLAINED and FIXED (a test-fixture defect).** The push run of
  271234e5 (50493487103) failed `Archive build (macOS (kqueue))` at
  `file_tail.large_body_on_a_reused_connection` (`tests/protocols/http/test_http_file_tail.c:422`,
  "holds 3, missed 1"). The test's macOS bytes-in-flight formula used `tcpi_txbytes`, which counts
  retransmitted bytes again, so a single loopback retransmit left a hold waiting out its full 2 s.
  In instrumented runs every miss had exactly one retransmitted segment, about 0.3 to 0.7 percent of
  macOS kqueue and poll runs missed before the fix, and Linux is unaffected. Fixed in
  b3e909f0 ("test(file_tail): count each transmitted byte once on macOS"), which counts each transmitted byte once and makes a miss print
  its retransmit counters. The library's behaviour was intact; no implementation change.

## Qualification limitations of the local record

- **macOS ASan toolchain hang (environment qualification limitation).** On macOS 26.6 the Apple
  Command Line Tools clang ASan runtime deadlocks in its own initialiser, before `main`
  (`AsanInitInternal`, `InitializeShadowMemory`, `get_dyld_hdr`, then a spin lock; no Keel code on
  the stack; the stack sample is kept with the local run's logs). The macOS ASan targets are
  therefore run on Linux (rtx) in the local record; hosted CI runs its own sanitizer lanes.
- **Freestanding DNS harness timeout on the Mac (cause unestablished).** `make
  freestanding-dns-harness` timed out on the Mac at 1800 s in an earlier record. No sample was
  taken, so it is not attributed to the ASan hang. It is an ASan target and runs on Linux (rtx),
  where it passes; it was not re-run on the Mac for the candidate.
- **Linux fuzz compiler path (accepted local adjustment).** On rtx, clang selects a GCC
  installation without `libstdc++.so`, so the canonical `make fuzz CC=clang` fails there (rc.2's
  `fuzz-canonical` lane); `make fuzz` passed with
  `CC="clang --gcc-install-dir=/usr/lib/gcc/x86_64-linux-gnu/13"`, and each target then ran 60 s.
  This is accepted as a local environment adjustment provided the canonical CI command (`make fuzz
  CC=clang`, job `Fuzz Testing`) passes in hosted CI on the signed candidate (maintainer decision,
  2026-12-22).
- **Hosted CI only.** Cosmopolitan, musl and i386 (no local host has the toolchain or a 32-bit C
  library; for rc.2 not even the i386 objects built locally), and h2spec, h2load and the curl and
  nghttpd interop (the tools are not on the local hosts). They passed for rc.1's implementation on
  b3e909f0 (PR #646), and for rc.2 on its signed head 3e4a8a64 (the `release/4.0.0-rc.2` push run
  51089814975 and pull request run 51089861337, every job success).

## Qualification items resolved

- **Sanitized io_uring test failure.** One CI failure of
  `http_split_request.max_header_size_below_the_read_buffer` under `Sanitized completion (io_uring)`
  is explained and fixed on main (30ac3309): the test's client thread creates and frees io_uring
  servers, the kernel's asynchronous teardown of a freed ring interrupts that thread with task_work,
  and a blocking `recv` with `SO_RCVTIMEO` then returned `EINTR`, which the test fixture misread as
  the server closing the connection. The test helpers now retry `EINTR` within one deadline. No
  library defect was involved; the kernel behaviour is documented in platform_support.md ("io_uring:
  EINTR on an application thread after a loop is freed").

## Not recorded here

- Hosted results on main: the record above is PR checks and local runs. The signed rc.2 candidate's
  own hosted runs, and main's since, are recorded in [rc_gate.md](rc_gate.md) (sections 5 and 7).

## For the candidate

The candidate's qualification is the full set above on its exact signed commit: every standing CI
lane and CodeQL green with zero non-success jobs (its `release/**` push and its pull request, not
merged before publication), the TLA+ full tier COMPLETE-PASS, the local lanes re-run on that tree,
and each platform's category stated. For 4.0.0-rc.2 the local lanes (on 34a85fde), the local full
tier and the categories are done; the hosted lanes (the i386 lane and the canonical fuzz build
included), CodeQL and the hosted full tier on the signed head remain.

Done on the signed rc.2 head 3e4a8a64 (recorded 2026-12-24): every standing CI lane green with zero
non-success jobs in its `release/**` push run (51089814975) and its pull request's run (51089861337),
25 of 25 jobs each on attempt 2, the i386 lane and the canonical fuzz build included; CodeQL green on
both; the hosted TLA+ full tier passed (51089815059, 51089861316). Attempt 2 re-ran only the jobs
that did not pass on attempt 1: two macOS jobs that got no hosted runner, and the push run's
`Windows (IOCP)`, whose suite step reached its 15-minute limit with every suite passing so far.

For 4.0.0: the release differs from rc.2 only in version metadata and release documentation
([rc_gate.md](rc_gate.md), section 7). Its own hosted runs on the signed release commit are required
as for a candidate. When a hosted macOS job gets no runner, the maintainer decides whether a local
Mac run of that job's steps on the exact tree stands in, and the job is then recorded as missing,
not passed.
