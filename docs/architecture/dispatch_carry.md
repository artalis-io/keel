# Dispatch carry: one drive of held input per connection per loop iteration

Status: implemented (section 11). No public API change beyond the contract text below and the
`KlTls.pending()` contract text.

This document states a scheduling contract for the server loop: how much work one connection's
already-held input may cause in one loop iteration, in which order and from which frame that work
runs, and what guarantees that every held request is served without waiting for a timeout. It then
describes the mechanism on both loop families (readiness, and completion including the freestanding
EFI loop), its interactions with the frame, body-end and suspension rules, the alternatives that
were not taken, the model (`verification/tla/dispatch_carry/`) and the tests.

Keel schedules dispatch: when a connection's next request head, or the held rest of its body, is
driven. An embedder schedules its own continuations: what its handlers do once they run. Neither
side bounds the other. This contract is entirely on the Keel side and asks nothing of a handler.

## Contract text

In `include/keel/async.h`, in the description of `kl_async_complete`:

> Completing a suspension may invoke its resume callback within this call. Further request
> dispatch and processing of body input awaiting the resumed request are deferred to a subsequent
> server-loop iteration.

In `include/keel/http_request.h`, in the description of `kl_http_request_resume_body`:

> Called outside a callback of the request's own connection, it schedules the body read; the
> body's callbacks run from the server loop in a later iteration, never inside this call.

What this means for an application:
- `kl_async_complete` may run the op's `on_resume` inside the call, and the answer it selects is
  handed to the connection there. The dispatch of the connection's next request (when the client
  already sent it) and the processing of body input the resumed request awaits happen in a
  subsequent server-loop iteration: not inside `kl_async_complete`, and not later in the iteration
  in which the resume was made, whatever the resume was called from (a `done_fn`, a timer, a stream
  producer's callback, another connection's handler, or a callback of the connection itself: the
  handler or `on_data` that suspended it).
- `kl_http_request_resume_body`, called outside a callback of the request's own connection, runs no
  body callback inside the call; they run from the server loop in a subsequent iteration.
- Per-connection order, which requests are answered, and their content are unchanged. No blocking
  wait is inserted before the deferred work: the loop does not sleep while it is due. How many
  iterations pass first is not part of the contract.

## 1. Terms

- **Iteration.** One pass of the server loop: the pre-wait block, the wait, the dispatch of the
  captured batch, then the timeout sweep, async deadlines, timers, the drain progress and the
  `running` check (`server_run` in `http_server.c`, `kl_internal_http_server_completion_tick` in
  `http_server_core.c`, which is also the freestanding EFI loop body: a freestanding server enters
  it through `kl_internal_http_server_run_completion_loop`, which adds the first-tick registration claim).
  The server numbers its iterations (`carry_iter`, advanced as each pre-wait block starts).
- **Held input.** Bytes of a connection that no socket readiness and no posted receive will report
  again: what the TLS engine holds, decrypted or still encrypted, and body bytes read with a request
  head and kept across a suspension (`body_kept`). On a plaintext connection the kernel holds unread
  bytes and reports them, so they are not held in this sense.
- **Drive.** One top-level call into a connection's state machine for one reason: an event or
  completion of that connection (an *event drive*), or the carry pass (a *carry drive*). A drive is
  a frame of that connection in the `dispatch_depth` sense: the request writers and
  `kl_async_suspend` have exactly the authority a dispatch gives them.
- **Callback frame.** Any user callback the loop runs that is not a drive of the connection in
  question: a `done_fn` (watcher), a timer, `on_deadline`, `on_cancel`, an HTTP/2 settle
  notification, a stream writable edge's producer, another connection's handler or `on_resume`.
- **Head dispatch.** One HTTP/1 request head through `conn_dispatch_request` to the return of the
  handler (and the immediate send attempt after it).
- **Body continuation.** Feeding the held rest of a request body: `on_data`, then post-body
  middleware and the handler when the body completes.

## 2. The contract

**C1 (one held head per drive).** A drive dispatches at most one HTTP/1 request head. Input left
held after it is never read on by the same drive; the connection is marked *carry due*.

**C2 (bounded loop hold, HTTP/1 heads).** In one iteration a connection has at most one head
dispatch from an event drive and at most one from a carry drive. The number of HTTP/1 head
dispatches between two consecutive runs of the sweep, timers and `running` check is therefore at
most the batch size (`KL_EVENTS_PER_TICK` or `KL_COMP_MAX_EVENTS`, 64) plus the number of due
connections, whatever the depth of a client's queued requests. The bound is constant and has no
configuration.

C2 bounds heads only. Other work a drive does is bounded per drive by the existing byte caps:
- an HTTP/2 drive feeds up to `KL_TLS_DRAIN_MAX` reads (256 x the read buffer) to the session, and
  one feed may run up to `max_concurrent_streams` handlers;
- a WebSocket drive feeds up to 256 reads of its buffer, each of which may deliver many message
  callbacks;
- a body drive feeds up to `KL_TLS_DRAIN_MAX` reads to `on_data`.
Input a drive leaves at one of these caps is held input: it is marked and carried (C5).

