# Proposed Artalis release authentication

**For separate approval.** Keel 4.0 retains [the existing release procedure](../operations/releasing.md).
This proposal adds an independent proof for distributed files. It changes no Git signing rule,
trust anchor, runtime dependency, release gate or publication permission. Transport negotiation
and TLS certificates have no role in selecting release keys.

## What Keel verifies today

Source locations below refer to `0cb405a3637b4daa91cd93047d72f052a6d9d3f5`.

| Surface | Evidence and classification |
| --- | --- |
| Release identity | [SECURITY.md](../../SECURITY.md) lines 39-51 and [releasing.md](../operations/releasing.md) lines 319-356 pin the full release fingerprint and document rotation and revocation. Keep that independent Git provenance check. |
| Verification format | [release_reproduce.sh](../../tools/release_reproduce.sh) lines 69-110 and 243-265 pin separate Keel and GitHub web-flow keys, parse GnuPG status including `VALIDSIG`, require Git success, reject negative status and require 40 hexadecimal digits. This is a compatibility limitation for other fingerprint formats. Retain the strict v4 checks. A future Git key format needs its own reviewed parser and pins. |
| History | The same script lines 114-236 and 292-321 enforce the release range, tag and [closed exception list](../../tools/data/release_signature_exceptions.tsv). A web-flow signature alone cannot authorize a release. Keep this policy for all existing history. |
| Archive | [release_build.sh](../../tools/release_build.sh) lines 33-74 create a reproducible tar stream, compressed file and checksum. [Makefile](../../Makefile) lines 1422-1449 separate build, self-tests and reproduction. The checksum alone gives no independent signer identity. |
| Publication | [ci.yml](../../.github/workflows/ci.yml) lines 1040-1073 validate and upload a short-lived source validation artifact. [Publication](../operations/releasing.md) lines 136-172 and 289-317 is a separate maintainer operation. Preserve that boundary. |

### Independent check of rc.2

