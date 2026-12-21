# Building and verifying Keel release artifacts

This describes how Keel's release artifacts are built and verified. It covers the deterministic source
archive and its checks only; signing, tagging, uploading, and creating a GitHub release are a separate,
explicitly authorized publication step (not part of this mechanism).

## What a release bundle is

Keel ships source-first: a deterministic source archive plus a SHA-256 checksum manifest and the
in-tree SBOM. No portable prebuilt static library is produced or claimed; consumers build and statically
link `libkeel.a` on their platform (see `docs/operations/platform_support.md`). Bring-your-own
dependencies (TLS, HTTP/2, compression backends) stay unvendored; only tracked material already required
to build and test Keel is archived.

## Commands

```
make release                          # build dist/keel-<VERSION>.tar.gz + dist/keel-<VERSION>.sha256
make check-release-artifacts          # untagged: build, verify determinism, extract, build/test/install
                                      #   from the extracted tree, C and C++ consumers, canaries
make check-release-artifacts-strict   # additionally require the Git tag v<VERSION> to point at HEAD
```

The archive is named from the single-source root `VERSION` file (for example `keel-2.9.0.tar.gz`).
`make release` writes to `dist/`, which is gitignored; generated archives are never committed.

## Determinism

Two builds from the same clean commit are byte-identical. The archive is `git archive` (tracked files
only, in stable tree order, with git mode bits, uid/gid 0, and file mtimes derived from the commit, not
wall-clock) piped through `gzip -n` (no name or timestamp in the gzip header). Because only tracked
files are archived, `.git`, untracked files, build output, editor state, local configuration, and the
`dist/` output directory are all excluded automatically.

## What the verification proves

`check-release-artifacts` runs the whole chain and fails closed on any mismatch:

1. refuses a dirty tracked tree and a malformed or drifted `VERSION`;
2. builds the artifacts twice in isolated temp dirs and compares the archives and SHA-256 hashes;
3. extracts into a clean temp dir;
4. confirms the extracted file set equals the tracked release manifest and the required files/dirs are
   present (VERSION, `include/keel/version.h`, `keel.pc.in`, `sbom.cdx.json`, LICENSE, CHANGELOG,
   the migration guide, Makefile, tooling, and the `include`/`src`/`integrations`/`examples`/`tests`
   trees);
5. proves agreement among VERSION, the archived `version.h`, the SBOM component version and purl, the
   archive name, and the checksum manifest;
6. builds and tests from the extracted tree with no reference to the original repo, and checks the
   compiled `kl_version()`;
7. performs a staged install and out-of-tree C and C++ compile-link-run consumers (pkg-config when
   available, else direct include/lib flags);
8. rejects any source-tree, absolute build-path, DESTDIR, or vendor-path leakage in the installed
   metadata;
9. validates the SBOM as JSON and the presence of the license and release documents;
10. self-canaries: a version disagreement, a missing or unexpected archive file, nondeterministic gzip,
    and checksum corruption are each proven to be detected.

## Untagged vs strict mode

- Untagged (`--verify` / `make check-release-artifacts`) verifies the artifacts for any clean commit;
  used during development and release preparation.
- Strict (`--strict` / `make check-release-artifacts-strict`) additionally requires the Git tag
  `v<VERSION>` to exist and point at HEAD; used at the actual release commit.

## Release-candidate validation in CI

The `rc-validate` make target runs the readiness gates locally in a fail-fast order: version-drift, the
workflow + documentation/text checks, the public-surface + install gates, the deterministic
release-artifact verification, a release build, the full test suite, and the sanitizer suite.

In standing CI, a dedicated read-only `Release archive (verify + upload)` job (Ubuntu, pkg-config
required) runs `make check-release-artifacts RELEASE_REQUIRE_PKGCONFIG=1`, builds the archive, and
uploads the tarball + checksum as short-lived workflow artifacts (validation output, not a release
asset; named with the version and the audited commit). Downstream `Archive build` jobs on Ubuntu
(epoll), macOS (kqueue), and Windows (Windows select()) download that archive, verify its checksum, extract it,
and build/test from the extracted tree. The workflow keeps read-only permissions, uses no release/upload
API, needs no secrets, and keeps a short artifact retention. The `check-workflows` gate lints the
workflow YAML (and actionlint when installed) locally so a malformed workflow edit is caught before push.

