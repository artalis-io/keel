# Keel streaming & body-read contract (Phase 1)

Authoritative semantics for request-body and response streaming, **identical across the readiness
and completion axes** (the observable contract is the same; only the internal mechanism differs).
Companion to `docs/archive/designs/core_completion_plan.md`. Where a behavior is already enforced in
code, the enforcing symbol is named.

## Write side (response streaming / outbound)

Producers (the `KlHttpResponseWriteFn` returned by `kl_http_response_begin_stream`, SSE
`kl_http_sse_event`, chunked, WebSocket server frames, a handler writing a body) write into the
per-connection **outbound buffer** (`KlDrain`), never a
socket or event engine.

**Ownership: bytes are copied immediately.** A streaming write copies the supplied bytes before
returning; the caller may pass transient/stack memory and reuse or free it at once. A completion
backend may copy transport-owned bytes into its operation or borrow their submitted region until
physical retirement. Keel pins a borrowed region until that completion; growing or compacting a
queue must not move or release it. This backend policy does not change the immediate copying of
application bytes: Keel never borrows or takes ownership of the caller's write buffer.

**Backpressure: four outcomes** (via the drain, `KlDrain.max_size` bound):
- *accepted*: buffered (and, on readiness, opportunistically sent inline);
- *would-block / queue-full*: the write hit `max_size`; the producer must stop and wait for drain;
- *stream closed*: the peer/connection is gone;
- *error*: allocation or transport failure.

There is **one** writable/drain notification: the drain empties → the producer may write more (a
producer that still owns the stream: see "Producing later" below). On
the completion axis the bytes go onto the connection's output queue (the one TLS, WebSocket and HTTP/2
output use), which keeps ≤1 send in flight and moves a producer's backlog onto the queue from the WRITE
completion (`comp_tls_on_write`); nothing is ever sent synchronously on the loop thread. On readiness
it flushes on writability, including while the connection is suspended: a suspended connection whose
stream output is waiting has its fd watched for writability (on the same watcher as the hang-up watch)
until the drain empties, so a producer that stops at a high-water mark and resumes from `on_drain`
needs nothing else to wake it.
Both surface the same "buffer drained, resume producing" signal; no parallel callbacks with
divergent meaning.

**Bounded streaming: `kl_http_response_stream_try_writev`.** The non-fatal form of the same
outcomes, with KlStream's write contract (`docs/contracts/stream.md`, "Write") for a chunked
response:

- *One bound.* Every byte Keel holds for the response and has not handed to the kernel counts:
  its outbound buffer and, on a completion loop, the connection's output queue (posted sends
  included; ciphertext with TLS). The bound is the response's stream capacity,
  `KlHttpServerConfig.stream_capacity` (default 1 MiB, per response; `kl_http_response_stream_pending`
  and `kl_http_response_stream_capacity` read both).
- *Atomic admission.* A write is framed as one chunk and admitted whole (`ACCEPTED`) or not at all:
  `WOULD_BLOCK` (it fits the capacity, not the room left now), `TOO_LARGE` (it never fits),
  `CLOSED` (no open stream), `ERROR` (the stream failed; sticky). No byte of a refused write, framing
  included, reaches any queue. Because admission is decided against the one total before any byte
  moves, no layer below can refuse part of an admitted chunk; only an allocation or transport failure
  can stop one part way, and that is `ERROR` and ends the connection.