On 2026-12-31, the annotated tag object `58a536e279afa2d6c7d2b05511d662bbecd4e884`
contained a version 4 signature packet identifying algorithm 22 (EdDSALegacy, Ed25519)
and digest 10 (SHA-512), per [RFC 9580](https://www.rfc-editor.org/rfc/rfc9580.html).
Packet fields alone are claims. In a separate check, GnuPG 2.4.7 with cached public keys in an
isolated keyring verified the tag and commit `3e4a8a649c3f503e6cbcc7ee4dee5180e4714926`.
Both Git commands succeeded and reported `VALIDSIG` for `3D441DD7D59720F49CEC8E34F0F8DBD206844EC1`.

To reproduce, provision a disposable public keyring with the independently confirmed keys
in the [rc.2 verification instructions](notes/4.0.0-rc.2.md), use a full clone and place the
two release assets in `dl/`. Check the status and full fingerprint for both Git commands.

```sh
git cat-file tag v4.0.0-rc.2 | sed -n '/BEGIN PGP/,$p' | gpg --list-packets
git verify-tag --raw v4.0.0-rc.2
git verify-commit --raw 'v4.0.0-rc.2^{}'
sh tools/release_reproduce.sh --selftest
sh tools/release_reproduce.sh v4.0.0-rc.2 dl/keel-4.0.0-rc.2.tar.gz dl/keel-4.0.0-rc.2.sha256
```

The self-test and reproduction passed on the cached rc.2 CI artifact. No fresh download or
revocation refresh was available. The range from v3.6.0 had 246 release-signed commits,
30 accepted exceptions (26 signed-head tree matches, one merge-tree match and three
maintainer attestations), zero web-flow merges and zero failures. The archive SHA-256 was
`3c008660989e81109865c6f23b4d870f1ab569afe97ed19fc5c8552c18cac76e`.
The 20,684,800 decompressed bytes matched Git exactly. Apple gzip 479 produced different
compressed bytes, a distinction the [reproduction procedure](../operations/releasing.md)
allows. Authenticate the exact published bytes **and** record the canonical tar digest.

## Proposed trust and file format

Share a verifier and format across Keel, Hull, Hull-VM, Hull Forge, Herding Sparks, hsctl
and Inkleberry Finn. Assign each product independent release authorities, namespaces,
channels and sequence counters. Delegation for a build service to attest a build does
not authorize that service to sign releases for a downstream product.

1. Provision an offline, versioned root with a separately authenticated initial digest,
   distinct custodians and an approved threshold (evaluate two of three). Each root identifies
   its predecessor, expiry, scoped authorities, algorithms, public key encodings, full key IDs,
   thresholds, minimum policy and verifier versions, release cutovers and revocations.
   Pin key IDs by algorithm and digest of the canonical public key descriptor. Enforce
   distinct authorized keys for a quorum. Keep recovery keys separately provisioned.
2. Encode a versioned manifest as canonical UTF-8 [JCS](https://www.rfc-editor.org/rfc/rfc8785.html)
   with fixed type `artalis.release.v1`. Reject duplicates before decoding, noncanonical
   bytes, unrecognized fields, ambiguous identifiers, unexpected types and oversized inputs.
   Use bounded canonical unsigned decimal strings for counters and lengths, UTC seconds for
   timestamps, lowercase hex for digests and ASCII basenames with no path components.
   Require unique names even under case folding. Sort artifact records by basename.
3. Bind repository, product, channel, version, monotonically increasing release number,
   issue and expiry times, root and policy versions, Git object format and full commit,
   tag name and object ID, and the complete artifact list. Bind each artifact's role,
   platform, length and SHA-256. Include the exact archive and checksum, tar digest and length,
   SBOM, build provenance and qualification evidence. For an embedded SBOM, name its
   in-archive path separately and bind its digest. Require evidence subjects to match
   the source and artifact they describe. Exclude signatures and the manifest from their own
   file list. Sign only after freezing these inputs.
4. Sign the identical canonical manifest bytes with detached binary OpenPGP and pure
   [ML-DSA-65](https://csrc.nist.gov/pubs/fips/204/final) signatures in the transition.
   Use a maintained provider, an explicitly specified empty ML-DSA context and no
   application prehash. Require binary document mode for OpenPGP. Use distinct signed
   object types for roots, recovery and release metadata. Treat envelope key IDs as lookup
   hints only. Resolve algorithms and requirements from local authenticated policy.
   Git tag signatures cover a different message and cannot substitute for either signature.

## Offline decision procedure

| Trusted state | Acceptance rule |
| --- | --- |
| Historical verification | Allow only explicitly recorded pre-cutover versions and digests under their historical verification rules. Report archival verification separately. Never install through this path. |
| Transition | Require **both** release signature families over the same manifest, each satisfying its own threshold. A missing provider, missing signature or unsupported policy fails closed. |
| PQ issuance | Require the approved PQ threshold after a separately authorized root update. Retain historical Git evidence and the independent source verification procedure. |

An offline installer takes a trusted root checkpoint, signed updates, requested product and channel,
a bundle and durable local state. Authenticate successive root versions without gaps against both
old and new thresholds. Require signed, current revocation metadata. Reject expired policy,
stale checkpoints, lower versions and conflicting bytes at a previously seen sequence.
The trusted cutover and minimum policy apply even if the bundle omits all new metadata.
A fresh install requires a recent independently distributed minimum sequence. An offline verifier
cannot detect unseen revocations or guarantee freshness without a trusted clock and checkpoint.
If those are missing, restrict it to explicitly labeled archival checks.

Authenticate the manifest before processing artifacts. Match every required role, length and
digest, enforce unpacking bounds, and reject unsafe paths, links, duplicate entries and
unexpected payloads. Stage immutable verified bytes before use. Journal the accepted sequence
and manifest digest with activation so interruption recovers either the previous complete
installation or the new one. Permit exact retries only. To restore an older payload, issue a
new higher-sequence manifest with explicit recovery authorization. Never lower stored counters.

Keep the verifier independent of Keel and Hull. Evaluate small native builds for Linux, macOS
and Windows with maintained provider libraries and offline key stores. Verify bundles without Git
or network access. Report artifact verification, Git provenance and reproducibility separately.
Maintainers still run the full Git checks and build reproduction before publication. Test signing
and verification with independent implementations before selecting a provider.

## Approval and migration gates

1. **Bootstrap.** Approve root custody, thresholds, clock assumptions, expiry windows, size limits,
   provider encodings and product identifiers. Build reproducible verifier packages while the
   current distribution channel is trusted. Confirm initial fingerprints and verifier digests
   out of band. Ship a verifier able to require both signatures before setting any cutover.
2. **Rehearse.** Use disposable keys and local fixtures only. Compare canonical bytes across
   platforms. Require rejection of malformed encodings, stripped signatures, cross-product or
   cross-channel substitution, wrong key roles, stale or revoked roots, unknown algorithms,
   incomplete chains, missing SBOMs, altered archives, stale counters and interrupted updates.
   Verify historical rc.2 assets with the existing script. Test a clean offline install.
3. **Transition.** Following independent approval, pin per-product cutover sequences and publish
   both signatures. Retire old installers through an authenticated update plan. Legacy clients
   cannot enforce the new signatures. Measure adoption before changing issuance.
4. **Rotate or recover.** For routine rotation, authenticate a successor root under both
   thresholds and distribute it before first use. Revoke a lost release key by signed root
   update with explicit scope, last known good digest and sequence, then reissue approved
   artifacts under new authority. If the root quorum is lost or compromised, stop issuance,
   use the pre-pinned offline recovery quorum and independently distribute a fresh checkpoint.
   Without that quorum, require manual rebootstrap. Drill both cases before activation.
5. **Retire.** Require a separately approved policy update for PQ-only issuance after interoperability,
   rollback, revocation and recovery exercises pass. Preserve existing Git verification and
   separately review future Git signing formats. No automatic Keel 4.0 dependency follows.
