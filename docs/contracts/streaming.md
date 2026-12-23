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

**One body per response: buffered or streamed, never both.** A response's body is set either by a
buffered setter (`kl_http_response_body_borrow`, `kl_http_response_body_copy`,
`kl_http_response_json`, `kl_http_response_error`, `kl_http_response_body_compress`,
`kl_http_response_file`) or by beginning a stream (`kl_http_response_begin_stream`,
`kl_http_sse_begin`, `kl_http_compress_stream_begin`).
- *Setters replace each other.* Before the response is committed a setter replaces the body an
  earlier one set; the last body set is the one sent. The header lines a setter derived from the
  body it set go with that body; application headers stay ("Header ownership", below). A file
  body's descriptor is closed once, by the setter that
  replaces it (another file included; the same descriptor set again is kept), or else when the
  response is reset or freed.
- *A body refuses a begin.* Once any setter has set a body, an explicitly empty one (`len` 0)
  included, every begin is refused (-1): in a frame of the request or out of frame through the
  suspension's token, over HTTP/1.x and HTTP/2, and for SSE and compressed streaming before they add
  a header (all three share one check, `kl_internal_http_response_stream_can_begin`). A refused begin
  preserves the response: its body, status and headers are unchanged and its out-parameters are
  left untouched, so the buffered response is what is sent (a HEAD request gets its head). A file
  body's descriptor stays the response's and is closed once, when the response is reset or freed.
  To answer with a fallback when a stream cannot begin, attempt the begin first and, if it fails, set
  the fallback body only when `kl_http_response_committed` answers 0 (*a failed begin*, below).
  There is no call that clears a body.