**C3 (per-connection order).** A connection's held input is consumed only by a drive of that
connection, in arrival order (the engine is FIFO and only `c->tls` is read; kept body bytes are fed
before anything read after them). A head is dispatched only once the previous request of the same
connection has been answered and the connection reused (`conn_send_complete` then
`conn_keepalive_reset`, after the body has ended). The carry pass skips a due connection that is
SENDING, SUSPENDED, PROCESSING, paused, parked (body complete, answer pending), closing or released;
it stays due and is driven once it is drivable again.

**C4 (authority and the subsequent iteration).** A head dispatch and a body continuation run only in
a loop-level drive of their own connection, never inside a callback frame. In particular:
- `kl_async_complete` sends the answer of the request it resumes but never dispatches the next held
  head and never feeds a held body;
- `kl_http_request_resume_body` (and the completion `kl_internal_http_comp_post_read` it calls) called
  outside the connection's own callbacks (the innermost frame decides: a frame of another
  connection running on top of one of this connection's is outside) marks it due instead of
  driving the body.
And the work a resume leaves to the loop is not done in the iteration the resume was made in: not
by that iteration's carry pass (a resume during the pass makes its target ineligible for the rest of
the pass), and not by that iteration's batch (input that reaches the resumed connection in the same
iteration is left to the next iteration's carry pass, 4.9).

**C5 (progress).** Every held request and every held body is eventually driven while the loop runs,
provided each answer is eventually taken by the client, each suspension eventually ends and each
paused body is eventually resumed. This holds without relying on the wait's timeout: a held item is
driven before the next wait, or the wait is forced to zero. No held input waits for the idle
timeout.

**C6 (no spin).** The wait is forced to zero only while a drivable connection is due. Each carry
drive consumes held input or clears the mark, so a run of zero waits is bounded by the input actually
held. A due connection that is not drivable never forces a zero wait.

## 3. Where held input arises

- **A TLS engine holding several records.** A completion loop feeds the engine whole receives, so
  it can hold many records, and a readiness engine may hold the rest of the current record, or more
  when it reads ahead. A drive reads one request head from it; what is left is held.
- **Body bytes kept across a suspension.** A streaming handler that suspends before its body keeps
  the bytes read with the head at `read_buf[0]` (`body_kept`) for the resume that awaits the body.
- **Per-drive read caps.** The header and body drains, the WebSocket read and the HTTP/2 read stop
  after a bounded number of reads; what the engine still holds then is held.
- **Upgrades.** A WebSocket upgrade, h2c or the HTTP/2 preface may leave application data in the
  engine.
- **Resumes.** A resume, or a body resume, runs from a callback that is not a drive of the
  connection; what the connection holds then is left to the loop.

Each of these leaves the connection marked; the carry pass drives it.

## 4. Mechanism

### 4.1 State

- Per connection, in `KlHttpConn` (`http_conn_internal.h`, an opaque layout):
  - `carry_due`: the connection may hold input that only a carry drive will read;
  - `carry_fired`: not eligible again in the current pass (it was carried in it, or resumed during
    it); cleared for every connection at the start of each pass, and only there;
  - `carry_resume_iter`: the iteration in which a resume entry point last reached the connection;
  - `carry_read`: the carry drive reads the socket even with nothing held (a read event it stands for
    was not acted on, 4.9).
- Per server, INTERNAL members appended at the end of `KlHttpServer`: `carry_due_count` (the number
  of connections with `carry_due` set), `carry_pass_running` and `carry_iter`. `KlHttpConnPool`,
  whose layout `KlHttpServer` embeds by value, is not changed.
- One helper pair owns `carry_due` and the count: `kl_internal_http_conn_carry_mark(c)` and
  `kl_internal_http_conn_carry_clear(s, c)`. Nothing else writes them. The mark reaches the server from the
  connection's event context (the server's embedded `ev`, `kl_http_server_of_conn`) and does
  nothing for a connection with no event context (bare pools in unit tests).
- The clear runs at the entry of `kl_internal_http_server_conn_release` (a direct release and the deferred
  completion release), at the accept sites after `kl_internal_http_conn_acquire`, at the start of a carry
  drive, and on the sweep's 408 path; `kl_http_server_free` zeroes the count. A DRAINING or CLOSED
  connection keeps a mark only until its release; the drivable check excludes those states.

### 4.2 Where a connection is marked

| Site | Rule |
| --- | --- |
| readiness drive exit (the shared transition, `server_conn_transition`) | mark when the state is READING, READING_BODY, WEBSOCKET or HTTP2 and `KlTls.pending() > 0`, or READING_BODY with kept bytes |
| readiness `kl_async_complete` | send the answer the resume selected; then the same exit rule |
| readiness `kl_http_request_resume_body` | re-arm READ; the same exit rule |
| readiness file-I/O completion to READING | the same exit rule |
| completion answer kept alive over TLS (`comp_after_send_complete`) | always mark (a completion drive cannot see whole records held as ciphertext) |
| completion `kl_internal_http_comp_resume` | READING over TLS: mark; READING_BODY over TLS or with kept bytes: mark |
| completion `kl_internal_http_comp_post_read` outside a frame | over TLS or with kept bytes: mark |
| completion TLS body drive stopping at a pause | mark (the pass skips it while paused) |
| completion `comp_tls_drive` asked to drive again after this call dispatched a head | mark and stop |
| completion receive for a connection resumed in this iteration (`kl_internal_comp_post_recv`) | mark instead of posting (4.9) |
| readiness read event of a connection resumed in this iteration | mark, set `carry_read` (4.9) |

