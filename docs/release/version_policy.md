# Keel 4 version policy

This is the maintainer's version policy for the move from the 3.6 line to Keel 4. It complements the
compatibility promise in [compatibility.md](../contracts/compatibility.md), which defines what a
major, minor and patch version may change, and the artifact mechanics in
[releasing.md](../operations/releasing.md). The 3.0 policy it follows is
[v3_release_version_policy_freeze.md](v3_release_version_policy_freeze.md) (historical).

## The lines

| Version | Meaning |
|---------|---------|
| 3.6.x | Compatible maintenance of the 3.6 line: fixes only, no public type, signature or layout change, ABI-compatible with 3.6.0. Maintained for 12 months after the stable 4.0.0 release (below). |
| 4.0.0-rc.1 | The first formally qualified release candidate of 4.0. |
| 4.0.0-rc.N | Corrections found by candidate qualification and integration (downstream adopters included), one candidate per correction set. |
| 4.0.0 | Stable, once the readiness gates are met (see [rc_gate.md](rc_gate.md)). |
| 4.0.x | Compatible maintenance of 4.0. |
| 4.1.0 onward | Backward-compatible features, within the 4.x compatibility promise. 4.1 development starts after the stable 4.0.0 release. |

## Release candidates

- **A candidate is qualified before it is published.** Finishing the implementation does not make a
  release candidate. The first candidate, 4.0.0-rc.1, requires every initial readiness gate of
  [rc_gate.md](rc_gate.md), on the exact signed commit that is tagged.
- **Candidates are cut from main.** While candidates are being qualified, main is frozen to
  release-related corrections; 4.1 development starts after the stable 4.0.0 release.
- **Candidates are immutable.** Every tagged candidate stays as tagged. Any later change to code, API,
  packaging or artifacts is a new candidate, rc.N+1.
- **Exposure.** At least 14 consecutive days of candidate exposure precede 4.0.0. A substantive
  implementation correction requires a new candidate and restarts the exposure. A documentation-only
  correction that does not affect executable behaviour or public contracts does not restart it. The
  exposure period is a minimum, not a substitute for testing.
- **Downstream integration.** Hull completes its integration qualification against the final
  candidate, or against a signed snapshot whose implementation is equivalent to it, before 4.0.0.
- **Promotion changes no function.** 4.0.0 differs from the accepted final candidate only in version
  and prerelease metadata and release documentation. A functional change requires another candidate.
- **Implementation scope.** Once the decided release blockers in [rc_gate.md](rc_gate.md) have
  landed, the 4.0 implementation scope is frozen: a later finding is fixed before 4.0.0 only if it
  meets the release-blocker criteria, and is otherwise scheduled for 4.0.x or 4.1.

## Compatibility rules

- **Breaking changes belong to the 4.0 window.** A change that refuses a call that used to succeed,
  changes a signature or moves a public layout lands before 4.0.0 or waits for 5.0. Within 4.x, the
  compatibility promise holds: source compatibility plus recompile and static relink.
- **Version identity.** The root `VERSION` file is the single source (`make version-sync`,
  `make check-version-drift`). A candidate is spelled `4.0.0-rc.N`: `KL_VERSION_NUMBER` stays
  numeric (40000), and the prerelease appears in `KL_VERSION_STRING`, `KL_VERSION_PRERELEASE` and
  `KL_VERSION_IS_PRERELEASE`. Tags are `v4.0.0-rc.N` and `v4.0.0`, annotated and signed by the
  release key, on the literal commit whose CI was checked ([releasing.md](../operations/releasing.md)).
- **Within 4.x**, a new user-visible capability or a changed public declaration is a minor version;
  fixes that change no declaration are a patch (as for 3.x in
  [releasing.md](../operations/releasing.md), "Choosing the version number").

## 3.6.x maintenance

3.6.x is the current stable line until 4.0.0 is released. It is maintained for 12 months after the
stable 4.0.0 release and is then end-of-life. After end-of-life an exceptional correction remains at
the maintainer's discretion; no extension is promised.

| Kind of change | On 3.6.x |
|----------------|----------|
| Security vulnerabilities | fixed |
| Memory-safety and resource-lifetime defects | fixed |
| Significant correctness and interoperability defects | fixed |
| Minor correctness issues | at the maintainer's discretion |
| Performance | no, except fixes for significant regressions |
| New features | no |
| Breaking API or ABI changes | no |

The same policy is stated in `SECURITY.md` and in
[platform_support.md](../operations/platform_support.md) ("Version compatibility and maintenance").