## Release-candidate acceptance criteria

A release candidate is accepted for promotion to a final release only when ALL of the following hold:

- The full CI matrix and CodeQL are green on the RC commit.
- The verified-archive matrix is green: `Release archive (verify + upload)` and the Ubuntu, macOS, and
  Windows `Archive build` jobs all pass, so the deterministic source archive builds and tests from its
  extracted tree on every hosted OS.
- There are no open release-blocking security or correctness findings.
- The minimum candidate exposure has elapsed with no new release-blocking issue: for 4.0, at least
  14 consecutive days since the last candidate that carried a substantive implementation correction
  (a documentation-only candidate does not restart it; `docs/release/version_policy.md`); 3.0 used
  seven calendar days.

Promotion to the final version then changes only version/prerelease metadata and release
documentation; any functional change requires a new RC (see `docs/release/version_policy.md`; the
historical 3.0 policy is `docs/release/v3_release_version_policy_freeze.md`).

## Where this sits in the release sequence

Everything above builds and verifies artifacts; it publishes nothing. The sections below are the
publication step, which is separately authorized every time. The version and maintenance policy is in
`docs/release/version_policy.md`.

## Choosing the version number

`docs/release/version_policy.md` is the current policy (the 3.0 one,
`docs/release/v3_release_version_policy_freeze.md`, is historical). Within a major version Keel promises
**source** compatibility ("recompile-and-relink against a newer 3.y.z with no source edits") and
explicitly does **not** promise a cross-version binary ABI.

So:

- a new user-visible capability, or **any changed public declaration**, is a MINOR bump
- fixes that change no declaration are a PATCH

3.1.0 was minor for both reasons at once: native MSVC support, and `kl_http_response_file()` changing
from `KlSocketHandle fd` to `int fd`. That change is source-compatible, because C applies the integer
conversion implicitly, but it still changes a declaration, so a patch number would have been wrong.

## Publishing, step 1: the release-prep PR

Strictly no code. The diff should be four files.

```sh
echo "3.1.0" > VERSION
make version-sync        # regenerates include/keel/version.h and sbom.cdx.json; keel.pc at build time
make check-version-drift # VERSION, version.h, keel.pc.in and the SBOM must all agree
```

Then promote the `[Unreleased]` section of `CHANGELOG.md` into a dated-by-tag `[X.Y.Z]` section, and
write upgrade notes for anything a consumer must know before upgrading: changed declarations, changed
build requirements, and explicitly whether existing builds are unaffected.

Open it as its own PR. Do not carry code changes in it.

## Publishing, step 2: tag and publish

Only after step 1 has merged. **This is a separate, explicit authorization**: publishing is
outward-facing and awkward to retract, so it is never bundled with "merge the prep PR".

The verification chain, in order, and every link matters:

```text
audited commit
  -> CI green on that exact SHA, with ZERO non-success jobs (not merely a green run)
  -> the archive from THAT run's artifact, downloaded, never rebuilt locally
  -> its SHA-256 recomputed and matched against the manifest
  -> the VERSION file INSIDE the tarball checked
  -> annotated tag created at the literal SHA, message "Keel X.Y.Z"
  -> the tag dereferenced and confirmed to point at that SHA
  -> published with --verify-tag
```

```sh
gh run view <run-id> --json jobs -q '[.jobs[] | select(.conclusion != "success")] | length'
gh run download <run-id> --dir build/rel        # keel-X.Y.Z-<sha>-source-validation
# verify the checksum and the in-tarball VERSION, then:
git tag -a vX.Y.Z <full-sha> -m "Keel X.Y.Z"
git push origin vX.Y.Z
gh release create vX.Y.Z --title "Keel X.Y.Z" --notes-file <notes> --verify-tag     build/rel/.../keel-X.Y.Z.tar.gz build/rel/.../keel-X.Y.Z.sha256
```

