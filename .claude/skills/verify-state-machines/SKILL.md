---
name: verify-state-machines
description: Audit and harden implicit state machines in an existing codebase. Use for lifecycle or ownership audits, duplicated transition logic, async recovery, racing writers, and requests to connect TLA+ model checking, Lean 4 proofs, or property tests to production behavior. Supports read-only review and scoped implementation.
---

# Verify state machines

Start with a concrete question about a live path. For example, can an old worker finish a job after another worker has claimed it? Write the invariant in the vocabulary of the code and name the externally observable failure.

## Choose the scope

- For an audit or review, inspect and rank findings. Cite source locations, distinguish observed behavior from hypotheses, and give the smallest check that could settle each hypothesis. Keep the target tree read-only.
- For implementation, use an isolated worktree when working in Git. Preserve local changes and repository conventions. With a named subsystem, stay inside its scope and the boundaries needed to verify it. With a repo-wide mandate, map broadly, then complete one high-impact lifecycle at a time. Continue until high-impact candidates are exhausted or the stated budget runs out.
- Read call sites, existing tests, persisted formats, active routes, configuration and supported client versions. Use authorized read-only operational evidence where available. Record unknown usage before retiring a compatibility path.

## Map and rank

Trace each candidate from its normal entry point through writers, durable state, effects and consumers. Capture its current representation, owning symbol, other writers, events, synchronization boundary and recovery path. Include cancellation, timeouts and restart where relevant. Rank by consequence, evidence of reachability, and difficulty of detecting failure. A source location and a plausible event order are more useful than a count of flags.

Distinguish exclusive phases from independent dimensions. A half-closed socket can still have buffered output. Keep both facts expressible. Use the language's existing tools, such as a tagged union, a C enum with payload and exhaustive switch, or a small transition table. A single authoritative owner can have many instances.

## Close one implementation wave

1. Pin the existing public contract through a real entry point. For a confirmed bug, capture the smallest failing scenario and the intended observable outcome. Preserve persisted legacy states, wire values, callback ordering and timing guarantees where callers depend on them.
2. Give transition decisions one owner with a total rule for every supported state/event pair, including rejected, stale and duplicate events. Keep the decision pure. Let a thin shell supply inputs, commit accepted changes and execute effects. Keep the interface small enough that a rule change lives in one place.
3. Locate the production operation that makes competing transitions mutually exclusive. Use the appropriate transaction, version check, lock, event-loop ownership or atomic update. Check the result before publishing success. Account for stale reads, retries, process death between commit and effect, and duplicate delivery. Use durable effect intent and idempotent delivery when the contract requires recovery across that gap. Preserve cheap read paths.
4. At async boundaries, trace reset, disposal, ownership transfer and late completion. Cancel or invalidate outstanding work as appropriate and make stale completions harmless. Check what a user, caller or waiting peer can do after failure.
5. Migrate writers, readers and effects through the owner. Generate downstream contracts and finite tables from their canonical production source. Share a primitive when its callers share semantics. Apply the deletion test by tracing what complexity would return to the callers. Remove superseded paths once compatibility and usage evidence support removal.
6. Read [Verification and evidence](references/verification.md) to select and **run** the checks. Apply both TLC and Lean where the flow has both interleavings and a finite decision rule. When a requested check has no applicable property or cannot run, identify the reason and the residual claim. Continue the independent checks.
7. Put the smallest durable guard in the existing CI. Examples include non-owner writes, clobbering metadata updates, copied enums, layer imports, unsafe typing or model drift. For existing debt, track violations by identity so a new violation cannot replace a fixed one at the same count. Measure CI cost before optimizing it. Preserve runtime integration coverage when adding proofs.

## Review and hand off

At the end of an implementation wave, request a fresh read-only review of the diff when independent review is available. Give the reviewer the contract, source, diff and raw evidence. Examine five questions:

- Can overlapping, repeated or interrupted operations lose data, emit twice, resurrect a terminal state, or slow a hot read?
- Can an unknown enum, rotated ID, malformed reply or coarse/skewed clock change the outcome?
- After cancellation, navigation, partial completion or restart, can a caller remain stuck or receive the wrong callback?
- Do the models match the actual atomic steps and exported domain? Does a broken variant fail for the named property?
- Does the ownership change remove duplicate decisions and leave the interface easier to use?

If independent review is unavailable, perform the five checks locally and identify the review as self-review. Fix confirmed in-scope findings and rerun the affected checks. Use a compact decision log in the working notes or PR to distinguish bug fixes with regression evidence, behavior-preserving edits, and unresolved product decisions. Defer ambiguous behavior changes and continue independent work. Obtain human sign-off before merging changes to auth, billing, data deletion, CI workflows or production migrations.

Report each material claim beside its source symbol, evidence, command/result and remaining assumptions. Give exact counts, bounds, timings and before/after metrics where measured. For a migration, include compatibility, deploy order and remaining callers. End with the highest-impact unresolved finding, if any.
