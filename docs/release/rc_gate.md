# Keel 4.0 release-candidate readiness gate

The checklist a commit must satisfy before it is tagged `v4.0.0-rc.1` (and, re-run, each later
candidate and the final 4.0.0). The version policy is [version_policy.md](version_policy.md): the
first candidate requires every initial readiness gate below, and is published only once it already
satisfies release qualification. Every item is checked on the **exact signed candidate commit**, cut
from main, not on an earlier main.

Status values: **done** (evidence on main, with the commit); **in progress** (under way, with its state); **done on the candidate** (the
candidate's own preparation commits, or its local qualification: the runs on the tip of the
unsigned preparation branch `release/4.0.0-rc.1-prep`, cut from main b3e909f0, whose compiled
objects are identical to b3e909f0's but for the version string and number); **open** (still to do;
for the signed head, the tag and the publication, a separately authorized step). State recorded on
the 4.0.0-rc.1 candidate, 2026-12-21.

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
| [formal_coverage.md](formal_coverage.md) agrees with `verification/tla/coverage.tsv` and the TLA+ README's gap table on the candidate | done on the candidate: the per-model config counts now count live configs only (613; the 36 dropped tombstone rows were counted before), and the gap table's released-response hardening has its tested-properties row |
| `make check-tla-sync` and `make check-tla-manifest` pass; every modelled file changed since its recorded base has a correspondence note | done on the candidate (local, with `check-tla-sync-selftest` and `check-tla-selftest`); the candidate changes no modelled file |
| TLA+ full tier COMPLETE-PASS on the candidate (a dispatch of `tla.yml` with tier `full` on the candidate commit) | done on the candidate locally: 613 configs, COMPLETE-PASS (`tools/check_tla.sh --tier full --jobs 16`, Linux x86-64); open for the hosted run on the signed head (a `release/**` push runs it, or a dispatch) |
| Expected-failing configs for open production defects are distinct from mutation controls, and none is left expected-failing for a defect fixed since | done on the candidate: no live `MC_Defect_*` config remains; the 28 of `http1_reuse` are dropped tombstones in `coverage.tsv`, their defects fixed and checked by passing `MC_Main_*` configs, and `completion_retire` lists none open |

## 4. Downstream integration qualified

| Item | Status |
|------|--------|
| Hull's integration qualified against the final candidate, or an implementation-equivalent signed snapshot (API migration, execution hand-off, async lifecycle, streaming, allocator alignment, transport backends with mbedTLS, full Hull CI, independent review) | in progress on b3e909f0 (implementation-equivalent to the candidate): the adaptation is complete and independently reviewed, with no Keel contract defect reported; the three-host qualification and full Hull CI are pending |
| Every API defect Hull's integration reports fixed before 4.0.0 (a 4.x fix would be breaking) | open; none reported to date (Hull's request for a way to tell a Content-Encoding refusal apart from the field-limit refusal is not a contract defect and is recorded as a 4.1 candidate in [limitations_and_deferrals.md](limitations_and_deferrals.md)) |
| Hull told of contract changes since its snapshot (the watcher failure contract, the terminal send failure, the header limit, the access-log outcome signature, the idle close, the NULL refusals) | open |

## 5. Release engineering qualified