## Why the archive comes from CI

`make release` builds an archive locally, and `check-release-artifacts` proves the build is
deterministic, but the published asset must be the one CI produced from the audited commit. Building
it again on a developer machine would mean publishing bytes nobody verified in their final form, and
the reproducibility guarantee would be a claim rather than a property.

That guarantee is why `.gitattributes` pins `eol=lf`: `git archive` applies `core.autocrlf`, so a
Windows checkout would otherwise produce a different archive from the same commit.

## Reproducing an archive from its signed commit

`tools/release_reproduce.sh` (also `make release-reproduce`) verifies a published archive, or the
CI artifact before it is published, against the signed commit it was built from. It reads only: it
never fetches, signs, tags or publishes, and needs a clone that already has the tag or commit and,
for the signature checks, the release key's public key and GitHub's web-flow key in the local GnuPG
keyring (see "The release signing key" and "The signature rule" below).

**Independence.** The script establishes artifact identity and signing-key identity on its own,
rather than repeating the release workflow's assertions. It rebuilds the archive's contents from
the signed commit with `git archive` itself and compares bytes; it checks every signature against
the pinned full fingerprints (or ones given with `--key` / `--webflow-key`), never against a key id
or checksum taken from the release; and it takes the expected archive name and `VERSION` from the
commit. Nothing is read from the release assets except the artifact under test: the published
checksum manifest and the archive's own `VERSION` file are claims it verifies, not inputs it
trusts.

```sh
git fetch origin tag v4.0.0                                 # or main, before the candidate's tag
sh tools/release_reproduce.sh v4.0.0 dl/keel-4.0.0.tar.gz dl/keel-4.0.0.sha256
# equivalently:
make release-reproduce REF=v4.0.0 ARCHIVE=dl/keel-4.0.0.tar.gz
# the signature rule alone, over v3.6.0..<ref>, with counts:
sh tools/release_reproduce.sh --verify-chain v4.0.0
```

It checks, failing closed on the first mismatch:

1. the ref names a commit; a tag is annotated, carries the message `Keel <version>`, and matches the
   commit's `VERSION` file;
2. the signature rule (below) over `<base>..<commit>`, where the base is `--since` or `v3.6.0`:
   every signature must have git's success status, a `VALIDSIG` line carrying the expected full
   40-hex fingerprint (as the signing key or its primary key), and no `BADSIG`, `ERRSIG`,
   `EXPSIG`, `EXPKEYSIG` or `REVKEYSIG` line. The release key's default is the published
   fingerprint below; `--key <fingerprint>` overrides it (a new key after a rotation), and a short
   key id is refused. `--since` must name a commit and leave a non-empty range;
3. the checksum manifest is one `<sha256>  keel-<version>.tar.gz` line naming this archive, and the
   archive's SHA-256 matches it;
4. the gzip header carries no file name and no timestamp;
5. the decompressed archive is byte-identical to `git archive --format=tar --prefix=keel-<version>/`
   of the commit, which is what `tools/release_build.sh` compresses: every file, its mode and its
   mtime come from the commit, and nothing else is in the archive;
6. the archive's `VERSION` equals the commit's;
7. the compressed bytes are compared with a local `gzip -n -9` and the result reported.

Step 5 is the reproduction. It does not depend on the gzip implementation: the published archive is
compressed by GNU gzip on the CI runner, and another gzip may produce different compressed bytes from
the same tar stream (Apple's gzip does, for the 3.6.5 and 3.6.6 archives, whose tar streams reproduce
exactly). `--strict-gzip` makes step 7 a requirement, for a check run with the same GNU gzip as CI.
`--no-signature` skips step 2, for an unsigned candidate only; never for a release.

