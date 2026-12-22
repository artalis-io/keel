# Public API and ABI changes, v3.6.0 to 4.0

The installed public surface of Keel 4.0 compared with tag v3.6.0. It is derived from the tree, not
from commit history, by three independent methods, which agree:

1. a prototype and declaration diff of `include/keel/*.h` (every `kl_*` function, every public struct's
   fields, every `KL_*` macro, every enum constant and public typedef) between v3.6.0 and main;
2. the reviewed public-surface manifests in [docs/f2/](../f2/README.md) (`public_headers.txt`,
   `public_functions.tsv`, `public_types.tsv`, `type_classification.tsv`), diffed over the same range;
3. the external symbols of `libkeel.a` (`nm -g`, default macOS build) of both trees.

Refreshed on the 4.0.0-rc.2 candidate (2026-12-22; [rc_gate.md](rc_gate.md)), with the commands at
the end. Since 65900914, where it was first recorded, the public headers changed only in a comment
(`kl_http_server_route` in `http_server.h`) up to rc.1. Since rc.1 (v4.0.0-rc.1), the rc.2
corrections added one macro, `KL_HTTP_CLIENT_MAX_INTERIM_RESPONSES` (`http_client.h`, 16), added
one internal field to `KlStream` (`in_deliver`, in the opt-in layout header `stream_detail.h`; not
part of the ABI, see below), and changed comments only in `http_server.h` (the drain's status list
names 400), `stream.h` (a close begun from the read callback) and `websocket_server.h`
(`ping_interval_ms`); no prototype changed. On the candidate the version macros are `4.0.0-rc.2`,
prerelease `rc.2`, number 40000. The exported symbol set of the default macOS build is identical to
rc.1's, so the export counts are unchanged. In the manifest view (method 2), `public_functions.tsv` gained two rows since 65900914,
`kl_decompress_stream_feed` (`decompress.h`) and `kl_http1_response_parser_llhttp_s`
(`http_client.h`): the inventory tool had skipped functions with a function-pointer parameter
(fixed in f2ea9634). Both are declared in v3.6.0's headers, so they are not additions, although the
manifest diff against v3.6.0's own manifest lists them.

**Summary.** No public function, type, macro, enum constant or header was removed. Six public
prototypes and one public callback type (`KlHttpAccessLogFn`) changed. Fourteen public functions,
four public types, six macros, two enum constants and one installed header were added. Seven public
structs changed layout. Every entry is in the CHANGELOG; the
consolidated migration steps are in `docs/migrations/3.6-to-4.0.md`.

CHANGELOG references name the subsection of the `[4.0.0-rc.1]` section and the entry's bold lead;
those marked rc.2 are in the `[4.0.0-rc.2]` section.

## Changed prototypes (source-visible)

| Symbol | v3.6.0 | 4.0 | CHANGELOG |
|--------|--------|-----|-----------|
| `kl_async_suspend` | `int (KlHttpServer *, KlHttpConn *, KlAsyncOp *)` | `int (KlHttpServer *, KlHttpConn *, KlAsyncOp *, KlAsyncToken *token)` | Breaking: "Every async suspension has its own identity" |
| `kl_async_complete` | `void (KlHttpServer *, KlAsyncOp *)` | `int (KlHttpServer *, KlAsyncToken)` | Breaking: "Every async suspension has its own identity" |
| `kl_async_cancel` | `void (KlHttpServer *, KlAsyncOp *)` | `int (KlHttpServer *, KlAsyncToken)` | Breaking: "Every async suspension has its own identity" |
| `kl_http_request_await_body` | `void (const KlHttpRequest *)` | `int (const KlHttpRequest *)` | Breaking: "`kl_http_request_await_body` and `kl_http_request_send_response` return `int`" |
| `kl_http_request_send_response` | `void (const KlHttpRequest *)` | `int (const KlHttpRequest *)` | Breaking: same entry |
| `kl_http_response_status` | `void (KlHttpResponse *, int)` | `int (KlHttpResponse *, int)` | Breaking: "A committed response refuses every change"; Upgrade notes: "Changing a response after it is committed" |
| `KlHttpAccessLogFn` (callback type) | `void (*)(const KlHttpRequest *, int status, size_t body_bytes, double duration_ms, void *)` | `void (*)(const KlHttpRequest *, int status, KlHttpAccessOutcome outcome, size_t body_bytes, double duration_ms, void *)` | Breaking: "The access log callback takes the transmission outcome"; Upgrade notes: "The access log reports each response's transmission outcome" |

## Added functions