| Item | Status |
|------|--------|
| `release/**` push trigger for CI and CodeQL on main (tla.yml already has it) | done (32ad26e6) |
| main frozen to release-related corrections for the candidate qualification | open (at the cut; the maintainer's decision) |
| The signed candidate opened as a pull request (head on a `release/**` branch) and qualified by its CI without being merged; merge, tag and GitHub release together, once publication is authorized (`docs.yml` deploys on the merge) | open (decided 2026-12-21) |
| `VERSION` set to `4.0.0-rc.N`; `make version-sync`; `make check-version-drift` | done on the candidate: `4.0.0-rc.1`; `check-version-drift` passes |
| CHANGELOG: `[Unreleased]` promoted to `[4.0.0-rc.N]`; the released 3.6.x sections present with their advisory identifiers | done on the candidate: `[4.0.0-rc.1]`, with an empty `[Unreleased]` above it; 3.6.1 to 3.6.8 present, with their advisory identifiers (3.6.3 to 3.6.8 recorded in 48969a73) |
| Migration guide `docs/migrations/3.6-to-4.0.md`, required by `tools/release_verify.sh` | done (7fe83d67); on the candidate it cites the promoted `[4.0.0-rc.1]` section |
| Release notes for the candidate, including the accepted limitations | done on the candidate: [notes/4.0.0-rc.1.md](notes/4.0.0-rc.1.md) |
| Public API/ABI inventory ([api_abi_changes_3.6_to_4.0.md](api_abi_changes_3.6_to_4.0.md)) refreshed on the candidate | done on the candidate: no declaration changed since 65900914 but a comment in `http_server.h` and the version macros; the export counts re-measured (883 external: 337 public, 43 porting interfaces, 377 `kl_internal_`) |
| Qualification matrix ([qualification_matrix.md](qualification_matrix.md)) re-run on the candidate: every standing CI lane and CodeQL green with zero non-success jobs; the local lanes re-run; each platform's category stated | done on the candidate for the local lanes (macOS, Linux x86-64, Windows) and the platform categories; the hosted lanes are green on b3e909f0 (PR #646), which is implementation-equivalent; open for CI and CodeQL on the signed head with zero non-success jobs |
| `make rc-validate` and `make check-release-artifacts` pass on the candidate | done on the candidate (local; `rc-validate` on Linux x86-64, since its sanitizer step needs a working ASan runtime; `check-release-artifacts` on macOS and Linux) |
| The signature rule for 4.0, checked by `tools/release_reproduce.sh` over `v3.6.0..<candidate>`: (1) the candidate commit and its annotated tag are signed by the release key (full fingerprint `3D441DD7D59720F49CEC8E34F0F8DBD206844EC1`); (2) every non-merge commit in `v3.6.0..<candidate>` is signed by the release key, except the commits of the closed exception list `tools/data/release_signature_exceptions.tsv`: squash commits GitHub's web interface created and signed with its web-flow key, each accepted only with a valid web-flow signature and its basis checked locally (signed-head, tree-equal: the pull request's final head was signed by the release key and has the same tree; merge-tree: the signed head was squashed onto a newer parent, so the tree, the parent and the diff's patch-id must match the record; unsigned-at-merge, content-checked, maintainer-attested: documentation, site or README files only, attested by the maintainer's release-key signature on the commit that adds the list); the list is closed, and changes need a maintainer decision; (3) a GitHub web-flow merge commit (signed by GitHub's web-flow key, e.g. `B5690EEEBB952194`) is accepted only if each of its parents meets this same rule, recursively; any other merge commit, or a merge signed by any other key, fails; the tool also requires a web-flow merge's tree to be the clean `git merge-tree --write-tree` of its two parents (stricter than the rule). The tool reads the exception list from the verified commit (or HEAD when that commit predates it), never from a working-tree copy. The tag points at the literal SHA | resolved for `v3.6.0..b3e909f0` (the candidate's parent): 221 release-key non-merge commits, 0 merges, 30 listed exceptions (26 signed-head tree-equal, 1 merge-tree, 3 maintainer-attested), 0 failures (earlier, `--recheck-exceptions` re-verified all 30 from their pull request heads at 65900914). Open for the candidate's own commits (unsigned until the maintainer signs them) and its tag |
| The published archive is the CI artifact of the candidate's run; its checksum and its in-archive `VERSION` checked; the archive reproduced from the signed commit (`tools/release_reproduce.sh`) | done on the candidate for determinism: two builds from clean checkouts are byte-identical and equal `git archive` of the tip; open for the signed head (the archive is rebuilt from the signed commit, whose content is the same, and matched with that run's CI artifact) |
| `SECURITY.md` and [platform_support.md](../operations/platform_support.md) carry the 3.6.x maintenance policy of [version_policy.md](version_policy.md) | done (a679a650) |
| Version references outside `VERSION`: the site, the Doxygen `PROJECT_NUMBER`, the README's upgrade pointer | done on the candidate for the Doxygen `PROJECT_NUMBER` and the README's upgrade pointer; the site stays at v3.6.0 in the candidate: `deploy-site.yml` publishes `site/**` on a push to main and its links name the tag, so the site update is a documentation follow-up after the candidate's publication |

## 6. Exposure and promotion

| Item | Status |
|------|--------|
| At least 14 consecutive days of candidate exposure; a substantive implementation correction makes a new candidate and restarts it; a documentation-only correction that affects no executable behaviour or public contract does not | open |
| 4.0.0 differs from the final candidate only in version metadata and release documentation | open |
| Each candidate's publication is one step: the merge of its signed, CI-qualified pull request (which deploys the API documentation), its tag and its GitHub release | open (decided 2026-12-21) |

## Decisions recorded

The maintainer decided, on 2026-12-19: 3.6.x maintenance for 12 months after 4.0.0
([version_policy.md](version_policy.md)); candidates cut from main with main frozen during
qualification; at least 14 days of exposure; Hull qualification against the final candidate or an
implementation-equivalent signed snapshot; the platform categories; publication of the release
key's fingerprint; the internal-symbol rename; and the four release blockers above. An abandoned
HTTP/2 response stream is a documented limitation, not a release blocker
([limitations_and_deferrals.md](limitations_and_deferrals.md)); an optional response-production
deadline is recorded there as a 4.1 candidate.