`make check-release-artifacts` runs the script's self-test: a good archive built from HEAD passes,
and a corrupted checksum, an added file, a changed byte, a gzip header with a timestamp, a misnamed
archive, a missing signature, a short key id, an empty or unknown `--since` and an unknown ref are
each rejected; over a private repository built for the test, a good chain passes and an unsigned
commit, a commit signed by another key, a non-merge commit signed by the web-flow key, a web-flow
merge with an unsigned parent, a merge signed by an unknown key or by the release key, a `VALIDSIG`
beside any of the five failure lines, git's failure status and a `GOODSIG` alone are each rejected;
with a test exception list, a listed signed-head, attested or merge-tree commit passes, and a
changed tree, a merge-tree patch-id or parent mismatch, an unknown basis, an unlisted web-flow
commit and a listed commit signed by another key or unsigned are each rejected; a web-flow merge
with its parents' tree plus an extra file is rejected; and in `--verify-chain` mode an unsigned tag,
or one signed by another key, is rejected, also when spelled `refs/tags/<tag>`.

### The signature rule

For 4.0 and later releases cut from main:

1. The candidate commit and its annotated tag must be signed by the release key (full fingerprint
   `3D441DD7D59720F49CEC8E34F0F8DBD206844EC1`).
2. Every non-merge commit in `v3.6.0..<candidate>` must be signed by the release key, except the
   commits of the closed exception list below.
