# Keel 4.0 release-candidate readiness gate

The checklist a commit must satisfy before it is tagged as a 4.0 candidate, `v4.0.0-rc.N` (re-run
for each candidate and for the final 4.0.0). The version policy is [version_policy.md](version_policy.md): the
first candidate requires every initial readiness gate below, and is published only once it already
satisfies release qualification. Every item is checked on the **exact signed candidate commit**, cut
from main, not on an earlier main.

Status values: **done** (evidence on main, with the commit); **in progress** (under way, with its
state); **done on the candidate** (the candidate's own commits: its corrections and its preparation
commits, or its local qualification: the runs on 34a85fde, the head of the rc.2 corrections, tree
c8a060fb, from which the unsigned preparation branch `release/4.0.0-rc.2-prep` changes only version
metadata and release documentation, so its compiled objects are 34a85fde's but for the version
string: on macOS 85 of the 86 library objects are byte-identical, `version.o` the exception);
**open** (still to do; for the signed head, the tag and the publication, a separately authorized
step). State recorded on the 4.0.0-rc.2 candidate, 2026-12-22, and updated after its publication on
2026-12-24: the hosted results on the signed head, Hull's qualification, the advisory, and the
documentation corrections on main since rc.2 (section 7).

History: 4.0.0-rc.1 was published on 2026-12-21 (tag `v4.0.0-rc.1`, f9d1598b, the head of main).
The C and architecture audits of rc.1 found the corrections of section 1b. They are substantive
implementation corrections, so they make a new candidate, 4.0.0-rc.2, and restart the exposure
(section 6). The rc.2 corrections are not on main: they land with the candidate's pull request.

