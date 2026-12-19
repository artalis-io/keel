# Keel 4.0 platform and backend qualification matrix

What runs where, and the last commit for which each lane's qualification is recorded. The support
levels and the evidence each lane stands on are defined in
[platform_support.md](../operations/platform_support.md); this page adds the release view: which lanes
a 4.0 candidate must pass, which are local, and which platforms are not qualified at all.

**State recorded:** the lane records below are of main 271234e5 (2026-12-19). These documents are based on main 65900914 (2026-12-20), which adds the header limit, the access-log outcome, the idle close, the NULL refusals and the `kl_internal_` rename; the lanes are not recorded for 65900914 here. A release candidate is qualified only by runs on its
own exact signed commit: every "last qualified" value below must be replaced by the candidate's
commit before it is tagged ([rc_gate.md](rc_gate.md)).

Legend for "last qualified":

- **PR checks**: the lane ran in the pull-request checks of the change that produced the commit, and
  the change merged with them passing. The hosted results on the merged commit itself (a push to
  main) are not recorded here.
- **local (PR tree)**: run by a maintainer on the exact tree of that change, before the merge.
- **not recorded**: no run on or near the recorded commit is on record.

## Standing CI lanes (`.github/workflows/ci.yml`, every pull request and push to main; `release/**` once the trigger lands)

| Lane (CI job) | Platform / backend | Last qualified |
|---------------|--------------------|----------------|
| `Linux (epoll)` | Linux x86-64, GCC, epoll | 271234e5 PR checks |
| `Linux (poll fallback)` | Linux, poll | 271234e5 PR checks |
| `Linux (no completion)` | Linux, `KEEL_NO_COMPLETION=1` | 271234e5 PR checks |
| `macOS (kqueue)` | macOS arm64, AppleClang, kqueue | 271234e5 PR checks |
| `Completion (poll)` | Ubuntu and macOS, pollcomp, plus sanitized roundtrips | 271234e5 PR checks |
| `Completion (io_uring)`, `Completion (io_uring) unit suite` | Linux, io_uring | 271234e5 PR checks |
| `Windows (MinGW, full core)` | Windows, MinGW-w64, select(); install gates | 271234e5 PR checks |
| `Windows (native MSVC, cl.exe)` | Windows, MSVC, both Windows backends, derived suite set | 271234e5 PR checks |
| `Windows (IOCP)` | Windows, MinGW-w64, IOCP | 271234e5 PR checks |
| `ASan + UBSan` | Linux, epoll | 271234e5 PR checks |
| `Linux 32-bit (i386, epoll, ASan + UBSan)` | Linux i386, plus fuzz corpus replay | 271234e5 PR checks |
| `Sanitized completion (pollcomp)` | Linux, pollcomp unit suites under ASan + UBSan | 271234e5 PR checks |
| `Sanitized completion (io_uring)` | Linux, io_uring unit suites under ASan + UBSan | 271234e5 PR checks (an earlier failure explained and fixed, see below) |
| `Fuzz Testing` | libFuzzer, seven targets | 271234e5 PR checks |
| `Static Analysis` | scan-build, cppcheck, every structural gate, freestanding and UEFI PE gates, public headers, install, installed consumer, version drift, W^X | 271234e5 PR checks |
| `Linux (musl/Alpine)` | musl | 271234e5 PR checks |
| `Cosmopolitan (APE)` | `cosmocc` build and the example end-to-end smoke tests on a Linux runner (no unit suites) | 271234e5 PR checks |
| `Integrations (mbedTLS + nghttp2)` | TLS and HTTP/2 adapters, h2spec, interop | 271234e5 PR checks |
| `Integration (lwIP)` | lwIP BSD sockets and raw NO_SYS (with ASan) | 271234e5 PR checks |
| `Release archive (verify + upload)`, `Archive build (Ubuntu (epoll))`, `Archive build (macOS (kqueue))`, `Archive build (Windows select)` | the deterministic archive, built and tested from its extract on each hosted OS | 271234e5 PR checks; the push run on 271234e5 (50493487103) failed `Archive build (macOS (kqueue))`: explained (a test-fixture defect) and fixed, see below |