- *A failed begin is committed or untouched.* A begin that fails once it has started (an allocation,
  the transport, or the outbound buffer's bound refusing part of the head) leaves one of two states.
  If any byte of its head may have left (written, or kept in the outbound buffer to be written; on
  TLS, any failure once the head's write has started, whether or not the session took a byte, since
  a failed or would-block TLS write leaves the session's state unknown), the response is committed
  and failed: every setter, a fallback body included, is refused, nothing more of it is written, and
  the server closes the connection after the partial head. If nothing left, the status and every
  header the begin added (Transfer-Encoding, and SSE's and compressed streaming's own) are as they
  were, so a fallback body is sent exactly as it would have been without the begin; only its body
  mode differs: it stays a stream whose head never went out, with no stream error (a second begin
  is refused, and with no fallback the connection closes, HTTP/2 answers 500). There is no partial state in between: `kl_http_response_committed` is the
  test. A begin with no write target at all (a response bound to no socket, TLS session or HTTP/2
  stream sink, which includes an HTTP/2 stream whose session has no streaming ops) is such a failed
  begin with nothing out, not a refusal: its status and headers are unchanged, but its body mode is
  a stream, which is how that HTTP/2 stream is answered 500 when no fallback body is set.
- *A stream refuses the setters.* Once a stream has begun, every buffered setter is refused and
  changes nothing: the stream is the body. A begun stream is committed (below), so
  `kl_http_response_status` and `kl_http_response_header` are refused there too.

**Header ownership.** A response's header lines are of three kinds, and who owns a line decides
what replaces it.

- *Framing*: Content-Length and Transfer-Encoding, the Connection: keep-alive / close the server adds
  on HTTP/1.x, and on HTTP/2 the `:status` and the removal of connection-specific fields. The
  framework's: they are derived from the body mode when the head is built (a begin's
  Transfer-Encoding: chunked is written into the header lines by the begin itself).
  `kl_http_response_header` refuses Content-Length and Transfer-Encoding (-1, nothing changed). An
  application Connection header keeps its existing meaning (its close option is honoured; other
  tokens are sent beside the server's keep-alive).
- *Derived representation metadata*: lines a body operation derives from the body it installs.
  Content-Type (`kl_http_response_json`: application/json; `kl_http_response_error`: text/plain;
  `kl_http_sse_begin`: text/event-stream), Cache-Control: no-cache (`kl_http_sse_begin`), and
  Content-Encoding with the Accept-Encoding member of Vary (`kl_http_response_body_compress`,
  `kl_http_compress_stream_begin`). A response holds at most one derived line per field. They belong
  to their body: a body setter that replaces the body removes every line derived from the previous
  one, then derives its own. The plain setters (`kl_http_response_body_borrow`,
  `kl_http_response_body_copy`, `kl_http_response_file`) derive nothing, so after them no derived
  line remains (a json or error Content-Type included); so does a compression that falls back to the
  plain body (it did not shrink it) or an empty one.
- *Application headers*: `kl_http_response_header`, middleware (CORS's Vary: Origin and its
  Access-Control-* fields), and on stream 1 of an h2c upgrade the lines the HTTP/1.1 phase set (the
  lines derived there are not carried: their body is not). A body operation never removes or
  replaces one. `kl_http_response_header` refuses an empty name and a name containing ':' (-1,
  nothing changed): the field a line belongs to is what precedes its first ':', and the ownership
  rules here identify a field's lines by that name, so they rely on this refusal. It is the only
  field-name check made (general field-name validation is deferred, below).

*Precedence.* An application value takes precedence over a derived one where that stays consistent
with the operation's contract:
- Content-Type and Cache-Control: the application's value wins, in either order. A derived setter
  that finds an application value of the field derives none and still succeeds (its body, status
  and stream are set as usual), and `kl_http_response_header` for a field that is currently derived
  removes the derived line before it adds the application's. This holds because these fields only
  label the representation: what json, error and SSE promise is the body, the status and the
  framing, and the label is the application's to refine (application/problem+json, a charset). The
  application's label is sent whatever it says.
- Vary is a list: the derived member is Accept-Encoding only. An application Vary line that lists
  Accept-Encoding (in any letter case, alone or among others) supersedes the derived member as
  above; one that does not (CORS's Origin) is sent beside it, and neither removes the other.
- Content-Encoding has no precedence: it says what the bytes are, so an application value cannot
  stand in for compression's or the reverse. The rule is symmetric, and each refusal is -1 with the
  configuration and its ownership as they were:
  - if the application owns Content-Encoding, framework compression is refused
    (`kl_http_response_body_compress`, `kl_http_compress_stream_begin`);
  - if compression owns it (the body is one compression encoded), the application's
    `kl_http_response_header("Content-Encoding", ...)` is refused;
  - replacing the compressed body with a plain body removes the derived encoding metadata (its
    Content-Encoding and Vary member), and the application may then set its own.
  An application Content-Encoding on a plain body is the application's statement about bytes it
  encoded itself.

*Ownership is not multiplicity.* The contract guarantees that derived lines are replaced with their
body and never duplicate an application value of the same field. It does not guarantee a head without
repeated fields: `kl_http_response_header` appends, so an application that adds a field twice (two
Content-Type lines, two Set-Cookie lines) sends both, unmerged and unvalidated.

*The field limit.* A response holds at most `KL_HTTP_RESPONSE_MAX_HEADERS` (64) application
fields, on HTTP/1.x and HTTP/2 alike. The limit counts lines, not names: a field added twice counts
twice, and a connection-specific field HTTP/2 does not send still counts. `kl_http_response_header`
refuses the call that would add one more (-1, the header lines, their ownership marks, the status and
the body as they were, checked before any allocation); the fields already set are sent as set. An
application Content-Type, Cache-Control or Vary listing Accept-Encoding that would supersede a
derived line counts as an added field: at the limit it is refused and the derived line stays. Derived
and framing lines never count: room for them is reserved beside the limit (at most one derived line
per field, four in all, and the begin's Transfer-Encoding), so a full response still takes any body
or stream, and replacing a body, with its derived lines, consumes none of the limit. A response
reset for the next request on a kept-alive connection starts from an empty count. The reserve is
enumerated, with the lines generated outside the header block (status line, Content-Length,
Connection, `:status`), in `src/protocols/http/http_response_internal.h`; adding a derived or a
framing field without raising it fails the build. The built-in CORS middleware counts its fields
before it adds any: when they do not all fit it adds none, answers 500 and short-circuits (an
allocation failure part way also answers 500; a field added before it may stay). On a response an
earlier middleware committed it fails an open stream (`kl_http_response_stream_fail`) and
short-circuits: neither a replaced answer nor a stream whose producer, the handler, never runs.

*Refusal and failure: two contracts.*
- Configuration setters (`kl_http_response_status`, `kl_http_response_header`, the body setters,
  `kl_http_response_body_compress`): a call that returns -1, refused or failed, preserves the
  previous valid configuration: the status, the header lines and which of them are derived, the body
  mode, the body and what the response owns of it (an owned body stays allocated, a file body's
  descriptor stays the response's and open). Each takes its fallible steps (an allocation, a
  compression, room in the header buffer) before it changes anything.
- Begin operations (`kl_http_response_begin_stream`, `kl_http_sse_begin`,
  `kl_http_compress_stream_begin`): a refused begin changes nothing; a begin that fails follows the
  commitment and recovery semantics of *a failed begin* (above), which this contract does not change:
  with nothing of its head out the status and the lines it added (the derived ones and their marks
  included) are as they were but its body mode is a stream, and part way the response is committed
  and failed.

All of this is configuration: from the commit on every one of these calls is refused (below). The
header lines (`hdr_buf`) stay the complete configured view, the application's and the derived ones,
from which the head is built; only the framing fields are added when it is built, so a caller that
inspects a response after `kl_http_router_dispatch` sees what will be sent.

Deferred, outside this contract (one line each):
- the headers of framework-generated rejections: one policy for HTTP/1.x and HTTP/2 (HTTP/1.x
  rejects a request it refuses, a 413 for instance, with fixed bytes and none of the application's
  headers; HTTP/2's 413 and 408 and both protocols' 404 and 405 go through `kl_http_response_error`,
  keep them, and defer to an application Content-Type);
- status-specific framing: a Content-Length on a 1xx, 204 or 304 answer;
- a byte bound on a response's header block: none on HTTP/1.x; on HTTP/2 only nghttp2's own send limit (`max_send_header_block_length`, 64 KiB of encoded block by default), applied at send time after the submit, which Keel does not check;
- general field-name validation and header normalisation (field-name token syntax beyond the empty
  and ':' refusal above, whitespace around a name, merging);
- public calls that replace or remove a header.

The suites `tests/protocols/http/test_http_response_headers.c` (HTTP/1.x wire, the provenance cases,
the all-or-nothing cases under a failing allocator, begin undo, router inspection) and
`tests/protocols/http2/test_http2_response_headers.c` (the same cases as submitted to an HTTP/2
session) hold this contract. The TLA+ models do not: they abstract the configuration to one value and
check its immutability and ownership on refusal, not which lines it holds or who owns them.

**A committed response refuses every change.** One response lifetime passes through three
conceptual states. They describe the existing fields (the head markers `headers_sent`, `send_offset`
and `head_committed`; `stream_ended`; `stream_error`; the released state): there is no separate
state variable.

- *MUTABLE*: the status, the headers and the body configuration (its framing, buffered, file or a
  stream, and its body) may change, under the one-body rule above.
- *COMMITTED*: the head was handed to an output. The configuration is immutable; transport progress
  and the operations a begun stream permits (its writes, its end, its control calls) continue.
- *TERMINAL*: production ended (the stream's end accepted, or a buffered or file response sent in
  full) or failed (a stream or transport failure, `kl_http_response_stream_fail`,
  `kl_http_response_stream_abort`). A committed response stays committed. Its resources are retired by
  the object's lifecycle (`kl_http_response_reset`, `kl_http_response_free`). `stream_ended` is not a
  terminal marker by itself: it also seals a response that never produced (`kl_http_response_free`
  sets it, so does the HTTP/2 request deadline on its stream, and so does an HTTP/2 connection's
  release on every one of its streams, begun or not, before its close notifications run), so no
  stream can begin on it. An abort is a failure only while the body's end has not been handed to the
  session; after that it is refused and the response stays complete ("Abort" below).

Commitment means the same on a readiness loop, a completion loop and an HTTP/2 stream; only the
timing of the transmission differs. It does not mean delivered: the bytes may still be queued, or
never arrive. A transport failure never makes a response mutable again.

| Path | Committed when |
|------|----------------|
| HTTP/1.x buffered or empty, readiness | its head is assembled for its first send (`kl_internal_http_response_build_iovec`: a handler's `kl_http_response_send`, or the server's send after the handler), before any byte goes out |
| HTTP/1.x buffered or empty, completion | the server assembles its head for the posted send (`kl_internal_http_response_build_iovec`) |
| HTTP/1.x file | its head is assembled for sending: the readiness send, or the completion loop's assembly before the zero-copy file send |
| HTTP/1.x stream (`kl_http_response_begin_stream`, `kl_http_sse_begin`, `kl_http_compress_stream_begin`) | the begin succeeds (its head written or queued), or fails after any byte of its head may have left (committed and failed) |
| HTTP/2 stream | the begin submits the stream's HEADERS |
| HTTP/2 buffered or file answer | the server submits it (after the handler, or a request deadline's 408) |
| HEAD | at the same points as the method's response: the head is all it sends |

A 100 Continue and a 101 (WebSocket, h2c) are written by the server's own paths, not through the
response, and commit nothing: after an upgrade the connection's `KlHttpResponse` is never sent.

`kl_http_response_committed` (public) answers 1 from the commit on. It is monotonic within one
response lifetime: nothing about the transmission (a failed send, a reset by the peer, a failed or
aborted stream) makes it answer 0 again. A lifetime ends when the response is retired:
`kl_http_response_reset` (a kept-alive connection's next request) or `kl_http_response_free` then
`kl_http_response_init` (a server slot's next connection) start a fresh, mutable lifetime, and the
predicate answers 0. A 0 does not make every setter eligible: a released response refuses every
setter, and the one-body rule still applies.

From the commit on, every call that would change the configuration is refused:
`kl_http_response_status`, `kl_http_response_header`, every body setter
(`kl_http_response_body_borrow`, `kl_http_response_body_copy`, `kl_http_response_file`,
`kl_http_response_json`, `kl_http_response_error`, `kl_http_response_body_compress`),
`kl_http_response_enable_drain`, and every begin. A refusal returns -1 (`kl_http_response_body_borrow`
and `kl_http_response_file` return nothing: they change nothing), and it:

1. mutates no state of the response (status, header bytes, body, framing, send progress, outbound
   buffer, sink);
2. transfers no ownership (a descriptor offered to `kl_http_response_file` stays the caller's; nothing
   borrowed is kept);
3. releases no resource (a file body's descriptor stays the response's, so a send still reading it, a
   sendfile or a completion loop's zero-copy file send, keeps it until the lifecycle retires the
   response; an owned body stays allocated);
4. does not disturb output already accepted (nothing is written, dropped or reordered).

The access log therefore reports the status that was sent. The calls that carry a committed response
to its end stay accepted: the stream writes, `kl_http_response_end_stream`, the stream control calls,
and on a readiness loop a further `kl_http_response_send`, which resumes it unless it failed (below). HTTP/1.x has no
trailers: a header after the commit is refused, not sent after the body. `kl_http_response_reset` and
`kl_http_response_free` are object lifecycle, not configuration: the contract does not refuse them,
and their ownership preconditions still apply (a server connection's response is reset and freed by
the server). The connection's own keep-alive guard (`conn_head_committed`, `http_connection.c`) is a
narrower duplicate of the predicate (the head markers without `head_committed`); unifying them is
deferred.

**A send that fails on its transport is terminal.** A buffered, empty or file response whose
`kl_http_response_send` fails on its transport is committed and failed (`headers_sent` and
`stream_error`, as a begin that fails after part of its head may have left): over TLS on any failure
(the session returned an error, or a WANT_WRITE spin on a file head gave up), whether or not the
session took a byte, since a record may be partly out and a failed session takes no further write;
over plaintext once any byte of it is out. A file body's `file_offset` then counts exactly the bytes
the transport took (the TLS branch and the plaintext fallback for a provider without sendfile; a
sendfile moves the offset itself, and its failure, or a file that ends short, fails the response
too), so nothing is read again and resent. The failure is sticky for the response's lifetime: every later
send returns -1 and writes nothing (a handler's direct send followed by the server's driver, a
writable event), the response is logged once, as `KL_HTTP_ACCESS_FAILED` (never as completed), and the connection closes instead of
being reused. A WANT_WRITE (0) alone fails nothing: the send yields and a later one resumes. Only
retirement (`kl_http_response_reset` for a kept-alive connection's next request, which a failed
response's connection never reaches, or `kl_http_response_free`) ends it. A server connection whose
TLS session failed a write (a response's send, a stream write, a 100 Continue or rejection answer, a
WebSocket or HTTP/2 frame, a completion loop's encryption) gets no further TLS I/O from the core:
no `close_notify` (it is recorded as abandoned), no write through the connection (a WebSocket close
frame or an HTTP/2 GOAWAY is refused before the session sees it), and no drain or linger, which
would read the session (the connection closes instead). Its session is still reset and freed and its
socket closed. The drain's refusal is what closes a connection whose rejection answer failed; the
refusals in the linger, in a completion loop's discard of a rejected body and in its encryption of
a response are defensive second guards that no tested path reaches with a marked connection (it
closes first), kept so a later path cannot do TLS I/O on the session. The core does not depend on the
adapter for this; the `KlTls.write` contract in
`include/keel/tls.h` (a write error is terminal for the session and the adapter latches it) is a
second, independent guarantee for any other caller. Transport acceptance is not delivery: a send that returned 0
means every byte was accepted by the socket or the TLS session, not that the peer received it.

The access log follows the same line. `KlHttpAccessLogFn` (`include/keel/http_server.h`) is called
exactly once for every HTTP/1.x response whose head was committed (`kl_http_response_committed`),
when its transmission ends, with the committed status and an outcome:

- `KL_HTTP_ACCESS_COMPLETED`: the transport (the socket provider or the TLS session) accepted the
  whole response, its head and its whole body (a buffered body, a file to its size, a stream through
  its terminating chunk; a HEAD answer's head). Transport acceptance, not delivery: it does not mean
  the peer received it.
- `KL_HTTP_ACCESS_FAILED`: the response was committed but did not complete: its send failed on the
  transport (a TLS terminal failure included), its stream failed, was aborted or was left without its
  end, its output was discarded, a file ended short, or the connection ended under it (a client
  hang-up, a timeout, a cancelled async op, a forced stop, `kl_http_server_free`).

An embedder treats any outcome value it does not recognize as unsuccessful, so a later value stays
compatible. The entry is written by whichever ending comes first, once per response (an internal
per-request flag, cleared when the next request's response is initialised): the driver finishing the
response (`conn_send_complete`: COMPLETED, or FAILED for a stream given up or with output still
pending), the connection's release (`kl_internal_http_server_conn_release`, on its first call: FAILED, or
COMPLETED for a readiness response a handler's own send had already put out in full), or
`kl_http_server_free` for a response still in flight (FAILED, in its session-ending pass, before the
event context is freed). In each the request, its headers, the server and the callback's user data
are valid for the whole call. A response that was never committed (the connection ended before its
head was committed, a begin that failed before any of its head left) has no status and no entry:
none is invented. The server's own raw answers written instead of a response (400, 408, 413, 415,
431, 500 rejections), HTTP/2 streams and h2c and WebSocket upgrades are not logged. `body_bytes` is
the declared body size, not the bytes transmitted, for either outcome: a buffered body's length (the
compressed length for `kl_http_response_body_compress`), a file's size, 0 for a stream or an empty
response; a HEAD answer reports the size its body would have had. 3.x passed no outcome: it did not
log a failed buffered or file response, logged a failed stream as sent when the handler had returned
with it but not when it failed under the driver or after an async resume, and logged a stream whose
begin had failed with nothing committed, with a status that was never sent. 4.0 changes the
callback's signature on purpose, so that code written for 3.x fails to compile rather than read a
FAILED entry as a delivered one. The suite `tests/protocols/http/test_http_response_commit.c` holds the call-by-state matrix
(the four refusal properties for every refused call, monotonicity, a fresh lifetime after a reset)
and the access log and wire checks over a server; `tests/protocols/http2/test_http2.c` the HTTP/2
cases; `verification/tla/http1_reuse/README.md` ("Response commit") states what the TLA+ models
check of it (immutability, monotonicity within a lifetime, ownership on refusal and a committed
hand-off, for HTTP/1.x readiness and completion, and for HTTP/2 streams in `server_teardown`, which
also keeps delivery and terminal failure apart from the commit) and what is left to the tests.

**Backpressure: four outcomes** (via the drain, `KlDrain.max_size` bound):
- *accepted*: buffered (and, on readiness, opportunistically sent inline);
- *would-block / queue-full*: the write hit `max_size`; the producer must stop and wait for drain;
- *stream closed*: the peer/connection is gone;
- *error*: allocation or transport failure.

There is **one** writable/drain notification: the drain empties → the producer may write more (a
producer that still owns the stream: see "Producing later" below). On
the completion axis the bytes go onto the connection's output queue (the one TLS, WebSocket and HTTP/2
output use), which keeps ≤1 send in flight and moves a producer's backlog onto the queue from the WRITE
completion (`comp_tls_on_write`); nothing is ever sent synchronously on the loop thread. A write made
inside the handler that began the stream is the exception to the bound: while the handler runs nothing
can drain, so on a completion loop such writes are queued whole and are not refused as queue-full
(`KL_COMP_STREAM_QUEUE_MAX`, 1 MiB, applies once the handler has returned). What the handler writes
before it returns is therefore held in full; a producer that must stay bounded writes from later
callbacks (see "Producing later"). On readiness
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
  loop arms the write watch for it before its next wait (`kl_internal_async_sync_stream_interest`) and the edge
  fires from the writable report: at once if the socket has room, otherwise once the client reads (an
  empty outbound buffer does not mean the kernel's send buffer has room). On a completion loop no send
  may be left to complete, so the loop's next iteration fires it before it waits, with no transport
  event pending (`kl_internal_http_comp_stream_edges`). Never from inside the install, and never once the op was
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
  cases, so it is the one to use when the total must be bounded. Its invalid input is the bounded
  writer's: NULL data with a length (and, for the internal scatter-gather form SSE uses, a
  negative count or more than 32 entries, a NULL vector with a count, a NULL base with a length,
  or a total that overflows size_t: it has no `TOO_LARGE` status, whereas
  `kl_http_response_stream_try_writev` answers `TOO_LARGE` for a total above `SIZE_MAX / 2` and
  does not fail the stream) returns -1 and fails the stream ("Failing a stream on purpose": a
  failure the response layer records), checked before the HEAD shortcut, so a HEAD stream fails
  too. NULL data with no length is a valid empty write. With no open stream it is refused (-1)
  and nothing changes. (Tests: `stream_legacy_invalid.*` in `test_http_response.c` and, live on
  every loop, `test_stream_fail.c`; `h2_stream_error.*legacy*` in `test_http2.c`; `/lwnull` in
  `integrations/http2/nghttp2/tests/e2e_h2_stream_error_notify.c`.)
- *SSE* (`kl_http_sse_event`, `kl_http_sse_comment`) checks its own arguments before it writes
  anything, and its invalid input is a plain refusal: NULL data (or comment text) with a length,
  or an event name or id holding a line break, returns -1, writes nothing and does not fail the
  stream, so a later valid event still goes out and `kl_http_sse_end` still ends it. Only a write
  the legacy writer itself refuses or fails (a stream that failed or is over, its cap) reaches
  SSE's caller as that writer's -1. (Test: `sse.null_data_with_a_length_is_refused_without_failing_the_stream`
  in `test_http_sse.c`.)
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
    output. Neither compressed writer runs the codec for a HEAD response (no body leaves it): a
    valid bounded or legacy write is taken and the finish ends the response, the codec never fed
    and released by the finish. The argument and capability checks still come first: NULL data
    with a length (a failure through both writers, as below) and, for the bounded calls, a codec
    without `flush_bound`.
  - *Failure: one terminal-error contract.* Every `ERROR` a bounded call answers for a stream
    that was still open is terminal for the compressed stream and the response's stream alike
    (sticky; on HTTP/1.x the connection ends without a terminating chunk, on HTTP/2 the stream is
    reset): a codec without `flush_bound` (`_try_write` or `_try_end`, never fed; `_try_end` still
    releases the codec), NULL data with a length (refused as invalid, as
    `kl_http_response_stream_try_write` refuses one), and, once a write is admitted, a failed
    staging allocation, a codec failure or output past the codec's own bound (the codec may have
    advanced, so nothing could resume it). A producer that cannot rely on `flush_bound` picks the
    legacy writer beforehand with `kl_http_compress_stream_bounded`. A response whose stream is
    over (ended, reset or released) is left as it is: the call still answers `ERROR`.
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
  - *The legacy compressed writer's failure.* `kl_http_compress_stream_write` or
    `kl_http_compress_stream_end` whose codec fails (or whose output the response's stream refuses)
    returns -1 and fails the response's stream as well (`kl_internal_http_response_stream_error`), as a
    bounded write's codec failure does: the codec may have advanced, so the body could only ever end
    in a truncated member. So does `kl_http_compress_stream_write` with NULL data and a length,
    refused as invalid before the codec is fed (and before the HEAD shortcut), as
    `kl_http_compress_stream_try_write` refuses it. `kl_http_compress_stream_end` on a compressed stream that failed earlier
    cannot finish either, and fails a response still open (a safeguard: every failure above has
    failed it already). The failing call writes nothing and runs nothing.
    HTTP/1.x then ends the connection with no terminating chunk ("Failing a stream on purpose",
    HTTP/1.1, which states the handover for every failed stream); HTTP/2 resets the stream once
    (RST_STREAM `INTERNAL_ERROR`) and fires its close notification once with `completed` 0, both
    after the failing call returns, possibly in the same event, and whether or not the session waits
    for more body. Not failures, and leaving the response as it is: -1 for a NULL handle, a
    released codec, or a response whose stream is over (ended, reset or released; "Termination is
    final" below), NULL data with a length included then. NULL data with no length is a valid
    empty write.
  - *The producer after a failure* (-1 above, or `ERROR` from a bounded call). It must not write
    or end again: every write through the compressed stream or the response is refused, and so is
    the end, so the response can never complete; a retry is pointless. It releases the codec with
    `kl_http_compress_stream_release` (or `_end`, which on a failed stream writes nothing and
    releases it; a failed `_end` or `_try_end` has released it already). `_end` reads the response
    (and may fail it), so it is valid only while the response is still the producer's: before
    the HTTP/2 close notification, and before the HTTP/1.x connection is released (on_cancel, or
    after the handover once nothing can write it). Afterwards that response may belong to another
    request or stream: `_release`, which touches only the codec and its staging buffer, is the call
    to use there. It need not call
    `kl_http_response_stream_fail` (0, nothing changed) or, on HTTP/2,
    `kl_http_response_stream_abort` (refused, -1, nothing changed); both are harmless. On HTTP/1.x
    the failure cancels nothing: the producer hands the response back as usual, by returning from
    the handler or completing the op holding the connection (`kl_async_complete`), and from
    `on_drain` after the handover there is nothing to hand back. On HTTP/2 the close notification
    is the producer's terminal signal as for any stream: the response pointer stays the producer's
    until it fires, for nothing but calls that are refused, and is dropped then.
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

**Producing later: suspend.** On HTTP/1.x a stream belongs to its producer only while the handler
runs or the connection is suspended (`kl_async_suspend`); a drain callback's narrower authority and
HTTP/2's stream ownership are separate ("Lifetime" below). To push events later (an SSE feed
driven by a timer, a watcher or another connection), begin the stream, suspend, write while
suspended, and end the stream from the resume (`on_resume`). The begin may come later too: while the suspension is
pending, a producer holding the loop's execution context may begin the stream out of frame on the
response of the connection the token names (fetched again with `kl_async_conn` and
`kl_http_conn_response` for each access, never kept), setting its headers first, as it may write
and end it; such a begin is refused exactly as one in a frame of the request.
The suspended producer keeps the suspension's token, not the response: outside the handler and
`on_resume` it reaches the response only through that lookup, fetched again each time it runs
("Lifetime" below, the suspension-token authority; a drain callback on the response has its own,
narrower authority there). A timer-driven producer, whose handler began the stream, suspended
(storing the token in `f->tok`) and armed the first tick:

```c
typedef struct {
    KlAsyncOp     op;
    KlAsyncToken  tok;      /* the suspension's identity: kept */
    KlHttpServer *server;
    int64_t       timer;    /* -1 when none is armed */
    int           sent;
} Feed;                     /* no KlHttpResponse * kept: the token is the way back to it */

static void feed_tick(void *ud) {                  /* a timer: outside the connection's frames */
    Feed *f = ud;
    f->timer = -1;
    KlHttpConn *conn = kl_async_conn(f->server, f->tok);
    if (!conn) return;  /* defensive: cannot happen while this tick is armed (on_cancel cancels it) */
    KlHttpResponse *res = kl_http_conn_response(conn);   /* this access sequence only */
    char ev[32];
    int n = snprintf(ev, sizeof ev, "data: %d\n\n", f->sent);
    KlHttpStreamStatus st = kl_http_response_stream_try_write(res, ev, (size_t)n);
    if (st == KL_HTTP_STREAM_ACCEPTED) f->sent++;
    else if (st != KL_HTTP_STREAM_WOULD_BLOCK) {   /* CLOSED, ERROR or TOO_LARGE: give up */
        kl_async_cancel(f->server, f->tok);        /* on_cancel frees f; conn, res now stale */
        return;
    }
    if (f->sent == 10) {
        kl_async_complete(f->server, f->tok);      /* on_resume ends the stream and frees f */
        return;
    }
    int64_t t = kl_timer_add(kl_http_server_event_ctx(f->server), 1000, feed_tick, f);
    if (t < 0) {                                   /* no next tick: end the suspension */
        kl_async_cancel(f->server, f->tok);        /* on_cancel (f->timer is -1) frees f: no */
        return;                                    /* suspension or timer is left, f is not used */
    }
    f->timer = t;
}                                                  /* the next tick fetches conn and res again */

static void feed_resume(KlAsyncOp *op, void *ud) { /* a driving frame: op->conn may be used */
    (void)ud;
    kl_http_response_end_stream(kl_http_conn_response(op->conn));
    free(op);
}

static void feed_cancel(KlAsyncOp *op, void *ud) { /* no access: kl_async_conn answers NULL */
    (void)ud;
    Feed *f = (Feed *)op;
    if (f->timer >= 0) kl_timer_cancel(kl_http_server_event_ctx(f->server), f->timer);
    free(f);
}
```

A producer that writes through a `KlHttpSse` or `KlHttpCompressStream` kept in its state does the
same: it calls the handle only after the lookup in that tick succeeded, since the handle names the
same response and grants no access of its own.

A suspended connection is out of the event loop for reads (only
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
`kl_http_response_send`) and the request body then fails (`max_body_size`, a reader's limit, the body deadline), no
error response follows it: the answer is finished, never kept alive, and meanwhile the rest of the body is read and discarded within the post-rejection
drain's bounds (`reject_drain_max_bytes`, `reject_drain_timeout_ms`), so a client that uploads before
it reads is not left blocked behind it. Past those bounds the server stops reading, never sending:
the answer still goes out whole. Once it is handed to the kernel the connection half-closes and,
unless the client already finished sending, lingers: it discards up to
`reject_drain_max_bytes` more bytes (never more for a larger `max_body_size`), then reads no more until the client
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

**A begun stream is the producer's to end.** A producer that begins a streamed response is
responsible for eventually ending or failing it. Keel does not impose a response-production
deadline. On HTTP/2, an abandoned response stream may remain open until the producer terminates it
or the connection closes. Request-body and connection-idle timeouts do not provide a
response-production deadline.

**Lifetime: the response is the connection's, not the producer's.** Three separate rules govern a
producer's use of a response or request, and a call is correct only when all three allow it: the
storage's lifetime, the access authority the caller holds, and the call's own eligibility. Holding
one never implies another.

*Storage lifetime: the outer bound.* Three things are distinct here. The *physical storage* is the
slot's memory: a `KlHttpResponse *` points into the connection slot's response on HTTP/1.x, or the
stream slot's on HTTP/2, and that memory is reused in place, so the pointer is not a handle with an
identity. The *logical request identity* is which request that storage currently names: on
HTTP/1.x, this request from its dispatch until the slot is reset for its next request or released;
on HTTP/2, this stream until the stream is released (for a stream whose response began a stream,
signalled by its close notification), after which the stream slot can serve a later stream. Slot
reuse is where the physical storage stays and the logical identity changes: the same
pointer then names the later request's response. The *permitted access* is what the access
authorities below grant, and nothing else. The application cannot observe the HTTP/1.x end of the
identity directly, so it relies on the storage only within one of those authorities, each of which
ends no later than that bound: `on_cancel` or the op's completion for a suspended producer, the
close notification for an HTTP/2 stream, the return of a drain callback, and for body pause and
resume through a kept request pointer the body reader's `destroy` at the latest (without a reader,
outside a suspension, the caller bounds it; see that exception below). Once the authority it
holds has ended, it does not use the response, nor a `KlHttpCompressStream` or SSE handle over it.
The bound is necessary, not sufficient: it grants no access by itself. What a stream call does in
each state:

| State of the response | Body writes, `end_stream`, a new `begin_stream` |
|---|---|
| live, the application's (begun, not ended) | writes accepted; `end_stream` ends it |
| ended (`end_stream` succeeded) | writes rejected (-1 / `CLOSED`), nothing written; `end_stream` returns 0 again; a new begin rejected |
| reset for the connection's next request (`kl_http_response_reset`, keep-alive) | rejected, nothing written, until the next request initializes it |
| released, storage still valid (`kl_http_response_free`, the connection closed) | rejected, nothing written |
| storage re-initialized for another request (the slot's next request or connection) | the previous pointer is **invalid**: it cannot be told apart from the new response's own, so calls through it act on that response |

The last row is a documented boundary, not a guarantee: nothing in the pointer says which request
it was taken for, so that window is the caller's to avoid (stop producing at the terminal signal of
the authority it holds: `on_cancel` or before completing the op, the HTTP/2 close notification; a
suspended producer that reaches the response only through `kl_async_conn(token)`, as below, avoids
it, since the lookup answers NULL once the suspension is no longer pending). A response begins at
most one stream: a begin after the first, or after its end, is refused and changes nothing, as is a
begin after a body was set ("One body per response" above). Keel's
own deferred work (the writable edge, on_drain, the op's deadline and hang-up watch, completion
callbacks) is tied to the connection and re-validated (the op still attached, the connection's
generation unchanged, its state) before it acts, and a reset or release clears the response's
callbacks, so none of it reaches a later request.

*Access authority: who may use the storage.* Each authority below is separate, has its own end, and
grants only what it lists; none extends another.

- *A driving frame.* When the innermost frame on the calling thread drives the connection (its
  handler, its pre- or post-body middleware, a body reader's callback, an op's `on_resume`, or a
  thread such a frame has handed its execution context to with `kl_http_server_exec_transfer_in`,
  which carries the frame), the request's storage (the request, its headers, its response,
  `kl_http_conn_response`) may be used.
  A frame of another connection does not count, even one running on top of a frame of this
  connection (`async.h`, "Three authorities").
- *A suspension's token (a suspended HTTP/1.x producer).* This is the rule of
  `include/keel/async.h` ("Three authorities"), which governs it. Outside a driving frame (a timer,
  a watcher, a thread pool's `done_fn`, `on_deadline`, `on_cancel`, a writable-edge callback, a
  frame of another connection, even one on top of this connection's), a suspended connection's
  request storage may be used only through
  the connection `kl_async_conn(token)` returns, only while that token is still the pending
  suspension's, and only while the caller holds the loop's execution context. A successful lookup
  grants nothing beyond the suspension's lifetime, and the pointer it returns has no lifetime of its
  own: fetch the connection again, and the response from it (`kl_http_conn_response(conn)`), for
  each out-of-frame access sequence and after anything that could end the suspension or give up the
  execution context (`kl_async_complete`, `kl_async_cancel`, a return to the loop,
  `kl_http_server_exec_transfer_out`), and never keep it. A response pointer captured in the
  handler is not an access path: do not keep one for use out of frame; take the response from the
  lookup each time. The stream handles a producer keeps across the suspension (the writer and
  context from `kl_http_response_begin_stream`, a `KlHttpSse`, a `KlHttpCompressStream`, whose codec
  state cannot be rebuilt) carry that pointer, and so are producer state, not access: call one out
  of frame only within an access sequence that a successful lookup opened, where the response it
  names is that connection's. The lookup is what grants access; the handle only names the storage.
  Within such a sequence the producer may also begin the stream out of frame ("Producing later:
  suspend").
  What such a handle owns besides the response is the producer's: `kl_http_compress_stream_release`
  touches only the codec and its staging buffer and writes nothing, so it may abandon the stream
  from `on_cancel`, where the lookup already answers NULL and the response is not used.
- *HTTP/2 stream ownership.* An HTTP/2 stream's begun response is its producer's from a successful
  `kl_http_response_begin_stream` until the stream's close notification
  (`kl_http_response_stream_on_close`), with no suspension and no token: the connection carries
  other streams and is never suspended for one. A producer that keeps the pointer beyond the handler
  must install that notification (`kl_http_response_stream_on_close`) before the handler returns,
  and must treat it as the end of its use. Within it, on the loop thread, the producer may keep the
  response pointer (and an SSE or compressed handle over it) and make the stream calls "HTTP/2: one
  bounded stream per response" lists, from a timer, a watcher or a thread pool's `done_fn`. The
  close notification is the terminal boundary: from then on the pointer is not the producer's, and
  no writable edge follows it. Stream slots are reused in place, as connection slots are on
  HTTP/1.x: once this stream is released its slot can serve a later stream on the connection (the
  physical storage stays, the logical identity changes), so a pointer kept past the close
  notification names that later stream's response, and calls through it act on it. This authority
  covers that stream's response and nothing else: not another stream, and not the request writers.
- *A drain callback (`kl_drain_on_drain` on `res->drain`), HTTP/1.x only.* An HTTP/2 stream's
  response never has an outbound buffer (`res->drain`): its body goes to the stream's own buffer.
  Keel calls the callback for the response named by its registration, which a reset clears and a
  release disables before the slot serves anything else, and Keel's deferred work is re-validated as
  above. For the duration of that invocation it may make the documented stream calls on that
  response (more chunks, the terminating chunk), with no token, suspended or not; what it writes
  before it returns is still this response's (see "Producing later: suspend"). The authority ends
  when the callback returns: it does not let the callback keep the response pointer for later use,
  grants no request-writer authority (`kl_http_request_send_response`,
  `kl_http_request_await_body`, `kl_http_request_end_keepalive`), and gives no power to suspend
  (`kl_async_suspend`). Ending an op
  from it with the op's token remains the token's rule, as anywhere. It can also run nested inside a
  driving frame (a `kl_http_response_send` from the handler flushes the drain, `kl_drain_flush`,
  which calls it); there the frame's authority applies.
- *Body pause and resume (a narrow exception for a kept request pointer).*
  `kl_http_request_pause_body` and `kl_http_request_resume_body` may be called from anywhere on the
  loop thread, including on a request that is not suspended, through a request pointer kept from a
  frame (typically by the body reader, from its factory). The exception covers these two calls only:
  a kept request pointer grants no other request or response operation, and these calls do not
  establish which request the pointer names, because they cannot tell. The pointer is the connection
  slot's request storage, the same address for every request the slot serves, and the calls check
  only that the storage names a connection at all: they are refused (no effect) while it names none
  (from the slot's reset for its next request, after the answer went out, or its release, until that
  next request is dispatched), but once the slot dispatches a later request (the next request on a
  kept-alive connection, or the first request of a new connection in the slot) the same pointer
  names that request and the calls act on it. Ending its use before then is the caller's obligation.
  With a body reader the boundary is the reader's own end: `on_complete` or `on_error` (after which
  the calls no longer change how the body is read) and, at the latest, `destroy`, which Keel calls
  on every path (a kept-alive connection's reset for its next request, any release: cancellation, an
  answer given before the body was all read, a transport failure, the server's teardown) before the
  storage can name another request. So a producer that pauses from its reader and resumes from a
  timer or watcher cancels that timer or watcher, or marks itself finished, no later than its
  reader's `destroy`. A request with no body reader gets no such notification while it is not
  suspended: Keel tells the application nothing when its answer has been sent, so a pointer kept for
  these calls outside the reader and outside a suspension (where `on_resume` / `on_cancel` mark the
  end) has no boundary Keel reports, and is the caller's to bound. HTTP/2 stream requests are not
  covered: the calls have no effect on them.

A request parked with `kl_http_request_await_body` and not suspended has no token, so it grants no
authority to a timer or watcher: they can neither build nor advance its response (the narrow
authorities above, a drain callback's stream calls on a response already begun and body pause or
resume, are not general access). It is answered from a frame that drives its connection (a body
reader's callback); to answer it on a timer's or watcher's event, suspend in such a frame, end the
op with its token, and answer from `on_resume`. The writers' refusal (`http_request.h`, "Frame
rule": `kl_http_request_send_response` and `kl_http_request_await_body` called outside such a frame
return -1 and change nothing) is the contract, not a fault to work around.

*Operation eligibility: which calls a context may make.* Access to the storage does not make every
call legal; each call has its own rule, and the narrower one wins. `kl_http_request_send_response`
and `kl_http_request_await_body` advance the request and need a driving frame: out of frame they
are refused even with a pending token, and while a suspension is pending they are refused
everywhere (the op owns the request; `on_resume` may call them, since `kl_async_complete` returned
the connection to its handler state first). `kl_async_suspend` needs the same driving frame, and
only the frames `async.h` lists for it (the handler, an op's `on_resume`, and on a streaming route a
body reader's `on_data` or a refused body's `on_error`; the one exception is `kl_http_server_free`'s
cancel pass); `kl_http_request_end_keepalive` follows the writers' frame rule too
(`http_request.h`). Body writes, `kl_http_response_end_stream` and a new begin follow the state
table above, and `kl_http_response_stream_fail` has exactly their authority ("Failing a stream on
purpose" below); on HTTP/1.x the writable edge fires only while the connection
is suspended, and on HTTP/2 only until the close notification. Ending the op (`kl_async_complete`,
`kl_async_cancel`) needs only its current token and the loop's execution context, never a frame and
never the response. Every one of these calls, under every authority, is loop-thread only (or from a
thread the loop has handed its execution context to).

**Reuse needs an ended body.** A connection is kept alive for another request only once the
current request's body has ended: its framing is complete, or it declared no body. A response sent
while the body is not all read (a request suspended part way through its body and answered without
awaiting the rest) is sent whole and is the connection's last. Its head may not say
`Connection: close` (it can have gone out before the connection knew); the connection then ends
through the bounded post-response drain (`docs/contracts/early_rejection_drain.md`), which
half-closes the send side and keeps reading within its bounds, so the response is not reset away.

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

## HTTP/2: one bounded stream per response

An HTTP/2 stream's response streams with the same calls (`kl_http_response_begin_stream`, the
writer it returns, `kl_http_response_stream_try_writev` and its writable edge, `kl_http_sse_*`, the
compressed writers, `kl_http_response_end_stream`). The differences follow from the protocol:

- **Framing.** No chunked framing: the body goes out as the stream's DATA, so admission counts
  payload bytes only. The begin submits the HEADERS (`submit_stream_response`); the end lets the
  session send END_STREAM once every accepted byte went out.
- **Header fields.** The answer carries every field the response holds (connection-specific ones
  removed): its field arrays are sized for the application limit plus the reserve ("The field
  limit" above), so assembly never drops a field. A head that could not be carried whole, which no
  response `kl_http_response_header` accepted can reach, is never truncated: a defensive guard
  answers a response that is still mutable with the framework's 500 (a begin is refused, nothing
  submitted, and the stream's answer is then that 500), resets the stream of one already committed,
  and asserts in a `KEEL_DEBUG` build.
- **Bound and flow control, per stream.** Each stream has its own buffer, bounded by the
  response's stream capacity (`KlHttpServerConfig.stream_capacity`). The session pulls from it
  (`read_body`) only while the stream's and the connection's flow-control windows have room, so a
  client that stops opening one stream's window fills only that stream's buffer: its producer gets
  WOULD_BLOCK and the connection's other streams keep sending. Memory is the capacity per streaming
  stream, plus the session's own frame buffer. On a completion loop the connection's output queue
  takes frames up to its producer bound; past it the session holds them and a send completion
  resumes the flush. A single frame larger than the whole bound (never written by the bundled
  nghttp2 session, whose writes are at most one 16 KiB DATA frame or one header block) is taken
  once nothing is waiting to be posted, rather than refused for good.
- **Input while output is held.** The connection keeps reading its client while output is
  pending, on both event models: a readiness loop keeps READ armed, and a completion loop keeps one
  receive posted. A client's RST_STREAM, WINDOW_UPDATE or new request is read while another stream's
  output fills the queue. (A completion loop used to read an HTTP/2 client only once its output
  queue was idle.)
- **Producing later: no suspend.** The connection carries other streams, so it is not suspended and
  there is no `KlAsyncOp`: the producer's authority is the stream's ownership, from the begin to the
  close notification, not a token ("Lifetime" above). The handler returns with the stream open; a
  producer on the loop thread (a timer, a watcher, a thread pool's `done_fn`) writes it later.
  Output written outside the connection's own events is sent before the loop next waits, by a pass
  the server runs once per loop iteration on both event models; it needs no timer, so nothing can
  refuse it. A producer that writes again from the writable edge that pass fires is sent on the next
  iteration, which then does not wait.
- **Termination: the close notification.** `kl_http_response_stream_on_close` fires exactly once
  when the stream is released: `completed` 1 once the ended body went out, 0 when the client reset
  the stream, the connection closed or the server was freed. A failed stream is never reported
  completed: once a stream has failed or been reset by the server (a write that failed,
  `kl_http_response_stream_fail`, an accepted abort, a request body refused after the stream
  began, a HEAD stream marked failed), its notification says `completed` 0, whatever the close's
  error code, also when the end of its body had already been handed to the session and the session
  reports the close as clean before the reset goes out. `completed` 1 thus means exactly: the
  ended body was handed over, the stream closed without error, and it never failed. A reset
  cancels only that stream's producer. It is the terminal boundary of the producer's authority:
  after it the response pointer is not the producer's; no writable edge follows it. At
  `kl_http_server_free` it fires before the server's event context is freed, so the producer can
  still cancel its timers and watchers; what it arms there is released without being delivered.
  When the connection goes away (closed, failed, or freed with the server), every one of its
  streams is sealed before the first notification runs. A call from a notification that reaches
  another stream of the connection is outside the ownership rule above, which covers only its own
  stream; what the seal refuses there is the stream writes (they answer CLOSED) and a begin on a
  stream that had not begun (-1), so no stream begins during the release and none is released
  without the notification its begin would owe. (`kl_http_response_end_stream` on a sealed stream
  that was streaming returns 0 and changes nothing, as on any ended stream.)
- **Abort.** `kl_http_response_stream_abort` is the producer's way to give up on a stream, typically
  one whose client stopped opening its window (its writable edge never fires again). It needs no
  edge or other progress: the stream's buffer is dropped at once and RST_STREAM CANCEL goes out on
  the next loop iteration. Afterwards writes answer ERROR, the end returns -1, no edge fires, a
  second abort returns -1, and the close notification fires once with `completed` 0. Other streams
  are unaffected. Once the end of the body has been handed to the session (it sends END_STREAM,
  possibly not yet on the wire; a HEAD stream's head is its whole response) the response is
  complete and the abort is refused (-1, nothing changed): a clean close then reports `completed` 1,
  unless the stream failed afterwards. From then on the abort can no longer stop a request body that
  is still arriving. If the request was answered early ("Answered early" below), its remaining body
  is ignored and resets nothing. Otherwise a body reader that refuses the data (`on_data` returning
  -1) or the server's `max_body_size` still resets the stream, which fails it: its notification
  says `completed` 0, even if the session reports the close as clean before the reset goes out. An
  ended stream whose body is still buffered (behind a closed window) can still be aborted.
- **Answered early.** Pre-body middleware that begins a stream and short-circuits has answered the
  request: the rest of the request body is ignored, and at its end no post-body middleware, handler
  or 404 runs. A body refused after the stream began (over `max_body_size`, or a reader that refuses
  it) can no longer be answered 413, so the stream is reset (INTERNAL_ERROR). The body setters
  (`kl_http_response_body_borrow` / `_copy`, `kl_http_response_file`, `kl_http_response_json`,
  `kl_http_response_error`, `kl_http_response_body_compress`) refuse a response whose stream has
  begun.
- **A body set first.** A begin on a response that already has a body is refused before the
  session sees it ("One body per response" above): no HEADERS are submitted for a stream, and the
  buffered body, status and headers are submitted as an ordinary response once the handler returns
  (on a HEAD request, the head alone).
- **Body reader.** A request body that completed got `on_complete`; it never gets `on_error`
  afterwards, when its streamed response closes, is reset or is aborted.
- **Timeouts.** A streamed response is the application's: the request deadline
  (`body_timeout_ms`, which answers 408 on a stream whose request has not ended in time) does not
  apply to a stream whose response began, before or after its request ended, and its connection
  is not idle while the stream is open. A producer that stalls ends it with
  `kl_http_response_stream_abort` (see `docs/architecture/overview.md`, Timeout Mechanism).
- **Failure.** A write that cannot be buffered (allocation, or the legacy writer past the bound)
  fails the stream: its response answers ERROR and the stream is reset (RST_STREAM INTERNAL_ERROR);
  the close notification follows with `completed` 0. A failure the response layer records (a write
  refused as invalid, a bounded compressed stream's codec failure after admission, a legacy
  compressed write or finish whose codec fails, `kl_http_response_stream_fail`) does the same: it tells the stream's sink, which resets the stream
  whether or not the session is waiting for more body (a stream that sent all it was given), so the
  reset never depends on the session pulling the stream again. The reset and the close notification
  come after the failing call returns, possibly in the same event; nothing runs from inside the
  failing call; a stream already failed is not reset again; a HEAD stream (its head is its whole
  response) is not reset. A failed stream the session pulls before Keel's reset is submitted
  (`read_body` answers -1) is reset by the session, and Keel then submits no reset of its own:
  one RST_STREAM in all, and the close notification still fires once. A flush that fails (the
  session cannot send) fails the connection, on both event models: no later flush reaches the
  session, its input is no longer read, and every write, end or begin on its streams answers ERROR
  at once. The connection's own event that saw the failure or, for a failure outside its events,
  the server's pass before the loop next waits ends every open stream (its close notification fires
  once with `completed` 0, never from inside a producer's call). That event then closes the
  connection, or for a failure outside its events the sweep does. The streams end then even where the close itself waits for queued output (a
  completion loop).

Tests: `tests/protocols/http/test_http_response.c` (the response layer over a stream sink, abort,
the body setters' refusal), `tests/protocols/http/test_http_stream_begin_suspended.c` (every body
setter against every begin, HTTP/1.x, out of frame and HEAD included), `tests/protocols/http2/test_http2.c`
(a begin refused after a body keeps the buffered answer; middleware-begun streams, the
body reader's lifecycle, abort, output written outside the connection's events, including output the drain's GOAWAY flush leaves
held,
a failed flush that closes the connection, against a mock session),
`integrations/http2/nghttp2/tests/e2e_h2_stream_flow.c` (two streams on one connection, one with an
exhausted window; resetting it cancels only its producer; a body past the completion queue bound)
and `integrations/http2/nghttp2/tests/e2e_h2_stream_control.c` (aborting a window-stalled stream
while its sibling streams; a WINDOW_UPDATE and a RST_STREAM read while another stream's output is
held). Both e2e tests are portable; CI runs them in the Integrations job (Linux, epoll) and in the
Windows (MinGW, full core) and Windows (IOCP) jobs, over Winsock select() and IOCP.

## Read side (request-body streaming / inbound)

A body reader (`KlHttpBodyReader`: `on_data` / `on_complete` / `on_error` / `destroy`) receives body
chunks. `on_data` returns `0` to continue or `-1` to **abort** (→ 413 / connection teardown).

**Flow control: continue / pause / abort:**
- *continue*: `on_data` returns 0.
- *pause*: `kl_http_request_pause_body(req)`: stop reading more body bytes off the connection, bounding
  accumulation, without aborting. Idempotent; loop-thread only; callable from `on_data` or later
  (a watcher/timer/thread-pool completion when a downstream sink drains), through a request pointer
  kept under the narrow exception in "Lifetime" above, which also says when that pointer must be
  dropped. Readiness drops READ interest immediately; completion stops posting the next recv; the
  one already-submitted recv may still complete (≤1 more chunk, bounded). A paused conn holds no
  unbounded buffer: unread bytes stay in the kernel socket buffer, and the parser retains only its
  partial frame. A pause takes hold for
  the reader at once: from the `on_data` that paused, no further `on_data` and no `on_complete` runs
  until the resume, including for input already read (the later chunks of a chunked body read
  together, its terminal chunk, the rest of a TLS record, that last receive). Such input is kept in
  the read buffer, in order, and fed first on the resume.
- *resume*: `kl_http_request_resume_body(req)`: re-enable reading. Idempotent (a no-op unless a pause is
  in effect). Input kept while paused goes to the reader first; then readiness re-arms READ and
  completion posts a fresh recv (`kl_internal_http_comp_post_read`).
- *abort*: `on_data` → -1.

- *over*: once the body has ended (`on_complete` ran, or the request has none), nothing the client
  sends next belongs to the request. A streaming route that neither answers nor suspends then leaves
  its connection waiting in the body phase, and no more input is read (`kl_http_conn_body_read_stopped`,
  on both axes as for a pause): what comes next stays in the kernel or in the TLS engine and is served
  after the answer on a kept-alive connection. Bytes already taken off the connection (in the read that
  ended the body, or by a receive posted before its end was known) end keep-alive ("Pipelined requests
  are not supported" above). The client's end of input is not looked at: it does not end the request,
  and the reader gets no `on_error`; only a hang-up or error that epoll and poll report unasked closes
  the connection. Such a wait is bounded by `read_timeout_ms` (no read refreshes it) and, for a request
  with a body, by `body_timeout_ms`: a 408.
- *answering later*: suspend from `on_complete` (or the handler, or `on_data`) and complete the op
  (`kl_async_suspend` / `kl_async_complete`). What arrives for a body that is not over while its
  connection is suspended is kept for the resume that awaits it; so is the rest of the input read
  with the chunk whose `on_data` suspended (no further `on_data`, no `on_complete` while suspended).
  The same holds when `on_data` selects an answer: the rest of that input reaches no callback.
  The end of the body is held the same way: when the bytes that end it (a Content-Length body's last
  bytes, a chunked body's terminal chunk) reach the reader with or after the `on_data` that suspended
  or paused, `on_complete` is owed and runs once, after anything kept, when `on_resume` awaits the
  body or the read is resumed; after an answer selected in `on_data` the reader gets only its
  `destroy`. A body error in bytes kept this way (malformed framing, a refusal by `on_data`) is found
  when they are fed; an `on_data` that itself refuses the body (returns -1) gets its `on_error` at
  once, and a suspension it started stands (`async.h`). While `on_complete` is owed a client that
  leaves cancels a suspension (`on_cancel`, the reader gets only its `destroy`); a paused body's
  client is seen leaving per backend, as before: a reset on epoll and poll at once (`on_error`, then
  `destroy`); the end of input (a FIN), on every backend, and a reset on kqueue and the completion
  loops by the read deadline (a 408, then only `destroy`).
  Covered for Keel's chunked decoding and the built-in request parser; a custom
  `KlHttp1RequestParser` that calls `on_complete` itself is not. A suspended request is exempt from
  both timeouts above. What bounds it is the op's `deadline_ms`, and the client's hang-up as far as
  `KlHttpServerConfig.suspended_hangup` acts on it (`CANCEL`: a FIN or a reset; `RESET_ONLY`: a reset;
  `OFF`: neither). An op with no deadline whose client does not hang up, or whose hang-up the policy
  ignores, is bounded by nothing but the application and the server's stop: that is accepted, as
  `async.h` documents, and is the application's choice.

A conn that stays paused is **not** exempt from the idle-read timeout: an indefinitely paused
consumer is eventually timed out (backpressure/slowloris defense).

## Failing a stream on purpose (`kl_http_response_stream_fail`)

A producer that must abandon a stream whose head is out, for a reason Keel cannot see (its own work
failed after the head; a write of its own could not be completed), fails it with
`kl_http_response_stream_fail`. It puts the response in the failed state Keel's response-layer
failures leave (a codec failure, a write refused as invalid) and the handling of that state applies.
On HTTP/2 that state is told to the stream's sink, by this call as by those failures
(`kl_internal_http_response_stream_error`, the one place the response layer records a failure), and the sink
resets the stream. Unlike a transport or allocation failure inside the outbound buffer, which ends the
connection and cancels a pending suspension itself, it cancels nothing: the suspension stays the
producer's to complete.

- *Effect.* Writes answer `ERROR` (sticky) and the end is refused, so the stream can never complete;
  an armed writable edge is disarmed and never fires. Nothing runs from inside the call, nothing is
  sent by it, no op is completed or cancelled and the connection's state does not change: the
  response stays the producer's.
- *HTTP/1.1.* At the handover (the handler returns, or the op holding the connection completes) the
  connection ends with no terminating chunk and is never kept alive. Until then accepted bytes may
  keep flowing. The client gets some prefix of the accepted bytes (possibly none, possibly cut
  inside a chunk) or a reset; never the terminator. A readiness loop drops what is still buffered at
  the handover; a completion loop delivers what it queued. A stream that fails after the handover
  (from `on_drain`, while the connection sends what is still buffered) ends with the same outcome
  on both event models (no terminating chunk, the connection not reused), by each model's own
  path. Readiness: `on_drain` runs inside the driven send (`kl_internal_http_response_send_driven`), which
  then answers -1 and the connection closes, with what was sent before delivered. Completion:
  `on_drain` runs from the completion send path (`comp_tls_send_stream`, `comp_tls_on_write`), the
  stream is never ended, and once its queued output is out `kl_internal_http_conn_send_complete` ends the
  connection (an unended stream is never kept alive) through the bounded drain
  (`kl_internal_http_conn_begin_drain`). This is the handover of
  every failed stream, whatever failed it: this call, or a failure the response layer records (a
  write refused as invalid, a codec failure on a bounded or legacy compressed write or finish, a
  transport or allocation failure in the outbound buffer). Enforced by `conn_stream_handed_over`
  (the handler returns), `kl_async_complete` (the op completes) and, after the handover,
  `kl_internal_http_response_send_driven` (readiness) or `kl_internal_http_conn_send_complete` (completion). So a client reading the chunked framing always sees a truncated body and
  the connection's end, never a clean end of a body that failed.
- *HEAD.* A HEAD response has no body to fail, so this call refuses it. Neither compressed writer
  runs the codec on HEAD, so a codec cannot fail one: a valid compressed HEAD stream completes and
  its HTTP/1.1 connection is kept alive. A failure Keel records on a HEAD stream still marks it
  failed, with no exception for HEAD: a write refused as invalid (by the response layer, or a
  bounded or legacy compressed write with NULL data and a length) or a bounded call on a codec without
  `flush_bound`. On HTTP/1.1 the connection then closes at the handover and is never kept alive,
  although its head (the whole response) went out. On HTTP/2 nothing is reset (the sink is not
  told for a HEAD stream): its head is its whole response. It was marked failed, so it closes with
  `completed` 0 (a failed stream is never reported completed, "Termination: the close notification"
  under HTTP/2 above).
- *HTTP/2.* The sink resets the stream (`RST_STREAM` `INTERNAL_ERROR`) after the failing call
  returns, possibly in the same event, as it does for a write it could not buffer; its buffered
  bytes are not dropped first (that is `kl_http_response_stream_abort`, which resets with `CANCEL`).
  The close notification fires once, with `completed` 0, after the failing call returns, possibly in
  the same event. The connection and its other streams are unaffected.
- *Refused, nothing changed* (-1): no response; a body that is not a stream; a stream that is
  over (ended, its terminator committed, or on HTTP/2 closed by the peer or the connection); a HEAD
  response (no body to fail); a stream whose head has not gone out - a response with no head out
  is not a failed stream but one that can still be answered (an error response, for instance).
  Already failed (by this call, by Keel, or terminated by `kl_http_response_stream_abort`): 0,
  nothing changed, so the call is idempotent. The sink is not told then: on HTTP/2 a 0 for a stream
  that was already failed promises no reset beyond what that earlier failure caused.
- *Checks.* The stream writes' own: where they answer `ERROR` the stream already failed (0); where
  they answer `CLOSED` (not begun, head not out, ended, closed, reset or released) it is refused; a
  HEAD stream, which they take as a no-op, has no body to fail.
- *Authority.* Exactly that of the stream writes it terminates (the writer from
  `kl_http_response_begin_stream`, `kl_http_response_stream_try_write[v]`,
  `kl_http_response_end_stream`), with no mechanism of its own. Like them it checks the response's
  state, never where it is called from: it may be called on a response wherever, and only wherever,
  those writes may be called on it, as their contract documents (`async.h`, "Three authorities";
  "Producing later: suspend" and "Lifetime" above; for HTTP/2, "Producing later: no suspend" and
  "Termination: the close notification"). Keeping to that is the caller's obligation, as it is for
  the writes. It makes no other request call callable and extends no lifetime: where the writes may
  no longer use a response pointer, neither may this call.
- *Tests.* `test_http_response.c` (`stream_fail.*`: refusals byte-identical, idempotency, one
  response only, no callback from the call), `test_http2.c` (`h2.stream_fail_*`), `test_stream_fail.c`
  (a live server, plaintext and TLS, every loop: from the handler, `on_resume`, a timer through
  `kl_async_conn`, `on_drain` after the handover, and a stream begun out of frame through
  `kl_async_conn` then failed through it), and
  `integrations/http2/nghttp2/tests/e2e_h2_stream_fail.c` (a real HTTP/2 client: the producer fails
  its stream from a timer, with output pending and idle, RST_STREAM `INTERNAL_ERROR`, the sibling
  stream completes; CI runs it in the Integrations job (Linux, epoll) and in the Windows (MinGW, full
  core) and Windows (IOCP) jobs, over Winsock select() and IOCP). Response-layer failures on a sink stream: `test_http_response.c`
  (`stream_error.*`), `test_http2.c` (`h2_stream_error.*`: every site, deferred and pulled, two
  failures of one stream, the legacy compressed writer's write and finish) and
  `integrations/http2/nghttp2/tests/e2e_h2_stream_error_notify.c` (including the legacy compressed
  writer, alone on its connection too). The legacy compressed writer's failure on HTTP/1.x, live:
  `test_stream_fail.c` (`compressed_stream_fail.*`: the legacy write and finish and the bounded
  calls on a codec without `flush_bound`, from the handler, with and without output held at the
  handover, `on_resume` and `on_drain` after the handover, plaintext and TLS, every loop; HEAD
  through both writers without the codec, kept alive, against the invalid writes on HEAD, which
  close). The codec without `flush_bound`:
  `test_compress_bounded.c` (after legacy output; ended, reset and released responses untouched).

## Termination (both sides): exactly one terminal outcome

- **orderly finish**: response fully sent / body fully read → `on_complete`.
- **protocol/application abort**: `on_data` → -1, or the handler errors. A body refused as it is
  read gets one `on_error`: body processing ends there (`kl_http_request_await_body` is refused for
  the rest of the request), the request does not. On a streaming route still in its body phase that
  `on_error` may select a structured answer (`kl_http_request_send_response`) or suspend and answer
  from `on_resume`; otherwise the default 413 (or 500) follows. A raw `kl_http_response_send`
  from there is loop-dependent: select the answer with `kl_http_request_send_response`.
- **cancellation**: the consumer is no longer interested (aborts the body / closes the stream).
- **peer close**: recv 0 / reset (or, over TLS, a close_notify or a record the engine cannot read)
  → the connection is committed to closing, then `on_error` (a notification: from it a suspend, an
  await, a send or a resume is refused or does nothing), then teardown. A handler suspended at that
  moment gets `on_cancel` instead, and the reader only `destroy`.
- **timeout**: idle/read deadline → teardown.

The connection driver guarantees a single terminal path: the body reader gets `on_complete` XOR
`on_error` (never both), then `destroy`. The one case with neither is body processing ended
deliberately by an early response (`http_body_reader.h`): its reader gets only `destroy`, also when
the client's FIN or reset comes later. On teardown while paused, the conn releases through the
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
