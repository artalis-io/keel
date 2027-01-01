# TLA+ models

Model-checked state machines of KEEL, kept in step with the code they model. One directory per model:
the spec (`<Spec>.tla`), its TLC configs (`*.cfg`) and its reviewed base (`model-sync.txt`). A model
may hold several modules (an abstract module and the refinements that instance it, as
`completion_retire` does): each config then names its root module in a `\* module: <Name>` line, every
module of the directory is copied next to the run, each module carries its own `Models:` block, and
`model-sync.txt` records every module.

| Target | What it does | Needs |
| --- | --- | --- |
| `make check-tla` (`check-tla-full`) | **The full qualification.** Runs TLC over every config of every model, negative controls and witnesses included. CI runs it on a pull request or push to `main` whose scope requires it, nightly, on every push to a `release/**` branch and on manual dispatch (see [Tiers](#tiers)). Required before a release. Each config's leading `\* expect:` line must hold: `ok` (completes, no error), `invariant <Name>` (exactly that invariant violated), `temporal <Name>` (that one property violated) or `action <Name>` (that one action property, a refinement, violated). For a violation, every `\* trace:` token must name a step of the counterexample: a `State N:` step, or the step that closes a liveness lasso (`Back to state N:`). A parse error, a tool failure, a timeout (`TLC_TIMEOUT`, default 600 s per config, or the config's own `\* timeout: <seconds>` allowance when larger) or any other outcome fails it. | A JDK 11+ (`JAVA`). The first run needs network to fetch the jar. |
| `make check-tla-subset` | **The subset**, the fast verification tier: a bounded subset of the full tier, run by CI on every pull request and push to `main` that does not run the full tier, and for fast feedback while editing. Never a substitute for the full tier where that is required. A model with a `tiers.txt` manifest runs only its `subset` configs; a model without one runs every config. It does not check the claims the manifests list `full-only` (see [Tiers](#tiers)). Same per-config checks as `check-tla`. | As `check-tla` |
| `make check-tla-manifest` | Validates the manifests and the coverage record without TLC (both TLC targets do this first; see [Tiers](#tiers)). | POSIX sh, awk |
| `make check-tla-record` | Rewrites `coverage.tsv` and each `tiers.txt` coverage matrix from the configs, after a reviewed change. A tombstone still needs its line in `coverage-waivers.txt`. | POSIX sh, awk |
| `make check-tla-scope` | Prints `full` or `subset`, with the reasons, for the change from `TLA_BASE` (default `origin/main`) to the working tree: whether it needs the full tier (see [Tiers](#tiers)). `TLA_LABELS` passes pull request labels. | POSIX sh, git |
| `make check-tla-selftest` | Checks the manifest and coverage validation on generated fixtures (a demotion, a dropped config and property, an identity change, a TLS-keyed hold, a hand-edited record against its base, the property floor) and that a canary log line of a temporal check on the current (partial) state space is caught, then runs the checker over `tools/tla_fixtures/`, once with one job and once with four: a step that appears only in a lasso's `Back to state` line counts; a trace naming a step the counterexample lacks fails and its log is kept; each run parses TLC's standard modules from its own directory and runs `-workers 1 -fp 0 -seed 0` (with `-lncheck final`); the four runs overlap, and a fast config that finishes before a slow one still prints after it; a run writes its completion marker only after every config has a verdict, an interrupted run writes none, and `--verdict` reports COMPLETE-PASS, FAILED and INCOMPLETE. Then the scope decision's rules over prepared inputs and over a git fixture (`tools/tla_scope.sh --selftest`). | As `check-tla`, and git |
| `make check-tla-sync` | Dependency-free drift gate (see below), with its selftest. | POSIX sh |

TLC is `tla2tools.jar` **v1.7.4**, SHA-256
`936a262061c914694dfd669a543be24573c45d5aa0ff20a8b96b23d01e050e88`. It is pinned in
`tools/check_tla.sh` and verified on every run, whether it comes from `KEEL_TLA_JAR`, from the cache
(`KEEL_TLA_CACHE`, default `~/.cache/keel-tla`), or from a fresh download. Every run is TLC
`-workers 1 -fp 0 -seed 0 -lncheck final`: one checking thread, a fixed fingerprint polynomial and a
fixed seed (TLC picks both at random by default), and temporal properties checked once, on the whole
state space. By default TLC also checks them during the search, on the part of the state space found
by then, at times its clock sets, so a temporal counterexample depended on how fast the run went (the
machine, its load, the job count); a log that shows such a partial check fails its config. A
config's outcome, state counts and counterexample therefore do not depend on the job count or the
run. The opening lines of a run print the tier, the job count, the heap, and the TLC and
JDK versions.

## Tiers

There are two tiers, and only one of them is a qualification.

- **Full qualification** (`make check-tla`, `check-tla-full`, `--tier full`): every config of every
  model, negative controls and witnesses included. It is the evidence a release rests on, and must
  pass before a release.
- **Subset**, the fast verification tier (`make check-tla-subset`, `--tier subset`): a bounded subset
  of the full tier. Passing it says that the subset's configs got their expected outcomes, nothing
  more. It never substitutes for the full tier where the full tier is required. A model's `tiers.txt`
  names what the subset leaves to the full tier (`full-only` lines), with the reason.

**When CI runs what** (`.github/workflows/tla.yml`):

- **Every pull request**, whatever it changes (no path filter), and every push to `main`: the
  model-sync and source-correspondence gates (`make check-tla-sync`), the coverage-manifest
  validation against the base commit's record (`make check-tla-manifest`), the verification
  infrastructure self-tests (`make check-tla-selftest`), and one TLC tier: the subset, or the full
  tier when the scope requires it.
- **The full tier instead of the subset**, on a pull request (and a push to `main`) when
  [`tools/tla_scope.sh`](../../tools/tla_scope.sh) decides `full` (its rules, each justified there):
  a TLA+ specification changes; model configurations, properties, fairness assumptions or bounds
  change (they live in the `.tla` and `.cfg` files); the verification tooling, the workflow or the
  tier definitions change (`tools/check_tla*.sh`, `tools/tla_scope.sh`, `tools/tla_fixtures/`,
  `tla.yml`, the Makefile's TLA lines, `tiers.txt`, `coverage.tsv`, `coverage-waivers.txt`); the
  model-sync record or a correspondence note changes; a modeled-contract document changes; or
  production changes materially affect a modeled lifecycle or invalidate an existing correspondence
  argument. For production code the source-correspondence mechanism is authoritative, not a path
  filter: the scope asks `check_tla_sync.sh --changed-since` whether the spec or any file a
  `Models:` block names differs from the base commit's `model-sync.txt`, and any difference requires
  the full tier (a modeled file that changed also fails `check-tla-sync` until it is re-recorded with
  a semantic correspondence note, which is itself a record change). A production change that affects
  a modeled lifecycle through code no `Models:` block names is the reviewer's call: the `tla-full`
  label requires the full tier.
- **Documentation-only changes** do not require the full tier unless they change a modeled contract.
  The documents that state one: every section of a `verification/**.md` except those `tla_scope.sh`
  lists as doc-only (today: how to run TLC, how to use the sync gate, history, follow-ups), and the
  contract documents the models check (`docs/contracts/async_lifecycle.md`,
  `early_rejection_drain.md`, `streaming.md`, `docs/architecture/invariants.md`, and any
  `docs/**.md` a model directory cites).
- **Nightly**: the complete full tier, negative controls included.
- **Release qualification**: the full tier on the exact candidate tree, on every push to a
  `release/**` branch and on manual dispatch on a given ref (input `tier`, default `full`). The job
  summary records the commit and tree hash.

Each TLC job runs in its own temporary directory under `$RUNNER_TEMP` (its `TMPDIR`, failure logs and
completion marker), kept as the job's artifact. The full job has an 80-minute timeout and its TLC step
a 70-minute one (the subset: 60 and 50), so an overrun fails the step and the final verdict step still runs. The runner
writes its completion marker (`KEEL_TLA_DONE`) only after every config produced a verdict; a config
without a verdict also fails the run itself. The verdict step (`check_tla.sh --verdict`, run whatever
happened before it) writes one of these to the job summary and fails the job unless it is the first:

- **COMPLETE-PASS**: every config of the tier produced a verdict and got its expected outcome.
- **FAILED**: every config produced a verdict, and some did not get their expected outcome.
- **INCOMPLETE (timed out or cancelled)**: no marker, or one that does not cover every config. A
  timeout is an incomplete run, never a success.

When the scope requires the full tier, the subset job is skipped: the full tier runs every config,
the subset's included, so no coverage is lost, and the subset never stands in for the full tier.

**The required check.** Mark only the `tla-verdict` job ("TLA+ verdict") required in branch
protection. It runs after `gates`, `subset` and `full` whatever their outcome (`if: always()`) and
passes only when the gates succeeded and the tier the scope requires ended COMPLETE-PASS (its job
succeeds only then), with the other tier skipped (`tools/tla_scope.sh --aggregate`). A skipped tier
is accepted only when the scope did not require it; a required tier that was cancelled or timed out
is INCOMPLETE and fails the check. The other jobs are not marked required: GitHub counts a skipped
required job as passing.

Models without a `tiers.txt` (today `async_op`, `h2_linger`, `server_teardown`) run every config in
both tiers. `http1_reuse/tiers.txt` places each config in `subset` or `full` and records its measured
runtime; see [its Tiers section](http1_reuse/README.md#tiers) for what its subset leaves out.

Before TLC runs, every invocation (and `make check-tla-manifest`) validates:

1. **The manifest.** Every config is in exactly one tier. Every claim a config makes is made by a
   subset config or stated `full-only <claim> <reason>`, and no full-only line is stale. A claim is
   `holds <Prop>@<axes>` (an ok config checks `<Prop>` under that assignment of the manifest's `axes`
   constants, `Model` and `Tls` for `http1_reuse`, so a hold under completion with TLS is its own
   claim), `control <Config>` (a negative control, by name) or `reach <W_Prop>` (a witness). Whatever
   the full-only lines say, every property some config holds must be held by a subset config, and
   every property some control expects violated must be expected violated by a subset control. A
   config that expects a violation other than a witness must be named `MC_Buggy_*`, `MC_Defect_*` or
   `MC_Limit_*`, and a witness `*Witness*`. The coverage matrix block in `tiers.txt` (each property:
   the subset and full-only configs that hold it or expect it violated) must be the one the configs
   give.
2. **The coverage record** [`coverage.tsv`](coverage.tsv): one row per config of every model, with
   its tier, expected outcome, specification, axes and checked properties. It must equal the merge of
   its base with the current configs. The base is the committed record, or `KEEL_TLA_COVERAGE_BASE`:
   CI passes the record of the pull request's base commit (or the previous `main` commit), so the
   record cannot be edited by hand to hide a change. The merge keeps a tombstone when a config leaves
   the subset (`demoted`), when a config is removed (`dropped`), and when a config stops checking a
   property (the `lost` column). Each tombstone needs its reasoned line in
   [`coverage-waivers.txt`](coverage-waivers.txt) (`demoted|dropped <model>/<Config> <reason>`,
   `lost <model>/<Config>:<Prop> <reason>`), and each line there needs its tombstone. A config's
   expected outcome, specification and axes are its identity: changing them fails; add a config under
   a new name and drop the old one.

The record also keys each config's `\* trace:` steps (a change is an identity change). In a run over
every model, a model whose directory or spec is gone is dropped row by row. What the record does not
key: a config's bounds and its constants other than the axes; a bound change shows in the `.cfg` diff
only, and the bounds written in `tiers.txt` are notes, not checked. A `holds` claim is keyed by
`Model` and `Tls` only, not by the design variant (main or a `Fixed_*` design), and a `reach` claim by
its witness property only: a config whose claims another subset config makes (same property, model
and TLS setting) can sit in the full tier without a full-only line, as `Fixed_Expire_RT` and 11 main
witnesses do today; the per-config record still catches it leaving the subset.

"Required before a release" is a policy: the workflow runs the full tier on `release/**` pushes and on
a dispatch, but no release target depends on a green full run. A failure on a push to `main` or
nightly is reported after the merge.

To change a tier: edit `tiers.txt` (and the `.cfg` files), run `make check-tla-record`, add the
`coverage-waivers.txt` lines it asks for, and review the `coverage.tsv` diff with the change.

## Running TLC in parallel

The configs are independent, so both tiers run several TLC processes at once. Each one runs in its
own working directory with its own `java.io.tmpdir`. TLC extracts its standard modules
(`Naturals.tla`, ...) into that tmpdir, and two runs that share one (the default, `/tmp`) can overwrite
each other's copy while the other is parsing it.

A worker claims a config with the shell's exclusive create (`set -C`, an `O_EXCL` open), so each
config runs exactly once. Not with `mkdir`: Rust coreutils' `mkdir` (on Ubuntu 26.04 and the hosted
runner) exits 0 when it loses a creation race, and workers starting together ran the first config
several times at once. Each run also gets a fresh directory (`mktemp -d`) for its log, its tmpdir
and TLC's metadir, so no two runs ever share one. `check_tla.sh --selftest` checks both, with a
`mkdir` on `PATH` that exits 0 for an existing directory.

| Knob | Default | Meaning |
| --- | --- | --- |
| `TLC_JOBS` (or `--jobs N`) | one per CPU, at most one per 1280 MB of 3/4 of the RAM, at most one per config | TLC processes at a time. `TLC_JOBS=1` runs them one by one. |
| `TLC_HEAP_MB` | 3/4 of the RAM / jobs, less 256 MB, capped at 1/4 of the RAM. On Linux "the RAM" is `MemAvailable` when that is lower than `MemTotal` | Each process's `-Xmx`. |
| `KEEL_TLA_LOGS` | a fresh `keel-tla-failed.*` directory under `$TMPDIR`, named in the output on a failure and removed when nothing failed | Where each failing config's directory is kept: its full `tlc.log`, its spec and cfg, and any trace file TLC wrote. |
| `TLC_TIMEOUT` | 600 | Seconds per config, as a whole number with no unit suffix (`600`, not `10m`). A config that needs more on the CI runner states its own allowance in a `\* timeout: <seconds>` line, which replaces a smaller `TLC_TIMEOUT` for that config only (`TLC_TIMEOUT=0` still means no bound). |

Each verdict line ends with the config's wall time.

**Output order.** Verdicts print in config order: models, then their configs, sorted bytewise. That
order does not depend on which run finishes first. A verdict prints once every verdict before it has
printed, and the classification of each config is exactly the sequential one. A run whose worker dies
without a verdict counts as a failure, and any failure exits nonzero.

**Sizing.** Each process runs TLC with `-workers 1`, which is one checking thread, plus the JVM's GC
and JIT threads, mostly idle. So the CPU bound is one process per CPU. Memory is the other bound. A
JVM's default heap is 1/4 of the RAM, so on a 16 GB machine four processes at their default could
grow to 16 GB of heap together. Each process therefore gets an explicit heap that keeps the total
inside 3/4 of the RAM, allowing 256 MB of JVM overhead each. On Linux the RAM counted is what is
available, not the total: sized from the total on a host where other work held most of the memory,
four heaps outgrew it and the kernel's OOM killer ended a run (exit 137). A smaller heap does not change results:
TLC's fingerprint set and state queue spill to disk.

The makespan is bounded by the slowest config, not by the total (`async_op/MC_Progress`, about 180 s
on the host below).
The measured times of both tiers are in [the http1_reuse Tiers section](http1_reuse/README.md#tiers).
The GitHub workflow (`.github/workflows/tla.yml`) runs each tier as one job with the defaults: on
`ubuntu-latest` for a public repository (4 vCPUs, 16 GB), that is 4 jobs with about a 2.7 GB heap
each. It uploads the job's run directory (the output, the completion marker and `KEEL_TLA_LOGS`) as an
artifact, whatever the outcome.

## Keeping a model in sync

Each spec opens with a `Models:` block. Each line names a source file, then the symbols in that file
the spec abstracts (functions, fields, macros), never line numbers. `make check-tla-sync` checks two
rules:

- **S1:** every cited symbol still occurs, as a whole word, in its file. A rename or removal fails the
  gate until the spec is updated.
- **S2:** the spec and every modeled file match the checksums in `model-sync.txt`. When a modeled file
  changes, review the model against the change, then re-record the base, naming every changed file
  with its own reason:

  ```sh
  tools/check_tla_sync.sh --record h2_linger \
      'src/protocols/http/http_server_core.c=<how the spec covers it, or why the model still holds>'
  ```

  - If the spec changed too, the note is `spec updated: <reason>`.
  - Otherwise it is `model unchanged: <reason>`.

  The record step refuses a changed file without a reason, even when the spec changed in the same
  commit: a spec edit (whitespace included) never vouches for the code that changed with it. Each
  reason stays in `model-sync.txt`, so the decision shows in the diff. A change in effect ordering or
  synchronization needs this review even when no symbol changed.

  Whole files are checksummed, not just the cited functions. That keeps the gate dependency-free and
  robust, at the cost of churn: any edit to a modeled file, a comment included, asks for a re-record
  with a reason.

## Formal-coverage gaps

Behaviour the models assume rather than verify, recorded here for a later formal-coverage
assessment. `coverage.tsv` lists configs and their properties only, and `coverage-waivers.txt` only
explains its tombstones, so a gap with no config is listed here.

| Gap | Model-verified | Native-tested | Mutation-checked | Caller obligation |
| --- | --- | --- | --- | --- |
| Execution-transfer frame authority: `kl_http_server_exec_transfer_in` / `_out` carry the calling thread's innermost frame (a thread-local) to a hand-off thread and back | nothing: every model has one execution context and no hand-off thread; `async_op` and `http1_reuse` assume the hand-off | the install, the restore (an empty context, repeated rounds, two servers), the refusal of an unannotated thread, and, for every ordering of two nested hand-offs (an inner or outer one from a server in no frame, and both from the thread's own server, included), the right frame, none, or the thread's own earlier frame, never a stale one: `test_http_async` (`async_exec.*`) | when the mechanism changed: no restore on `_out`, no check before it, no install on `_in`, a NULL install for a server in no frame, no restore on a frame's exit (no in-tree harness) | balanced calls (one `_out` per `_in`, same thread, its value, reverse order); a synchronized hand-off with the loop thread blocked. An `_out` never made, or made on another thread, is not detected |
| A buffered response write after its slot's release: `kl_internal_http_conn_release` frees the slot's response (`kl_http_response_free`: no header buffer, `hdr_cap` 0) until the next request sets it up again. Before the hardening, a header write in that window reached `hdr_append` with a capacity of 0 (on glibc it left `hdr_buf` naming freed memory and poisoned the slot for its next tenant; on macOS it did not return). Hardened (done): the head and body setters refuse a released response before anything changes (`kl_internal_http_response_released`, src/protocols/http/http_response_internal.h; `hdr_append` keeps the same check as defence in depth), and `kl_http_response_reset` allocates the header buffer again, so the write is a refused, lost write (`kl_http_response_stream_on_writable` still records its callback, which no released response fires) | the situation only: `slot_pool`'s `MC_Witness_ResOnFreed` reaches the write attempt; the refusal is not modelled (the model does not depend on it) | `test_http_response` (`response_released.*`): every setter on a freed response is refused with no allocator call, a reset afterwards gives a whole response, a second free is harmless, the default allocator survives the misuse and a reuse | none | the pointer is not kept past its request (include/keel/async.h, "Three authorities"); a kept one now meets a refused write on a released slot, and still reaches a later request's response (`MC_Witness_ResABA`) |
| An HTTP/2 stream whose response failed (a failure the response layer records, `kl_http_response_stream_fail`) is reset once and its producer told once while its connection stays open, whether or not the session is pulling it (a deferred stream); and a pull that answers -1 before Keel's flush submits the reset leaves the reset to the session (`h2_cb_read_body` drops the stream's pending `reset_due`, src/protocols/http2/http2_server.c): a duplicate RST_STREAM window found by code review; not reproduced | nothing: no model has a stream failure or `read_body`; `server_teardown`'s `StreamReset` allows a stream's close at any tick while it is open but states no liveness, so the eventual reset of a failed stream is not checked | `test_http2` (`h2_stream_error.*`: every failure site deferred and pulled, two failures of one stream, HEAD, `pull_before_the_flush_*`), `test_http_response` (`stream_error.*`), `integrations/http2/nghttp2/tests/e2e_h2_stream_error_notify.c` (a real nghttp2 client, including a stream alone on its connection) | dropping the helper call at each failure site; a sink fail op that does not schedule the flush (caught by the lone-stream e2e only); dropping the `reset_due` clear in `h2_cb_read_body` (`pull_before_the_flush_*`) | none |
| An HTTP/2 stream's abort agrees with its close notification: `kl_http_response_stream_abort` is refused (-1, nothing changed) once the end of the stream's body has been handed to the session (`eof_sent`: `read_body` answered the end, a HEAD stream's at its begin), so an accepted abort always closes with `completed` 0 and a clean close after END_STREAM reports 1 unless the stream failed (`h2_sink_abort`, src/protocols/http2/http2_server.c; the failure case is the next row). Before, an abort after END_STREAM was accepted and queued a reset, and a clean close reported first said `completed` 1 | the property, not the boundary: `server_teardown`'s commit configs (`MC_Commit_*`) include the abort in `H2Fail` and check `FailureFinal` (a failed lifetime is never reported delivered; control `CommitOkAfterFail`); the model has no `eof_sent`, so the refusal at it is the enforcing code it assumes (`server_teardown/README.md`, guard to code) | `test_http2` (`h2.abort_is_refused_once_the_ended_body_went_out`: after END_STREAM with the request body still arriving, a HEAD stream, an ended stream still buffered, which stays abortable, and an accepted abort whose clean close arrives before the reset is flushed, which reports `completed` 0) | dropping the `eof_sent` check in `h2_sink_abort`; refusing at `body_end` instead; exempting a HEAD stream | none |
| A failed HTTP/2 stream is never reported completed: `h2_cb_on_stream_reset` passes `completed` 1 only when the end of the stream's body was handed to the session (`eof_sent`), the session reports the close with error 0, and the stream has not failed: no reset submitted (`res.stream_error`, which the flush sets when it submits one and the response layer sets for every failure it records) and none still owed (`reset_due`: the flush that would submit it has not run, or found the session failed) (src/protocols/http2/http2_server.c). Before, a request body refused after the end was handed over (`h2_refuse_begun`: a body reader's refusal, `max_body_size`, a refused lazy reader) reset the stream, yet a clean close reported before that reset went out said `completed` 1. Whether a real nghttp2 session reports that clean close before the reset (the refused DATA also carrying END_STREAM) is unverified; the mock session reproduces the order. A HEAD stream marked failed (a write refused as invalid) is never reset and now closes with `completed` 0 as well | the failure test, in `server_teardown`'s commit configs (`MC_Commit_R`, `_C`, `_Mixed_R`): `StreamReset` reports a stream delivered only through `CanOk`, whose `out = "none"` is `!res.stream_error && !reset_due`, and `FailureFinal` holds; control `MC_Buggy_CommitOkAfterFail` (the test dropped). Not modelled: `eof_sent` and the error code (left free), and the split between a reset owed and one submitted. The correspondence holds in one direction only: `h2_cb_read_body` clears `reset_due` without setting `res.stream_error`, so safety there rests on two assumptions on the session: it does not pull a body after the pull that answered its end (`eof_sent` stays 0 for that stream), and its own reset closes the stream with a nonzero error code (`server_teardown/README.md`, "HTTP/2 stream response commit") | `test_http2` (`h2.a_body_over_the_limit_after_the_end_went_out_closes_not_completed`, `_its_reader_refuses_`, `_whose_reader_is_refused_`, `_on_a_failed_session_` (`reset_due` alone); `h2.head_refused_body_after_reset_went_out_closes_not_completed` (a HEAD stream, its reset submitted); `h2.a_reset_after_the_end_went_out_closes_not_completed` (an unfailed stream the client resets after END_STREAM); `h2.a_clean_close_before_the_end_went_out_closes_not_completed` (an unfailed stream closed cleanly before its end was handed over); `h2.a_clean_close_after_the_end_went_out_still_reports_completed`: a body accepted whole, a HEAD stream, a stream ended while its body was still arriving and then accepted; `h2_stream_error.a_head_compressed_stream_completes_without_the_codec`, `h2_stream_error.a_head_stream_legacy_invalid_write_fails_without_a_reset`) | restoring `eof_sent && error_code == 0` (every refusal test and the HEAD compressed test); dropping the `reset_due` term (the failed-session test only); dropping the `res.stream_error` term (every refusal test but the failed-session one, and the HEAD compressed test); exempting a HEAD stream from the `res.stream_error` term (the HEAD tests); dropping the `error_code == 0` term (the reset-after-the-end test); dropping the `eof_sent` term (the clean-close-before-the-end test); `answered` in place of the failure terms (the clean-close test and earlier ones); never reporting `completed` 1 (the clean-close test and five earlier ones) | none |
| No HTTP/2 stream begins during its connection's release: `h2_streams_release_all` seals every in-use stream (`stream_ended`), begun or not, before its notification pass, so a close notification that reaches an unbegun sibling (through a response pointer kept outside the stream ownership rule) has its `kl_http_response_begin_stream` refused (src/protocols/http2/http2_server.c). Before, only streaming streams were sealed: the begin was accepted, and a sibling at a lower slot was then released with no close notification | assumed: `server_teardown`'s `CbBody` has no begin step and `SessSeal` seals the open owed streams; the code enforces the omission (server_teardown README, "Not modelled") | `test_http2` (`h2.release_refuses_a_begin_on_an_unbegun_sibling_at_a_lower_slot` / `_at_a_higher_slot`) | restoring the `streaming` condition in the seal loop of `h2_streams_release_all` (both cases); merging the seal and notify loops (the higher-slot case only) | none: reaching another stream is already outside the ownership rule |
| A request head refused at READING (`reject_head`: a 400 for a head the parser refuses, a 431, a partial-head 408) on the completion driver: the answer is queued, then the connection drains or closes | by abstraction only: `comp_conn` has no reject outcome for a READING receive (Timeout408 and Dispatch "close" stand in for it; the drain itself is `h2_linger`'s) | `test_http_split_request` (`te_*_is_refused_*`), `smoke_pollcomp` (431), `test_timeout` (partial-head 408) on the completion lanes | the refusal and the 400 (A1's regression tests) | none |

## h2_linger: the HTTP/2 (and HTTP/1.1) lingering half-close

`h2_linger/H2Linger.tla` models one server connection from the moment it enters the drain
(`KL_HTTP_CONN_DRAINING`) after its last output. That covers the TLS close_notify, the half-close,
the bounded discard of what the client still sends, the deadline, the release and server teardown.
It does this on both event models: readiness (`Model = "R"`) and completion (`Model = "C"`). The
spec's `Models:` block and action map tie each action to its source symbol.

### Properties

| Property | Kind | Meaning |
| --- | --- | --- |
| `EndedAtMostOnce` | invariant | the slot is released (or torn down) once |
| `NoReleaseWithOp` | invariant | a completion slot never returns to the pool with an op still posted |
| `NoLateCallback` | invariant | no event or completion acts on a released slot |
| `NoCNAfterShut` | invariant | close_notify is never written after the send side is shut |
| `AlertNotDropped` | invariant | a pending close_notify is dropped only by the deadline or the client's end |
| `PendingReadinessOnly` | invariant | only readiness has a pending (socket-refused) alert |
| `TailNotCut` | invariant | no deadline check (the sweep's, or the drain receive's) cancels queued output that moved since the progress was last counted |
| `Termination` | temporal | every behaviour ends the connection (`<>Terminated`), under the fairness below |

### Configs

| Config | Expect | Pre-fix behaviour it selects | Implementation regression test |
| --- | --- | --- | --- |
| `MC_R_FALSE`, `MC_R_TRUE`, `MC_C_FALSE`, `MC_C_TRUE` | ok, every property above | (the fixed model; `_TRUE` = input already complete) | |
| `MC_Buggy_ReleaseRepeatsCN` | `NoCNAfterShut` | the release or teardown writes close_notify again after the half-close | `h2.a_done_tls_session_lingers_on_the_servers_loop` (one shutdown per connection) |
| `MC_Buggy_CompleteIgnoresPending` | `AlertNotDropped` | a complete drain closes at a would-block read over a pending alert | `h1_tls_drain.a_complete_drain_waits_for_its_refused_close_notify` |
| `MC_Buggy_NoGenGuard` | `EndedAtMostOnce` | the dispatch acts on an event captured before the slot's release | |
| `MC_Buggy_DeadlineNoOpCheck` | `NoReleaseWithOp` | the completion deadline returns the slot with ops posted | |
| `MC_Buggy_DeadlineWaitsForAlert` | `Termination` | the readiness deadline waits for an alert that never goes | `h2.a_close_notify_refused_until_the_deadline_ends_in_one_bounded_release` |
| `MC_Buggy_DeadlineIgnoresProgress` | `TailNotCut` | the completion deadline counts from the linger's start only (no `kl_internal_http_conn_drain_restart`) | `h2.a_slow_reader_gets_the_queued_tail_of_a_done_session` |
| `MC_Buggy_RecvClosesOverTail` | `TailNotCut` | the drain's receive checks the deadline without counting progress, and releases over the queued output | `h1_tls_drain.a_send_that_moved_restarts_a_drain_whose_output_is_queued` (the rule); no live test (see below) |
| `MC_Witness_*` | the named `W_*` | reachability witnesses: the disputed states exist (a pending alert at the deadline, a closing slot with a send posted, the writable-tries cap, a stale event, queued output that moved when the deadline passes) | |

**`TailNotCut` mirrors the guard; it is not a real-time property.** `progress` means that a send moved
since the progress was last counted (`send_progress` past `comp_progress_seen`). It does not mean
that the client is still reading now. The invariant says that no deadline check cancels queued output
while uncounted progress is pending. Whether a real client then gets its tail also depends on how
often the backend reports progress (see `docs/contracts/early_rejection_drain.md`: on IOCP, only when
a send completes) and on the sweep's cadence. The live regression tests cover that, on a real socket.

`MC_Buggy_RecvClosesOverTail`'s order (a receive that lands after the deadline passed between sweeps,
over output that moved) did not reproduce on a live pollcomp socket. Partial sends there keep the
loop sweeping, so the deadline is restarted right after any movement. The rule it guards is tested
directly instead.

The trace check of `MC_Buggy_DeadlineIgnoresProgress` requires the steps `Enter`, `CSendProgress`,
`Tick` and `CSweepDeadline`. That is the order the regression test drives on a real socket: the
session finishes with its output queued, the client reads part of it, the deadline passes, and the
sweep cancels the rest.

### Bounds

One connection slot. `Tries = 8` (`KL_HTTP_TLS_SHUTDOWN_TRIES`). `Q = 3` pieces of output queued
ahead of the half-close, so the client can make progress twice before the last piece. `comp_gen` is a
single bit, which is enough for one batch's stale event. The fixed configs explore a few hundred
distinct states each, and the whole set runs in about 10 s.

### Fairness and clock

Weak fairness for linger entry, for time (`Tick`: the deadline eventually passes), and for the loop
(the sweep, the dispatch of a captured event). Also for a cancelled op's completion: the backend's
cancel contract is that a cancelled op completes (`completion_retire`'s conditional liveness
`CancelledRetires`: pollcomp; IOCP since #563; io_uring since #565). There is **no** fairness for
the client. It may never read, never send and never close, which is exactly the case the deadline
exists for, and there is none for server teardown either. Time is one boolean, "the deadline has
passed". It stands for the linger deadline (`drain_deadline_ms`) and for the idle timeout of a
connection closing after its output. A restart (`kl_internal_http_conn_drain_restart`, or
`last_active_ms = now`) sets it back. Restarts are bounded by `Q`, because each needs a send that
moved, so `Termination` holds with an unfair client.

### Not modelled

- More than one connection, the listener and pool exhaustion.
- Partial alert records. KlTls reports no partial progress, and the release's 1 + 4 shutdown retries
  are one step. A client that receives part of an alert record and then the FIN reports what it
  reports for no alert at all: OpenSSL 3 says "unexpected eof while reading" for every prefix.
- Byte counts. The linger's cap is a nondeterministic "stopped" choice. Queued
  output is `Q` pieces, not bytes.
- The drain's byte budget as an end. `CRecv`'s nondeterministic "stop" covers only the linger's cap
  (reading stops, the drain stays). A rejection drain that exhausts its budget, and so closes after
  its output (`comp_drain_ingest_closed`'s other branch), is not modelled.
- The HTTP/2 session itself (frames, streams, GOAWAY). The model starts where the session is done or
  timed out; the paths that get there (`h2_finish_done` and its callers) are cited in `Models:` so the
  drift gate covers them.
- The sweep's HTTP2 branch, including its skip of a `comp_closing` connection. That skip is covered by
  its unit test, `h2.the_sweep_leaves_a_closing_connection_alone`, **not** by this spec.
- TLS versus plaintext in the drain's receive. Both branches of `comp_on_read` count progress first,
  then release at once when the deadline still passed (`comp_drain_ingest_closed`) and close after
  the output on any other end, so `CRecv` is one action for both. `BugRecvClosesOverTail` selects the
  receive that did not count progress first.
- How often progress is reported (per partial send on io_uring and pollcomp, per completed send of at
  most 256 KiB on IOCP).
- The idle rule that ends an HTTP/2 connection whose session is idle while output is still queued.
- The readiness kernel send buffer. On readiness a session is done only once the kernel took its
  output, so the queue has no readiness counterpart.
- Wall-clock granularity: sweep cadence, and the loop's wait of up to one second.

## server_teardown: stop, drain and kl_http_server_free

`server_teardown/ServerTeardown.tla` models the stop (plain or drained, with its claim and deadline),
the run returning, and `kl_http_server_free` step by step on both event models, with each terminal
callback (`on_cancel`, WebSocket `on_close`, an HTTP/2 stream's close) acting in its own step. The
drain deadline bounds the run, not each connection: the model checks that the run returns by the
deadline, and shows a connection still open when it does. Properties, configs, bounds and what is
not modeled are in [server_teardown/README.md](server_teardown/README.md).

## The response commit across the models

The response-commit contract (`docs/contracts/streaming.md`, "A committed response refuses every
change") is checked by two models, each on its own protocol, at the code's commit points:

| Property | HTTP/1.x (`http1_reuse`, readiness and completion, plaintext, not HEAD) | HTTP/2 stream (`server_teardown`, readiness and completion) |
| --- | --- | --- |
| (a) configuration immutable once committed (`ConfigFrozen`) | `MC_Main_Commit_RP` (subset), `_CP` (full); control `CommitNoGate` | `MC_Commit_R`, `_C`, `_Mixed_R`; control `CommitNoGate` |
| (b) commitment monotonic within a response lifetime (`CommitMonotone`) | the same; control `CommitUnmark` (a connection's end clears it) | the same; control `CommitFailUnmark` (a stream's failure clears it) |
| (c) a refusal transfers and releases no ownership (`OwnershipKept`) | the same; controls `CommitRelease`, `CommitTransfer` | the same; controls `CommitRelease`, `CommitTransfer` |
| (d) what is handed to an output is committed then (`HandoffCommitted`) | the same; control `CommitNoMark` (the application's own `kl_http_response_send`) | the same; control `CommitNoMark` (`h2_submit_response`) |
| (e) commitment kept apart from delivery and terminal failure (`FailureFinal`, and failure keeping the commit under (b)) | a transport failure keeps the commit (b); delivery is not modelled | `FailureFinal` (the code: `h2_cb_on_stream_reset` reports `completed` only for a stream with no reset owed or submitted, `!reset_due && !res.stream_error`, so every failure, `h2_refuse_begun` after a delivered end included, closes with `completed` 0; see `server_teardown/README.md`); control `CommitOkAfterFail`; witness `CommittedFailed` |
| fresh lifetime after legitimate reuse | `MC_Witness_FreshAfterCommit` (`conn_keepalive_reset`, a slot's next connection) | `MC_Witness_FreshStream` (a stream slot's next stream) |
| a refused setter reachable | `MC_Witness_CommitRefused` | `MC_Witness_CommitRefused` |

The new commit invariants hold largely by construction (each step applies the refusal, the mark and
the outcome rule itself); what the models add is the step-to-code mapping, the order inside the
composite steps, and that no teardown or connection-end step clears the commit
(`server_teardown/README.md`, "What the five invariants check").

Outside every model, left to the tests (`tests/protocols/http/test_http_response_commit.c`,
`tests/protocols/http2/test_http2.c`): the bytes (that output already accepted is not disturbed),
field-level immutability (the models keep a configuration version), HEAD and TLS on both protocols, the
bytes of an HTTP/1.x begin that fails part way (its commit is modelled: the code commits it, failed, once
any byte of its head may have left, or changes nothing a fallback sees, which is the models' atomic
begin taken or not taken; that the peer then gets only the partial head is a test's), the h2c
upgrade's stream 1, and the narrower keep-alive guard `conn_head_committed`.

## The access log across the models

The access log contract (`KlHttpAccessLogFn`, `include/keel/http_server.h`;
`docs/contracts/streaming.md`): every HTTP/1.x response whose head was committed is logged exactly
once, with its committed status and an outcome (COMPLETED: the transport accepted all of it; FAILED:
committed, not completed); a response never committed is not logged. Two existing models carry it,
with no model of its own:

| Property | `http1_reuse` (one connection, readiness and completion, plaintext and TLS) | `server_teardown` (the server's teardown, readiness and completion) |
| --- | --- | --- |
| at most one entry per response | `LogOnce`: `MC_Main_AccessLog_RP` (subset), `_CP`, `_RT`; control `LogDouble` | `AccessLogOnce`: `MC_Alog_R`, `_C`, `_Mixed_R`; control `AlogDouble` |
| only a committed response is logged | `LogCommitted`; control `LogUncommitted` | `AccessLogCommitted` (by the guard; control in `http1_reuse`) |
| outcome: COMPLETED never for a failed send, FAILED never for a finished response | `LogOkNotFailed`, `LogFailNotCompleted`; controls `LogOkFail`, `LogFailFinish` | not modelled (the outcome is `http1_reuse`'s) |
| logged iff committed, by the lifetime's end, the connection's end or the free | `LogAtEnd`; controls `LogNoReset`, `LogSkipEnd` | `AccessLogComplete` (in flight at the free); control `AlogSkipFree` |
| the free's entry runs while the event context and the request's buffers are alive | (the free is one step, `FreeEnd`) | `CallbacksWhileLoopAlive`, `AccessLogRequestLive`; controls `AlogLate`, `AlogAfterPool` |
| reachable | witnesses `LogFailedSend`, `LogInFree`, `LogDeferred`, `LogSecond` | witness `AccessLogInFree` |

Left to the tests (`tests/protocols/http/test_http_access_log.c` and the TLS suites): the status
value, `body_bytes`, the readiness release's COMPLETED for a response a handler's own send had put
out whole (as a buffered body and as a file), HTTP/2 and WebSocket (never logged), and that the
callback's arguments are readable (ASan runs). The driver finish's FAILED for output still pending in
the drain is defensive code that no known driver and no test reaches (`conn_finished_outcome`).

## dispatch_carry: one drive of held input per connection per iteration

`dispatch_carry/DispatchCarry.tla` models the server loop's iteration over several connections whose
TLS engines hold pipelined requests or a request body's rest: the carry pass the server implements
(`Carry = TRUE`) and, for the negative controls, held input driven inside the frame that answered
or resumed (`Carry = FALSE`), with the pre-wait callbacks and the due check that must come last before the wait.
It checks the per-iteration HTTP/1 head bound (`TurnBound`), per-connection order, that no head
dispatch or body continuation runs in a callback frame, that nothing a resume leaves to the loop runs
in the iteration the resume was made in, a suspension completed in its own handler's frame included
(`DeferredToNextPass`, `SubsequentIteration`), and that held
input is always served without relying on the poll timeout and without spinning the loop. The
design, the properties, the configs and what is not modelled are in
[docs/architecture/dispatch_carry.md](../../docs/architecture/dispatch_carry.md).

Two limits of the model, stated so a reader does not over-read a passing run:
- `BodyInOrder` is regression-gated. The body drive always feeds the kept bytes first, so the
  property can fail only under the `keptoverwrite` regression flag (`MC_Buggy_Carry_KeptOverwrite`);
  it guards the rule's statement, not an independent mechanism. The completion family's version of
  the rule is enforced by code guards and a `KEEL_DEBUG` assertion, not by this model.
- No config combines kept bytes with a pause: the `await` outcome (kept bytes) and the `pause`
  outcome (an engine-held part, paused) produce separate bodies, so a handler that pauses an awaited
  body before its kept bytes are fed is not explored.

## completion_retire: retiring posted completion operations

`completion_retire` states once, in `CompletionCore.tla`, what a completion backend owes every op it
posts (five lifecycle facts kept apart: cancellation requested, cancellation acknowledged, original
completion, logical retirement, physical reclamation; physical record and token addresses apart from
logical op identity and slot tenancy; the safety obligations S1 to S8), and checks each backend
against it as a refinement with its own transitions: `CR_IoUring.tla` (with the cancel's neuter of
#565; the cancel before it is a labelled historical control), `CR_Iocp.tla` and `CR_Pollcomp.tla`,
over the shared `CR_Common.tla`. Liveness (completed ops retire, cancelled ops retire, the close
ends) is conditional, each with its provider-progress and fairness assumptions and `MC_Limit_*`
configs that show what happens without them (io_uring's three wait-forever cases, IOCP's lost packet
and its probe retention). Its obligations, mapping, configs, correspondence and assume-guarantee
entries are in [completion_retire/README.md](completion_retire/README.md).

## watcher_lifecycle: KlWatcher deletion, quarantine and dispatch

`watcher_lifecycle/WatcherLifecycle.tla` models the watchers of one `KlEventCtx`: watcher lifetimes
(a ghost identity) in reusable storage slots, the ctx list, nested dispatch batches, the quarantine
of nodes deleted inside a batch until the outermost `kl_event_ctx_dispatch_end`, and the membership
scan at dispatch. It checks that no event reaches a later lifetime in a reused slot, that a deleted
watcher is never called, that a dispatch never reads a freed slot, and that the quarantine holds to
the outermost bracket. The backend's part (`kl_event_del`'s provider requirement) is an explicit
assumption in two modes, confirmed detachment and suppression of late reports, mapped per backend;
the controls that drop it are the review mutants M2 and M3. The connect a completion backend posts
on a watcher stays in `completion_retire`. Identity, modes, assume-guarantee, configs and the
composition with `completion_retire` are in [watcher_lifecycle/README.md](watcher_lifecycle/README.md).

## comp_conn: the completion driver's connection lifecycle

`comp_conn/CompConn.tla` models one pooled connection slot of the completion-axis HTTP server, from
its acquire to its release, for several connections in turn: the posts of its receive and its send,
their completions, the dispatch carry's deferred receive, suspension and resume, keep-alive reuse,
the close, drain and linger paths, the cancels and the slot's return to its pool. It abstracts the
backends to what `completion_retire` proves of them and consumes those guarantees as assumptions,
each tied to the property and configs that discharge it. It checks `comp_conn`'s side of that
interface (`comp_ops` exact, no release under an op, nothing posted for a closing connection), the
guarantees `slot_pool` may use, and completion_retire's open question F4 (the two cancel-only sweep
sites): refuted as a defect, with each site and case, its witness and its control, in
[comp_conn/README.md](comp_conn/README.md).

## slot_pool: the HTTP server's connection slot pool

`slot_pool/SlotPool.tla` models the pool of `KlHttpConn` slots on the three accept drivers (readiness
`KlListener`, the counted completion listener with a window of 1 or 2, and the autonomous completion
accept): the free list, the admission credits and the cap, the listener's pause at capacity and its
resume, slot identity across reuse (`comp_gen` against a readiness batch's captured events, the
`KlAsyncToken` generation against stale tokens), and what work outside the frames reaches through a
token, through `_server_ctx`, through the frame authority or through no check. It consumes
`comp_conn`'s G-SP1 to G-SP5 and `completion_retire`'s S4 and S6 as assumptions. It states the
`_server_ctx` limitation as a Limit: `_server_ctx` refuses a kept request pointer only while the slot
holds no request, and accepts it again for the slot's next request (an ABA), so a kept pointer reaching
a later request is excluded only by the caller obligation, while token paths stay safe without it.
Properties, configs, the API table and the assume-guarantee entries are in
[slot_pool/README.md](slot_pool/README.md).

## Complete-tier CI sharding

The full tier uses `tools/check_tla_shards.py`: three deterministic shards, at
most two hosted shard jobs concurrently, then one complete-tier aggregate. The
subset policy and the independent source-correspondence, coverage and scope
gates are unchanged. Only `TLA+ verdict` remains the required branch check.
No config, bound, negative control, witness or per-config timeout is removed.
The existing 100-minute TLC step and 110-minute job allowances remain per shard.

Planning first asks the existing checker for the complete validated tier.
Scheduling weights do not select coverage. Configs are assigned longest first
to the lowest-weight shard, with config ID and shard index breaking ties. The
pinned timing identities in `timing-weights.json` include config and module
hashes. Unmatched identities use their explicit timeout allowance (at least the
600-second default) as a conservative scheduling weight and are still assigned.
Changing a model therefore cannot silently reuse an unrelated timing identity.

The 624-config reference campaign took 10,368.8 seconds with two TLC processes,
with 20,283.9 summed per-config seconds and a longest config of 2,630.1 seconds.
Its eight `tls_handshake` configs are not on the current main inventory, which
has 616 configs; the planner always follows the actual validated inventory.
Three shards with four workers per runner and two concurrent runners replay
that timing set at approximately 58.6 minutes elapsed and 102.4 runner-minutes.
These are scheduling estimates, not measured hosted qualification or a runtime
guarantee. Keep the existing memory-aware worker/heap defaults. The separate
59-config CompConn campaign is pinned by its different exact module identity.

Each plan binds the source commit, Git trees, tracked working bytes, model and
coverage identities, expected outcomes and trace steps. Each shard preserves
its expected IDs, actual completion records, runtimes and raw TLC logs. The
existing checker still validates exact named outcomes and required trace steps;
the aggregate rechecks those logs against the plan. A partial runner marker is
labelled `<tier>-partial`, so the ordinary full-tier verdict rejects it.
The aggregate requires every canonical ID exactly once and rejects missing,
duplicate, incomplete, failed, cancelled or mixed-source shards. A timeout is
incomplete evidence, never a successful qualification.

Local reproduction (Python 3, Git, the existing JDK/TLC prerequisites):

```sh
python3 tools/check_tla_shards.py plan --tier full --shards 3 --output /tmp/plan.json
python3 tools/check_tla_shards.py run --plan /tmp/plan.json --index 0 --output /tmp/results/shard-0
# Run indices 1 and 2, each into a fresh output directory, then:
python3 tools/check_tla_shards.py aggregate --plan /tmp/plan.json --results /tmp/results --output /tmp/full.json
python3 tools/check_tla_shards.py selftest
```

The self-test runs actual small TLC shards with positive, negative and witness
configs, then rejects deliberately incomplete or altered aggregates. It never
runs the production full tier. A complete production full-tier campaign remains
required by the existing scope and release policy.