How the candidate lands (maintainer decision, 2026-12-21): it is signed, pushed and qualified by
its full CI as a pull request **without being merged**. When publication is authorized, the merge to
main, the tag and the GitHub release happen together as one step, because the merge itself
publishes: `docs.yml` deploys the API documentation (Doxygen, with the README) to GitHub Pages on a
push to main that changes `include/keel/*.h`, `Doxyfile` or `README.md`, as the candidate does. The
merge keeps the signed commits (a fast-forward or a merge commit, never a squash or rebase), so the
tag names the commit whose CI was checked ([releasing.md](../operations/releasing.md), "Where it sits
in the publication sequence").

Signing rewrites the candidate's commits, not their trees: the local qualification carries to the
signed commits when their trees equal the preparation branch's, and the hosted lanes, the tag and
the published archive are checked on the signed head itself.

## 1. Major lifecycle corrections integrated

| Item | Status |
|------|--------|
| Async suspension identity (tokens), frame authority and the execution hand-off annotation | done |
| Response commitment, header ownership, one body per response, a failed begin | done |
| `max_body_size` on every route, the post-answer discard cap, the sealed routing table | done |
| Allocator alignment and the realloc contract | done |
| Deferred dispatch (one drive of held input per iteration) | done |
| Watcher add/mod failure contract and lifecycle | done |
| Terminal send failure over TLS and plaintext; the `KlTls.write` latch | done |
| Server teardown ends WebSocket and HTTP/2 sessions before the loop is freed | done |
| Sanitized io_uring test failure: explained (a test fixture misread `EINTR` from io_uring ring teardown) and fixed (30ac3309) | done |

## 1b. Corrections from the audits of 4.0.0-rc.1

Each correction is its own commit (or pair), with its own regression tests and an independent review
(ACCEPT WITH NITS, the nits applied). The model-sync re-records for them are 0cb64f7c; the CHANGELOG
and the limitations register, 34a85fde. Three further findings (the async WebSocket and HTTP/2
client timeouts, the native-descriptor capability domain, send progress on lwIP raw and IOCP) are
accepted for 4.0.x in [limitations_and_deferrals.md](limitations_and_deferrals.md) ("Found by the
audits of 4.0.0-rc.1").

| Item | Status |
|------|--------|
| A1 (Security): a request whose `Transfer-Encoding` does not end in `chunked`, or has no coding, is refused and closed; HTTP/1.0 with `Transfer-Encoding` not kept alive; a refused head is answered 400 | done on the candidate (150f8a99, d82211ba); its security advisory is open (section 6) |
| A2 (Security): the mbedTLS adapter's `KlPeerCert.verified` is 1 only when verification ran and passed | done on the candidate (68b533a5) |
| A3: the async HTTP client's read budget per receive callback; at most `KL_HTTP_CLIENT_MAX_INTERIM_RESPONSES` (16) interim responses | done on the candidate (b00942ac, b2099cd8) |
| A4: a `KlStream` close begun from the read callback detaches after the callback returns | done on the candidate (d0fdd190) |
| A5: one end-of-input encoding for `KL_COMP_READ` on every completion backend; `comp_conn` models it (`FinKeepsOutput`) | done on the candidate (1bc8bf5d; model 485a8e06) |
| A6: WebSocket auto-ping: an interval behind queued output is answered only by that output moving | done on the candidate (f700e73d) |
| A7: a partial PROXY header is taken off the socket on readiness loops | done on the candidate (446052c4) |

## 2. Release blockers (decided)

| Item | Status |
|------|--------|
| HTTP/2 response header limit: no silent drop; `KL_HTTP_RESPONSE_MAX_HEADERS` (64) application fields on HTTP/1.x and HTTP/2 | done (90395c8e, with c869bf14, 10a9f683, 17157992) |
| Idle keep-alive connection closes quietly, without an unsolicited 408 | done (b7500ef8, with 9f71f935, 5c1a38b0, f993d18f, e3669efc) |
| NULL out-pointers in `kl_http_response_begin_stream` and `kl_http_response_end_stream(NULL)` refused before any change | done (5c978996) |
| Access-log outcome: `KlHttpAccessLogFn` takes a `KlHttpAccessOutcome` (COMPLETED / FAILED), a signature change | done (20ed8514, with 4eb8c8ca, eff5acc4, 3cc00a7b) |
| Library-internal external symbols renamed from the public `kl_` prefix to `kl_internal_`; porting interfaces inventoried ([api_abi_changes_3.6_to_4.0.md](api_abi_changes_3.6_to_4.0.md)) | done (65900914, with 52094896) |

With all of these landed (65900914), **the 4.0 implementation scope is frozen**: a later finding is
judged against the release-blocker criteria, and one that does not meet them is scheduled for 4.0.x
or 4.1.

Platform categories are not release blockers: each platform is stated Qualified, Best-effort or
Unsupported in [qualification_matrix.md](qualification_matrix.md).

## 3. Formal inventory reconciled

| Item | Status |
|------|--------|
| [formal_coverage.md](formal_coverage.md) agrees with `verification/tla/coverage.tsv` and the TLA+ README's gap table on the candidate | done on the candidate: 616 live configs (521 in the subset, 434 non-ok), `comp_conn` 43 with A5's `FinKeepsOutput` (two controls, one witness); the gap table's new row (a head refused at READING on the completion driver, by abstraction only) is placed in formal_coverage.md |
| `make check-tla-sync` and `make check-tla-manifest` pass; every modelled file changed since its recorded base has a correspondence note | done on the candidate (local on macOS and Linux x86-64, with `check-tla-sync-selftest`, and `check-tla-selftest` on Linux); the corrections' modelled-file changes carry their correspondence notes (re-records 0cb64f7c) |
| TLA+ full tier COMPLETE-PASS on the candidate (a dispatch of `tla.yml` with tier `full` on the candidate commit) | done on the candidate locally: 616 of 616 configs, COMPLETE-PASS, run on 2c5a9e40, whose specifications and configs are byte-identical to 34a85fde's (`git diff 2c5a9e40 34a85fde -- verification/tla` changes no `.tla` or `.cfg` file, only the README's gap table and two `model-sync.txt` records); hosted on the signed head 3e4a8a64: the full tier passed in the `release/4.0.0-rc.2` push run 51089815059 and the pull request's 51089861316, and again on main (push 51164383819, scheduled 51291185892) |
| Expected-failing configs for open production defects are distinct from mutation controls, and none is left expected-failing for a defect fixed since | done on the candidate: no live `MC_Defect_*` config remains; the 28 of `http1_reuse` are dropped tombstones in `coverage.tsv`, their defects fixed and checked by passing `MC_Main_*` configs, and `completion_retire` lists none open |

## 4. Downstream integration qualified

| Item | Status |
|------|--------|
| Hull's integration qualified against the final candidate, or an implementation-equivalent signed snapshot (API migration, execution hand-off, async lifecycle, streaming, allocator alignment, transport backends with mbedTLS, full Hull CI, independent review) | done on rc.2 (reported 2026-12-24): Hull qualified its integration against the signed tag `v4.0.0-rc.2` (3e4a8a64): snapshot, signature chain and archive verified; no Hull source change needed; three hosts (macOS arm64, Linux x86-64, Linux aarch64) with no regression from rc.2; full Hull CI on its final pin passed; an independent review found nothing to change. Hull's rc.1 results stay as history (its rc.1 qualification did not complete: the adaptation was complete and independently reviewed, the three-host qualification and full Hull CI were not finished) |
| Every API defect Hull's integration reports fixed before 4.0.0 (a 4.x fix would be breaking) | done for rc.2: no API defect reported. Hull reported two header comments that did not describe rc.2's behaviour (`KlPeerCert` in `tls.h`; the `KlStream` read calls in `stream.h`); both are corrected as documentation (section 7). (Hull's request for a way to tell a Content-Encoding refusal apart from the field-limit refusal is not a contract defect and is recorded as a 4.1 candidate in [limitations_and_deferrals.md](limitations_and_deferrals.md)) |
| Hull told of contract changes since its snapshot (the watcher failure contract, the terminal send failure, the header limit, the access-log outcome signature, the idle close, the NULL refusals; and rc.2's: the Transfer-Encoding refusal and the 400, the mbedTLS `verified` flag, the interim-response cap, the `KlStream` read-callback close, the completion end-of-input encoding, the WebSocket auto-ping rule) | done (the rc.2 notice to Hull, 2026-12-22, which withdrew the rc.1 notice) |

## 5. Release engineering qualified

| Item | Status |
|------|--------|
| `release/**` push trigger for CI and CodeQL on main (tla.yml already has it) | done (32ad26e6) |
| main frozen to release-related corrections for the candidate qualification | open (at the cut; the maintainer's decision) |
| The signed candidate opened as a pull request (head on a `release/**` branch) and qualified by its CI without being merged; merge, tag and GitHub release together, once publication is authorized (`docs.yml` deploys on the merge) | done for rc.2: pull request #648, head `release/4.0.0-rc.2`, qualified by its CI; merged by fast-forward with the tag and the GitHub release on 2026-12-22 |
| `VERSION` set to `4.0.0-rc.N`; `make version-sync`; `make check-version-drift` | done on the candidate: `4.0.0-rc.2`; `check-version-drift` passes |
| CHANGELOG: `[Unreleased]` promoted to `[4.0.0-rc.N]`; the released 3.6.x sections present with their advisory identifiers | done on the candidate: `[4.0.0-rc.2]`, with an empty `[Unreleased]` above it and `[4.0.0-rc.1]` unchanged below; 3.6.1 to 3.6.8 present, with their advisory identifiers (3.6.3 to 3.6.8 recorded in 48969a73); A1's entry cites no advisory, which is not yet published |
| Migration guide `docs/migrations/3.6-to-4.0.md`, required by `tools/release_verify.sh` | done (7fe83d67); on the candidate it cites the `[4.0.0-rc.1]` section and the behaviour changes of `[4.0.0-rc.2]` |
| Release notes for the candidate, including the accepted limitations | done on the candidate: [notes/4.0.0-rc.2.md](notes/4.0.0-rc.2.md), with "Changes since rc.1" |
| Public API/ABI inventory ([api_abi_changes_3.6_to_4.0.md](api_abi_changes_3.6_to_4.0.md)) refreshed on the candidate | done on the candidate: since rc.1, one macro added (`KL_HTTP_CLIENT_MAX_INTERIM_RESPONSES`), one internal field in the opt-in `KlStream` layout (`stream_detail.h`), comments in `http_server.h`, `stream.h` and `websocket_server.h`, and the version macros; no prototype changed; the exported symbol set of the default macOS build is identical to rc.1's (883 external: 337 public, 43 porting interfaces, 377 `kl_internal_`) |
| Qualification matrix ([qualification_matrix.md](qualification_matrix.md)) re-run on the candidate: every standing CI lane and CodeQL green with zero non-success jobs; the local lanes re-run; each platform's category stated | done on the candidate for the local lanes (macOS, Linux x86-64, Windows) and the platform categories; open for every hosted lane and CodeQL on the signed head with zero non-success jobs, including the i386 lane and the canonical fuzz build, which the local Linux host could not run (maintainer decision, 2026-12-22: both are required from hosted CI on the signed candidate). Hosted, done on the signed head 3e4a8a64: the `release/4.0.0-rc.2` push run 51089814975 and the pull request's run 51089861337, 25 of 25 jobs success each on attempt 2 (the i386 lane and `Fuzz Testing` included), and CodeQL (51089815031, 51089861070). On attempt 1 the push run's `Windows (IOCP)` suite step reached its 15-minute limit with every suite passing so far, and one macOS job of each run (`Completion (poll) (macos-latest)`, `Archive build (macOS (kqueue))`) got no hosted runner; only those jobs were re-run |
| `make rc-validate` and `make check-release-artifacts` pass on the candidate | done on the candidate (local on 34a85fde; `rc-validate` on Linux x86-64, since its sanitizer step needs a working ASan runtime; `check-release-artifacts` on macOS and Linux) |
| The signature rule for 4.0, checked by `tools/release_reproduce.sh` over `v3.6.0..<candidate>`: (1) the candidate commit and its annotated tag are signed by the release key (full fingerprint `3D441DD7D59720F49CEC8E34F0F8DBD206844EC1`); (2) every non-merge commit in `v3.6.0..<candidate>` is signed by the release key, except the commits of the closed exception list `tools/data/release_signature_exceptions.tsv`: squash commits GitHub's web interface created and signed with its web-flow key, each accepted only with a valid web-flow signature and its basis checked locally (signed-head, tree-equal: the pull request's final head was signed by the release key and has the same tree; merge-tree: the signed head was squashed onto a newer parent, so the tree, the parent and the diff's patch-id must match the record; unsigned-at-merge, content-checked, maintainer-attested: documentation, site or README files only, attested by the maintainer's release-key signature on the commit that adds the list); the list is closed, and changes need a maintainer decision; (3) a GitHub web-flow merge commit (signed by GitHub's web-flow key, e.g. `B5690EEEBB952194`) is accepted only if each of its parents meets this same rule, recursively; any other merge commit, or a merge signed by any other key, fails; the tool also requires a web-flow merge's tree to be the clean `git merge-tree --write-tree` of its two parents (stricter than the rule). The tool reads the exception list from the verified commit (or HEAD when that commit predates it), never from a working-tree copy. The tag points at the literal SHA resolved for rc.1 (`v3.6.0..b3e909f0` recorded at its preparation: 221 release-key non-merge commits, 0 merges, 30 listed exceptions, 0 failures; the published tag `v4.0.0-rc.1` and f9d1598b are signed by the release key). Done for rc.2: the chain `v3.6.0..3e4a8a64` has 246 release-key commits, 30 listed exceptions and 0 failures; the annotated tag `v4.0.0-rc.2` (58a536e2) and 3e4a8a64 are signed by the release key, checked again from a fresh clone after publication |
| The published archive is the CI artifact of the candidate's run; its checksum and its in-archive `VERSION` checked; the archive reproduced from the signed commit (`tools/release_reproduce.sh`) | done on the candidate for determinism (`check-release-artifacts` on 34a85fde, macOS and Linux); done for rc.2: `keel-4.0.0-rc.2.tar.gz`, SHA-256 `3c008660989e81109865c6f23b4d870f1ab569afe97ed19fc5c8552c18cac76e`, is the CI artifact of run 51089814975 and is reproduced from the signed commit |
| `SECURITY.md` and [platform_support.md](../operations/platform_support.md) carry the 3.6.x maintenance policy of [version_policy.md](version_policy.md) | done (a679a650) |
| Version references outside `VERSION`: the site, the Doxygen `PROJECT_NUMBER`, the README's upgrade pointer | done on the candidate for the Doxygen `PROJECT_NUMBER` and the README's upgrade pointer; the site stays at v3.6.0 in the candidate: `deploy-site.yml` publishes `site/**` on a push to main and its links name the tag, so the site update is a documentation follow-up after the candidate's publication |

## 6. Exposure and promotion

| Item | Status |
|------|--------|
| At least 14 consecutive days of candidate exposure; a substantive implementation correction makes a new candidate and restarts it; a documentation-only correction that affects no executable behaviour or public contract does not | running: rc.2 was published on 2026-12-22 at 20:40:09 UTC, so 4.0.0 is no earlier than 2027-01-05 at 20:40 UTC. The corrections on main since rc.2 are documentation only and do not restart it (section 7) |
| The A1 security advisory (request smuggling through a Transfer-Encoding that does not end in `chunked`; every release before rc.2 affected) | done: published on 2026-12-22 as GHSA-2fjc-hjgx-9hfj (CVSS 3.1 4.8, CWE-444), with the 3.6.x correction released as 3.6.9; a CVE identifier is requested and not yet assigned. rc.2's CHANGELOG and release notes, published before it, say an advisory will follow; the 4.0.0 CHANGELOG and release notes are to cite it |
| 4.0.0 differs from the final candidate only in version metadata and release documentation | open; the changes on main since rc.2 are documentation, comments and CI step limits, with every compiled object byte-identical to rc.2's (section 7) |
| Each candidate's publication is one step: the merge of its signed, CI-qualified pull request (which deploys the API documentation), its tag and its GitHub release | done for rc.2 (2026-12-22); open for 4.0.0 (decided 2026-12-21) |

## 7. Changes on main since 4.0.0-rc.2

Each is documentation, comments or CI configuration. None changes executable behaviour or a public
contract (it makes the documented contract match rc.2's behaviour), so none restarts the exposure,
and for section 6 each counts as release documentation (maintainer decision, 2026-12-24). On
macOS every compiled first-party object is byte-identical to rc.2's: the default build and
`BACKEND=pollcomp` (86 of 86 each), and the mbedTLS and OpenSSL adapters.

| Change | Where | Status |
|--------|-------|--------|
| Header and contract comments: `KlHttpServerConfig.sockets` on completion loops, the synchronous client's provider, `kl_event_mod`, the mbedTLS 3.6.1 minimum, streaming on completion loops | pull request #649 (main 3c14c97e) | done; the CHANGELOG's `[Unreleased]` lists them |
| The roadmap's follow-ups from the 4.0 release review (R1 to R14, not a commitment) and the register's note on pipelined requests | pull request #649 | done |
| CI step limits from measured hosted runtimes: the IOCP suite 15 to 25 minutes, the TLA+ subset 55 to 90 | pull request #649 | done |
| Model-sync re-records for two modelled headers changed in comments only (`completion_retire`, `watcher_lifecycle`), each with its correspondence note; no specification changed | pull request #649 | done |
| `KlPeerCert` (`tls.h`) and the `KlStream` read calls (`stream.h`), the two comments Hull's qualification reported | pull request #650 (main e491550f) | done |
| This update of the readiness records, and the CHANGELOG entries above | pull request (to follow) | open |

Hosted CI on main 3c14c97e (pull request #649 and the push to main) passed every job that ran;
`macOS (kqueue)` and `Completion (poll) (macos-latest)` got no hosted runner on three attempts and are
recorded as missing, not passed. Their steps were run on a local Mac on the exact tree and passed,
and the hosted `Archive build (macOS (kqueue))` passed. On main 3e4a8a64, the push run 51164383855's
`Windows (IOCP)` suite step reached the old 15-minute limit with every suite passing so far, which
the step-limit change above addresses.
Pull request #650's CI (run 51685632295) passed every job, both macOS lanes included.

## Decisions recorded

The maintainer decided, on 2026-12-24: the changes on main since rc.2 (section 7) are documentation
with no executable change. They do not restart the exposure and count as release documentation for
the final release.

The maintainer decided, on 2026-12-23: for pull request #649, the two macOS jobs that got no hosted
runner are replaced by a local Mac run of their steps on the exact tree, and recorded as missing.

The maintainer decided, on 2026-12-22: the i386 lane and the canonical fuzz build (`make fuzz
CC=clang`), which failed on the local Linux host for host reasons (no 32-bit multilib; clang cannot
link libstdc++ there), are required from hosted CI on the signed rc.2 candidate.

The maintainer decided, on 2026-12-19: 3.6.x maintenance for 12 months after 4.0.0
([version_policy.md](version_policy.md)); candidates cut from main with main frozen during
qualification; at least 14 days of exposure; Hull qualification against the final candidate or an
implementation-equivalent signed snapshot; the platform categories; publication of the release
key's fingerprint; the internal-symbol rename; and the four release blockers above. An abandoned
HTTP/2 response stream is a documented limitation, not a release blocker
([limitations_and_deferrals.md](limitations_and_deferrals.md)); an optional response-production
deadline is recorded there as a 4.1 candidate.