Other workflows: `CodeQL` (every pull request and push to main, weekly), `TLA+ models`
(`tla.yml`: gates and the subset on every change, the full tier when the scope requires it, nightly,
on every `release/**` push and on dispatch), `soak.yml` (weekly), `benchmark.yml`, `scorecard.yml`.
The TLA+ full tier (every config, negative controls included) is recorded locally on the
271234e5 tree; the hosted full tier for the candidate runs by a dispatch of `tla.yml` (tier `full`) on the candidate commit, since candidates are cut from main.

## Local lanes (maintainer hosts, not standing CI)

| Lane | Host | Last qualified |
|------|------|----------------|
| macOS kqueue, poll, pollcomp; cppcheck; analyze; gates | macOS arm64 | 271234e5 local (PR tree) |
| Linux epoll, poll, pollcomp, io_uring, each also under ASan; `KEEL_NO_COMPLETION`; nghttp2 | Linux x86-64 | 271234e5 local (PR tree) |
| TLS adapters with real libraries: mbedTLS, OpenSSL 3.0 and 3.x, BoringSSL (ASan), LibreSSL (macOS) | Linux x86-64, macOS | 271234e5 local (PR tree) |
| Windows IOCP and select() | Windows | 271234e5 local (PR tree), with the known `unix_node_win` failures |
| TLA+ full tier | Linux | 271234e5 local (PR tree) |
| lwIP raw (and ASan), UEFI mock harness, freestanding harnesses | Linux | 0ce5fa18 local; not recorded since |
| aarch64 Linux (native) | Linux aarch64 hosts | not recorded for 4.0; not in CI and not listed in platform_support.md |
| UEFI execution under QEMU/OVMF (`integrations/platform/uefi/tests/run_dgram_*.sh`) | Linux | not recorded for 4.0 |
| MSVC (`make CC=cl`, `audit-msvc-exclusions`) | Windows | CI only; no local MSVC lane on record, and the opt-in exclusion audit has not been run |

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
| macOS arm64 (kqueue, poll, pollcomp) | Qualified | `macOS (kqueue)`, `Completion (poll)`, local lanes. The push run on 271234e5 failed `Archive build (macOS (kqueue))` at `file_tail.large_body_on_a_reused_connection`: explained (a test-fixture defect in retransmit accounting) and fixed in the readiness branch's commit "test(file_tail): count each transmitted byte once on macOS"; production behaviour was intact (see below) |
| Windows: MinGW-w64 (select(), IOCP), MSVC (both backends) | Qualified | the Windows CI lanes (MSVC by CI only; no local MSVC lane) |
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
  the readiness branch's commit "test(file_tail): count each transmitted byte once on macOS", which counts each transmitted byte once and makes a miss print
  its retransmit counters. The library's behaviour was intact; no implementation change.

## Qualification limitations of the local record

- **macOS ASan toolchain hang (environment qualification limitation).** On macOS 26.6 the Apple
  Command Line Tools clang ASan runtime deadlocks in its own initialiser, before `main`
  (`AsanInitInternal`, `InitializeShadowMemory`, `get_dyld_hdr`, then a spin lock; no Keel code on
  the stack; the stack sample is kept with the local run's logs). The macOS ASan targets are
  therefore run on Linux (rtx) in the local record; hosted CI runs its own sanitizer lanes.
- **Freestanding DNS harness timeout on the Mac (cause unestablished).** `make
  freestanding-dns-harness` timed out on the Mac at 1800 s. No sample was taken, so it is not
  attributed to the ASan hang. It passed on Linux (rtx).
- **Linux fuzz compiler path (accepted local adjustment).** On rtx, clang selects a GCC
  installation without `libstdc++.so`; `make fuzz` passed there with
  `CC="clang --gcc-install-dir=/usr/lib/gcc/x86_64-linux-gnu/13"`. This is accepted as a local
  environment adjustment provided the canonical CI command (`make fuzz CC=clang`, job
  `Fuzz Testing`) passes in hosted CI.
- **Hosted CI only.** Windows (MinGW select() and IOCP), MSVC, Cosmopolitan, musl, i386, the TLS
  adapters, HTTP/2 (nghttp2), compression (miniz) and lwIP are not run in the local record; they
  require hosted CI qualification on the final signed head.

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

- Hosted results on main: the record above is PR checks and local runs; the push runs on main and
  the candidate's own runs are not recorded here.

## For the candidate

The candidate's qualification is the full set above on its exact signed commit: every standing CI
lane and CodeQL green with zero non-success jobs (its push to main), the TLA+ full tier
COMPLETE-PASS, the local lanes re-run on that tree, and each platform's category stated.