3. GitHub web-flow merge commits (signed by GitHub's web-flow key, for example `B5690EEEBB952194`)
   are accepted only if each of their parents meets this same rule, recursively. Any other merge
   commit, or a merge signed by any other key, fails. The tool is stricter than this rule: a
   web-flow merge must also have exactly the tree of the clean merge of its two parents
   (`git merge-tree --write-tree <p1> <p2>`, offline); a conflict, a merge-tree failure, more than
   two parents or any other tree fails it.

The tool reads the exception list from the commit under verification
(`tools/data/release_signature_exceptions.tsv` as committed there), or, when that commit predates
the file, as committed at HEAD; it never uses a working-tree copy and refuses a modified one. A
ref spelled `refs/tags/<tag>` is treated as the tag, and `--verify-chain <tag>` checks the
annotated tag's signature against the release key's full fingerprint as well as the chain.

The web-flow key's full fingerprint is pinned in the script (`968479A1AFF927E37D1A566BB5690EEEBB952194`,
from https://github.com/web-flow.gpg); a verifier imports that file and checks the fingerprint
before trusting it. Without it in the keyring, a web-flow signature does not verify and the rule
fails closed. A 3.6.x maintenance release from its `release/3.6.x` branch is checked with `--since`
set to the previous 3.6.x tag.

**The exception list.** `tools/data/release_signature_exceptions.tsv` lists the 30 non-merge commits
on main, between v3.6.0 and the `kl_internal_` rename, that GitHub's web interface created as squash
merges and signed with its web-flow key instead of the release key. The tool accepts such a commit
only when it carries a valid web-flow signature, is listed, and its basis checks out locally, with
no network access:

- **signed-head, tree-equal** (26): the pull request's final head was signed by the release key and
  has exactly the commit's tree; the tool checks the tree.
- **merge-tree** (1, #536): the signed head was based on an older main and GitHub squashed it onto a
  newer parent; its tree is `git merge-tree --write-tree <parent> <head>`. The head is not in main's
  history, so the tool checks the recorded tree, the recorded parent and the patch-id of the
  commit's diff (`git patch-id --stable`) against the record, and fails closed otherwise.
- **unsigned-at-merge, content-checked, maintainer-attested** (3, #534, #535, #636): the head was
  not signed; each touches only documentation, site or README files (listed in the row); the
  attestation is the maintainer's release-key signature on the commit that adds the list. The tool
  checks the tree.

The evidence was gathered once, read-only: `gh pr view` (each pull request merged, its merge commit
the listed commit, its head the last commit), the head fetched from `refs/pull/<n>/head` into a
scratch clone, `git verify-commit --raw` on it against the release key, and the trees compared.
`--recheck-exceptions` repeats those head checks from origin when the network is available, in a
private repository that writes nothing to the clone. A web-flow-signed non-merge commit that is not
listed, or a listed one whose tree, parent or patch-id differs, fails. The list is closed: no
addition, removal or change without a maintainer decision.

### Where it sits in the publication sequence

For a release or a candidate (the policy for 4.0 is `docs/release/version_policy.md`):

1. **Signatures.** For a release cut from main, the signature rule above holds: the candidate
   commit and its annotated tag are signed by the release key; every non-merge commit in
   `v3.6.0..<candidate>` is signed by the release key, except the listed web squash commits whose
   recorded basis checks out (`tools/data/release_signature_exceptions.tsv`); a GitHub web-flow
   merge commit is accepted
   only if each of its parents meets the same rule, recursively, and any other merge, or a merge
   signed by any other key, fails (`sh tools/release_reproduce.sh --verify-chain <candidate>`). For a
   3.6.x maintenance release built on its `release/3.6.x` branch, every commit since the previous
   3.6.x tag is signed by the release key, keeping each commit's tree, author, date and message;
   check that the signed and unsigned commits have the same trees and metadata, and that
   `git verify-commit --raw` reports the key's `VALIDSIG` for each.
2. **CI on the exact signed head**, with zero non-success jobs. A 4.0 candidate is cut from main but
   not merged before publication: its signed head is pushed to a `release/**` branch and opened as a
   pull request, whose push and pull-request runs give CI, CodeQL and the TLA+ full tier; the merge
   to main (which deploys the API documentation through `docs.yml`), the tag and the GitHub release
   are then one publication step, and the merge keeps the signed commits (a fast-forward or a merge
   commit, never a squash or rebase), so the tagged SHA is the one CI checked. A maintenance release
   pushed to a `release/**` branch gets CI, CodeQL and the full tier from the push.
3. **Download that run's archive** (never rebuild it locally) and run the script on the signed
   commit before tagging: `sh tools/release_reproduce.sh <sha> keel-X.Y.Z.tar.gz` (a 3.6.x release
   adds `--since <previous 3.6.x tag>`).
4. **Tag** the literal SHA (annotated, signed, `Keel X.Y.Z`), then run the script again with the
   tag as the ref: this also checks the tag's signature and message.
5. **Publish** the same archive and manifest with `--verify-tag`.
6. After publication, anyone can repeat step 4's check from a fresh clone and the downloaded assets.

## The release signing key

Release tags, and the commits of each release range, are signed with the Keel release key. Its full
fingerprint is:

```
3D441DD7D59720F49CEC8E34F0F8DBD206844EC1
```

Verify a signature against the full fingerprint, never a short key id: `git verify-tag --raw <tag>`
and `git verify-commit --raw <commit>` print a `VALIDSIG` line whose fields carry it, and
`tools/release_reproduce.sh` checks exactly that. Obtain the public key from a keyserver or the
maintainer's published key, and confirm the fingerprint against this document and `SECURITY.md`
before trusting it; neither file nor this repository holds any private key material.

### Rotation

A new release key is introduced before it signs anything:

1. The new key's full fingerprint is published in this section and in `SECURITY.md` by a commit
   signed with the current key, and the new key is cross-signed by the current key (a key
   signature by the current key on the new key's primary user ID), so a verifier can follow the
   chain from the key it already trusts.
2. The announcement names the first release the new key signs. Releases before it keep verifying
   against the old fingerprint, which stays listed here, marked with the last release it signed.
3. Verifiers import the new key, check the cross-signature and the fingerprint in the signed
   commit, and pass the new fingerprint with `--key` until the script's default changes in a
   signed commit.

### Revocation

If the key is compromised or lost, its revocation certificate is published (to the keyservers and
attached to a security advisory), this section and `SECURITY.md` mark the fingerprint revoked with
the date and the last release known good, and a replacement key is introduced as above, signed by
whatever trust path remains (the maintainer's other published keys, or out of band where none
does). Verifiers refresh the key (`gpg --refresh-keys`), treat any signature made after the
revocation date as invalid, and re-verify the releases they depend on against the replacement key
once the affected releases have been re-signed and re-announced.

## Tagging the literal SHA

Tag the full commit hash, not `main` or `HEAD`. Between verifying CI and creating the tag, `main` can
move. Tagging a branch name silently releases whatever arrived in the meantime, and the tag would no
longer name the commit whose jobs were checked.
