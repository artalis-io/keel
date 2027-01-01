# Changelog

All notable, user-visible changes to Keel are recorded here. The format follows Keep a Changelog, and
Keel follows Semantic Versioning (the compatibility contract is in `docs/contracts/compatibility.md`).

## [Unreleased]

### Fixed

- Freestanding client and UEFI self-test link fixtures now provide the complete
  existing stream socket default hook set used by TLS I/O observation. Ports with
  partial fallback shims must supply the remaining documented hooks; unsupported
  operations still fail closed and no hosted libc dependency is added.

### Documentation

Corrections after 4.0.0-rc.2 that change comments and documentation only: every compiled object is
byte-identical to rc.2's, so they do not restart the candidate exposure.

- **`KlHttpServerConfig.sockets` on a completion loop.** `http_server.h` now says that on io_uring and
  IOCP an incompatible provider is replaced at init by the backend's own, as the client already
  documented.
- **The synchronous HTTP client needs a provider whose handles the host can poll.**
  `kl_http_client_request` waits with the host's `poll()`, so an lwIP BSD-style provider is not
  supported there; `http_client.h` says so.
- **`kl_event_mod` reports a condition that already holds.** `event.h` states that a successful mod
  reports at the following wait a condition that already holds; `docs/architecture/overview.md` no
  longer says a consumer must drain the descriptor completely.
- **mbedTLS 3.6.1 is the minimum supported 3.6 release.** The adapter's README and comment now name
  3.6.1 (the TLS 1.3 session-ticket signal is off by default from it, Mbed TLS issue 8749). No
  build-time check is added.
- **Streaming on a completion loop.** `docs/contracts/streaming.md` says that writes made inside the
  handler that began a stream are queued whole, and that `KL_COMP_STREAM_QUEUE_MAX` (1 MiB) applies
  after the handler returns.
- **`KlPeerCert` on both sides.** `tls.h` now says that `peer_cert` fills the server's certificate on
  a client as well as the client certificate on a server (mTLS); that `verified` is 1 only when the
  session's context verifies peers and the certificate passed, so an insecure client context
  reports every server certificate with `verified` 0; and that `verified` covers a hostname only when
  `set_hostname` named one, as Keel's own clients always do.
- **The `KlStream` read calls are a last touch.** `stream.h` now says that `kl_stream_read_start`,
  `kl_stream_on_recv` and `kl_stream_resume` can finish a close begun by a delivery before they
  return, so the stream may already be freed by its owner's `on_close`; the caller must not touch it
  afterwards.

## [4.0.0-rc.2] - 2026-12-22

Second release candidate of Keel 4.0, prepared on 2026-12-22; the tag and the prerelease are a
separately authorized step. It is 4.0.0-rc.1 plus the corrections found by the C and architecture
audits of rc.1, each a separate commit with its own regression tests and an independent review: a
request smuggling defect in the HTTP/1.1 server (a security advisory will follow), the mbedTLS
adapter's `KlPeerCert.verified`, the async client's read budget and an interim-response bound, a
close begun from a `KlStream` read callback, one end-of-input encoding on every completion backend,
the WebSocket auto-ping under a stalled backlog, a partial PROXY header on readiness loops, and a
`400 Bad Request` for a request head the parser refuses. These are substantive implementation
corrections, so the 14-day candidate exposure restarts on this candidate's publication.

Upgrade: from 4.0.0-rc.1, no prototype changed; one public macro was added
(`KL_HTTP_CLIENT_MAX_INTERIM_RESPONSES`, `http_client.h`) and `KlStream` gained an internal field
(`stream_detail.h`, its layout opt-in and not part of the ABI). Recompile, as for every candidate.
From 3.6, the migration guide `docs/migrations/3.6-to-4.0.md` applies unchanged, with the behaviour
changes below in its "Further behaviour changes"; the release notes are
`docs/release/notes/4.0.0-rc.2.md`.

### Security

- **HTTP/1.1 request smuggling through a Transfer-Encoding that does not end in `chunked`.** A
  request whose `Transfer-Encoding` did not end in `chunked` (for example `gzip`, `identity` or
  `xchunked`) was served as a request without a body and its connection kept alive, so a body that
  arrived in a later read was parsed as the next request on the connection. Such a request is now
  refused and the connection closed (RFC 9112 6.3); `Transfer-Encoding: gzip, chunked` is unaffected.
  A `Transfer-Encoding` field with no coding (empty or whitespace only) is refused the same way. An
  HTTP/1.0 request carrying `Transfer-Encoding` is no longer kept alive (RFC 9112 6.1). Every
  release before this one is affected; a security advisory will follow.
- **mbedTLS adapter: `KlPeerCert.verified` could report an unverified certificate as verified.** On
  a client context created with `kl_tls_mbedtls_client_ctx_create_insecure`, `peer_cert` set
  `verified = 1` for any server certificate, because mbedTLS leaves its verify result at 0 when no
  verification runs. `verified` is now 1 only when the context verifies peers and verification passed,
  as the OpenSSL adapter already did. Server contexts were not affected.

### Fixed

- **Async HTTP client: a peer that kept sending could hold the event loop.** One receive callback
  read until the socket would block, so a response parsed or delivered more slowly than it arrived (an
  endless body to a slow streaming callback, a stream of `100 Continue`) kept that callback running:
  no timer fired, the request deadline included, and every other user of the `KlEventCtx` stalled. A
  receive callback now makes at most 16 reads (128 KiB) and continues on a later loop tick.
- **HTTP clients: interim responses are bounded.** A response may be preceded by at most
  `KL_HTTP_CLIENT_MAX_INTERIM_RESPONSES` (16) interim (1xx other than 101) responses; one more fails
  the request with `KL_ERR_PARSE`. Enforced by the bundled llhttp response parser, for the sync and
  async clients.
- **`KlStream`: closing from the read callback.** A read callback that began a close
  (`kl_stream_close_begin`, `kl_stream_cancel`) with nothing else outstanding detached the stream
  inside the callback, and the read machinery then touched it: a use-after-free for an owner that
  frees the stream in `on_close`. `on_close` now fires after the callback returns, from the call that
  ran it, which does not touch the stream afterwards. In-tree users (the HTTP server, pipes) were not
  affected.
- **Completion backends report the end of a client's input the same way.** `KL_COMP_READ` with
  `ok = 1` and no bytes is an orderly FIN; `ok = 0` is a reset, an error or a cancel. On io_uring, lwIP
  raw and EFI a client half-close cut off output still queued for it (a streamed answer, a TLS 408 or
  413, a linger tail and close_notify, an HTTP/2 GOAWAY, WebSocket close frames); on pollcomp and IOCP
  a reset (and on IOCP a failed or cancelled receive) was treated as an orderly end.
- **WebSocket auto-ping: inbound frames no longer keep a stalled backlog alive.** With
  `ping_interval_ms` set, a peer that stopped reading but sent a frame every interval was never failed
  on readiness loops (epoll, kqueue, poll, Windows select()), so its backlog was kept for ever;
  completion loops already failed it. An interval that begins behind queued output is now answered
  only by that output moving, on every event loop.
- **PROXY protocol: a partial header no longer spins the loop.** On readiness loops a trusted peer
  that sent part of a PROXY header and stalled kept the event loop thread at full CPU until the header
  deadline, because the header was only peeked. Its bytes are now taken off the socket and parsed by
  the same code as the completion path.

### Changed

- **A request head the HTTP/1 parser refuses is answered `400 Bad Request`** with `Connection: close`
  before the connection closes, through the same bounded drain as the 431, on the readiness and
  completion paths. Before, the connection closed without a response. Such answers are not
  access-logged.
- `KlStream` gains an internal field (`stream_detail.h`, not part of the ABI): its size is unchanged
  on 64-bit targets and grows on 32-bit ones.

## [4.0.0-rc.1] - 2026-12-21

First release candidate of Keel 4.0, a major release, prepared on 2026-12-21; the tag and the
prerelease are a separately authorized step. 4.0 turns the lifecycle rules Keel already documented
into enforced contracts: every async suspension has its own identity (`KlAsyncToken`) and only the
frame that drives a connection may suspend it or write its response; a committed response refuses
every change, owns its derived headers and carries one body; `max_body_size` applies to every route
and the routing table is sealed while serving; allocators are held to an alignment and a realloc
contract; held input is driven once per loop iteration; a refused watcher change keeps the previous
registration; a failed send is terminal on TLS and plaintext; `kl_http_server_free` ends WebSocket
and HTTP/2 sessions before it frees its loop; the 65th response header field is refused on HTTP/1.x
and HTTP/2; the access log reports each response's transmission outcome; an idle connection closes
without a 408; and the library's private cross-file symbols carry the `kl_internal_` prefix.

Upgrade: this is a breaking release. Source changes are required where the prototypes changed
(`kl_async_suspend`, `kl_async_complete`, `kl_async_cancel`, `KlHttpAccessLogFn`, and three functions
that now return `int`), and every consumer must be recompiled, since several public structs changed
layout. The step-by-step guide, with an incompatibility map from each change to its entry, is
`docs/migrations/3.6-to-4.0.md`; the complete public API and ABI inventory is
`docs/release/api_abi_changes_3.6_to_4.0.md`; the release notes, with the accepted limitations and
the platform categories, are `docs/release/notes/4.0.0-rc.1.md`. The 3.6.x line stays maintained for
12 months after 4.0.0 (`docs/release/version_policy.md`).

### Upgrade notes

The consolidated checklist for moving from 3.6 to 4.0, one entry per breaking or behaviour change
with what changed, why, how to migrate and the governing contract, is
`docs/migrations/3.6-to-4.0.md`. The entries below and under "Breaking" remain the detailed record.

#### 4.0: Streaming after setting a response body

Beginning a stream now fails if a response body has already been set, including an explicitly empty
body or a file body. The existing response is preserved. Applications that previously installed a
fallback body before attempting to stream should attempt streaming first and install the fallback
only if beginning the stream fails and `kl_http_response_committed` answers 0. A begin that fails
after part of its head may have left leaves the response committed and failed: the fallback is
refused and the connection closes after the partial head. A begin that fails with nothing of its head
out changes nothing a fallback can see.

#### File response bodies: replacement closes the owned descriptor

Replacing a file response body now closes its previously owned file descriptor immediately upon
successful replacement. Applications must not retain or close a descriptor after transferring
ownership to the response. A failed or refused replacement preserves the existing body and its
descriptor.

Released on the 3.6 line in 3.6.6 (see [3.6.6] below).

#### 4.0: Header ownership: derived headers go with their body

The header lines a body operation derives from the body it sets (Content-Type from
`kl_http_response_json`, `kl_http_response_error` and `kl_http_sse_begin`, Cache-Control from
`kl_http_sse_begin`, Content-Encoding and Vary: Accept-Encoding from the compression calls) now
belong to that body: replacing the body removes them, so a response carries one Content-Type after
`kl_http_response_json` then `kl_http_response_error`, and none of the previous body's after
`kl_http_response_body_borrow`, `_body_copy` or `_file`. Code that relied on a json or error
Content-Type surviving a later plain body must set it with `kl_http_response_header`: application
headers are never removed by a body operation, and an application Content-Type or Cache-Control now
takes precedence over a derived one in either order. `kl_http_response_header` refuses
Content-Length and Transfer-Encoding (the framework derives them), and Content-Encoding while the
body is one compression encoded; `kl_http_response_body_compress` and
`kl_http_compress_stream_begin` refuse a response that already holds an application
Content-Encoding. `kl_http_response_header` also refuses an empty name and a name containing ':'.
Check those return values where such a call is possible. A header the application
adds twice is still sent twice.

#### 4.0: The access log reports each response's transmission outcome

`KlHttpAccessLogFn` gains a `KlHttpAccessOutcome outcome` parameter after `status`:
`void fn(const KlHttpRequest *req, int status, KlHttpAccessOutcome outcome, size_t body_bytes,
double duration_ms, void *user_data)`. Add the parameter to your callback; code written for 3.x
no longer compiles until you do. Every HTTP/1.x response whose head was committed is now logged
exactly once, with the committed status and `KL_HTTP_ACCESS_COMPLETED` (the transport accepted
every byte; not proof the client received them) or `KL_HTTP_ACCESS_FAILED` (committed, not
completed). Treat any other outcome value as a failure. To keep 3.x's "sent" log, ignore entries
whose outcome is not `KL_HTTP_ACCESS_COMPLETED`. `body_bytes` keeps its meaning (the declared body
size, 0 for a stream), also on FAILED entries.

#### 4.0: Changing a response after it is committed

A response is committed once its head is handed to an output: a handler's own
`kl_http_response_send` (readiness), the server's send after the handler, a begun stream (HTTP/1.x
and HTTP/2), or an HTTP/2 stream's submitted answer. From then on `kl_http_response_status`,
`kl_http_response_header`, every body setter, `kl_http_response_enable_drain` and every begin are
refused and change nothing. Code that set the status or a header after `kl_http_response_begin_stream`
(or after its own send) must do so before it: those calls never reached the client, and the status
only reached the access log, which now reports what was sent. Code that answered a failure after its
head was out with `kl_http_response_error` should fail the stream (`kl_http_response_stream_fail`)
instead. Check the return value of `kl_http_response_header` and the body setters where a late call
is possible, `kl_http_response_status` included: it now returns `int` (0, or -1 when refused).
A call that ignores the result compiles unchanged; a function pointer declared with the old type
`void (*)(KlHttpResponse *, int)` is incompatible and must become `int (*)(KlHttpResponse *, int)`.
`kl_http_response_committed` tells whether a response is committed (monotonic within one response
lifetime; a reset for the next request starts a fresh one), and a 0 does not make every setter
eligible: a released response, and the one-body rule, still refuse.

#### 4.0: Response header limit

A response holds at most `KL_HTTP_RESPONSE_MAX_HEADERS` (64) application header fields, on HTTP/1.x
and HTTP/2. `kl_http_response_header()` refuses the 65th (-1, the response unchanged). Previously
HTTP/1.x accepted any number and HTTP/2 silently sent only the first 64 header lines, dropping later
application fields and even the Content-Type a body setter derived. The limit counts lines: a field
added twice counts twice, and a connection-specific field HTTP/2 does not send still counts. An
application Content-Type, Cache-Control or Vary: Accept-Encoding that replaces a derived line counts
as one more field. Fields a body setter derives and the server's framing are not counted, and
replacing a body does not use up the limit. If you add many fields, check the return value;
middleware that adds fields should treat -1 as a failure. The built-in CORS middleware answers 500
when it cannot add all of its fields (and fails the stream when an earlier middleware already
committed the response).

### Breaking

- **HTTP/1.x refuses the 65th application header field (4.0).** A response holds at most
  `KL_HTTP_RESPONSE_MAX_HEADERS` (64, new in `http_response.h`) application fields, on HTTP/1.x and
  HTTP/2 alike: `kl_http_response_header()` refuses the call that would add one more (-1, nothing
  changed: the header lines, their ownership, the status and the body stay as they were). HTTP/1.x
  had no limit before. Repeated fields each count; derived lines (Content-Type, Content-Encoding,
  Vary: Accept-Encoding, Cache-Control) and framing have reserved room and do not; an application
  value that supersedes a derived line counts, and at the limit is refused with the derived line
  kept. A kept-alive connection's next response starts from an empty count. See the upgrade note.
- **The access log callback takes the transmission outcome (4.0).** `KlHttpAccessLogFn` is now
  `void (*)(const KlHttpRequest *req, int status, KlHttpAccessOutcome outcome, size_t body_bytes,
  double duration_ms, void *user_data)`, with the new enum `KlHttpAccessOutcome`
  (`KL_HTTP_ACCESS_COMPLETED`, `KL_HTTP_ACCESS_FAILED`; more values may follow, and an embedder
  treats a value it does not recognize as unsuccessful). The change is a deliberate compile break:
  a 3.x callback assigned to `KlHttpServerConfig.access_log` is an incompatible function pointer,
  so no embedder can go on reading a failed response's entry as a delivered one without noticing.
  The coverage changes with it: every HTTP/1.x response whose head was committed is logged exactly
  once, when its transmission ends, whichever ending comes first (the driver finishing it, the
  connection's release, or `kl_http_server_free` for a response still in flight, before the event
  context is freed), with the committed status (never 0, never one a later call could have
  changed). COMPLETED means the transport (socket or TLS session) accepted the whole response, not
  that the peer received it. FAILED covers a send that failed (a TLS terminal failure included), a
  stream that failed, was left without its end or still held output, a file that ended short, and a
  connection that ended under the response (hang-up, timeout, cancelled async op, forced stop,
  free). Before, a failed buffered or file response was not logged at all, a stream left without
  its end was logged as if sent, a stream that failed under the driver or after an async resume
  was not logged, and a stream whose begin failed with nothing committed was logged with a status
  that never went out. Still not logged: a response never committed, the server's raw rejection
  answers (400, 408, 413, 415, 431, 500), HTTP/2 streams, and h2c and WebSocket upgrades. `body_bytes`
  is unchanged: the declared body size (a buffered body's length, the compressed length after
  `kl_http_response_body_compress`, a file's size, 0 for a stream or an empty body; a HEAD answer
  reports the size its body would have had), not the bytes transmitted, on FAILED entries too.
  `include/keel/http_server.h`, `docs/contracts/streaming.md`.

- **A committed response refuses every change (4.0).** Once a response's head is committed (its
  head assembled for a send on any loop, a stream begun, or an HTTP/2 stream's HEADERS or buffered
  answer submitted; also a begin that fails after part of its head may have left), `kl_http_response_status` (which now
  returns `int`: 0, or -1 when refused; it returned nothing before, so a call that ignores the
  result compiles unchanged, but a function pointer declared with the old type,
  `void (*)(KlHttpResponse *, int)`, no longer matches and must be declared
  `int (*)(KlHttpResponse *, int)`),
  `kl_http_response_header`, `kl_http_response_body_borrow`, `kl_http_response_body_copy`,
  `kl_http_response_file`, `kl_http_response_json`, `kl_http_response_error`,
  `kl_http_response_body_compress`, `kl_http_response_enable_drain` and every begin are refused:
  -1 where they return a value, and the status, the header bytes, the body, the send progress and
  the outbound buffer stay as they were. A refused setter never closes a file body's descriptor (a
  send may still be reading it), and a refused `kl_http_response_file` leaves the offered
  descriptor with the caller. Before, a status or header set after a begun stream changed the
  status the access log reported (the client had received the committed one), and on a readiness
  loop any of these calls after a handler's own `kl_http_response_send` re-laid the response, so
  the server's resumed send wrote the tail of the new layout, or a replacing body, after the
  response already sent; a body setter on a sent file response closed its descriptor. On HTTP/2 a
  body reader's `on_error` after a request deadline's submitted 408 could still change the response.
  The predicate is one test, public as `kl_http_response_committed` (see "Added"), shared by every
  refusal and the begins; a refusal mutates no state, transfers no ownership, releases no resource
  and does not disturb output already accepted. `KlHttpResponse` gains an internal field, `head_committed`, at its end, and a second one,
  `hdr_derived` (header ownership, below), after it (an ABI change of the struct's size:
  `sizeof(KlHttpResponse)` grows from 344 to 352 bytes on 64-bit targets, where `hdr_derived` fills
  the tail padding, and from 196 to 204 on i386; other 32-bit targets may differ). HTTP/1.x has no trailers: a header after the commit is refused, not sent after
  the body. See "Upgrade notes" above and `docs/contracts/streaming.md` ("A committed response
  refuses every change").
- **Header ownership: derived headers go with their body; framing headers are the framework's
  (4.0).** A body operation's derived header lines (Content-Type from `kl_http_response_json`,
  `kl_http_response_error`, `kl_http_sse_begin`; Cache-Control from `kl_http_sse_begin`;
  Content-Encoding and the Accept-Encoding member of Vary from `kl_http_response_body_compress` and
  `kl_http_compress_stream_begin`) are replaced with their body: a body setter removes the previous
  body's derived lines before it derives its own, and the plain setters derive none. Before, they
  accumulated: `kl_http_response_json` then `kl_http_response_error` sent two Content-Types, and a
  compressed body replaced by a plain one kept its Content-Encoding, so the client decoded plain
  bytes. An application Content-Type or Cache-Control takes precedence over a derived one in either
  order (the derived setter then derives none and still succeeds); an application Vary that lists
  Accept-Encoding stands in for compression's member, and other Vary values (CORS's Origin) are kept
  beside it. Refused now (-1, nothing changed): `kl_http_response_header` with Content-Length or
  Transfer-Encoding (they were sent beside the framework's own: two Content-Lengths, or
  Transfer-Encoding with a Content-Length), and with Content-Encoding while the body is one
  compression encoded; `kl_http_response_body_compress` and `kl_http_compress_stream_begin` on a
  response that holds an application Content-Encoding (they sent two codings); and
  `kl_http_response_header` with an empty name or a name containing ':' (such a name made a line of
  another field than the one it was checked as, which the ownership rules rely on; no other
  field-name validation is added). Content-Encoding is owned by one party at a time: compression is
  refused while the application owns it, the application's is refused while compression owns it,
  and replacing the compressed body with a plain one removes the derived metadata so the application
  may set its own. Two contracts govern a -1: a configuration setter that is refused or fails
  preserves the previous valid configuration (status, header lines and which are derived, body,
  owned body, file descriptor); a begin that fails follows the existing commitment and recovery
  semantics ("A failed begin" in `docs/contracts/streaming.md`), unchanged here. HTTP/2 answers carry the same header lines. On
  stream 1 of an h2c upgrade the HTTP/1.1 phase's derived lines are no longer carried (their body
  is not). Ownership is not multiplicity: application headers are appended, and a field the
  application adds twice is sent twice. See "Upgrade notes" above and `docs/contracts/streaming.md`
  ("Header ownership"), which also lists what stays deferred.
- **Beginning a stream on a response that already has a body is refused (4.0).**
  A response has one body: buffered or streamed. Once a body setter has set one
  (`kl_http_response_body_borrow`, `kl_http_response_body_copy`, `kl_http_response_json`,
  `kl_http_response_error`, `kl_http_response_body_compress`, `kl_http_response_file`), an
  explicitly empty body included, `kl_http_response_begin_stream` (in a frame of the request or out
  of frame through the suspension's token), `kl_http_sse_begin` and `kl_http_compress_stream_begin`
  now return -1 (a begin that used to succeed is refused) and change nothing: SSE and compressed
  streaming refuse before they add a header, the out-parameters are left untouched, and the body, status and headers stay as they were, so the
  buffered response is what is sent, on HTTP/1.x and HTTP/2 alike. Before, the begin discarded the
  body and streamed instead; on HTTP/2 with a session that has no streaming ops the body was lost
  and the stream answered 500. The reverse rule is unchanged: once a stream has begun,
  the body setters are refused. Setters still replace one another before the response is
  committed, and the header lines they derive go with their body (header ownership, above). There
  is no call that clears a body. See
  "Upgrade notes" above and `docs/contracts/streaming.md` ("One body per response").
- **Allocation alignment is part of the allocator contract, fixed once per build (4.0).** Every
  block a `KlAllocator` returns to Keel (`malloc`, and `realloc` whether it moves, grows or shrinks
  the block) must be aligned to `KL_ALLOC_ALIGNMENT`, a new public constant in
  `<keel/allocator.h>`. This applies to custom allocators as much as to the default one; an
  allocator that keeps a header in front of each block must make the header a multiple of
  `KL_ALLOC_ALIGNMENT`. `KL_ALLOC_ALIGNMENT` is an alignment the configured allocator environment
  guarantees: the build's value never exceeds the documented guarantee of the environment's
  allocator, and may be lower (8 on macOS arm64 and with MSVC, for example). It is a guaranteed
  minimum, not the largest alignment the CPU or compiler supports. Keel checks at compile time, at
  no run-time cost, that every type it allocates needs no more (`KL_STATIC_ASSERT_ALLOC_ALIGN`, also
  public); it does not check allocators at run time.
  - The value is set by the build configuration (`mk/alloc_alignment.mk`) per allocator
    environment, a C library on a target: the value configured for it, or else the compiler's
    `alignof(max_align_t)`, and never more than that allocator is documented to guarantee
    (`make alloc-alignment` prints the value, its source and the guarantee). 8: glibc on i386
    Linux, the Microsoft C runtime on 32-bit x86 (MinGW-w64), MSVC, FreeBSD and NetBSD (jemalloc),
    Android (scudo or jemalloc), UEFI pool memory. 16: glibc on x86-64 and AArch64 Linux, musl
    (Alpine), the Microsoft C runtime under 64-bit MinGW-w64, Cosmopolitan. macOS: 8 on arm64, 16
    on x86_64 (its `max_align_t`); OpenBSD: its compiler's `max_align_t`, at most 16.
  - `KEEL_ALLOC_GUARANTEE` cannot change a documented guarantee: on an environment in the table a
    different value is a build error. The classification itself is not a knob: setting
    `KEEL_ALLOC_PLATFORM`, a table row, any other internal `KEEL_ALLOC_*` variable or one of the
    build's internal `keel_*` make helpers from outside the build's files (the command line,
    `MAKEFLAGS`, the environment, `make -e`, `--eval`, or `override` in a makefile read before
    Keel's) is a build error. Makefile code that includes Keel's Makefile and then redefines its
    internals is equivalent to editing the build files and is not guarded. A C library the build
    cannot name (a musl toolchain whose target triple does not say musl, for example) goes through
    the unknown-environment path below, with an explicit `KEEL_ALLOC_ALIGNMENT` and
    `KEEL_ALLOC_GUARANTEE`.
  - **Compatibility:** an environment not in the table must now state its allocator's alignment,
    or the build stops: `make KEEL_ALLOC_GUARANTEE=<what the C library documents>
    KEEL_ALLOC_ALIGNMENT=<n, no greater>`. Of the platforms the README lists, that is "Any POSIX"
    beyond the C libraries above (illumos, DragonFly BSD, uClibc and uClibc-ng, a musl toolchain
    whose target triple does not say musl) and "Bare-metal + lwIP" (newlib, picolibc and other
    embedded C libraries). Freestanding targets state their value in the table (UEFI: 8); a
    target without one fails the build.
  - Consumers never compute it. An installed Keel carries it in the generated
    `<keel/alloc_config.h>` and in `pkg-config --cflags keel` (`-DKL_ALLOC_ALIGNMENT=<n>`). A build
    from source generates the same configured header in `build/alloc_config/<n>/` and puts it ahead
    of `include/` on every compile; code compiled against the source tree must do the same (`make
    alloc-alignment` prints the directory; re-read it after any reconfiguration, because building
    the archive removes the directories of other values). Compiling against `include/` alone is an
    error, with or
    without a `-DKL_ALLOC_ALIGNMENT`, and so is defining `KL_ALLOC_ALIGNMENT` to a value other than
    the configured one. Rebuild consumers when Keel is rebuilt with another compiler, target or
    ABI-affecting flags.
  - The host builds of the freestanding harnesses use 8, with allocators that hand out blocks
    aligned to 8 but not 16; the UEFI host harnesses build their own `libkeel.a` in
    `build/uefi-host/` instead of the root one.
- **`kl_realloc` / `KlAllocator.realloc`: `new_size > 0` is a precondition (4.0).** Keel never
  resizes to zero, and no allocator has to handle it; what a zero size does is unspecified. A
  failed realloc to a positive size leaves the original allocation intact and owned by the caller.
- **The innermost frame that grants request authority is the calling thread's, and a hand-off carries
  it only through `kl_http_server_exec_transfer_in`.** `kl_async_suspend`,
  `kl_http_request_send_response` and `kl_http_request_await_body` need the innermost frame on the
  calling thread to drive the connection; a frame of another connection on top of it, of this server
  or of another (one server's loop thread running another server's work after a hand-off), takes the
  authority over until it returns. A thread the loop hands its execution context to acts in the
  loop's frame only if it annotates the hand-off: `kl_http_server_exec_transfer_in` installs the
  server loop's innermost frame on the receiving thread and `kl_http_server_exec_transfer_out`
  restores the thread's own, in or out of a run. The calls still annotate and do not synchronize.
  Balancing them is the caller's obligation: one `transfer_out` per `transfer_in`, on the same
  thread, with its value, in reverse order. A `transfer_out` that finds the thread no longer in the
  frame its `transfer_in` installed (hand-offs ended out of order, an inner one left unmatched)
  leaves the thread in no frame rather than a stale one, also when a hand-off came from a server
  in no frame (a timer, say), which installs no frame; a `transfer_out` that is never called, or
  is called on another thread, cannot be detected there, and the thread keeps the installed frame.
  What changes for a thread that holds the context without annotating it: in every build,
  `kl_async_suspend`, `kl_http_request_send_response` and `kl_http_request_await_body` now return
  -1 there. Before, a release build accepted all three. A `KEEL_DEBUG` build checked only the
  `kl_async_*` calls, and only while the server's run loop was running: `kl_async_suspend` asserted
  that the caller held the context (as `_complete`, `_cancel`, `_conn` and `_suspended` did, and
  still do), and the two request writers were never checked; outside a run nothing was checked.
  `KlHttpServerExecOwner` gains internal `frame` and `installed` fields (ABI).

- **A body reader's `on_error` for a cut body is a notification after the outcome is committed
  (4.0 behaviour change).** When the client's end of input, a TLS close_notify, a reset or a failed
  read cuts an HTTP/1.1 request body short, the connection is committed to closing first, then the
  reader gets its one `on_error`. From that `on_error` (or a streaming handler it resumes):
  - `kl_async_suspend` returns -1 and no `on_cancel` follows. Before, it returned 0 and the
    suspension was cancelled at release (`on_cancel`).
  - `kl_http_response_send` and `kl_http_response_begin_stream` on the request's response return
    -1 on every loop. Before, a readiness loop wrote that response to the half-closed client (a
    completion loop already refused it).
  - `kl_http_request_await_body` and `kl_http_request_send_response` are refused (return -1,
    nothing changed; the int return comes from the request-writer change below), and
    `kl_http_request_resume_body` reads nothing (the client saw no difference before either: the
    connection closed).
  - The request, the reader and its data stay valid until `on_error` returns; `destroy` follows at
    release.

- **Every async suspension has its own identity: `kl_async_complete` and `kl_async_cancel` take a
  token, not the op.** Before, the only exactly-once guard was a flag in the caller's `KlAsyncOp`,
  and `kl_async_suspend` cleared it. A complete or cancel from an earlier suspension of a reused op
  (a thread-pool job that outlived a deadline or a hang-up, say) therefore resumed or cancelled
  whatever later suspension the op had been reused for, possibly on another client's connection.
  `kl_async_suspend` now issues a `KlAsyncToken`: the server, the connection slot and a per-server
  64-bit generation (starts at 1, never 0, skips 0 on wrap). A terminal is accepted only for the
  pending suspension it names. A stale, duplicate, zero or foreign token returns -1 and changes
  nothing. So does a token after `kl_http_server_free`, but only while the `KlHttpServer` storage is
  still allocated and has not been initialised again. The check reads the KEEL-owned connection
  slot, never the op, so it is safe after the op storage was freed or reused.
  - Lifetimes: op storage may be freed after its terminal callback, and stale tokens are then
    rejected. The `KlHttpServer` struct itself must outlive every `kl_async_*` call made with it.
  - Tokens may contain padding: compare their `server`, `slot` and `gen` fields, never their bytes.
  - API:
    - `int kl_async_suspend(KlHttpServer *, KlHttpConn *, KlAsyncOp *, KlAsyncToken *token)`. The
      new last argument may be NULL.
    - `int kl_async_complete(KlHttpServer *, KlAsyncToken)` and
      `int kl_async_cancel(KlHttpServer *, KlAsyncToken)`. Both used to be `void` and take
      `KlAsyncOp *`. They return 0 when the suspension was pending, else -1.
    - New `KlAsyncToken`, `KL_ASYNC_TOKEN_NONE`, and `KlHttpConn *kl_async_conn(const KlHttpServer *,
      KlAsyncToken)`, which returns the connection of a still-pending suspension or NULL. A
      `done_fn` that writes the response checks this first, because after a cancel the slot may
      already serve another client.
    - New `int kl_async_suspended(const KlHttpServer *, const KlHttpConn *)`. It replaces walking
      `s->async_ops` / `op->next` / `op->conn`, which remain internal.
  - ABI:
    - `KlAsyncOp._terminal` (int) is replaced by `_gen` (uint64_t).
    - `KlHttpServer` gains `async_gen_last`, `exec_owner_tag`, `exec_bound` and `exec_depth`
      (internal). There is a new public value type, `KlHttpServerExecOwner` (`{ uint64_t tag; int
      depth; }`, contents internal).
    - The internal `KlHttpConn` gains `async_gen` and `pool_slot`.
    - Recompile everything that includes `keel/async.h` or `keel/http_server.h`.
  - Migration:
    1. Zero-initialise each op before its first suspension.
    2. Copy the token into the state of the work you start (a job record, a timer context) before
       control can return to the loop. Present that copy, not one re-read from storage a later
       suspension may have overwritten.
    3. Replace `kl_async_complete(s, &ctx->op)` with `kl_async_complete(s, ctx->tok)`, and the same
       for cancel. An `on_deadline` that completes uses the token it stored.
    4. A dead mark is no longer needed to stop a late complete; it is still needed to protect the
       work's own state.
    5. Pass a NULL token only for a suspension that ends by a cancel KEEL makes itself (a hang-up,
       the connection dying, teardown, an unresolved deadline). A deadline-driven sleep that resumes
       successfully keeps its token: its `on_deadline` completes with it, and there is no way to get
       a token from the op.
    6. An embedder that hands the loop thread's control to another thread (a baton: the loop thread
       blocks while another thread runs callbacks that call `kl_async_*`) brackets each hand-off on
       the receiving thread with `kl_http_server_exec_transfer_in` /
       `kl_http_server_exec_transfer_out`. In every build the brackets carry the frame that
       `kl_async_suspend` and the request writers need (see Breaking); a `KEEL_DEBUG` build also
       checks the owner with them.
- **`kl_async_suspend` refuses an op that is still pending**, on this or any other connection or
  server, and a connection that is not the server's. It returns -1 before changing anything. It
  used to accept it: the active list cycled through the op (so `kl_http_server_stats` and every list
  walk looped), and the first connection stayed SUSPENDED for good.
- **`kl_async_suspend` refuses a connection that is not handling a request.** Only `PROCESSING`
  (the handler's frame) is accepted, and `READING_BODY` only on a streaming route (a body reader's
  `on_data`, or a resume awaiting the body). On a plain route the body reader's `on_data` and
  `on_complete` and the post-body middleware must not suspend. The request is answered after them,
  and an accepted suspension's later complete used to answer the connection's next request too, a
  response desync. Pre-body middleware is refused as well; it never worked. A released connection (a `KlHttpConn *` kept past its request), an idle keep-alive
  connection, and one a completion loop is closing are refused. A released slot used to be accepted.
  The slot's next acquire then dropped the suspension without a terminal: the op could never be
  completed, cancelled or suspended again, and freeing it left the deadline sweep reading freed
  memory.
- **An expired deadline that is neither resolved nor re-armed cancels its suspension.** If
  `on_deadline` is NULL, or it neither completes, cancels nor sets a new deadline in the future, the
  deadline sweep cancels that suspension when the callback returns (`on_cancel`, connection closed).
  It used to stay pending forever, exempt from the idle timeout. A re-arm to now or earlier counts as
  no re-arm (judged on the clock read after the callback); it used to fire on every loop tick, with
  the loop waiting 0, a busy spin. A suspension
  with no deadline, or one re-armed indefinitely, is still unbounded, by application choice. The
  sweep decides from the suspension's generation, so a callback that completed and
  started a new suspension on the same connection is left alone, and it never reads an op the
  callback may have freed.
- **`kl_http_request_await_body` and `kl_http_request_send_response` return `int`, not `void`.**
  They return 0 when the call took effect and -1 when it was refused, and a refusal changes nothing.
  They refuse a request whose connection is no longer handling it (released, reading its next head,
  draining after its final answer, upgraded to WebSocket or HTTP/2, closing) and, new in this
  release, a connection whose async suspension is still pending (see Fixed).
  `kl_http_request_await_body` also refuses, new in this release, on a route that is not a streaming
  route and for a request no route matched (see Fixed). Both used to refuse
  silently, so a caller could not tell that, for example, the body it parked a consumer on would
  never be read.
  - API: `int kl_http_request_await_body(const KlHttpRequest *)` and
    `int kl_http_request_send_response(const KlHttpRequest *)`. `kl_http_request_pause_body` and
    `kl_http_request_resume_body` stay `void`: they only record a flag outside the body phase.
  - ABI: the public function types changed (a 4.0 ABI change); rebuild against the new headers.
    Only the return type differs, so on the calling conventions checked (SysV x86-64, Win64,
    AArch64, i386 cdecl) a binary built against the old `void` prototype happens to keep working,
    because the `int` comes back in a caller-saved register the old caller ignores. That is an
    observation for those ABIs, not a compatibility guarantee. Source that ignores the result still
    compiles; a function pointer of type `void (*)(const KlHttpRequest *)` aimed at either needs the
    new type.
  - Migration: check the result where the call is not made from the handler, its body reader or
    its `on_resume`. On -1, fail whatever waits on the body or the send (no `on_data` follows a
    refused await), and leave the answer to the pending op's completion if there is one.
- **`KlHttpServerConfig.max_body_size` applies to every route, on HTTP/1.1 as on HTTP/2.** It is
  now the server-wide request-body limit for routes with a body reader too (buffered, multipart,
  streaming, streaming-async, custom). HTTP/1.1 used to apply it only to routes without a reader
  (the discard path), so the default 1 MB cap now also applies to HTTP/1.1 uploads on routes with
  a body reader. HTTP/2 already applied it to every route; it is unchanged.
  - HTTP/1.1: a declared `Content-Length` over the limit is answered 413 before the body reader is
    created (no factory call, no `100 Continue`, no handler), after the pre-body middleware, as the
    discard path did. A chunked body is counted as it is decoded and refused at the chunk that
    would cross the limit, before the reader receives a byte beyond it: the reader gets `on_error` and the
    request is answered 413, or, on a streaming route that already chose its answer, that answer
    stands and the connection is not kept alive (the existing rejection paths). A body of exactly
    `max_body_size` bytes is accepted. A chunked body refused this way (or by the reader's own
    limit) leaves the decoder in its error state, so the drain after the answer has no framing to
    end it: it can discard past the terminal chunk. After a 413 that is bounded by
    `reject_drain_max_bytes` and `reject_drain_timeout_ms`; after a committed answer, by twice
    `reject_drain_max_bytes` plus a receive window each (and what is buffered when the client's
    hang-up lifts the cap), lingering up to `read_timeout_ms`. A route without a reader keeps the
    framing, as before.
  - HTTP/2 (unchanged) can still create the reader: its factory runs at the head when a nonzero
    content-length is declared, one over the limit included, lazily at the first DATA when none is
    declared, and not at all for a content-length of 0. The
    stream is refused (413, or a reset once its response began) when the received DATA crosses the
    limit, before the reader receives a byte beyond it.
  - A reader's own limit (the buffer reader's `max_size`, the multipart caps) still applies and can
    only be tighter. A reader limit of 0 means "no reader limit", not "no limit": the server's
    still holds.
  - `max_body_size` 0 still selects the 1 MB default (`KL_HTTP_SERVER_DEFAULT_MAX_BODY_SIZE`);
    `SIZE_MAX` removes the request-body byte limit.
  - `max_body_size` no longer bounds what the server discards after answering (see the next
    entry).
  - Migration: an application that accepts larger uploads raises `max_body_size` to the largest
    body any route accepts, or sets it to `SIZE_MAX` and relies on each reader's own limit; this
    does not change how much is discarded after an answer, which the independent
    `reject_drain_max_bytes` caps.

    ```c
    static KlHttpMultipartConfig mp = { .max_total_size = 64 << 20 };   /* 64 MB uploads */
    KlHttpServerConfig cfg = {
        .port = 8080,
        .max_body_size = 64 << 20,   /* was the 1 MB default: uploads over it would now get 413 */
    };
    /* ... */
    kl_http_server_route(&s, "POST", "/upload", handle_upload, &mp, kl_http_body_reader_multipart);
    ```
- **The discard after a committed answer is capped by `reject_drain_max_bytes` alone.** Two cases
  linger after their answer and are affected: a streaming response already committed when its
  request body was rejected (its head was out, so no 413 follows), and an HTTP/2 connection whose
  session is finished. That linger discarded up to max(`reject_drain_max_bytes`, `max_body_size`),
  1 MB by default; it now discards up to `reject_drain_max_bytes` (64 KiB by default) whatever
  `max_body_size` is, `SIZE_MAX` included. Its time bounds, the hang-up that lifts the cap and
  close_notify are unchanged. Ordinary pre-body answers (a pre-body middleware rejection, an early
  answer not committed before the body failed) are unaffected.
  - Effect: in the measured small-buffer case, the server's total discard for such a request fell
    from about 1.06 MiB to about 128 KiB plus the socket buffers. A client that finishes uploading
    before it reads the answer can stall for `read_timeout_ms` (30 seconds by default) and then see
    a reset instead of the response.
  - Migration: setting `reject_drain_max_bytes` to 1 MiB restores the former post-answer allowance.
    It also increases how much the server may drain before answering, which the same field bounds.

- **The routing table is immutable while serving: registration after `kl_http_server_run` is
  refused.** Registering routes and middleware is a setup step, done between
  `kl_http_server_init` and `kl_http_server_run`, from the thread that will run the server (or one
  that happens-before it). Once `kl_http_server_run` has been entered, `kl_http_server_route`,
  `kl_http_server_route_streaming`, `kl_http_server_route_streaming_async`, `kl_http_server_use`,
  `kl_http_server_use_post` and `kl_http_server_ws_upgrade` return -1 with `last_error`
  `KL_ERR_INVALID_ARG` (the error a repeated run already reports), log at
  `KL_HTTP_SERVER_LOG_ERROR` and register nothing, whether the call comes from a handler,
  middleware or a timer or watcher on the loop, and also after the run has returned (a server runs
  once per init). A call from another thread is refused at best effort only: registration is not
  thread-safe, and the refusal's `last_error` is written without synchronization, so it is
  meaningful only to the loop thread (or before the run). A `KEEL_DEBUG` build asserts instead. Such a call was never
  supported, but nothing said so: the route and middleware arrays grow by reallocation, and an
  in-flight request holds its matched `KlHttpRoute` (HTTP/1.1 and HTTP/2 alike) for its whole life,
  so a registration that grew the table left that request reading freed memory, and one from
  another thread raced the loop. The check is made at registration only (one atomic load); matching,
  dispatch and the hosted run loops are unchanged. A freestanding server, which drives the
  completion loop itself, closes registration on its first
  tick, before that tick accepts or matches anything.
  - The run also seals the server's router (`kl_http_router_seal`, see Added), so a direct
    `kl_http_router_add(&server->router, ...)` is refused too.
  - ABI: `KlHttpRouter` gains a trailing `int sealed`. `KlHttpServer` embeds the router, so the
    field grows it and moves the offset of every `KlHttpServer` field after `router` (a 4.0 layout
    change): recompile everything that includes `<keel/http_server.h>` or `<keel/http_router.h>`.
  - `kl_http_router_add*` / `kl_http_router_use*` document that adding to a router moves its tables:
    a `KlHttpRoute` returned by `kl_http_router_match` is valid only until the next registration on
    that router, and registration is not thread-safe.
  - Migration: register every route and middleware before `kl_http_server_run`. Routing that
    changes at run time is registered once, before the run, and dispatches from the application's
    own table, which the application owns and synchronizes: either a route whose pattern has a
    `:param` segment (a parameter matches exactly one path segment, never the remaining segments of
    the path), or a pre-body middleware registered with a `/prefix/*` pattern that answers and
    short-circuits. In a route pattern `*` is a literal segment, not a wildcard; `/prefix/*` is
    pre-body middleware syntax only, and route parameters and middleware patterns are distinct
    mechanisms.

### Added

- **`kl_http_server_set_max_body_size()` sets the server-wide body limit after init (4.0).**
  `KlHttpServerConfig.max_body_size` can now be set between a successful `kl_http_server_init` and
  the start of serving, for example once the routes that need a larger limit are known. It updates
  the configuration and every connection slot, so HTTP/1.x and HTTP/2 enforce the new value; 0
  selects the default (`KL_HTTP_SERVER_DEFAULT_MAX_BODY_SIZE`), as at init. It returns -1 with
  nothing changed (last_error `KL_ERR_INVALID_ARG`) for a NULL server, a failed init on zeroed storage
  (or one that failed after clearing the struct; `kl_http_server_init(s, NULL)` on never-initialised
  storage is not detectable), a freed server, and a server that has started serving: from inside its
  run, and after a run that has returned or failed to start, since a server that ran and stopped is
  not back in its configuration phase. The limit stays an
  absolute, server-wide ceiling with no per-route override; route readers can only lower it. Raising
  it raises the potential resource consumption of every route, ordinary buffered routes included,
  which neither reader limits nor `reject_drain_max_bytes` remove: an embedder that raises it must
  account for that in its own memory and admission policy.

- **`kl_http_response_committed` (4.0).** Public: 1 once the response's configuration (status,
  headers, framing, body configuration) is immutable, the same point on readiness, completion and
  HTTP/2: its head assembled for a send, begun as a stream or submitted, or a begin that failed after
  part of its head may have left. Monotonic within one
  response lifetime (a failed transmission never makes it 0 again); `kl_http_response_reset` and
  `kl_http_response_free` plus `kl_http_response_init` start a fresh, mutable lifetime. It does not
  mean delivered, and 0 does not mean every setter is accepted. `http_response.h` documents the three
  conceptual states (mutable, committed, terminal) and the refusal contract.

- **`kl_http_router_seal()` / `kl_http_router_is_sealed()` fix a router's tables.** A sealed router
  refuses every `kl_http_router_add*` / `kl_http_router_use*` (-1, nothing registered), so its tables
  never move again and every `KlHttpRoute` a match returns stays valid for the router's life.
  Idempotent, irreversible until `kl_http_router_init`; matching and synthetic dispatch are
  unaffected. A server seals its own router when its run starts (see Breaking); a standalone router
  (a test harness driving `kl_http_router_dispatch_synthetic`, say) may seal itself once its setup is
  done.
- **`kl_http_response_stream_fail()` fails a begun stream on purpose.** A producer abandoning a
  stream whose head is out (its own work failed, a write of its own could not be completed) set
  `KlHttpResponse.stream_error` itself. The call puts the response in the failed state of Keel's
  response-layer failures (a codec failure, an invalid write) and that state's handling applies:
  writes answer `ERROR`, the end is refused, an armed writable edge is disarmed, nothing runs from
  inside it, and a pending suspension is not cancelled (the producer completes it); HTTP/1.1 ends
  the connection at the handover with no terminating chunk and no reuse. On HTTP/2 the call also
  tells the stream sink, as a response-layer failure now does (see Fixed), which resets the stream
  (`INTERNAL_ERROR`) after the failing call returns, possibly in the same event. Idempotent (an
  already-failed or aborted stream answers 0, without telling the sink, so it promises no further
  reset);
  refused, nothing changed, for no response, a body that is not a stream, a stream that is over, a
  HEAD response and a stream whose head has not gone out. Its authority is the stream writes' own
  (callable where they are, a caller obligation as for them). The stream sink gains an
  optional `fail` op (HTTP/2 implements it). See `docs/contracts/streaming.md`, "Failing a stream on
  purpose".

- **`kl_http_request_end_keepalive(req)`: the response to this request is its connection's last.**
  The response is sent as it would be otherwise; then the connection ends (the bounded drain of
  unread input, then the close) instead of reading another request, and input already received past
  the request, or held in the TLS engine, is never dispatched. While no byte of the head is out, the
  head says `Connection: close` (a Connection header the handler set is sent as set); once the head
  is committed (a stream head, a partial send, a head posted to a completion loop) its bytes stay as
  they were and only the reuse changes. A request whose keep-alive was ended is not upgraded: a
  WebSocket route refuses the handshake (400, then the close), and an `Upgrade: h2c` is declined
  (served over HTTP/1.1). The call only records the decision: no I/O, no state change, no callback,
  no dispatch; idempotent and monotone. Authority is the request writers' frame rule: the innermost
  frame on the calling thread drives the request's connection (its handler, its middleware, a body
  reader's callback, an op's `on_resume`, or a thread after `kl_http_server_exec_transfer_in`);
  elsewhere it returns -1 and changes nothing. Work that ends with `kl_async_complete` (a done_fn, a
  timer, a done_fn run by `kl_thread_pool_free` after the run returned) calls it from the op's
  `on_resume`. Returns 0 also when the connection is already draining or closing (nothing changes),
  and -1 for an upgraded connection (WebSocket, HTTP/2) or a request that names no HTTP/1.1
  connection handling it. Keel decides reuse from `req.keep_alive` and `res.close_notice`; the call
  is the way to change them.

- **The server loop's execution context, and an annotation for handing it to another thread.**
  Every `kl_async_*` call requires the loop's execution context. That is either the thread running
  `kl_http_server_run`, or a thread that thread has handed control to through a synchronizing
  primitive while it stays blocked until control returns.
  - `kl_http_server_exec_transfer_in(s)` (returning a `KlHttpServerExecOwner`) and
    `kl_http_server_exec_transfer_out(s, previous)` annotate such a hand-off on the receiving thread.
    They do not synchronize anything; the caller's primitive does. Hand-offs nest and end in
    reverse order.
  - Outside a run (from `kl_http_server_free`, after the run returned, or on a server driven by
    hand) there is no owner to record and the owner checks do not apply; the annotations still
    carry the frame authority (see Breaking). An embedder that serves several servers from
    one hand-off thread annotates each server whose loop handed off.
  - A `KEEL_DEBUG` build (`make debug`) records the owner while the run loop runs. It asserts in
    `kl_async_suspend` / `_complete` / `_cancel` / `_conn` / `_suspended` that the caller holds the
    context. It also asserts:
    - a release by a thread that does not hold the context;
    - a release whose saved depth is not the one below the current hand-off (out of order, or
      unmatched);
    - at the top of each loop tick, that no hand-off is in effect.
    The owner record is accessed atomically (the tag relaxed, the depth and bound sequentially
    consistent): diagnostic metadata that does not establish ownership or happens-before. Overlapping hand-offs that end in nested order, a wrong saved owner with the
    correct depth, an old owner that keeps running without calling `kl_async_*`, and KEEL's loop
    internals are not detected: the owner record is a debug diagnostic, not an authentication
    mechanism or a synchronization primitive.
  - In a release build the owner checks compile out; the annotations still carry the frame
    authority (see Breaking). The functions and the struct layout are the same in both builds.
- `verification/tla/async_op/`: a TLA+ model of the suspension lifecycle. The fixed configurations
  pass. The pre-fix ones fail their named property: a stale resume after reuse, a double suspend,
  no guard, a use-after-free through the op flag, release without cancel, a sweep that judges by
  the slot, and the unresolved deadline's lost progress.
- **HTTP/2 streamed responses, server-sent events included.** `kl_http_response_begin_stream()` on
  an HTTP/2 stream's response used to be refused, and the stream was answered 500. It now submits
  the stream's HEADERS and the body follows as DATA, through the same calls as on HTTP/1.1: the
  writer, `kl_http_response_stream_try_writev()` and its writable edge, `kl_http_sse_*`, the
  compressed writers and `kl_http_response_end_stream()`. Each stream is bounded on its own (the
  stream capacity) and flow-controlled on its own: a client that stops opening one stream's window
  stalls only that stream, whose producer gets WOULD_BLOCK, while the connection's other streams keep
  sending. The handler returns with the stream open and a producer writes it later;
  `kl_http_response_stream_on_close()` (new) tells the producer once that the stream ended, or that
  the client reset it, which cancels only that stream's producer. A session provides three new
  optional ops for this (`KlHttp2ServerSession::submit_stream_response`, `resume_body`,
  `reset_stream`) and pulls the body through a new callback (`KlHttp2ServerCallbacks::read_body`);
  the bundled nghttp2 adapter implements them. A session without them keeps the 500. During a
  connection's teardown every stream is sealed before the first close notification runs, so a begin
  on a stream that had not begun is refused (-1). A failed stream is never reported completed: a
  stream that failed or was reset by the server (a request body refused by its reader or
  `max_body_size` after the end of the response was handed to the session included, and a HEAD
  stream marked failed) gets `completed` 0, even when the session reports its close as clean.
- **`kl_http_response_stream_abort()`**: a producer gives up on an HTTP/2 stream (one whose client
  stopped opening its window, say) without waiting for a writable edge. The stream's buffer is
  dropped, RST_STREAM CANCEL goes out on the next loop iteration, and the close notification fires
  once with `completed` 0; the connection's other streams are unaffected. A stream whose body's end
  was already handed to the session (END_STREAM sent or about to be) is complete, and its abort is
  refused (-1).
- **A 32-bit Linux CI lane.** Job `Linux 32-bit (i386, epoll, ASan + UBSan)` builds the library and
  examples with gcc `-m32` and the release flags, runs every unit suite under ASan + UBSan at 32 bits,
  and replays the parser fuzz corpora there. It covers integer-width, struct-size, alignment and
  large-file assumptions the 64-bit lanes cannot see; TLS, nghttp2 and io_uring stay out of it.
- **`make fuzz-replay`**: runs each parser fuzz harness once over its checked-in corpus through a
  small driver (`fuzz/replay_main.c`) instead of libFuzzer, so any compiler at any word size can
  memory-check the parsers against the seeds under whatever sanitizer flags the build carries.
- **`KlThreadPoolConfig.stack_size` sets the worker thread stack (4.0).** Pool threads got a
  platform-default stack that is too small for deep recursion on musl and Cosmopolitan (as small as
  128 KiB). Every worker is now created with a stack of at least `stack_size` bytes, 8 MiB when it is
  0, so existing callers get 8 MiB with no code change. A value below the platform minimum is rounded
  up to it (`PTHREAD_STACK_MIN` on POSIX), never refused, then to a page multiple on POSIX or the
  allocation granularity on Windows (where the size is a reservation, `STACK_SIZE_PARAM_IS_A_RESERVATION`).
  A size the platform cannot apply starts that worker with the default stack instead of failing pool
  creation; the new `kl_thread_pool_stack_size()` returns the size every worker got, or 0 after such a
  fallback. Memory: the stack is reserved address space committed lazily as it grows, so 4 workers at
  8 MiB reserve 32 MiB of virtual memory, not 32 MiB of RSS.
  - ABI: `KlThreadPoolConfig` gains a trailing `size_t stack_size`, so the struct grows (16 to 24
    bytes on 64-bit targets, 12 to 16 on 32-bit). It is caller-constructed and passed by pointer, and
    no public struct embeds it; zero-initialised callers need only a rebuild. New export:
    `kl_thread_pool_stack_size`.

### Changed

- **Internal symbols carry the `kl_internal_` prefix; the porting interfaces are inventoried.** Every
  symbol `libkeel.a` exports is now public application API (declared in a supported public header,
  `kl_` prefix), a supported porting interface, or private implementation. The private cross-file
  functions and objects, which no public header declares, now have names that begin with
  `kl_internal_` (the rest of each name is kept, for example `kl_internal_http_conn_tls_failed`; the
  full old-to-new list is `tools/data/internal_symbols.tsv`); they may change without notice. The
  porting interfaces keep their names: the hooks a freestanding or platform port defines or replaces
  at link time (the compiled-in event and completion backend hooks, the entropy, file and wakeup
  platform hooks, blocking name resolution and the whole family of default socket provider
  operations), listed by name, signature and role in docs/contracts/compatibility.md and with their
  evidence in `tools/data/porting_interface.tsv`. They are stable within 4.x: incompatible changes
  happen only in the next major release, and additions are announced in the CHANGELOG. No behaviour
  and no public declaration changes. Only the declarations in the supported public headers
  constitute the public API (docs/contracts/compatibility.md, "What the public API is"). Code that
  declared one of the renamed functions itself, outside the public headers, no longer links; the
  first-party lwIP raw and UEFI integrations call private symbols and must be built from the same
  Keel release. `make check-symbol-namespace` (with `-selftest`, and `-freestanding` for the
  freestanding archives) fails a build that exports a `kl_` symbol outside the three categories, or
  carries a stale or undocumented porting-interface entry.

- **The CORS middleware propagates a refused field (4.0).** `kl_http_cors_middleware` used to
  ignore every `kl_http_response_header()` result. It now counts the fields it would add before it
  adds any: when they do not all fit under `KL_HTTP_RESPONSE_MAX_HEADERS` it adds none, answers 500
  and short-circuits. An allocation failure part way also answers 500 and short-circuits, rather
  than letting the request through; a field added before the failure may stay on the 500. On a
  response an earlier middleware already committed (a begun stream, a sent answer), where it can
  neither add a field nor answer 500, it fails an open stream (`kl_http_response_stream_fail`:
  HTTP/1.x closes the connection, HTTP/2 resets the stream) and short-circuits, so the request ends
  in a deterministic failure rather than a stream whose producer never runs; with no field to add
  (no Origin header and no allowlist) it continues as before.
- **An idle HTTP/1.1 connection is closed without a 408 (4.0).** A connection that has received no
  byte of a request since its accept or since its previous response completed is idle, and its
  `read_timeout_ms` (or its `header_timeout_ms` deadline) now closes it quietly: no HTTP bytes, then
  the FIN (over TLS a best-effort close_notify, as on any close), on readiness and completion loops
  alike. It was sent `408 Request Timeout` with `Connection: close`, which a keep-alive client could
  read as the answer to the request it was sending at that moment. This includes a connection that
  never sends its first request (also answered 408 before). A request's bytes are its plaintext:
  transport bytes alone (a TLS handshake, a non-application record, the ciphertext of a record not
  yet complete, a PROXY header) do not make a connection busy; ciphertext still starts the header
  deadline, so a dripped record is bounded and ends quietly at that deadline. A request that has
  started arriving (part of its head or body received as plaintext) still times out with 408 exactly
  as before. One empty line before a request-line (RFC 9112 2.2), on a fresh or a kept-alive
  connection, leaves the connection idle; a graceful drain uses the same definition when it closes
  idle keep-alive connections. HTTP/2 is unchanged: an idle connection was already ended with a
  GOAWAY, and a request still arriving is answered 408 on its own stream.

- **The failure contract of `kl_watcher_add` and `kl_watcher_mod` is documented** (event_ctx.h), with
  the provider requirements on `kl_event_add` and `kl_event_mod` (event.h): a refused add of a new
  watcher leaves no watcher and no registration that can report; a refused change or upsert keeps
  the previous registration whole; success means the change was accepted, not that the backend can
  report on the descriptor (poll, io_uring and lwIP sockets accept a descriptor that is not open and
  report nothing for it; pollcomp reports it with an empty ready mask; Windows select() accepts any
  valid handle value; lwIP raw and UEFI record any handle; an io_uring interest change on a watcher
  whose poll is in flight is applied asynchronously). The residual limitations are listed there:
  on kqueue a descriptor closed during the call leaves nothing of the closed file, while one closed
  earlier without a delete and its number reused can leave a filter on the new file reporting to the
  previous binding; io_uring defers an arm to the first drain that obtains a submission slot, drops a
  deferred arm when teardown begins, and in a fork()ed child fails an add and ignores a change; IOCP
  reports success for an idle re-arm whose post is retried later, that finds no socket, or that hits
  a socket in error. A `KEEL_DEBUG` build reports a dispatch re-arm the backend refused.

- **Execution order: `kl_async_complete` may still invoke the resume callback within the call, but
  further request dispatch and processing of body input awaiting the resumed request are deferred
  to a subsequent server-loop iteration.** `kl_http_request_resume_body` never runs the body's
  callbacks inside the call, and called outside a callback of the request's own connection (a frame
  of another connection counts as outside, even one running on top of a frame of the request's
  connection) it defers the body to a later iteration as well.
  This holds on every event loop, for input that reaches the connection in the iteration the resume
  was made in, and whatever the caller of `kl_async_complete`, a callback of the request's own
  connection included: when the handler or `on_data` completes its own suspension and the resume
  awaits the body, the rest of the body (for a chunked body read in one piece, the chunks after the
  one being delivered) and the body's `on_complete` are delivered in a later iteration, never in the
  iteration of that resume. A connection's input that the server already holds (a TLS engine's
  decrypted or buffered records, body bytes kept across a suspension) is driven by the server loop
  at most one request head per drive, before each wait; the loop does not block while such a
  connection can be driven. Per-connection order and the content of each answer are unchanged;
  other connections' events, timers and deadline callbacks may now run between two requests a
  client sent together. A server stop or a graceful drain that begins while a client has further
  requests queued on its connection now answers fewer of them: none after an immediate stop, and at
  most one more (with `Connection: close`) during a drain. Body bytes kept across a suspension are
  delivered before anything read after them, and a pause in effect now keeps them until the body is
  resumed. Input held when a read stopped at its per-read bound, or behind an upgrade, is read on by
  the loop instead of waiting for the read timeout. `KlTls.pending()` now states the contract the
  readiness loops rely on (a clarification of its existing definition: nonzero whenever a read would
  return data without another socket read, zero otherwise).

- **Binary:** `KlHttpServer` has grown: `carry_due_count`, `carry_pass_running` and `carry_iter`
  (INTERNAL) are appended at its end. Code that allocates or embeds a `KlHttpServer` must be rebuilt
  against the new headers. Measured when the fields were added: 1200 -> 1216 bytes on macOS arm64
  (LP64), 1216 -> 1232 on x86-64 Linux, 884 -> 900 on i386 Linux. On the release tree it is 1224
  bytes on macOS arm64 and 1232 on x86-64 Linux (glibc, GCC 13), against 1168 and 1184 at v3.6.0;
  i386 was not re-measured. Other targets may differ.

- **Binary:** `KlHttpResponse`, `KlHttp2ServerSession` and `KlHttp2ServerCallbacks` have grown
  (appended fields, `KlHttp2ServerSession::stream_activity` and `receiving_headers` among them).
  Recompile everything, including custom HTTP/2 sessions: the vtable has no size or version field,
  so a session object built against an older header is read past its end. Source stays compatible
  (the new ops are optional; an initializer that leaves them out sets them NULL).
- On a completion loop (io_uring, IOCP, pollcomp), an HTTP/2 connection's frames are held to the
  output queue's producer bound, as a WebSocket's are: a large response to a client that does not
  read no longer queues without limit. A single frame larger than the whole bound, which only a
  custom session can write, goes out once the queue has nothing waiting.
- On a completion loop, an HTTP/2 connection keeps reading its client while output is queued, as a
  readiness loop does. It used to read only once its output queue was idle, so a client's
  RST_STREAM or WINDOW_UPDATE for one stream waited behind another stream's output, indefinitely for
  a client that had stopped reading.
- The body setters (`kl_http_response_body_borrow` / `_copy`, `kl_http_response_file`,
  `kl_http_response_json`, `kl_http_response_error`) refuse a response whose stream has begun: they
  change nothing, and those that return a value return -1. They used to replace the begun stream's
  body, which on HTTP/2 left a stream that could never end.
- Documented which thread may call `kl_http_server_stats`: the stats snapshot is a loop-thread read
  (it walks the suspended-operation list), safe elsewhere only when no run is in progress.
- **`kl_http_server_bound_port` is safe from any thread, and nonzero means startup succeeded.** The
  run now publishes the port with an atomic store once startup has succeeded (the socket listens and
  is registered with the loop, a completion loop's accept path is set up, and no startup step is
  left that can fail), and the function reads it
  with an atomic load. It used to be a plain write made right after the bind, before `listen()`, and
  stayed set when the start then failed. Polling it from another thread until it is nonzero, as a test
  or a supervisor starting a server on its own thread does, is now well defined; a run that fails to
  start never publishes a port (so a poller also watches the run's result). A nonzero value says only that startup got that far, not that the
  server still accepts after a stop. Reading the `bound_port` field directly from another thread is
  still a data race.

- **`kl_watcher_del` cancels a completion connect posted on its handle.** On a completion event
  loop (io_uring, IOCP, pollcomp, lwIP raw, UEFI), a connect posted on a handle
  (a completion connect, reported to the watcher it was posted with) that has not reported yet is
  now cancelled by `kl_watcher_del` itself, once, before the watcher is removed: it is never
  reported afterwards, to that watcher or to a later one that takes the removed watcher's storage,
  and the handle may be closed right after the delete. A delete after the connect has reported
  cancels nothing. The async `KlHttpClient` no longer cancels its connects itself; its requests
  release their connections in the same order as before (the connect cancelled once, on the open
  socket, before the socket is closed). One visible difference: on lwIP raw, a racing connection that
  had already connected when another attempt won (a Happy Eyeballs straggler) is now closed
  gracefully; the client's cancel used to abort it (an RST). On every other loop nothing changes.
  Readiness event loops post no connect and are unchanged.
  The substrate assumes of a completion provider that its cancel invokes no callback and does not
  re-enter the event context, and that a connect is the only operation posted on its handle
  (`docs/architecture/invariants.md`, "Provider assumptions"). No public type, signature or layout
  change.

### Fixed

- **The begin/end stream family refuses NULL before any change.** `kl_http_response_begin_stream`
  with a NULL `out_write` or `out_ctx` wrote through it after the head was committed (on HTTP/2,
  after the stream's HEADERS were submitted), and `kl_http_response_end_stream(NULL)` dereferenced
  it. Both are now refused (-1) before anything changes: no head written or submitted, the status,
  headers and body mode untouched, the response not committed, no out-pointer written, so a
  fallback body set afterwards is the answer. `kl_http_sse_event` and `kl_http_sse_comment` refuse
  a zeroed `KlHttpSse` that was never begun (it has no writer) instead of calling through NULL, and
  `kl_http_sse_end` on one returns -1. Both out-pointers are required, as the header says they
  receive the writer: refusing a NULL one keeps the contract open, since making either optional
  later would be compatible, while the reverse would not. The rest of the family
  (`kl_http_sse_begin`, `kl_http_compress_stream_begin`, the stream writers and the compressed
  writers) already refused a NULL response or handle and is unchanged; tests now cover each
  member with NULL in each pointer argument, on HTTP/1.1 and HTTP/2.

- **HTTP/2 no longer drops response header fields past the 64th line.** The answer's field arrays
  held 64 lines and further lines were silently not sent, while every `kl_http_response_header()`
  call had reported success: application fields past the 64th and the lines derived after them
  (the Content-Type of `kl_http_response_json`, for one) were lost. The application limit is now
  enforced when a field is added, and the arrays hold the limit plus the reserve for derived and
  framing lines, so every field the response holds is sent. A defensive guard answers a head that
  could still not be carried whole with a 500 (a response still mutable) or a stream reset (one
  already committed), never a truncated head, and asserts in a `KEEL_DEBUG` build; no response
  `kl_http_response_header()` accepted reaches it. The separate byte bound of nghttp2's send
  (64 KiB of encoded header block by default) is unchanged and documented.
- **Preserve terminal failure after TLS response write errors.** Failed TLS response transmissions
  can no longer resume or permit connection reuse. TLS providers consistently reject further writes
  after terminal errors, and connection cleanup avoids further TLS protocol I/O on failed sessions.
  The same applies to a plaintext file body, whether sent with sendfile or through a socket provider
  without it: a send that fails part way, or a file that ends before its declared size, fails the
  response, with its progress counting exactly what the transport accepted.
  Released on the 3.6 line in 3.6.8 (see [3.6.8] below).

- **OpenSSL 3.0: a TLS 1.3 handshake no longer fails on a server connection reused after a clean
  close.** The OpenSSL adapter (`integrations/tls/openssl`, shared by the BoringSSL and LibreSSL
  builds) reset a connection slot's session with `SSL_clear`, which keeps the closed connection's
  TLS session when that connection ended with close_notify, as a connection release normally does. An
  OpenSSL 3.0 server older than 3.0.17 (Ubuntu 22.04 and 24.04, Debian 12, RHEL 9, among others)
  then treated the next TLS 1.3 ClientHello as resuming it and answered with a `pre_shared_key`
  extension the client had not offered, so the client aborted with "unsolicited extension": only
  the first TLS 1.3 connection on each slot succeeded. With LibreSSL, a slot whose previous
  connection was TLS 1.2 negotiated TLS 1.2 with the next client, or failed with a TLS 1.3-only
  client, and failed the next handshake when that connection had ended without close_notify.
  `reset()` now gives the next connection a fresh SSL object from the same context. A
  client session reset after a clean close no longer offers the previous connection's session to
  the next server; the expected server name set with `set_hostname()` still applies after
  `reset()`, as before.
  Released on the 3.6 line in 3.6.8 (see [3.6.8] below).

- **A refused `kl_watcher_add` or `kl_watcher_mod` keeps the previous registration.** An upsert
  (`kl_watcher_add` of a descriptor already watched) that the event backend refused kept the new
  callback and user_data, so the old registration delivered its events to the new callback with the
  new user_data; a refused `kl_watcher_mod` kept the new mask, which the re-arm after the next
  callback then installed. Both now change the watcher only once the backend has accepted the change,
  and a refused call leaves callback, user_data and interest as they were; the user_data passed to a
  failed call is not retained. Keel's own callers (the anonymous pipe stream, the datagram, the DNS
  resolver's TCP connection, a suspended streamed response) already assumed this. On IOCP, a refused
  change of interest on a watcher whose probe is pending no longer updates the stored udata first.

- **kqueue: a refused registration change no longer leaves part of it applied.** A READ|WRITE add of a
  descriptor without a write filter (a kqueue descriptor, for one) kept the read filter, registered
  for a watcher the caller then freed: the watcher that next took its storage received its events. A
  refused change of interest could disable READ and arm nothing, and the hang-up mark was set before
  the kernel accepted the change. Changes are now applied with `EV_RECEIPT`, a refused add deletes
  the filters it created, and a change of interest creates any missing filter (the step that can
  fail) before it enables or disables anything. A change of interest no longer creates a filter it
  does not want, so a kqueue descriptor's watcher can now be changed to READ.

- **io_uring: a watcher whose re-arm finds the submission queue full is armed later, not lost.** The
  re-arm after a callback, or a `kl_watcher_mod` made in it, failed when no submission slot was free;
  the watcher stayed registered and never reported again, and the dispatch ignored the failure. Such
  an arm is now accepted and posted, once, by the first drain that obtains a slot, before it waits. A change of interest that
  finds no slot while the watcher's poll is in flight still fails, now with nothing changed (it used
  to record the new mask, so repeating the change was taken for "unchanged" and never sent). After
  `kl_event_ctx_teardown_begin` an arm that finds no slot fails, and a deferred one is dropped.

- **A file response's last bytes no longer wait on macOS.** On a readiness loop (kqueue, poll), a
  file response sends its head, then its body with sendfile under the socket provider's cork, then
  uncorks. On macOS the cork was `TCP_NOPUSH`, and clearing it does not send what it held: when the
  client had acknowledged everything already sent, the body's last, sub-segment part could stay in
  the server's send buffer for seconds (until the persist timer, the idle timeout or the close),
  on fresh and kept-alive connections alike. Present since 3.0.0. The built-in POSIX provider no longer
  corks on Apple (it reports the option unavailable, which callers already ignore), so the body goes
  out as it is queued. Linux (`TCP_CORK`, which sends on clear) and the completion backends (which
  never cork) were not affected and are unchanged. The exclusion is decided at compile time, so a
  Cosmopolitan binary run on macOS is not covered (Cosmopolitan maps `TCP_CORK` to `TCP_NOPUSH` on
  XNU). FreeBSD and the other `TCP_NOPUSH` systems are unchanged and not qualified. No public type, signature or layout change.
  Released on the 3.6 line in 3.6.7 (see [3.6.7] below).

- **Response setters refuse a NULL response.** `kl_http_response_status`,
  `kl_http_response_header`, `kl_http_response_body_copy`, `kl_http_response_json` and
  `kl_http_response_error` dereferenced a NULL response; they now return -1, as
  `kl_http_response_body_compress`, `kl_http_response_enable_drain` and
  `kl_http_response_begin_stream` already did. `kl_http_response_body_borrow` and
  `kl_http_response_file`, which return nothing, now return without effect (a refused file
  descriptor stays the caller's). A NULL header name or value on a live response was already
  refused and is now documented as leaving the headers unchanged. No public type, signature or
  layout change.

- **A begin that failed part way left the response open to a second head (4.0).** On HTTP/1.x,
  `kl_http_response_begin_stream` (and `kl_http_sse_begin`, `kl_http_compress_stream_begin`) writes
  its head as it is called. When the outbound buffer's bound, an allocation or the transport refused
  the rest of the head after part of it had been written or queued, the begin returned -1 with the
  response still uncommitted: `kl_http_response_committed` answered 0, a fallback body was accepted,
  and the server wrote a whole second head after the partial one, carrying the failed begin's
  `Transfer-Encoding: chunked`. Now a failed begin is one of two things. If any byte of its head may
  have left (on TLS, any failure once the head's write has started), the response is committed and
  failed: every setter is refused and the connection closes after the partial head. If nothing left,
  the begin puts
  back the status and every header it added (Transfer-Encoding, and SSE's and compressed streaming's
  own), so a fallback goes out exactly as it would have without the begin. The HTTP/2 begin is one
  submit and was already all-or-nothing; a refused one now also puts the status back.

- **Prevent body transmission after a HEAD file response.** A HEAD request answered with a file
  response that the handler had already sent with `kl_http_response_send` (readiness loops) no
  longer has the file's contents written after the response head. The connection carried bytes its
  client did not expect after a HEAD response. Responses sent only by the server, GET and other
  non-HEAD responses, and completion loops were not affected. No public type, signature or layout
  change.
  Released on the 3.6 line in 3.6.7 (see [3.6.7] below).

- **lwIP raw: an outbound connection's handle names that connection alone.** A client socket was
  its `tcp_pcb` pointer, and lwIP's error callback was keyed by the watcher the client registered
  at connect. Two consequences:
  - After the async client re-added its watcher (a pool hit, a body pause or resume), a peer reset
    found no connection: the request waited for its deadline, and its close then called
    `tcp_close` on the pcb lwIP had already freed. When the allocator reused the old watcher's
    address for another client's watcher, the reset instead marked that other, live connection
    dead: a spurious end of stream, and its pcb was never closed.
  - lwIP hands a freed pcb's address to the next `tcp_new`, so a dead client's close, peek or send
    acted on whichever connection came next.

  A TCP socket on the raw provider is now a slot handle (index plus generation) from creation, as
  accepted connections already were, and the error callback is keyed by that handle. A reset
  reaches its own connection whatever watcher it records, a watcher added after the reset still
  sees the end of stream, and a stale handle matches nothing. A listener's handle is released by
  `listen`; the relocated listen pcb is adopted as before. The slot is now taken at `socket()`
  rather than at connect, so `socket()` fails when the slot table is full, and a connect that fails
  locally leaves the socket's slot reserved until its close.
  Released on the 3.6 line in 3.6.6 as a security fix, GHSA-g626-jg25-xq3c (see [3.6.6] below).

- **lwIP raw: a cancelled connect is not reported.** When an outbound connect on the raw provider
  had already finished (connected, or refused and its connection dead) on an lwIP tick whose drain
  had not yet reported it, cancelling it left that result owed, and a later drain
  still reported it, as `KL_COMP_CONNECT`, to the watcher the connect was posted with. The provider's
  cancel now drops the owed result as well, so the raw provider meets the connect-cancel requirement
  of `KlCompletionOps.cancel` as the other completion backends do. In-tree, a connect is cancelled
  only right before its socket is closed, and that close cleared the owed result, so the async
  client did not observe this. No public type, signature or layout change.

- **A request that fails while connecting releases its pending connect operation.** An async
  `KlHttpClient` request to an `http+unix://` socket that ends with an error while its connect is
  still pending on a completion event loop, its request deadline for example, now cancels that
  connect operation before it closes the socket and before `on_done` runs, as
  `kl_http_client_cancel` already did. The success, error and cancel paths now release the
  request's connection through one shared step. Readiness event loops are unchanged.
  Released on the 3.6 line in 3.6.6 as a security fix, GHSA-7hxr-xwhx-pfhc, described there for the
  io_uring backend and `http+unix://` requests (see [3.6.6] below).
- **A file body replaced by another body closes its descriptor.** `kl_http_response_file` hands the
  descriptor to the response, but a second `kl_http_response_file` on the same response overwrote
  it without closing it, so the first descriptor stayed open after the response was sent, reset
  and freed (HTTP/1.x and HTTP/2, every event backend); repeated per request, that exhausts the
  process's descriptors. Now a setter that replaces a file body with any other body (another file,
  `kl_http_response_body_borrow`, `_body_copy`, `_json`, `_error`, `kl_http_response_body_compress`)
  closes the replaced descriptor once, when it succeeds. Before, those buffered setters kept it open
  until the response was reset or freed. Setting the descriptor the response already holds again
  keeps it open, and a setter that is refused or fails closes nothing. An application that closed
  the replaced descriptor itself (to work around the leak) must stop: the replacement now closes
  it, and a second close could close an unrelated descriptor that reused the number.
  `http_response.h` states the ownership rule.
  Released on the 3.6 line in 3.6.6 (see [3.6.6] below).

- **`kl_http_response_json` and `kl_http_response_error`: on -1 the response is unchanged.** Both
  set the status before they added the Content-Type header, so a header append that failed (an
  allocation failure) returned -1 with the new status already set and the previous body still in
  place. They now add the header first: on -1 the status, the headers and the body are exactly as
  before the call. Success is unchanged. `http_response.h` states this contract.

- **`kl_http_response_body_copy`: on -1 the response is unchanged, and `data` may point into the
  response's current body.** A call that returns -1 (the allocation fails, NULL `data` with a
  length, or a released response or one whose stream has begun) leaves the body, length, body mode
  and the response's owned body as they were, and a later send transmits that body. `data` may
  point into the response's current body, including the response's owned body set by `body_copy`
  or `kl_http_response_body_compress`. A replacement briefly holds the response's owned body and
  the new copy together, so under a bounded allocator a large replacement can return -1 and keep
  the previous body. `http_response.h` states this contract.
  Released on the 3.6 line in 3.6.5 as a security fix, GHSA-569v-2vrc-5xx2, which describes the
  use-after-free this contract closes (see [3.6.5] below).

- **The legacy stream writer refuses invalid input as the bounded writer does (HTTP/1.x and
  HTTP/2).** The writer `kl_http_response_begin_stream` returns, and the scatter-gather form SSE
  uses internally, did not check for NULL data with a length (a NULL base with a length): the
  write reached the socket, the outbound buffer or the HTTP/2 stream's buffer with a NULL source.
  They now check the same arguments as `kl_http_response_stream_try_write[v]`, in the same order,
  through one shared check: on an open stream an invalid write returns -1 and fails the stream
  (sticky; HTTP/1.x ends the connection with no terminating chunk, HTTP/2 resets the stream once
  and fires its close notification once with `completed` 0). The argument checks now come before
  the HEAD shortcut, as in the bounded writer: an invalid write on a HEAD response, which was
  taken as a no-op (0), now returns -1 and fails the stream (HTTP/1.x then closes the connection
  instead of keeping it; HTTP/2 does not reset a HEAD stream). NULL data with no length remains a
  valid empty write (0), and with no open stream the writer still refuses (-1) and changes nothing.

- **The legacy compressed writer fails the stream on NULL data with a length, as the bounded one
  does (HTTP/1.x and HTTP/2).** `kl_http_compress_stream_write(cs, NULL, n)` with `n > 0` returned
  -1 and recorded nothing, so the response's stream stayed open and could still be ended cleanly
  around a body missing what the producer meant to write. It now fails the compressed stream and
  the response's stream while that is open, as `kl_http_compress_stream_try_write` does for the
  same input: the codec is not fed, HTTP/1.x ends the connection with no terminating chunk, HTTP/2
  resets the stream once and fires its close notification once with `completed` 0. The check
  comes before the HEAD shortcut, as in the bounded writer, so such a write fails a HEAD stream
  too (HTTP/1.x then closes the connection; HTTP/2 does not reset a HEAD stream). With the
  response's stream over (ended, reset or released) the call is still only refused (-1) and the
  response is left as it is. NULL data with no length remains a valid empty write. SSE is
  unchanged and now documented: `kl_http_sse_event` and `kl_http_sse_comment` refuse NULL data with
  a length (-1, nothing written) without failing the stream.

- **`kl_http_response_json` refuses NULL data with a length.** `kl_http_response_json(res, code,
  NULL, n)` with `n > 0` returned 0 after setting the status and adding the Content-Type header,
  while the body it was given was ignored and any body set before stayed in place. It now returns
  -1 before anything changes, as `kl_http_response_body_copy` and `kl_http_response_body_compress`
  already did for the same input. `kl_http_response_body_borrow`, which returns nothing, still
  leaves the response as it is for that input; this is now documented for every buffered body
  setter. NULL data with no length remains a valid empty body.

- **A compressed stream that fails, or cannot be used, fails the response's stream (HTTP/1.x and
  HTTP/2).** `kl_http_compress_stream_write` or `kl_http_compress_stream_end` whose codec fails,
  and `kl_http_compress_stream_end` on a compressed stream that failed earlier, now fail the
  response's stream as well, as a bounded compressed write's codec failure already did. So do the
  bounded calls on a codec without `flush_bound` (`kl_http_compress_stream_try_write` and
  `kl_http_compress_stream_try_end`, which never feed it; `_try_end` still releases the codec) and
  a bounded write with NULL data and a length, refused as invalid like
  `kl_http_response_stream_try_write`'s: every `ERROR` from a bounded compressed call is now one
  terminal error for the compressed stream and the response's stream alike. A producer that cannot
  rely on `flush_bound` checks `kl_http_compress_stream_bounded` before the first bounded call and
  uses the legacy writer instead. Before, only the compressed stream recorded these failures: the
  response stayed open and unended. On HTTP/2 the stream then had no reset and no close
  notification until the producer failed or aborted it, or the client or the connection ended it;
  on HTTP/1.x the response could still be ended cleanly (`kl_http_response_end_stream`), so the
  client could read a terminated body holding a truncated codec member on a connection kept alive.
  Now HTTP/2 resets the stream once (RST_STREAM INTERNAL_ERROR) and fires the close notification
  once with `completed` 0, both after the failing call returns, possibly in the same event;
  HTTP/1.x refuses every later write and end and ends the connection at the handover, or once its
  buffered output is handled when the handover already happened, with no terminating chunk, as
  for any failed stream. The failing call still returns -1 (or `ERROR`), writes nothing and runs
  no callback. A response whose stream is over (ended, reset or released) is still left as it is.
  - **HEAD:** on a HEAD response the legacy writer no longer feeds the codec, matching the bounded
    writer: a valid `kl_http_compress_stream_write` returns 0 and `kl_http_compress_stream_end`
    skips the codec's finish, releases the codec and ends the response. Nothing of the codec's
    output was ever sent on HEAD; a codec can no longer fail a HEAD stream, so a valid compressed
    HEAD response completes and its HTTP/1.x connection is kept alive. Argument checks still come
    first (`_write` with NULL data and a length fails the stream, as described above), and a
    bounded call on a codec without `flush_bound` fails a HEAD stream as any other. On HTTP/2 a
    HEAD stream is not reset.
  - The producer's obligations after the failure are documented in `<keel/http_compress.h>` and
    `docs/contracts/streaming.md`: write and end nothing more, release the codec; neither
    `kl_http_response_stream_fail` nor `kl_http_response_stream_abort` is needed.
    `kl_http_compress_stream_end` is valid only while the response is still the producer's (before
    the HTTP/2 close notification, before the HTTP/1.x connection released it); afterwards
    `kl_http_compress_stream_release` is the call.

- **HTTP/2: a streamed response that fails in the response layer resets its stream.** A failure
  the response layer records on a begun HTTP/2 stream (a write refused as invalid: a NULL base with
  a non-zero length, a negative or over-limit iovec count, a NULL iovec array; a bounded compressed
  stream whose codec fails, emits past its own bound or cannot stage its output after admission) now
  reaches the stream's sink, as `kl_http_response_stream_fail` and a write the sink could not buffer
  already did: the stream is reset (RST_STREAM INTERNAL_ERROR) and the close notification
  (`kl_http_response_stream_on_close`) fires once with `completed` 0, both after the failing call
  returns, possibly in the same event. Before, the reset depended on the session asking the stream
  for more body: a stream that had sent everything it was given and was waiting for more (deferred)
  stayed open, with no reset and no close notification, until the client or the connection ended it.
  The failing call itself is unchanged (it answers as before, runs no callback and sends nothing), a
  stream already failed is not reset again, a HEAD stream is not reset, and the connection's other
  streams are unaffected. A failed stream the session pulls before Keel's own reset is submitted
  (the session then resets it itself) is reset once, by the session, and Keel submits none: a
  duplicate RST_STREAM window found by code review; not reproduced. HTTP/1.x is unchanged: there
  the failure still sets only the response's failed state.

- **OpenSSL-family adapter: a returned `KlPeerCert.der` keeps its address and bytes until the
  session's `reset()` or `destroy()`.** Upgrade: applications using the OpenSSL, LibreSSL or
  BoringSSL adapter must rebuild that adapter (`libkeel_openssl.a` or equivalent) from the fixed
  source; replacing `libkeel.a` alone leaves the old adapter compiled in. Contract
  (`include/keel/tls.h`, `KlPeerCert` and `peer_cert`): on success, `der` points to backend-owned
  bytes whose address and contents remain valid and unchanged until the next `reset()` or
  `destroy()` on the session, including across later `peer_cert()` calls; if the peer certificate
  has changed since an earlier successful call in the session, `peer_cert()` returns -1, and so does
  `kl_http_request_peer_cert` (whose `der` stays valid until the request completes). Behaviour:
  `peer_cert()` in `integrations/tls/openssl` (shared by the OpenSSL, LibreSSL and BoringSSL builds)
  serialized the certificate into the session's buffer on every call, so a call after a TLS 1.2
  renegotiation that changed the peer certificate could move or rewrite a DER an earlier call had
  returned. The DER is now filled once per handshake: a repeat call returns the same buffer, and a
  call after the peer certificate changed returns -1. This -1 is the one behaviour change; without a
  renegotiation that changes the certificate, results are as before. Renegotiation defaults are
  unchanged. The mbedTLS adapter (which leaves renegotiation off) is not affected.
  Released on the 3.6 line in 3.6.4 as a security fix, GHSA-p54g-x73v-75h3 (see [3.6.4] below).

- **A response used after `kl_http_response_free` refuses every write.** A response whose header
  buffer was released (`kl_http_response_free`, which is what a server connection's response meets
  once its connection is released, so a response pointer kept past its request) now refuses the
  head and body setters and the sends: `kl_http_response_header`, `_json`, `_error`, `_status`,
  `_body_copy`, `_body_borrow`, `_file`, `_body_compress`, `_send`, `_enable_drain` and
  `_begin_stream` (and so SSE) return -1 or change nothing, and touch neither the allocator nor the
  wire. (`kl_http_response_stream_on_writable` still records its callback, which no released
  response ever fires and the next init or reset clears.) A refused `kl_http_response_file` leaves
  the descriptor with the caller. A header append
  there used to grow a zero capacity into a zero-size `realloc`, outside the allocator contract: on
  glibc it freed the header buffer and left it dangling (a double free later, and a crash at the
  first header write of the connection slot's next request), and on macOS it never returned. Such
  a misuse now fails cleanly. `kl_http_response_reset` on a released response allocates its header
  buffer again, so the response is usable afterwards; `kl_http_response_free` stays idempotent.

- **A response sent between two requests of a kept-alive connection no longer reaches the
  client.** Between requests a server connection's response stayed bound to the connection, so a
  `kl_http_response_send` through a response pointer kept past its request put a whole response on
  the idle connection, which the client then read as the
  answer to its next request. On readiness loops the response is now unbound from the connection
  when it is reset for the next request, and bound again when that request arrives: such a call
  returns -1 and writes nothing. Completion loops already refused it.

- **lwIP socket integration: a failed watcher-table grow keeps its sizes consistent.** When the
  poll table (`integrations/platform/lwip/event_lwip.c`) grew one array and could not grow the
  other, a failed attempt to shrink the first back left it larger than the table's recorded
  capacity, so a later resize or free passed the allocator the wrong size. Each array now records
  its own size and keeps a successful grow; a failed grow undoes nothing and the next one grows only
  the array still short. Registration that cannot grow still returns -1 and the loop stays usable.

- **A handler's own `Connection: close` now closes the connection.** A response whose
  application-set `Connection` header lists the `close` option (case-insensitive, anywhere in a
  comma-separated list, in any `Connection` field) is the connection's last on HTTP/1.x: buffered,
  file and streamed responses, HEAD included. Before, Keel served the next request on the same
  connection, and on a buffered or file response it also appended `Connection: keep-alive` beside
  the handler's field (two contradictory `Connection` fields). The decision is taken as the head is assembled, so a header added after
  the head went out changes nothing; the connection then ends through the usual drain and close. A
  `Connection` header without `close` is unchanged (`Connection: keep-alive` is still added beside
  it), and HTTP/2 is unchanged (connection-specific fields are not sent there). An HTTP/1.0 client that
  sends `Connection: keep-alive` while the handler sets close now gets the handler's close alone (no
  `Connection: keep-alive`) and the connection is not reused; other HTTP/1.0 requests were already
  not persistent and are unchanged.

- **kqueue: an answer resumed after the body read was re-registered no longer stalls.** When an
  op's `on_resume` called `kl_http_request_resume_body` after `kl_http_request_await_body` (a
  handler that paused the body read and suspended, with the body read alongside its head), the
  connection's descriptor was registered for reading while the suspension had it out of the loop,
  and the resume's own re-registration then asked for write readiness with a plain add. kqueue took
  that add in place without enabling the write filter the earlier registration had disabled, so an
  answer larger than the socket buffer stopped once the buffer was full (plaintext or TLS) and the
  connection ended by its timeout. The re-registration now sets exactly the requested interest.
  kqueue only (macOS, the BSDs); epoll, poll, Windows select() and the completion backends were not
  affected. Present in 3.6.1.
- **`on_complete` no longer runs while a request body is suspended or paused (behaviour change).**
  When the `on_data` that suspended the connection (`kl_async_suspend`) or paused the read
  (`kl_http_request_pause_body`) also carried the end of the body (a Content-Length body's last
  bytes, as when a small POST arrives with its head; or a chunked body's terminal chunk read with
  it), `on_complete` ran right after it: a suspended request then completed its body while suspended,
  and the answer `on_complete` selected was refused and never sent, and an application that ended
  its per-request state in `on_complete` saw the suspension still referring to it. Now
  `on_complete` is held and runs once, after any kept body bytes, when `on_resume` awaits the body
  (`kl_http_request_await_body`) or the read is resumed (`kl_http_request_resume_body`); a plain
  route's handler then runs after it. If the request is answered from `on_data` instead, its reader
  gets only `destroy`, as for any body ended by an early answer, and the connection is not reused
  (the answer says `Connection: close`).
  A client that leaves while the completion is held cancels a suspension (`on_cancel`, then the
  reader's `destroy`); a paused body's client is seen leaving as before: a reset on epoll and poll
  at once (`on_error`, then `destroy`); the end of input (a FIN), on every backend, and a reset on
  kqueue and the completion loops only by the read deadline (a 408, then only `destroy`). Readers that relied on `on_complete` arriving while paused must resume the
  read to get it. This holds for Keel's chunked decoding and the built-in
  request parser; a custom `KlHttp1RequestParser` that calls `on_complete` itself is not affected.

- **A chunked request body read in one piece stops at the `on_data` that suspends, answers or
  pauses.** When several chunks of a body arrived in one read (with the head or later), every one of
  them reached `on_data`, and the terminal chunk `on_complete`, even after an earlier `on_data` had
  suspended the connection (`kl_async_suspend`), selected an answer (`kl_http_request_send_response`)
  or paused the read (`kl_http_request_pause_body`). A suspended request then completed its body while
  suspended and the answer `on_complete` selected was never sent; a paused one went on to the end of
  the read. Now nothing more reaches the reader from that point: the rest of the input is kept in
  order and fed first when `on_resume` awaits the body or the read is resumed, and decoding goes on
  where it stopped (a body error past that point is found then, with the one `on_error`). While a
  read is paused, input still received (the rest of a TLS record, a receive already posted on a
  completion loop) is kept for the resume as well, instead of reaching `on_data`. As a consequence, a
  reader that pauses in the `on_data` of a chunked body's last chunk gets `on_complete` once it
  resumes the read, not while the read is paused. The kept input is fed by the server loop after
  the resume (see "Execution order" under Changed: `kl_http_request_resume_body` never runs the
  reader's callbacks inside the call). Same on readiness and completion loops, plain and TLS; the
  public chunked decoder is unchanged.

- **A resume that asks for a refused body and builds no answer gets the refusal's status.** When a
  request's body is refused as it is read while the request is suspended (or its `on_error`
  suspends it), and the resume's `kl_http_request_await_body` is refused for that reason (-1) while
  the resume leaves the response as initialised, the request is answered with the status the server
  sends where no suspension is involved: 413, or 500 when the copy of the request head could not be
  allocated, and the connection is not kept alive. Before, such a resume sent `200 OK` with an empty
  body. A resume that does not ask for the body is sent as before, including one that only selects
  a status (a bare 200 stays 200); a response with a status other than 200, a header or a body
  always stands. (A resume that both asks for the body and selects only a bare 200 gets the
  refusal's status.)
- **The innermost frame decides whose request may be advanced or suspended.** `kl_async_suspend`,
  `kl_http_request_send_response` and `kl_http_request_await_body` needed a frame of the connection
  somewhere on the stack. A frame of another connection entered on top of it (a handler that
  completes another connection's op inline runs that op's `on_resume` inside itself) therefore
  still counted, and a connection pointer kept past its request, naming the slot that handler's
  connection now uses, could be suspended or answered from that `on_resume`. Now the innermost
  frame on the stack must drive the connection; such calls return -1 and change nothing. This narrows
  the request writers too: `kl_http_request_send_response` and `kl_http_request_await_body` called
  from another connection's frame running on top of this connection's frame now return -1 where they
  were accepted before. An `on_resume` still suspends or answers its own connection, and
  `kl_http_server_free`'s cancel pass keeps its exception. The innermost frame is the calling
  thread's (see Breaking).
- **`kl_async_suspend` is refused (-1, nothing changed) outside a frame that drives the connection**,
  the same authority the request writers need (`async.h`, "Three authorities"), not only when the
  connection is in a state that handles a request. Accepted: the connection's handler, a body reader's `on_data` on a streaming route, an op's
  `on_resume`, and a thread one of them hands its execution context to
  (`kl_http_server_exec_transfer_in` / `_out`). Refused: a timer, a watcher, a thread pool's
  `done_fn`, `on_deadline`, `on_cancel`, and a frame of another connection; to suspend from there,
  suspend in a frame of the connection instead. `kl_async_complete` / `kl_async_cancel` and
  `kl_http_request_pause_body` / `_resume_body` stay callable outside a frame. The one exception is
  `kl_http_server_free`, as `http_server.h` documents: an `on_cancel` it runs may still suspend another
  connection that is handling a request, and the same cancel pass cancels that suspension (and
  anything its own `on_cancel` suspends) exactly once. `KlHttpServer` gains an internal `freeing`
  field for this, appended: the struct's layout grows (ABI).
- **`kl_http_request_await_body` is also refused (-1, nothing changed) outside a frame that drives
  the request's connection**, as `kl_http_request_send_response` is: one rule now covers both request
  writers. Outside such a frame (a timer, a watcher, a thread pool's `done_fn`, `on_deadline`,
  `on_cancel`, another connection's handler or `on_resume`) no frame acted on the state it selected:
  it was ignored, or taken up by the connection's next event instead (an answer going out could
  stall).
  The handler, a body reader's callbacks, an op's `on_resume` and a thread they hand their execution
  context to are unaffected; `kl_async_complete` / `kl_async_cancel` and
  `kl_http_request_pause_body` / `_resume_body` stay callable outside a frame. `async.h` states the
  three authorities: advancing a request, ending an op, and using request storage.
- **`kl_http_request_await_body` is refused (-1, nothing changed) on a route that is not a streaming
  route**, and for a request no route matched: that body was read before the handler ran (with no
  route, discarded before the answer), so there is nothing to await, and the request is answered as it
  stands.
- **A connection carries another request only once the previous request's body has ended.** A request
  answered before all of its body was read (one suspended part way through its body and answered
  without awaiting the rest, for instance) now ends its connection after the answer, through the
  bounded post-response drain, as an early rejection does.
- **On a completion loop, a body read resumed inside a frame that drives the connection starts when
  that frame returns.** When `kl_http_request_resume_body` is called from the handler, a body
  reader's callback or an op's `on_resume`, the read starts once that frame has returned. Body
  callbacks never run nested inside such a frame, and body bytes kept across a suspension are fed to
  the reader in order.
- **`kl_http_request_send_response` is refused (-1, nothing changed) outside a frame that drives the
  connection** (a timer, a watcher, a thread-pool `done_fn` before its completion, another
  connection's frame). It selects the state such a frame acts on, so elsewhere it returned 0 and
  nothing sent the response. To answer later, suspend and complete the op.
- **A streaming route's body reader gets nothing after `on_complete` but its destroy.** When the reader
  of a `kl_http_server_route_streaming_async` or `_streaming` route completed its body without
  answering (the application answers later), the connection went on reading, and the reader could get
  a second `on_complete`, or `on_error` and the client an error answer. Nothing more is read now until
  the answer: a next request stays where it is and is then served, or, if it came in the read that
  ended the body, the answer says `Connection: close`. A request without a body whose streaming handler
  awaits one is treated the same. On a completion loop, input that arrives while a connection is
  suspended or sending is kept for its body or ends keep-alive, and a connection left sending with
  nothing that drives it is reclaimed at its deadline. The client's half-close no longer ends such a
  request (it is answered); a client that vanished is noticed at the answer, at the deadline, or from
  a hang-up report of epoll or poll (`kl_async_suspend` watches it, as before).
- **An HTTP/1.1 request body the client cuts short now ends its body reader with `on_error` on
  every loop.** When the client's end of input (FIN) or a reset cut a body short, the readiness
  loops (epoll, kqueue, poll, Windows select()) called the reader's `on_error` and then `destroy`;
  the completion loops (io_uring, IOCP, pollcomp) called only `destroy`. Now every loop delivers
  exactly one `on_error`, then exactly one `destroy`, and never `on_complete` (nothing but the
  `destroy` reaches the reader after its `on_error`), as `http_body_reader.h` documents. Over TLS,
  a failed read or the client's close_notify mid-body is the same on a completion loop as it
  already was on a readiness loop. A resume from inside that `on_error`
  (`kl_http_request_resume_body`) reads no more of the cut body.
  - Unchanged: a body cut by `read_timeout_ms` or `body_timeout_ms` is answered 408 and its reader
    gets only `destroy`, with no `on_error`, on every loop.

- **Closing an io_uring loop no longer lets the kernel use memory Keel has released.**
  `kl_event_ctx_free`, and so `kl_http_server_free`, closed the ring without cancelling its posted
  operations and then freed every operation's storage: send copies, sockaddr and msghdr storage, the
  registered send buffers. The server then freed the connection read buffers that posted receives
  write into. The kernel cancels poll-armed requests when the ring closes, but two gaps remained. A
  request already running on an io-wq worker (a splice always; a receive or send after an async-poll
  failure or many poll retries) is cancelled only later, asynchronously. And while anything else
  holds the ring (a child forked without exec, a dup, a passed descriptor), nothing is cancelled at
  all. With a forked holder, a client received megabytes of freed memory sent from a released send
  copy, and a posted receive wrote into a released buffer.
  - The close now cancels every outstanding request by its user_data and reaps until each has
    posted its final completion (one without `IORING_CQE_F_MORE`). The completions are recorded,
    never dispatched. Only then are the storage, the registered buffers (unregistered first) and the
    ring released.
  - It handles a cancel that loses the race to a normal completion, lost or failed cancels (posted
    again every 100 ms), a full or partially accepted submission queue, refused submissions and
    EINTR. Waits are 20 ms slices.
  - Retirement normally takes microseconds. If it is not complete after one second, the close keeps
    the memory the backend owns, and the ring, for the life of the process instead of freeing them.
    A posted stream receive targets the owner's buffer, which the backend cannot keep, so the close
    waits for it however long that takes.
  - An accept that beats its cancel has its descriptor closed.
  - Before cancelling, SQEs the kernel has not consumed yet become NOPs that keep their user_data.
    Their descriptors may have been closed and reused by unrelated connections since the op was
    posted, so submitting them would send or receive on the wrong connection. Such an op retires
    on the NOP's result, which is never read as its own: an accept that was neutered this way is
    not taken to have accepted descriptor 0, which would have closed the process's fd 0.
  - Successful cancels skip their CQE where the kernel supports it (5.17+). A CQE the kernel
    drops after an overflow (-EBADR) leaves its op unretired, so it is kept or, for a stream
    receive, waited for. After a drop every later drain fails, so the server's accept shutdown
    never waits for a lost accept completion.
  - A fork()ed child that frees a loop it inherited retires nothing: the ring's operations and
    completions are the parent's. The paths its teardown reaches check the owner pid and leave the
    shared ring alone: watch add, mod and del, cancels, the accept shutdown (which reports that it
    cannot force, so `kl_http_server_free` skips its accept reap), the drain and the close. The
    child closes its copy of the ring and frees its own memory. This was already broken on main:
    a child's `kl_http_server_free` cancelled the parent's accept and reaped its completion, so
    the parent's listener stalled. Running an inherited loop from a child is unsupported.
  - New `kl_event_ctx_teardown_begin(KlEventCtx *)` (`<keel/event_ctx.h>`): marks the start of a
    context's teardown, before any callback it runs. `kl_http_server_free` and `kl_event_ctx_free`
    call it first. On io_uring:
    - In the owning process, nothing queued is dropped: a request queued before the call (a
      server's last response) is still submitted by the next drain, as are requests posted after
      it. Teardown never flushes the queue on its own, except in the accept shutdown, which submits
      it only after neutering its queued accepts: a post or a watcher delete that finds
      the SQ full fails or is deferred instead. Before, such a flush (a watcher delete in
      `kl_event_ctx_free`) could submit a request against a descriptor closed and reused since it
      was queued. What is still queued when the loop closes is never submitted.
    - In a fork()ed child, the loop compares the process with its owner once and refuses every
      later submission (one load in the SQE path, no syscall), so a child's `on_cancel` that
      writes, sends a datagram or connects fails as an ordinary error. Before, such a post was
      written into the SQ slot the child shares with the parent and could run in the parent.
    - Other engines do nothing. Remaining gap: an embedder that frees its own objects in a child
      without calling it first.
  - Kept memory stays allocated from the context's `KlAllocator`, so an allocator torn down after
    the free defeats it. Each close that keeps memory keeps one ring descriptor plus that memory,
    with no limit across repeated closes.
  - A send that the kernel retries during that wait, after its peer has gone, raises SIGPIPE on the
    thread that submitted it. That can happen after a server has restored the disposition it ran
    under. When that thread is the closing thread (Keel's model), SIGPIPE is blocked there for the
    wait and the one raised is consumed. The disposition is never changed. A close on another
    thread is not covered.
  - The `kl_http_server_free` and `kl_event_ctx_free` docs now state the guarantee.
- **A request pointer kept past its request no longer hands one connection slot to two clients.**
  `kl_http_request_await_body` and `kl_http_request_send_response` wrote the connection state without
  checking it, and a released slot kept its request's connection pointer. Both calls are documented
  as harmless outside their handler and may run later (from a timer, say), so a kept pointer could
  move a released, free slot out of CLOSED. On readiness loops (both calls) and completion loops
  (`await_body`) the sweep then released the slot a second time: the free list closed into a cycle,
  `active_connections` went negative (which on UEFI also inflated the accept gate) and the next two
  clients were given the same slot. On a completion loop a stale `send_response` left the free slot
  SENDING instead: the sweep cancelled its invalid descriptor on every tick and a graceful drain
  counted it as active until `drain_timeout_ms`. A released request now names no connection
  (`kl_http_request_conn` returns NULL, so the request API refuses it and the peer accessors fail),
  and both state writers act only while the connection is handling a request (its handler, body
  or answer), not while it is suspended (see the next entry), closing, draining after its final answer, upgraded, or
  waiting for a head. `include/keel/http_request.h` now states when a request pointer stops being
  valid. A pointer kept until its slot serves a later request still names that request, which Keel
  cannot detect: do not keep a request pointer past its request.

- **A pending async suspension can no longer be ended, answered or bypassed behind its op.** While a
  suspension was pending, `kl_http_request_await_body` and `kl_http_request_send_response` (from a
  timer or a watcher, say) moved the suspended connection to reading the body or sending, with the
  op still pending, breaking `async.h`'s guarantees on every backend:
  - `await_body`: the idle sweep ended the suspension early (readiness answered 408, completion
    released the connection with no answer);
  - `send_response`: the response was lost (readiness) or silently replaced (completion);
  - `await_body` then `resume_body`: the body was read while pending and answered from the body
    reader, and the op was then cancelled, so `on_resume` never ran. On readiness the resume also
    replaced the connection's hang-up watch with READ interest.

  The pending op now owns the request's lifecycle: both state writers refuse a suspended connection
  (they return -1 and change nothing; see Breaking), and `kl_http_request_pause_body` / `resume_body` only record their flag there, with no
  I/O. `kl_async_complete` restores the handler state before `on_resume`, so awaiting the body or
  sending from `on_resume` (and building a response from a `done_fn` before completing) work as
  before. Code that called either writer while its own op was pending must move the call into
  `on_resume`. `async.h` and `http_request.h` document the restriction.
- **On IOCP, one cancel now ends a send that was between two of its parts.** A send longer than one
  WSASend (or one TransmitFile chunk) is re-posted by the backend from each part-way completion.
  Cancelling a connection's I/O (an idle timeout, or a release while ops are posted) issued only
  `CancelIoEx`: when a part-way success was already queued, not yet drained, there was nothing to
  abort, the drain re-posted the rest, and no cancel reached that new send. The connection is
  cancelled once, so with a client that had stopped reading its slot was never returned to the pool.
  The cancel now also marks each send op posted on the socket, and the drain ends a marked send that
  is not complete as a failed write instead of re-posting it.

- **On io_uring, a cancelled operation that was never submitted no longer runs on a reused
  descriptor.** The completion cancel and the datagram cancel queued an `ASYNC_CANCEL` behind the op's
  own request, and both were submitted only at the next drain. A caller that closed the descriptor
  as soon as the cancel returned (the async HTTP client does, when it drops a connect attempt or is
  freed while connecting) left that request queued, so the drain, or during `kl_http_server_free`
  the accept shutdown's flush, ran it against whatever socket had taken the number since: a client
  freed in the same tick it started connected an unrelated socket to its target, and a datagram send
  or receive cancelled through the backend and closed at once sent from, or read the waiting
  datagram of, an unrelated socket (200 of 200 runs each; `KlDatagram` itself closes only after the
  cancelled op completes). A cancel now first turns the op's still-unconsumed request into a NOP
  that keeps its user_data, the way the loop close does; the op completes as cancelled, exactly as
  after a successful cancel, and the cancel queued behind it finds nothing. A request the kernel has
  already taken is cancelled as before. Server connections, the accept listener and datagrams close their
  descriptor only after the cancelled op completes, so they were not exposed; for them a cancelled
  request that was still queued now never runs instead of running once before its cancel.
  Released on the 3.6 line in 3.6.3 as a security fix, GHSA-6mw4-xvvh-c4gx, for the outbound connect
  (see [3.6.3] below).
- **A slow reader now gets the whole tail of a finished HTTP/2 session on a completion loop.** On
  io_uring, IOCP and pollcomp a session can be done while up to about 1 MiB of its last output
  (plus the send in flight) is still on the connection's output queue. The lingering half-close's
  time bound (`read_timeout_ms`) started when the session finished, so a client that read steadily
  but more slowly than that cut-off allowed lost the queued tail: the deadline cancelled the send,
  from the sweep or from the drain's own receive, and the client saw a clean FIN after a truncated
  answer, over TLS without close_notify. As documented, the bound now counts from when the output
  is out and the half-close done, and while the output is still queued a send that moved restarts
  it, wherever the deadline is checked. A client whose output stops moving is released the bound
  after its last movement (on IOCP, the last completed send of at most 256 KiB), plus up to about
  a second of sweep cadence; one that never reads, that long after the session finished. That
  holds also when the drain's own receive, not the sweep, finds the deadline passed (a client that
  sends but does not read). A drain that ends otherwise with output still queued (a rejection's
  framing complete and a short receive, a rejection's byte budget exhausted, or, as before, the
  client's end of stream) closes once that output is out, posting no further receive meanwhile:
  client bytes sent in that time stay unread, and the final close can be a reset. A Linux client
  normally still returns what it had received; a Windows client may discard the tail (untested).
  For the rejection ends this replaces an immediate close that cut the tail itself. The sweep also
  no longer ends an HTTP/2 connection again while it is already being released (its posted ops
  cancelled). Readiness loops are unchanged: a session is done there only once the kernel took its
  output.
- **The async examples free their context only once both its owners are done.**
  `examples/thread_pool.c`, `examples/async_thread_pool.c` and `examples/async.c` freed the context in
  `on_cancel`. Under the default `suspended_hangup = CANCEL`, a client that disconnected early
  triggered that `on_cancel` while the worker or the detached thread still used the context: a
  use-after-free in `work_fn` or `kl_wakeup_signal`, then a double free in `done_fn`. At shutdown,
  `kl_thread_pool_free`'s `cancel_fn` also freed a queued item whose suspension was still pending,
  which `kl_http_server_free` then cancelled and freed again. Each context now has two halves:
  - the suspension, ended by `on_resume` or `on_cancel`;
  - the work, ended by `done_fn` or `cancel_fn`, or by the loop seeing the detached thread's signal.
  The context is freed when both have ended. `done_fn` writes only through `kl_async_conn`, and
  `cancel_fn` cancels a still-pending suspension first. A new sanitized smoke,
  `make smoke-examples-async`, disconnects early and shuts down with work queued. The examples take
  an optional port argument.
- **The lwIP socket provider's peek never blocks**: `MSG_PEEK | MSG_DONTWAIT`, as the default
  providers do. Its callers already ran on non-blocking sockets, so behaviour is unchanged there.
- **The OpenSSL TLS adapter builds against OpenSSL 4.** `integrations/tls/openssl` (and the
  LibreSSL/BoringSSL builds of the same source) failed to compile with `-Werror` against OpenSSL 4.x,
  whose certificate-name getters return const and which deprecates `ASN1_STRING_length` (4.1) and
  `SSL_set1_host` (4.0). The adapter now takes those values as const, reads string lengths with
  `ASN1_STRING_get_length` on 4.1 and later, and sets the expected server name with
  `X509_VERIFY_PARAM_set1_host`, the call OpenSSL 4's replacement `SSL_set1_dnsname` makes.
  Hostname verification, SNI and the exposed peer-certificate fields are unchanged on every
  supported library (OpenSSL 1.1.1 to 4.x, LibreSSL, BoringSSL).
- **An HTTP/2 request that never ends no longer holds its connection.** A client that sent a
  request's HEADERS without END_STREAM and then went silent, sent PINGs, or dripped DATA kept its
  stream, its buffered body and the connection's slot for good: the sweep timed out only a
  connection with no stream open, and HTTP/2 had no body deadline (256 such sockets fill the default
  pool; at the defaults one connection could hold about 128 MiB of request bodies). Each stream's
  request now has the HTTP/1.1 body deadline: `body_timeout_ms` from its complete head to its
  END_STREAM, absolute. A request still arriving then is answered 408 on its own stream (reset with
  CANCEL if no answer can be built), and only then does its reader get its one `on_error`, with the
  request, the reader and the response still valid; its buffers are released after it. The stream's
  response is sealed before that call, so nothing the reader does there reaches the client:
  `kl_http_response_begin_stream`, its writes, `kl_http_response_end_stream` and
  `kl_http_response_send` return -1, and headers or a body set on it do not join the 408. The
  connection and its other streams are untouched, and a stream whose streamed response began is the
  application's. The sweep walks a connection's streams only once its oldest unfinished request is
  due.
- **PINGs alone no longer keep an idle HTTP/2 connection open.** The idle timeout counted any byte
  read or written as activity, so a connection with no stream open stayed open for as long as its
  client sent PINGs (or SETTINGS, or WINDOW_UPDATE), including after its requests timed out. A new
  optional session op, `KlHttp2ServerSession::stream_activity` (implemented by the nghttp2 adapter),
  reports request and response content that moved; with it, a connection with no stream open is
  idle once that has not moved for `read_timeout_ms` and it owes no output, and is ended as an idle
  connection is (its GOAWAY, then the lingering half-close with the drain's short bounds), also when
  output is held back by a window the client never opens. Output still owed (held by the session,
  or queued on a completion loop) keeps it open while the transport moves it (bytes the socket
  took, a partial write included; on a completion loop the engine's sends, never bytes merely
  added to KEEL's own queue), so a slow reader's download is not cut off; output that has not
  moved for `read_timeout_ms` (a client that stopped reading, with or without PINGs) no longer
  does, as it bounds an HTTP/1.1 response, so a reader whose TCP window stays shut longer than
  that is cut off on either protocol (before this change such a client held an HTTP/2 connection
  for good). A connection-level WINDOW_UPDATE that gives back credit for DATA sent (the client
  consuming a response) counts as activity once at least half of what is owed, 16 KiB, or the
  rest has come back, so credit returned a byte at a time buys nothing. A client that pre-opens a
  large connection window (Chrome's 15 MB, `nghttp -W30`) sends few connection-level updates, so
  the tail the kernel still holds for it once everything is handed over is bounded by
  `read_timeout_ms` alone. On IOCP a posted send completes only once Winsock has taken all of it,
  so there the window runs from the last completed send of at most 256 KiB: a reader slower than
  about 256 KiB per `read_timeout_ms` can be cut off on IOCP where Winsock `select()` keeps it (a
  40 KB/s or 120 KB/s reader of a 1.5 MB body at `read_timeout_ms` 1000 was cut on IOCP and served
  whole on `select()`, epoll and io_uring; 400 KB/s was served whole everywhere). How long a
  loopback socket stays full for a slow reader also depends on the platform's TCP: on macOS the
  40 KB/s reader was cut on kqueue too. A session without the op keeps the older rule.
- **An HTTP/2 header block trickled forever no longer holds its connection.** A client could start
  a request's header block (HEADERS without END_HEADERS) and send its CONTINUATION a byte at a time;
  on a connection with another stream held by the application (a streamed answer) nothing timed it
  out. `header_timeout_ms` now bounds every header block the session processes (a request's head,
  or its trailers) from its first frame: one not complete in time ends the connection, as a slow
  HTTP/1.1 head does: a GOAWAY, then the lingering half-close with the drain's short bounds
  (`reject_drain_max_bytes`, `reject_drain_timeout_ms`), as for an idle timeout. A 408 answered on
  another stream in the same pass is handed to the transport before it. A new optional session op,
  `KlHttp2ServerSession::receiving_headers` (implemented by the nghttp2 adapter), reports the block
  in progress; a session without it keeps the older behaviour. A header block nghttp2 reads but
  ignores (trailers on a stream it has already closed, a 408's for one, or the rest of a block it
  refused, when that block spans frames) is reported to no callback, so it is not bounded in time,
  and in size only by nghttp2 (upstream releases before 1.61.0 do not cap CONTINUATION frames;
  distributions such as Ubuntu 24.04, 1.59.0-1ubuntu0.4, carry the backport); it can stall only
  its own connection.
- **Pausing or resuming a request body after an early answer stalled the answer.** On a readiness
  loop (epoll, kqueue, poll, Windows select()), `kl_http_request_pause_body()` and
  `kl_http_request_resume_body()` rewrote the connection's interest in every state but a suspended
  one. Called once the handler had answered before the body ended (the documented flow: `on_data`
  pauses, the handler answers, a timer resumes), they dropped the WRITE interest the answer needed:
  a large answer stopped part way and was cut by the idle timeout. On a connection already draining
  to its end, a resume turned reading back on and dropped the WRITE a pending close_notify needed.
  Outside READING_BODY both calls now
  only set the flag, as the header says and as a completion loop already did; the flag still belongs
  to the request and is cleared for the next one.
- **`kl_http_response_body_compress()` on a begun stream.** It was the one body setter that did not
  refuse a response whose stream had begun: on HTTP/1.1 a second response head went out inside the
  chunked body of a kept-alive connection, and on HTTP/2 the stream never ended. It now returns -1
  and changes nothing, like the other body setters.
- **HTTP/2: a refused `begin_stream` garbled the fallback answer's headers.** The begin split the
  response's header block in place for the session; when the session refused the stream's HEADERS
  (no memory, say) the response stayed uncommitted, and the buffered answer the handler gave instead
  was sent with fields parsed from the split block (one field, `X-A: text/plain`, in place of three).
  The block is now restored once the session has copied the fields.
- **HTTP/2: an h2c upgrade on a failed session.** When stream 1's answer could not be flushed, the
  upgrade still parsed the bytes that came after the request on the failed session, running handlers
  for requests that could only be answered by the close. It now closes at once, and both that close
  and a session error on those bytes end the connection's streams in the same event (their producers
  hear of it then, not when a completion loop's queued output drains), as an HTTP/2 connection's
  other input already did.
- **32-bit builds: a file body of 4 GiB or more was announced and sent truncated.** The head's
  Content-Length and the bytes still to send were counted in `size_t`, so a file of 2^32 + N bytes
  went out as `Content-Length: N`. Such a response is now refused at its head: nothing is written,
  the send fails and the connection closes.
- **32-bit Linux: file bodies past 2 GiB.** The library was built without large-file support, so
  `off_t` was 32 bits on i386 and the file-response paths (sendfile, and the pread fallback TLS and
  providers without sendfile use) truncated their 64-bit offsets: from 2 GiB a file response failed
  part way (a body past 4 GiB is refused at its head on a 32-bit `size_t`, see above). Linux builds
  now define `_FILE_OFFSET_BITS=64` for every translation unit (library, vendored code, tests, the
  debug / coverage / fuzz builds, the lwIP integration), and the two POSIX offset translations
  refuse (`EOVERFLOW`) an offset their `off_t` cannot hold instead of wrapping it. That refusal is a
  backstop for an unsupported build that leaves `off_t` at 32 bits: it comes mid-body, after the
  head, so such a build cuts a 2-4 GiB file response short; the supported build never reaches it. No
  public header uses `off_t`, so a consumer's own `_FILE_OFFSET_BITS` does not affect Keel's ABI.
- **Keel builds for 32-bit x86 (i386) again.** A compile-time check held the opaque
  `KlHttpServer.unix_node` storage to `max_align_t`'s alignment, which on i386 glibc is 16 while the
  union's members (and everything stored in it) are 4-aligned, so the library failed to compile
  there. The storage now has to satisfy, and is checked against, the alignment the AF_UNIX
  node-cleanup state it holds actually needs (that of a 64-bit integer or a pointer), and a separate
  check pins the union's published alignment so `KlHttpServer`'s layout cannot move. No layout
  changes on any target: the union is unchanged.
- **Concurrent `kl_http_server_stop` calls.** Two stops that overlapped (a SIGTERM and a stop from
  another thread, say) could both see the server not yet draining and both enter the drain, each
  writing the 64-bit drain deadline while the run loop might be reading it: a data race, and on a
  32-bit target a torn read could end the drain at the wrong time. Exactly one call now enters the
  drain and writes its deadline; a call that overlaps that entry only wakes the loop, and a call made
  once the drain is established still stops the server at once, as documented.
- **A run that failed to start left its signal handlers behind.** With `install_signal_handlers`, a
  `kl_http_server_run` whose accept path could not start after the handlers were installed returned
  -1 with SIGTERM/SIGINT still routed to that server, so a later signal stopped a server the caller
  may already have freed. The handlers are now restored on that path too.
- **Windows: the console control handler no longer relies on undocumented behaviour to outlive its
  server.** The handler runs on a thread the system creates for each event. Windows does not document
  that unregistering it at the end of `kl_http_server_run` (or on a failed start) waits for a handler
  that is already running. The builds tested do wait, but without that a console event that arrived
  just before could call `kl_http_server_stop` on a server the caller had since freed. The restore
  now waits for such a handler itself. With two servers, an earlier server whose run returns first
  no longer cuts the later one off from console events (a later server's return still ends delivery
  to an earlier one, as only the last server to start receives them). Only Ctrl-C and Ctrl-Break leave the server time to drain:
  for a close, logoff or shutdown event Windows ends the process once the handler returns.
- **POSIX: a SIGTERM or SIGINT could stop a server its caller had freed.** A process-directed signal
  runs the handler on any thread that does not block it. A handler that had loaded the server just
  before `kl_http_server_run` restored the old dispositions and returned could then call
  `kl_http_server_stop` on a server the caller had freed: a write into freed memory, and a one-byte
  `write()` to a descriptor number that may have been reused. The restore now waits for such a
  handler to finish with the server. The handler takes no lock and never waits, so the change is
  async-signal-safe, and a signal that interrupts the restoring thread itself cannot deadlock it.
- **POSIX: two servers whose runs overlapped left SIGTERM and SIGINT routed to Keel for good.** The
  second server's install saved the first's Keel handler as the disposition to restore, so after both
  runs had returned those signals went to a handler with no server and the process ignored them.
  The first server to return also stopped the other from receiving signals. The dispositions in place
  before the first install are now saved once and put back when the server receiving signals (the
  last to install) returns; an earlier server's return changes nothing.
- **Destroying a resolver cache with lookups in flight.** The cache's destroy freed the cache but left
  each outstanding lookup registered with the borrowed inner resolver. If that resolver answered one
  later (it may be shared, or simply outlive the cache), the answer was written into the freed cache;
  in the documented order (the cache, then the inner resolver) each such lookup leaked instead.
  Destroy now cancels every outstanding lookup with the inner resolver and frees it: its `done_fn` is
  never called, as after `cancel()`. Destroying the cache from inside one of its `done_fn` callbacks
  is also handled (the cache is freed once the callback returns). The inner resolver must still be
  alive when the cache is destroyed (destroying it first, shared or not, is undefined behavior), and
  any handle a caller still holds becomes invalid at destroy. `resolver.h` now states what every
  `KlResolver` implementation's `cancel()` must guarantee (no later `done_fn`) and the destroy
  behaviour of the in-tree resolvers.
- **miniz codec: no pointer arithmetic on NULL when draining.** The streaming gzip decoder is called
  with no input (`data == NULL`, length 0) to drain output a stopped feed left behind and for the
  final flush. It advanced that NULL pointer by zero and handed it to `tinfl_decompress`, which C
  leaves undefined (clang's UBSan aborts on it). It now starts from an empty buffer instead. The
  miniz regression tests in CI are built with clang so its sanitizer checks this.
- **HTTP/2: a `content-length` one past `SIZE_MAX` no longer reads as a small number.** The overflow
  guard checked the running value against `SIZE_MAX / 10`, which still let the last `* 10 + digit`
  wrap: `18446744073709551616` (on 64-bit; `4294967296` on 32-bit) was taken as 0 and the stream as
  having no body. Such a value is now rejected like any other malformed `content-length`. nghttp2
  still checks the DATA received against the header, so framing was not affected; the request's
  `content_length` and the body reader chosen for it were.
- **OpenSSL / BoringSSL / LibreSSL and mbedTLS adapters: a socket provider's `io_status` decides
  would-block.** On a readiness loop the adapters' socket BIOs judged a failed send or receive by
  `errno`, which a provider without a hosted errno (the socket provider contract lets it report
  through `KlSocketOps.io_status` alone) does not set: a transient would-block failed the TLS session.
  They now classify the failure with the provider, as the rest of Keel does: would-block waits for
  readiness, an interrupted call is retried at once (up to 16 times; a provider still interrupted
  after that fails the call rather than waiting for a readiness edge that need not come), anything
  else fails. An interrupted call was fatal at once before, though the built-in providers retry EINTR
  themselves. Unchanged for the built-in POSIX
  and Winsock providers and for lwIP.
- **UEFI EFI_TCP4 provider: a failure on a dead connection is reported as a failure.** The
  provider's `io_status` reports the status its last call published, and a send or receive on a
  connection that was gone (closed, marked dead, quarantined by a pump timeout) or made after
  ExitBootServices published nothing: it read as whatever the previous call left, often a
  would-block, so a caller classifying by `io_status` (the TLS adapters now do) re-armed a dead
  connection until a deadline. Every failure now publishes a fatal status, and a latched receive
  error is never published as retryable.
- **lwIP raw provider:** every failing socket op now sets `errno` (send, receive, local address and
  bind: EIO or EINVAL; shutdown: ENOTSUP); they left `errno` as the previous call set it, which could
  read as a would-block. `recv_peek` is now a real non-consuming peek on a client connection
  (queued bytes, 0 once the peer closed, would-block while it is open and idle), so the pooled
  client's test-on-borrow reuses an idle connection and drops one the server closed; it was a stub
  whose answer depended on a stale `errno`. On a server-accepted connection it fails (EIO). The EFI_TCP4 provider's local-address call likewise
  publishes its own failure for a bad argument.
- **HTTP/2: a graceful drain no longer resets away the end of responses it reports as complete.**
  Once a session was done (the drain's GOAWAY out and no stream left, or a client's GOAWAY, or a
  protocol-error GOAWAY), the connection was closed at once. HTTP/2 clients send frames while they
  receive (PING, WINDOW_UPDATE, SETTINGS acknowledgements), so the close was usually over unread
  input, which makes it a TCP reset: the tail still in the server's send queue was discarded and the
  client's receive failed, while `kl_http_response_stream_on_close` had reported `completed` 1.
  Seen on every backend. A done session now ends as an HTTP/1.1 connection does after a rejected
  request: once its output is out it sends close_notify (TLS) and half-closes, then reads and
  discards what the client still sends until the client's FIN, past `max(reject_drain_max_bytes,
  max_body_size)` only the hang-up, or `read_timeout_ms`; `reject_drain_disable` turns this off. A
  client that never closes holds the slot (and a draining server) for up to `read_timeout_ms`, or
  the drain deadline, whichever comes first. On a completion loop, a client's close_notify during
  that linger (or after a rejected request's answer) no longer cancels output still queued for it
  (the end of the answer, the server's own close_notify): it closes once that output is out, as for
  the client's FIN.
- **HTTP/2: the idle timeout's close is graceful too.** An idle connection the sweep timed out got
  its GOAWAY and was closed at once, so a client frame crossing the GOAWAY reset it away. It now
  ends through the same linger, with the drain's short bounds (`reject_drain_max_bytes`,
  `reject_drain_timeout_ms`): it only has to deliver the GOAWAY, so a client that timed out gets no
  second `read_timeout_ms`.
- **TLS: a drain's close_notify reaches the client.** After a rejected request (a 413, 431, 408),
  HTTP/1.1 half-closed the connection before the TLS shutdown, so close_notify was written to a shut
  socket and the client saw its answer end in a truncation. Every drain, HTTP/1.1 and HTTP/2 alike,
  now sends close_notify after the last record and only then half-closes; on a readiness loop a
  full send buffer delays the half-close until close_notify is out (bounded by the drain's
  deadline). It is not sent a second time at release. An engine that refuses the alert on 8
  writable events in a row is given up on (the FIN goes without it). On a completion loop, a client
  that ends its TLS session (close_notify) now gets the server's close_notify after everything
  already queued for it: an HTTP/1.1 connection was closed without one, and an HTTP/2 connection
  was closed at once, cancelling output still queued.
- **HTTP/2 on readiness loops: a session done outside its connection's events closed a second
  late.** A session that finished in the drain's GOAWAY flush or the settle pass was left until the
  next wait timed out (about one second), so every drain of a server with an HTTP/2 connection took
  that much longer. Completion loops already ended it at once; readiness loops now do too.
- **`kl_http_server_free` ran the WebSocket and HTTP/2 close callbacks after it had freed its event
  loop.** A WebSocket's `on_close` (1006) and an open HTTP/2 stream's close notification
  (`completed` 0) fired from the connection teardown, which came after the event context was freed,
  so a callback that cancelled its timer found no timer heap, one that armed a timer allocated a
  heap nothing freed again, and one that added a watcher or suspended a connection touched a closed
  loop. They now run before the event context is freed, after the listener has stopped accepting
  and the suspended ops have been cancelled, as `on_cancel` already did. A timer or watcher armed
  there is released by the free without being delivered, a suspension started there is refused,
  and a write to another connection is refused on a completion loop (every connection is closing)
  and best effort on readiness. The teardown order and what these callbacks may do are documented
  on `kl_http_server_free`.

### Documentation

- **`kl_http_response_send`: one output, also on a readiness loop.** `<keel/http_response.h>` now
  states, next to "exactly one output driver", that after a direct send that returned 0 the server
  sends nothing more of that response (after one that returned 1, only the rest), and that a HEAD
  response carries no body however often it is sent. No behaviour change.
  Released on the 3.6 line in 3.6.7 (see [3.6.7] below).
- **Who may use a response or request outside a driving frame, and when, is stated per authority.**
  `docs/contracts/streaming.md` ("Lifetime") separates the storage's lifetime (an outer bound: slot
  memory is reused in place), the access authority the caller holds and each call's eligibility.
  The out-of-frame authorities are: a suspension's token for a suspended HTTP/1.x request (the
  connection from `kl_async_conn(token)`, fetched again for each access and never kept); an HTTP/2
  stream's producer over its begun response, until the stream's close notification; an HTTP/1.x
  response's `on_drain` callback, for its call only; and `kl_http_request_pause_body` /
  `_resume_body` through a kept request pointer, at the latest until the body reader's `destroy`.
  There is no other: an HTTP/1.x request that is not suspended (one parked with
  `kl_http_request_await_body` included) and an HTTP/2 stream's request, or its response unless
  begun as a stream, are used only in a frame. `<keel/async.h>` ("Three authorities"),
  `<keel/http_response.h>` and `CLAUDE.md` say the same; "Producing later: suspend" shows a
  timer-driven producer that keeps the token, not the response. No behaviour changes.
- **The `kl_event_ctx_free` contract no longer promises that an IOCP loop frees everything it
  allocated.** The behaviour is unchanged; `<keel/event_ctx.h>` now states it. The close frees an
  operation only after dequeuing its completion. Once nothing has been dequeued for about 2 s (or
  the port fails) and every outstanding operation is a watch probe (normally one posted on a handle
  value reused after a close without `kl_watcher_del`), it stops waiting and deliberately retains
  those probes' operation records for the life of the process, because the kernel or another loop's
  port may still touch them (no caller memory is involved). Any dequeue, another loop's packet
  included, restarts the 2 s budget. Any other outstanding operation is waited for without a time
  limit, so a completion that never arrives (or a failed port, while one is outstanding) keeps the
  free from returning. A retained record is never dereferenced: another loop's drain reads only its
  owner tag. The TLA+ model
  `verification/tla/completion_retire/` covers both (its finding F1): `MC_Limit_IOCP_ProbeRetained`
  and `MC_Witness_ProbeLeaked` show the retention, `MC_Live_IOCP_Probe` that the close returns once
  foreign packets stop (`CloseEndsK14`), and `MC_Limit_IOCP_NoPacket` and
  `MC_Limit_IocpForeignTraffic` the two waits that never end. The model does not represent the
  port-failure exit.
- **The allocator `realloc` contract is stated in full** in "Obligations of every allocator"
  (`<keel/allocator.h>`) and on `kl_realloc`. It binds every allocator, custom ones included. For a
  live block of `old_size` bytes and a `new_size` greater than zero:
  - on success: at least `new_size` usable bytes, aligned to `KL_ALLOC_ALIGNMENT`; the first
    `min(old_size, new_size)` bytes preserved, bytes past `old_size` indeterminate; the original
    allocation has ended even when the returned pointer equals the old one; the result belongs to the
    same allocator (the same ops and ctx, so a by-value copy of the `KlAllocator` counts) and is
    released with `new_size`;
  - on failure: `NULL`, with the original unchanged (contents, size, alignment), still owned by the
    caller and released as before with `old_size`.

  A `NULL` pointer with `old_size` 0 requests a new block, with the success and failure of
  `malloc(ctx, new_size)`. A zero `new_size` stays outside the contract. No ABI change and no new
  run-time check: the production allocators (the default one and the UEFI pool allocator) and every
  `kl_realloc` call site already conformed.
  `test_allocator` now carries a reusable contract checker (`tests/allocator_contract.h`) and runs
  the default allocator through it, directly and under failure-injecting and size-tracking wrappers;
  the UEFI pool allocator runs through the same checker in its mock-EFI harness.

## [3.6.8]

Patch release. Upgrade: rebuild against 3.6.8 (`libkeel.a`, the public headers and, if you build
them, the TLS adapters under `integrations/tls/`). No public type, signature or layout change:
ABI-compatible with 3.6.0-3.6.7. No migration is needed. 2.x has been end-of-life since 2026-12-11
and receives no fix; 2.x users should upgrade to 3.6.8.

### Fixed

- **Preserve terminal failure after TLS response write errors.** Failed TLS response transmissions
  can no longer resume or permit connection reuse. TLS providers consistently reject further writes
  after terminal errors, and connection cleanup avoids further TLS protocol I/O on failed sessions.
  The same applies to a plaintext file body, whether sent with sendfile or through a socket provider
  without it: a send that fails part way, or a file that ends before its declared size, fails the
  response, with its progress counting exactly what the transport accepted.

- **OpenSSL 3.0: a TLS 1.3 handshake no longer fails on a server connection reused after a clean
  close.** The OpenSSL adapter (`integrations/tls/openssl`, shared by the BoringSSL and LibreSSL
  builds) reset a connection slot's session with `SSL_clear`, which keeps the closed connection's
  TLS session when that connection ended with close_notify, as a connection release normally does. An
  OpenSSL 3.0 server older than 3.0.17 (Ubuntu 22.04 and 24.04, Debian 12, RHEL 9, among others)
  then treated the next TLS 1.3 ClientHello as resuming it and answered with a `pre_shared_key`
  extension the client had not offered, so the client aborted with "unsolicited extension": only
  the first TLS 1.3 connection on each slot succeeded. With LibreSSL, a slot whose previous
  connection was TLS 1.2 negotiated TLS 1.2 with the next client, or failed with a TLS 1.3-only
  client, and failed the next handshake when that connection had ended without close_notify.
  `reset()` now gives the next connection a fresh SSL object from the same context. A
  client session reset after a clean close no longer offers the previous connection's session to
  the next server; the expected server name set with `set_hostname()` still applies after
  `reset()`, as before. No public type, signature or layout change.

## [3.6.7]

Patch release. Upgrade: rebuild against 3.6.7 (`libkeel.a` and the public headers). No public type,
signature or layout change: ABI-compatible with 3.6.0-3.6.6. No migration is needed. The macOS fix
below covers builds made with the native macOS toolchain only: a Cosmopolitan binary run on macOS
is not covered, and FreeBSD and the other `TCP_NOPUSH` systems are unchanged and not qualified.
2.x has been end-of-life since 2026-12-11 and receives no fix; 2.x users should upgrade to 3.6.7.

### Fixed

- A HEAD request answered with a file response that the handler had already sent with
  `kl_http_response_send` (readiness loops) no longer has the file's contents written after the
  response head. The connection carried bytes its client did not expect after a HEAD response.
  Responses sent only by the server, GET and other non-HEAD responses, and completion loops were not
  affected.
  No public type, signature or layout change.

- On macOS, the last bytes of a file response no longer wait in the server's send buffer. On a
  readiness loop (kqueue, poll), a file response sends its head, then its body with sendfile under
  the socket provider's cork, then uncorks. On macOS the cork was `TCP_NOPUSH`, and clearing it does
  not send what it held: when the client had acknowledged everything already sent, the body's last,
  sub-segment part could wait for seconds (until the persist timer, the idle timeout or the close),
  on fresh and kept-alive connections alike. Present since 3.0.0. The built-in POSIX provider no longer
  corks on Apple (it reports the option unavailable, which callers already ignore). Linux
  (`TCP_CORK`, which sends on clear) and the completion backends (which never cork) were not
  affected and are unchanged. The exclusion is decided at compile time, so a Cosmopolitan binary run
  on macOS is not covered (Cosmopolitan maps `TCP_CORK` to `TCP_NOPUSH` on XNU). FreeBSD and the
  other `TCP_NOPUSH` systems are unchanged and not qualified.
  No public type, signature or layout change.

### Documentation

- **`kl_http_response_send`: one output, also on a readiness loop.** `http_response.h` now states
  that after a direct send that returned 0 the server sends nothing more of that response (after
  one that returned 1, only the rest), and that a HEAD response carries no body however often it is
  sent. No behaviour change.

## [3.6.6]

Patch release. Upgrade: rebuild against 3.6.6 (`libkeel.a` and the public headers; an application
that uses the lwIP raw integration also rebuilds its sources from 3.6.6). No public type, signature
or layout change: ABI-compatible with 3.6.0-3.6.5. 2.x has been end-of-life since 2026-12-11 and
receives no fix; 2.x users should upgrade to 3.6.6.

### Upgrade notes

#### File response bodies: replacement closes the owned descriptor

Replacing a file response body now closes its previously owned file descriptor immediately upon
successful replacement. Applications must not retain or close a descriptor after transferring
ownership to the response. A setter that fails or is ignored preserves the existing body and its
descriptor.

### Fixed (security)

- **lwIP raw integration: an outbound connection's handle could reach another connection**
  (GHSA-g626-jg25-xq3c). On the lwIP raw provider a client socket was its `tcp_pcb` pointer, and
  lwIP's error callback was keyed by the watcher the client registered at connect. Two
  consequences:
  - After the async client re-added its watcher (a pool hit, a body pause or resume), a peer reset
    found no connection: the request waited for its deadline, and its close then called
    `tcp_close` on the pcb lwIP had already freed. When the allocator reused the old watcher's
    address for another client's watcher, the reset instead marked that other, live connection
    dead: a spurious end of stream, and its pcb was never closed.
  - lwIP hands a freed pcb's address to the next `tcp_new`, so a dead client's close, abort or send acted
    on whichever connection came next.

  A TCP socket on the raw provider is now a slot handle (index plus generation) from creation, as
  accepted connections already were, and the error callback is keyed by that handle. A reset
  reaches its own connection whatever watcher it records, a watcher added after the reset still
  sees the end of stream, and a stale handle matches nothing. A listener's handle is released by
  `listen`; the relocated listen pcb is adopted as before. The slot is now taken at `socket()`
  rather than at connect, so `socket()` fails when the slot table is full, and a connect that fails
  locally leaves the socket's slot reserved until its close. Only applications built with the lwIP
  raw integration (`integrations/platform/lwip`, the raw API provider) that make outbound
  connections through it are affected; the lwIP BSD-socket integration and the other socket
  providers are not.
- **io_uring backend: an `http+unix://` request that timed out while connecting could connect a
  later request to its UNIX socket** (GHSA-7hxr-xwhx-pfhc). On the io_uring backend the async HTTP
  client starts the connect of an `http+unix://` request by queuing a connect submission that names
  the request's socket by its descriptor number; the kernel receives it at the event loop's next
  submit. A request that failed before that submit (in practice, its `timeout_ms` deadline expiring
  in the loop iteration that started it) closed its socket but left the queued connect in place.
  A UNIX stream socket created before that submit with the same descriptor number (for example a
  follow-up `http+unix://` request started from the failed request's `on_done`) was then connected
  to the failed request's UNIX socket: that request, headers and body included, went to the other
  service, and a plaintext request could accept that service's response as its own; depending on
  timing it failed with a connect error instead. A request that fails while its connect is still
  pending now withdraws that connect before it closes its socket and before `on_done` runs, as
  `kl_http_client_cancel` already did; the success, error and cancel paths release the request's
  connection through one shared step. Only io_uring builds (`BACKEND=iouring`, never the default)
  are affected; the readiness backends, IOCP, TCP requests, the WebSocket client and the HTTP/2
  client are not. On the lwIP raw provider, a request that fails in setup after its connect
  completed (no TLS session, a proxy request that cannot be built) now closes its connection
  abortively, as `kl_http_client_cancel` in that window already did.

### Fixed

- **A file body replaced by another body closes its descriptor.** `kl_http_response_file` hands the
  descriptor to the response, but a second `kl_http_response_file` on the same response overwrote
  it without closing it, so the first descriptor stayed open after the response was sent, reset
  and freed (HTTP/1.x and HTTP/2, every event backend); repeated per request, that exhausts the
  process's descriptors. Now a setter that replaces a file body with any other body (another file,
  `kl_http_response_body_borrow`, `_body_copy`, `_json`, `_error`, `kl_http_response_body_compress`)
  closes the replaced descriptor once, when it replaces the body. Before, those buffered setters kept it open
  until the response was reset or freed. Setting the descriptor the response already holds again
  keeps it open, and a setter that fails or is ignored closes nothing. Which setters a response accepts is
  unchanged. An application that closed the replaced descriptor itself (to work around the leak)
  must stop: the replacement now closes it, and a second close could close an unrelated descriptor
  that reused the number. `http_response.h` states the ownership rule (see "Upgrade notes" above).

## [3.6.5]

Patch release. Upgrade: rebuild against 3.6.5 (`libkeel.a` and the public headers). No public
type, signature or layout change: ABI-compatible with 3.6.0-3.6.4. 2.x has been end-of-life since
2026-12-11 and receives no fix; 2.x users should upgrade to 3.6.5.

### Fixed (security)

- **`kl_http_response_body_copy`: a use-after-free could send freed heap memory to the client or
  crash the server** (GHSA-569v-2vrc-5xx2). When the response already had an owned body (from an
  earlier `kl_http_response_body_copy` or a compressed `kl_http_response_body_compress`), the
  function released that body before taking the new copy. Two paths read the released memory:
  - the allocation of the new copy failed: the call returned -1 with the response still referring
    to the released body, which a later send (HTTP/1.x or HTTP/2) then read;
  - `data` pointed into the response's current owned body (for example `res->body + offset`): the
    copy itself read the released memory, with no allocation failure, and the call returned 0.
  Depending on the allocator and the size, the client received allocator metadata (including heap
  pointer bits), the remainder of the old body, or another allocation's contents, or the process
  crashed (for a large body with the default glibc allocator).
  It now takes the copy before it releases the owned body. `http_response.h` states the contract:
  on -1 the response is unchanged (body, length, body mode, owned body), and `data` may point into
  the response's current body. Applications are affected if they call `body_copy` on a response
  that already has an owned body and either let the response be sent after a -1, or pass a pointer
  into the response's current body.

## [3.6.4]

Patch release. Upgrade: applications that use the OpenSSL, LibreSSL or BoringSSL adapter
(`integrations/tls/openssl`) must rebuild that adapter (`libkeel_openssl.a` or equivalent) from the
fixed source; replacing `libkeel.a` alone is not enough, because the adapter is built separately and
the old one stays compiled into the application. No public type, signature or layout change:
ABI-compatible with 3.6.0-3.6.3. One behaviour change: `peer_cert()` (and
`kl_http_request_peer_cert`) returns -1 when the peer certificate has changed since an earlier
successful call in the same TLS session.

### Fixed (security)

- **OpenSSL-family adapter: a returned `KlPeerCert.der` keeps its address and bytes until the
  session's `reset()` or `destroy()`** (GHSA-p54g-x73v-75h3). `peer_cert()` in `integrations/tls/openssl`
  (shared by the OpenSSL, LibreSSL and BoringSSL builds) serialized the certificate into the session's
  buffer on every call, so a call after a TLS 1.2 renegotiation that changed the peer certificate
  could move or rewrite a DER an earlier call had returned. The DER is now filled once per handshake:
  a repeat call returns the same buffer, and a call after the peer certificate changed returns -1.
  `include/keel/tls.h` now states the contract: on success, `der` points to backend-owned bytes whose
  address and contents remain valid and unchanged until the next `reset()` or `destroy()` on the
  session, including across later `peer_cert()` calls; if the peer certificate has changed since an
  earlier successful call in the session, `peer_cert()` returns -1 (`kl_http_request_peer_cert`
  keeps its request-completion lifetime). Without a renegotiation that changes the certificate,
  results are as before; renegotiation defaults are unchanged. The mbedTLS adapter (which leaves
  renegotiation off) and the core library are not affected.

## [3.6.3]

Patch release. No public type, signature or layout change: ABI-compatible with 3.6.0, 3.6.1 and
3.6.2. No migration is needed.

### Fixed (security)

- **io_uring: a cancelled outbound connect is no longer issued on a reused descriptor**
  (GHSA-6mw4-xvvh-c4gx). On builds with the io_uring completion backend (`BACKEND=iouring`), a cancelled
  outbound connect whose request was still queued, not yet submitted to the kernel, could later be
  issued on a descriptor the application had reused for another socket after the cancel returned.
  A cancel now neuters the cancelled operation's queued request before it returns, so that request
  is never submitted; the operation still completes as cancelled. A request the kernel has
  already taken is cancelled as before. The other event backends are not affected.

## [3.6.2]

Patch release. No public type, signature or layout change: ABI-compatible with 3.6.0 and
3.6.1. One documented pattern is withdrawn for security reasons; see
`docs/migrations/3.6.1-to-3.6.2.md`.

### Changed (behaviour, security)

- **`kl_async_suspend` is accepted only when the innermost frame on the stack drives the connection,
  while it is handling a request.** The frame is the route handler, a body reader's callback for the
  request it is handling, an op's `on_resume`, or a thread one of them hands its execution to while it
  waits, the authority `kl_http_request_send_response` / `kl_http_request_await_body` need (they follow
  the same innermost-frame rule now). Anywhere else (a timer, a watcher, a thread pool's `done_fn`,
  `on_deadline`, `on_cancel`, a body reader's `destroy`, a frame of another connection of the same
  server, including an `on_resume` of another connection's op that runs on top of this connection's
  handler) the call returns -1 and changes nothing; a frame of another server's connection entered
  on top of one of this connection's frames is not detected (it takes a completion on another
  server's loop thread, which the threading rules of `docs/contracts/async_lifecycle.md` do not
  allow, and a connection pointer kept past its request). This **withdraws**
  the pattern 3.6.1's documentation of `kl_http_request_send_response` described for code outside a
  frame: suspending there and completing at once (a connection pointer kept past its request may name
  a slot that already serves another client). Instead, suspend in the handler (or the body callback
  that decides to answer later), keep the op, and complete or cancel it later from anywhere on the loop thread;
  mark the work's context dead in `on_cancel` (and the reader's `on_error` / `destroy`). With the
  default `suspended_hangup` (`CANCEL`) a client's FIN cancels a suspended request; use `RESET_ONLY`
  to keep answering half-closed clients. `kl_http_server_free` keeps its teardown exception: an
  `on_cancel` its cancel pass runs may suspend another connection of the server, and the same pass
  cancels that suspension once. (3.6.1 listed `kl_async_suspend` as outside its assurance, under
  Known limitations; it is now covered by the same frame rule as the request writers.)
- **`kl_http_request_send_response` and `kl_http_request_await_body` do nothing from another
  connection's frame running on top of this connection's frame.** 3.6.1 accepted them there (a frame
  of the connection was on the stack, even under another connection's); now the innermost frame must
  drive the request, as for `kl_async_suspend` (same server; a frame of another server's connection
  entered on top of one of this connection's frames is not detected (it takes a completion on
  another server's loop thread, which the threading rules of `docs/contracts/async_lifecycle.md` do
  not allow, and a connection pointer kept past its request)).
- **`kl_async_suspend` also refuses** (-1, nothing changed) a connection that is not handling a
  request (between requests, sending, draining, closed, or already suspended), a plain
  (non-streaming) route's body callbacks and post-body middleware and the body callbacks that run
  before any handler (the server answers those requests itself), pre-body middleware, an op still
  pending on the same server (an op pending on another server is not detected), and a connection
  that is not one of the server's own.

### Fixed

- **`on_complete` no longer runs while a request body is suspended or paused (behaviour change).**
  When the `on_data` that suspended the connection (`kl_async_suspend`) or paused the read
  (`kl_http_request_pause_body`) also carried the end of the body (a Content-Length body's last
  bytes, as when a small POST arrives with its head; or a chunked body's terminal chunk read with
  it), `on_complete` ran right after it: a suspended request then completed its body while suspended,
  and the answer `on_complete` selected was refused and never sent, and an application that ended
  its per-request state in `on_complete` saw the suspension still referring to it. Now
  `on_complete` is held and runs once, after any kept body bytes, when `on_resume` awaits the body
  (`kl_http_request_await_body`; it runs after `on_resume` returns) or the read is resumed
  (`kl_http_request_resume_body`); a plain route's handler then runs after it. If the request is
  answered from `on_data` instead, its reader gets only `destroy`, as for any body ended by an early
  answer, and the connection is not reused (the answer says `Connection: close`). A client that leaves
  while the completion is held cancels a suspension (`on_cancel`, then the reader's `destroy`); a
  paused body's client is seen leaving as before: a reset on epoll and poll at once (`on_error`, then
  `destroy`); the end of input (a FIN), on every backend, and a reset on kqueue and the completion
  loops only by the read deadline (a 408, then only `destroy`). Readers that relied on `on_complete`
  arriving while paused must resume the read to get it. This holds for Keel's chunked decoding and
  the built-in request parser; a custom `KlHttp1RequestParser` that calls `on_complete` itself is not
  affected. The new state lives only in the opaque connection: no public type or layout changes.

- **A chunked request body read in one piece stops at the `on_data` that suspends, answers or
  pauses.** When several chunks of a body arrived in one read (with the head or later), every one of
  them reached `on_data`, and the terminal chunk `on_complete`, even after an earlier `on_data` had
  suspended the connection (`kl_async_suspend`), selected an answer (`kl_http_request_send_response`)
  or paused the read (`kl_http_request_pause_body`). A suspended request then completed its body while
  suspended and the answer `on_complete` selected was never sent; a paused one went on to the end of
  the read. Now nothing more reaches the reader from that point: the rest of the input is kept in
  order and fed first when `on_resume` awaits the body or the read is resumed, and decoding goes on
  where it stopped. A body error past that point (malformed framing, a later `on_data` that refuses)
  is found then, with the one `on_error`, so a resume that awaits the body may meet it after
  `on_resume` returns and the request is answered 413 unless that `on_error` answers. While a read is
  paused, input still received (the rest of a TLS record, a receive already posted on a completion
  loop) is kept for the resume as well, instead of reaching `on_data`; a reader that pauses in the
  `on_data` of a chunked body's last chunk gets `on_complete` once it resumes the read.
  `kl_http_request_resume_body` called outside a frame of the connection (a timer, a watcher) feeds
  what was kept itself, so it may run the reader's callbacks, the answer's send and even the
  connection's release before it returns; inside an op's `on_resume`, before the resume has awaited
  the body, it no longer touches the event registration, which the resume itself sets. Same on
  readiness and completion loops, plain and TLS; the public chunked decoder is unchanged.

- **kqueue: an answer resumed after the body read was re-registered no longer stalls.** When an
  op's `on_resume` called `kl_http_request_resume_body` (or `kl_http_request_await_body` and then
  `kl_http_request_resume_body`), the connection's descriptor was registered for reading while the
  suspension had it out of the loop, and the resume's own re-registration then asked for write
  readiness with a plain add. kqueue took that add in place without enabling the write filter the
  earlier registration had disabled, so any answer larger than the socket buffer stopped once the
  buffer was full (plaintext or TLS) and the connection ended by its timeout. The re-registration
  now sets exactly the requested interest. kqueue only (macOS, the BSDs); epoll, poll, Windows
  select() and the completion backends were not affected. Present in 3.6.1.

- **A request body the server refuses while reading it ends its reader with exactly one `on_error`.**
  The body ends in an error when its chunked framing or its parse fails, when the reader's `on_data`
  returns -1, or when a 100 Continue cannot be written or the copy of the request head cannot be
  allocated. Body processing ends there: from then on, for that request,
  `kl_http_request_await_body` does nothing. Previously a resume that awaited the body (after a
  suspension made from that `on_error`, or one `on_data` made before the error) read it again, and
  the reader got a second `on_error`, or `on_data` and `on_complete` after its `on_error`, against the
  reader's "`on_complete` XOR `on_error`, then `destroy`" contract. The request itself can still be
  answered as before: from `on_data` before it returned -1, from `on_error` with
  `kl_http_request_send_response` where a handler is driving the request, or asynchronously after
  `kl_async_suspend` from `on_error` while the request is being handled. When the copy of the head
  fails on a `kl_http_server_route_streaming_async` route, no handler has run yet: a suspension from
  that `on_error` is refused (see Changed) and the server answers 500. No public API or ABI change.
- **A resume that asks for a refused body and builds no answer gets the refusal's status.** When a
  request's body is refused while the request is suspended (or `on_error` suspends it), and the
  resume's `kl_http_request_await_body` is refused for that reason while the resume leaves the
  response as it was initialised, the request is answered with the status the server sends where no
  suspension is involved: 413, or 500 when the copy of the request head could not be allocated, and
  the connection is not kept alive. Previously such a resume sent `200 OK` with an empty body. A resume
  that does not ask for the body is sent as before, including one that only selects a status (a bare
  200 stays 200); a response with a status other than 200, a header or a body always stands. (A
  resume that both asks for the body and selects only a bare 200 gets the refusal's status.)

## [3.6.1]

Patch release. No public API or ABI change: a drop-in replacement for 3.6.0.

### Fixed

- **A streaming request whose body is complete waits for its answer without reading.** On a
  `kl_http_server_route_streaming_async` or `_streaming` route whose reader got `on_complete` and whose
  application answers later, the reader gets nothing more but its destroy, and the connection reads
  no input until the answer is out. On a kept-alive connection the next request is then served; input
  read together with the body's end ends keep-alive (the answer says `Connection: close`). A streaming
  request that declares no body and whose handler awaits one waits the same way.
- On a completion loop, a request head is parsed only between requests; body bytes that arrive while
  a request is suspended are delivered to a resume that awaits the body.
- On a completion loop, a connection that times out with no operation posted releases its slot.
- **`kl_http_request_send_response` and `kl_http_request_await_body` take effect only from a frame
  that drives the request:** its handler, a body reader's callback, an op's `on_resume`, or a thread
  that frame handed its execution context to. Anywhere else (a timer, a watcher, a thread-pool
  `done_fn`, a request whose connection has moved on) the call does nothing, which is the "no useful
  effect" the 3.6 documentation stated. Signatures are unchanged.
- **`kl_http_request_await_body` does nothing on a route that is not a streaming route**, in any state
  and whether or not the request declares a body: that route's body was read before its handler ran,
  so the request is answered as it stands. This is the "no useful effect outside a streaming handler"
  the 3.6 documentation stated.
- **A connection carries another request only once the previous request's message has ended.** A
  request answered before all of its body was read (for instance one suspended part way through its
  body and answered without awaiting the rest) now ends its connection after the answer, through the
  bounded post-response drain, as an early rejection does.

### Changed

- **Waiting for that answer, a connection watches only what its loop reports unasked.** The client's
  half-close no longer ends such a request: it is answered. A client that vanished is noticed at the
  answer or at the deadline, and on epoll and poll also by their hang-up report; `kl_async_suspend`
  watches the hang-up as its policy says, as before. A request never answered nor suspended still ends
  at its deadline (`read_timeout_ms`, or `body_timeout_ms`) with a 408, on readiness and completion
  loops alike; a suspended one is bounded only by its op's own deadline and the hang-up policy, and one
  with no deadline has no bound while its client stays connected. Input
  still unread when the connection then ends (the 408, or an answer that says `Connection: close`) may
  make the operating system reset it, and the client may not receive that last answer.
- On a completion loop, `kl_http_request_resume_body` called from a body callback while the bytes read
  with the request head are delivered no longer posts a receive itself: the driver posts it after the
  delivery, as it already did for later reads.

### Known limitations

- **`kl_async_suspend` keeps its 3.6.0 contract and is outside this release's assurance.** The frame
  rule above covers the request writers only: `kl_async_suspend` is not restricted to a frame that
  drives the request, and a suspension made from anywhere else (a timer, a watcher, a thread-pool
  `done_fn`) is not covered by the guarantees of this release. Suspend a connection only from the
  handler, or a body reader's callback, of the request it suspends.
- After an early answer, a peer that resumes sending once the post-response drain has found nothing
  more to read may still have its connection reset, as documented in
  `docs/contracts/early_rejection_drain.md` ("a peer that resumes sending after an empty queue").

## [3.6.0]

Minor release that makes Keel's HTTP server usable as a streaming gateway. A streamed response, plain
or compressed, can now be written without blocking and without failing on a full stream: each write
is admitted whole or not at all against one bound over everything Keel holds for the response, a
refused write arms a writable notification, and a relay can therefore carry backpressure end to end,
pausing its upstream client while the downstream client is slow, with memory bounded by the stream
capacity rather than the body. Compressed streams flush every accepted write, so incremental output
such as server-sent events reaches the client at once. A graceful stop now stops listening and ends
keep-alive at once, so a fleet fails over during the drain. On Windows, the readiness backend is
Winsock `select()` instead of WSAPoll.

The release also carries the fixes of a pre-release audit. Protocol integrity: a response has one
output driver, and once its head is committed nothing is injected into it or appended after its
terminating chunk; a second begin, and on completion loops a direct send, are refused; pipelined and
over-sent requests close the connection instead of desynchronizing it. Resource exhaustion: a
request head has an absolute deadline (slowloris), multipart parsing is linear and caps part headers
by default, and `max_header_size` below 8 KiB is enforced. Completion ownership: on io_uring, IOCP
and pollcomp an `on_drain` producer meets the stream's bound, and a late-installed writable edge
fires. Event fairness: poll, Windows `select()` and pollcomp no longer starve ready registrations
past the first `max` of a wait. IOCP teardown: a watch whose socket was closed without
`kl_watcher_del`, or whose handle Windows reused, no longer hangs `kl_event_ctx_free` or reaches
another loop. Server and connection lifecycle: run-once-per-init is enforced, a stop issued before
the run is honoured, and a readiness event batched behind its connection's release is dropped
instead of releasing the connection twice. Peer credentials are reported only for UNIX-domain
sockets on the built-in provider.

The layering is unchanged: event backends move I/O, socket providers carry it, the generic drain and
`KlStream` provide bounded buffering and streaming semantics, HTTP adds admission, framing and
lifecycle on top, and a codec contributes only compression and its own output bound. The public API
grows by appended functions, fields, a macro and one optional codec op; see the upgrade notes.

### Upgrade notes

Every program must be recompiled, since several public structs and one vtable have grown. Most
need nothing more, but some code must change (a direct `kl_http_response_send` on a completion
loop, a stream written or ended without a begin, a server run twice), and some behavior and two
defaults change observably, each default with an option that restores the old behavior. The notes
are grouped by the kind of change; each says what to do where there is something to do.

**Source compatibility (code that must change):**

- **Completion loops: `kl_http_response_send` is refused while the server owns the response's
  transmission.** On io_uring, IOCP and pollcomp it returns -1 and writes nothing for a buffered,
  empty or file response (and a streamed one without an outbound buffer) of a server connection; the
  server sends the response itself once the handler returns. Building the response is enough on
  every loop: drop the call. Readiness loops are unchanged.
- **A server runs once per `kl_http_server_init`.** A second `kl_http_server_run` on the same
  instance now returns -1 at once: code that stopped a server and ran it again without
  `kl_http_server_free` + `kl_http_server_init` got a second listener (after a plain stop, leaking
  the first) or a re-adopted descriptor. This includes retrying `kl_http_server_run` after it failed
  to start (for example the port was in use): free and re-init the server to serve again.
- **The stream writer refuses a response with no open stream.** `kl_http_response_stream_write` (the
  writer `begin_stream` returns), SSE writes and `kl_http_compress_stream_write` return -1 and write
  nothing unless the stream was begun with `kl_http_response_begin_stream` (or SSE / compressed
  begin) and not yet ended. Code that drives a response by hand (setting `body_mode`, writing chunks
  without a begin) breaks: begin the stream.
- **`kl_http_response_end_stream` without `kl_http_response_begin_stream` now returns -1** and writes
  nothing (it wrote a bare terminating chunk and returned 0), as it does on a response that was reset
  or released.
- **A second begin is refused.** `kl_http_response_begin_stream`, `kl_http_sse_begin` and
  `kl_http_compress_stream_begin` return -1 and change nothing on a response that already began or
  ended a stream, or that its connection reset for the next request.
- **`kl_http_compress_stream_end` returns -1 after the response was ended directly** with
  `kl_http_response_end_stream`, and writes no codec finish (it releases the codec).
- **Do not change a committed response.** Once any byte of its head has been sent (by
  `kl_http_response_send` on a readiness loop, or by the server), a response's serialized layout is
  immutable: the status, header, body, file, JSON, error and body-compression setters must all come
  before that. They are not refused, but a change no longer matches what is on the wire and the
  resumed send corrupts it (`kl_http_response_send` in `<keel/http_response.h>`). Keel itself no
  longer alters a committed response (see Fixed).

**Binary compatibility (recompile):**

- **`KlHttpResponse`, `KlHttpServerConfig`, `KlHttpServer` and `KlEventCtx` have grown** (appended
  fields: the response's stream capacity and writable edge, `stream_capacity`,
  `header_timeout_ms`, the server's internal drain and run-once state, and the context's trailing
  internal `rearming` flag); recompile everything that declares, embeds or allocates them. A zeroed
  config keeps every default except the two tightened below.
- **`KlCompress` and `KlHttpCompressStream` have grown** (the optional `flush_bound` op; the stream's
  staging buffer). A custom codec needs no source change but must be recompiled: a codec object
  built against the 3.5 header is smaller than the 3.6 vtable. A codec without `flush_bound` keeps
  working with every existing compression API, and is refused (never fed) by the bounded compressed
  API; only the bundled miniz integration supplies it.

**Observable behavior changes and changed defaults:**

- **A graceful drain closes the listener at its start.** New connections are refused (or, with an
  adopted `listen_fd`, queue for the next instance) and keep-alive ends, so a load balancer fails
  over at once. After a drain, start a new server rather than running this one again (above).
- **Pipelined and over-sent requests close the connection.** A request read together with bytes of a
  further one, or a body longer than its framing, gets a response that says `Connection: close`, then
  the connection ends through the bounded post-response drain. Clients resend on a new connection.
- **A streamed response is finished by the connection, and an ended one keeps it alive.** A stream
  the handler (or a resumed async op) began and ended was closed directly once its buffer was empty;
  it now goes through the same completion as a buffered response: the connection is kept alive when
  the stream ended on an HTTP/1.1 request that permits persistence, or ends through the bounded
  drain. A streamed (chunked) response to an HTTP/1.0 request always closes the connection after it,
  whatever Connection header the client sent. A client that read to end-of-connection after a
  streamed response must use its framing or `Connection: close`.
- **Completion loops: a producer writing from `on_drain` after its op completed is delivered in
  full**, up to its end of stream; it used to be cut short.
- **The default Windows readiness backend is `select()`.** `BACKEND=winselect` selects it explicitly;
  `BACKEND=wsapoll` remains as an alias for it. WSAPoll itself is gone.
- **Windows readiness loops no longer advertise `KL_EVENT_CAP_HANGUP`.** `select()` reports a FIN
  only as readability, like data, so it cannot express a hang-up-only watch. A `KL_EVENT_HANGUP`
  registration is accepted and never reported; the HTTP server's suspended-connection hang-up
  detection uses its 1 s peek sweep there, as on IOCP (best effort: a FIN behind unread bytes is
  invisible to a peek). Linux, macOS and BSD loops are unchanged. This is a capability regression
  against 3.5.0's WSAPoll backend, accepted because WSAPoll could not keep write readiness across a
  peer's half-close.
- **`KlHttpServerConfig.stream_capacity` also sets the existing writer's outbound-buffer cap** (it
  was a fixed 1 MiB, which stays the default).
- **The capacity bound holds only for a response written exclusively through the bounded API.** The
  writer returned by `kl_http_response_begin_stream` keeps its fatal semantics (it fails at its
  outbound buffer's cap; on a completion loop the output queue does not count against it), and its
  writes count toward pending output without being refused. The same holds for
  `kl_http_compress_stream_write` beside `kl_http_compress_stream_try_write`; the bounded writes' own
  codec bound still accounts for what an earlier legacy compressed write left in the codec.
- **The legacy compressed writer does not flush.** `kl_http_compress_stream_write` lets the codec
  buffer, so small writes (server-sent events) can be held until the stream ends; the bounded
  `kl_http_compress_stream_try_write` flushes every write.
- **Memory of a bounded stream** is bounded by its capacity C, not by the body: on readiness loops
  about C plus headers and fixed TLS buffers, on completion loops about 5C + 64 KiB + min(256 KiB, C).
  A bounded compressed stream adds the codec's session (319,352 bytes for miniz) and one staging
  buffer of at most C. Exact terms are in `docs/contracts/streaming.md`, "Bounded streaming".
- **A `max_header_size` below 8192 now takes effect.** This is a bug fix toward the field's documented
  meaning, not a default change (the default stays 8192): a smaller configured value was silently
  8 KiB in practice and is now the limit it always said it was. Check that such a value really is
  the intended limit.
- **Two defaults are tightened to close resource-exhaustion defects**, under the compatibility
  contract's rule for such changes (`docs/contracts/compatibility.md`, "Correctness, security and
  default behavior"); each has a documented option restoring the old behavior:
  - **A request head must now arrive within `header_timeout_ms`** (default: `read_timeout_ms`, 30 s
    unless configured), counted from the accept for a connection's first request (TLS handshake
    included) and from the first bytes of each later keep-alive request. Before, only the gap
    between fragments was bounded, so a head dripped a byte at a time could hold a connection
    indefinitely (see Fixed). A client that needs longer is answered 408 (closed, mid-handshake);
    raise `header_timeout_ms` for it. A server with a short `read_timeout_ms` (say 1 s) now also
    bounds a whole handshake plus head to that, so set `header_timeout_ms` separately if they
    legitimately trickle in over a slow link. To keep the old behavior set `header_timeout_ms` to a
    negative value.
  - **`KlHttpMultipartConfig.max_headers_size = 0` is now 8 KiB, not unlimited**
    (`KL_HTTP_MP_DEFAULT_MAX_HEADERS_SIZE`, the HTTP server's own default header limit), and so is
    the multipart factory with a NULL config; an unterminated part header used to grow its buffer
    without bound (see Fixed). A part whose header block exceeds it fails with
    `KL_HTTP_MP_ERR_HEADERS_TOO_LARGE`. Real part headers (`Content-Disposition` with a filename,
    `Content-Type`) are well under 1 KiB. To keep the old behavior set `max_headers_size =
    SIZE_MAX`, which is no practical limit; any other non-zero value is a cap as before. The other
    multipart caps keep 0 = unlimited.

### Added

- **`KlHttpServerConfig.header_timeout_ms`**: an absolute deadline for a request's head (see
  Fixed). 0 = `read_timeout_ms`; a negative value disables it.
- **`KL_HTTP_MP_DEFAULT_MAX_HEADERS_SIZE`** (8192): the per-part header cap a zero
  `KlHttpMultipartConfig.max_headers_size` now selects.
- **`kl_http_server_draining()`** reports whether a graceful drain is in progress, from any thread,
  so an application no longer has to read the server's internal `draining` field.
- **Bounded response streaming: non-fatal, atomic writes and a writable edge.** A chunked response
  begun with `kl_http_response_begin_stream` can now be written with
  `kl_http_response_stream_try_writev` / `_try_write`, which return a `KlHttpStreamStatus` with
  KlStream's write semantics: `ACCEPTED` (the whole chunk taken), `WOULD_BLOCK` (nothing taken,
  retry later), `TOO_LARGE` (it can never fit), `CLOSED`, `ERROR`. A write is one framed chunk,
  admitted whole or not at all, against one bound over everything Keel holds for the response: its
  outbound buffer and, on a completion loop, the connection's output queue
  (`kl_http_response_stream_pending`, `kl_http_response_stream_capacity`; the capacity is
  `KlHttpServerConfig.stream_capacity`, 1 MiB by default, per response).
  `kl_http_response_stream_on_writable` installs the writable edge: armed by `WOULD_BLOCK`, fired at
  most once, from a progress point, when pending falls below the capacity, while the connection is
  suspended; a retry that still does not fit re-arms it. A relay can now pause its upstream on
  `WOULD_BLOCK` and resume it on the edge with memory bounded by the capacity, not the body
  (`docs/contracts/streaming.md`, "Bounded streaming"). The existing writer keeps its fatal
  semantics.
- **Bounded compressed streaming.** `kl_http_compress_stream_try_write` and
  `kl_http_compress_stream_try_end` give a compressed chunked response the same statuses, capacity
  and writable edge. A write is admitted against the codec's worst case for it before the codec is
  touched (a refused write changes nothing), then compressed and flushed whole, so each write
  reaches the client at once and decodes on arrival. It needs a codec that supplies the new optional
  `KlCompress.flush_bound` op, which also declares support for `KL_COMPRESS_FLUSH_SYNC`; the miniz
  integration does. Other codecs are refused (`kl_http_compress_stream_bounded` reports it) and
  everything else about compression is unchanged. `kl_http_compress_stream_release` abandons a
  stream without writing (from `on_cancel`). `KlCompress` and `KlHttpCompressStream` each gain
  trailing members: a custom codec needs no source change but must be recompiled, as for any
  appended member (`docs/contracts/compatibility.md`).

### Changed

- **A graceful drain is gateway-grade.** From the run loop's first tick after `kl_http_server_stop`
  (with `drain_timeout_ms`):
  - the server **stops listening**: the listen socket is closed and an owned AF_UNIX node removed,
    so a new connection is refused at connect instead of waiting in a backlog nobody accepts from,
    and a load balancer or fleet fails over at once. An adopted `listen_fd` is closed too, but the
    socket-activation manager keeps its own copy, so there new connections queue for the next
    instance. The autonomous lwIP raw and UEFI providers keep their listener until
    `kl_http_server_free` and close each new connection instead;
  - **keep-alive ends**: every HTTP/1.1 response begun during the drain says `Connection: close`
    (unless the handler set a Connection header itself), a response begun before it still closes
    its connection afterwards, and a keep-alive connection waiting for its next request (nothing
    of it received) is closed at once instead of holding the drain until its deadline. A
    connection that has not sent its first request yet may still send it;
  - the loop's wait is bounded by the remaining drain time, so `kl_http_server_run` returns at the
    deadline rather than up to a second later.

  In-flight requests, suspended ops and streamed responses still finish, and
  `kl_http_server_free` still cancels what remains. A server runs once per `kl_http_server_init`:
  after a drain its listener is gone.
- **The Windows readiness backend is Winsock `select()`, replacing WSAPoll.** After a peer
  half-close (FIN), WSAPoll reports `POLLHUP` on every call whatever interest is requested, so a
  WSAPoll wait could not block until a half-closed socket was writable again: a writer waiting for
  room (a streamed response to a client that called `shutdown(SD_SEND)` and still reads) either spun
  or stopped. `select()` keeps write readiness independent of the peer's direction (measured on
  Windows; `docs/architecture/windows_readiness_backend.md`). `src/event_winselect.c` replaces
  `src/event_wsapoll.c` as the default Windows readiness backend; `BACKEND=winselect`, and the old
  `BACKEND=wsapoll`, select it. Its descriptor sets grow with the registrations (no fixed
  `FD_SETSIZE` limit), and a socket closed without `kl_event_del` no longer stops the loop.

### Fixed

- **A client reset during a rejected request's streamed answer releases its connection once.** In
  the new rejection-after-answer path, a connection keeps sending its answer while it discards the
  rest of the body, with READ and WRITE both armed. kqueue reports those as two events of one batch,
  and when a reset made the first one close the connection, the second still reached its slot and
  released it again: the active count went negative and the slot was put on the free list twice
  (pointing at itself), so every later accept got the same connection state and concurrent clients
  overwrote each other. Remotely triggerable by any client on the macOS/BSD readiness loop. The
  readiness dispatch now records each connection event's release generation when the batch is
  captured and drops an event whose connection was released since, so a stale event acts neither on
  the released slot nor on a new connection accepted into it later in the same batch.
- **A file response whose head was cut off part way is not followed by a rejection.** Once any
  response head byte has been transmitted, nothing may be injected after it. A file response's head
  write that gave up on a full socket (`kl_http_response_send` returning -1) left part of the head on
  the wire while the response still counted as unsent, so a request-body rejection that followed
  wrote its 413 inside that head (two status lines). The response now counts as sent and failed: no
  rejection is written into it, nothing more of it is sent, and the connection closes.
- **A partly sent buffered answer keeps the layout its head began with.** Once any response header
  bytes have been transmitted, the serialized response layout must remain immutable. A handler that
  sent a buffered response directly (`kl_http_response_send` returning 1) on a readiness loop, on a
  request whose connection the server then decided to end (a body left unread or failed, a pipelined
  request, a short-circuit), had the `Connection: keep-alive` line removed from that response mid-send.
  The rest was resumed from the old offset in the new layout: with the body begun, the client got 24
  bytes short of the declared Content-Length and a corrupted body; with the head part way out
  (always so with TLS, whose first send writes one segment), the line vanished from a head already
  begun. Only the decision to reuse the connection changes now: the response goes out as it began,
  then the connection closes. File and streamed responses, whose heads go out whole, were not
  affected; nor were completion loops, which refuse that direct send.
- **A buffered or file-backed answer sent before its request body failed now arrives whole.** Once a
  response head has been committed, a subsequent request-body rejection must not inject another
  response or discard pending response output merely because the response is buffered, file-backed
  or streamed. On readiness loops (epoll, kqueue, poll, Windows select()), a streaming-async handler
  that sent a large buffered or file response directly (`kl_http_response_send` returning 1) and then
  awaited its body lost the rest of that response when the body failed (the reader's 413, or the
  body deadline's 408): the connection half-closed under the unsent remainder, so the client got the
  head (which may say `Connection: keep-alive`), a few KB and a FIN. Such a response is now finished
  first, exactly as a streamed one already was: the body is read and discarded within the
  post-rejection drain's bounds meanwhile, the connection is never reused, and it ends with a close
  (bounded by `reject_drain_max_bytes`, `max_body_size` and `read_timeout_ms`, so a client that never
  reads is still released at the idle timeout). A response already sent in full is unchanged, and
  completion loops, which refuse that direct send, still answer with the rejection.
- **A request head rejected while its client is still sending keeps its 431 (or 408).** A rejection
  before the head is parsed has no request framing, and its zero Content-Length read as "the
  request is complete", so the early-rejection drain was skipped and the connection closed with the
  rest of the head still arriving. TCP then sent RST, and on Windows an RST discards the response
  the client has not read yet: a client sending an over-long header block got a reset instead of its
  431 (reproduced every time on the Windows readiness and IOCP backends; POSIX clients usually still
  read it). Header-phase rejections (431 on either loop, the 408 that cuts off a partial head) now
  always half-close and drain, bounded as every rejection drain is (`reject_drain_max_bytes`,
  `reject_drain_timeout_ms`), ending at the client's EOF.
- **A response sent by its own handler goes out once on completion loops.** A response must have
  exactly one output driver, and an application must not initiate direct transmission while the
  completion-driven server machinery owns transmission of that response. A handler that called
  `kl_http_response_send` wrote the response itself, and then the completion driver (io_uring,
  IOCP, pollcomp) built and posted it again from the start, ignoring what was already sent: the
  whole response arrived twice, and with TLS a second head inside the first. The call is now refused
  there before anything is written, so the driver's send is the only one and the next response on
  the connection starts on the next byte.
- **A `kl_http_server_stop` issued before `kl_http_server_run` starts is honoured.** A stop from a
  signal handler during startup used to be overwritten by the run's own `running = 1`, so the
  server ran on; that run now returns 0 at once, without listening.
- **Completion loops: a writable callback installed after its stream's output went now fires.**
  `kl_http_response_stream_on_writable` promises that a `WOULD_BLOCK` refused before a callback was
  installed is remembered. On io_uring, IOCP and pollcomp only a send completion fired the edge, so a
  producer that installed its callback once everything had been sent was never told and the response
  stalled. The server's completion tick now fires such an edge itself before it waits, as readiness
  loops already did through the write watch: once, never from inside the install, and never after the
  op was completed or cancelled.

- **Security: a request head dripped a byte at a time no longer holds a connection indefinitely
  (slowloris).** `read_timeout_ms` is an inactivity timeout, and every fragment of a request head
  refreshed it, so a client sending one byte just inside it kept a connection (and its pool slot)
  for as long as the head took: a 47-byte request at one byte every 800 ms was served after 39 s
  with `read_timeout_ms = 1000`, and at the defaults (8 KiB heads, 30 s) one connection could be
  held for about 66 hours, so a few hundred such clients exhausted the pool. A request head now
  also has an absolute deadline, the new `KlHttpServerConfig.header_timeout_ms` (0 = use
  `read_timeout_ms`, 30 s by default; < 0 = none). A connection's first request has it from the
  accept, so it also bounds a TLS handshake, a PROXY header and an HTTP/2 prior-knowledge preface,
  none of which yields parseable bytes when dripped; a keep-alive request has it from its first
  received bytes, ciphertext included (one empty line before a request, CRLF or bare LF, is
  ignored, RFC 9112 2.2). It is not extended by further fragments and stops once the head is
  parsed, so request bodies (`body_timeout_ms`), responses, streams and suspended ops are
  unaffected. The existing timeout
  sweep, which runs on every loop iteration, enforces it on readiness and completion loops alike:
  408 (a bare close during a TLS handshake or PROXY header), then close.
- **Security: multipart part headers are searched in linear time, and capped by default.** Each
  `kl_http_multipart_next` searched a part's whole accumulated header block for its blank line from
  the first byte, so a part whose headers never ended, delivered in ordinary 8 KiB reads, cost
  quadratic CPU on the loop thread (2.7 s at 8 MiB, 42.8 s at 32 MiB). The search now resumes
  where the previous one stopped, and the input is searched in place, so only header bytes are
  copied. Separately, `max_headers_size = 0` (and a NULL config) meant no cap, so such a part also
  grew the header buffer without bound; zero now selects `KL_HTTP_MP_DEFAULT_MAX_HEADERS_SIZE`
  (8 KiB). See the upgrade notes.
- **Security: pulling many small multipart events is linear.** Each `kl_http_multipart_next` moved
  the whole unconsumed input to the front of its buffer, so a body of many small parts already
  buffered (a request read before its parts are pulled) cost quadratic CPU: 21.7 s for 4 MiB of
  minimal parts. Consuming now advances an offset, and the consumed prefix is compacted away only
  when `on_data` needs the room and it is at least as large as what remains (or the
  `max_input_buffer` cap requires it); the same 4 MiB now takes 23 ms. `max_input_buffer` still caps
  the unconsumed bytes.
- **`max_header_size` below 8192 is enforced.** The 431 check ran only once the 8 KiB read buffer
  was full, so a smaller configured limit was silently 8 KiB. An incomplete header block that
  reaches `max_header_size` now gets a 431 on readiness and completion loops. (The limit applies to
  an incomplete block: a head that arrives complete in one read is accepted up to the read
  buffer's size, as before.)
- **poll, Windows select() and pollcomp: busy registrations past the first `max` are no longer
  starved.** A wait returns at most `max` events (the HTTP server asks for 64), and these backends
  scanned their registrations from the first one every time, so under sustained load the first 64
  ready sockets took every wait: later connections were never served (and their idle timer then
  closed them), and a thread-pool wakeup registered after them could starve too (measured on Windows:
  236 of 300 continuously ready sockets never served in 50 waits). Which ready registrations a wait
  reports is now decided by laps: each is reported once per lap, a lap ends when no unreported one
  is ready, and new registrations join the next lap. A registration that stays ready is reported
  within ceil(N / `max`) waits for a set registered together and within 2 * ceil(N / `max`) in
  general, including under connection churn (every reported connection closed and replaced each
  wait). pollcomp picks its watches the same way, takes its posted operations oldest first, and
  alternates the two classes when a drain fills `max`. epoll, kqueue, io_uring and IOCP queue ready
  work in kernel order and were not affected.
- **IOCP: a watched socket closed without `kl_watcher_del` can no longer hang `kl_event_ctx_free`,
  or reach another loop.** The backend re-posted the watch's probe on the bare handle value, and
  every dispatch re-arm revived a dead watch, so once Winsock gave the value to a socket no port
  knew, the probe completed nowhere and the close waited for it forever (if this loop had
  associated the new socket, the stale watcher fired on it instead). Probes are now posted only
  when the owner names the handle (`kl_event_add`, `kl_event_mod`, the dispatch re-arm) and only
  on a handle verifiably on this loop's port: freshly associated, or recorded as associated by
  this loop (ERROR_INVALID_PARAMETER, which cannot tell this port from another, is no longer
  trusted on its own). A probe ended by the close, or a post that finds no socket, orphans the
  watch, which is then never posted or reported again until a registration passes that check, as
  on the select() backend once it has detected the closed handle; a registration of a new socket
  on the value before the close is drained gets its own probe. Every operation carries an owner
  tag, and a drain drops another loop's operation untouched. The re-arm of an unchanged
  registration (`kl_watcher_rearm`, which the dispatch calls after each callback) no longer makes
  a failing `CreateIoCompletionPort` call; every other registration (`kl_watcher_add`,
  `kl_watcher_mod`, even with the same interest) makes one. A watch's IDLE period (from a
  completion to the next post: that re-arm, an error watch's re-arm, a retried post) is not
  re-checked; for a close and reuse of the value inside it, `kl_event_close` gives up after 2 s
  without progress, only when nothing but such probes is outstanding, and retains their records
  rather than free memory the kernel or another port may still touch. The del-before-close
  contract and each backend's behaviour when it is broken are documented at `kl_event_del`.
- **Security: nothing is appended to a streamed response after its terminating chunk.** The writer
  returned by `kl_http_response_begin_stream` (and SSE and the legacy compressed writer, which use
  it) checked only for a failed stream: a write after `kl_http_response_end_stream` returned 0 and
  put a chunk after `0\r\n\r\n`, where a client or relay reads it as the start of the next
  response on the connection (desync, response splitting behind a proxy). It now returns -1 and
  writes nothing, as it does for a response whose stream was never begun, was reset or was released;
  the ended body is left intact. `kl_http_compress_stream_end` after the response was ended directly
  no longer writes the codec's finish after the terminator: it releases the codec and returns -1
  (the client got a truncated member). `kl_http_compress_stream_write` refuses an ended stream
  without feeding the codec. `kl_http_response_end_stream` on a response with no stream (never
  begun, or reset or released) now returns -1 and writes nothing, where it wrote a bare terminating
  chunk.
- **A stream ended from the drain's `on_drain` is sent in full before its connection is reused.**
  When an async op completed with the response's outbound buffer still holding bytes, and the
  `on_drain` callback then wrote the last chunk and ended the stream, those bytes landed in the
  buffer that had just been judged empty: the response was treated as complete, the connection was
  kept alive, and the reset for the next request discarded the tail and the terminating chunk, so
  the next response appeared inside the first body (readiness and completion loops alike). The
  response now completes only once everything its producer wrote is out, and a connection whose
  response still holds unsent output is never kept alive.
- **A streamed response sent in full inside its handler is no longer reset away.** It was released
  with a direct close whatever request input was still unread (a pipelined tail, an unread body), so
  the client got a reset instead of the response; on Windows also when the client's next request
  arrived as the connection closed. It now ends through the bounded drain, or is kept alive.
- **A second `begin_stream` no longer writes a second head after the terminating chunk** (and left a
  response that could never be ended, on a kept-alive connection); a stale producer's begin between
  requests no longer writes a head onto the next request's connection.
- **No rejection after a streamed answer, and the answer is finished first.** A streaming handler
  that already sent its response head when its body then failed (413, or the idle sweep's 408) no
  longer gets a raw error response written after it. The answer is sent before the connection ends
  (on readiness loops the half-close used to cut off what was still buffered, and the 408 sweep closed
  at once), and meanwhile the rest of the body is read and discarded within
  `reject_drain_max_bytes` / `reject_drain_timeout_ms`, so a client that writes its whole body before
  reading gets the answer instead of stalling to the idle timeout. Past those bounds the server stops
  reading, never the answer: a client that reads while it uploads gets the whole answer; one that
  will not read before an over-long upload is taken waits until `read_timeout_ms`, as before. After
  the answer the connection half-closes and lingers: it discards up to
  max(`reject_drain_max_bytes`, `max_body_size`) more bytes, then reads no more; on readiness loops
  with hang-up detection the client's hang-up makes it read on to the client's end of stream, then
  close cleanly; other loops (completion, macOS poll, Windows select()) wait for the deadline; at
  most `read_timeout_ms`. A close over unread input is a reset, which drops the
  server's send queue (and a Windows client discards what it has received but not read), so closing
  at the drain's bound used to cut off an answer still queued in the kernel.
- **Readiness TLS: a pipelined request already decrypted in the engine is served.** After
  keep-alive the connection waited for socket data that would never come; it now reads the engine's
  input on at once, as completion loops do.
- **Pipelined HTTP/1.1 requests no longer hang the client.** Bytes of a further request read
  together with the current one were discarded when the connection was reused, so the client waited
  for a response until its timeout. Pipelining is still not supported, but now the response to the
  first request says `Connection: close` (unless the handler set a Connection header), is sent in
  full, and the connection then ends through the bounded drain instead of being reused. Empty lines
  after a request (a CRLF after a body) do not count.
- **A released response answers every stream call as closed, and refuses a new stream.**
  `kl_http_response_free` left the stream state in place, so `kl_http_response_stream_try_write` on
  a released response returned `ERROR` (documented: `CLOSED`) and the legacy writer could write to
  the socket handle the response had held. A released response now has no stream and no write
  target: `CLOSED` / -1, nothing written, and `begin_stream` is refused before it changes anything,
  until the response is initialized again. This is a lifecycle state, not stale-pointer protection:
  a `KlHttpResponse` pointer is not a handle, and after the op's `on_cancel`, or once the op
  completed and the response ended, it belongs to the connection, whose next request reuses it
  (`docs/contracts/streaming.md`, "Lifetime").
- **`kl_http_compress_stream_try_write` releases the codec when it answers `CLOSED`**, as
  `kl_http_compress_stream_try_end` already did, instead of holding it (about 300 KiB with miniz)
  until the caller released it.
- **KlStream: a writable callback installed after the refusal no longer waits forever.** A producer
  refused (`KL_STREAM_WOULD_BLOCK`) before it called `kl_stream_on_writable`, whose queued output
  then drained completely, was never told to retry: the edge fired only from a progress point, and
  with nothing pending none came again. The refusal is now remembered as documented for the HTTP
  streaming edge: if nothing at all is pending when the callback is installed (or the write side
  failed), the stream fires it once from a deferred check on its loop, never inside the install,
  never once a close has begun, with no further I/O; while bytes are pending the next progress point
  fires it as before. Replacing or removing the callback, an accepted write, a close or freeing the
  write queue cancels the check, and a `KlPipeStream` stays alive across it, so its callback may
  `kl_pipe_free` the pipe (`docs/contracts/stream.md`, "Writable-again edge").
- **Completion loops: an HTTP client freed while its server is being freed no longer leaks.** On
  io_uring, IOCP and pollcomp, `kl_http_server_free` cancels the suspended async ops and then reaps
  the backend's last completions without dispatching them. A client freed from such an op's
  `on_cancel` (a relay ending its upstream request) abandons its DNS resolver's datagram, whose
  posted receive still holds the inbound buffer through its completion; the reap dropped that
  completion without releasing it, leaking about 2.5 KiB per client. It now releases what it drops.
- **Security: peer credentials are reported only for UNIX-domain sockets.**
  `kl_http_request_peer_cred`, `kl_ws_server_peer_cred` and `kl_peer_cred_fd` documented -1 for a
  socket that is not AF_UNIX, but returned 0 with credentials the OS made up: uid 0 and gid 0 on
  macOS (`getpeereid` succeeds on a TCP socket), the kernel's "no credentials" values with
  `has_pid = 1` on Linux (`SO_PEERCRED`). An application that authorized by peer uid on a TCP
  listener could admit a remote client as root on macOS. The socket's family is now checked first,
  and any other socket yields -1 with `out` untouched. AF_UNIX connections are unaffected. The
  `KlPeerCred` comment also now says that macOS fills the pid (`LOCAL_PEERPID`).
- **The async-op deadline sweep no longer reads an op a callback released.** Both run loops
  remembered the next op in the list before calling an op's `on_deadline`. An `on_deadline` that
  cancelled that next op, whose `on_cancel` freed its memory (a common pattern: a deadline that fails
  a group of related ops), left the sweep following a freed pointer, a use-after-free. The sweep is
  now one function for both loops, and keeps its place in a cursor that retiring an op advances
  before the op's `on_cancel` runs. Ops are still visited in list order, each at most once per
  sweep.
- **Readiness loops no longer spin during a drain.** A connection that arrived after
  `kl_http_server_stop` left the listen socket readable, and the drain re-armed it every tick: the
  loop ran at 100% CPU until the drain ended (kqueue and poll; epoll likely). Closing the listener at
  the drain's start ends it.
- **`kl_http_server_stop` publishes the drain deadline before the drain flag.** A loop tick between
  the two stores (a stop from another thread or a signal handler) could read a deadline of 0 and end
  the drain at once.
- **pollcomp delivers a cancelled operation without waiting out the poll timeout.** Its drain
  collected the cancelled operations, then still blocked in `poll()` for the full timeout before
  returning them, so an idle-timeout or drain close took up to a second.
- **IOCP: a watched socket handle that Windows reuses is watched again, and teardown no longer
  hangs on it.** When a watched socket was closed without `kl_watcher_del` and a new socket got the
  same handle value, `kl_watcher_add` on it found the old watch and kept it, without associating the
  new socket with the completion port. Its readiness was never reported, and `kl_event_ctx_free`
  (or a server's teardown) waited forever for the stale probe's completion. A re-registered watch
  now associates its socket with the port and revives a watch whose socket had died. Readiness
  loops were not affected. Found by an intermittent CI hang in
  `event_hangup.a_reused_socket_handle_is_polled_again`, which now retries long enough to exercise
  IOCP too.
- **A streamed response's `on_drain` producer is bounded on completion loops.** On io_uring, IOCP
  and pollcomp the response drain's `on_drain` fired while the server was moving the stream's backlog
  onto the connection's output queue, a step allowed past the queue's bound, so every write made from
  the callback was accepted as well: a producer that refilled from `on_drain` could queue megabytes
  (8 MiB measured in one callback) for a client that was not reading. Both places the server moves
  the backlog (after each completed send, and when the connection starts sending after its async op
  completes) now fire `on_drain` after the move, under the same conditions as before (the drain held
  bytes and is now empty), and its writes meet the same bound as any other write. Readiness loops
  were not affected. (A producer that goes on writing from `on_drain` after its op completed is
  delivered in full up to its end of stream, under the same bound, on every loop: see "A stream
  ended from the drain's `on_drain` is sent in full" above.)
- **`kl_http_response_end_stream` no longer fails on a drain within 5 bytes of `max_size`.** The
  5-byte terminating chunk was refused like a body write when fewer than 5 bytes of room were left
  (typically a producer whose chunk size divides the cap exactly), and the stream failed. The
  terminating chunk now gets a reserved 5-byte allowance past the cap, behind everything already
  accepted. A body write that passed the cap still puts the drain in error, and `end_stream` on a
  drain in error still fails. Trailers a helper writes through the ordinary write path (SSE,
  compression) get no allowance.
- **A suspended streamed response makes progress on readiness loops.** `kl_async_suspend` takes the
  connection's fd out of the loop, so on epoll, kqueue, poll and the Windows readiness backend nothing flushed a
  streamed response's drain while it was suspended, and `on_drain` never fired until the producer
  wrote again: a producer that paused at a high-water mark and resumed from `on_drain` (the
  documented way to pace a stream) stalled for good. While such a connection's stream output waits,
  its fd is now also watched for writability, on the same watcher as the hang-up watch, and each
  writable event flushes the drain, so `on_drain` fires as it empties. The loop arms the watch just
  before it waits, so whatever buffered the output during the tick is covered, with no timer and no
  polling. A send that fails while suspended cancels the op (`on_cancel` once). While the output
  is moving, a client's half-close is not reported on its own (a reset still is, through the failed
  send), and the hang-up watch is back once the output has gone. Completion loops already moved the
  drain from the write completion and are unchanged.
- **Security: peer credentials fail closed off the built-in socket provider.**
  `kl_http_request_peer_cred`, `kl_ws_server_peer_cred` and `kl_http_request_peer_label` queried
  the connection's handle as a host descriptor whatever `KlHttpServerConfig.sockets` provider served
  it. A handle from lwIP's BSD provider, the UEFI provider or an injected transport is not a host
  descriptor, and the same number could name an unrelated host socket, possibly an AF_UNIX one whose
  uid/gid would then be reported for a remote peer. They now return -1, leaving `out` untouched,
  unless the provider is the built-in one (NULL, or its ops table, as the io_uring and pollcomp
  providers use); advertising `KL_SOCK_CAP_NATIVE_FD` is not enough, since lwIP's provider does.
  `kl_peer_cred_fd` takes a raw descriptor and cannot check a provider: it is now documented as
  host-descriptor only.
- **`kl_http_server_draining` reads 0 once the drain is over.** It stayed 1 after a drain had
  finished and `kl_http_server_run` had returned (and a stop after the run set it again). It now
  reports 1 only while a drain is running the loop.
- **`kl_http_server_run` enforces run-once-per-init.** The contract was documented but not
  enforced: after a drain closed an adopted `listen_fd`, a second run re-adopted that descriptor
  number, which might by then belong to an unrelated socket (it listened on it, registered it, and
  closed it at its own drain); a second run after a plain stop opened a new listener and leaked the
  first. Any run after the first now returns -1 with `last_error` `KL_ERR_INVALID_ARG` and touches
  no descriptor.

## [3.5.0]

Minor release adding client hang-up detection for suspended server connections. The public API is
extended: an event-mask interest and report bit (`KL_EVENT_HANGUP`), a report-only bit
(`KL_EVENT_ERROR`), a capability bit (`KL_EVENT_CAP_HANGUP`), a server option
(`KlHttpServerConfig.suspended_hangup`) and its enum (`KlHttpSuspendHangup`). The default behavior of
a suspended op changes (see the first upgrade note). It also fixes two event-layer defects (watcher
re-arm after a callback, and kqueue registration removal). Build requirements are unchanged. Existing applications need the usual 3.x recompile and
relink.

Upgrade notes:

- **Behavior change: a suspended op whose client goes away is now cancelled.** Before, it ran to
  completion and its response was written to a closed connection. `on_cancel` already had to handle a
  connection that died while suspended, so a handler that follows the `async.h` contract (no freeing of
  what outstanding work still touches, no writes to the response) needs no change. To keep the old
  behavior set `suspended_hangup = KL_HTTP_SUSPEND_HANGUP_OFF`; to keep clients that half-close after
  their request, `KL_HTTP_SUSPEND_HANGUP_RESET_ONLY`.
- **On loops without `KL_EVENT_CAP_HANGUP` detection is best effort.** Keel does not require a finite
  `KlAsyncOp.deadline_ms`, so there only a deadline whose `on_deadline` actually ends the op guarantees
  that a connection whose FIN sits behind unread bytes is eventually released. On lwIP raw and UEFI the
  providers' `recv_peek` always fails, so those loops detect no hang-up yet.
- **`KlHttpServerConfig` and `KlHttpServer` have grown** (appended fields); recompile, as with every
  3.x release. A `switch` over `KlEventMask` may need cases for the new bits.
- **A custom socket provider's `recv_peek` must not block.** On a loop without
  `KL_EVENT_CAP_HANGUP` the sweep calls it, from the loop thread, once a second for each suspended
  connection whose handle is peekable. A provider that cannot peek without blocking should run with
  `suspended_hangup = KL_HTTP_SUSPEND_HANGUP_OFF`. The shipped providers already comply.

### Added

- **HTTP server: a client that hangs up while its connection is suspended cancels the op.**
  `KlHttpServerConfig.suspended_hangup` (appended; `KlHttpSuspendHangup`):
  `KL_HTTP_SUSPEND_HANGUP_CANCEL` (0, the default) cancels on a FIN or a reset,
  `KL_HTTP_SUSPEND_HANGUP_RESET_ONLY` keeps a half-closed client's op (only a reset cancels), and
  `KL_HTTP_SUSPEND_HANGUP_OFF` watches nothing. A cancel is the existing `kl_async_cancel` path:
  `on_cancel` once, the connection closed, nothing written. The connection is watched without being
  read, so a pipelined request or an unread body is neither consumed nor mistaken for a hang-up.
  Detection is prompt on a loop with `KL_EVENT_CAP_HANGUP` (epoll, kqueue, Linux poll, WSAPoll,
  io_uring, Linux pollcomp), even behind unread bytes. Elsewhere (IOCP, poll and pollcomp off Linux,
  Cosmopolitan, lwIP, UEFI, an injected backend without the capability) each suspended connection is
  peeked once a second, which is best effort: a FIN or reset behind unread bytes is invisible to a
  peek. Design and measurements: `docs/architecture/suspended_hangup_detection.md`.
- **Event layer: `KL_EVENT_HANGUP`, report-only `KL_EVENT_ERROR`, `KL_EVENT_CAP_HANGUP`.** A
  registration (or watcher) with `KL_EVENT_HANGUP` interest and no READ interest reports the peer's FIN
  as `HANGUP` and a reset as `HANGUP | ERROR`, and never reports readable data. A transport observation
  only: the event layer never closes or cancels anything. READ/WRITE registrations are reported
  exactly as before. A backend advertises the capability only where its own tests prove the guarantee.

### Fixed

- **A watcher whose callback removes a different watcher is re-armed.** After a watcher callback the
  loop skipped re-arming that watcher whenever the callback had added, removed or changed ANY watcher.
  On a backend whose registration persists (epoll, kqueue, poll) nothing showed, but on io_uring
  (one-shot `POLL_ADD`) the watcher was never armed again. Hang-up detection made this reachable on a
  common path: a thread pool's `done_fn` that completes a suspended op removes that connection's
  hang-up watcher, which stalled the pool's wakeup after its first completion. The re-arm now applies
  to the dispatched registration itself: it is skipped only if that registration was removed or its
  interest changed. Identity is the watcher node's address and a per-context generation assigned when
  the node is created, so a new watcher that reuses a freed node's address (even on the same descriptor
  with the same interest) is never re-armed as if it were the old one. A callback that turns its own
  watcher into a detached one in place also gets a new generation, so the dispatch does not re-arm it.
- **kqueue: removing a registration removes every filter.** `kl_event_del` deleted the READ and WRITE
  filters in one call, and kqueue stops at the first failing change, so a WRITE-only registration (no
  READ filter: `ENOENT`) kept its WRITE filter and went on delivering events carrying a udata the caller
  had already freed. Each filter's result is now checked (`EV_RECEIPT`).

### Changed

- **The default providers' `recv_peek` never blocks**, whatever the socket's mode (POSIX
  `MSG_DONTWAIT`; Winsock checks readability with a zero-timeout `WSAPoll` first). A completion
  backend's accepted socket may be blocking, and the hang-up sweep peeks it from the loop thread.
  Callers that peeked non-blocking sockets see no change.

## [3.4.0]

Minor release adding response-body backpressure to the async HTTP/1.1 client. The public API is
extended: a new function (`kl_http_client_resume`), named body-callback return values, an appended
parse result (`KL_HTTP1_PARSE_PAUSED`) and an appended optional decoder operation
(`KlDecompress.dfeed_stoppable`). Build requirements are unchanged. Existing applications need only
the usual 3.x recompile and relink.

Upgrade notes:

- **Async client: a body callback that returns 1 now pauses instead of aborting.** This is a
  behavioral change for existing source, not only an API addition: code that compiles unchanged can
  behave differently. The documented abort value is -1 (`KL_HTTP_CLIENT_BODY_ABORT`) and is
  unchanged. Before 3.4.0, any non-zero value ended the request. A callback that aborted by returning a positive value, 1 in particular, must
  return -1 instead. Otherwise its response pauses and, with no resume, ends at the request's
  `timeout_ms`. The sync client still treats 1 as an abort.
- **Custom `KlDecompress` decoders need no source change, but must be recompiled.** `dfeed_stoppable`
  is optional and appended after `destroy`. A table that is zero-initialized or uses designated
  initializers compiles unchanged. One built with positional initializers also compiles, but draws
  `-Wmissing-field-initializers` under `-Wextra`. This is source compatibility only: `KlDecompress`
  has grown, so a decoder object compiled against 3.3.x is not binary-compatible with 3.4.0 and must
  be rebuilt with the rest of the application (Keel promises no cross-version binary ABI).
- **Direct users of the llhttp response parser:** a body callback returning 1 to
  `kl_http1_response_parser_llhttp_s` now yields `KL_HTTP1_PARSE_PAUSED`, not an error. A `switch`
  over `KlHttp1ParseResult` may need a case for it.
- **`on_complete` now runs only for a body that ended and decoded cleanly.** A failed decode is
  reported through `on_done` (async client) or the -1 return and `KlHttpClientResponse.error` (sync
  client), as described under Fixed.

### Added

- **Async HTTP client: pause and resume a streamed response body.** A `KlHttpClientBodyFn` may return
  `KL_HTTP_CLIENT_BODY_PAUSE`: the fragment is accepted and nothing more (no body callback,
  `on_complete` or successful `on_done`) is delivered until `kl_http_client_resume()`. While paused the
  client stops reading the connection, so the server is held back by TCP flow control rather than by
  buffering in the client; memory stays bounded (the unparsed rest of one 8 KiB read; with the
  shipped gzip decoder nothing more, whatever the compression ratio) whatever the response size. Delivery
  resumes at the exact byte where it stopped across Content-Length, chunked (with trailers) and
  close-delimited bodies, through streaming decompression and TLS, with identical behavior on readiness
  and completion engines. `kl_http_client_resume()` only schedules the continuation (never calls back
  synchronously); cancellation and terminal errors outrank a pause; the whole-request `timeout_ms`
  keeps running while paused. `KL_HTTP_CLIENT_BODY_CONTINUE` (0) and `KL_HTTP_CLIENT_BODY_ABORT` (-1)
  name the existing values, so callers that return them are unaffected. The sync client has no resume
  and treats PAUSE as an abort. `KlHttp1ParseResult` gains `KL_HTTP1_PARSE_PAUSED` (appended); a
  direct user of `kl_http1_response_parser_llhttp_s` whose body callback returns 1 (formerly an abort)
  now receives it. Design:
  `docs/architecture/http_client_backpressure.md`.
- **`KlDecompress.dfeed_stoppable` (optional, appended after `destroy`).** A streaming feed the
  consumer can stop: `emit` may return 1, after which the decoder returns 1 with the number of input
  bytes it took and keeps any further output and its state inside the session; the next call (with
  the rest of the input, possibly none) continues there, and a stop in the final flush is continued
  by another flush call that then validates the trailer. The async client uses it to pause a
  decompressed body without holding decoded output; the miniz gzip decoder implements it. A decoder
  without it keeps working through a bounded fallback (512-byte input slices, at most about 580 KiB
  of decoded output held while paused; more than that fails the request while paused). Decoder
  tables that zero-initialize need no change; a table built with positional initializers compiles
  unchanged but draws `-Wmissing-field-initializers` under `-Wextra` (use designated initializers).

### Fixed

- **HTTP client: a streaming callback that cancels the request stops delivery.** A body, headers or
  complete callback that called `kl_http_client_cancel()` could see further callbacks for the rest of
  the same read, and the read loop then reported an error through `on_done` on the cancelled client.
  Nothing more is delivered now and `on_done` is not called.
- **HTTP client: a body callback's return value is interpreted, not passed to llhttp.** A value that
  happened to equal llhttp's `HPE_PAUSED` (21) ended the response early as if it were complete; every
  value other than CONTINUE and PAUSE now aborts. Empty body fragments (an artifact of llhttp re-flushing
  an open span) are no longer delivered.
- **HTTP client: `on_complete` no longer runs for a body that failed to decode.** With streaming
  decompression, a failure in the final flush called the stream's `on_complete` and then reported
  `KL_ERR_COMPRESS`. With the shipped gzip decoder a flush failure is a truncated stream (a missing
  or short trailer, or a cut-off header) or bytes after the trailer; its flush emits no output, and a
  checksum mismatch is normally found earlier, mid-body, as `KL_ERR_PARSE`, which never reached
  `on_complete`. With a decoder that emits output in its flush, `max_response_size` exceeded there or
  a body callback aborting there are flush failures too. `on_complete` now means the body ended and
  decoded cleanly; a failed decode skips it whether or not the body was paused, and is reported
  through `on_done` (async client) or the -1 return and `KlHttpClientResponse.error` (sync client).

## [3.3.1]

Patch release with SSE write batching and HTTP/WebSocket correctness fixes. Public declarations and
build requirements are unchanged. Existing applications need only the usual 3.x recompile and relink.
HTTP/2 streaming remains unsupported; handlers must check the streaming entry points' return values.

### Changed

- **SSE events and comments use fewer chunks and transport writes.** Fields are batched in a fixed
  32-entry stack iovec, and the drain path coalesces each framed chunk through a 4 KiB stack buffer.
  A small event with event, id and one data field now uses one chunk and one drain write instead of
  ten chunks and thirty drain writes. Larger events flush across the fixed batch and buffer limits.
  SSE output bytes and custom-writer piece calls are unchanged, with no added allocation or public
  layout change.

### Fixed

- **WebSocket client: the message-assembly buffer's growth arithmetic can no longer wrap.**
  The client's reassembly buffer doubled its capacity before clamping to the needed size; a wrapped
  doubling was already corrected by that clamp (a wrapped value is always below the needed size),
  so no reachable configuration produced an undersized allocation -- crossing into doubling range
  would have required a prior successful allocation of over 8 EiB. Growth is now checked before it
  multiplies: the buffer doubles only while the multiplication cannot wrap, and otherwise jumps
  straight to the needed size, so the buffer's safety no longer rests on the clamp interaction
  (the server's `ws_msg_grow` carries the matching explicit overflow check). Behavior is unchanged
  in every state, reachable or not; regression tests drive every reachable growth transition (the
  initial allocation, the first doubling, a jump straight to the needed size, the configured
  message limit from both sides, and an allocation failure at growth time).
- **HTTP/2 server: a handler that streams no longer writes HTTP/1.1 framing onto the HTTP/2
  connection.** An HTTP/2 stream's response was initialized with the connection's live socket and
  TLS session, and `kl_http_response_begin_stream()` emits as it is called: the status line, the
  headers and every chunk go straight out through that target. A route served over HTTP/2 (ALPN `h2`
  or an `h2c` upgrade) whose handler streamed (a chunked body, or any `kl_http_sse_*` route) put
  `HTTP/1.1 200 OK`, `Transfer-Encoding: chunked` and the body bytes on the connection where the
  client expects an HTTP/2 frame, in the clear on a plaintext connection and into the TLS record
  stream carrying the frames on a TLS one. `h2_submit_response()` then submitted its own 500 on top,
  so the stream got two answers, the first of them unframed, and a strict client fails the connection
  over it. An HTTP/2 stream now has no HTTP/1.1 write target, and the response entry points that emit
  eagerly (`kl_http_response_begin_stream`, `kl_http_response_send`, `kl_http_response_end_stream`,
  `kl_http_response_enable_drain`) refuse with -1 before any byte is produced, the same policy the
  completion axis already applied to a streamed response that is not a pooled connection's own.
  Handlers that check the return value, the documented pattern, now take their existing failure
  branch and the stream is still answered with the 500 reserved for a streaming body. HTTP/1.1
  streaming is unchanged, and HTTP/2 streaming is still not supported.
- **HTTP server: ending a streamed response twice no longer emits a second terminating chunk.**
  `kl_http_response_end_stream()` guarded against a prior error and against HEAD, but not against the
  stream having already ended, so a second call wrote `0\r\n\r\n` again. One terminating chunk is what
  *ends* a chunked body, so the second one is not a repeat of a harmless step: it is framing sitting
  where the next response on the connection has to start -- and because `stream_ended` was then set,
  the "a stream that was never ended is never kept alive" rule did not fire and the connection was
  reused with the stray bytes already behind the client. A handler ending its own stream plus a helper
  that also ends it (`kl_http_sse_end`, a compression wrapper) is the ordinary way to get there. A
  repeated `kl_http_response_end_stream()` after a successful one is now a no-op that emits nothing and
  still returns 0: the caller's request -- this stream is finished -- is already satisfied, and
  returning an error would send a caller that checks the return value down a failure path for a state
  it asked for. A termination that *failed* is not a completed one: it keeps returning -1 and a retry
  still reports the failure.

## [3.3.0]

Minor release. No release date here (the tag and publish are a separately authorized step).

Headline: **anonymous pipe pairs for process I/O, and six rounds of audit hardening.**
`kl_anon_pipe_create` (new `<keel/anon_pipe.h>`, with native accessors in `<keel/anon_pipe_native.h>`)
gives an embedder's process spawner a one-directional pipe. The parent end is an ordinary
`KlPipeStream`. On Windows it is a private overlapped named pipe on IOCP; on POSIX it works on every
engine that watches native descriptors. Keel still spawns nothing. Supporting it, `KlStream` gained a
writable-again edge (`kl_stream_on_writable`), a graceful close no longer hangs after a write failure,
and every descriptor or handle Keel creates is now close-on-exec.

The rest of the release is the fixes from the fifteenth through twentieth C audit passes and their
re-reviews. They cover:

- **Request framing and parsing:** split requests, chunk extensions and trailers, 32-bit
  Content-Length, multipart parameters, URL authority.
- **Client lifetime:** freeing a client from its callbacks, and errors deferred to the loop.
- **TLS:** records split across reads, large writes in completion mode, and mbedTLS without a CA
  bundle.
- **Completion loops:** ordered and bounded output, and connection release.
- **Datagram errors:** per-datagram send errors and ICMP reports.
- **DNS:** spoofing resistance and nameserver failover.
- **HTTP/2:** resource limits, h2c upgrade, and graceful shutdown.

New public functions, appended struct fields and vtable ops, and two appended enum values are why
this is a minor release. Everything is source-compatible. No public function, field, enum value or
vtable slot was removed, renamed or reordered. Existing builds need only the recompile every 3.x
update already requires (`docs/contracts/compatibility.md`). Keel promises source compatibility, not
ABI compatibility, so do not link 3.2.0 objects against 3.3.0. The behavior changes listed below are
what an existing program can observe after that recompile.

### Upgrade notes

- **Build requirements are unchanged.** No new toolchain, library or link flag is needed. `keel.pc`
  and the libraries it lists are the same as in 3.2.0.

- **New public API:**
  - Headers: `<keel/anon_pipe.h>`, which `<keel/keel.h>` now includes, and
    `<keel/anon_pipe_native.h>`, which it does not, because it is platform-specific.
  - Anonymous pipes: `kl_anon_pipe_create`, `kl_anon_pipe_end_close`, `kl_anon_pipe_end_handle`,
    `kl_anon_pipe_end_fd`, with the types `KlAnonPipeDir` and `KlAnonPipeEnd`.
  - Streams: `kl_stream_on_writable` and `KlStreamWritableFn`.
  - Connection pool: `kl_http_client_pool_acquire_tls` and `kl_http_client_pool_release_tls`.
  - Redirects: the `KlHttpRedirectCheckFn` type.
  - mbedTLS integration: `kl_tls_mbedtls_client_ctx_create_insecure`.
  - Macros: `KL_HTTP1_CHUNK_EXT_MAX`, `KL_HTTP1_CHUNK_TRAILER_MAX`, `KL_HTTP2_MAX_HEADER_LIST_SIZE`,
    `KL_HTTP2_CLIENT_DEFAULT_MAX_RESPONSE`, `KL_HTTP_ROUTER_MAX_POST_MIDDLEWARE`,
    `KL_HTTP2_UPGRADE_DECLINED`, `KL_LISTENER_ARM_RETRY`.

- **Appended enum values:**
  - `KL_ERR_REDIRECT_REFUSED` in `KlError`. `KL_ERR__COUNT` goes up by one.
  - `KL_IO_RESOURCE_EXHAUSTED` in `KlIoStatus`.

  A `switch` over either enum without a `default` now sees one more value. Under `-Wswitch -Werror`
  that warning is an error.

- **Appended struct members and vtable ops.** A zero or NULL value keeps the 3.2.0 behavior, except
  where the item says otherwise.
  - `KlHttpClientResponse.closes`, set by Keel.
  - `KlHttpRedirectConfig.on_redirect` and `on_redirect_data`.
  - `KlHttp2ClientConfig.max_response_size`. **0 now means a 16 MiB cap; it used to mean no cap.**
    See the behavior changes below.
  - `KlHttp2ClientResponse.error`.
  - `KlHttp2ClientSession.keel_cleartext`, managed by Keel.
  - `KlHttp2ServerCallbacks.max_concurrent_streams`, `initial_window_size` and
    `max_header_list_size`. Keel fills these from `KlHttp2ServerConfig`.
  - `KlHttp2ServerSession.upgrade`, an optional op. A session without it declines an h2c `Upgrade`,
    and the request is answered over HTTP/1.1.
  - `KlHttp1ResponseParser.finish` and `expect_no_body`, both optional. A parser without them keeps
    the old end-of-stream rule.
  - `KlHttp1ChunkedDecoder.meta_len`. The struct's size changed, so rebuild any code that embeds the
    decoder or allocates it by size.

- **Layout-only changes (no source edit):**
  - `KlHttpServer` gained a trailing internal field, `accept_backoff_until`. Its size changed, so
    rebuild code that declares a server by value (the usual 3.x recompile).
  - `KlStream` gained fields. Its layout lives in the opt-in `<keel/stream_detail.h>`, which is not
    layout-stable.
  - `KlHttpResponse.stream_inflight` now marks the response embedded in a pooled server connection.
    It is internal; do not touch it.

- **Behavior changes:**
  - `KlHttp2ServerSession` implementations: the header and body pointers passed to
    `submit_response` are borrowed for that call only. `flush` may report a stream it closes
    (`on_stream_reset`) from inside the call.
  - `kl_url_resolve`: a protocol-relative Location against an `http+unix` / `https+unix` base returns
    -1, which the redirect client reports as a redirect failure.
  - Chunked request decoder: a bare LF or a control byte in a chunk extension or trailer, an
    extension list over 4096 bytes, or a trailer section over 8192 bytes is a malformed chunk (413).
  - `kl_url_parse`: rejects an `@` in the authority, and accepts only an address between `[` and `]`.
  - `kl_tls_mbedtls_client_ctx_create(NULL, alloc)` returns NULL. For a client that verifies
    nothing, use `kl_tls_mbedtls_client_ctx_create_insecure`.
  - `kl_http_router_use_post` / `kl_http_server_use_post` refuse more than 64 entries per router.
    Post-body middleware is matched at header time.
  - Exact middleware patterns match the way route patterns do: a trailing slash is tolerated, and
    `:name` segments match any value.
  - A caller-supplied `KlResolver` must provide `cancel`.
  - `kl_http_client_start`: a failure found while starting reaches `on_done` on the next loop tick,
    never from inside `start`.
  - HTTP server: a streamed response that the handler leaves unended ends once its buffer is out,
    and the connection is not reused.
  - `KlHttpClientPoolConfig.max_per_host` is a budget per socket provider.
    `kl_http_client_pool_host_count` counts every provider.
  - Completion datagram sends: a passing resource shortage at post time drops one datagram, counted
    by `kl_datagram_dropped`, instead of failing the send side.
  - Completion loops: a streamed response that is not a pooled connection's own is refused,
    whatever its provider.
  - UEFI server: closing a connection whose Transmit is still queued closes abortively (RST).
  - lwIP raw: a peer FIN ends only the read side. The response still goes out.
  - `kl_http_server_init` fails with `KL_ERR_UNSUPPORTED` on a completion loop without the
    stream-server ops (`prime_accepts`, `post_accept`, `post_recv`, `post_send`, `cancel`).
  - `kl_http_client_start` / `_start_pooled`: the socket provider belongs to the client.
    `KlEventCtx.sockets` is only read, never written. A pooled connection is reused only on its own
    provider.
  - Socket capability bits: `KL_SOCK_CAP_DATAGRAM` no longer reads as overlapped. On a completion
    loop, a configured datagram-capable readiness provider is replaced by the backend's provider, or
    refused.
  - `kl_datagram_send`: a failure that concerns one datagram returns `KL_DATAGRAM_ERROR` for that call
    only (`kl_datagram_last_error` = `KL_ERR_IO`). The send side stays open.
  - Custom socket providers: after a datagram send, `KL_IO_RESET` / `KL_IO_RESOURCE_EXHAUSTED` from
    `io_status` drop that datagram, and `KL_IO_INTERRUPTED` retries it.
  - `kl_async_cancel` closes the connection, without a response.
  - WebSocket server: a frame sent from `on_close` during release returns -1.
  - Sync HTTP client: `timeout_ms` is one deadline for the whole request.
  - Resolver cache: `resolve()` returns NULL after a synchronous completion. Do not cancel that
    handle.
  - HTTP/2 client: with `max_response_size` = 0, a body past 16 MiB fails the stream with
    `KL_ERR_TOO_LARGE`.
  - Completion loops without a WebSocket drain: a single frame that would take more than 1 MiB of
    unsent output fails, and the connection closes. Enable the drain
    (`kl_ws_server_enable_drain`) to send larger frames.

- **Contracts now stated in the headers (no signature change):**
  - `kl_free(NULL, ...)` is a no-op.
  - `kl_event_wait` / `kl_event_ctx_run` return 0, not -1, for a wait a signal interrupts.
  - The loop-teardown rule is stated on `kl_event_ctx_free`.
  - On io_uring, a thread that submits to a loop must retry EINTR on its own blocking calls.
  - A timer added from a timer callback waits for the next tick.
  - `kl_http_router_add` returns -1 for a NULL handler.
  - `kl_drain_write` first flushes what is pending.
  - `KlThreadPoolConfig.queue_capacity` is defined by what admission allows, and
    `kl_thread_pool_free` may be called from `done_fn`.
  - `kl_wakeup_signal` never blocks.
  - `KlResolver` handles are dead once `done_fn` has run.
  - `KlHttpServerConfig.body_timeout_ms` excludes time spent suspended.
  - `kl_cidr_match` matches a v4-mapped peer against the IPv4 entries.
  - `kl_http_response_file` needs a binary-mode descriptor on Windows.
  - `kl_ws_client_close` calls no callback.
  - `KlWsServerConfig.ping_interval_ms` also enables a liveness check.
  - A `KlStreamSubmitFn` may complete inline.

- **Out-of-tree code that includes the internal substrate seam** (`src/`, as the in-tree lwIP and UEFI
  integrations do):
  - The freestanding platform hook `kl_plat_random` now returns `int`: 0 on success, -1 when no
    entropy is available, which callers treat as a refusal. A custom freestanding platform port must
    change its definition.
  - `KlCompletionOps` gains a trailing `send_max` (0 = no limit).
  - A runtime completion provider that advertises `KL_EVENT_CAP_COMPLETION` needs a non-NULL
    completion table with a drain op.
  - The internal `KL_SOCK_CAP_OVERLAPPED` moved to bit 63.

### Security

- **An HTTP/2 stream closed by the flush that sends its response is released once.** The HTTP/2
  server flushed a stream's response while it still held the stream and released it afterwards. A
  session that really sends on that flush closes the stream once its END_STREAM is out and reports
  the close from inside the flush, which released the stream first; the stream was then released
  again, its count went to -1, and the next stream was written before the stream table (heap
  corruption). The nghttp2 adapter sends on that flush for stream 1 of an h2c `Upgrade`, so any
  plaintext client could trigger it with an upgrade followed by a second request. Each answer now
  releases the stream before it flushes (the session copies the response at submit), and releasing
  a slot that is not live is refused (and asserts where asserts are on).
  **Behavior change for `KlHttp2ServerSession` implementations:** the header name/value and body
  pointers passed to `submit_response` are borrowed for that call only and are freed before the
  following `flush`, so a session must copy whatever it sends later (the bundled nghttp2 adapter
  already does). `flush` may report a stream it closes while sending (`on_stream_reset`) from
  inside the call. Both rules are now stated in `<keel/http2_server.h>`.

- **A protocol-relative redirect against a `+unix` base is refused (behavior change).**
  `kl_url_resolve` copied the base scheme onto a `//host...` Location, so against an
  `http+unix://` or `https+unix://` base the host became a socket path (`//name` resolved to
  `http+unix://name`, a relative path), letting a redirect send the next request to a different
  local socket. A protocol-relative Location against a `+unix` base now returns -1, which the
  redirect client reports as a redirect failure, like any Location it cannot resolve.
- **The chunked request decoder rejects bare LF and control bytes in extensions and trailers, and
  caps their length (behavior change).** It skipped a chunk extension up to the next CR and a trailer
  line up to its CRLF, accepting any byte on the way, with no length limit (those bytes reach no
  body reader and count toward no body limit, so only the body deadline bounded them). A front end
  that ends a chunk-size line at a bare LF frames the body differently, the chunk-extension request
  smuggling class. A bare LF or a control byte other than HTAB in an extension or a
  trailer line is now a malformed chunk (413, as before for malformed framing), as is an extension
  list longer than `KL_HTTP1_CHUNK_EXT_MAX` (4096 bytes) or a trailer section longer than
  `KL_HTTP1_CHUNK_TRAILER_MAX` (8192 bytes). **ABI change:** the public `KlHttp1ChunkedDecoder`
  struct grew a field (`meta_len`), so its size changed: any external code that embeds the struct
  or allocates it by size must be rebuilt against the new header. The HTTP client parses responses with llhttp, not this
  decoder, and is unchanged.
- Async HTTP client errors remain deferred under allocation failure, so completion callbacks may
  safely free the client. Requests fail to start if their deadline timer cannot be reserved.
- HTTP readiness reads preserve connections on would-block and retry interrupted reads instead of
  reporting a terminal header/body failure. EOF and transport errors still close normally.
- Protocol capability hooks are published atomically across independent server threads; completion
  installation no longer uses an unsynchronized process-wide sentinel.
- Runtime completion providers missing their completion table or required drain operation are
  rejected at installation, with their initialized backend closed once.

- Plaintext completion WebSockets now flush large outbound drains in bounded pieces. A frame or
  accumulated backlog larger than the 1 MiB transport-queue allowance previously stalled after
  its header, even when the peer was reading. The queue allowance remains enforced.

- HTTP/2 client requests and nghttp2 adapter submissions reject invalid header counts and missing
  header/body pointers before allocation, preventing signed overflow in header-array sizing.

- Thread-pool destruction from a `done_fn` now waits until the callback returns, preventing a
  use-after-free in callback dispatch. Teardown callbacks may repeat the free request safely,
  and submissions after destruction is requested are refused.
- **Completion server: a posted send is never moved before it completes.** The output queue
  compacted and reallocated its buffer while a send posted from it was in flight. A backend that
  reads a posted send in place until it completes (the lwIP raw integration, which `completion.h`
  allows) then sent moved or freed memory. The posted bytes now stay where they are until their
  completion. The queue also never posts more than a backend takes: on the EFI integration, which
  refuses any send larger than its 16 KiB buffer, TLS, streamed and WebSocket output now goes out
  in pieces it accepts (a buffered plaintext response is still one send there, as documented).

- **The URL parser no longer takes a host from outside the authority or from userinfo (behavior
  change).** The closing `]` of an IPv6 literal was searched for in the whole URL, so
  `http://[a/b?c]` parsed with the host `a/b?c`, and anything could sit between the brackets. An `@`
  was kept as part of the host, so `http://user@example.com/` asked DNS for `user@example.com`, and a
  check of the parsed host saw a different name than a reader of the URL. The `]` is now looked for
  inside the authority only (before the first `/`, `?` or `#`), and only an address may sit between
  the brackets: hex digits, `:` and `.`, with an optional zone after `%`. Userinfo is not supported
  in a request URL, so `kl_url_parse` now rejects an `@` in the authority; an `@` in the path or
  query is unchanged. Proxy credentials are configured on `KlHttpProxyConfig`, not in the URL.
- **mbedTLS: a client context with no CA bundle no longer skips certificate verification
  (behavior change).** `kl_tls_mbedtls_client_ctx_create(NULL, alloc)` built a client that accepted
  any certificate, where the OpenSSL adapter's NULL means the system trust store. A caller that
  forgot the CA path got a silently unauthenticated client, open to impersonation. mbedTLS has no
  system store to fall back on, so a NULL path now returns NULL. A client that verifies nothing (for
  tests against self-signed loopback servers, the equivalent of `curl -k`) must be asked for by name:
  `kl_tls_mbedtls_client_ctx_create_insecure(alloc)`. Every in-tree caller that relied on NULL
  (examples/tls_client.c, the nghttp2, lwIP and UEFI tests, the smoke tests) now uses it, and the
  example verifies against a CA bundle when one is given.
- **A 32-bit build truncated a large Content-Length, so a request body could be read as the next
  request.** The HTTP/1 parser counts Content-Length in 64 bits and stored it in the request's
  `size_t` field: on a 32-bit build `Content-Length: 4294967296` read as 0, so the server took the
  body for a pipelined request (a smuggling vector behind a 64-bit proxy that framed the message
  correctly). A Content-Length that does not fit `size_t` is now a parse error, and the connection is
  closed as for any malformed request. 64-bit builds are unchanged.
- **A multipart parameter could be taken from inside a quoted value.** The multipart reader found
  `name=`, `filename=` and `boundary=` anywhere after a `;` or a space, including inside a quoted
  string, so `filename="x; name=evil"; name="real"` gave the field the name `evil` instead of `real`,
  letting one part pose as another form field. Parameters are now recognised only outside quoted
  strings, and a quoted string honours backslash escapes (`\"` does not end it), both when looking
  for a parameter and when reading its value. A quoted value with no closing quote is malformed.
- **Entropy fell back to a guessable generator when `/dev/urandom` could not be opened.** On Linux
  the random source opened `/dev/urandom` on every fill, and when that failed (a process out of
  descriptors, a chroot without `/dev`) it filled the buffer from the clock and process id instead.
  Those bytes become DNS transaction ids, 0x20 case patterns and cookies, and WebSocket mask and
  handshake keys, so an off-path attacker who could exhaust the server's descriptors could predict
  them. Linux now reads `getrandom(2)` first, which needs no descriptor, then `/dev/urandom`; if
  neither yields entropy the fill fails (Windows likewise, if `BCryptGenRandom` fails) and the
  caller refuses the operation: the DNS query is not sent and the lookup fails, and the WebSocket
  connect or frame send returns an error. There is no weak fallback any more.
- **Binding an AF_UNIX server socket with a mode changed the process umask.** To create the socket
  node with `unix_socket_mode`, the bind set the process-wide umask and restored it afterwards, so a
  file another thread created in that window got the wrong permissions. The umask is no longer
  touched: the node is created under the process umask and set to the exact mode with `fchmodat`
  before the socket listens, so nothing can connect while its mode is still the default.
- **PROXY protocol v1: the destination address and ports were not validated.** Only the source
  address and port were checked, the port with `strtol`, so a header with a bad destination
  address, a destination of the wrong family, a destination port of 70000, a signed (`+80`, `-0`)
  or overlong (`000080`) port, or a seventh field was accepted and its source trusted. Every field
  is now validated: both addresses must be literals of the header's family, and both ports one to
  five digits in 0-65535, with exactly six fields.

- **WebSocket server: a dead peer held its connection forever.** With `ping_interval_ms` set, the
  server pinged but never expected an answer, so a peer that vanished without a reset (behind a NAT,
  or a client that lost power) kept its slot for good. A peer that sends nothing at all, PONG or any
  other frame, for a whole interval after a ping is now failed: the server sends Close 1001 and
  closes the connection at once. `ping_interval_ms = 0` (the default) still means no pings and no
  liveness check.
- **WebSocket server: pings from a client that never reads grew server memory without bound.** With
  the drain enabled and no `max_size` (unlimited), every ping queued a PONG behind the output the
  client was not reading. While output is backed up, the server now keeps only the latest ping and
  answers it once the drain empties (RFC 6455 allows answering only the most recent ping).
- **HTTP/2: peer-driven resource limits, idle connections and graceful shutdown.** The nghttp2
  server adapter sent empty SETTINGS, so a peer could open streams without limit, and it copied every
  request header with no count or size cap: one HPACK table entry referenced again and again (an
  HPACK bomb) cost hundreds of MB per stream. It now advertises MAX_CONCURRENT_STREAMS and
  MAX_HEADER_LIST_SIZE (64 KiB) and resets a stream past `KL_MAX_HEADERS` fields or that size; the
  client adapter caps response headers the same way and refuses server push. An HTTP/2 connection
  with no stream open and nothing to send is now timed out by the idle sweep (it held its slot
  forever). A graceful shutdown now lets responses in flight finish (it cut them once its GOAWAY was
  out), and a response that cannot be submitted resets its stream instead of leaving it open.
  `KlHttp2ServerCallbacks` gains `max_concurrent_streams`, `initial_window_size` and
  `max_header_list_size`, which KEEL fills from `KlHttp2ServerConfig` (whose `initial_window_size`
  was never used).
- **TLS adapters: large completion-mode writes, drain retries, truncation and mTLS resumption.**
  With the OpenSSL adapter (and BoringSSL, LibreSSL) on io_uring, IOCP, pollcomp, lwIP-raw or UEFI,
  any write past the 256 KiB completion ring failed instead of waiting, so a buffered HTTPS response
  body over about 250 KiB was dropped. A write retried the way the drain buffer retries it (from its
  own copy, with more appended) failed with `BAD_WRITE_RETRY` on OpenSSL and, on mbedTLS, was
  acknowledged for bytes never encrypted, silently corrupting a wss frame stream or an HTTPS SSE
  stream. mbedTLS reported a bare TCP close as a clean TLS shutdown, so a truncated close-delimited
  response was accepted as complete. The OpenSSL mTLS server rejected resumed sessions. All four are
  fixed, and both adapters' end-to-end suites now run in CI.
- **The blocking HTTP client could wait forever on a server that stopped answering.** The sync client
  (`kl_http_client_request[_s]`, `kl_http_client_request_pooled`) put the socket back into blocking
  mode after connecting and then ran the TLS handshake, TLS reads and sends on it, so `timeout_ms`
  bounded only the waits between those calls. A server that accepted and never sent a ServerHello,
  sent part of a TLS record, or stopped reading a large upload blocked the caller with no limit. The
  socket now stays non-blocking for the whole request, and every step (connect, handshake, send,
  receive) waits only for the time left before the request deadline; running out of it fails the
  request with `KL_ERR_TIMEOUT`.
- **Completion loops: plaintext output never blocks the loop.** On io_uring, IOCP and the other
  completion engines, plaintext output did not use the ordered output queue that TLS output goes
  through. A streamed response (chunked, SSE, compressed), WebSocket frames and HTTP/2 frames
  written outside a feed (an h2c upgrade's first response, a drain's GOAWAY) were sent with a
  synchronous send on the loop thread. On io_uring, where accepted sockets are blocking, one client
  that stopped reading stalled every connection on the loop. On pollcomp such a send could overtake a
  send already posted and reorder the output. All of it now goes through the connection's output
  queue: one ordered overlapped send at a time, never a send on the loop thread. A plaintext HTTP/2
  connection that the session ends now sends its GOAWAY before closing (it was dropped), and over TLS
  a `100 Continue` is sent before the body is read (it stayed in the engine until the final
  response, so a client that waits for it before sending the body waited for nothing).
- **DNS: an answer is accepted only from the nameserver its query was sent to.** With several
  nameservers configured, a reply was matched to its query by transaction id and checked against
  whichever nameserver its source address named, not the one the query went to. An off-path
  spoofer could forge an answer from a second nameserver's address, one that had never sent a DNS
  cookie, and so get past the cookie check that would have rejected it from the primary. A reply
  from any other nameserver is now ignored, and the cookie check uses the state of the server the
  query was sent to.

- **A TLS connection on a completion loop could be released twice, corrupting the connection
  pool.** The TLS output queue lets a connection hold a receive and a send at once, and each op's
  completion closed the connection: a peer reset with both in flight (a TLS WebSocket client that
  stops reading, then resets) put the slot on the free list twice, so two later accepts could share
  one connection. Every op posted on a connection is now counted, and a connection with ops in flight
  is released by the last completion, after the others are cancelled. Related: a connection closing
  once its queued TLS output was out was never timed out, so a client that never read held its slot
  for good; a TLS WebSocket connection kept reading while its output queued, so a client that never
  read grew server memory without bound (it is now read only once its output is out); a body or a
  pipelined request that came with the headers was left in the TLS engine until the body timeout; a
  rejected TLS upload was drained from the wrong buffer (stale bytes, an over-read for a large
  receive); and a timed-out TLS request's 408 was never sent.
- **Post-body middleware and the access log read request headers the body had overwritten.** The
  body read reuses the connection's read buffer from offset 0, where `method`, `path` and the header
  pointers point. Post-body middleware (and the `access_log` callback) then saw body bytes in place of
  the headers: a CSRF check could read attacker body bytes as `Cookie` or `Origin`, a header value
  with no terminator left could be read out of bounds, and access-log lines could be forged. The
  request head is now copied before the body is read, and the request's pointers are moved to the
  copy; if the copy cannot be made, the request is answered 500.
- **A small compressed response could make the client inflate hundreds of megabytes.** For a buffered
  (non-streaming) response, `max_response_size` was checked only after the whole body had been
  decompressed, up to the decompressor's own 256 MB cap, synchronously on the loop thread, before the
  request failed with `KL_ERR_TOO_LARGE`. The buffered path now inflates through the streaming
  decompressor into a bounded buffer and stops as soon as the limit is passed, as the streaming path
  already did.
- **A redirect could take the client anywhere its caller would not have connected.** A caller that
  limits which hosts it talks to could check only the first URL: `kl_http_redirect_*` then followed
  every `Location` with no way to ask, so an allowed host could send the client to a cloud metadata
  endpoint or an internal service. `KlHttpRedirectConfig` gains `on_redirect` / `on_redirect_data`
  (appended; zero keeps today's behaviour). Keel calls it with each hop's resolved absolute URL
  before requesting it, in the sync, async and pooled paths; a non-zero return ends the request with
  the new `KL_ERR_REDIRECT_REFUSED` (appended to `KlError`) and no response.
- **An async redirect chain read the caller's config after it was gone.** The async redirect
  client kept the `KlHttpClientConfig *` it was given and read it again to start each later hop,
  on a later event-loop turn - by which time a config the caller had kept on its stack (the
  natural way to pass one) was dead memory, including its `tls` pointer. The client now copies
  the config when it starts.
- **HTTP/1 post-body middleware was skipped when the body arrived in a later read.** A body read
  reuses the connection's read buffer from offset 0, where `req->method` and `req->path` point, and
  the server matched post-body middleware against them only after the body was in. Once the body
  had overwritten the request line the match failed, so the middleware did not run, but the handler
  still did. Post-body middleware is where a CSRF check on a form body belongs, so a client could
  bypass it by sending the body after the headers. Every event model was affected. The server now
  matches post-body middleware at header time, while the request line is intact, and runs the
  matched set once the body is in. **Behavior change:** `kl_http_router_use_post` (and
  `kl_http_server_use_post`) now refuse more than `KL_HTTP_ROUTER_MAX_POST_MIDDLEWARE` (64) entries
  per router, returning -1, because the match is recorded in a 64-bit set. The handler-side limit is
  unchanged and documented: header pointers, including `req->method` and `req->path`, may be
  overwritten once body reading starts, for post-body middleware as for handlers.
- **`KlThreadPool` could lose work items and run others twice.** Submission admits up to
  `queue_capacity + num_workers` items in flight, but the work queue held only `queue_capacity`. When
  more items than that were submitted before idle workers woke to take them, the queue wrapped over
  items not yet taken. Those were lost, never running and never getting `done_fn` or `cancel_fn`, so a
  connection suspended on one hung. The items that overwrote them ran twice, with `done_fn` called
  twice: a double `kl_async_complete`, or a double free of the work context. The work queue now holds
  every item admission allows. The backpressure limit is unchanged, and the `queue_capacity` doc now
  states it. A new test submits bursts of items with distinct contexts before 8 workers wake, over 200
  rounds, and checks each one runs once. Without the fix it fails in the first rounds.
- **An empty HTTP/1 request header hid the header after it.** llhttp reports an empty value
  (`X-Empty:` with nothing, or only whitespace, before the line end) as a zero-length span at the
  first byte of the next line. The server recorded that pointer, then NUL-terminated every value in
  place, which blanked the first byte of the next header's name. That header became invisible to
  `kl_http_request_header`. A request with `Content-Type` after an empty header was then rejected by
  the multipart reader, and any header a proxy inserted after an empty one was lost. Every event model
  was affected. An empty value now points at its own header's name terminator, reads as `""`, and
  touches nothing outside its line.
- **The async HTTP client could call `on_done` twice when the loop ran late.** A connect-phase failure
  (DNS, a refused connect, or a TLS setup failure) is completed on the next loop tick, so that
  `on_done` may free the client. That deferral left the request deadline armed. When the loop ran late
  enough for both to be due in the same timer pass, the deadline fired first and completed the request,
  and the deferred completion then ran again. `on_done` was called twice. If the first call freed the
  client, as `examples/async_client.c` does, the second used freed memory. Deferring an error now
  cancels the deadline. Every completion, cancel and free drops a pending deferred completion, and the
  deferred completion does nothing once the request is done.
- **An `https://` or `wss://` request could be sent in plaintext.** The async, pooled, WebSocket and
  HTTP/2 clients refused a secure URL only when no TLS config was set. A config whose `factory` was
  NULL passed that check, and the connection then took the plaintext path. Headers, cookies and the
  body went out unencrypted, and the pooled client filed the plain connection as a TLS one, so later
  TLS requests could reuse it. The sync client already failed closed. Each of the four entry points
  now refuses a secure URL unless the TLS config has a factory.
- **Middleware on an exact path did not run for that path with a trailing slash.** Route matching
  tolerates one trailing slash on either side: the route `/admin` serves `GET /admin/`, and the route
  `/admin/` serves `GET /admin`. Exact middleware patterns were compared byte for byte, so an auth
  middleware registered on `/admin` did not run for `GET /admin/`, which the `/admin` handler then
  served. Pre-body and post-body middleware, HTTP/1 and HTTP/2 alike. An exact middleware pattern is
  now matched by the route matcher itself, so it covers every path a route with that pattern serves.
  **Behavior change:** this includes `:name` segments, which now match any value in an exact
  middleware pattern, as they do in a route.
- **Freeing the HTTP/2 client from its response or error callback was a use-after-free.**
  `on_resp` runs inside the session's receive, inside the client's read handler. If it called
  `kl_http2_client_free`, the client and its session were freed while both frames were still running,
  and the handler then removed the stream from, and flushed the session of, freed memory. The
  WebSocket client got the same protection in this release. `kl_http2_client_free` from a callback now
  closes the connection and finishes the free when the read handler unwinds, and no further `on_resp`
  is delivered after it.
- **A pooled TLS connection could be reused under a different TLS config.** The client pool keyed
  connections by host, port and "is TLS" only. A request whose config verified the server strictly,
  or presented no client certificate, could therefore get an idle connection made under a config with
  verification off, or under another client identity. The pool now keys a TLS connection by the
  config it was made with, compared by `ctx` and `factory`, and the pooled async and sync clients use
  it. New `kl_http_client_pool_acquire_tls` / `kl_http_client_pool_release_tls` take the config. The
  existing `kl_http_client_pool_acquire` / `_release` keep their signatures and match only connections
  released through them.
- **HTTP client request-side fixes.**
  - A TLS backend that leaves `set_hostname` NULL used to be accepted, and hostname verification was
    silently skipped. The async, sync, WebSocket and HTTP/2 clients now fail closed instead.
  - Proxy credentials containing CR or LF were written into the request, injecting header lines. They
    are now refused with `KL_ERR_INVALID_ARG`. Separately, a plain-HTTP request through an
    authenticating forward proxy now carries `Proxy-Authorization`; only the CONNECT tunnel sent it
    before.
  - An idle pooled connection with unsolicited bytes waiting is no longer reused, since the next
    request would read those bytes as its own response. Examples are a stray response, or a 408 sent
    before the server closed.
  - A streaming request whose `body_read` returned more than its buffer made the client send past the
    buffer. That now fails the request.
  - The request deadline now also covers name resolution. A resolver that never answered left the
    request pending forever.
  - **Behavior change:** a caller-supplied `KlResolver` must provide `cancel`, as `resolver.h`
    already states. Without it, a request freed or timed out while resolving could be called back
    after it was freed.
- **DNS: a cookie-less answer is refused from a server known to send cookies.** Once the resolver
  had learned a nameserver's server cookie, a later answer carrying no COOKIE option was still
  accepted. An off-path spoofer, who cannot see the client cookie, could simply leave the option
  out. Such answers are now dropped (RFC 7873 5.3); a server that has never sent a cookie is still
  accepted.
- **Last-resort entropy no longer repeats.** If the OS random source failed, `kl_plat_random` fell
  back to a fill derived from the buffer's address alone. A resolver refilling its pool then drew
  the same DNS transaction ids each time. The fallback now mixes a high-resolution clock, the
  process id and the address.

- **An HTTP/1 request split across reads was dropped or misparsed by the server.** When a request's line
  or headers arrived in more than one read (large headers, a slow link, TLS records, or a client
  that simply writes in pieces), the server fed the whole accumulated buffer to the request parser
  again from byte 0. The parser keeps its place between calls, so it parsed the start of the request
  twice. Depending on where the split fell, that:
  - rejected the request (the connection closed with no response);
  - produced a different request (phantom headers built from the re-fed request line);
  - or derived lengths from stale pointers into the buffer: the path length is computed by pointer
    arithmetic against a pointer from the earlier feed, and the path is then scanned up to that
    length, an out-of-bounds read. Split requests were observed
    coming out with a Content-Length of 2^64 - 28.

  Every event model was affected: readiness (epoll, kqueue, poll, WSAPoll) and completion (io_uring,
  IOCP, pollcomp). Any remote client could trigger it. Loopback tests missed it because a small
  request arrives in one segment. The parser is now given only the bytes it has not seen, through one
  helper both models share, and a buffer that grows (and may move) restarts the header parse on the
  completion path too, as it already did on the readiness path. The new `test_http_split_request`
  suite sends requests split at every byte offset, one byte at a time, a header block larger than the
  base read buffer, and a split request on a kept-alive connection, checking that the handler sees
  exactly the request that was sent. Without the fix 4 of its 5 cases fail, and none of the 109
  single split points yields the request that was sent: 64 get no response and 45 are parsed as a
  different request (phantom headers, or that 2^64 - 28 Content-Length). With it, all pass.

- **Freeing the async HTTP client inside `on_done` after a connect-phase failure was a
  use-after-free.** A DNS failure, a refused connect, or a TLS setup failure called `on_done` from
  inside the connect op's terminal dispatch. Freeing the client there, as `examples/async_client.c`
  does, freed the `KlConnectOp` embedded in it while that frame was still running, which then read
  and wrote freed memory; an owned resolver was also destroyed inside its own callback. Such a
  completion is now deferred to the next loop tick. `on_done` may free the client on every path, and
  is never called from inside `kl_http_client_start` (now documented on `KlHttpClientDoneFn`).
  **Behavior change:** a failure found while starting (for example a resolver that fails
  synchronously) used to call `on_done` before `kl_http_client_start` returned; it now arrives on
  the next loop tick. A consumer that freed the client in that callback was handed a dangling
  pointer by `start`. The
  new `test_http_client_free_in_done` frees inside `on_done` for an inline DNS failure, an
  asynchronous one, a refused connect and a TLS setup failure, using an allocator that poisons and
  quarantines freed blocks so any later read or write is caught; without the fix it crashes.

- **TLS was skipped when a client's connect completed at once.** The async HTTP, WebSocket and
  HTTP/2 clients treated a non-blocking connect that succeeded immediately as "connected, start
  talking" and bypassed the post-connect path that sets up TLS (and, for HTTP, a proxy CONNECT
  tunnel). An AF_UNIX connect usually completes at once, so `https+unix://` and `wss+unix://`
  requests went out in plaintext, with no certificate check, including headers such as
  `Authorization`; `h2` over a TLS-configured unix socket spoke plaintext too. The HTTP client now
  always takes the connecting path (the writable event arrives immediately); the WebSocket and
  HTTP/2 clients keep their immediate start only when no TLS is configured (so plaintext `h2c`
  can still issue a request right after connect). New `test_unix_socket` cases drive async
  `https+unix` and `wss+unix` against a TLS server and require that the client created a TLS
  session.

- **Credentials followed a cross-origin redirect.** `KlHttpRedirect*` stripped only
  `Authorization` when a 3xx pointed at another origin. The caller's `Cookie` and
  `Proxy-Authorization` went to whatever host the redirect named. All three are now dropped
  cross-origin, and all three are still kept on a same-origin redirect.
  - `test_http_redirect` adds `sync_cross_origin_drops_all_credentials` and
    `sync_same_origin_keeps_credentials`.

- **Freeing the WebSocket client from a callback was a use-after-free.** `on_close` ran before the
  connection was closed, then the client closed it; the frame loop kept using the connection after
  `on_message`; and code after `on_open` read it too. Calling `kl_ws_client_free` from any of
  these, the natural pattern, touched freed memory.
  - A free from inside a callback is now deferred: the connection is closed at once, and the memory
    is released when the event handler unwinds. The frame loop stops after a callback that freed or
    closed the connection.
  - `on_close` now fires after the connection is closed, as the last callback.
  - The WebSocket client also now:
    - fails the connection with close code 1002 on a masked server frame (RFC 6455 5.1);
    - fails on a close frame whose status may not appear on the wire (1002) or whose reason is
      not UTF-8 (1007), instead of echoing and reporting it;
    - caps the upgrade response at 16 KiB instead of growing the buffer without bound;
    - frees the upgrade request buffer with the size it was allocated with.
  - New suite `test_websocket_client_peer` uses a raw peer and a poisoning allocator. Without the
    fix, the three free-in-callback cases crash, and the masked-frame, two close-validation and
    handshake-cap cases fail.

### Added

- **`KL_IO_RESOURCE_EXHAUSTED` in `KlIoStatus`.** Appended (existing values unchanged, a minor,
  additive change): a provider reports an operation that failed for lack of descriptors or memory.
  The built-in POSIX and Winsock fallback maps `EMFILE`, `ENFILE`, `ENOBUFS` and `ENOMEM` (Winsock's
  `WSAEMFILE` / `WSAENOBUFS` arrive as those), the EFI provider maps `EFI_OUT_OF_RESOURCES` (it
  reported `KL_IO_FATAL` before). A provider that never returns it is unaffected. Code that switches
  over `KlIoStatus` without a `default` sees one more value.

- **Anonymous pipe pairs on POSIX.** `kl_anon_pipe_create` now works on every POSIX engine that
  watches native descriptors: epoll, kqueue, poll, and io_uring / pollcomp through their watcher relay.
  - The pair is an ordinary pipe: `pipe2(O_CLOEXEC)`, or `pipe` + `FD_CLOEXEC` on macOS. Only the
    parent end is non-blocking; the child's end (`kl_anon_pipe_end_fd`) stays blocking.
  - The parent end is the same `KlPipeStream`, in readiness mode over the generic watcher
    registration, never `KlSocketProvider`. The directional facets, lifetime and callbacks are
    unchanged.
  - **No SIGPIPE, no process-global change.** A write whose reader has gone returns
    `KL_STREAM_ERROR`. Keel uses `F_SETNOSIGPIPE` where it exists; elsewhere it blocks SIGPIPE in the
    writing thread and consumes only the signal its own write raised. An embedder's already-pending
    SIGPIPE is left alone.
  - **A vanished reader wakes a blocked writer.** Engines may report it only as HUP / ERR, delivered
    as READ, so a pending write is attempted on any readiness. `EPIPE` then fires the writable-again
    edge once, the retry returns `KL_STREAM_ERROR`, and a graceful close still detaches.
  - **Known defect, tracked, not worked around:** Cosmopolitan on a Windows host reports a full pipe
    as writable, so a blocked writer there busy-wakes instead of sleeping. There is no timer backoff
    and no message-size rule; `test_anon_pipe` records it as a known defect that fails once fixed.
  - `check-pipe-seam` adds three rules: POSIX pipe creation stays in its platform layer; no
    process-global SIGPIPE disposition outside the HTTP server's existing site; and the pipe transport
    never calls the socket seam.
  - `test_anon_pipe` now asserts support by platform and engine capability instead of
    completion-vs-readiness. It runs a POSIX section on every POSIX engine, io_uring and pollcomp
    included: data both ways with EOF, the blocked-writer / vanished-reader path, no SIGPIPE under the
    default disposition, an embedder's pending SIGPIPE left pending, pause, cancel, free from a
    callback, 200 close-order races, and allocation failure at every point, each checked against the
    allocator and the open descriptor count.

- **Anonymous pipe pairs on Windows: `kl_anon_pipe_create`.** One call makes a one-directional pipe
  whose parent end is a `KlPipeStream` and whose child end is a `KlAnonPipeEnd` for the embedder's
  process spawner (`<keel/anon_pipe.h>`; the native `HANDLE` via `<keel/anon_pipe_native.h>`).
  - The stream is directional: a `KL_ANON_PIPE_READS` pair's stream is read-only and a
    `KL_ANON_PIPE_WRITES` pair's is write-only. The other facet is never installed, so the stream
    contract refuses it.
  - It is the named-pipe transport reused: the parent end is the overlapped server end of a private
    named pipe, with a random 128-bit name, one instance, a current-user + SYSTEM DACL, remote
    clients rejected, and the connected client verified to be this process. The child end is
    synchronous, as a child's C runtime expects. Neither end is inheritable; the spawner opts the
    child end in.
  - Windows: IOCP only; WSAPoll returns `KL_PIPE_UNSUPPORTED`.
  - Keel still spawns nothing: `check-pipe-seam` now forbids process-management calls anywhere in the
    library, and stdio-role or protocol names in the pipe transport.
  - Tested by `test_anon_pipe` on IOCP: privacy, direction and inheritance, 1 MiB reads and 4 MiB
    edge-driven writes with EOF both ways, broken pipe, pause, cancel, free from a callback, 200
    close-order races, and allocation failure at every point, each checked against both the
    allocator and the process handle count.

- **`kl_stream_on_writable`: a writable-again edge on `KlStream`.** Before, a producer told
  `KL_STREAM_WOULD_BLOCK` had no way to learn when to retry. After a `WOULD_BLOCK`, the callback
  fires at most once, when the producer should retry because the blocked condition has ended:
  - capacity came back: the stream's total pending bytes, in-flight bytes included, dropped below
    its write capacity. The retry is accepted.
  - the write side failed terminally, so capacity never will. The retry returns `KL_STREAM_ERROR`.

  The retry's status is the single source of truth; the callback carries none. An accepted write
  disarms it, drain progress alone never fires it, it fires only from `kl_stream_flush` or
  `kl_stream_on_write_complete` (never from inside `kl_stream_write`), and a close in progress
  suppresses it. It is generic, so sockets, named pipes and future pipe transports share it.
  Contract in `docs/contracts/stream.md`; tested by `test_stream_writable` (every rule, plus a
  producer driven only by the edge over a real socket) and over a named pipe on IOCP.

### Fixed

- **HTTP server: a streamed response left unended no longer spins or lingers once its backlog is
  out.** A chunked or SSE handler (or an async resume) that returned without ending the stream and
  without suspending, while part of its output was still buffered, kept the connection SENDING on
  readiness backends (epoll, kqueue, poll, WSAPoll) with WRITE armed and nothing to send: the loop
  woke on every tick, a full core per such client, and the idle sweep never ended it because each
  wakeup counted as activity. On completion backends the same response was treated as complete and
  the connection kept alive for another request after a chunked body with no terminating chunk.
  Such a response is now over once its buffer is flushed and the connection ends, as it already did
  when everything went out before the handler returned. A connection whose streamed body was never
  terminated is never reused (behavior change). To push events later, suspend the connection
  (`kl_async_suspend`), write from a timer or watcher, and end the stream from the resume: a
  suspended stream is not in the loop and is exempt from the idle timeout, unchanged.
- **HTTP client pool: `max_per_host` is a budget per socket provider.** Release counted, and could
  evict, idle connections another provider made for the same host, though acquire never hands one
  provider's connection to another. Clients on two providers sharing a pool now each get their own
  `max_per_host` idle connections per host key (behavior change). `kl_http_client_pool_host_count`
  still counts every provider, so with clients on more than one provider it can exceed `max_per_host`.
- **Completion server: the output queue gives back a buffer grown for one large response.** A
  buffered response above the backend's `send_max` (EFI: 16 KiB) is copied onto the output queue,
  and the queue kept that buffer at its peak size until the connection's slot was released, so a
  kept-alive connection could hold a second copy of its largest response. Once a response is fully
  out and the queue is idle, a buffer above 32 KiB is now freed.
- **HTTP server: an accept failure on a custom socket provider no longer logs a stale `errno`.** It
  logs the provider's I/O status; the default provider still logs `strerror(errno)`.
- **UEFI: a connection whose last send already completed closes gracefully; close is bounded
  where Cancel cannot retire a Transmit.** close() made any connection with a send step's Transmit
  still marked outstanding close abortively (RST), even when that Transmit had already completed
  and only its completion was not yet observed. It now polls the stack once and checks the
  Transmit first: a completed one gets a graceful FIN. This is the change observable on EDK2
  TcpDxe. As a robustness change, the abortive Close now goes out right after the Cancel and before
  the token drains. EDK2's Cancel already retires a queued Transmit, but firmware whose Cancel does
  not (an older Tcp4Dxe without Cancel support) left close pumping that Transmit for the full
  per-operation bound inside the loop and then quarantining the slot; the abort's connection flush
  now retires it at once.
- **Completion datagram sends: a passing resource shortage at the post drops one datagram instead
  of failing the send side (behavior change).** On io_uring, pollcomp and IOCP, a send whose post
  could not allocate its op or payload copy (or, on io_uring, found no submission-queue entry even
  after a submit, as under CQ overflow), and on the UEFI EFI_UDP4 backend a send that found its
  static op pool full, latched the send error, so every later `kl_datagram_send`
  returned `KL_DATAGRAM_ERROR`. That datagram is now dropped (`kl_datagram_dropped` counts it,
  `kl_datagram_last_error` reports `KL_ERR_IO`) and the socket keeps sending. A shortage that does
  not pass (an EFI op pool held by quarantined ops, a persistently failing io_uring submit) now
  drops every send, each counted, rather than latching the send side.

- **Completion server: a streamed response picks its writer by the loop's drive model, not a
  provider bit.** The streamed response's outbound writer sent through the connection's output
  queue only when the context's socket provider advertised the internal OVERLAPPED capability. A
  provider placed on a completion loop's context without negotiation made the stream go out through
  synchronous sends on the loop thread, past the output queue; to a client that paused, the stream
  driver then retried the backlog in a loop (or, with blocking accepted sockets, the send blocked)
  and no other connection was served. On a completion loop the stream writer is now chosen by the
  loop's drive model. A standalone response (not a pooled server connection's own) bound to a
  completion context is therefore refused whatever its provider; it used to be sent synchronously
  when the provider lacked the overlapped bit. (behavior change) Readiness loops are unchanged.
- **Completion WebSocket without a drain: a frame past the output queue's bound fails at once.** A
  frame the 1 MiB producer bound refused was retried 256 times on the loop thread before failing,
  though nothing could make room meanwhile. It now fails on the first refusal, with the same result
  (-1, and the connection closes). With a drain enabled the drain still buffers it.
- **WebSocket server: no completion-adapter internals in the protocol code.** The WebSocket TU read
  the completion output queue's fields and armed readiness WRITE interest itself. It now goes through
  core-owned accessors for output still queued, the per-call write window, a refusal that cannot
  clear, and a WebSocket write request (readiness: arm READ|WRITE; completion: nothing), as HTTP/2 does through its
  `want_write` hook. No behavior change.
- **UEFI server: a client that stops reading no longer stalls the whole firmware event loop.**
  The EFI completion drain sent server responses through the synchronous socket send, which pumps
  a Transmit token for up to about 60 s. A peer with a zero window (its send buffer full, the
  stack holding the Transmit queued) therefore froze every other connection for up to a minute per
  attempt, and then the send failed. The drain now submits one Transmit fragment and polls it
  (`kl_uefi_socket_send_step`), leaving the send pending while the token is queued; a later drain
  finishes it once the firmware completes the Transmit, counting each completed fragment as send
  progress so the idle sweep does not reap a slow but moving reader. While it is pending the
  connection's tx buffer belongs to it (a synchronous send on that connection is would-block).
  Closing a connection whose Transmit is still queued (the idle sweep reaping a peer that stopped
  reading) cancels it and then closes abortively (RST): a graceful close would wait behind the
  unsent data and was pumped for up to the same 60 s. (behavior change) Other closes stay
  graceful, and the client's synchronous send is unchanged.
- **UEFI server: posted ops of a quarantined connection complete.** A connection whose token a
  cancel could not retire is marked dead but keeps its generation. The drain dropped its posted
  recv/send as stale and a cancel freed them without a completion, so the server, which releases a
  connection only after its last op completes, leaked it. They now complete as failures; only an
  op of an earlier connection on a reused handle is dropped.
- **lwIP raw: a client half-close no longer truncates the response.** A FIN from the peer while a
  response was being sent failed the send, so a client that shut down its write side after the
  request (`shutdown(SHUT_WR)`) got a cut-off response. A FIN now ends only the read side (the next
  read sees EOF); the send fails only on an error delivery or a reset. (behavior change)
- **An HTTP/2 client closed from its response callback gets no `on_error` from a failed receive.**
  When the session completed a stream inside its receive (the response callback closed the client)
  and then failed on a later frame of the same batch, the receive-failure path checked only for a
  freed client, so a closed one was still reported to `on_error`. It now checks for a close too, as
  the flush paths do.

- **A body sent after the request head reaches a resumed handler alone (completion loops).** A
  streaming-async handler that suspended at dispatch before any body byte arrived (the head came on
  its own, as from a client waiting for 100 Continue), and whose resume awaited the body and
  un-paused the read, had the receive land behind the request head still counted in `read_buf`; the
  request line and headers then went to the body reader as body (Content-Length echoed the head,
  chunked failed with 413). The body window now starts empty whenever nothing is kept across the
  suspend.
- **TLS (readiness): a body the engine already holds after the header read is read on.** The header
  read takes at most the free read buffer, so an engine (OpenSSL, mbedTLS) keeps the rest of a
  record that carried headers and body decrypted (`pending() > 0`), which the socket never reports.
  After the dispatch moved to the body phase, or a resumed async handler awaited the body, nothing
  read it and the request ended in 408. Both now read on while the engine holds input, also when
  the body read is paused (by `on_data` during the leftover feed, or before an async suspend): as
  documented, a pause takes hold at the record boundary, so the rest of the decrypted record is
  delivered and the read stops there.
- **A paused body read stays paused after a nested `kl_async_complete` inside `on_resume`
  (kqueue).** The outer complete registered the paused read with an add for no interest, an empty
  change list on kqueue, so the READ filter the nested complete had enabled stayed on and the body
  was read while paused. The registration is now set explicitly.
- **The HTTP server refuses a completion loop that lacks the stream-server operations (behavior
  change).** `prime_accepts`, `post_accept`, `post_recv`, `post_send` and `cancel` are optional in a
  runtime completion provider (a client-only or datagram-only one leaves them out), but the server
  drives every connection through them: it called a NULL `post_recv` at the first accept, and without
  `cancel` a connection released with a receive posted was never returned to the pool.
  `kl_http_server_init` now fails with `KL_ERR_UNSUPPORTED` on such a loop. Every in-tree completion
  backend (IOCP, io_uring, pollcomp, lwIP raw, EFI) implements all five.
- **WebSocket client, HTTP/2 client, the DNS resolver's TCP fallback and the readiness accept loop
  classify a failed socket call through the provider (`kl_sock_io_status`), not `errno`.** A provider
  that reports by status and leaves `errno` alone (the documented contract for a freestanding one)
  had every nonblocking connect of the WebSocket and HTTP/2 clients refused, a would-block read or
  write treated as a hard error, and the accept loop never backing off when out of descriptors (it
  retried on every wake of the listen socket). The accept loop backs off on
  `KL_IO_RESOURCE_EXHAUSTED`; with the built-in providers the result is the same as before.
- **A buffered plaintext response larger than the completion backend's `send_max` goes out whole.**
  It was posted in one send with no regard to the cap, so on EFI (a 16 KiB send buffer, a hard
  limit) any buffered response above it failed and closed the connection. It now goes through the
  output queue, which posts it in pieces the backend accepts. The `send_max` contract is restated:
  a hard limit where the backend sets it as one (EFI), a hint on io_uring.

- **The async client's socket provider is per client; the shared `KlEventCtx` is never modified
  (behavior change).** `kl_http_client_start` and `kl_http_client_start_pooled` wrote the chosen
  provider (`cfg->sockets`, or a completion backend's native one) into the caller's ctx, also when
  the start failed after that point (DNS, allocation, connect, deadline). Every client and server
  I/O call reads the provider at call time, so a handler that started a client with its own provider
  on `kl_http_server_event_ctx(srv)` moved the server's I/O onto it, a client started earlier with
  provider A did its later I/O (its close among it) through provider B, and the pool closed its
  connections through whatever provider its ctx had last. The client now keeps the provider it
  chose (the configured one, else the ctx's, else the backend's native one on a completion loop) and
  uses it for all of its own socket calls, including those of the built-in DNS resolver it creates
  when none is configured (its UDP socket and TCP fallback); the ctx is only read. A pooled
  connection records the provider it was made through: it is closed through it and reused only by
  a request on the same provider (the public pool acquire/release/discard use the pool ctx's
  provider). Code that relied
  on a client start setting `ctx.sockets` for other users of the ctx must set it itself. A
  caller-owned provider must outlive every pooled connection made through it.
- **A datagram-capable socket provider no longer reads as an overlapped (completion) one.** The
  internal `KL_SOCK_CAP_OVERLAPPED` and the public `KL_SOCK_CAP_DATAGRAM` were the same bit
  (`1ull << 3`), so every provider that advertises datagram support (the built-in POSIX and Winsock
  providers, the lwIP BSD provider, any custom provider with a datagram vtable) also read as
  overlapped. Effects: a streamed (chunked) response whose server or ctx named such a provider
  explicitly (`KlHttpServerConfig.sockets = kl_socket_provider_posix()` / `_winsock()`) on a
  readiness loop handed its bytes to the completion output queue, which refused them, so
  `kl_http_response_begin_stream` and every SSE / streamed response failed (and in a
  `KEEL_NO_COMPLETION` build, where that queue is the `abort()` stub in `completion_http_absent.c`,
  the process aborted); every overlapped provider read as datagram-capable, including a TCP-only
  EFI provider built without `KEEL_UEFI_DATAGRAM`; and on a completion
  loop (IOCP, io_uring, pollcomp, lwIP raw) the capability negotiation accepted such a provider
  instead of adopting the backend's own overlapped one. `KL_SOCK_CAP_OVERLAPPED` now sits at bit 63
  (internal bits are allocated from the top, public ones from bit 0), and a compile-time check keeps
  the two sets disjoint. The IOCP overlapped provider, which carries the Winsock datagram ops but
  had relied on the shared bit to advertise them, now sets `KL_SOCK_CAP_DATAGRAM` itself.
  (behavior change) On a completion loop, an explicitly configured built-in
  or other datagram-capable readiness provider is now replaced by the backend's overlapped provider
  (server and async client), or refused where the backend offers none, as the negotiation contract
  already documented; it no longer negotiates by accident.
- **A datagram send refused for one datagram no longer ends the send side (behavior change).** Any
  send failure other than would-block set the `KlDatagram`'s sticky send error, so every later
  `kl_datagram_send` returned `KL_DATAGRAM_ERROR` for the life of the object. Many failures concern
  only the datagram they hit: no route to its destination (`ENETUNREACH`, `EHOSTUNREACH`,
  `ENETDOWN`, `EHOSTDOWN`), the ICMP report about an earlier datagram that Linux and the BSDs return
  from the next send on a connected socket (`ECONNREFUSED`), a full queue (`ENOBUFS`, `ENOMEM`), a
  firewall or broadcast refusal (`EPERM`, `EACCES`), a path MTU (`EMSGSIZE`), a pinned source that is
  not local (`EADDRNOTAVAIL`), a peer the socket cannot use (`EINVAL` for an unscoped IPv6 link-local
  peer, `EAFNOSUPPORT`, `EISCONN`, `EDESTADDRREQ`), and their Winsock counterparts. One query sent
  while the host had no route killed the built-in DNS resolver's socket for good. Such a failure now
  fails only its datagram: a direct send returns `KL_DATAGRAM_ERROR` for that call with
  `kl_datagram_last_error` = `KL_ERR_IO`, and a datagram already accepted (queued, or posted on a
  completion backend, including an IOCP send refused at issue) is dropped and counted by
  `kl_datagram_dropped` with `kl_datagram_last_error` = `KL_ERR_IO`; the next send goes out. Any
  other failure (a closed or invalid socket, an unknown error) is still sticky, and now reports
  `KL_ERR_SOCKET` (a bad message reports `KL_ERR_INVALID_ARG`). Every backend classifies its own
  error: the hosted errno mapping and the Winsock provider (which now keeps the error's identity
  instead of reporting `EIO`, and maps `WSAEHOSTDOWN`), io_uring, pollcomp, IOCP, the EFI_UDP4
  provider (a Transmit call or token ending `EFI_NOT_FOUND` (no route) / `EFI_ICMP_ERROR` /
  `EFI_*_UNREACHABLE` / `EFI_BAD_BUFFER_SIZE` / `EFI_NO_MAPPING` / `EFI_OUT_OF_RESOURCES`, or an IPv6
  peer) and the lwIP raw provider (`udp_sendto` `ERR_RTE` / `ERR_MEM` / `ERR_BUF`, or an IPv6 peer).
  Keel's own refusals inside the POSIX provider send (a TOS family it cannot determine, a control
  message it cannot build) stay sticky. An interrupted direct send (`EINTR`) is retried instead of failed. The DNS resolver
  moves a query whose send fails straight to the next nameserver.
- **A custom socket provider's `io_status` result `KL_IO_RESET` or `KL_IO_RESOURCE_EXHAUSTED` after a
  datagram send now means "drop this datagram" (behavior change).** It latched the datagram's send
  error like any other failure; a reset is now read as the ICMP report a UDP send can return, and
  resource exhaustion as a full queue or short buffer, and only that datagram is dropped.
  `KL_IO_INTERRUPTED` retries the send. `KL_IO_FATAL` still latches.
- **UEFI: a TCP reset from real firmware is reported as a reset, and a refused connection is
  recognised.** The integration's `efi_min.h` numbered `EFI_CONNECTION_RESET` 102 and
  `EFI_CONNECTION_REFUSED` 105; the UEFI specification (and EDK2) number them 105 and 106, with 102
  being `EFI_PROTOCOL_UNREACHABLE`. So a reset (105) was mapped as a refused connection
  (`KL_ERR_CONNECT`), a refusal (106) was unrecognised (a fatal I/O error), and a protocol-unreachable
  (102) was taken for a reset. The values now follow the specification, and a UDP send that ends
  `EFI_PROTOCOL_UNREACHABLE` is a per-datagram drop.
- **IOCP: a datagram receive past many queued ICMP reports keeps going.** A receive that met more than
  16 ICMP reports in a row at issue (a socket adopted through `kl_datagram_init`, which keeps the
  Winsock reports on) failed, and the datagram stopped receiving for good. It now queues its own
  completion and is issued again from the next drain, as the readiness receive yields would-block at
  the same bound.
- **io_uring: a submit refused with `-EAGAIN` no longer spins the loop.** When the kernel was short of
  memory, `io_uring_enter` returned `-EAGAIN` at once and, with no completion to reap, the drain
  returned straight away, so the run loop called it again at 100% CPU for as long as the shortage
  lasted. The drain now waits for one completion or its timeout first.
- **A refused async client start leaves the shared `KlEventCtx` on its own socket provider.**
  `kl_http_client_start` and `kl_http_client_start_pooled` wrote `cfg->sockets` to the caller's ctx
  before checking that the ctx's loop could drive it. When the check refused the start, the ctx kept
  the incompatible provider: every later start on it without a provider of its own was refused, and
  every other user of the ctx (server, watchers, datagrams, WebSocket client) went through the wrong
  provider. The provider is now put back on a refusal; a start that passes still sets it.
- **HTTP/2 client: no `on_error` after the client is closed or freed from `on_resp` during a
  send.** A send that closes a stream (an END_STREAM or RST_STREAM going out) runs `on_resp`; when
  that closed or freed the client, the session went on sending its queued frames to the closed
  socket, the flush failed, and `on_error` ran on a client the user had already closed or freed. The
  send callback now fails at once on a closed client, and a failed flush reports nothing once the
  client was closed or freed, as the receive path already did.
- **A timer added from a timer callback waits for the next tick.** `kl_timer_fire` re-read the
  clock after every callback, so a 0 ms timer added from a callback was already due and fired in the
  same call; one that re-added itself (a retry through the 0 ms deferred-error timers of the HTTP
  client, WebSocket client or DNS resolver) kept the call from returning and starved all I/O. It now
  fires only the timers that existed when it was entered, and timers due at the same millisecond fire
  in the order they were added.
- **io_uring: a send of 4 GiB or more no longer loops forever.** A send SQE's length is 32 bits, so
  a remainder of exactly 4 GiB was prepared as 0 bytes, the kernel sent nothing, and the send was
  prepared again without end (reachable through the copy fallback for a file of 4 GiB or more on a
  kernel without splice). Each send SQE now carries at most 0x7ffff000 bytes and the rest follows as
  partial sends, the backend reports that as its `send_max`, and a send that completes with 0 bytes
  of a non-empty remainder fails the write. IOCP's WSASend lengths are capped the same way.
- **io_uring: -EBUSY from submit no longer stops the loop.** On kernels 5.5 to 5.18 a CQ overflow
  backlog makes `io_uring_enter` return -EBUSY (or -EAGAIN) until completions are reaped; the drain
  treated that as a fatal loop error. It now reaps, like a timeout or an interrupted wait, and the
  waiting submissions go in on the next drain.
- **Readiness: a WebSocket frame sent from outside its connection's event goes out.** With the drain
  enabled, a frame the socket would not take went into the drain, but WRITE interest was set only in
  the transition after that connection's own event. A frame sent from another connection's
  `on_message`, a timer or a thread-pool `done_fn` had no such event behind it, so the backlog sat
  until the peer sent something, and with `ping_interval_ms` set a healthy receive-only subscriber
  was failed with Close 1001. A send that leaves the drain pending now arms READ|WRITE itself, and a
  send that finds a backlog moves it first (counting it as the peer's progress, and answering a
  PONG owed meanwhile). Completion loops already flushed the drain from their send completions.
- **Readiness: a stream written while its connection is suspended keeps moving.** Once the drain
  held bytes, `kl_drain_write` only appended, never trying the socket, and a suspended connection has
  no WRITE interest, so a stream written from a timer (an SSE or event feed) stopped after one
  would-block until the resume, or until the 1 MiB cap failed the stream. `kl_drain_write` now first
  writes what is pending until the socket would block, then appends behind what is left, firing no
  callback.
- **A dual-stack server trusts PROXY headers from an IPv4 load balancer.** A server bound to `::`
  (dual-stack) sees an IPv4 peer as `::ffff:a.b.c.d`, and the `proxy_trusted_cidrs` match compared
  families strictly, so an IPv4 trust list (`10.0.0.0/8`) never matched: every request from behind
  the load balancer was refused with 400. `kl_cidr_match` now matches a v4-mapped peer as its IPv4
  address against the IPv4 entries, and a v4-mapped CIDR (`::ffff:10.0.0.0/104`) is stored as the
  IPv4 CIDR it names. Any other IPv6 peer still needs an IPv6 entry.
- **miniz: a streamed gzip body whose optional header fields arrive in pieces decodes.** The
  streaming decoder required FEXTRA, FNAME, FCOMMENT and FHCRC to arrive in the same `dfeed` call as
  the fixed 10 header bytes, so a valid response split there (FNAME is what gzip writes by default)
  failed with a decode error. The header is now parsed by a small state machine carried across
  feeds: the name and comment are skipped whatever their length, the extra field by its XLEN, the
  header CRC as two bytes, and a body that ends inside them still fails at end of input.
- **Windows DNS: a link-local IPv6 resolver listed first no longer breaks resolution.** The system
  nameserver list was formatted without scope ids and kept `fe80::` entries (only `fec0::`
  placeholders were dropped), and the resolver locked its server list to the first entry's family.
  A router-advertised `fe80::` resolver listed first therefore made every query go to scope 0 and
  fail, although IPv4 servers were configured. Windows discovery now skips link-local servers, and
  the resolver picks its family from the first usable server, skipping any unscoped `fe80::/10`
  entry (falling back to `127.0.0.1` when discovery leaves none usable, as when it finds none).
- **A streaming-async handler that suspends at dispatch and then awaits the body gets the whole
  body.** The handler ran before any body byte was fed, and when it suspended the body bytes read
  with the headers were left behind: a resume that asked for the body
  (`kl_http_request_await_body`) lost them on the completion engines and, with chunked framing, fed
  the next bytes to a decoder still holding the previous request's state. On the readiness engines
  nothing read the body at all (the resume registered no interest for that state) and the request
  ended in 408. The decoder and the body deadline now start before the handler runs; the bytes read
  with the headers are kept across the suspend and fed before the next read; the readiness resume
  registers the connection for reading (no interest while the body read is paused). On the
  completion engines a resume that also un-pauses the body read (`kl_http_request_resume_body`)
  no longer posts a receive behind the kept bytes before they are fed, which delivered them twice
  (or, with TLS, read over them). The kept bytes are delivered even while a pause is in effect
  (they are already off the connection); if the resume answers without awaiting the body, a later
  rejection drain runs them through the chunked decoder first, so its framing check starts in the
  right place. A reused
  connection slot no longer carries the previous request's body start time. The absolute body
  deadline (`body_timeout_ms`) no longer counts time spent suspended in a `KlAsyncOp`, which is the
  server's own work, not the client's upload.
- **A connection closed right after a nested `kl_async_complete` leaves the event loop.** A resume
  that suspended on a second op and completed it at once registered the connection's socket again;
  when the response then closed the connection, it was released while still registered. poll and
  WSAPoll kept the closed socket's entry (poll reports it on every wait, so the idle server could
  spin), and a reused descriptor number could reach the released slot. It is now taken out of the
  loop before the release.
- **A streaming handler that suspends from its body reader's `on_error` is not answered over.** When
  a body error resumed the handler and it started an async op, the server still wrote its own 413 or
  500 while the op was pending. That state is now honoured like a response the handler sent.
- **Completion server: TLS WebSocket output to a client that stops reading is bounded.** Every TLS
  write's ciphertext went from the engine's bounded ring onto the uncapped output queue at once, so
  a TLS WebSocket send never saw a full buffer: a client that stopped reading grew server memory
  without bound, and a single frame larger than the queue's bound was taken whole. A TLS WebSocket
  now has the bound a plaintext one has, checked before the frame is encrypted.
- **`kl_async_complete` inside the handler that suspended sends one response.** A handler that
  suspended and then completed before returning (the work could not be started, say) was driven
  twice: a second, empty response followed the real one on a keep-alive connection, and with
  `Connection: close` the slot was released twice, so two later connections shared it. The same
  holds inside a body reader's `on_data` and inside another op's `on_resume`.
- **`kl_async_cancel` closes the connection (behavior change).** Cancel, the documented way to fail
  a deadline, only retired the op: the connection stayed suspended, outside the loop and exempt from
  the idle sweep, until the server was freed, so each cancelled request leaked a slot and a socket
  until the server stopped accepting. A cancelled op's connection is now closed without a response,
  once, also when the cancel comes from inside the handler, `on_data` or another op's `on_resume`.
- **Windows: an ICMP unreachable no longer stops a datagram receiver.** Winsock reports an ICMP
  port-unreachable caused by an earlier send as `WSAECONNRESET` on the next receive (and
  network-unreachable as `WSAENETRESET`), even on an unconnected UDP socket. Keel took that as a
  fatal receive error and stopped the `KlDatagram` for good, on WSAPoll and IOCP alike. One
  unreachable nameserver (for example `127.0.0.1` with no local resolver) silenced the built-in DNS
  resolver, and any datagram server could be stopped by a spoofed datagram that made it reply to a
  closed port. A socket Keel prepares (`kl_datagram_socket_init`, and the resolver's own socket)
  now has these reports turned off (`SIO_UDP_CONNRESET` / `SIO_UDP_NETRESET`), and a receive that still meets one, on a socket adopted
  through `kl_datagram_init`, skips it and takes the next datagram (IOCP re-posts the receive). Any
  other receive error is still terminal.
- **POSIX: a connected datagram keeps receiving after an ICMP unreachable.** Linux and the BSDs queue
  an ICMP port, host or network unreachable caused by a send on a connected UDP socket as the socket
  error, and the next receive returns it (`ECONNREFUSED`, `EHOSTUNREACH`, `ENETUNREACH`). The datagram
  receiver took that as fatal on every POSIX backend (readiness, io_uring and pollcomp) and stopped for
  good, so a client connected to a peer that restarted, or a resolver connected to a nameserver that was
  briefly down, never heard from it again. The receive now consumes such a report and takes the next
  datagram (`recvmsg` and `recvmmsg` read again, yielding would-block after a bounded number of
  reports; io_uring re-posts the receive; pollcomp polls again). Any other receive error is still
  terminal.
- **A completion loop without datagram support refuses a `KlDatagram` instead of crashing.** The
  datagram slots of a completion provider (`post_dgram_recv`, `post_dgram_send`, `cancel_dgram`,
  `retire_dgram`) are optional, and a stream-only provider (the EFI integration built without
  datagrams, a custom provider) leaves them NULL. `kl_datagram_init` accepted such a loop anyway and
  called the NULL slot at the first receive. `kl_datagram_init`, `kl_datagram_init_ex` and
  `kl_datagram_socket_init` now fail with `KL_ERR_UNSUPPORTED` before taking the descriptor (and
  `kl_datagram_socket_init` before creating one), and the completion routers no longer call a missing
  slot: a post fails, a cancel does nothing, and the async client's connect fails cleanly on a
  provider without `post_connect`.
- **A UDP GSO group the kernel refuses is sent per segment instead of dropped.** Linux refuses a GSO
  send of more than 64 segments or a segment the path cannot carry with `EINVAL`, and one over the
  65507-byte UDP payload with `EMSGSIZE`. `kl_datagram_send_gso` fell back to per-segment sends only on
  `EOPNOTSUPP`; for these errors it dropped the whole group, so a large `kl_datagram_send_gso` call
  could lose every segment while reporting it accepted. A group over 64 segments or 65507 bytes now
  goes straight to per-segment sends, and any other refusal of one group sends that group per segment
  without turning GSO off for the next.
- **EFI integration: a server connection closed with a receive or send posted is released.** The
  EFI completion backend's cancel freed a connection's posted receive or send without completing it,
  but the HTTP server releases a connection only from the completion of the last operation it
  posted. Every connection closed while waiting for input (an idle keep-alive client timed out, a
  TLS handshake timeout) therefore kept its connection and its EFI socket slot for good, and with
  eight slots about seven idle clients left the firmware server unable to accept. A cancel now marks
  the posted operation, and the next drain delivers it once as a failed read or write; an operation
  left behind by an earlier connection on a reused handle is still dropped undelivered.
- **lwIP raw: an abort inside the send callback no longer leaves lwIP using the freed pcb.** When
  a file response's file came up short mid-transfer (a truncated file), or `tcp_write` failed hard,
  the send pump aborted the connection from inside lwIP's `tcp_sent` callback and the callback
  then returned success. lwIP skips its post-callback work only on `ERR_ABRT`, so it went on to
  touch the pcb it had just freed; lwIP's pools keep that memory mapped, so sanitizers did not
  see it. The callback now returns `ERR_ABRT` whenever the pump aborted, and the client connect
  callback that reported `ERR_ABRT` without aborting now aborts first.
- **lwIP raw: a connection with a send and a receive posted is released when it dies.** A peer
  reset (or a cancel) produced one failed completion per connection, reported as the send's, and
  suppressed the receive that was also posted, as during a TLS handshake, on WebSocket and HTTP/2,
  or with `Expect: 100-continue`. The server releases a connection only after its last posted op
  completes, so such a connection and its backend slot were never freed. Every posted op on a dead
  connection now completes on its own: the send with a failed write, the receive with a failed
  read, also after a cancel of a connection that is already dead. Nothing completes for an op
  that was not posted.
- **lwIP raw: closing a dead connection no longer tears down a new one on the same pcb.** An
  accepted connection's socket handle was its `tcp_pcb` pointer, and lwIP's pools give a freed
  pcb's address to the next accept. Closing a reset connection then found the new connection by
  that address and closed it, and the dead slot was never cleared. Accepted connections now get a
  slot handle (index plus generation) as their socket handle, which a later connection can never
  match. The raw backend's connection limit is 65535 as a result.
- **Completion server: TLS output written outside a request is sent at once.** On a completion
  loop a TLS write only reached the engine's output ring, which was flushed when the connection was
  next driven by input. A WebSocket auto-ping, a frame sent from a timer, or the drain's Close or
  GOAWAY then waited for the client to speak, so a client that only answered pings never got one and
  was closed as dead. Every TLS write on a completion loop now queues and starts sending its output.
- **Completion server: a graceful drain accepts no new connection.** A completion loop kept posting
  accepts during a drain, and served a client that connected after the stop (keeping the drain
  going). It now stops accepting when the drain begins, as readiness does, and closes a connection
  whose accept was already posted. This includes the lwIP raw and EFI integrations, whose backends
  accept on their own.
- **Completion server: a TLS stream written while its connection is suspended goes out.** A handler
  that started a stream, suspended, and wrote chunks from a timer (an event feed) had them held in
  the TLS engine until the connection resumed; readiness and plaintext send them as written, with
  the same bound on what a client that stops reading can hold.
- **A suspended connection that dies is cancelled.** On a completion loop a suspended connection
  whose send failed (its client reset) was released with its async op still registered: the op's
  `on_cancel` never ran, and the later `kl_async_complete` resumed a slot already back in the pool,
  or a new client's connection. Releasing a suspended connection now cancels its op.
- **WebSocket server: a frame sent from `on_close(1006)` fails (behavior change).** When a client
  went without a Close, or the server was freed with the WebSocket still open, `on_close` runs as the
  connection is released, and a frame sent from it was written to the connection being torn down. On a completion loop it was posted as a send whose
  completion arrived for a slot already back in the pool, and a failed one released that slot a
  second time. The connection is gone, so such a send now returns -1, and nothing is posted on a
  connection while it is released.
- **A failed `100 Continue` tells the body reader.** When the interim response could not be written
  the connection closed without calling the reader's `on_error`, unlike every other failure after
  the reader was created.
- **HTTP server: `100 Continue` is written in full, or the connection closes.** The interim response
  was written best-effort and its result ignored, so a write the socket or TLS engine refused dropped
  it. The client then waited for it, and with a real TLS engine the held record went out ahead of the
  response.
- **`kl_http_response_reset` keeps a pooled response's ownership mark.** A handler that reset its
  response and then streamed got a failed stream on a completion loop.
- **WebSocket server: the auto-ping no longer closes a slow but live client on a completion loop.**
  Without the drain, a completion-driven WebSocket refuses output once 1 MiB of it is unposted.
  The auto-ping queued its PING behind that backlog anyway, the write failed, and the failed send
  closed the connection at once, before the stall bound (the read timeout) could apply. No PING is
  now queued behind pending output: the interval stands in for one, the backlog moving answers it,
  and a backlog that does not move for the stall bound fails the connection as before. A PING goes
  out only with nothing queued ahead of it, and only bytes received answer it.
- **WebSocket client: `kl_ws_client_close` calls no callback.** When its Close frame could not be
  sent, close called `on_error` from inside the public call. An `on_error` that freed the
  connection freed it under the caller, and a caller doing `kl_ws_client_close(ws, ...)` then
  `kl_ws_client_free(ws)` freed it twice. The connection is still closed at once, but the error is
  now reported from the event loop (a 0 ms timer), which a free before it fires cancels.
- **HTTP/2 server: a request one field past the header cap is refused, not truncated.** When a
  request carried as many fields as KEEL keeps, an `:authority` and no `host` field, the last field
  the client sent was dropped silently to make room for the synthetic `host`. Such a stream, and
  one a session hands over with more fields than the cap, is now refused with 431, as an over-cap
  request is.
- **mbedTLS: every write fails after a refused shorter retry.** After a blocked write's retry with
  a shorter length was refused, mbedTLS still held the record built from the blocked write, so a
  later write flushed it and was acknowledged for bytes that never went out. The adapter now fails
  every write after that refusal, until `reset`.
- **DNS resolver: the internal entropy test hook checks the resolver's type.**
  `kl_dns_resolver_set_random` cast any `KlResolver` to the DNS resolver and wrote past the end of
  one that was not (a cache wrapper, a custom vtable). It now changes only a DNS resolver.
- **A handler that set a 1xx status sent it as a final response.** Since the status table was
  widened to every code, `kl_http_response_status(res, 103)` (or any 100-199) went out as a final
  response with `Content-Length` and a body. A client takes a 1xx as interim, so it waited for a
  final response that never came, or read the body as the next status line. A handler-set 1xx is
  sent as 500 again; `100 Continue` and the WebSocket `101` are written by their own paths.
- **PROXY protocol v1: fields must be separated by single spaces.** The header was split on runs of
  spaces, so doubled, leading and trailing separators were accepted; a NUL inside the line ended
  the parse early and whatever followed it up to the CRLF was consumed unchecked; and a port could
  have leading zeros. Each of these is now refused.
- **WebSocket client: a close that cannot be sent fails the connection.** When no Close frame could
  be written (no entropy for the frame mask, or a write error), `kl_ws_client_close` still left the
  client waiting in the closing state until the peer acted. It now fails the connection with an
  error at once.
- **Build: `getrandom` is not used on Android below API level 28,** where `<sys/random.h>` exists
  but does not declare it (the build failed under `-Werror`).
- **A redirect to an absolute path from a URL with no path kept the base's query or fragment.**
  `kl_url_resolve` ended the base URL's authority only at a `/`, so `/login` resolved against
  `http://example.com#top` gave `http://example.com#top/login`, which parses as the path `/`. The
  authority now ends at the first `/`, `?` or `#`, giving `http://example.com/login`.
- **The sync HTTP client no longer fails a request when a signal interrupts its wait.** Its
  readiness wait is a bare `poll()`, which returns EINTR when a signal lands (SIGCHLD, a profiler's
  SIGPROF), even for a handler installed with SA_RESTART on Linux. The request failed. An
  interrupted wait now counts as not ready yet: the client checks its deadline and waits again.
  Windows (WSAPoll) is unchanged.
- **DNS: a nameserver listed twice no longer drops its own answers.** A reply is matched to the
  nameserver it came from by address, and the first entry with that address was taken. With
  `nameserver 10.0.0.1` listed twice in resolv.conf, a retry sent to the second entry had its answer
  dropped as coming from the wrong server, so each such try cost a full timeout. A repeated
  nameserver is now kept once (a retry to the same server is no failover), and the attempt budget
  counts distinct servers.
- **DNS: a query that cannot get entropy ends the request instead of moving on to another name.**
  A query whose id, case pattern or cookie could not be drawn from the OS RNG is refused, and that
  refusal was taken like a search candidate that cannot be encoded: the resolver moved on to the
  next candidate and could answer for a different name than the one asked. A refusal for want of
  entropy now fails the request (`resolve()` returns NULL, or the callback gets `KL_ERR_DNS`); only
  an unencodable candidate is skipped.
- **mbedTLS: a write retried with a shorter length is refused.** After a write would block, mbedTLS
  holds a record built from the length it was given, and a retry flushes that record and reports the
  length it is called with. A retry with less would have only that much acknowledged, and the caller
  would send the rest again, duplicating bytes in the stream. Such a retry now fails the write (-1).
  A retry must pass at least the length just attempted, as KlDrain and every in-tree caller do;
  equal and longer retries are unchanged. The contract is documented in `keel_tls_mbedtls.h`.
- **Completion loops: a streamed response that is not a pooled connection's own is refused (memory
  safety).** A streamed response's writer took any response bound to a completion engine for the one
  embedded in a pooled connection and found "its" connection from the response's address. An HTTP/2
  stream's response is not inside a connection, so a streamed HTTP/2 response (SSE, `begin_stream`)
  on IOCP, io_uring or pollcomp read and wrote unrelated memory. The server now marks the response it
  embeds (the otherwise unused `KlHttpResponse.stream_inflight` field), and any other response is
  refused.
- **Completion loops: long transfers that keep moving are no longer cut off.** A streamed response
  closes once its queued output is out, and that close was timed against `read_timeout_ms` before
  send progress was counted, so a long streamed download was released mid-transfer. The output queue
  now posts at most 256 KiB per send (each part completes, so progress shows on every backend, and the
  backend's copy stays small), and pollcomp and IOCP count file bytes sent zero-copy as progress.
- **Completion loops: WebSocket output to a client that stops reading is bounded.** Every frame went
  onto the connection's output queue, which took everything, so a client that never read its frames
  grew server memory without bound. Past 1 MiB queued, a send is refused as would-block, as a full
  socket is on readiness: the WebSocket drain keeps the frame within its own limit, or the send fails.
  Without a drain, a single frame that would take more than 1 MiB of unsent output now fails and the
  connection closes, where it used to be queued whole (behavior change); enable the drain
  (`kl_ws_server_enable_drain`) to send larger frames.
- **Completion loops: a failed send post no longer leaves its bytes queued, a graceful drain no
  longer resumes accepting, and an accept back-off wakes the loop on time.**
- **WebSocket auto-ping: a client taking a large backlog is no longer failed as dead.** A ping
  queued behind a backlog of frames cannot be answered until the client has read that far, and on
  a completion loop the server posts no receive while the connection's output is queued, so even a
  PONG it sent is not read. The auto-ping counted only bytes received as an answer: a live client
  slowly reading a backlog longer than one interval was sent Close 1001 and closed. A ping sent
  behind queued output now counts that output moving (bytes a completion engine's sends moved, or
  the drain flushed onto a readiness socket) as the answer, and pings again. A backlog that does not
  move is given the server's read timeout before the peer is taken for dead, since a slow reader can
  spend seconds on what a full socket send buffer already holds, none of which shows as progress.
  A ping sent with nothing ahead of it is still answered only by bytes received, as before (its own
  send is never an answer). On IOCP an overlapped send completes whole, so its progress shows only
  when it completes.
- **HTTP/2 server: a long download is no longer timed out while its response is going out.** KEEL
  forgets a stream once its response is submitted, so with no stream left and nothing the session
  still wanted to write, the idle sweep took the connection for idle, and the idle clock moved only
  on reads. A download that took longer than the read timeout was closed once its last bytes
  reached the kernel (readiness), or as soon as the session had handed all its DATA to the output
  queue (completion). Output the session moves is now activity: each send that moves bytes restarts
  the idle clock, and on a completion loop the sweep counts send progress for HTTP/2 connections as
  it does for HTTP/1.1 ones.
- **HTTP/2 server: an idle connection is closed with a GOAWAY.** The idle sweep closed an idle
  HTTP/2 connection without one, so the client could not tell the close from a failure (RFC 9113
  6.8 says an endpoint SHOULD send GOAWAY before closing). The sweep now submits a graceful GOAWAY
  and flushes it first; on a completion loop the connection closes once the GOAWAY is out.
- **HTTP/2 server: a graceful shutdown closes each connection as soon as its session is done.**
  After the drain's GOAWAY, a session with no stream left wants neither read nor write, and the
  connection should close. That was checked only after a read, so a connection whose last response
  finished on write readiness, or that was already idle, stayed open until the idle timeout or the
  drain deadline, and the shutdown waited out its whole deadline. The check now also runs after a
  write-readiness flush and in the sweep, which closes a done session at once.
- **HTTP/2 server: the Host field made from `:authority` is no longer dropped at the field cap.** A
  request with `KL_MAX_HEADERS` regular fields, an `:authority` and no `host` field lost the
  synthetic `host` field the server adds for handlers, silently. It now keeps a slot of its own: at
  the cap, the last regular field gives way.
- **nghttp2 server adapter: request trailers are a header list of their own.** The header-list
  budget (`SETTINGS_MAX_HEADER_LIST_SIZE`) and the field cap carried over from the request's
  headers into its trailers, so a request whose headers and trailers each fit was reset. Each
  header block now starts its own budget (RFC 9113 6.5.2); trailer fields are not stored (KEEL
  takes no trailers), so the field cap stays the request block's.
- **nghttp2 client adapter: pseudo-header fields count toward the response header-list budget.**
  `:status` returned before it was counted, so a response could exceed the client's header-list
  limit by its pseudo-header fields. Every field now counts (RFC 9113 6.5.2).
- **Completion server: a failed accept post could crash the server.** When the next accept could not
  be posted, the listener returned its credit through the pool's release hook. The HTTP server's
  release hook announces the free slot, and that re-entered the listener while it was still
  listening: it posted again, failed again, and recursed until the stack overflowed. This happened
  on a server whose accept posts kept failing, for example one out of descriptors. Returning a failed
  post's credit no longer re-enters the listener; it posts again on the next sweep.
- **Completion server: a failed accept post no longer stops all accepts.** On a completion loop
  (IOCP, io_uring, pollcomp), posting the next accept can fail for a moment: no memory for the op,
  a full submission queue, a `WSASocketW` or AcceptEx call that fails, for example because a queued
  connection was reset before AcceptEx took it. The listener treated any such failure as a broken
  listen socket and closed. The server kept running and never accepted another connection. An arm
  hook can now report a transient failure (`KL_LISTENER_ARM_RETRY`). The listener then returns the
  credit and pauses, and the server's sweep posts again on its next tick.
- **Status codes missing from the server's table were sent as 500.** The HTTP/1 status line came
  from a fixed table of common codes, and any other code (412, 416, 426, 451, 501, ...) went out as
  `500 Internal Server Error`. Every registered code now has its reason phrase, and any other code
  from 100 to 599 is sent as itself with an empty reason phrase, which HTTP/1.1 allows. Only a value
  outside 100-599 is still sent as 500.
- **A route registered without a handler crashed the server on its first request.**
  `kl_http_router_add` (and `kl_http_server_route` and the streaming variants built on it) accepted
  a NULL handler, which the first matching request called. It now returns -1. WebSocket routes,
  which carried a NULL handler, now carry one that answers 404 when the request is not upgraded (an
  HTTP/2 stream on the route, as before, or a synthetic router dispatch, which crashed).
- **A failed compression header append left Content-Encoding on an uncompressed body.**
  `kl_http_response_body_compress` and `kl_http_compress_stream_begin` added `Content-Encoding` and
  then `Vary`; when the `Vary` append failed (out of memory) they returned -1 with `Content-Encoding`
  already in the header block, so a caller that then sent the body as is labelled plain bytes as
  compressed. The two headers are now added as a pair: on failure the header block is left as it was
  before the call.
- **Completion loops: a long download that keeps moving is no longer cut off at the read timeout.**
  A buffered or file response is one send op until all of it is out: the engine re-posts the rest
  of a partial send itself and reports nothing until the end. The idle clock only moved when the
  whole response completed, so on io_uring and pollcomp a download that took longer than
  `read_timeout_ms` (30 s by default) was cut off however steadily the client read. The engines now
  count the bytes each posted send moves (`KlStream.send_progress`), and the idle sweep treats any
  movement as activity. A client that stops reading is still timed out.
- **IOCP: a failed or cancelled send is no longer re-posted.** A send that completed with an error,
  or was aborted by the cancel at close after moving some bytes, was re-posted for the rest. To a
  client that had stopped reading, that op never completed, so the closing connection never gave
  back its slot. The send's own status is now checked: a failed send is reported as failed and never
  re-posted.
- **A signal ended `kl_event_ctx_run` loops on epoll, kqueue and poll.** A signal that arrived
  while the loop waited (SIGCHLD, a profiler's SIGPROF) made the wait fail with EINTR, which
  `kl_event_wait` and `kl_event_ctx_run` returned as -1, so a caller's
  `while (kl_event_ctx_run(...) >= 0)` loop stopped. An interrupted wait now returns 0, a tick with
  no events, as io_uring already did; due timers still fire.
- **A server out of file descriptors spun at full CPU.** When `accept()` failed with EMFILE,
  ENFILE, ENOBUFS or ENOMEM, the connection stayed queued and the listen socket stayed ready, so
  the loop retried at once and failed again without pause: readiness backends woke on the listen
  socket every tick (logging each failure), io_uring re-posted the accept immediately, and pollcomp
  kept the accept op and completed it on every poll. Accepting now pauses for 100 ms and then
  resumes, so a server at its descriptor limit idles until one frees and then serves the queued
  connection. Other accept failures (a peer that reset) still retry at once.
- **IOCP: the TransmitFile chunk size was read from the environment.** The library read
  `KEEL_IOCP_TF_CHUNK`, a test seam, in every build, so the environment of a production process
  could shrink each TransmitFile call to a single byte. Only a test build of the IOCP backend
  (`-DKEEL_IOCP_TEST_HOOKS`, linked into `smoke-iocp`) reads it now.
- **WebSocket server: NULL arguments to the public API crashed.** `kl_ws_server_config_init(NULL)`
  wrote through the pointer, `kl_http_server_ws_upgrade` crashed on a NULL server and registered a
  dead route for a NULL config, and the send functions read through NULL data given a nonzero length.
  `kl_ws_server_config_init(NULL)` is now a no-op, and the others return -1.
- **Internal: write-only fields removed.** The WebSocket server's recorded close code, and the HTTP/2
  server stream's `headers_done` and `body_done` flags, were set and never read. They are gone; both
  structs are internal, so the public API is unchanged.
- **miniz: a streamed gzip response arrived corrupt once its last block passed 4 KiB.** The
  streaming compressor's finishing call ran the deflater once with a 4 KiB output buffer, so the rest
  of a larger final block stayed inside it and the gzip trailer followed an incomplete stream: any
  streamed compressed response of roughly 15 KiB of text or more could not be decoded. It now drains
  the deflater until the stream is done. Also, the decompressor no longer accepts bytes after the gzip
  trailer (trailing garbage, or a second member it does not read) as part of a verified body.
- **The sync client's `timeout_ms` restarted with every read.** It was a per-wait timeout, so interim
  1xx responses or a server trickling its response a byte at a time held the call open for as long
  as the server kept it up. `timeout_ms` is now one deadline over the whole request, measured from
  the call, as it already was for the async client. **Behavior change:** a sync download that keeps
  moving but takes longer than `timeout_ms` in total now fails with `KL_ERR_TIMEOUT`; raise
  `timeout_ms` for long transfers.
- **The HTTP client tried only the first address a name resolved to.** The sync client always, and
  the async client with `system_dns` (and on freestanding builds without a resolver), connected to
  the first address alone, so a host whose first address refused or did not answer (often `::1` for
  `localhost`, or a broken IPv6 route) failed with `KL_ERR_CONNECT` though another address would
  have worked. The sync client now tries each address in turn, giving each an equal share of the
  time left; the async client races the list with Happy Eyeballs, as it does for a resolver's.
- **A custom resolver's socket type became the HTTP connection's.** The async client opened its
  connection with the `ai_socktype` / `ai_protocol` from the resolver's result, so a resolver that
  reported a datagram type got a UDP socket and a request that never completed. The connection is
  now always TCP.
- **The redirect API checked its arguments less than the client does.** `kl_http_redirect_request`
  and `_pooled` accepted a negative header count or a NULL header array (and walked it), silently
  dropped headers past `KL_HTTP_CLIENT_MAX_REQ_HEADERS`, and returned -1 for a bad allocator, URL,
  method or pool without touching `*resp`, so its `error` was whatever the caller left there. The
  header arguments are now checked as the client checks them, and every refusal leaves `*resp` zeroed
  with `error` set (`KL_ERR_INVALID_ARG`, or `KL_ERR_URL` for a URL too long). `kl_http_redirect_start`
  and `_start_pooled` return NULL for the same bad header arguments.
- **URL parsing let a `?`, `#`, space or control byte through.** `kl_url_parse` ended the authority
  only at `:` or `/`, so in `http://host?q` or `http://host#f` the query or fragment became part of
  the host name; a fragment went out in the request target; a space, tab or other control byte in
  the path reached the request line (only CR and LF were refused); and `HTTP://` was an unsupported
  scheme. The authority now ends at `/`, `?` or `#`; the path stops at the fragment; a space or
  control byte in the host or path is refused; and schemes match in any case (also in
  `kl_url_resolve`). A query with no path before it (`http://host?q`) is refused, since its target
  `/?q` is not a span of the caller's string. Relative references (`../x`) are still not resolved.
- **The proxy CONNECT reply was checked by three digits.** Any reply whose bytes 9 to 11 were `200`
  after `HTTP/1.` opened the tunnel, so `HTTP/1.1 2000` or `HTTP/1.1X200` passed, and a `2xx` other
  than 200 failed. The reply now needs a whole status line (`HTTP/1.` digit, space, three-digit code,
  then a space or the end of the line), and any 2xx opens the tunnel (RFC 9110 9.3.6).
- **`kl_http_client_pool_free` left the pool's `capacity` over a freed table.** A later call on the
  freed pool walked `capacity` slots of a NULL table. `capacity` is now 0 after a free.
- **DNS: SERVFAIL, NOTIMP and REFUSED now fail over to the next nameserver.** Such an answer ended
  the query for that address family at once, as if the name had no address, so one broken or
  misconfigured nameserver failed every lookup even when the next one in `resolv.conf` would have
  answered. These rcodes now move the query on to the next nameserver, as a timeout does, and the
  lookup fails only once every try is spent. NXDOMAIN still ends the lookup immediately.
- **DNS: a search-list candidate that cannot be queried is skipped.** A candidate name that does not
  encode as a query (for example, a search domain with a label over 63 bytes) stopped the whole
  lookup: `resolve()` returned NULL when it came first, and the lookup failed when it was reached
  later. The resolver now moves on to the next candidate and fails only when none can be queried.
- **Completion loops: a finished rejection drain held its slot, and a graceful stop could cut queued
  TLS output.** A rejected client that sent the rest of its declared body and kept the connection
  open held its slot until the drain deadline on io_uring, IOCP and pollcomp; the drain now ends once
  the framing is complete and a receive comes back short (nothing more queued), as on readiness. And
  the shutdown drain counted a connection closing once its queued TLS output was out (a response, a
  WebSocket Close, an HTTP/2 GOAWAY) as idle, so a graceful stop could end under that send; a
  connection with operations in flight now counts as active.
- **A streaming gzip response with no body failed as a decompression error.** The miniz backend
  (since the truncated-header check) failed the final call of a gzip stream that had received
  nothing at all, which a streaming client makes at the end of every response with
  `Content-Encoding: gzip`: a HEAD, a 204, a 304 or an empty 200 then failed with `KL_ERR_COMPRESS`.
  A stream with no bytes now ends cleanly; one that ends inside its header still fails.
- **A rejected upload whose client went quiet could hang a completion-loop server.** After a
  rejection (a 413), the idle sweep read the connection's socket synchronously to drain the rest of
  the upload. On io_uring the accepted sockets are blocking, so a client that then sent nothing more
  but kept the connection open parked the whole server in that read; with TLS the read also took the
  client's ciphertext away from the engine, so the 413 itself never arrived. On a completion loop the
  posted receive now does the draining and the sweep only enforces the deadline. Related, on completion
  loops: a receive completing on a connection the sweep had only cancelled (an IOCP race) no longer
  leaks the slot; a response queued after a long async suspension is no longer cancelled at once by a
  stale idle clock; and a client that half-closes while its final TLS response is still queued gets it.
- **Edge cases found re-auditing the previous round.** An HTTP/2 response no longer carries
  `Upgrade`, `Proxy-Connection` or `TE` (only `Connection`, `Transfer-Encoding` and `Keep-Alive` were
  dropped): clients reset a stream that has them, and stream 1 of an h2c upgrade now carries the
  HTTP/1.1 middleware's headers. A gzip body that ends inside its own header is rejected at end of
  input instead of accepted as empty. When a legacy streaming handler's response came from the body
  reader's `on_error` (a failed head copy), a 500 no longer follows it. `kl_http_server_run` stopped by
  an error (a failed event wait) now returns -1 and clears `running`. A file `sendfile` interrupted
  before sending anything is retried instead of cutting the response. The IOCP watcher retry count
  saturates. The lwIP NO_SYS engine sleeps at most 10 ms per idle drain, so its timers keep running.
  Documented: an HTTP/2 session's `upgrade` runs before the 101 and must not send, and a file response's
  descriptor must be binary on Windows.
- **gzip responses over a few KB failed to decompress (miniz streaming decompressor).** The miniz
  backend's streaming `dfeed` decompressed into a 4 KiB buffer used as a wrapping dictionary that
  restarted at every call, but deflate matches reach 32 KiB back: any match more than 4 KiB back read
  garbage and the CRC check failed. Ordinary HTML and JSON repeat at such distances. Since the
  buffered client path started decompressing through `dfeed` (to bound inflation while it happens),
  this hit every buffered gzip response, not only streaming ones. The decompressor now keeps a 32 KiB
  dictionary ring across calls, and also drains output still held when its input runs out.
- **The WebSocket and HTTP/2 clients wrote the authority wrongly, and AF_UNIX requests sent
  `Host: localhost:0`.** The WebSocket upgrade's `Host` dropped a non-default port and the brackets of
  an IPv6 literal (`ws://[::1]:9000/` sent `Host: ::1`), and the HTTP/2 client's `:authority` did not
  bracket IPv6 (`::1:8443`). The HTTP client's own fix appended the URL's port to an `http+unix`
  request, whose port is 0. All three clients now share one builder: IPv6 bracketed, the port only
  when it is not the scheme's default, and no port for a socket path.
- **An h2c upgrade dropped what the HTTP/1.1 middleware set, and a WebSocket server could pong after
  its Close.** The HTTP/2 stream that answers an `Upgrade: h2c` request was built fresh, so the
  pre-body middleware's `req->ctx` and the response headers it had added (CORS, for one) were lost on
  the upgraded response; both are now carried over to stream 1. And a Ping that arrived after the
  server had sent its Close (or stopped sending after a cut frame) was still answered with a Pong,
  a data frame after the Close (RFC 6455 §5.5.1) or a frame after a broken one; it is no longer
  answered once the server has stopped sending.
- **On a completion loop, TLS output could stall every connection, and a rejection over TLS lost
  its response.** TLS ciphertext was pushed with a synchronous send on the loop thread, so a client
  that stopped reading a large TLS response (a stream, WebSocket or HTTP/2 output, the handshake)
  blocked every connection on the loop: indefinitely on IOCP and io_uring, whose accepted sockets
  are blocking, and up to 30 s per stall on pollcomp. And a request rejected on a TLS connection
  (an over-limit body, a refused reader, a malformed chunk) had its 413 written into the TLS
  engine's buffer and the socket half-closed before that buffer was sent, so the client saw only
  FIN. All TLS output on a completion loop now leaves through one per-connection queue of
  overlapped sends, in order, one at a time; a response completes, the drain half-closes and a
  connection closes only once its queued output is out.
- **HTTP client decompression and HEAD reuse.** The bounded decompression path (any
  `max_response_size`) passed the whole body to `dfeed` with `flush=1`, where `decompress.h` has the
  final call carry no data, so a backend that holds the contract refused the response. It now feeds
  the body with `flush=0` and finishes with an empty `flush=1` call. And a keep-alive HEAD response
  with neither Content-Length nor chunked encoding was dropped from the pool: the llhttp response
  parser asked whether to keep the connection before llhttp knew the response had no body.
- **Server start-up and body-read edge cases.** `kl_http_server_run` sets `running` before the bind
  (so a stop during start-up is not lost), but a start-up that then failed returned -1 with
  `running` still set; it is cleared again. A streaming-async handler that suspended before its
  body was read could later read the body over the request head its `req` still pointed at; the
  head is now kept before the handler runs. When keeping the head could not allocate, the body
  reader was dropped with only `destroy`; it now gets `on_error` first, as on any other failure
  mid-body. `kl_http_request_pause_body` now documents that over TLS on a readiness backend the rest
  of the record already decrypted is still delivered (at most one TLS record).
- **An HTTP/2 client request issued from `on_resp` re-entered the session.** `on_resp` runs inside
  the session's receive (nghttp2's stream-close callback during `mem_recv`), and
  `kl_http2_client_request` flushed the session right there, re-entering its send from inside its
  receive, which nghttp2 does not support. Issuing the next request from `on_resp` (the common
  pattern) could mis-process later frames in the same batch. A request issued inside a client
  callback is now flushed once the session call has returned.
- **HTTP/2 and WebSocket edge cases.** An HTTP/2 HEAD whose response fell back to a 500 (a
  streaming body, an oversized or unreadable file) was sent the error text as a body; it now gets
  headers only. An HTTP/2 file response whose file was shorter than its declared size (it shrank
  after the handler sized it) went out as a complete 200 with the short body, which the client
  could not tell from a whole one (no content-length); it is now a 500. A WebSocket server frame the
  drain cut short (over `max_size`, or a socket error) left the connection open with no close
  scheduled, though every later send failed; it now closes, as when the direct path cuts a frame.
  And the WebSocket client's drain writer took a TLS write error for a full socket when an earlier
  call had left `EAGAIN` in `errno`, so the client stalled instead of failing; would-block is now
  asked of the socket provider, and only for a plaintext write.
- **Engine edge cases.** `kl_timer_next_timeout` with `max_ms = -1` (no cap) returned a negative
  timeout for a timer more than about 24.8 days out; it now clamps to `INT_MAX`. A datagram receive
  in batch mode (`recvmmsg`) refilled from the socket until the kernel had nothing, so one readable
  event under a flood never returned to timers and other sockets; it is now bounded like the serial
  path (64 datagrams, then only what the batch already holds). And on macOS a `sendfile` interrupted
  by a signal (EINTR) after sending part of the file returned -1, so a caller that retried sent
  those bytes again; the partial count is now returned.
- **HTTP/2 h2c upgrade refusals and uploads after an early response.** A session that refused an
  h2c upgrade's HTTP2-Settings (a value out of range, more settings than the nghttp2 adapter takes)
  was asked only after the 101 was written, so the connection then closed with no response at all;
  the session is now asked first, and a refusal answers the request over HTTP/1.1. And after a
  response that ended a stream the client was still uploading (a 413 for an over-limit body), the
  nghttp2 adapter never reset the stream, and nghttp2 kept opening the flow-control windows, so the
  server received and discarded the client's whole upload; it now sends RST_STREAM(NO_ERROR)
  (RFC 9113 §8.1), and the upload stops at the window.
- **A stop during server start-up was lost, and the server ran on.** `kl_http_server_run` bound the
  socket, published the port and logged "listening" before it marked the server running, so a
  `kl_http_server_stop` from another thread (or the SIGTERM/SIGINT handler) in that window was
  overwritten: the loop kept going, and a caller joining the server thread waited forever. The
  server is now marked running before anything else can see it start.
- **A full send buffer ended a plaintext HTTP/2 server connection.** The server's socket writer
  returned the socket's -1 when a send would block, and the session treats any -1 from its send
  callback as fatal, so a slow reader of a large response lost the whole connection (every stream on
  it). A would-block on plaintext is now reported as "nothing sent yet", as TLS already reports
  WANT_WRITE: the session keeps the bytes and WRITE interest sends them once the socket drains.
- **macOS: a large file response was cut short and reported sent.** When the socket's send buffer was
  full, the Darwin `sendfile` wrapper returned 0 for "nothing sent, would block", and every caller
  reads 0 as end of file: the response stopped part way and the connection carried on as if it had
  completed. A would-block with nothing sent is now reported as one, so the send resumes when the
  socket drains.
- **The nghttp2 adapters leaked the state of streams still open at teardown.** Destroying a client
  or server session freed nghttp2's own session but not the per-stream state the adapter had
  allocated for streams that had not closed (a connection dropped mid-request, a queued response).
  Each adapter now tracks its live streams and frees them when the session is destroyed.
- **pollcomp: a large TLS stream to a slow reader was cut short.** Flushing TLS output on the
  completion server gave up when the socket would block, so a streamed response larger than the
  socket buffers lost its tail when the client read slowly. The flush now waits for the socket to
  become writable (bounded) and carries on.
- **A `wss://` handshake could hang on a large 101.** A 101 response larger than the first read but
  inside one TLS record left the rest of it held in the TLS engine, and the client waited for socket
  readiness that never came (there is no handshake timeout). The handshake now drains what TLS holds,
  and frames that arrive in the same record as the 101 are processed at once.
- **A WebSocket server frame cut short by a full socket desynced the stream.** Without the drain
  (`kl_ws_server_enable_drain`), a send that the socket took only part of returned an error but left
  the connection open; the next send, once the client had read and the socket had room, started a
  frame header inside the cut frame's payload, and the client parsed garbage. After a cut frame the
  connection now only closes: further sends fail, and it is closed at once.
- **The HTTP/2 client could stall a large request body, and could be freed under its own flush.**
  When the socket took only part of the session's output, the rest stayed buffered in the session
  while the client watched only for READ, so a body larger than the send buffer could stall against
  a peer that sends nothing. The client now asks for WRITE while output is held back and flushes when
  the socket drains. Separately, `kl_http2_client_request` flushed outside the client's event guard,
  so an `on_resp` that called `kl_http2_client_free` during that flush destroyed the session under
  it; the free is now deferred until the flush returns.
- **The HTTP/2 client reported a 1xx in place of the final response.** nghttp2 delivers the final
  response that follows a `103 Early Hints` as a further HEADERS block, which the nghttp2 client
  adapter did not report, while it kept appending headers across blocks: after `103` then `200`, the
  client reported status 103 with the 200's body. The adapter now reports the first final (2xx and
  up) response, with that response's headers only.
- **One HTTP/2 stream's body limit ended the whole connection.** A request body over
  `max_body_size`, or a body reader refusing data, was reported to the session as a fatal error: no
  413 was sent, and every other stream multiplexed on the connection died with it. The stream is now
  answered 413 and closed on its own; the connection and its other streams carry on.
- **Substrate Lows (seventeenth audit).**
  - **A redirect from one AF_UNIX socket to another kept the caller's credentials.** Both URLs have
    no host or port, which the origin check compared as equal; the socket path is now the origin, so
    `Authorization` and `Cookie` are dropped between different sockets.
  - **A timer delay near `UINT64_MAX` wrapped and fired at once.** The deadline now saturates.
  - **Multicast calls on a closed datagram** handed the provider an invalid descriptor and reported
    `KL_ERR_IO`; they now report `KL_ERR_INVALID_ARG` with no provider call, as the other calls do.
  - **An AF_UNIX peer path could include stale bytes** past the length the kernel returned.
  - **One readable datagram socket could hold the loop.** A readiness receive now delivers at most
    64 datagrams per event and returns to the loop; the rest follow on the next ticks.
  - **A Windows named-pipe name with `.` or `..` segments passed the locality check.** Win32
    collapses them before the open, so `\.\pipe\..\UNC\host\pipe\x` reached a remote pipe. Such
    names (and `/`) are now refused.
  - **The Windows wakeup pair kept Nagle on**, so a signal could wait for a delayed ACK (up to
    ~200 ms). It now sets `TCP_NODELAY`.
- **An early rejection of a keep-alive request could be cut off by a client that over-sent.** When
  pre-body middleware rejected a request (401, 413, 415), the server counted the bytes already read
  past the headers only up to Content-Length, so a client that sent more than it declared was not
  seen to have done so: the connection then closed on unread bytes and the client could get a reset
  instead of the response. The bytes are now counted as they are, and the over-send is drained.
- **Completion server body reads (seventeenth audit).**
  - **A slow but steady upload was timed out.** On a completion loop a connection's activity time
    was refreshed only when a request began, so an upload that kept sending, but took longer than the
    idle timeout in all, was closed mid-body. Every completed read and write now counts as activity.
  - **Pausing and resuming in `on_data` could corrupt the body.** A resume from inside the body
    drive posted a second receive while the drive was still delivering the first, so bytes could
    arrive out of order or twice. The drive now finishes what it holds before a new receive is posted,
    and only one receive is ever in flight.
  - **A paused TLS body did not stay paused.** The TLS body loop kept decrypting and delivering
    records already held by the TLS engine after the reader paused. It now stops at the pause.
  - **A finished plaintext stream on a completion loop could hold its slot.** The timeout sweep now
    releases a sending, drain-enabled stream that has nothing left in flight.
- **HTTP server Lows (seventeenth audit).**
  - **A body rejected inside the bytes read with the headers closed the connection with no
    response.** A reader refusing data, an over-limit body or a malformed chunk in that leftover got
    no 413 and no drain, unlike the same rejection a read later. It is now answered 413, the same way.
  - **CORS: `Vary: Origin` was sent only when the origin was allowed.** Responses to a missing or
    disallowed Origin vary by Origin too, so a cache could serve an allowed origin's response to
    another. With an allowlist configured, every response now carries `Vary: Origin`.
  - **A HEAD stream never finished.** `kl_http_response_end_stream` returned early for HEAD without
    marking the stream ended, so a streamed HEAD response stayed in SENDING.
  - **`kl_http_server_init` leaked the PROXY-protocol trust list** on every failure after building
    it.
- **HTTP client Lows (seventeenth audit).**
  - **The Host header and request target lost the port and the IPv6 brackets.** A URL with a
    non-default port sent `Host:` without it, and an IPv6 literal went out unbracketed in `Host`,
    the absolute-form target sent to a proxy, and `CONNECT` (`[::1]:8080` became `::1`). All of them
    now carry the authority as RFC 9110 7.2 writes it.
  - **An HTTP/1.0 response without keep-alive was pooled.** The pool decided reuse from the
    `Connection` header alone, so a 1.0 server that closes after each response had its closed
    connection handed to the next request. `KlHttpClientResponse` gains `closes` (appended), set
    when the server will close the connection after this response (llhttp's keep-alive verdict, which
    covers the version), and the pool keeps no such connection.
  - **An async request with an error already waiting kept acting on socket events.** Between an
    error being recorded and its deferred report, the request's socket watcher stayed live, and an
    event could run the state machine again (starting a second TLS session, leaking the first). The
    watcher now ignores events while a completion is pending.
  - **An async redirect hop that completed inside its own start wrote to a freed client.** When the
    hop's client could not defer an error (no memory for its timer), it completed inline, before the
    redirect client recorded it; an `on_done` that freed the redirect client was followed by a write
    into it. The completion is now held until the hop is recorded. On the first hop the start fails
    instead (`NULL`, no callback), as `kl_http_client_start` does.
- **WebSocket and HTTP/2 Lows (seventeenth audit).**
  - **An HTTP/2 HEAD response carried a body.** The server sent the handler's body in DATA frames,
    which a strict client treats as a protocol error. HEAD now sends the headers only, as HTTP/1.1
    does.
  - **An h2c Upgrade ran the pre-body middleware twice** (once for the HTTP/1.1 request, again for
    its stream 1), so a rate limiter or audit log counted the request twice. Stream 1 of an upgrade
    no longer runs it again.
  - **An h2c Upgrade was honoured over TLS.** h2c is cleartext only (RFC 7540 3.2); over TLS the
    `Upgrade` is now ignored and the request served as HTTP/1.1.
  - **A malformed `HTTP2-Settings` was found only after the 101.** Its shape (base64url of whole
    settings) is now checked first, so a bad one is declined over HTTP/1.1.
  - **A bodiless HTTP/2 request met a body reader that needed a body.** With no content-length the
    route's reader was made at HEADERS time even when the request ended there, and a reader that
    needs a body (a multipart reader without a Content-Type) answered 415. Without a content-length
    the reader is now made on the first DATA frame.
  - **The HTTP/2 server leaked live streams when setting up a connection failed part way** (the
    prior-knowledge path), and the nghttp2 server adapter left a stream it could not take with
    neither a response nor a reset (it now resets it with INTERNAL_ERROR). A partial out-of-memory
    failure growing its header arrays freed them at the wrong size.
  - **The nghttp2 client adapter sent `:scheme https` on cleartext h2c**, and dropped a response
    header it could not store without saying so (the stream is now reset). `KlHttp2ClientSession`
    gains `keel_cleartext` (appended, Keel-managed) so an adapter can tell.
  - **The WebSocket client left a close echo in TLS until the next socket event**, and both clients
    called `tls->pending` without checking the backend provides it. The server's buffered WebSocket
    writer read a stale `errno` after a TLS write error.
- **Engine and DNS Lows (seventeenth audit).**
  - **A file response shorter than its declared length was reported sent** on readiness, pollcomp
    and io_uring (the file shrank after the handler sized it), leaving a keep-alive connection open
    with the body short of its Content-Length. The connection now closes, as on IOCP.
  - **IOCP: a transient watcher re-post failure marked the socket dead**, and a healthy socket was
    then reported ready on every drain (a busy loop). Out-of-buffers and similar errors are now
    retried on each drain, with the loop's wait capped at 10 ms while a retry is pending, for as long
    as the pressure lasts; only a permanent error (a reset or closed socket) marks the watcher dead.
  - **DNS: a cookie-less truncated reply from a server known to send cookies forced the TCP
    fallback.** The cookie check now runs before the truncation branch.
- **A paused request body poisoned, or leaked, its connection slot.** `kl_http_request_pause_body`
  set a flag on the connection that nothing cleared, so after that client left, the next connection
  given the same pool slot started paused, and its upload stalled until the body timeout answered
  408. On a completion loop (io_uring, IOCP, pollcomp) it was worse: nothing is posted while a body
  read is paused, so when the timeout sweep tried to reclaim the connection by cancelling its pending
  op, there was none, and the slot, socket and accept credit were never released. A client could
  exhaust the pool one slot at a time. The pause is now cleared with the rest of the per-request
  state, and the sweep releases a timed-out completion connection that has nothing posted directly.
- **`kl_datagram_send` used freed memory after a teardown from `on_drain`.** On a readiness loop, a
  send that flushes queued datagrams can empty the queue, which fires `on_drain` inside the call. A
  teardown (or a close whose `on_close` frees the datagram) requested there ran when the send core let
  go, and the facade then updated the datagram's WRITE interest through the freed core. The batch and
  GSO sends already held the datagram across the whole call; the single send now does too, so the
  teardown runs after it, once.
- **HTTPS, WSS and HTTP/2-over-TLS servers dropped connections when a TLS record arrived in
  pieces.** On a real network a TLS record often spans several TCP segments, so a readable event can
  carry part of one. The TLS engine buffers it and `read()` returns 0, which the `KlTls` contract
  defines as WANT_READ (-1 is error or close). On readiness loops (epoll, kqueue, poll, WSAPoll), the
  HTTP/1 server's header and body reads, the WebSocket server and the HTTP/2 server read that 0 as end
  of stream and closed the connection, mid-request or mid-message. Loopback tests rarely split a
  record. A 0 on a TLS connection now means wait for the rest. The WebSocket server also drains
  plaintext the engine already holds (`tls->pending()`), as the HTTP/1 and HTTP/2 servers do: a record
  larger than its 8 KiB read buffer used to wait for the peer's next send. Completion loops take a
  separate TLS path and were not affected.

- **Keel's TLS clients failed or stalled when a record did not arrive, or leave, in one piece.**
  The same `KlTls` contract (0 = WANT_READ / WANT_WRITE, -1 = error or close) was misread by the
  clients.
  - The async HTTP client failed a request with `KL_ERR_IO` when a write found the socket's send buffer
    full, so a TLS upload larger than that buffer failed outright.
  - The WebSocket client closed when part of a record arrived, during the handshake ("connection closed
    during handshake") or after it.
  - The HTTP/2 client did the same ("connection closed").
  - The sync client polled the socket while the TLS engine still held plaintext, so a response record
    larger than its 8 KiB read buffer waited until `timeout_ms` and failed. A connection it took from
    the pool came back non-blocking, so a split record read as end of stream, failing or truncating
    the response.
  - On TLS, the WebSocket and HTTP/2 clients also checked a -1 against a stale `errno`, so a peer's
    clean close could look like would-block and leave them waiting.

  A 0 on TLS now means wait or poll again in every client, a TLS -1 is a close or an error (with
  `at_eof` telling which), the WebSocket and HTTP/2 clients drain plaintext the engine holds, and the
  sync client reads buffered plaintext before polling and returns a pooled connection to blocking
  mode.
- **An abortive stream close could keep sending.** `kl_stream_cancel` drops the write queue and
  cancels the in-flight send, but that send can still complete successfully, the cancel having lost
  the race. On a completion loop the completion then submitted the next queued batch, a new send with
  no cancel requested. With a peer that had stopped reading, that send never completed and the stream
  never reached `on_close`; for a pipe stream the handle and memory stayed pinned. An abortive close
  now submits nothing more.
- **Every miniz-compressed response was freed with the wrong size.** The miniz backend's single-shot
  `compress` allocated room for the worst case but reported the actual compressed length. The server
  frees the buffer, and records it as `body_owned_size`, with that length, so a sized or tracking
  allocator was given a size that did not match the allocation. The output is now trimmed to exactly
  its reported length, as the decompressor's already was.
- **The WebSocket server did not validate close frames, and a route without `on_message` failed its
  second message.** The server echoed whatever close it received. An empty close was answered with
  status 1005 on the wire, a code RFC 6455 forbids sending. A 1-byte payload, a code outside the
  allowed ranges, or a reason that is not UTF-8 was accepted and passed to `on_close` instead of failing
  the connection with 1002 or 1007, as the client already did. Separately, a route with no
  `on_message` (send-only) never finished a received message, so the next one failed the connection
  with 1002. The server now applies the client's close validation (one shared check), echoes an empty
  close empty, and finishes every message, validating text as UTF-8, whether or not `on_message` is
  set.
- **An HTTP/1.1 `Upgrade: h2c` request was never answered.** The server sent 101 Switching Protocols
  and started a fresh HTTP/2 session, but the request that asked for the upgrade, which RFC 7540
  answers on stream 1, was dropped, so `curl --http2` and other upgrading clients waited forever.
  The upgrade is now done properly. `KlHttp2ServerSession` gains an optional `upgrade` op, appended
  per the compatibility contract, and the nghttp2 adapter implements it with
  `nghttp2_session_upgrade2`. The op applies the client's `HTTP2-Settings` and opens stream 1, and
  the request is then answered on stream 1 through the same route, middleware and handler path as any
  HTTP/2 request. When an upgrade cannot be done properly, the request is answered over HTTP/1.1,
  which RFC 9113 allows: a request with a body, a missing or repeated `HTTP2-Settings`, or a session
  without `upgrade`. Prior-knowledge h2c and ALPN `h2` are unchanged.
- **One stream's problem could take down an HTTP/2 server connection.**
  - DATA or END_STREAM for a stream the server had already answered was treated as an error, and
    the nghttp2 adapter makes a callback error fatal to the session. A client still sending a body
    the server had rejected early (for example a pre-body middleware's 401) aborted every other
    stream on the connection. Such frames are now ignored.
  - A stream over the configured `max_concurrent_streams` failed the same way. It is now refused on
    its own with a 503, and the connection carries on.
  - A client that reset a stream with NO_ERROR left its slot occupied, because the adapter reported
    only resets with an error code. Enough of them stopped the connection serving requests. Every
    close is now reported.
  - A request body sent without `content-length`, which HTTP/2 permits, never reached the route's
    body reader.
  - An HTTP/2 config with no session factory is now rejected by `kl_http_server_init`, rather than
    crashing on the first HTTP/2 connection.
- **HTTP/2 client fixes.**
  - After a connect that completed at once (a local AF_UNIX socket), the client kept write interest
    on an idle connection, which is always writable, so it spun the event loop at full CPU.
  - A request refused by the client's own stream limit returned -1 but had already been submitted, so
    the server ran a request the caller was told had failed.
  - A second response HEADERS on a stream (an interim 1xx, then the final response) leaked the first
    set of header strings.
  - A header copy that could not be allocated produced a response delivered as complete but missing
    headers. It now fails the stream with `KL_ERR_ALLOC`.
- **HTTP server fixes.**
  - SSE: `kl_http_sse_event` split data only on LF, but an SSE parser also ends a line at a bare CR,
    so `data` containing one could inject `event:` or `id:` fields. Data is now split on CR, LF and
    CRLF. An event name or id containing a line break is refused, and a multi-line comment stays a
    comment.
  - HTTP/2 prior knowledge on a completion loop (io_uring, IOCP, pollcomp) handed the session the
    connection preface with its magic stripped, so nghttp2 rejected the connection. It now receives
    the whole preface, as on readiness loops. Also, when HTTP/2 was configured but its server hooks
    were absent, the preface check compared past the end of its 25-byte constant.
  - Body bytes that arrived in the same read as the headers were not counted. A request whose whole
    body came with its headers looked unfinished when the connection was about to close, and the
    server held the connection until the drain deadline (500 ms by default) instead of closing.
  - The CORS middleware now sends `Vary: Origin` when it echoes a specific origin, so a shared cache
    cannot serve one origin's `Access-Control-Allow-Origin` to another.
- **HTTP client response-handling fixes.**
  - `max_response_size` now bounds the decompressed body, buffered or streamed, not only the bytes on
    the wire. A small compressed response could inflate to the decompressor's own cap.
  - The async client no longer ignores a failed decompression. It used to deliver the still-encoded
    body as a success; the sync client already failed.
  - A streaming response whose decompression fails at the final flush (a truncated stream) now fails
    the request.
  - `Connection` is now read as a token list, so `Connection: keep-alive, close` is not pooled.
  - A 101 Switching Protocols response is not pooled either.
  - After an interim 1xx with headers, a final response without any no longer frees the header
    array with size 0.
  - A failure to copy the response headers no longer leaks the body.
  - A streaming response parser reused after `reset` no longer counts the previous response against
    its size limit.
- **WebSocket fixes.**
  - Fragmented messages (RFC 6455 5.4), server and client:
    - An empty first fragment was not recorded as the start of a message, so its continuation was
      refused.
    - A final continuation with no message open was delivered as a message.
    - A new data frame inside a fragmented message silently replaced it.

    The first now starts the message and the other two fail the connection with 1002.
  - The client accepted any 101 with a correct accept value. It now also requires an upgrade to
    `websocket` over a `Connection` that carries `upgrade`, refuses an extension it never offered, and
    refuses a subprotocol other than one it requested.
  - When the client could not allocate room for frames that arrived with the 101, it dropped them
    and parsed the stream from mid-frame. It now fails the connection.
  - A second `kl_ws_server_enable_drain` no longer drops and leaks queued frames; it only updates the
    cap.
  - The client's upgrade buffer is freed at the size it was allocated with, even when an earlier
    shrink did not happen.
- **`kl_free(NULL, ...)` no longer reaches the allocator.** The contract never asked an allocator's
  `free` hook to accept NULL, yet several unwind paths passed it NULL with a nonzero size; the
  POSIX datagram batch teardown after a partial allocation failure is one. A tracking or arena
  allocator then miscounted. `kl_free` now skips NULL.
- **A closed datagram no longer acts on its old descriptor.** After close, `kl_datagram_fd`
  returned the closed descriptor's number, and `kl_datagram_set_tos`, the multicast calls and
  `kl_datagram_local_port` used it, though by then it could belong to another socket. They now report
  a closed datagram.
- **Event engine edge cases.**
  - IOCP: a watcher whose probe could not be re-posted (typically after the peer reset the
    connection) was retired silently, so its owner was never called again. It is now reported ready
    on every tick until it is removed, as a readiness backend reports a dead socket.
  - io_uring: `kl_event_del` on a watcher, with no submission entry free, dropped the poll removal.
    The poll stayed in the kernel holding the socket's file, so closing the descriptor did not close
    the connection. The removal is now retried at the next tick.
  - IOCP: a zero-length file response (`kl_http_response_file` with size 0) sent the whole file
    after its `Content-Length: 0` head, because TransmitFile reads a count of 0 as "the whole file".
    Only the head is sent now.
  - IOCP: a file that ended before its declared length (it shrank after the response was sized)
    was reported as fully sent. The write now fails and the connection closes.
  - pollcomp: accepted sockets were made blocking, so one large buffered body to a client that
    stopped reading blocked the whole loop. They are non-blocking now.
- **Keel's file reads are close-on-exec.** The resolver's reads of the hosts file and
  `resolv.conf`, and the POSIX `/dev/urandom` read, used descriptors a child process inherited. They
  now open with `O_CLOEXEC` (`_O_NOINHERIT` on Windows), and `check-cloexec` covers file opens.
- **Windows: the default hosts path is built per resolver.** A function-local static, filled on
  first use, was a data race when resolvers were created on two threads at once.

- **An interim 1xx response was reported as the response.** A server may send `100 Continue`,
  `102 Processing` or `103 Early Hints` before the final response (RFC 9110 15.2). The HTTP/1.1
  response parser stopped at that interim message, so the sync and async clients returned `103`
  (or `100`) with no body and never read the real response. A streaming caller's `on_headers` fired
  for the interim message too.
  - The llhttp response parser now discards an interim response (status, headers and all) and keeps
    parsing to the final one, in the same read or a later one. `101 Switching Protocols` stays
    final.
  - An interim response followed by end of stream has no final response, so it is an error, not a
    success.
  - `test_http1_response_parser` adds six cases (100, 103 then 102 then 200 with no header leak,
    interim and final in separate reads, interim then EOF, 101 still final, streaming `on_headers`
    once). `test_http_client_eof` adds three client cases over a real peer. Without the fix five
    parser cases and all three client cases fail.

- **The HTTP/2 client reported a reset stream as a complete response, and its bodies were
  unbounded.**
  - A stream the peer reset (`RST_STREAM`) was handed to `on_resp` like a finished one.
  - Body data grew without limit, and an allocation failure silently dropped data.
  - `KlHttp2ClientResponse` gains a trailing `error` field: `KL_ERR_IO` (reset), `KL_ERR_TOO_LARGE`
    or `KL_ERR_ALLOC`, with 0 meaning the stream completed.
  - `KlHttp2ClientConfig` gains a trailing `max_response_size` (0 = 16 MiB,
    `KL_HTTP2_CLIENT_DEFAULT_MAX_RESPONSE`). Both are trailing fields. `max_response_size` = 0 now caps
    a body at 16 MiB, where it used to mean no cap (behavior change).
  - `test_http2_client` adds three cases on a live connection driven through the mock session.
    Without the fix, the reset and over-cap cases fail.

- **HTTP server and client hygiene** (fifteenth-audit Lows L2, L8, L9, L10).
  - **Stale body accounting skipped the rejection drain (L2).** `request_body_received`,
    `request_body_complete` and `drain_framing_usable` were never reset between requests. After a
    request whose body was read in full on a kept-alive connection, an early rejection of the next
    request found the stale "complete" flag, skipped the drain, and closed with the body unread: the
    abortive close #278 exists to prevent. They are now reset on acquire and on keep-alive. The new
    `test_reject_drain` case passes before the fix on every platform tried (loopback delivers the 413
    first); the recorded trace shows the skipped drain.
  - **A connection with bytes after the response was pooled (L8).** The sync and async pooled
    clients dropped bytes that followed a complete response and returned the connection to the
    pool, so the next request read them as the start of its own response. Such a connection, and
    one whose response ended at end of stream, is now discarded instead.
  - **Pooled requests bypassed the proxy (L9).** `kl_http_client_request_pooled` and
    `kl_http_client_start_pooled` keyed and connected by the target and ignored `cfg->proxy`, so
    traffic meant for the proxy went direct. A proxied request now takes the non-pooled path, which
    honours the proxy.
  - **Wrong-size frees (L10).** `kl_http_client_remove_header` shrank the header count without
    resizing the array, which was later freed at the smaller size. A decompressed body was adopted
    as is: allocated at `out_len`, freed at `body_len + 1`, and not NUL-terminated. The miniz
    decompressor returned an untrimmed buffer when its trim allocation failed. All three now free
    each block with the size it was allocated with.
  - New tests: four pooled cases and a proxy case in `test_http_client_eof`, and a new
    `test_http_client_alloc_sizes` suite using a size-checking allocator. Without the fixes, both
    bytes-after-response cases, the proxy case and both size cases fail.

- **A duplicated truncated DNS reply dropped the TCP answer** (fifteenth-audit Low L1). Once a leg
  started recovering over TCP (RFC 7766), a later UDP reply for it (a duplicated or retransmitted
  truncated reply, or a spoof) fell through to the normal parse and settled the leg from the
  truncated reply, usually with no addresses. The real TCP answer was then dropped, and a later TCP
  failure could settle the same leg a second time.
  - A leg recovering over TCP now ignores UDP.
  - `dns_leg_settle` refuses an already-settled leg and clears the leg's TCP interest.
  - `test_dns_resolver` adds `duplicate_truncated_reply_does_not_preempt_the_tcp_answer`, with the
    UDP mock sending every reply twice.

- **Engine and platform hygiene** (fifteenth-audit Lows L3 to L7).
  - **IOCP: a zero-length datagram poisoned the send path (L3).** The send completion reported
    success as `bytes > 0`, so a successful empty datagram counted as failed and later sends were
    refused. Success is now the operation's own result. `test_datagram_socket` adds
    `zero_length_datagram_then_normal_send`, which fails on IOCP without the fix.
  - **io_uring: an op could be stranded when no SQE was free (L4).**
    - A continuation (a short send's tail, a splice step) that found no SQE marked the op aborted
      with nothing queued, so it never completed. It now fails the write at once.
    - A cancel that found no SQE was skipped. It is now recorded and re-posted at the next drain.
    - `test_iouring_sqe_fail` adds both cases, using the forced-SQE-failure seam.
  - **Thread pool: the wrong size was freed after a partial start (L5).** The thread array was
    freed at the started count rather than the allocated one; the capacity is now kept.
  - **Windows wakeup: the pair accepted whoever connected first (L6).** The loopback listener now
    checks that the accepted peer is its own client and drops anything else.
  - **Named pipes: a failed listen fired `on_close` (L7).** A `kl_pipe_listen` whose first arm
    failed called the owner's `on_close` for a listener it never handed out. That callback is now
    suppressed while the listen is starting. `test_pipe_stream` adds an allocation-failure sweep
    through `kl_pipe_listen`, which fails without the fix.

- **A WebSocket message larger than one read broke.** Both the server and the client decided
  "is this a new message?" from the frame's opcode alone, so the second chunk of the same TEXT or
  BINARY frame looked like the start of another message. The server closed the connection with 1002
  (protocol error), so any client message larger than one read, or one that straddled a TCP read,
  was rejected; the client kept only the tail of such a message. A control frame (ping, close) whose
  payload arrived over several reads was acted on from its last chunk only, so a pong or close
  reason carried a fragment. A new message now starts only at the first chunk of a non-continuation
  frame, and control payloads are gathered (up to their 125-byte limit) until the frame completes.
  The new `test_websocket_split_frames` round-trips a 60,000-byte message through a real server and
  client, and sends a raw frame in pieces plus a ping whose payload is split across writes; without
  the fix both cases fail.

- **Destroying the DNS resolver from `done()` during a TCP fallback was a use-after-free.** When
  the completing answer (or a connection failure) came through the TCP fallback, `done()` ran from
  the TCP watcher, outside any datagram frame; a `destroy()` there (which the resolver contract
  allows) freed the resolver while the TCP handler was still reading its state. The TCP handler now
  holds the resolver's deferred-destroy sentinel for the whole event and stops once a destroy was
  requested. New `test_dns_resolver` cases destroy from `done()` after a TCP answer and after a TCP
  drop.
- **Every resolver-cache hit leaked a request under `KlHttpClient`.** A synchronous completion (a
  hit, or an inner resolver that answered inline) returned a live handle that only `cancel()`
  freed, and the client drops the handle of a request that already completed. It now frees the
  handle and returns NULL; `resolver.h` states that a handle is dead once `done_fn` has run.
  **Behavior change:** `resolve()` on the cache returns NULL after a synchronous completion, and
  such a handle must not be cancelled (the built-in DNS resolver already behaved this way).

- **IOCP: a watcher interest change from a callback leaked an operation, and a failed re-arm could
  hang shutdown.** Between a dispatched watcher completion and its re-arm the probe owns no kernel
  I/O. An interest change in that window (the usual case: `kl_watcher_mod` from inside the watcher's
  own callback, which the async HTTP and WebSocket clients do on every request) allocated a new
  probe and "cancelled" the idle one, which could never complete, so one operation leaked per change
  until the loop closed. A re-arm that failed (for example on a socket closed from the callback) left
  its operation in a state neither `kl_watcher_del` nor the loop's close freed, and
  `kl_event_ctx_free` then waited forever. An idle probe is now retargeted in place, and a failed
  re-arm is retired so both existing paths free it. New `test_iocp_engine` cases count allocations
  across 200 callback-driven interest changes and free a loop after a failed re-arm under a watchdog.

- **Client sockets and completion-engine accepts leaked into child processes.** The sockets a
  client creates, and the connections the completion engines accept, were inherited by every child
  an embedder spawned.
  - Affected clients: sync HTTP, async HTTP (including each Happy Eyeballs attempt), WebSocket and
    HTTP/2, over both TCP and Unix sockets.
  - Affected accepts: io_uring (`io_uring_prep_accept` with no flags), pollcomp (a bare `accept`)
    and IOCP (`WSASocketW` with no `WSA_FLAG_NO_HANDLE_INHERIT`).
  - Each client now marks its socket through the provider seam (`kl_sock_set_cloexec`), so a custom
    provider's socket is covered too. Each engine accept is close-on-exec or non-inheritable at
    creation.
  - The built-in `socket` op now creates close-on-exec (`SOCK_CLOEXEC`) or non-inheritable
    (Winsock), which also closes the window where a concurrent `fork` could inherit a new socket.
  - `check-cloexec` now also flags `io_uring_prep_accept` / `WSASocketW` without the flag, a bare
    `socket` / `accept` outside the provider TUs, and a `kl_sock_socket` caller that never calls
    `kl_sock_set_cloexec`. `test_cloexec` adds a probe provider that hands out an inheritable socket
    and checks it has been marked by connect time.

- **`kl_wakeup_signal` could block its caller.** The wakeup channel's write end was blocking, so
  once enough signals went undrained to fill the pipe (POSIX) or loopback pair (Windows), the next
  signal blocked. That stalled a worker thread, or deadlocked the loop thread when it signalled its
  own channel.
  - The same channel carries `kl_http_server_stop`'s wakeup, which is documented as safe from a
    signal handler.
  - Both ends are now non-blocking. A full channel already holds a pending wakeup, so the dropped
    byte is not needed, as `wakeup.h` already promised ("a signal lost to a full channel").
  - `kl_wakeup_drain` now empties the channel (bounded at 4 MiB) instead of reading 64 bytes, so a
    burst of signals costs one wakeup instead of one per 64 bytes.
  - `test_wakeup` adds `signal_never_blocks_on_a_full_channel`: a thread floods 2^20 signals with
    nobody draining. Without the fix it blocked on the full channel.

- **A truncated HTTP/1.1 response was reported as success, and a close-delimited one lost its
  headers and body.** At end of stream the sync and async clients counted any response whose status
  line had arrived as complete. The parser hands headers and body over only at message-complete, so:
  - a close-delimited response (no `Content-Length`, not chunked) came back with no headers and no
    body;
  - a response cut off inside its headers or its `Content-Length` / chunked body succeeded as a
    partial response.

  `KlHttp1ResponseParser` gains an optional `finish` op, appended after `destroy` per the
  append-only vtable contract. The llhttp parser implements it with `llhttp_finish`. At EOF the
  clients now succeed only when `finish` reports a complete message; a truncated response fails with
  `KL_ERR_PARSE`. A third-party parser without `finish` keeps the old rule.
  - **HEAD.** A second optional op, `expect_no_body`, tells the parser that the request was `HEAD`,
    so the response has no body whatever its `Content-Length` says (RFC 9110 9.3.2).
    - The clients call it for every HEAD request, and the response is complete at the end of its
      headers.
    - Previously a HEAD response carrying `Content-Length` waited for a body that never came: on a
      kept-alive connection until the request timed out, and on a closed one it "succeeded" with no
      headers.
    - With a parser that has `finish` but not `expect_no_body`, the clients use the old status rule
      at end of stream for HEAD, so a HEAD response is never mistaken for a truncation.
  - New suite `test_http_client_eof` covers close-delimited, truncated-body and truncated-header
    responses over the sync and async clients.
  - `test_http1_response_parser` adds five `finish` cases, and `fuzz_response_parser` now also
    drives `finish`.
- **Pooled async requests cancelled someone else's timer and never timed out.**
  `kl_http_client_start_pooled` left the timer ids at 0 and never copied `timeout_ms`, so:
  - every completion called `kl_timer_cancel(ev, 0)`, cancelling whichever timer held id 0;
  - a pooled request to a silent server waited forever.

  The pooled path now initializes the timers and timeout as `kl_http_client_start_s` does, and arms
  the request deadline on a pool hit and on the direct-connect path.
  - `test_http_client_eof` adds `pooled.completion_leaves_unrelated_timer_alone` and
    `pooled.silent_server_times_out`.

- **A completion-mode `KlStream` stalled if its submit hook completed inline.** The stream contract
  (`docs/contracts/stream.md`) lets a submit hook complete synchronously, and the read side honours
  that. The write pump, however, marked the send as in flight only after the hook returned, so an
  inline `kl_stream_on_write_complete` was dropped as spurious. The send never retired, and the
  queue stalled with no error.
  - The pump now records the send before calling the hook. It notes an inline completion and
    retires it after the hook returns, then loops to submit the next batch, so a backend that
    always completes inline drains the queue without recursion.
  - An inline delivery failure is the same sticky error as an asynchronous one. `KlStreamSubmitFn`
    now documents inline delivery.
  - No shipped backend completes inline (the IOCP pipe path self-queues even synchronous results),
    so this matters to custom providers and wrappers.
  - `test_stream` adds five cases: referencing and copying backends, a backend that writes more from
    inside the hook, an asynchronous completion whose re-submit completes inline, and an inline
    failure. All five fail without the fix.

- **`kl_anon_pipe_create` accepted a runtime loop that cannot watch host pipes.** On POSIX the
  readiness path took `KL_EVENT_CAP_NATIVE_FD` to mean "watches OS descriptors". The lwIP BSD loop,
  installed at run time, advertises that bit (the socket-provider pairing needs it) but polls lwIP
  socket numbers, so create returned `KL_PIPE_OK` for a pipe whose readiness would never be reported.
  - Every runtime-installed loop is now refused with `KL_PIPE_UNSUPPORTED`, as the IOCP completion
    path already refuses one.
  - `docs/architecture/process_pipe_streams.md` lists the lwIP BSD loop among the refused engines.
  - `test_anon_pipe` adds `runtime_loop_is_refused_even_with_native_fd`, with a stub provider that
    advertises `READINESS | NATIVE_FD`.

- **Keel's own descriptors leaked into an embedder's child processes.** Four descriptors were
  inherited by every child an embedder spawned:
  - the epoll instance (`epoll_create1(0)`);
  - the run-loop / thread-pool wakeup pipe (`pipe()`), both ends;
  - io_uring's splice pipe (`pipe2(O_NONBLOCK)`);
  - on Windows, the wakeup loopback socket pair (Winsock sockets are inheritable by default).

  A leaked pipe end is more than clutter: it can keep a pipe open in a child that should see EOF.
  All four are now close-on-exec (`EPOLL_CLOEXEC`, `FD_CLOEXEC`, `O_CLOEXEC`), or non-inheritable on
  Windows. The kqueue descriptor, which `fork` never inherits, is marked too, so the rule has no
  exceptions: every descriptor or handle Keel creates is close-on-exec. The new `test_cloexec` checks
  it generically: every descriptor that appears across creating a loop, a wakeup, a thread pool and
  a datagram socket must be close-on-exec, and on POSIX an exec'd shell must be unable to use any of
  them. It runs on every engine set.

- **A graceful close could hang forever after a write failure.** `kl_stream_close_begin` waited for
  the write queue to drain, but after a terminal write failure queued bytes can never go out. Two
  cases:
  - readiness: the writer returned -1 and the queue kept its bytes;
  - completion: a send failed with more bytes queued behind it.

  In either case `on_close` never fired. This affected any `KlStream` (socket or named pipe), and a
  peer that disconnects while output is still queued makes it the common case. Now a terminal write
  failure makes the queue undeliverable, so it stops holding the close, which progresses exactly
  once, and still only after any outstanding operation has physically retired. A readiness writer
  failure is now sticky like a completion failure: later `kl_stream_write` calls report
  `KL_STREAM_ERROR`. Regressions cover the mock state machine in both modes, a real loopback socket
  whose peer resets, and a named pipe whose server disconnects under a pending write.

### Documentation

- **io_uring: a thread that submits work to a loop can see EINTR on its own blocking calls.** A
  completion's task work is delivered to the submitting thread, which includes a thread that ran
  the loop or called `kl_http_server_free`; its blocking calls can return EINTR and must retry. Now
  stated on `kl_event_ctx_run`.
- `KlHttp2ServerSession.submit_response` must not report a stream close (`on_stream_reset`) from
  inside the call; only `flush` may (KEEL releases the stream right after submit returns).
- `kl_dns_resolver_create` captures `ctx->sockets` at creation; its UDP socket and TCP fallback both
  use that provider, and a later change to `ctx->sockets` does not affect the resolver.
- `KlHttpClientConfig.sockets`: on a completion loop the client uses the backend's own (overlapped)
  provider; a configured provider is replaced unless it is that provider (the overlapped capability
  is internal and a custom provider cannot set it).
- The HTTP/2 stream-release assert is described accurately: it is live in default hosted builds and
  compiled out only under `NDEBUG` or `KEEL_FREESTANDING`.

- **The event-loop teardown rule is now stated** on `kl_event_ctx_free` (`<keel/event_ctx.h>`). Freeing
  a loop delivers no further callback to anything still attached:
  - pending timers are discarded, even one already due;
  - watchers are removed, even one whose handle is already ready;
  - on a completion engine, posted operations are cancelled and reclaimed without a terminal event.

  Callers release every attached object first, and drive confirmed-close objects (`KlDatagram`,
  `KlStream`-based transports, listeners) to their close callback, because detachment needs the loop.
  After the free, only `kl_timer_cancel` (-1) and `kl_watcher_del` / `kl_watcher_mod` are defined.
  On completion engines, several objects reach the released loop if the order is broken, and the new
  documentation names them. Behaviour is unchanged. What changed is that the rule is written down,
  based on a per-object audit. The stream, datagram and async-lifecycle contracts cross-reference it.
  The last of these now says its "no silent loss" guarantee holds for `KlAsyncOp` only because
  `kl_http_server_free` cancels those operations before freeing its loop.

### Testing

- `test_loop_teardown` pins the rule on every engine:
  - pending and due timers are discarded;
  - a ready watcher gets no callback;
  - the context can be re-initialised;
  - `kl_timer_cancel` and the watcher calls are inert after the free;
  - a `KlDatagram` with a receive posted, closed to `on_close` before the loop is freed, leaves the
    allocator balanced.

## [3.2.0]

Minor release. No release date here (the tag and publish are a separately authorized step).

Headline: **Windows Named Pipes, client and listener, as first-class `KlStream` / `KlListener`
transports over IOCP.** This is the first stream transport that is not a socket. A consumer connects
or listens with a pipe-specific call, and from then on drives an ordinary `KlStream`: nothing above
the stream is pipe-specific. The pipe `HANDLE` never becomes a `KlSocketHandle` or reaches
`KlSocketProvider`. That makes Windows local IPC the counterpart of `AF_UNIX` on POSIX, and it
tested the Tier-1 transport abstraction against something that is not a network socket. `KlStream`
held unchanged. `KlListener` needed one append-only extension, because its accept handoff was typed
as a socket.

New public functions and an appended `KlListenerHooks` field pair are why this is a minor release.
Everything is source-compatible. Code that fills `KlListenerHooks` with designated initializers needs
no edit, only the recompile every 3.x update already requires (`docs/contracts/compatibility.md`).

### Added

- **Windows Named Pipe client**: `kl_pipe_connect(ctx, "\\\\.\\pipe\\name", &cfg, &p)` in the new public header
  `<keel/pipe.h>` returns a `KlPipeStream`; `kl_pipe_stream(p)` is its `KlStream`.
  - **Connect never waits.** An absent server (`KL_PIPE_ABSENT`) and every instance busy
    (`KL_PIPE_BUSY`) are reported at once, and retry policy is the caller's.
  - **Local names only.** A remote `\\host\pipe\` name is refused (`KL_PIPE_INVALID`).
  - **Identification only.** The client connects at identification level, so a server can learn who
    connected but cannot impersonate them.
  - **Free is legal at any time**, including from inside a callback. Memory and the handle are
    reclaimed only after the last overlapped operation has physically retired. (#336)
- **Windows Named Pipe listener**: `kl_pipe_listen(ctx, path, &cfg, &pl)`. Each connecting client
  arrives as a `KlPipeStream`, the same object a client gets. The owner attaches its callbacks with
  `kl_pipe_bind` and drives the `KlStream`. `kl_pipe_listener_close` / `kl_pipe_listener_free` follow
  `KlListener`'s confirmed-detachment rules.
  - **Security is fixed, not configurable.** Server instances carry a DACL for the current user and
    LocalSystem only (the Windows default also grants Everyone read). Remote clients are rejected.
  - **The name is claimed at listen time.** The first instance claims it, so a name another process
    already created, whether a second server or a squatter, fails with the new `KL_PIPE_IN_USE`
    instead of being shared.
  - **Instances are never recycled.** Each one is closed only after its operation has retired. (#338)
- **`KlListener` object handoff family**, for a transport whose accepted connection is not a socket.
  - **API.** `KlListenerHooks` gains two trailing fields, `on_accept_obj` / `dispose_obj`, and the new
    entry point is `kl_listener_on_accepted_obj(l, conn)`, where `conn` is the adapter's own
    connection object, passed through untouched.
  - **Exactly one family per listener,** checked at init. The listener state machine (window, credit,
    cancel-once, detachment) is shared by both families.
  - **Ownership is stated in `listener.h`.** Once an object is accepted, the listener releases it
    exactly once, to the owner or to `dispose_obj`.
  - **Unchanged:** the socket (fd) family and every existing listener user, including the HTTP server.
    (#338)
- **`KEEL_VENDOR_OPT`: an optimization level for the vendored TUs, separate from Keel's own.** The
  embedder hooks added in 3.1.0 made `KEEL_OPT` reach every TU at once, which is what an embedder
  wanting its own flags asked for. It had a consequence nobody asked for. The toolchain wedge that
  motivated the hook (cosmocc's GCC hanging indefinitely at `-O2` on Windows) is in the **vendored**
  TUs, llhttp and the miniz adapter, not in Keel's own; but the only way to get a build at all was to
  lower the level everywhere, so Keel's entire library was then compiled unoptimized. At `-O0` Keel's
  `.text` is about a third larger (333 KB to 447 KB on MinGW-w64) and none of it is optimized, a cost
  paid on every call and, through reduced code density, on process start.

  `KEEL_VENDOR_OPT` defaults to `KEEL_OPT`, so every existing invocation is byte-for-byte unchanged:
  verified by diffing `make -Bn` output against the previous Makefile for the default build on all six
  platform/backend branches (POSIX, cosmocc, Windows MinGW, Windows IOCP, poll, pollcomp) and for
  `KEEL_OPT=-O0`, `KEEL_OPT=-O0 CC=cosmocc`, `KEEL_OPT=-O1` and `KEEL_EXTRA_CFLAGS=-flto`. A build that
  needs the split now spells it `make KEEL_OPT=-O2 KEEL_VENDOR_OPT=-O0`, which recovers 72% of the
  `-O0` code-size regression (447 KB to 365 KB) and leaves every Keel TU optimized. (#328)

### Engine support

- **Named pipes run on the IOCP engine only** (`BACKEND=iocp`, MinGW and MSVC). On WSAPoll, the POSIX
  engines, io_uring and pollcomp, and on any non-Windows platform, `kl_pipe_connect` and
  `kl_pipe_listen` return `KL_PIPE_UNSUPPORTED` before touching the OS. There is no readiness
  emulation: WSAPoll cannot watch a `HANDLE`, and nothing pretends it can.

### Changed

- **Internal: the completion-lifetime token is now `KlCompLife`** (`src/completion_life.{h,c}`, the
  functions are now `kl_comp_life_*`). It was named for datagrams, and pipe streams became its second
  owner under the same ownership rules. No behaviour changed, and nothing in `include/keel/` names it.
  It does affect out-of-tree code that includes the internal completion seam: the lwIP and UEFI
  integrations in this tree were updated. The new `make check-no-dgram-life` gate rejects the old
  names outside `docs/archive/`. (#337)

### Testing

- `test_pipe_stream` runs the client and listener on IOCP under MinGW and MSVC, and asserts the refusal
  on every other engine.
  - **Connect outcomes:** absent, busy, a DACL-denied pipe, non-local names, and
    identification-only impersonation.
  - **Data:** a 1 MiB fragmented transfer with bounded-queue backpressure, orderly and abortive
    disconnects, strict pause/resume, and a u32be-framed exchange written against `KlStream` only.
  - **Close and free:** cancel with a read or a write pending, free with operations outstanding or
    from inside a callback, and loop teardown.
  - **Listener:** echo with Keel on both ends, sequential clients, eight concurrent clients through a
    window of two, streams outliving their listener, `KL_PIPE_IN_USE` for a squatter, the exact
    instance DACL, a deterministic `ERROR_PIPE_CONNECTED` race, and 200 client plus 100 listener
    close races.

  Every lifetime case checks allocator balance.
- `test_listener` adds ten object-family cases: handoff, teardown disposal, cross-family refusal, a
  completion window, and the ownership edges (synchronous inline accepts, an owner closing inside the
  accept callback, a refill failure after a handoff, and a close inside dispose).
- The new `make check-pipe-seam` gate keeps Win32 pipe I/O inside its two mechanics TUs and overlapped
  only, keeps pipe symbols off the socket axis and out of protocol TUs, and keeps consumer-protocol
  names out of the transport. The Tier-1 boundary gate now also covers the pipe seam headers.

## [3.1.1]

Patch release. No release date here (the tag and publish are a separately authorized step).

One packaging fix. No file under `src/` or `include/` changed since 3.1.0, so the compiled library
behaves exactly as it did; what is fixed is the `keel.pc` that an installed Keel hands to
`pkg-config`. An embedder who builds Keel in-tree, or who passes link flags by hand, is unaffected.

### Fixed

- **A consumer could not statically link an installed Keel on Windows.** `keel.pc` hardcoded
  `Libs.private: -lpthread`, which is wrong twice over there: the PAL uses Win32 threads, so pthreads
  is not what Keel links, and the libraries it does need (`ws2_32`, `mswsock`, `bcrypt`, `iphlpapi`,
  `advapi32`, `shell32`) were absent. The link failed as `ld returned 5` with no diagnostic, which is
  why it read as a toolchain quirk rather than a packaging bug. `Libs.private` is now derived from
  what the Makefile actually links, per platform and per toolchain: `LD_THREAD` off Windows,
  `LD_WIN_PLATFORM` on it, and `-luring` under `BACKEND=iouring`. A `.pc` generated from an MSVC
  build names `.lib` files; one from MinGW names `-l` flags. Linux consumers building the io_uring
  backend were affected by the missing `-luring` for the same reason. (#314)

### Testing

- The installed-artifact gates (`check-install`, `check-installed-consumer`, `check-public-headers`)
  now run on Windows, which is where the packaging bug above lived. Five of them had invoked a literal
  `make` and exited 127 before their first assertion, so they had never once executed on the platform
  whose packaging they describe. `tools/msys_native_paths.sh` gives them the two path treatments MSYS
  argument conversion requires: a real staging root has to reach a native tool in a spelling it
  understands, while a logical prefix recorded verbatim in `keel.pc` must not be rewritten.
- Three suites died under MSVC with exit `0xC0000409` and no output: the UCRT terminates the process
  on a CRT call against an invalid file descriptor, where glibc and MinGW return `-1`/`EBADF`. The
  Windows test prelude now installs an invalid-parameter handler so those deliberately fabricated
  descriptors reach the error paths the tests were written against. Keel's own behaviour is untouched;
  the library never installs a handler. (#316)
- The MSVC suite set is derived from the Windows set minus a documented exclusion list, and
  `check-msvc-parity` gates it so it cannot drift into a hand-curated list of whatever passes.
- `dgram_batch.recv_pause_resume_held_cursor` no longer depends on how many of a three-datagram
  loopback blast the kernel has queued when readiness first fires. It asserted that one `recv_batch`
  refill carries all three; on Darwin, loopback input is deferred, so a loaded runner could present
  two and then one, and the test failed on macOS CI while the machine under test was behaving
  correctly.

## [3.1.0]

Minor release. No release date here (the tag and publish are a separately authorized step).

Headline: **Keel builds natively with MSVC.** `cl.exe` and `lib.exe` produce a native static library
from the same source tree, the same Make graph and the same PAL implementations as every other
toolchain, so the compiler choice does not change runtime architecture. Supporting that took a
constructor-free Winsock lifecycle in the PAL, and the work surfaced several 64-bit portability
defects that MinGW had never diagnosed.

One source-compatible signature change (`kl_http_response_file`) is why this is a minor release
rather than a patch.

### Added

- **Native MSVC build path.** The supported workflow is two commands:

  ```sh
  source scripts/msvc-env.sh
  make CC=cl
  ```

  `scripts/msvc-env.sh` locates the Build Tools through `vswhere` and handles the two MSYS2
  behaviours that otherwise break a native build: its own `link.exe` shadowing the real one, and
  argument/environment path conversion mangling `/Fo`, `/std:c11` and `INCLUDE`/`LIB`. The resulting
  binaries import only `WS2_32.dll` and `KERNEL32.dll`, with no MinGW runtime dependency. Both Windows
  event backends build (`BACKEND=iocp` as well as the WSAPoll default). See
  [docs/msvc_build.md](docs/msvc_build.md).

- **`mk/toolchain.mk`**, a toolchain mapping layer. Build intent (`CC_STD`, `CC_WARN`, `OBJ_OUT`,
  `AR_CMD`, ...) is expressed once and mapped to GCC/Clang or MSVC; nothing else in the build tests
  which compiler is in use. Not a second build system: there is no Visual Studio project and no CMake.

- **PAL socket-runtime seam** (`src/platform_socket.h` + per-OS TUs). Winsock is started through
  `InitOnceExecuteOnce`, once per process, with no `WSACleanup`, replacing the GCC/Clang load-time
  constructor that MSVC has no equivalent of. One mechanism for every Windows toolchain.

- **Sanitized completion coverage for the unit suites.** Jobs `Sanitized completion (pollcomp)` and
  `Sanitized completion (io_uring)` run the completion-axis unit suites under ASan+UBSan on every PR.
  Sanitized completion *smoke* roundtrips already existed; the unit suites, which abort, cancel, reset
  and tear down mid-flight, did not.

- **Completion suite lists are derived, not curated.** The portable double now runs the unit suites it
  is eligible for, derived from the suites already passing on both existing completion backends, with
  `check-pollcomp-suite-list` and `check-completion-lane-parity` keeping the derivation and the
  sanitized/unsanitized set relationship machine-checked. There are currently **no exclusions**.

- **`ISOLATED_SUITES`**: suites that need a fresh process per test, via `tools/run_suites.sh`.

### Changed


- `kl_http_response_file()` takes `int fd` again, instead of `KlSocketHandle fd`. The parameter is a
  FILE descriptor, and every other file descriptor on the public surface is already an `int`:
  `KlSocketOps.sendfile` takes `int in_fd` beside `KlSocketHandle out_fd`, `KlFileIO.submit` takes
  `int file_fd` beside `KlSocketHandle sock_fd`, and `KlHttpResponse.file_fd` stores it as an `int`.
  It reaches `sendfile(2)` on POSIX and `_get_osfhandle()` on Windows, both of which take an `int`.

  This restores the original declaration. It was `int fd` from the first commit until the 3.0 work
  retyped the socket-handle surface to `KlSocketHandle` (ledger item BLK-4), which swept up this one
  file descriptor by mistake and left it the single place on the API where a file descriptor was typed
  as a socket handle. On 64-bit Windows that is a real narrowing, which native MSVC diagnoses.

  SOURCE-COMPATIBLE, which is what 3.x promises: C applies the integer conversion implicitly, so every
  call that compiled before still compiles, and the value has always been a small `int`. It is not
  binary-compatible on 64-bit Windows, where the parameter changes width; 3.x does not promise a
  cross-version ABI (see `docs/contracts/compatibility.md`). Code that takes the ADDRESS of this
  function and stores it in a `KlSocketHandle`-typed function pointer must update that pointer type.

  Because it changes a public declaration, the next release carrying it is a MINOR bump, not a patch.

### Fixed

- **`strtok_r` was an implicit declaration under MSVC**, which truncates the returned pointer on a
  64-bit build: a crash, not a warning. Mapped to the CRT `strtok_s` in the build layer so the sources
  stay POSIX-spelled (`dns_resolver.c`, `proxy_protocol.c`).

- **Pointer-width socket handles narrowed into `int`** in three static helpers in `http_response.c`
  (`seam_writev`, `try_writev`, `stream_writev_all`), and the keep-alive reinit path round-tripped the
  connection handle through an `int` local. Harmless where a socket handle is 32-bit; a real
  truncation on 64-bit Windows.

- **The Makefile's `LIB` variable collided with MSVC's linker search path.** `LIB` is an environment
  variable the toolchain reads, and make re-exports a variable it reassigns that also came from the
  environment, so `LIB = libkeel.a` silently replaced the linker's search path in every recipe.
  Renamed to `KEEL_LIB`.

- **The C11 atomics lock-free contract** asserted `ATOMIC_INT_LOCK_FREE == 2`, which reads as "require
  lock-free atomics" but means "refuse to build wherever the implementation declines to promise it in
  a macro". MSVC reports 1 while `atomic_is_lock_free()` returns true for the object Keel uses. The
  policy now tests the requirement: 0 fails the build, 2 is a compile-time guarantee, and 1 triggers a
  runtime query on the actual flag during `kl_http_server_init`, before any signal handler can be
  installed, refusing the platform with `KL_ERR_UNSUPPORTED` if it fails.

- **Object trees are per-toolchain.** An MSVC object and a MinGW object of the same TU are not
  interchangeable and the archive path is shared, so a `make CC=cl` after a `make` could mix them.

- **`test_reject_drain` intermittently crashed the whole suite** on the completion backends. Two
  defects: utest `ASSERT_*` returns from the test body, so a failing assertion skipped the fixture
  teardown and left a server thread running against a static that the next test then re-initialised;
  and the residual flakiness was accumulated process state, not a drain defect. Measured: the failure
  rate rose with the number of server lifecycles already run in the same process (0/100 alone, 23/100
  after eleven) and fell to 0/100 in a fresh process after identical work. Fixed by running that suite
  one process per test. No assertion was weakened.

### Upgrade notes

- `kl_http_response_file()` now takes `int fd`. **Source-compatible**: C applies the integer conversion
  implicitly, so every call that compiled before still compiles. **Not binary-compatible on 64-bit
  Windows**, where the parameter changes width; 3.x does not promise a cross-version ABI. The one
  construct needing an edit is taking the function's ADDRESS into a `KlSocketHandle`-typed function
  pointer.

- MSVC builds do **not** track header dependencies (MSVC has no usable `-MMD` equivalent), so run
  `make clean` after editing a header. CI always builds clean.

- No behaviour change for existing GCC/Clang/MinGW/Cosmopolitan builds: their compile and link command
  lines are byte-for-byte unchanged, verified by diffing `make -n` output.
## [3.0.1]

Patch release. No release date here (the tag and publish are a separately authorized step).

One public configuration-semantics fix, one contract clarification, and a large expansion of the
Windows test subsets. No behaviour change for an embedder who leaves the drain configuration alone.

### Added

- `KlHttpServerConfig.reject_drain_disable`. Setting it to 1 turns the post-rejection drain off; it is
  now the only way to do that, and it overrides both numeric fields.

### Changed

- `docs/contracts/early_rejection_drain.md` now states the one case the drain deliberately does not
  protect: if HTTP framing is complete and the transport reports nothing currently readable, Keel may
  close immediately, so a peer that resumes transmitting after that observation can still cause an
  abortive close. Keel does not delay every early rejection to guard against future protocol-invalid
  excess input. Accepted behaviour for 3.x, with the alternatives and their costs recorded.
### Fixed

- **The documented way to disable the post-rejection drain was the configuration that enabled it.**
  3.0.0's header and contract both said that zeroing `reject_drain_max_bytes` and
  `reject_drain_timeout_ms` disabled the drain. `kl_http_server_init` applied the defaults exactly when
  both were zero, so zeroing both ENABLED it at 64 KiB / 500 ms, while zeroing exactly one disabled it
  as an undocumented side effect. The two fields are now normalised independently, so a zero field
  selects that field's default as `KlHttpServerConfig` promises for every member, and disabling is
  explicit. Embedders who leave the fields alone, including anyone zero-initialising the struct, are
  unaffected: they got the defaults before and still do.

### Testing

- The Windows test subsets grew from 71 to 98 suites on the readiness axis (WSAPoll) and from 66 to 93
  on the completion axis (IOCP). Most of those suites already built and passed there and had simply
  never been listed; one needed a port off the POSIX-only `kl_socket_provider_posix()`. Enrolling them
  found two defects that were invisible while the suites were absent: a watcher probe re-armed before
  its completion had been dispatched, and a test fixture whose assertion failure became a SIGSEGV
  because utest's `ASSERT_*` returns before the teardown that joins a running server thread.
- `make release` now refuses to build an archive containing CRLF, and `.gitattributes` keeps the
  worktree LF on every platform, so the source archive is byte-reproducible regardless of who builds
  it. A Windows-built 3.0.0 archive differed from the canonical one by 174080 bytes.

## [3.0.0]

First stable 3.0 release. No release date here (the tag and publish are a separately authorized step).
Supersedes 3.0.0-rc.1 through rc.3; everything in those entries is included.

The release-candidate window was spent on correctness rather than features, mostly on Windows, where
making previously-unrunnable suites runnable is what exposed the defects. The Windows readiness subset
went from 51 to 71 suites and the IOCP completion subset from 2 to 66.

### Added

- `KlWakeup` (`keel/wakeup.h`), the public cross-thread event-loop wakeup channel: a connected handle
  pair whose `.rd` registers as a `KlWatcher` and whose `.wr` any thread may signal, so a foreign
  thread can reach `kl_async_complete` (which is loop-thread-only) safely. A pipe where pipes are
  watchable, a loopback socket pair where they are not (WSAPoll and IOCP watch sockets only), so one
  piece of caller code runs on every backend. `KlThreadPool` uses it internally; callers use it
  directly when the completion signal comes from somewhere the pool does not own.
- `KlShutdownHow` (`KL_SHUT_RD` / `_WR` / `_RDWR`) and `KlSocketOps.shutdown`, appended to the socket
  provider vtable. A Keel spelling rather than `SHUT_WR` / `SD_SEND`, so the seam carries no platform
  constant and a provider with no half-close concept (lwIP raw, EFI_TCP4) can interpret or refuse it.
  A NULL slot selects the built-in native shutdown, as with every other op.
- `KlHttpServerConfig.reject_drain_max_bytes` and `.reject_drain_timeout_ms`, with
  `KL_HTTP_SERVER_DEFAULT_REJECT_DRAIN_BYTES` (64 KiB) and `..._MS` (500 ms). They bound the
  post-rejection drain described under Changed. Setting both to 0 disables it and restores the previous
  teardown.
- `docs/contracts/early_rejection_drain.md`, the authoritative contract for teardown after a final
  response when request-body data may still be arriving, including the explicit security boundary: if a
  peer keeps transmitting past the configured budget, Keel may terminate the connection even though
  that prevents reliable delivery of the response. Bounded resource consumption wins over delivery.
- `KEEL_OPT` and `KEEL_EXTRA_CFLAGS` / `KEEL_EXTRA_LDFLAGS` build hooks for embedders, applied with
  override appends so they survive the debug and coverage sub-makes.

### Changed

- **An early final response is no longer destroyed by its own teardown.** A server that answers early
  (413, 431, 415, 500, a 408 on a stalled upload, or a handler that simply stops reading) left the rest
  of the request body unread, and closing a socket with unread received data makes TCP send RST, which
  discards data the peer had already buffered. The client saw a reset instead of the response
  explaining why. Keel now flushes the response, half-closes its send side, and drains inbound bytes
  asynchronously (one bounded read per loop progression, never a blocking read-until-empty), bounded by
  both caps above. Entry is gated on unread input remaining, not on the call site, so ordinary
  keep-alive is untouched. Body completion comes from the real framing, not a byte count, so a chunked
  upload ends on its terminal chunk rather than sitting out the deadline.
- `max_align_t` no longer appears in a public header, so MSVC consumers can compile the installed
  headers.
- Objects are built under `build/<backend>/` and the archive records which backend produced it, so
  switching `BACKEND=` can no longer mix incompatible objects into one `libkeel.a`. Affects the build
  only, not the library.

### Fixed

- The post-rejection drain state was mis-handled at five completion-axis and async sites that treated
  anything other than keep-alive as "close now", which closed connections on top of unread bytes and
  destroyed responses that had already been written. `KlHttpConnState` dispatch is now exhaustive and
  compiler-enforced (no `default:`, so a new state fails to build until every dispatcher handles it),
  with a CI gate keeping the `default:` out.
- The drain is bounded by the configured cap alone. It was `min(declared Content-Length remainder,
  cap)`, which put an over-sending peer's excess outside the budget by construction, and it skipped
  the drain entirely when the declared framing was complete even with bytes still queued.
- On IOCP, a watcher probe was re-armed before its completion had been dispatched, so a still-readable
  socket delivered the same readiness twice; a readiness backend reports a level-triggered fd once per
  wait. Re-arming now happens after dispatch, and `kl_event_del` plus teardown understand the resulting
  state in which an op is tracked but owns no kernel I/O.
- On IOCP, `kl_watcher_mod` discarded the interest mask, so a watcher that switched to
  `KL_EVENT_WRITE` never fired again and the async HTTP client stalled on a completion loop.
- `kl_datagram_open` binds the wildcard on an ephemeral port when the caller supplies no bind address.
  POSIX lets a receive wait on an unbound UDP socket; Windows refuses a POSTED receive on one, so the
  built-in DNS resolver could not start on IOCP. Best effort: only a bind the caller asked for is
  fatal, so a provider with no bind concept is unaffected.
- A Winsock datagram socket reports its capabilities when UNBOUND instead of reporting none.
- A freed connection pool no longer claims its old capacity, which made a server that outlived its
  pool sweep freed slots.
- `kl_async_complete` sends the response when `on_resume` leaves the connection in the processing
  state, and arms READ when it leaves it draining.

## [3.0.0-rc.3]

Release candidate; no release date (the tag and prerelease are a separately authorized step).
Supersedes 3.0.0-rc.2 and restarts the release-candidate window.

### Fixed

- Streaming-async completion is usable from outside the tree. rc.2 restored the "keep reading" half of
  the streaming-async contract (`kl_http_request_await_body`), but the symmetric "handler done, send the
  response" half was still missing. A streaming-async handler resumed from the body reader's `on_data`
  callback (rather than via `kl_async_complete`) has no `KlAsyncOp` to complete and is not re-invoked by
  the dispatch, which returns the connection state as the handler left it (`streaming_async` returns
  `c->state` verbatim). With `KlHttpConn` opaque after F2, there was no public way to leave the
  connection in the sending state, so a completed handler stayed in the body-reading state and the
  request timed out (408) instead of sending its response (including error responses such as 413). Added
  `kl_http_request_send_response(req)` (`keel/http_request.h`) as the public send-side signal.

### Added

- `kl_http_request_send_response(const KlHttpRequest *req)` - the send-side partner to
  `kl_http_request_await_body`: a streaming-async handler resumed from `on_data` calls it after building
  its response on `kl_http_conn_response()` to transition the connection to sending. It does not itself
  flush (unlike `kl_http_response_send`); the existing write machinery performs the send, handling
  partial writes / would-block.

## [3.0.0-rc.2]

Release candidate; no release date (the tag and prerelease are a separately authorized step).
Supersedes 3.0.0-rc.1 and restarts the release-candidate window.

### Fixed

- Streaming-async routes are usable from outside the tree again. `kl_http_server_route_streaming_async`
  / `kl_http_router_add_streaming_async` require the handler to "yield on NEED_DATA," but the only
  mechanism was a direct `conn->state = KL_HTTP_CONN_READING_BODY` write, which the F2 `KlHttpConn`
  opacity made internal with no public replacement (the streaming dispatch otherwise defaults a
  returning handler to sending a response, ending the stream). Added `kl_http_request_await_body(req)`
  (`keel/http_request.h`) as the public yield signal, so a streaming-async handler can park for more
  body without reaching into the now-private connection header.

### Added

- `kl_http_request_await_body(const KlHttpRequest *req)` - park a streaming-async handler for more
  request body. Orthogonal to `kl_http_request_pause_body` / `_resume_body` (flow control within the
  body-reading state); this selects that state.

## [3.0.0-rc.1]

Release candidate; no release date (the tag and prerelease are a separately authorized step). 3.0.0 is
a major version: it renames most of the public HTTP surface and moves backend-specific headers out of
the installed set. The step-by-step source migration is in `docs/migrations/2.x-to-3.0.md`. Names below
were verified against the v2.9.0 tree (old) and the current tree (new).

### Breaking

- Public HTTP headers were re-prefixed: `keel/server.h` -> `keel/http_server.h`,
  `keel/client.h` -> `keel/http_client.h`, `keel/connection.h` -> `keel/http_connection.h`,
  `keel/router.h` -> `keel/http_router.h`, `keel/request.h` -> `keel/http_request.h`,
  `keel/response.h` -> `keel/http_response.h`, `keel/cors.h` -> `keel/http_cors.h`,
  `keel/sse.h` -> `keel/http_sse.h`, `keel/redirect.h` -> `keel/http_redirect.h`,
  `keel/client_pool.h` -> `keel/http_client_pool.h`, `keel/body_reader.h` -> `keel/http_body_reader.h`,
  `keel/body_reader_multipart.h` -> `keel/http_body_reader_multipart.h`,
  `keel/chunked.h` -> `keel/http1_chunked.h`, `keel/parser.h` -> `keel/http1_parser.h`,
  `keel/h2.h` -> `keel/http2.h`, `keel/h2_client.h` -> `keel/http2_client.h`,
  `keel/h2_server.h` -> `keel/http2_server.h`. The `keel/keel.h` umbrella still covers the full surface.
- Public HTTP types and functions were renamed to the `KlHttp*` / `KlHttp1*` / `KlHttp2*` and
  `kl_http_*` taxonomy (for example `KlServer` -> `KlHttpServer`, `KlConfig` -> `KlHttpServerConfig`,
  `KlClient` -> `KlHttpClient`, `KlConn` -> `KlHttpConn`, `KlResponse` -> `KlHttpResponse`,
  `kl_server_init` -> `kl_http_server_init`, `kl_response_json` -> `kl_http_response_json`). A gate
  keeps any 2.x name from surviving in the tree.
- `KlEventLoop.fd` was removed; the descriptor is backend-owned and the event ops take a pointer-width
  `KlSocketHandle` (`keel/handle.h`) instead of `int`.
- Several types are now opaque on the public surface (`KlHttpConn`, `KlWatcher`, `KlTimerEntry`,
  `KlHttpClientPoolEntry`, `KlHttpMiddlewareEntry`, `KlWsServerConn`); use the accessors and management
  APIs instead of reaching into fields (for example `kl_http_conn_response(conn)`).
- Caller-supplied allocators, providers, and vtables are now validated at their public boundary and
  rejected with `-1` / `KL_ERR_INVALID_ARG` when malformed, instead of being accepted silently or
  crashing later.

### Removed

- Backend-specific headers are no longer installed: `keel/tls_mbedtls.h`, `keel/compress_miniz.h`,
  `keel/decompress_miniz.h`. The backend-neutral vtables live in `keel/tls.h`, `keel/http_compress.h`,
  and `keel/decompress.h`; the concrete adapters live under `integrations/` and are added to your build
  explicitly.

### Added

- Tier-1 transport axis: `keel/stream.h` (`KlStream`), `keel/datagram.h` (`KlDatagram`),
  `keel/listener.h` (`KlListener`), with opt-in, unstable layouts in matching `*_detail.h` headers.
- Provider/socket surface: `keel/socket.h` (`KlSocketProvider`), `keel/sockaddr.h`
  (address-ABI-neutral `KlSockAddr`), `keel/handle.h` (`KlSocketHandle`), `keel/net.h`, `keel/clock.h`,
  `keel/connect_op.h`.
- A built-in async DNS resolver over the datagram primitive (`keel/dns_resolver.h`).
- A freestanding client/protocol header subset (`keel/freestanding.h`).
- Additional backends and platforms alongside the existing Linux/macOS readiness engines: an io_uring
  completion backend, a portable poll()-based completion double, Windows (Winsock, WSAPoll, IOCP,
  MinGW), UEFI (EFI_TCP4/EFI_UDP4), lwIP (BSD and raw NO_SYS), and Cosmopolitan.
- A single-source version mechanism: a root `VERSION` file feeds `keel/version.h`, `keel.pc`, and the
  SBOM through a generator, enforced by a default-deny version-drift gate.

### Changed

- Every installed `keel/*.h` header now compiles standalone under C11 and C++11 with strict flags and
  guards its declarations with `extern "C"`, so the C API is directly consumable from C++11 (there is
  no separate C++ API). This is enforced in CI.
- Installed headers are exactly a reviewed manifest (not a wildcard); internal headers are never
  installed. The `keel` pkg-config module name is unchanged and its `Version` is now single-sourced.
- `KL_VERSION_STRING` is derived from the single source; `KL_VERSION_NUMBER` stays numeric
  (`major*10000 + minor*100 + patch`) and a prerelease appears in `KL_VERSION_STRING` and
  `KL_VERSION_PRERELEASE`.

### Security

- The W^X posture is explicit and gated: `keel/keel.h` forbids `dlopen`, JIT, and runtime dynamic code;
  no backend uses dynamic loading or global mutable registration.
- Untrusted-input parsers are covered by libFuzzer targets (HTTP request/response, chunked, multipart,
  WebSocket frames, DNS responses, PROXY protocol, URL), and the malformed-vtable/allocator rejections
  above turn previously-undefined inputs into clean, fail-closed errors.

### Deprecated

- None.

### Fixed

- This candidate consolidates the fixes made across the development series since v2.9.0; individual
  fixes are recorded in the Git history. No behavioral regression relative to v2.9.0 is intended beyond
  the breaking changes listed above.

## Prior releases

Detailed per-release notes were not maintained before 3.0; the release history is the Git tags below
(dates are the tag commit dates). This changelog begins tracking notable changes at 3.0.0-rc.1.

| Tag | Date |
|-----|------|
| v2.9.0 | 2026-07-18 |
| v2.8.0 | 2026-07-17 |
| v2.7.1 | 2026-06-21 |
| v2.7.0 | 2026-06-21 |
| v2.6.3 | 2026-06-21 |
| v2.6.2 | 2026-06-20 |
| v2.6.1 | 2026-06-19 |
| v2.6.0 | 2026-06-19 |
| v2.5.1 | 2026-06-19 |
| v2.5.0 | 2026-06-19 |
| v2.4.0 | 2026-06-19 |
| v2.3.3 | 2026-06-19 |
| v2.3.2 | 2026-06-19 |
| v2.3.1 | 2026-06-19 |
| v2.3.0 | 2026-06-19 |
| v2.2.1 | 2026-06-18 |
| v2.2.0 | 2026-06-05 |
| v2.1.2 | 2026-06-04 |
| v2.1.1 | 2026-06-02 |
| v2.1.0 | 2026-06-02 |
| v2.0.0 | 2026-06-01 |