**The `pending()` contract.** Readiness relies on `KlTls.pending()` (`tls.h`), whose definition (the
bytes buffered inside TLS that can be read without a syscall) already implies it: nonzero whenever a
read would return data without another socket read, and zero otherwise. It should count every byte
the engine can yield that way. An adapter that reads ahead must count what it holds. The completion
family does not use `pending()`; its drive reads until the engine asks for the network.

### 4.3 The pre-wait block, in order

Readiness (`server_run`) and completion (`kl_internal_http_server_completion_tick`; the freestanding entry
`kl_internal_http_server_run_completion_loop` adds the first-tick registration claim, then runs it) run,
before the wait:

1. `kl_internal_http_server_carry(s, drive)`: the iteration number advances, then the carry pass (4.4),
   skipped when no connection is marked.
2. `kl_internal_http_server_settle_h2(s)`.
3. Readiness: `kl_internal_async_sync_stream_interest(s)`. Completion: `kl_internal_http_comp_stream_edges(s)`.
4. The due checks, last: `h2_due`, `edge_due` (completion) and `kl_internal_http_server_carry_due(s)`.

Steps 2 and 3 run user callbacks that may resume a connection, which marks it; the carry due check
comes after them, so such a mark forces the zero wait and is driven by the next iteration's pass.

### 4.4 The carry pass

`kl_internal_http_server_carry(s, drive)` lives in the freestanding-safe server core. It scans the pool in
slot order, and for each slot:

1. skip unless `carry_due && !carry_fired`;
2. skip, leaving the mark, unless drivable: READING; READING_BODY that is not stopped (not paused,
   body not complete); WEBSOCKET; HTTP2; never a completion connection being released;
3. set `carry_fired`, clear the mark, and drive once with `dispatch_depth == 0` at entry:
   - readiness (`server_carry_drive`): the code the batch runs for a READ event in that state, then
     the same transition; a mark with nothing held and no `carry_read` drives nothing;
   - completion (`kl_internal_http_comp_carry_drive`): READING over TLS through `comp_tls_drive`; READING_BODY
     feeds the kept bytes (`kl_internal_http_conn_resume_body`) and then reads the engine or posts the
     receive (`comp_after_state`); WEBSOCKET and HTTP2 over TLS through the same drive.

**A resume during the pass waits for the next pass.** While the pass runs, `kl_async_complete` and
`kl_http_request_resume_body` set `carry_fired` on their target, whether or not it was already
marked and whether or not the resume marks it, so a connection resumed by a handler the pass runs
is not carried in the same pass even when its slot comes later.

`kl_internal_http_server_carry_due(s)` returns 1 if a connection is marked and drivable. A connection carried
in this pass and marked again counts (its next drive needs the next pass); a marked connection that
is not drivable does not.

### 4.5 Both families and EFI

Both run loops call the pass and the due check; the completion drive goes through a seam in
`completion_http_server.c` (an abort stub in `completion_http_absent.c`), so the EFI server needs
nothing hosted. Freestanding has no async suspension: its resume sites do not exist.

### 4.6 Ordering

- Only `c->tls` (and, for kept bytes, `c->stream.read_buf`) holds a connection's held input, and only
  a drive of `c` reads it, oldest first.
- A head is dispatched only from READING, entered after an answer only through `conn_send_complete`
  / `conn_keepalive_reset`, which requires the body to have ended.
- Kept body bytes are the oldest body input, and every body drive feeds them first (4.7).

### 4.7 Kept body bytes

Every READING_BODY drive feeds `body_kept` first: the READING_BODY branch of
`kl_internal_http_conn_on_readable` (the readiness event drive and carry drive) starts with
`kl_internal_http_conn_resume_body` when kept bytes are waiting and reads only after it returns READING_BODY;
a paused body keeps them for its resume. The completion carry drive feeds them before
`comp_after_state` posts or drives anything, and no receive is in flight while they wait (a plaintext
receive lands after `read_len`, a TLS one in `comp_cipher`; `kl_internal_http_comp_post_read` marks instead of
posting while they wait; a receive that completes during the suspension is appended and kept). A
`KEEL_DEBUG` assertion checks at the completion body drives that no kept bytes are waiting.

### 4.8 Every site that dispatches a head or feeds a body

A head is dispatched only through `conn_dispatch_request` (reached from `kl_internal_http_conn_on_readable`
READING and from `comp_try_reading`), and a body is fed only through `kl_internal_http_conn_ingest_body`
(from the READING_BODY branch of `kl_internal_http_conn_on_readable`, `comp_drive_body`, the TLS body loop of
`comp_tls_drive_once`, and `kl_internal_http_conn_resume_body`). Each caller is an event drive, a carry drive
or the head's own dispatch frame:

