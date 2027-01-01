# Keel 4.0 release readiness

The documents a Keel 4.0 release candidate is judged against. They are records of the state of
main and of the decisions still to be made; none of them authorizes a release, a tag or a
publication, which stay separate, explicit steps ([releasing.md](../operations/releasing.md)).

| Document | What it holds |
|----------|---------------|
| [version_policy.md](version_policy.md) | The 3.6.x / 4.0.0-rc.N / 4.0.0 / 4.0.x / 4.1 policy and its rules |
| [rc_gate.md](rc_gate.md) | The release-candidate checklist, its status, and the open questions for the maintainer |
| [api_abi_changes_3.6_to_4.0.md](api_abi_changes_3.6_to_4.0.md) | Every public API and ABI change since v3.6.0, with its CHANGELOG entry |
| [qualification_matrix.md](qualification_matrix.md) | Each CI and local lane, its last qualified commit, and the unqualified platforms |
| [formal_coverage.md](formal_coverage.md) | Every identified state machine and lifecycle: modelled, test-only, or an accepted gap |
| [limitations_and_deferrals.md](limitations_and_deferrals.md) | Accepted limitations and deferred work, with what blocks the first candidate |
| [notes/](notes/4.0.0-rc.2.md) | The release notes of each 4.0 candidate and release, from [notes/4.0.0-rc.1.md](notes/4.0.0-rc.1.md); the latest is [notes/4.0.0-rc.2.md](notes/4.0.0-rc.2.md); the text published with the tag |
| [v3_release_version_policy_freeze.md](v3_release_version_policy_freeze.md) | Historical: the 3.0 release policy, kept unchanged for reference |

The consolidated migration guide for applications is `docs/migrations/3.6-to-4.0.md`; the change
record is [CHANGELOG.md](../../CHANGELOG.md).

[Shared artifact authentication proposal](artifact_authentication_proposal.md) is a separate
design for review. The current release gates and signing procedure remain in force.