| Symbol | Header | CHANGELOG |
|--------|--------|-----------|
| `kl_async_conn` | `async.h` | Breaking: "Every async suspension has its own identity" (API) |
| `kl_async_suspended` | `async.h` | Breaking: same entry (API) |
| `kl_http_server_exec_transfer_in` | `http_server.h` | Added: "The server loop's execution context, and an annotation for handing it to another thread"; Breaking: "The innermost frame that grants request authority" |
| `kl_http_server_exec_transfer_out` | `http_server.h` | Added: same entry |
| `kl_http_server_set_max_body_size` | `http_server.h` | Added: "`kl_http_server_set_max_body_size()` sets the server-wide body limit after init" |
| `kl_http_request_end_keepalive` | `http_request.h` | Added: "`kl_http_request_end_keepalive(req)`" |
| `kl_http_response_committed` | `http_response.h` | Added: "`kl_http_response_committed`" |
| `kl_http_response_stream_fail` | `http_response.h` | Added: "`kl_http_response_stream_fail()` fails a begun stream on purpose" |
| `kl_http_response_stream_abort` | `http_response.h` | Added: "`kl_http_response_stream_abort()`" |
| `kl_http_response_stream_on_close` | `http_response.h` | Added: "HTTP/2 streamed responses, server-sent events included" |
| `kl_http_router_seal` | `http_router.h` | Added: "`kl_http_router_seal()` / `kl_http_router_is_sealed()`" |
| `kl_http_router_is_sealed` | `http_router.h` | Added: same entry |
| `kl_event_ctx_teardown_begin` | `event_ctx.h` | Fixed: "Closing an io_uring loop no longer lets the kernel use memory Keel has released" |
| `kl_thread_pool_stack_size` | `thread_pool.h` | Added: "`KlThreadPoolConfig.stack_size` sets the worker thread stack" |

## Added types, macros and headers

| Item | Kind | Header | CHANGELOG |
|------|------|--------|-----------|
| `KlAsyncToken` | struct, caller-owned value (fields internal) | `async.h` | Breaking: "Every async suspension has its own identity" |
| `KlHttpServerExecOwner` | struct, caller-owned value (fields internal) | `http_server.h` | Breaking: same entry (ABI); Added: execution context entry |
| `KlHttpStreamCloseFn` | callback typedef | `http_response.h` | Added: "HTTP/2 streamed responses" |
| `KlHttpAccessOutcome` | enum: `KL_HTTP_ACCESS_COMPLETED`, `KL_HTTP_ACCESS_FAILED` | `http_server.h` | Breaking: "The access log callback takes the transmission outcome" |
| `KL_HTTP_RESPONSE_MAX_HEADERS` | macro (64) | `http_response.h` | Breaking: "HTTP/1.x refuses the 65th application header field"; Upgrade notes: "Response header limit" |
| `KL_ASYNC_TOKEN_NONE` | macro | `async.h` | Breaking: "Every async suspension has its own identity" |
| `KL_ALLOC_ALIGNMENT` | macro (build-configured) | `allocator.h`, value from `alloc_config.h` | Breaking: "Allocation alignment is part of the allocator contract" |
| `KL_STATIC_ASSERT_ALLOC_ALIGN` | macro | `allocator.h` | Breaking: same entry |
| `KL_HTTP2_BODY_DEFERRED` | macro (session `read_body` result) | `http2_server.h` | Added: "HTTP/2 streamed responses" |
| `KL_HTTP_CLIENT_MAX_INTERIM_RESPONSES` | macro (16) | `http_client.h` | rc.2, Fixed: "HTTP clients: interim responses are bounded" |
| `<keel/alloc_config.h>` | generated installed header; also `-DKL_ALLOC_ALIGNMENT=<n>` in `pkg-config --cflags keel` | | Breaking: "Allocation alignment is part of the allocator contract" |

## Changed struct layouts (ABI; recompile)

| Type | Change | CHANGELOG |
|------|--------|-----------|
| `KlAsyncOp` | `int _terminal` replaced by `uint64_t _gen` (internal) | Breaking: "Every async suspension has its own identity" (ABI) |
| `KlHttpServer` | appended (internal): `async_gen_last`, `exec_owner_tag`, `exec_bound`, `exec_depth`, `freeing`, `carry_due_count`, `carry_pass_running`, `carry_iter`; the embedded `KlHttpRouter` grows, moving every field after `router` | Breaking: suspension identity (ABI), "The routing table is immutable while serving" (ABI); Changed: "Binary: `KlHttpServer` has grown"; Fixed: the `kl_http_server_free` teardown entry. Measured: 1168 bytes at v3.6.0 and 1224 at 4.0 on macOS arm64; 1184 and 1232 on x86-64 Linux (glibc, GCC 13); i386 not re-measured |
| `KlHttpRouter` | appended `int sealed` | Breaking: "The routing table is immutable while serving" |
| `KlHttpResponse` | appended `stream_sink`, `stream_sink_ctx`, `stream_close_fn`, `stream_close_ctx`, `head_committed`, `hdr_derived` | Breaking: "A committed response refuses every change" (measured: 312 bytes at v3.6.0 and 352 at 4.0 on macOS arm64 and on x86-64 Linux; i386 not re-measured); Changed: "Binary: `KlHttpResponse`, `KlHttp2ServerSession` and `KlHttp2ServerCallbacks` have grown" |
| `KlHttp2ServerSession` | appended optional ops `submit_stream_response`, `resume_body`, `reset_stream`, `stream_activity`, `receiving_headers` | Changed: "Binary: ... have grown" (custom sessions must recompile: the vtable has no size field) |
| `KlHttp2ServerCallbacks` | appended `read_body` | Changed: same entry |
| `KlThreadPoolConfig` | appended `size_t stack_size` (16 to 24 bytes on 64-bit targets, 12 to 16 on 32-bit) | Added: "`KlThreadPoolConfig.stack_size`" (ABI) |