| Site | Rule |
| --- | --- |
| `kl_internal_http_conn_on_readable` READING | one head per drive; the exit marks what is held |
| the bytes read with the head (`conn_dispatch_request_body`) | part of the head's own drive; kept bytes follow 4.7 |
| `kl_internal_http_conn_on_readable` READING_BODY | event or carry drive; kept bytes first; the cap marks |
| `comp_try_reading` | one head per `comp_tls_drive` call |
| `comp_drive_body`, the TLS body loop | event drive; a pause marks |
| `comp_after_send_complete` READING over TLS | mark |
| `kl_internal_http_comp_resume`, readiness `kl_async_complete` | answer, then mark |
| `kl_internal_http_comp_post_read`, readiness `kl_http_request_resume_body` | outside a frame: mark |
| readiness file-I/O completion to READING | mark |
| WebSocket and HTTP/2 reads and upgrades | session feeds (not HTTP/1 heads), bounded by byte caps; a cap or an upgrade remainder marks |

### 4.9 Input that reaches a connection in the iteration of its resume

A resume made in the pre-wait block (by a handler the carry pass runs, by an HTTP/2 producer the
settle pass notifies, by a stream producer's writable edge) is followed, in the same iteration, by
the wait (forced not to block by the mark) and the batch. Input the resumed connection receives
meanwhile is left to the next iteration:

- The resume entry points record the iteration on their target (`carry_resume_iter`).
- Readiness: a read event, in the batch, of a READING or READING_BODY connection resumed in the
  current iteration is not acted on. The connection is marked and `carry_read` is set, so the next
  iteration's carry drive reads the socket. Edge-triggered loops report the bytes once; the carry
  drive reads them, and its transition re-arms the interest.
- Completion: `kl_internal_comp_post_recv` posts no receive for a READING or READING_BODY connection resumed
  in the current iteration (such a receive could complete in the batch); it marks the connection,
  and the next iteration's carry drive posts it. This covers every path that would post one: the
  resume itself, an answer that completes, a body read restarted.

The rule holds for a resume made anywhere in the iteration; for a resume made in the batch or later
it delays nothing (the next pass runs before the next wait).

A suspension completed inside a frame of its own connection (the handler that suspended it, or
`on_data`) follows the same rule. The drive that frame belongs to stops feeding the body once the
resume awaits it:
- the dispatch of a streaming route whose handler returns with its suspension already completed
  keeps the bytes read with the head as `body_kept` (as for a handler that is still suspended),
  marks the connection, and does not feed them;
- a body drive does not read on (the readiness TLS body loop, the head drive's continuation into the
  body, the completion TLS body loop), and a kept-bytes feed whose `on_data` completed the suspension
  stops there; what the engine holds is marked by the drive's exit;
- within one read, the chunked decoder's stop callback (`conn_body_feed_stop`) also stops the feed
  once the connection was resumed during it, so the later chunks of the same read are kept
  (`body_kept`); kept bytes and an owed `on_complete` are not fed or delivered in the iteration of
  the resume (`kl_internal_http_conn_resume_body`, `conn_deliver_owed`), and a body whose framing ends in
  that iteration has its `on_complete` owed (`conn_body_complete`); the carry pass of a later
  iteration delivers them. The marks that schedule it are the drive's exit: readiness, the
  transition; completion, the body receive's exit (`comp_start_body_read`: kept bytes not paused,
  an owed `on_complete` not paused) and the TLS body loop's stop (`comp_tls_drive_once`), so body
  input that arrives in a later read than the head's is still delivered;
- a paused body's reset, which epoll and poll report as READ even on a registration with no
  interest, becomes a mark like any other report of a connection resumed in the iteration; the
  transition re-arms the registration, the loop reports the reset again, and the next iteration's
  read sees it (the reader's `on_error`);
- a receive such a drive would post is deferred by `kl_internal_comp_post_recv`, as above.

## 5. Interactions

**Body end, parked connections, frames.** A READING_BODY connection whose body is complete and whose
answer is pending is parked; the pass treats it as not drivable and leaves its mark. Reuse happens
only after the body's end, unchanged. The carry drive is a top-level frame (`dispatch_depth` 0 at
entry), so `request_handling_conn`, the request writers and `kl_async_suspend` accept exactly what
they accept in an event drive.

**Suspension authority.** `kl_async_suspend` is accepted only in a frame that is handling a request;
a handler run by a carry drive is one. The pass never drives a SUSPENDED connection, and a resume
never dispatches a head or feeds a body.

**Timers, deadline sweep, stop, drain.**
- By C2 the sweep, `kl_internal_async_sweep_deadlines`, `kl_timer_fire`, `kl_internal_http_server_drain_progress` and
  the `running` check are reached after a bounded number of head dispatches in every iteration.
- Every drive refreshes `last_active_ms`, and the pass runs before every wait, so a due connection
  is driven long before an idle or head timeout could fire; the body deadline is absolute.
- A marked completion body (resumed, or holding records at a pause) has nothing posted. The sweep's
  "READING_BODY, nothing posted" release branch treats a mark like a posted receive: such a body
  takes the 408 path (which clears the mark) instead of a silent release.
- Graceful drain: `conn_init_response` ends keep-alive while draining, so at most one carried request
  is answered (with `Connection: close`) and the connection then ends. The drain's idle close of a
  kept-alive connection skips a marked one. An immediate stop exits at the `running` check: no held
  request is dispatched after it.
- No carry pass runs during `kl_http_server_free` or the accept quiesce; a release clears the marks.

**HTTP/2 settle and stream edges.** Order in 4.3; their due checks and the carry due check are
evaluated together, last.

## 6. Configuration, API and compatibility

