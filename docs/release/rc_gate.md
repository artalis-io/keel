# Keel 4.0 release-candidate readiness gate

The checklist a commit must satisfy before it is tagged `v4.0.0-rc.1` (and, re-run, each later
candidate and the final 4.0.0). The version policy is [version_policy.md](version_policy.md): the
first candidate requires every initial readiness gate below, and is published only once it already
satisfies release qualification. Every item is checked on the **exact signed candidate commit**, cut
from main, not on an earlier main.

Status values: **done** (evidence on main), **in progress** (decided; on its own branch under
review), **open** (to do at or before the cut). State recorded at main 65900914 (2026-12-20).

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
| [formal_coverage.md](formal_coverage.md) agrees with `verification/tla/coverage.tsv` and the TLA+ README's gap table on the candidate | open (re-check at the cut) |
| `make check-tla-sync` and `make check-tla-manifest` pass; every modelled file changed since its recorded base has a correspondence note | open (re-check at the cut) |
| TLA+ full tier COMPLETE-PASS on the candidate (a dispatch of `tla.yml` with tier `full` on the candidate commit) | open |
| Expected-failing configs for open production defects are distinct from mutation controls, and none is left expected-failing for a defect fixed since | open (re-check at the cut) |

## 4. Downstream integration qualified

| Item | Status |
|------|--------|
| Hull's integration qualified against the final candidate, or an implementation-equivalent signed snapshot (API migration, execution hand-off, async lifecycle, streaming, allocator alignment, transport backends with mbedTLS, full Hull CI, independent review) | open |
| Every API defect Hull's integration reports fixed before 4.0.0 (a 4.x fix would be breaking) | open |
| Hull told of contract changes since its snapshot (the watcher failure contract, the terminal send failure, the header limit, the access-log outcome signature, the idle close, the NULL refusals) | open |

## 5. Release engineering qualified

| Item | Status |
|------|--------|
| `release/**` push trigger for CI and CodeQL on main (tla.yml already has it) | open (branch prepared) |
| main frozen to release-related corrections for the candidate qualification | open (at the cut) |
| `VERSION` set to `4.0.0-rc.N`; `make version-sync`; `make check-version-drift` | open |
| CHANGELOG: `[Unreleased]` promoted to `[4.0.0-rc.N]`; the released 3.6.x sections present with their advisory identifiers | open (3.6.3 to 3.6.8 prepared) |
| Migration guide `docs/migrations/3.6-to-4.0.md`, required by `tools/release_verify.sh` | open (branch prepared) |
| Release notes for the candidate, including the accepted limitations | open |
| Public API/ABI inventory ([api_abi_changes_3.6_to_4.0.md](api_abi_changes_3.6_to_4.0.md)) refreshed on the candidate | open |
| Qualification matrix ([qualification_matrix.md](qualification_matrix.md)) re-run on the candidate: every standing CI lane and CodeQL green with zero non-success jobs; the local lanes re-run; each platform's category stated | open |
| `make rc-validate` and `make check-release-artifacts` pass on the candidate | open |
| The signature rule for 4.0, checked by `tools/release_reproduce.sh` over `v3.6.0..<candidate>`: (1) the candidate commit and its annotated tag are signed by the release key (full fingerprint `3D441DD7D59720F49CEC8E34F0F8DBD206844EC1`); (2) every non-merge commit in `v3.6.0..<candidate>` is signed by the release key, except the commits of the closed exception list `tools/data/release_signature_exceptions.tsv`: squash commits GitHub's web interface created and signed with its web-flow key, each accepted only with a valid web-flow signature and its basis checked locally (signed-head, tree-equal: the pull request's final head was signed by the release key and has the same tree; merge-tree: the signed head was squashed onto a newer parent, so the tree, the parent and the diff's patch-id must match the record; unsigned-at-merge, content-checked, maintainer-attested: documentation, site or README files only, attested by the maintainer's release-key signature on the commit that adds the list); the list is closed, and changes need a maintainer decision; (3) a GitHub web-flow merge commit (signed by GitHub's web-flow key, e.g. `B5690EEEBB952194`) is accepted only if each of its parents meets this same rule, recursively; any other merge commit, or a merge signed by any other key, fails; the tool also requires a web-flow merge's tree to be the clean `git merge-tree --write-tree` of its two parents (stricter than the rule). The tool reads the exception list from the verified commit (or HEAD when that commit predates it), never from a working-tree copy. The tag points at the literal SHA | resolved for `v3.6.0..65900914`: 214 release-key non-merge commits, 0 merges, 30 listed exceptions (26 signed-head tree-equal, 1 merge-tree, 3 maintainer-attested), 0 failures; `--recheck-exceptions` re-verified all 30 from their pull request heads. Open for the candidate itself (its signature and tag) |
| The published archive is the CI artifact of the candidate's run; its checksum and its in-archive `VERSION` checked; the archive reproduced from the signed commit (`tools/release_reproduce.sh`) | open |
| `SECURITY.md` and [platform_support.md](../operations/platform_support.md) carry the 3.6.x maintenance policy of [version_policy.md](version_policy.md) | done on this branch |
| Version references outside `VERSION`: the site, the Doxygen `PROJECT_NUMBER`, the README's upgrade pointer | open |

## 6. Exposure and promotion

| Item | Status |
|------|--------|
| At least 14 consecutive days of candidate exposure; a substantive implementation correction makes a new candidate and restarts it; a documentation-only correction that affects no executable behaviour or public contract does not | open |
| 4.0.0 differs from the final candidate only in version metadata and release documentation | open |

## Decisions recorded

The maintainer decided, on 2026-12-19: 3.6.x maintenance for 12 months after 4.0.0
([version_policy.md](version_policy.md)); candidates cut from main with main frozen during
qualification; at least 14 days of exposure; Hull qualification against the final candidate or an
implementation-equivalent signed snapshot; the platform categories; publication of the release
key's fingerprint; the internal-symbol rename; and the four release blockers above. An abandoned
HTTP/2 response stream is a documented limitation, not a release blocker
([limitations_and_deferrals.md](limitations_and_deferrals.md)); an optional response-production
deadline is recorded there as a 4.1 candidate.