Not counted above: `KlStream` is an opaque type whose layout is published only in the opt-in
`stream_detail.h` (`docs/f2/type_classification.tsv`: `opt-in-unstable-layout`), so its layout is
not part of the ABI. rc.2 adds an internal field (`int in_deliver`); its size is unchanged on 64-bit
targets and grows on 32-bit ones (rc.2, Changed: "`KlStream` gains an internal field"). Code that
embeds a `KlStream` through `stream_detail.h` must recompile, as for every candidate.

## Behaviour-contract changes with no declaration change

Signatures alone do not show these; each is a call that is now refused or an outcome that changed.
The migration guide covers every row, in a numbered entry or in its "Further behaviour changes"
list (its "Incompatibility map" gives the entry for each).

| Area | Change | CHANGELOG |
|------|--------|-----------|
| Suspension | refused for a pending op, a foreign or idle connection, a plain route's body callbacks; an unresolved deadline cancels | Breaking: "`kl_async_suspend` refuses an op that is still pending", "... a connection that is not handling a request", "An expired deadline ..." |
| Frame authority | release builds refuse suspend and the request writers off the driving frame | Breaking: "The innermost frame that grants request authority ..." |
| Cut request body | `on_error` is a notification after the close is committed | Breaking: "A body reader's `on_error` for a cut body ..." |
| Response commitment | every setter and begin refused once committed | Breaking: "A committed response refuses every change" |
| Header ownership | derived headers go with their body; CL/TE, CE while compressed, empty name and ':' refused | Breaking: "Header ownership ..." |
| Header field limit | the 65th application field refused on HTTP/1.x and HTTP/2 (HTTP/2 no longer drops fields); CORS answers 500 when its fields do not fit | Breaking: "HTTP/1.x refuses the 65th application header field"; Changed: "The CORS middleware propagates a refused field"; Fixed: "HTTP/2 no longer drops response header fields past the 64th line" |
| Access log | every committed HTTP/1.x response logged exactly once with an outcome | Breaking: "The access log callback takes the transmission outcome" |
| Idle connection | closed without a 408 | Changed: "An idle HTTP/1.1 connection is closed without a 408" |
| NULL out-pointers | begin/end stream family refuses NULL before any change | Fixed: "The begin/end stream family refuses NULL before any change" |
| Symbol namespace | private cross-file symbols renamed to `kl_internal_`; 43 porting interfaces keep their names | Changed: "Internal symbols carry the `kl_internal_` prefix; the porting interfaces are inventoried" |
| One body | begin refused after a body; body setters refused after a begin | Breaking: "Beginning a stream on a response that already has a body is refused"; Changed: "The body setters ... refuse a response whose stream has begun" |
| Body limit | `max_body_size` on every HTTP/1.1 route | Breaking: "`KlHttpServerConfig.max_body_size` applies to every route" |
| Post-answer discard | capped by `reject_drain_max_bytes` alone | Breaking: "The discard after a committed answer is capped by `reject_drain_max_bytes` alone" |
| Routing | registration refused once the run started | Breaking: "The routing table is immutable while serving" |
| Allocators | blocks aligned to `KL_ALLOC_ALIGNMENT`; realloc `new_size > 0` | Breaking: the two allocator entries |
| Execution order | resumed input deferred to a later iteration | Changed: "Execution order: `kl_async_complete` may still invoke the resume callback ..." |
| Watchers | refused add/mod keeps the previous registration; del cancels a posted connect | Changed: the watcher failure contract and `kl_watcher_del` entries; Fixed: "A refused `kl_watcher_add` or `kl_watcher_mod` keeps the previous registration" |
| Send failure | a failed buffered or file send is terminal; access log semantics | Fixed: "Preserve terminal failure after TLS response write errors" |
| `KlTls.write` | -1 is terminal, latched by the adapter | Fixed: same entry; `include/keel/tls.h` |
| Connection close | a handler's own `Connection: close` closes | Fixed: "A handler's own `Connection: close` now closes the connection" |
| lwIP raw | slot handle from `socket()`; graceful straggler close | Fixed: "lwIP raw: an outbound connection's handle names that connection alone"; Changed: the `kl_watcher_del` entry |
| NULL response | setters refuse a NULL response | Fixed: "Response setters refuse a NULL response" |
| `peer_cert` | -1 when the certificate changed in the session | Fixed: "OpenSSL-family adapter: a returned `KlPeerCert.der` keeps its address ..." |
| Apple cork | the POSIX provider does not cork on Apple | Fixed: "A file response's last bytes no longer wait on macOS" |
| Request framing | a `Transfer-Encoding` that does not end in `chunked`, or has no coding, is refused and closed; HTTP/1.0 with `Transfer-Encoding` not kept alive | rc.2, Security: "HTTP/1.1 request smuggling through a Transfer-Encoding that does not end in `chunked`" |
| Refused request head | answered `400 Bad Request` with `Connection: close` (before, closed without a response) | rc.2, Changed: "A request head the HTTP/1 parser refuses is answered `400 Bad Request`" |
| mbedTLS `peer_cert` | `verified` is 1 only when verification ran and passed | rc.2, Security: "mbedTLS adapter: `KlPeerCert.verified` could report an unverified certificate as verified" |
| HTTP clients | more than 16 interim responses fail with `KL_ERR_PARSE`; one async receive callback reads at most 128 KiB | rc.2, Fixed: "HTTP clients: interim responses are bounded", "Async HTTP client: a peer that kept sending could hold the event loop" |
| `KlStream` read callback | a close begun in it fires `on_close` after the callback returns | rc.2, Fixed: "`KlStream`: closing from the read callback" |
| Completion providers | `KL_COMP_READ` end of input: `ok` 1 with no bytes is a FIN, `ok` 0 a reset, error or cancel | rc.2, Fixed: "Completion backends report the end of a client's input the same way" |
| WebSocket auto-ping | an interval behind queued output is answered only by that output moving | rc.2, Fixed: "WebSocket auto-ping: inbound frames no longer keep a stalled backlog alive" |