- **No new configuration.** The carry bound is the constant one head per carry drive.
  `KL_TLS_DRAIN_MAX` and the 256-read caps of the WebSocket and HTTP/2 reads remain per-drive work
  bounds.
- **Public API: no new function, type or constant.** Three INTERNAL members are appended at the end
  of `KlHttpServer`: code that allocates or embeds it must be rebuilt against the new headers
  (measured: 1200 -> 1216 bytes on macOS arm64/LP64, 1216 -> 1232 on x86-64 Linux, 884 -> 900 on
  i386 Linux; other targets may differ). `KlHttpConn` is opaque.
- **Observable changes.**
  - Execution order (the contract text above).
  - Interleaving: other connections' events, timers and deadline callbacks may run between two
    requests a client sent together, and between a body resume and its `on_data`. Per-connection
    order is unchanged.
  - A stop or graceful drain answers at most the requests already dispatched plus, during a drain,
    one carried request.
  - Body bytes kept across a suspension are fed before anything read after them; a pause in effect
    keeps them until the body is resumed.
  - Input held at a cap or behind an upgrade is served by the loop, without a timeout.
  - The public statement in `http_server.h` (one request at a time per connection; bytes of a
    further request read together with the current one end keep-alive) stays true.

## 7. Alternatives not taken

1. **No carry, a lower per-drive bound only.** Bounds the work per drive but leaves held requests
   unreported until a timeout.
2. **A 0 ms timer per due connection.** A timer can fail to arm (allocation), fires after the sweep,
   and churns the heap; the HTTP/2 settle pass was chosen over a flush timer for the same reasons.
3. **Closing a connection, or refusing to answer, after N requests in one turn (in the server or in
   an embedder).** Closes healthy connections and drops pending, possibly non-idempotent requests,
   and couples an embedder's continuation scheduling to Keel's dispatch scheduling. Excess work is
   deferred instead.
4. **A configurable per-iteration budget.** A constant per connection suffices since the batch is
   already bounded.
5. **A global round-robin budget with leftover across iterations.** More state for no stronger
   guarantee than one head per connection per pass.
6. **A synthetic readiness event or self-wakeup.** Backend-specific, syscalls per request, no
   completion-family equivalent.
7. **Treating a further request held in the engine as an overrun (ending keep-alive).** Closes valid
   keep-alive clients whose records arrive together.
8. **Driving held input from the timeout sweep.** Up to the poll timeout per held request.
9. **The writable-edge rule** (a connection fired in this pass never forces a zero wait). Up to a
   poll timeout of latency per further held request.
10. **Letting a resume drive the body inside its caller.** It would run `on_data`, middleware and
    handlers nested in timers, `done_fn`s and producers.
11. **For 4.9, withholding READ interest after a resume** instead of turning the event into a mark.
    An event captured before the interest changed would still be acted on, and the rule would have
    to be repeated at every site that arms READ.

## 8. Prohibited transitions and where they are enforced

| Prohibited | Enforced by |
| --- | --- |
| a second head dispatch in one drive | the mark sites of 4.2 (no loop dispatches a further head); `comp_tls_drive`'s head check |
| a carry drive of SENDING / SUSPENDED / PROCESSING / closing / paused / parked | the drivable check of 4.4 |
| a head dispatch or body continuation from a callback frame | the resume and body-resume sites mark instead of driving; only the batch and `kl_internal_http_server_carry` call a drive; `dispatch_depth` refuses a drive inside the same connection's frame |
| work a resume leaves to the loop done in the resume's iteration | `carry_fired` during the pass (4.4); the batch's read-event rule, `kl_internal_comp_post_recv`'s rule and the own-frame stops of the dispatch and body drives (4.9) |
| held input with no mark and no posted receive | every drive exit and transition that can leave input held marks (4.2); assumption: the `pending()` contract on readiness |
| a mark that survives the slot's release, or a count out of step | the mark / clear helpers are the only writers (4.1); a `KEEL_DEBUG` check of the count every iteration |
| a mark set after the due check and before the wait | the order of 4.3 (the due check is last) |
| a body read that lands before kept bytes are fed | every READING_BODY drive feeds `body_kept` first (4.7) |
| a paused body fed by the carry pass | the drivable check |
| a marked completion body released silently by the sweep | the sweep's release branch treats a mark like a posted receive |
| a zero wait for a non-drivable due connection | `kl_internal_http_server_carry_due` checks the drivable state |

## 9. Model

`verification/tla/dispatch_carry/DispatchCarry.tla` models the loop iteration (pass, pre-wait
callbacks and due check, wait, batch, sweep) over several connections with abstract held input:
requests in the engine, and the current request's body in arrival order (kept bytes, an engine-held
part, a socket part, a part still on the wire, a pause flag). `Carry = TRUE` is the carry pass;
`Carry = FALSE` selects, for the negative controls, held input driven inside the frame that
answered or resumed (up to `Cap` heads). The head outcome "self" is a suspension completed in its own
handler's frame whose resume awaits the body; the body-feed outcome "selfdata" is one completed in
`on_data`'s frame, the rest of what the drive holds (a chunked feed's later chunks, an owed
`on_complete`) kept and marked. `rt` is whether a connection was resumed in the iteration (what
`SubsequentIteration` judges by) and `ri` the record the implementation keeps (`carry_resume_iter`).
`PollWake` adds the wait's `KL_POLL_TIMEOUT_MS` wake; the main configs leave it out, so
`BufferedServed` there means progress without relying on a timeout. A `frame` variable is "cb" while
a callback that is not a drive runs; `ri` marks a connection resumed in the current iteration.

