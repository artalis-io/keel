# TLA+ models

Model-checked state machines of KEEL, kept in step with the code they model. One directory per model:
the spec (`<Spec>.tla`), its TLC configs (`*.cfg`) and its reviewed base (`model-sync.txt`).

| Target | What it does | Needs |
| --- | --- | --- |
| `make check-tla` | Runs TLC over every config. Each config's leading `\* expect:` line must hold: `ok` (completes, no error), `invariant <Name>` (exactly that invariant violated) or `temporal <Name>` (that one property violated). For a violation, every `\* trace:` token must name a step of the counterexample. A parse error, a tool failure, a timeout (`TLC_TIMEOUT`, default 600 s per config) or any other outcome fails it. | A JDK 11+ (`JAVA`). The first run needs network to fetch the jar. |
| `make check-tla-sync` | Dependency-free drift gate (see below), with its selftest. | POSIX sh |

TLC is `tla2tools.jar` **v1.7.4**, SHA-256
`936a262061c914694dfd669a543be24573c45d5aa0ff20a8b96b23d01e050e88`. It is pinned in
`tools/check_tla.sh` and verified on every run, whether it comes from `KEEL_TLA_JAR`, from the cache
(`KEEL_TLA_CACHE`, default `~/.cache/keel-tla`), or from a fresh download.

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
| `MC_Buggy_DeadlineIgnoresProgress` | `TailNotCut` | the completion deadline counts from the linger's start only (no `kl_http_conn_drain_restart`) | `h2.a_slow_reader_gets_the_queued_tail_of_a_done_session` |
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
cancel contract is that a cancelled op completes. There is **no** fairness for the client. It may
never read, never send and never close, which is exactly the case the deadline exists for, and there
is none for server teardown either. Time is one boolean, "the deadline has passed". It stands for the
linger deadline (`drain_deadline_ms`) and for the idle timeout of a connection closing after its
output. A restart (`kl_http_conn_drain_restart`, or `last_active_ms = now`) sets it back. Restarts are
bounded by `Q`, because each needs a send that moved, so `Termination` holds with an unfair client.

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
