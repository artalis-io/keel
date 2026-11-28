# Verification and evidence

Choose a property whose failure would falsify the user's claim. Write down the expected result independently of the current implementation. For one lifecycle, different properties can require different checks.

| Question | Check | Evidence to retain |
| --- | --- | --- |
| Can another actor intervene between two operations? | TLA+ with TLC | Actions mapped to source, bounds, fairness, states explored and counterexample |
| Does a finite policy assign the right decision for every input? | Lean 4 over exported production data | Source and exporter, exact theorem, independently stated rule and proof dependencies |
| Does the running implementation follow the same rule under failure? | Differential, property or fault-injection test | Entry point, observable assertion, seed or controlled schedule, regression test name |

## TLA+ and TLC

- Name the safety property and any progress property separately. Map initialization, actions and variables to source paths and symbols in a `Models:` header and accompanying notes. Include reads, writes, failures, retries and delivery as separate actions wherever the implementation permits interleaving. Cite the transaction, constraint, owner thread or lock that justifies an atomic action.
- Parameterize actors, versions, capacities and retry limits. Pick the smallest finite instance that permits the risky order, then increase a relevant bound as budget permits. State fairness, service availability and clock assumptions for progress checks. Distinguish a legitimate terminal state from an unintended deadlock.
- Run the fixed configuration to completion. Record the invariants/temporal properties actually enabled, bounds, distinct states and completion status. Check reachability of the disputed transition with a witness or coverage. More than one distinct state alone says little about that transition.
- Pair each spec with a `*_Buggy*.cfg` that selects the smallest plausible defect, ideally the pre-fix behavior. Keep the same relevant bounds and property. Make the CI harness expect a counterexample for the **named** property and check the trace contains its triggering events. A parse error, tool failure, timeout or violation of another property fails the harness. Record the expected violation and link its ordered events to a named implementation regression test.
- Pin the TLC artifact and verify its checksum. In CI, regenerate shared model data and detect drift. Recheck model-to-code mappings when modeled files change, including changes in synchronization or effect ordering that leave generated constants identical. Document any justified model-unchanged decision per affected file.

## Lean 4

- Identify the finite input domains and the canonical decision table used by production. Include precedence, default handling and boundary decoding where relevant. Export rows **and the full input domains** deterministically into Lean. Keep pure defaults independent of environment overrides and identify any override assumptions. Regenerate into a clean location and compare in CI.
- State a theorem that could fail if the table were wrong. For a dispatch matrix, for example, quantify over the full input product and require exactly one applicable winning action under the specified priority rule. Deriving the domain from rows that happen to exist can hide a missing row. Useful alternatives include terminal-state preservation, monotonic progression and disjoint partitions where the contract requires them.
- Prove against the generated definitions with the pinned Lean toolchain, using `by decide` for suitable finite propositions. Check the proof dependencies for the target theorem (e.g. `#print axioms`). Reject placeholders such as `sorry` or `admit` and unreviewed project axioms. Record the theorem names and actual build command. Remove or change one critical row in a disposable copy to check that the relevant theorem fails.
- Exercise production lookup/decoder behavior against the exported relation, including fallback or error behavior. State what the proof covers and what relies on the exporter, runtime wiring or external inputs.

## Implementation and fault injection

Drive the normal entry point with a deterministic scheduler, fake clock, barriers or a seeded generator appropriate to the codebase. Select faults from the actual boundary contract. Examples include reordered callbacks, duplicate deliveries, cancellation during a write, worker restart, stale tokens, partial I/O, malformed replies and timestamps with only whole-second precision.

Assert what the caller can observe, such as one durable effect per logical request, a release callback exactly once, or a retryable view after a deadline. Give progress assertions a deadline or a stated progress assumption. Preserve a minimized failing trace and seed. Replay the schedule on the old or mutated path and on the fixed path. For persistent formats and protocols, exercise at least one existing caller or legacy record through the migration.

In the report, distinguish a Lean theorem over exported data, a completed TLC check at stated bounds, and an observed implementation test result. A model/implementation equivalence claim requires its own evidence.