| Property | Kind | Meaning |
| --- | --- | --- |
| `TurnBound` | invariant | per connection per iteration: at most 2 HTTP/1 head dispatches (event + carry) |
| `PerConnOrder` | invariant | no head is dispatched while the previous request is in progress |
| `BodyInOrder` | invariant | kept body bytes are fed before anything read after them |
| `PausedNeverFed` | invariant | a paused body is never fed |
| `DispatchAuthority` | invariant | no head dispatch or body continuation runs in a callback frame |
| `DueCoversBuffered` | invariant | held input and a held, resumed body always carry the mark |
| `BufferedServed` | temporal | every held request is eventually dispatched |
| `BodyServed` | temporal | every request in its body phase eventually leaves it |
| `Settles` | temporal | the zero wait is forced only finitely often |
| `CountExact` | invariant | `carry_due_count` equals the number of marked connections |
| `NoStaleDrive` | invariant | a mark that outlived its connection is never driven on the slot's next connection |
| `BoundedWait` | invariant | a due, drivable connection is carried in the first pass after it becomes so |
| `DeferredToNextPass` | invariant | a connection resumed during a pass is not carried in that pass |
| `SubsequentIteration` | invariant | nothing a resume leaves to the loop is driven in the iteration of the resume, by the pass or the batch |