- *Writable edge* (`kl_http_response_stream_on_writable`): armed only by `WOULD_BLOCK`, disarmed by
  `ACCEPTED`, fired at most once per arming when pending falls below the capacity, from a progress
  point (a readiness writable flush of a suspended connection, a completion send completion), never
  from inside a write. A retry that does not fit yet returns `WOULD_BLOCK` again and re-arms. It fires
  only while the connection is suspended (a producer owns the stream), and never after the stream
  ended, failed or was reset, or after the op completed or was cancelled: `on_cancel` is the terminal
  signal. No wakeup is lost: `WOULD_BLOCK` means bytes are pending, so a progress point is coming (the
  suspended connection's write watch on readiness, the in-flight send's completion on completion).
  A refusal is remembered while no callback is installed, and a callback installed later, even after
  the output has gone, is told from a progress point without the producer polling. On readiness the
  loop arms the write watch for it before its next wait (`kl_async_sync_stream_interest`) and the edge
  fires from the writable report: at once if the socket has room, otherwise once the client reads (an
  empty outbound buffer does not mean the kernel's send buffer has room). On a completion loop no send
  may be left to complete, so the loop's next iteration fires it before it waits, with no transport
  event pending (`kl_http_comp_stream_edges`). Never from inside the install, and never once the op was
  completed or cancelled first.
- *End of stream.* `kl_http_response_end_stream` is never refused by the bound: its 5-byte terminal
  chunk goes behind everything accepted, outside the admission check.
- *Memory.* The capacity bounds pending bytes, not memory. Allocated capacity, for capacity C, the
  16 KiB flush chunk F and the TLS overhead O of what is queued (one record per TLS write, about 22
  to 29 bytes each; an admitted chunk is written in up to three writes, its size line with the first
  4 KiB, the rest, and the CRLF, so about 66 to 87 bytes per chunk), for a response written only
  through the bounded API:
  - outbound buffer: at most C + 5 (grows from 4 KiB by doubling, clamped to its cap C; the 5-byte
    terminator's allowance; never shrinks before the response is reset). A drain the caller enabled
    with no cap (`kl_http_response_enable_drain(..., 0)`) can reach just under 2(C + 5);
  - completion output queue: at most 2P, where P < 2(C + 5 + O + F) is its buffer (the smallest
    F times a power of two holding what is queued plus one absorbed TLS chunk, never smaller than
    before) and the second P is the previous buffer, kept while a send from it is in flight;
  - a completion backend's copy of the send in flight: at most min(256 KiB, C + O);
  - the response headers (a 512-byte buffer and up) and the TLS engine's fixed buffers.
  So readiness holds at most C + 5 plus headers and fixed TLS buffers, and a completion loop at most
  (C + 5) + 4(C + 5 + O + F) + min(256 KiB, C + O) plus the same: about 5C + 64 KiB + min(256 KiB, C).
  With TLS pending can exceed C by O (admission counts plaintext; the queue holds ciphertext): for
  C up to 1 MiB on a completion loop that is the last admitted chunk's records, since the outbound
  buffer then never holds plaintext (the queue's own 1 MiB producer bound is never reached); above
  that, plaintext waiting in the outbound buffer adds its records when it is encrypted. None of it
  grows with the response's length. (Measured:
  relaying 32 MiB at C = 64 KiB, the relay server's own allocations grew by 77 KiB on kqueue and
  under 300 KiB on pollcomp.)
- *The legacy writer* (`begin_stream`'s `KlHttpResponseWriteFn`) keeps its semantics: fatal at its
  outbound buffer's cap (`stream_capacity`, 1 MiB by default), and on a completion loop not counting
  the output queue, so a producer pacing itself on `kl_drain_buffered` keeps working. A suspended
  producer's total stays finite (outbound buffer plus the queue's own 1 MiB producer bound); inside
  the handler, on a completion loop, the queue still takes everything the handler writes until it
  returns (nothing can be sent meanwhile), as before. The bounded API counts the queue in both
  cases, so it is the one to use when the total must be bounded.
- *Mixing the two writers on one response.* The capacity bound holds only for a response written
  exclusively through the bounded API. Legacy writes count toward pending output but are not refused
  by the bound, so pending can exceed the capacity. Framing and order stay intact either way (both
  append whole chunks to one ordered pipeline); a bounded write then returns `WOULD_BLOCK` until
  pending falls back under the capacity, and its edge fires when it does.
- *Compressed streams* (`kl_http_compress_stream_try_write` / `_try_end` / `_release`,
  `<keel/http_compress.h>`): the same statuses, capacity and edge.
  - *Admission.* A write is admitted against the codec's worst case for that input
    (`KlCompress.flush_bound`, framed as one chunk) before the codec is touched, so a refused write
    leaves the codec and the output unchanged. The bound's overflow value, `SIZE_MAX`, is
    `TOO_LARGE`. An accepted write is compressed and flushed whole (`KL_COMPRESS_FLUSH_SYNC`): its
    bytes go out as one chunk at once, decodable on arrival, and the codec retains nothing for later
    output. A HEAD response takes writes without running the codec.
  - *Failure.* A codec without `flush_bound` is refused (`ERROR`) and never fed. Once a write is
    admitted, a failed staging allocation, a codec failure, or output past the codec's own bound is
    `ERROR` for the compressed stream and the response's stream alike (sticky; the connection
    closes): the codec may have advanced, so nothing could resume it.
  - *Closed.* A write that answers `CLOSED` (the response's stream ended, or was reset or
    released) releases the codec and staging buffer at once, as `_try_end` does; later calls answer
    `CLOSED` too, and `_release` remains safe.
  - *Finish.* `_try_end` admits the codec's finish the same way: `WOULD_BLOCK` arms the edge and
    leaves the codec untouched however often it is retried; the finish's worst case is fixed once
    nothing more is written, so it fits once pending drains far enough. `TOO_LARGE` means it never
    can (a capacity below the codec's finish, a few dozen bytes for gzip): permanent, and the
    stream is released with `_release`, which writes nothing (also the way to abandon a stream from
    `on_cancel`). The terminal chunk then follows outside the bound as above.
  - *Mixing with the legacy compressed writer* (`kl_http_compress_stream_write`, which does not
    flush): `flush_bound` counts the output still owed for input such a write left in the codec, so
    a later bounded write or finish stays within what it was admitted against. The capacity bound
    itself holds, as for uncompressed streams, only for a response written exclusively through the
    bounded API: the legacy writer is not refused by it.
  - *Memory.* In addition to the stream's own terms above: the codec's session (fixed; miniz's
    deflate state is 319,352 bytes) and one staging buffer holding a flush's output before it is
    admitted, at most the largest admitted bound and so under C (kept and reused, freed when the
    stream ends or is released). Nothing else is retained: with every accepted write flushed the codec
    holds no input or output for later. So a compressed stream adds at most C plus the codec's fixed
    state, independent of the body's length. (Measured: 12 MiB through a stalled reader at
    C = 64 KiB peaked at 458 KB of server allocations in all, codec state included.)
  - *Cost.* Flushing every write costs ratio on very small writes: measured with miniz at level 6, a
    stream of ~180-byte SSE events became about 15% of its size on the wire instead of 1.4%
    unflushed, while 1 to 4 KiB writes cost 1.6 points and 64 KiB writes nothing measurable; the
    unflushed stream delivered none of those events until it ended.

**Producing later: suspend.** A stream belongs to its producer only while the handler runs or the
connection is suspended (`kl_async_suspend`). To push events later (an SSE feed driven by a timer,
a watcher or another connection), begin the stream, suspend from the handler, write while suspended, and end the
stream from the resume (`on_resume`). A suspended connection is out of the event loop for reads (only
its hang-up, per `KlHttpServerConfig.suspended_hangup`, is watched; on a readiness loop, while stream
output waits, so is its writability, which moves the output) and exempt from the idle timeout, so
a quiet stream costs nothing and is not cut off at `read_timeout_ms`. A
handler or resume that returns without suspending gives the response up to the connection, which
finishes it as it finishes a buffered response, on both axes: what it wrote is flushed (the outbound
buffer, if anything is still in it); then a stream that was ended is kept alive for the next request
only on an HTTP/1.1 request that permits persistence (HTTP/1.0 has no chunked framing, so a streamed
response to it always closes, whatever Connection header it sent; a custom parser that reports no
version, 0.0, is not treated as 1.0), and one that was never ended (no terminating chunk) ends the
connection, never kept alive. A connection that ends after a response ends through the bounded
post-response drain when request input may still be unread, never with a close that resets the
response away. A
drain callback registered on the response (`kl_drain_on_drain` on `res->drain`) does not keep an
unsuspended stream open: once the drain empties with the stream unended and the connection not
suspended, the response is over. What such a callback writes before it returns (more chunks, the
terminating chunk) is still this response's: the response is over only once that is sent too, on
both axes, and a connection is never reused while its response holds unsent output.

**A rejected request's streamed answer.** Once a response head has been committed, a subsequent
request-body rejection must not inject another response or discard pending response output merely
because the response is buffered, file-backed or streamed. When a streaming handler already sent its
answer's head (a stream, or a buffered or file-backed response sent directly with
`kl_http_response_send`) and the request body then fails (a reader's limit, the body deadline), no
error response follows it: the answer is finished, never kept alive, and meanwhile the rest of the body is read and discarded within the post-rejection
drain's bounds (`reject_drain_max_bytes`, `reject_drain_timeout_ms`), so a client that uploads before
it reads is not left blocked behind it. Past those bounds the server stops reading, never sending:
the answer still goes out whole. Once it is handed to the kernel the connection half-closes and,
unless the client already finished sending, lingers: it discards up to
max(`reject_drain_max_bytes`, `max_body_size`) more bytes, then reads no more until the client
hangs up (a FIN makes it read on to the client's end of stream, then close cleanly) or
`read_timeout_ms` passes. A close over unread input would be a reset, which drops
the server's send queue and so whatever of the answer is still queued in the kernel (and a Windows
client discards what it has received but not read). Bounds in docs/contracts/early_rejection_drain.md. A client that reads while it
uploads therefore always gets the whole answer; one that will not read before its whole (over-long)
upload is taken waits, as it did before, until the idle timeout (`read_timeout_ms`) ends the
connection.

**Termination is final.** Once `kl_http_response_end_stream` succeeded, no writer may add body
bytes: the legacy writer (and SSE and `kl_http_compress_stream_write`, built on it) returns -1, the
bounded writes return `CLOSED`, and nothing reaches the wire, so no chunk ever follows the
terminating chunk. The refusal is not sticky: the ended body stays intact. `kl_http_compress_stream_end`
on a response that was already ended writes nothing (no codec finish after the terminator),
releases the codec and returns -1. A connection is reused for another request only after the whole
response framing was sent; a stream never ended is never kept alive.

**Lifetime: the response is the connection's, not the producer's.** A `KlHttpResponse *` is a
pointer into the connection's slot, not a handle with an identity, so it is valid for a producer
only while the stream is its own: from the handler until the op completes or is cancelled. After
`on_cancel`, or once the op completed (`kl_async_complete`) and the response ended, do not use the
response, nor a `KlHttpCompressStream` or SSE handle over it. What a stream call does in each state:

| State of the response | Body writes, `end_stream`, a new `begin_stream` |
|---|---|
| live, the application's (begun, not ended) | writes accepted; `end_stream` ends it |
| ended (`end_stream` succeeded) | writes rejected (-1 / `CLOSED`), nothing written; `end_stream` returns 0 again; a new begin rejected |
| reset for the connection's next request (`kl_http_response_reset`, keep-alive) | rejected, nothing written, until the next request initializes it |
| released, storage still valid (`kl_http_response_free`, the connection closed) | rejected, nothing written |
| storage re-initialized for another request (the slot's next request or connection) | the previous pointer is **invalid**: it cannot be told apart from the new response's own, so calls through it act on that response |

The last row is a documented boundary, not a guarantee: nothing in the pointer says which request
it was taken for, so that window is the caller's to avoid (stop producing from `on_cancel` and
before completing the op). A response begins at most one stream: a begin after the first, or after
its end, is refused and changes nothing. Keel's own deferred work (the writable edge, on_drain, the
op's deadline and hang-up watch, completion callbacks) is tied to the connection and re-validated
(the op still attached, the connection's generation unchanged, its state) before it acts, and a reset
or release clears the response's callbacks, so none of it reaches a later request.

**Reuse needs an ended message.** A connection is kept alive for another request only once the
current request's message has ended: its body's framing is complete, or it declared no body. A
response sent while the body is not all read (a request suspended part way through its body and
answered without awaiting the rest) is still sent whole, and the connection then ends through the
bounded post-response drain, whatever the response's head said about keep-alive.

**Pipelined requests are not supported.** HTTP/1.1 requests are served one at a time per
connection. When bytes of a further request arrive together with the current one (read in the same
receive), the connection is not reused: the current response says `Connection: close` (unless the
handler set a Connection header itself, or any byte of its head was already sent), is sent in full, and the
connection then ends through the bounded post-response drain (`docs/contracts/early_rejection_drain.md`)
rather than a close that could reset the response away. The client resends the later requests on a
new connection. Empty lines after a request (a CRLF after a body) are not a request and do not end
keep-alive.

**A committed head is immutable.** Once any response header bytes have been transmitted, the
serialized response layout must remain immutable. Deciding after that point that the connection
ends with this response (a pipelined request, an unread or failed body, a short-circuit) changes
only whether the connection is reused, never the response: a head that went out saying
`Connection: keep-alive` keeps saying it, the rest of the response (a buffered send resumed from
where it stopped, including part way through its head) follows in that same layout, and the
connection then closes. A head not yet begun says `Connection: close` instead.

**A send that fails on its transport is terminal.** A buffered, empty or file response whose
`kl_http_response_send` fails on its transport is committed and failed (`headers_sent` and
`stream_error`): over TLS on any failure (the session returned an error, or a WANT_WRITE spin on a
file head gave up), whether or not the session took a byte, since a record may be partly out and a
failed session takes no further write; over plaintext once any byte of it is out. A file body's
`file_offset` then counts exactly the bytes the transport took (the TLS branch and the plaintext
fallback for a provider without sendfile; a sendfile moves the offset itself, and its failure, or a
file that ends short, fails the response too), so nothing is read again and resent. The failure is
sticky for the response's lifetime: every later send returns -1 and writes nothing (a handler's
direct send followed by the server's driver, a writable event), the response is never reported as
delivered, and the connection closes instead of being reused. A WANT_WRITE (0) alone fails nothing:
the send yields and a later one resumes. Only retirement (`kl_http_response_reset` for a kept-alive
connection's next request, which a failed response's connection never reaches, or
`kl_http_response_free`) ends it. A stream begun with no outbound buffer whose head fails over TLS is
committed and failed the same way. A server connection whose TLS session failed a write (a
response's send, a stream write, a 100 Continue or rejection answer, a WebSocket or HTTP/2 frame, a
completion loop's encryption) gets no further TLS I/O from the core: no `close_notify`, no write
through the connection (a WebSocket close frame or an HTTP/2 GOAWAY is refused before the session
sees it), and no drain or linger, which would read the session (the connection closes instead). Its
session is still reset and freed and its socket closed. The drain's refusal is what closes a
connection whose rejection answer failed; the refusals in a completion loop's discard of a rejected
body and in its encryption of a response are defensive second guards that no tested path reaches
with a marked connection (it closes first), kept so a later path cannot do TLS I/O on the session.
The core does not depend on the adapter for this; the `KlTls.write` contract in
`include/keel/tls.h` (a write error is terminal for the session and the adapter latches it) is a
second, independent guarantee for any other caller. Transport acceptance is not delivery: a send
that returned 0 means every byte was accepted by the socket or the TLS session, not that the peer
received it.

The access log follows the same line. For a buffered, empty or file response it is called once the
send returned 0 (every byte accepted by the transport, which does not mean the peer received them);
a response whose send failed is not logged, so a failed response is never logged as delivered. A
streamed response is logged when the server finishes or closes it, also when the stream failed: its
entry does not say the body was complete. `KlHttpAccessLogFn` carries no failure field; adding one
would change the callback's signature (an ABI break for every embedder), so it is left as is.
The unit cases are the `send_fail` suite in `tests/protocols/http/test_http_response.c`; the server
cases (no delivery, no access-log entry, no reuse, no `close_notify`, every path that fails a
session) are in `tests/protocols/http/test_tls_integration.c`; real sessions over each adapter are
in `integrations/tls/mbedtls/tests/tls_e2e.c` and `integrations/tls/openssl/tests/tls_e2e.c`.

## Read side (request-body streaming / inbound)

A body reader (`KlHttpBodyReader`: `on_data` / `on_complete` / `on_error` / `destroy`) receives body
chunks. `on_data` returns `0` to continue or `-1` to **abort** (→ 413 / connection teardown).

**Flow control: continue / pause / abort:**
- *continue*: `on_data` returns 0.
- *pause*: `kl_http_request_pause_body(req)`: stop reading more body bytes off the connection, bounding
  accumulation, without aborting. Idempotent; loop-thread only; callable from `on_data` or later
  (a watcher/timer/thread-pool completion when a downstream sink drains). Readiness drops READ
  interest immediately; completion stops posting the next recv; the one already-submitted recv may
  still complete (≤1 more chunk, bounded). A paused conn holds no unbounded buffer: unread bytes stay
  in the kernel socket buffer, and the parser retains only its partial frame. A pause takes hold for
  the reader at once (since 3.6.2): from the `on_data` that paused, no further `on_data` and no
  `on_complete` runs until the resume, including for input already read (the later chunks of a
  chunked body read together, its terminal chunk, the rest of a TLS record, that last receive). Such
  input is kept in the read buffer, in order, and fed first on the resume. The same holds for a
  suspension from `on_data` (until `on_resume` awaits the body) and for an answer `on_data` selects
  (the rest reaches no callback; the answer says `Connection: close`). The end of the body is held
  the same way: when the bytes that end it (a Content-Length body's last bytes, a chunked body's
  terminal chunk) reach the reader with or after the `on_data` that suspended or paused,
  `on_complete` is owed and runs once, after anything kept, when `on_resume` awaits the body or the
  read is resumed; after an answer selected in `on_data` the reader gets only its `destroy`. A body
  error in bytes kept this way is found when they are fed; an `on_data` that itself refuses the body
  (returns -1) gets its `on_error` at once, and a suspension it started stands (`async.h`). While
  `on_complete` is owed a client that leaves cancels a suspension (`on_cancel`, the reader gets only
  its `destroy`); a paused body's client is seen leaving as before: a reset on epoll and poll at once
  (`on_error`, then `destroy`); the end of input (a FIN), on every backend, and a reset on kqueue and
  the completion loops by the read deadline (a 408, then only `destroy`). Covered for Keel's chunked
  decoding and the built-in request parser; a custom `KlHttp1RequestParser` that calls
  `on_complete` itself is not.
- *resume*: `kl_http_request_resume_body(req)`: re-enable reading. Idempotent (a no-op unless a pause is
  in effect). Input kept while paused goes to the reader first; then readiness re-arms READ and
  completion posts a fresh recv (`kl_http_comp_post_read`).
- *abort*: `on_data` → -1.

- *complete*: once `on_complete` ran, nothing the client sends next belongs to the request. A
  streaming route that does not answer then leaves its connection waiting in the body phase, and no
  more input is read (`kl_http_conn_body_read_stopped`): a readiness loop registers no interest, a
  completion loop posts no receive. A pipelined request stays in the kernel or in the TLS engine and
  is served after the answer on a kept-alive connection; bytes taken in the read that ended the body
  end keep-alive ("Pipelined requests are not supported" above). A streaming request that declares
  no body has nothing to read and waits the same way. The client's end of input is not looked at
  either: it does not end the request, and the reader gets no `on_error`. The loops differ only in
  what they report unasked: epoll and poll report a hang-up or an error, which closes the connection;
  kqueue, Windows `select()` and the completion loops report nothing. An answer that comes later
  comes through `kl_async_suspend` / `kl_async_complete`: suspend from `on_complete` (or the handler),
  while the request is still being handled, and complete the op later from anywhere on the loop
  thread. `kl_async_suspend`, `kl_http_request_send_response` and `kl_http_request_await_body` take
  effect only when the innermost frame on the stack drives the request: its handler, a body reader's
  callback, an op's `on_resume`, or a thread that frame handed its execution context to; elsewhere
  the writers do nothing and `kl_async_suspend` returns -1. (Up to 3.6.1 this contract described
  suspending from a timer, a watcher or a `done_fn` and completing at once; 3.6.2 withdraws that
  pattern for security reasons. A request left waiting unsuspended can then only end at its deadline.) While suspended,
  the request is bounded only by the op's
  own deadline and the hang-up policy (`suspended_hangup`), and one with no deadline, whose client
  stays connected, has no bound at all; while not, by the idle deadline
  (`read_timeout_ms`, which is always set) and, for a body read past the head's own read,
  `body_timeout_ms`, answered with a 408. A connection that ends with input unread may be reset by the
  operating system.

A conn that stays paused is **not** exempt from the idle-read timeout: an indefinitely paused
consumer is eventually timed out (backpressure/slowloris defense).

## Termination (both sides): exactly one terminal outcome

- **orderly finish**: response fully sent / body fully read → `on_complete`.
- **protocol/application abort**: `on_data` → -1, or the handler errors.
- **cancellation**: the consumer is no longer interested (aborts the body / closes the stream).
- **peer close**: recv 0 / reset → `on_error` then teardown.
- **timeout**: idle/read deadline → teardown.

The connection driver guarantees a single terminal path: the body reader gets `on_complete` XOR
`on_error` (never both), then `destroy`. A body the server refuses as it reads it (a chunked framing
or parse error, `on_data` -1, a failed 100 Continue or head copy) gets one `on_error`, and body
processing ends there: for that request `kl_http_request_await_body` does nothing, so the body is not
read again. Request execution has not ended: the request may still be answered from that `on_error`
with `kl_http_request_send_response` where a handler is driving the request (a parked streaming
handler), or after a suspension made from it (`kl_async_suspend`, `kl_async_complete`); a resume that
asks for the body (refused) and builds no answer gets the refusal's own status (413, or 500 where the
head could not be copied) instead of an empty 200; one that does not ask for it is sent as it stands. Where the 100
Continue could not be written, the connection itself is lost. On teardown while paused, the conn releases through the
normal completion/close path (no dangling op, no double release; verified under ASan by
`test_read_flow_control.shutdown_while_paused`).

## Lifecycle & reentrancy

- The `KlHttpRequest`/`KlHttpConn` (and thus `kl_http_request_pause_body`/`resume_body`) are valid throughout the
  body-read callbacks. `pause`/`resume` may be called from inside `on_data`.
- The body reader object is owned by Keel and destroyed after `on_complete`/`on_error`; do not use
  it afterward. Recording results into caller-owned state (not the reader) survives destruction.
- All pause/resume/stream calls are single-loop-thread only. Cross-thread hand-off goes through
  `KlThreadPool` + the loop (the pause/resume are then issued from the done-callback on the loop).

## Tests

`tests/protocols/http/test_read_flow_control.c` is model-independent and runs over readiness (`make test`) and the
completion backends (pollcomp locally, io_uring via `IOURING_TEST_SUITES`): pause mid-body → async
timer resume → full body delivered + `on_complete`; and shutdown-while-paused → clean teardown
(ASan-clean). Fragmentation / split header-body completions / large streams / short writes /
backpressure enter-exit / peer reset / timeout are exercised across the existing smoke + integration
suites over both axes.