## Exported symbols: public, porting interfaces, private (`kl_internal_`)

Every symbol `libkeel.a` exports is now in one of three categories (CHANGELOG, Changed: "Internal
symbols carry the `kl_internal_` prefix; the porting interfaces are inventoried";
[compatibility.md](../contracts/compatibility.md), "What the public API is"):

- **public application API**: declared in a supported public header, `kl_` prefix;
- **supported porting interfaces**: 43 hooks a freestanding or platform port defines or replaces at
  link time, keeping their `kl_` names, listed in compatibility.md and with their evidence in
  `tools/data/porting_interface.tsv`; stable within 4.x;
- **private implementation**: the cross-file functions and objects no public header declares, renamed
  from `kl_<name>` to `kl_internal_<name>` (398 across every build configuration; the old-to-new map
  is `tools/data/internal_symbols.tsv`). They may change without notice. Code that declared one of
  them itself no longer links. `make check-symbol-namespace` (with `-selftest` and `-freestanding`)
  holds the build to these categories.

`nm -g` of the default macOS `libkeel.a` of the candidate (identical to main 65900914's counts; on
rc.2, re-measured on 34a85fde, the same symbol set as v4.0.0-rc.1):

| | v3.6.0 | 4.0.0-rc.2 |
|---|---|---|
| external symbols | 804 | 883 |
| `kl_` public (declared in a public header) | | 337 |
| `kl_` porting interfaces | | 43 |
| `kl_internal_` private | | 377 |
| all `kl_` / `kl_internal_` | 680 | 757 |
| other (`keel__` internals, the vendored llhttp parser) | 124 | 126 |

Of v3.6.0's 680 `kl_` names, 314 no longer exist under that name in this build: 312 are now
`kl_internal_` names (the rest of the name kept) and 2 internals were removed. The other 65
`kl_internal_` symbols are internals added since v3.6.0. The fourteen public functions added since
v3.6.0 are listed above. The 398 count covers every build configuration (backends, Windows,
freestanding); one macOS build links 377 of them.

## Reproducing this inventory

```sh
git archive v3.6.0 include/keel | tar -x -C old
git archive <candidate> include/keel | tar -x -C new
diff -r old/include/keel new/include/keel           # then review prototypes and struct bodies
git diff v3.6.0 <candidate> -- docs/f2/             # the manifest view
nm -g -U libkeel.a | awk '$2 ~ /^[TDSBC]$/ {print $3}' | sort -u   # per tree, then comm -3
```