Each property has a regression config that violates it (`MC_Buggy_*`), and the reachable cases have
witnesses (`MC_Witness_*`): for example `MC_Buggy_Carry_SameBatch` lets the batch drive a connection
resumed in the same iteration (violates `SubsequentIteration`), and `MC_Witness_Converted` shows the
batch's read event turned into a mark; `MC_Carry_SelfResume` holds every property with the "self"
outcome, `MC_Buggy_Carry_SelfFeed` (the drive feeds the kept bytes on after an own-frame completion)
violates `SubsequentIteration`, and `MC_Witness_SelfKept` shows the kept bytes held and marked;
`MC_Buggy_Carry_SelfDataFeed` (the rest fed on after a completion in `on_data`) and
`MC_Buggy_Carry_NoSelfRecord` (an own-frame completion left out of the record) violate it too, and
`MC_Witness_SelfDataKept` shows the rest held and marked. `MC_Buggy_Carry_BodyExitNoMark` (the body
receive's exit leaves held body input unmarked: the completion body-receive path) violates
`BodyServed`. In `Http1Reuse`, an `on_data` that completes its own suspension leaves the owed
`on_complete` marked for the carry pass (`OwedNotLost`); `MC_Buggy_SelfOwedNoMark_C` (no mark, on a
completion loop) violates it. `PerConnOrder` and `DispatchAuthority` observe the
connection's state and the frame at a drive. The model checks the call graph's half of the authority
rule; the other half, that a drive refuses to start inside a frame of the same connection, is
`dispatch_depth` (modelled in `Http1Reuse`). `BodyInOrder` can fail only under its regression flag
(the body drive always feeds kept bytes first).

Fairness: weak fairness for every loop step (and for the poll timeout's wake when `PollWake`), for
the client taking an answer and sending an awaited body's last part, for the application finishing a
suspended request and resuming a paused body. None for the client sending another request or for a
pre-wait callback occurring.

Not modelled: bytes and records (requests and body parts are counted), timers other than as part of
the sweep step, the body deadline and the sweep's release branch, and each family's code (the model
has one abstract event drive). The native tests cover these.

**Tiers.** The subset runs every regression, latency and witness config and the one-connection and
targeted design configs; the full tier adds `MC_Carry`, `MC_Carry_D3`, `MC_Carry_D3_Send`,
`MC_Carry_Spurious` and `MC_Carry_PollWake`. What each full config leaves out, and which config
covers it:

| Config | Bound | Left out | Covered by |
| --- | --- | --- | --- |
| `MC_Carry` | 2 connections, depth 2, every outcome, the awaited body's later part | a later request segment | `MC_Carry_Deep` (1 connection), `MC_Carry_D3`, `MC_Carry_D3_Send`; 2 connections with body outcomes and a later segment: not covered |
| `MC_Carry_D3`, `MC_Carry_D3_Send` | 2 connections, depth 3, one later segment; `inline` + `susp`, `inline` + `send` | `send` with `susp` in one config, body outcomes | `MC_Carry`, `MC_Carry_Spurious`, `MC_Carry_PollWake` (depth 2); `MC_Carry_Body*` |
| `MC_Carry_Spurious`, `MC_Carry_PollWake` | 2 connections, depth 2, head outcomes | body outcomes, a later segment | `MC_Carry_Body_Spurious`, `MC_Carry_Body_PollWake` |

`PassCb` (a handler run by the carry pass resumes another connection) is gated by `PassResume`: on in
`MC_Carry`, `MC_Carry_PassResume`, `MC_Carry_Close` and the same-pass regressions.

### 9.1 `Http1Reuse`

`Http1Reuse` carries the same rule for one connection's requests (constant `CarryPass`, main TRUE):
a kept-alive TLS connection that may hold its next request, a resume into the body with input held
and an out-of-frame body resume with input held are marked instead of driven in the frame that
answered or resumed; the action `Carry` is the pass's drive (kept bytes first), weakly fair; a body
read event feeds kept bytes before what it reads. `OneHeadPerFrame` (a drive dispatches at most one
head) holds in the main configs and fails with `CarryPass = FALSE`.

### 9.2 Assume-guarantee

| Model | Assumes | Guaranteed by |
| --- | --- | --- |
| `DispatchCarry` | a drive dispatches at most one head and consumes its connection's held input FIFO; reuse only after the answer and body end | `Http1Reuse.OneHeadPerFrame` and its request-identity / body-end properties |
| `DispatchCarry` | a drive never starts inside a frame of the same connection | `dispatch_depth`; `Http1Reuse` (frame rules) |
| `Http1Reuse` | `WF(Carry)`: a marked, drivable connection is eventually carried | `DispatchCarry.BufferedServed` / `BodyServed`, with the due check last |
| `KlAsyncOp` | a completion ends the op and runs `on_resume` once; what is driven afterwards is the server's | `DispatchCarry.DispatchAuthority`, `SubsequentIteration` |
| `ServerTeardown` | no connection is driven after the run returns | the carry pass runs inside the loop only; release clears the marks |

## 10. Tests

`tests/protocols/http/test_http_dispatch_carry.c` runs on every event loop (readiness: epoll, kqueue,
poll, Windows select(); completion: io_uring, IOCP, pollcomp). A TLS engine double either reads
everything the socket has and returns one record per read (so requests sent together are held), or
reads one record per call.

| Property | Tests |
| --- | --- |
| progress without a new readiness event | requests sent together all answered in order; a head and a body over more records than one drive reads; a resume from a writable edge served without a poll-timeout wait |
| order, kept bytes | requests answered in order; kept bytes first, then the rest, once |
| authority, equivalence | one callback order string on every loop for a resume from a timer and from a thread pool's `done_fn` with the next request held, and a body resumed from a timer |
| bound, fairness | at most one event head and one carried head per connection per iteration; two connections progress together; no connection closed for holding requests |
| subsequent iteration | a body resumed by a carried handler (from an earlier slot, by `kl_async_complete` and by `kl_http_request_resume_body` of a paused, marked body) is fed in a later iteration; with its rest, or its whole body (nothing kept), already at the socket as well; a resume from a stream producer's writable edge (the pre-wait block on a completion loop), with the body sent later or kept, with the suspended-connection hang-up watch on and off; a suspension completed in its own handler's frame and in `on_data` (plain and TLS; Content-Length with the whole body in the head's read, with records of their own, and chunked with several chunks in one read: the rest and `on_complete` in a later iteration); a no-op `kl_http_request_resume_body` (body not paused) defers nothing; a suspension completed in `on_data` with the body in reads after the head's (plain and TLS, Content-Length and chunked, one later read or two); a kept-alive answer resumed by the carry pass with its next request held; the callback order with a writable-edge resume and the next request held |
| storage, close, reuse | a marked body past its deadline gets its 408; a paused body holding records gets its 408; a marked connection that times out, is reset by its client, or is answered and drained leaves its slot clean for the next connection; a reset reported in the iteration of a resume into a paused body is acted on in the next iteration, not at the idle timeout (Linux readiness loops) (no mark, kept bytes or resume stamp carried over; each terminal callback once); drain and stop with requests held; white-box: marks and the count never outlive a connection (release, cancel, slot reuse, free) |
| no spin | a marked, paused body (records held; kept bytes) leaves the loop blocking |

Not covered natively: a resume from an HTTP/2 producer notified by the settle pass (the model's
`PreWaitCb` covers the pre-wait source in general), WebSocket and HTTP/2 reads at their caps and
upgrades with a TLS remainder.

## 11. Implementation

| Part | Code |
| --- | --- |
| Per-connection state | `carry_due`, `carry_fired`, `carry_resume_iter`, `carry_read`, and `comp_drive_head` (the running `comp_tls_drive` call dispatched a head), in `KlHttpConn` (`http_conn_internal.h`) |
| Per-server state | `carry_due_count`, `carry_pass_running`, `carry_iter`, INTERNAL members appended at the end of `KlHttpServer` (`include/keel/http_server.h`) |
| Mark / clear, the only writers | `kl_internal_http_conn_carry_mark`, `kl_internal_http_conn_carry_clear` (`http_server_core.c`); the server is reached through `kl_http_server_of_conn` (`http_internal.h`), which returns NULL for a connection with no event context and, in a `KEEL_DEBUG` build, asserts that the connection is one of that server's slots |
| Readiness predicate | `kl_internal_http_conn_carry_mark_held`: kept body bytes or an owed `on_complete`, or `KlTls.pending() > 0` in READING, READING_BODY, WEBSOCKET or HTTP2; nothing for a completion-driven connection |
| The resume rule | `kl_internal_http_conn_carry_resumed`, called by `kl_async_complete` (right after the token is accepted) and `kl_http_request_resume_body` (when it lifts a pause from outside the connection's own callbacks; a call that finds the body not paused is a no-op and records nothing): records the iteration and, during the pass, sets `carry_fired`; `kl_internal_http_conn_resumed_this_iteration` reads it |
| Drivable | `kl_internal_http_conn_carry_drivable`: READING, WEBSOCKET, HTTP2, a READING_BODY that is not paused and not over (or over with kept bytes or an owed `on_complete`); never a completion connection being released (`comp_closing`) |
| The pass and the due check | `kl_internal_http_server_carry(s, drive)` (advances `carry_iter` first), `kl_internal_http_server_carry_due(s)` (`http_server_core.c`, freestanding-safe); the drive is the family's: `server_carry_drive` (`http_server.c`), `kl_internal_http_comp_carry_drive` (`completion_http_server.c`, an abort stub in `completion_http_absent.c`) |
| Pre-wait order | readiness `server_run`: `kl_internal_http_server_carry`, `kl_internal_http_server_settle_h2`, `kl_internal_async_sync_stream_interest`, then `h2_due` and `carry_due`; completion `kl_internal_http_server_completion_tick` (entered by a freestanding server through `kl_internal_http_server_run_completion_loop`): the pass, the settle, the stream edges, then `edge_due`, `h2_due`, `carry_due` |
| Readiness exit rule | `server_conn_transition` (`http_server.c`), the transition switch shared by the batch and the carry drive; it calls `kl_internal_http_conn_carry_mark_held` first |
| Same-iteration input (4.9) | readiness: the batch's READ arm in `server_run` (mark, `carry_read`), honoured by `server_carry_drive`; completion: `kl_internal_comp_post_recv` |
| Readiness resume | `kl_async_complete`: sends the answer the resume selected (`kl_internal_http_conn_on_writable`), then `kl_internal_http_conn_carry_mark_held`; it does not feed kept bytes, read the engine or drive again. The idle clock is refreshed there |
| Completion marks | `comp_start_body_read` (kept bytes or an owed `on_complete`, not paused), `comp_after_send_complete` (READING over TLS: always), `kl_internal_http_comp_resume` (READING over TLS; READING_BODY over TLS or with kept bytes), `kl_internal_http_comp_post_read` (outside a frame, over TLS or with kept bytes), the TLS body loop of `comp_tls_drive_once` at a pause or an owed `on_complete`, `comp_tls_drive` when a further drive is asked for after its call dispatched a head |
| Kept bytes first (4.7) | `kl_internal_http_conn_on_readable`, top of its READING_BODY branch; `kl_internal_http_comp_carry_drive` feeds them through `kl_internal_http_conn_resume_body` before `comp_after_state`; `KEEL_DEBUG` assertions `body_kept == 0` at the top of `comp_drive_body` and before each feed of the TLS body loop |
| Close, reuse, free | `kl_internal_http_server_conn_release` clears at its entry; `server_accept_on_accept` and `comp_setup_accepted` clear after the acquire; `kl_internal_http_conn_acquire` resets the per-connection fields; `kl_http_server_free` zeroes the count; the drain idle close skips a marked connection; the completion sweep treats a mark like a posted receive and clears it on the 408 path |
| Count check | `kl_internal_http_server_carry_check` (`KEEL_DEBUG`): the count equals the marks, at the start of every iteration, on both loops |

Details narrower than the text of 4.2, none running a callback:
- `kl_internal_http_comp_resume` into READING_BODY on a plaintext connection with no kept bytes asks for the
  receive at once (`comp_after_state`); `kl_internal_comp_post_recv` then marks instead of posting (4.9).
- The readiness carry drive checks the predicate again before it reads: a mark whose input an event
  drive of the same connection consumed in the meantime drives nothing, unless `carry_read` stands
  for a read event that was not acted on.

Choices:
- **One event head and one carried head per connection per iteration.** `carry_fired` does not stop
  an event drive of a connection that was not resumed in the iteration: an event drive reads input
  the client has just sent, and deferring it would need the event reported again. The bound stays a
  constant, 2 (`MC_Witness_TwoInTurn` shows it is reached; the native suite checks it on every loop).
- **The readiness predicate is `KlTls.pending()`**, applied at the shared transition, the resume
  entry points and the file-I/O completion. Marking after every kept-alive TLS answer, as the
  completion family does, would cost every answered TLS request a carry drive and an empty engine
  read, which starts a header deadline. The completion family keeps the conservative mark, which its
  drive needs and which costs it nothing extra: the carry drive posts the receive the answer's
  completion would have posted.
- **The per-drive byte caps are unchanged** (`KL_TLS_DRAIN_MAX` reads of the head and body drains;
  256 reads for the WebSocket and HTTP/2 reads). A drive that stops at a cap with input pending is
  marked and carried.
- **A suspension completed inside its own connection's frame** defers like any other (4.9). The
  stops reuse the existing machinery (kept bytes, the mark, the iteration stamp) at the points where
  a drive would feed or read on: `conn_dispatch_request_body`, the READING_BODY branch and the head
  drive's continuation in `kl_internal_http_conn_on_readable`, the TLS body loop of `comp_tls_drive_once`.

The models: `DispatchCarry`'s `Models:` block cites the implementation (the `Carry = TRUE` side);
`ri` and `SubsequentIteration` model 4.9, the own-frame case included. `Http1Reuse` (9.1) carries
`CarryPass`, the action `Carry` and `OneHeadPerFrame` (`MC_Buggy_NoCarry_OneHeadPerFrame`, `_C`).
