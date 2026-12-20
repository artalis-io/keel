# KEEL: Development Guide

## Build

```bash
make                 # build libkeel.a (epoll on Linux, kqueue on macOS)
make BACKEND=poll    # readiness: poll() (universal POSIX fallback)
make BACKEND=iouring # completion: io_uring (Linux 5.6+, SQE/CQE + splice; needs liburing)
make BACKEND=iocp    # completion: IOCP (Windows)
make BACKEND=pollcomp# completion: portable poll()-based double (test the completion driver on any POSIX host)
make BACKEND=winselect # readiness: Winsock select() (Windows default; BACKEND=wsapoll is an alias)
make CC=cosmocc      # build with Cosmopolitan C (APE, auto-selects poll backend)
make CC=cl           # native MSVC on Windows (source scripts/msvc-env.sh first; docs/msvc_build.md)
make test            # build and run the unit-test suites (tests/, tests/protocols/)
make examples     # build the example programs under examples/
make bench        # build bench server + run 4-endpoint wrk benchmark suite
make debug        # debug build with ASan + UBSan (recompiles from clean)
make analyze      # Clang static analyzer (scan-build)
make cppcheck     # cppcheck static analysis
make fuzz         # build libFuzzer fuzz targets (requires clang)
make coverage     # code coverage report (Linux, requires lcov)
make install      # install lib + headers + pkg-config (PREFIX=/usr/local)
make uninstall    # remove installed files
make clean        # remove all build artifacts
```

## Project Structure

- `include/keel/`: Public headers. Each module is a `.h` file. `keel.h` is the umbrella.
- `src/`: Generic substrate source (event/completion driver, sockets, datagram machine, allocator, timer, …). Each module is a `.c` file.
- `src/protocols/<family>/`: Protocol implementations, one dir per family: `http/` (incl. the llhttp parser backends `http1_parser_llhttp.c`/`http1_response_parser_llhttp.c`), `http2/`, `websocket/`, `dns/`, `proxy_protocol/`. Their unit tests mirror at `tests/protocols/<family>/`. Substrate never includes a protocol header (gate G1).
- `vendor/`: Vendored libraries (llhttp, utest.h). Do not modify.
- `tests/`: Unit tests using Sheredom's utest.h framework.
- `examples/`: Example programs (run `ls examples/*.c`). Covers the sync/async server and client, TLS, HTTP/2, WebSocket, SSE, streaming, body readers, thread pool, connection pool, redirect, proxy, compression, a custom socket provider, and the lwIP integration (`examples/lwip/`).
  - Compression backend also provides decompression (`decompress_miniz.c`) for client-side use.
- `docs/`: Architecture and roadmap documentation.

## Architecture

**Three orthogonal axes** (see `docs/archive/audits/keel_axis_audit.md`), each independently replaceable:

- **Event axis**: `event.h` (readiness) + `completion.h` + the completion driver (platform-independent). Readiness backends: `event_epoll.c` / `event_kqueue.c` / `event_winselect.c` (Winsock `select()`) / `event_poll.c`. Completion backends: `event_iouring.c` (Linux SQE/CQE + splice), `event_iocp.c` (Windows), `event_pollcomp.c` (a portable `poll()` completion double for CI/ASan). Capability negotiation (`src/event_caps.h`: `KL_EVENT_CAP_READINESS | _NATIVE_FD | _COMPLETION`) matches a loop to a compatible socket provider.
- **Socket axis**: `src/socket.h` (`KlSocketProvider` vtable + pointer-width `KlSocketHandle`, `include/keel/handle.h`). Providers: `socket_posix.c`, `socket_winsock.c`; overlapped providers live in their event TUs (iouring/iocp/pollcomp). lwIP (BSD + raw NO_SYS) and UEFI EFI_TCP4/UDP4 ship under `integrations/`. Selected on `KlEventCtx.sockets` / `KlHttpServerConfig.sockets` / `KlHttpClientConfig.sockets`.
- **Protocol axis**: `http_connection.c`, `http2_server.c`, `websocket.c`, the `http_client_*` TUs (`http_client_async.c` / `http_client_sync.c` / `http_client_common.c`), `http2_client.c`, `websocket_client.c`, `http_sse.c`, the `KlTls` vtable, body readers, `http_response.c` (all under `src/protocols/<family>/`). These sit above both axes and go through `conn_read`/`conn_write` + the socket seam; they never include a platform networking header or call an event engine directly.

`integrations/` holds bring-your-own adapters that keep core `libkeel` unchanged, grouped by role under `integrations/<role>/<backend>/`: `platform/lwip/` (BSD sockets + a raw NO_SYS completion provider), `platform/uefi/` (a freestanding EFI_TCP4/UDP4 provider, stock async `KlHttpClient` on bare firmware; see `docs/archive/phases/phase10_uefi_feasibility_design.md`), `tls/{mbedtls,openssl,boringssl,libressl}/` (TLS), `http2/nghttp2/` (HTTP/2 session), `codec/miniz/` (compression). Each backend's own tests live in `integrations/<role>/<backend>/tests/`. An integration reaches core only through the public `include/keel/*.h` surface or the frozen substrate-seam allowlist, never a protocol header (gates G2/G3).

Below the axes, orthogonal modules, each independently testable:

1. **allocator**: Bring-your-own allocator interface + default stdlib wrapper
2. **event**: Readiness (epoll / kqueue / Windows select() / poll) + completion (io_uring SQE/CQE + splice / IOCP / a portable pollcomp double) behind one `KlEventLoop` interface; capability-negotiated against the socket provider
3. **event_ctx**: Composable event loop context (KlEventCtx: loop + allocator + watcher list)
4. **request**: Parsed HTTP request struct (header-only, zero alloc)
5. **parser**: Pluggable request/response parser vtables (ships with llhttp backend)
6. **response**: Response builder: buffered (writev), sendfile, or streaming chunked
7. **router**: Route matching with `:param` extraction + middleware chain. Routes are registered before run; the table is immutable while serving (`kl_http_server_run` seals the router, a later `kl_http_server_route*` / `_use*` / `_ws_upgrade` returns -1)
8. **connection**: Pre-allocated connection pool + state machine + timeout sweep
9. **server**: Top-level glue: init, bind, async event loop, stop (handlers can be sync or async)
10. **body_reader**: Pluggable body reader vtable + built-in buffer reader
11. **body_reader_multipart**: RFC 2046 multipart/form-data state machine parser
12. **chunked**: RFC 7230 parser-agnostic chunked transfer-encoding decoder
13. **cors**: Built-in CORS middleware with configurable origins/methods/headers
14. **tls**: Pluggable TLS transport vtable (bring-your-own backend)
15. **async**: Connection suspension for async operations (uses KlEventCtx)
16. **thread_pool**: Worker thread pool with `KlWakeup`-based event loop wakeup
17. **url**: URL parser (http/https/ws/wss, IPv6, CRLF injection guard)
18. **client**: HTTP/1.1 client: sync (blocking) + async (event-driven via KlEventCtx), response streaming (push) + request streaming (chunked pull). Async connect uses Happy Eyeballs (RFC 8305): races the resolved address list with a configurable Connection Attempt Delay, first handshake wins, plus an overall request deadline timer
19. **websocket_client**: Async WebSocket client with masked frames (RFC 6455)
20. **h2_client**: HTTP/2 client with pluggable session vtable (multiplexed streams)
21. **resolver**: Pluggable async DNS resolver vtable (bring-your-own backend)
22. **sse**: Server-Sent Events helper: line framing over chunked streaming (zero alloc)
23. **error**: Diagnostic error codes (KlError enum) + kl_strerror()
24. **timer**: One-shot timer scheduling on KlEventCtx (min-heap, checked per event loop tick)
25. **client_pool**: HTTP client connection pool: caches idle TCP+TLS connections keyed by (host, port, is_tls) for keep-alive reuse
26. **redirect**: HTTP redirect following: automatic 3xx redirect with RFC 7231/7538 method transformation, cross-origin auth stripping, URL resolution
27. **compress**: Pluggable response compression vtable: single-shot buffer + streaming chunked, with KlCompressConfig on KlHttpServerConfig for server-wide use
28. **decompress**: Pluggable response decompression vtable: single-shot buffer + streaming, with KlDecompressConfig on KlHttpClientConfig for client-side use
29. **drain**: Backpressure write buffer: buffers unsent data on would-block, flushes on write-readiness, with on_drain callback and max_size cap
30. **file_io**: Pluggable async file I/O vtable: submit/cancel/tick lifecycle. Its io_uring async-read backend was retired; file responses now ride zero-copy `splice` on the io_uring completion backend (`kl_file_io_create` is a NULL stub)
31. **resolver_cache**: Caching DNS resolver decorator: wraps any KlResolver, caches successful results with configurable TTL/capacity, transparent to consumers
32. **proxy_protocol**: PROXY protocol v1/v2 header parser + CIDR trust matching (recover the real client address behind an L4 load balancer; gated by `proxy_trusted_cidrs`)
33. **datagram**: `KlDatagram`, the Tier-1 datagram primitive over `KlEventCtx`: a caller-owned, single-threaded, event-loop-driven handle over a prepared UDP fd, validated live across every backend (readiness epoll/kqueue/poll/Windows select() + completion pollcomp/io_uring/IOCP/lwIP-raw/EFI_UDP4) with a **STABLE** function+type contract (opt-in layout via `<keel/datagram_detail.h>`). One-call socket create/configure/bind/adopt (`kl_datagram_socket_init` + `KlDatagramSocketConfig`), provider-neutral `kl_datagram_connect`, async per-datagram receive with source + local (dest) address via `IP_PKTINFO`, a fixed-slot whole-datagram send queue with on-drain backpressure (`kl_datagram_send` + `KlDatagramMessage`), source-pinned sends + per-packet TOS/ECN, multicast/broadcast (`kl_datagram_multicast_join`/`leave` + `SO_BROADCAST`, `IP_MULTICAST_TTL`/`LOOP`/`IF`), transparent `recvmmsg`/`sendmmsg` batching + UDP GSO/GRO offload (Linux; per-datagram/plain fallbacks elsewhere), and ECN/TOS/DSCP marking (`kl_datagram_set_tos`, `kl_datagram_recv_tos`, `KL_TOS()`/DSCP defines). Confirmed-detachment close (`kl_datagram_close_begin`/`_cancel` → drive loop → `_free`). Base for portable message protocols (a future QUIC/HTTP-3, mDNS/CoAP) and the built-in DNS resolver (see `docs/archive/designs/udp_design.md`, `docs/contracts/datagram.md`)
34. **dns_resolver**: Built-in async DNS resolver over `KlDatagram` implementing the `KlResolver` vtable: non-blocking, dual-family A+AAAA queries issued concurrently (RFC 8305) with per-family timeout/retransmit, a Resolution-Delay cap (§3) so a slow/absent family never stalls, and a family-interleaved multi-address result (§4, preferred family first); plus `/etc/hosts` lookup, EDNS0, multiple nameservers with failover, `resolv.conf` `search`/`ndots` expansion, persistent TCP fallback (RFC 7766) on truncated (TC) responses, a per-nameserver pipelined, idle-closed connection routed through a `(fd, KlTls*)` I/O helper (the DoT hook), and DNS cookies (RFC 7873, on by default): a per-nameserver client cookie + learned server cookie carried in an EDNS0 COOKIE option, with echoed-client-cookie spoof rejection and a bounded BADCOOKIE retry, replacing the blocking `getaddrinfo` fallback. The bounds-safe response parser (`kl_dns_parse_response`, which also collects the full multi-address list) is fuzzed (`fuzz_dns`)
35. **wakeup**: `KlWakeup`, the public cross-thread event-loop wakeup channel: a connected handle pair whose `.rd` registers as a `KlWatcher` and whose `.wr` any thread may signal, so a foreign thread can reach `kl_async_complete` (loop-thread-only) safely. A pipe where a pipe is watchable, a loopback socket pair where it is not (the Windows select() backend and IOCP watch sockets only), so one piece of caller code runs on every backend. `KlThreadPool` uses it internally; callers use it directly when the completion signal comes from somewhere the pool does not own
36. **pipe**: Windows Named Pipes as `KlStream`s (`<keel/pipe.h>`). Client `kl_pipe_connect` and listener `kl_pipe_listen` (each accepted client arrives as a `KlPipeStream`, bound with `kl_pipe_bind`). Local `\\.\pipe\` names only, IOCP engine only (every other engine/platform returns `KL_PIPE_UNSUPPORTED` before any OS call; no readiness emulation). NOT a socket: the `HANDLE` never becomes a `KlSocketHandle` or reaches `KlSocketProvider`. Generic glue `src/pipe_stream.c` over two seams: `src/platform_pipe.h` (PAL client open / server instance create / close, `platform_pipe_win.c`) and `src/completion_pipe.h` (overlapped `ReadFile`/`WriteFile`/`ConnectNamedPipe` on the port, implemented in `event_iocp.c`, stubbed by `completion_pipe_absent.c`), with lifetime by a `KlCompLife` token. The listener is `KlListener`'s object handoff family (`on_accept_obj`/`dispose_obj`, `kl_listener_on_accepted_obj`). Server instances: current-user + SYSTEM DACL, remote clients rejected, first instance claims the name. See `docs/architecture/windows_named_pipes.md`, `docs/architecture/listener_accept_handoff.md`
37. **anon_pipe**: Anonymous pipe pairs (`<keel/anon_pipe.h>`): `kl_anon_pipe_create(ctx, dir, &cfg, &stream, &peer)` returns endpoint A as a DIRECTIONAL `KlPipeStream` (read-only for `KL_ANON_PIPE_READS`, write-only for `KL_ANON_PIPE_WRITES`; the other facet is never installed) and endpoint B as a `KlAnonPipeEnd` for the embedder's spawner (`<keel/anon_pipe_native.h>`: `kl_anon_pipe_end_handle` / `_fd`), closed with `kl_anon_pipe_end_close`. Both ends non-inheritable. Windows IOCP: a private single-instance overlapped named pipe (random name, user + SYSTEM DACL, client pid verified), reusing `pipe_new`, `completion_pipe.h` and `KlCompLife`; the Windows select() backend refuses. POSIX, every engine with `KL_EVENT_CAP_NATIVE_FD` (epoll/kqueue/poll, io_uring/pollcomp via the watcher relay): `pipe2(O_CLOEXEC)`, the same `KlPipeStream` in readiness mode over the generic watcher registration (never `KlSocketProvider`), any readiness attempts a pending write (a vanished reader may surface as HUP/ERR-as-READ), and SIGPIPE is suppressed per write per thread without changing the process disposition. Cosmopolitan-on-Windows reports a full pipe writable (a tracked known defect, not worked around). Keel never spawns processes (`check-pipe-seam` R6). See `docs/architecture/process_pipe_streams.md`

**Deliberate design choices:**

- **Single-threaded event loop**: Same model as Node.js, Redis, Nginx (per-worker). No mutexes, no data races. `KlThreadPool` offloads blocking work; multi-core scaling is horizontal via `SO_REUSEPORT`.
- **O(n) router**: Linear scan over routes. A `memcmp` scan over even hundreds of routes costs nanoseconds, invisible next to network I/O. A trie would add complexity for no measurable gain.
- **O(n) timeout sweep**: Iterates all connection slots once per tick. At default `max_connections=256`, this fits in L1 cache. Not worth optimizing.
- **No built-in 503 / load shedding**: `kl_http_server_stats()` exposes connection counts so users can implement load shedding as middleware. Policy decisions (thresholds, Retry-After values) belong in application code, not the framework.
- **No global memory monitoring**: The allocator is pluggable, so the framework can't reliably track total memory. OS-level OOM handling is the right layer. Existing per-resource caps (`max_body_size`, `max_header_size`, `KlDrain.max_size`) bound the main vectors.
- **Resolver sync-completion contract**: `KlResolver.resolve()` may call `done_fn` synchronously. Decorators handle this via an `in_resolve`/`completed` sentinel pattern (see `resolver_cache.c`). This is inherent to sync-completion-capable vtables and documented rather than architecturally changed.

## Key Types

| Type | Header | Purpose |
|------|--------|---------|
| `KlHttpServer` | `http_server.h` | Server instance: config, router, pool, event loop |
| `KlHttpServerConfig` | `http_server.h` | Configuration: port, bind_addr, max_connections, timeouts, max_body_size, max_header_size, allocator, parser |
| `KlHttpRequest` | `http_request.h` | Parsed request: method, path, query, headers, content_length, body_reader |
| `KlHttpResponse` | `http_response.h` | Response builder: status, headers, body/file/stream modes |
| `KlHttpBodyReader` | `http_body_reader.h` | Vtable: on_data, on_complete, on_error, destroy |
| `KlHttpBufReader` | `http_body_reader.h` | Buffer reader: growable buffer with max_size limit |
| `KlHttpMultipartReader` | `http_body_reader_multipart.h` | Multipart parser: parts array, state machine, overlap buffer |
| `KlHttpMultipartPart` | `http_body_reader_multipart.h` | Single part: name, filename, content_type, data, data_len |
| `KlHttpMultipartConfig` | `http_body_reader_multipart.h` | Limits: max_part_size, max_total_size, max_parts |
| `KlHttp1ChunkedDecoder` | `http1_chunked.h` | Chunked TE decoder: state machine, no allocation |
| `KlAllocator` | `allocator.h` | Vtable: malloc, realloc (with old_size), free (with size) |
| `KlHttp1RequestParser` | `http1_parser.h` | Vtable: parse (returns KlHttp1ParseResult), reset, destroy |
| `KlHttp1ResponseParser` | `http1_parser.h` | Client-side response parser vtable |
| `KlHttpConn` | `http_connection.h` | Connection: fd, state, read_buf, request, response, parser, route |
| `KlHttpRouter` | `http_router.h` | Route table + match function; sealed (`kl_http_router_seal`) once the server runs |
| `KlHttpRoute` | `http_router.h` | Single route: method, pattern, handler, user_data, body_reader |
| `KlHttpMiddleware` | `http_router.h` | Middleware function: `int (*)(KlHttpRequest *, KlHttpResponse *, void *)` |
| `KlHttpMiddlewareEntry` | `http_router.h` | Registered middleware: method, pattern, fn, user_data |
| `KlHttpCorsConfig` | `http_cors.h` | CORS config: allowed origins, methods, headers, credentials |
| `KlEventLoop` | `event.h` | Platform event loop: init, add, mod, del, wait, close |
| `KlEventCtx` | `event_ctx.h` | Composable event context: loop + allocator + watcher list |
| `KlTls` | `tls.h` | Vtable: handshake, read, write, shutdown, pending, reset, set_hostname, destroy, alpn_protocol, peer_cert |
| `KlPeerCert` | `tls.h` | Verified mTLS client-cert identity: subject/issuer CN, SANs, SHA-256 fingerprint, validity window, raw DER |
| `KlTlsCtx` | `tls.h` | Opaque per-server TLS context (user-owned) |
| `KlTlsConfig` | `tls.h` | TLS config: ctx, factory, ctx_destroy |
| `KlTlsResult` | `tls.h` | Enum: OK, WANT_READ, WANT_WRITE, ERROR |
| `KlTlsFactory` | `tls.h` | Factory: creates per-connection KlTls from shared context |
| `KlWatcher` | `event_ctx.h` | Registered FD watcher: fd, callback, user_data, ctx-owned list |
| `KlWatcherFn` | `event_ctx.h` | Watcher callback: `void (*)(KlSocketHandle fd, KlEventMask ready, void *user_data)` |
| `KlAsyncOp` | `async.h` | Caller-owned async operation: conn, deadline, on_resume/deadline/cancel |
| `KlAsyncToken` | `async.h` | One suspension's identity (server, slot, generation): returned by suspend, passed to complete/cancel |
| `KlHttpServerExecOwner` | `http_server.h` | Saved execution owner of a loop hand-off (`kl_http_server_exec_transfer_in` / `_out`) |
| `KlAsyncFn` | `async.h` | Async callback: `void (*)(KlAsyncOp *op, void *user_data)` |
| `KlThreadPool` | `thread_pool.h` | Opaque thread pool: workers, work/done queues, pipe watcher |
| `KlWorkItem` | `thread_pool.h` | Work item: work_fn (worker), done_fn (event loop), cancel_fn (shutdown) |
| `KlThreadPoolConfig` | `thread_pool.h` | Config: num_workers, queue_capacity, allocator, stack_size (worker stack; 0 = 8 MiB) |
| `KlWakeup` | `wakeup.h` | Cross-thread wakeup channel: `.rd` registers as a KlWatcher, `.wr` is signalled from any thread (pipe or loopback socket pair, per platform) |
| `KlUrl` | `url.h` | Parsed URL: is_https, host, port, path |
| `KlHttpClientHeader` | `http_client.h` | Request/response header: name, value |
| `KlHttpClientResponse` | `http_client.h` | Response: status, body, headers, allocator (by value) |
| `KlHttpProxyConfig` | `http_client.h` | Proxy config: host, port, auth (borrowed pointers) |
| `KlHttpClientConfig` | `http_client.h` | Client config: timeout_ms, max_response_size, TLS, proxy, connect_attempt_delay_ms (Happy Eyeballs) |
| `KlHttpClient` | `http_client.h` | Opaque async client handle |
| `KlHttpClientDoneFn` | `http_client.h` | Async completion callback |
| `KlHttpClientStreamCfg` | `http_client.h` | Per-request streaming config: response push callbacks + request pull callback |
| `KlHttpClientBodyFn` | `http_client.h` | Response body streaming callback (push-based) |
| `KlHttpClientHeadersFn` | `http_client.h` | Response headers-complete callback |
| `KlHttpClientReadFn` | `http_client.h` | Request body streaming callback (pull-based, like read()) |
| `KlResolver` | `resolver.h` | Pluggable async DNS resolver vtable: resolve, cancel, destroy |
| `KlResolveReq` | `resolver.h` | Opaque per-request handle (resolver-owned) |
| `KlResolveResult` | `resolver.h` | Resolved address: sockaddr_storage, addrlen, ai_family |
| `KlResolveDoneFn` | `resolver.h` | Resolution completion callback |
| `KlWsClientConn` | `websocket_client.h` | WebSocket client connection handle |
| `KlWsClientConfig` | `websocket_client.h` | Client config: timeout, max_frame_size, TLS, protocol, ping_interval_ms |
| `KlWsClientCallbacks` | `websocket_client.h` | Callbacks: on_open, on_message, on_close, on_error |
| `KlHttp2ClientConn` | `http2_client.h` | HTTP/2 client connection handle |
| `KlHttp2ClientConfig` | `http2_client.h` | Config: timeout, max_streams, TLS, session factory |
| `KlHttp2ClientSession` | `http2_client.h` | Pluggable session vtable (wraps nghttp2 etc.) |
| `KlHttp2ClientHeader` | `http2_client.h` | Request/response header: name, value |
| `KlHttp2ClientResponse` | `http2_client.h` | Accumulated stream response: status, headers, body |
| `KlHttpSse` | `http_sse.h` | SSE stream handle: write_fn + write_ctx + response (zero alloc) |
| `KlError` | `error.h` | Diagnostic error enum (alloc, network, DNS, TLS, HTTP, redirect, proxy, event, thread, pipe categories) |
| `KlTimerFn` | `timer.h` | Timer callback: `void (*)(void *user_data)` |
| `KlTimerEntry` | `timer.h` | Timer heap entry: deadline_ms, cb, user_data, id |
| `KlHttpClientPool` | `http_client_pool.h` | Connection pool: flat array, idle timers, per-host limits |
| `KlHttpClientPoolConfig` | `http_client_pool.h` | Pool config: capacity, max_per_host, idle_ms |
| `KlHttpClientPoolConn` | `http_client_pool.h` | Acquired connection handle: fd, tls, reused flag |
| `KlHttpRedirectConfig` | `http_redirect.h` | Redirect config: max_redirects |
| `KlHttpRedirectClient` | `http_redirect.h` | Opaque async redirect client handle |
| `KlHttpRedirectDoneFn` | `http_redirect.h` | Async redirect completion callback |
| `KlCompress` | `compress.h` | Pluggable compression vtable: compress, feed, encoding, reset, destroy |
| `KlCompressCtx` | `compress.h` | Opaque per-server compression context (user-owned) |
| `KlCompressConfig` | `compress.h` | Compression config: ctx, factory, ctx_destroy |
| `KlCompressFactory` | `compress.h` | Factory: creates per-operation KlCompress from shared context |
| `KlHttpCompressStream` | `compress.h` | Compressed streaming handle: comp, write_fn, write_ctx, res |
| `KlDecompress` | `decompress.h` | Pluggable decompression vtable: decompress, dfeed, encoding, reset, destroy |
| `KlDecompressConfig` | `decompress.h` | Decompression config: ctx, factory, ctx_destroy (shares KlCompressCtx) |
| `KlDecompressStream` | `decompress.h` | Decompression stream handle: decomp, alloc, error |
| `KlDrain` | `drain.h` | Backpressure write buffer: write_fn, buf, max_size, on_drain |
| `KlDrainWriteFn` | `drain.h` | Writer callback: `kl_ssize_t (*)(const char *data, size_t len, void *ctx)` |
| `KlDrainCb` | `drain.h` | Drain callback: `void (*)(void *ctx)` |
| `KlFileIO` | `file_io.h` | Pluggable async file I/O vtable: submit, cancel, tick, destroy |
| `KlFileIOResult` | `file_io.h` | File I/O completion result: udata + bytes read |
| `KlResolverCacheConfig` | `resolver_cache.h` | Cache config: ttl_ms, capacity |
| `KlHttpServerStats` | `http_server.h` | Read-only server load snapshot: active_connections, max_connections, async_suspended, listen_paused |
| `KlDatagram` | `datagram.h` | Tier-1 datagram primitive: caller-owned handle over a prepared UDP fd; async recv (source + local addr), fixed-slot send queue with on-drain backpressure, confirmed-detachment close. STABLE contract; opt-in layout via `datagram_detail.h` |
| `KlDatagramSocketConfig` | `datagram.h` | Datagram socket config: ctx, sockets, family, bind_addr/port, reuse_addr/port, recv_pktinfo/recv_tos/recv_gro, so_rcvbuf/sndbuf, tos, broadcast, multicast_ttl/disable_loop/iface/group, queue_policy, send_slots/slot_cap/byte_budget, recv_cap, want/optional/rx caps, allocator |
| `KlDatagramMessage` | `datagram.h` | One outbound datagram (borrowed, copied before send returns): data, len, peer, local (source-pin), tos, flags |
| `KlDatagramSendStatus` | `datagram.h` | Send result: ACCEPTED / WOULD_BLOCK / TOO_LARGE / UNSUPPORTED / CLOSED / ERROR |
| `KlDnsResolverConfig` | `dns_resolver.h` | DNS resolver config: nameserver, port, timeout_ms, attempts, prefer_ipv6, allocator (`kl_dns_resolver_create` returns a `KlResolver *`) |
| `KlPipeStream` | `pipe.h` | Opaque Windows Named Pipe client: owns the pipe handle + the `KlStream` over it (`kl_pipe_stream`); memory outlives every posted op |
| `KlPipeConfig` | `pipe.h` | Pipe client config: read_capacity, write_capacity, on_data, on_close, user_data |
| `KlPipeStatus` | `pipe.h` | `kl_pipe_connect` / `kl_pipe_listen` outcome: OK / ABSENT / BUSY / DENIED / INVALID / UNSUPPORTED / NOMEM / ERROR / IN_USE |
| `KlPipeListener` | `pipe.h` | Opaque Windows Named Pipe listener over `KlListener`'s object handoff family; accepted clients arrive as `KlPipeStream`s |
| `KlAnonPipeDir` | `anon_pipe.h` | Endpoint A's role: `KL_ANON_PIPE_READS` (read-only stream) / `KL_ANON_PIPE_WRITES` (write-only stream) |
| `KlAnonPipeEnd` | `anon_pipe.h` | The child's native end of a pair (opaque; zero = empty); native value via `anon_pipe_native.h`; closed with `kl_anon_pipe_end_close` |
| `KlPipeListenConfig` | `pipe.h` | Listener config: instances (accept window), per-stream read/write capacity, on_accept, on_close, user_data |

## Git

- When committing, do NOT add any Co-Authored-By trailers.
- Do NOT add "Generated with Claude Code" or similar attribution to PRs.

## Conventions

- C11, compiled with `-Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Werror`
- `-fstack-protector-strong` for buffer overflow detection
- No direct malloc/free; all allocation through `KlAllocator` interface
- Public API symbols use the `kl_` prefix and are declared in supported public headers. Private cross-translation-unit implementation symbols use `kl_internal_`. Supported porting-interface exceptions are explicitly inventoried. Translation-unit-local functions should remain static where appropriate. (Public examples: `kl_http_router_init`, `kl_http_response_json`; the porting interfaces are listed in `tools/data/porting_interface.tsv`; `make check-symbol-namespace` enforces the rule.)
- Header-only code in `http_request.h` uses `static inline`
- Vendor code compiled with `-w` (relaxed warnings, no `-Werror`)
- Integer overflow guards: check against `SIZE_MAX/2` or `INT_MAX/2` before arithmetic
- TLS wraps transport; all I/O goes through `conn_read`/`conn_write` helpers when TLS is active
- Error handling: return `-1` on failure, `0` on success (or positive value). Stateful structs store `KlError last_error`; set at the point of `return -1`, retrieve with `kl_strerror(err)`.
- Resource cleanup: every `_init` has a corresponding `_free`

## Body Reader Pattern

Body readers use a vtable interface:

```c
struct KlHttpBodyReader {
    int  (*on_data)(KlHttpBodyReader *self, const char *data, size_t len);
    void (*on_complete)(KlHttpBodyReader *self);
    void (*on_error)(KlHttpBodyReader *self);
    void (*destroy)(KlHttpBodyReader *self);
};
```

Factory signature: `KlHttpBodyReader *(*factory)(KlAllocator *alloc, KlHttpRequest *req, void *user_data)`

- Factory is called after headers are fully parsed (header pointers still valid)
- `on_data` is called as body chunks arrive; return `-1` to abort (triggers 413)
- `on_complete` signals end of body; handler is invoked after this
- `on_error` is called on connection errors; clean up partial state
- `destroy` frees all reader resources

To add a new reader: implement the 4 vtable functions, write a factory, register per-route.

## Middleware Pattern

Middleware uses the `KlHttpMiddleware` function signature:

```c
typedef int (*KlHttpMiddleware)(KlHttpRequest *req, KlHttpResponse *res, void *user_data);
```

- Return `0` → continue to next middleware / handler
- Return non-zero → short-circuit (response must already be written)
- Patterns: `/*` = prefix match, `/exact` = exact match, `*` method = any method
- `req->ctx` (`void *`) enables middleware→handler data passing

### Two-Phase Middleware

Middleware runs in two phases:

```
headers → route match → init response → PRE-BODY middleware → ws/h2 → body reading → POST-BODY middleware → handler
```

**Pre-body** (`kl_http_server_use()` / `kl_http_router_use()`):
- Runs before body is read; ideal for rate limiting, CORS, auth via headers
- Short-circuit disables keep-alive (body may be unread)

**Post-body** (`kl_http_server_use_post()` / `kl_http_router_use_post()`):
- Runs after body is fully consumed; can access `req->body_reader` data
- Short-circuit preserves keep-alive (body already consumed)
- Use for middleware that needs form body access (e.g. CSRF token validation)

Built-in: `kl_http_cors_middleware` (pass `KlHttpCorsConfig *` as user_data), pre-body.

To add a new middleware: implement the `KlHttpMiddleware` signature, register with `kl_http_server_use()` (pre-body) or `kl_http_server_use_post()` (post-body).

## Async Pattern

KEEL provides two async primitives for non-blocking operations without stalling the event loop.

### KlWatcher: Generic FD Callbacks

Register any file descriptor with the event loop. When the FD becomes ready, the callback fires on the event loop thread. Watchers operate on `KlEventCtx` (not `KlHttpServer` directly).

```c
int  kl_watcher_add(KlEventCtx *ctx, KlSocketHandle fd, KlEventMask mask, KlWatcherFn on_ready, void *user_data);
int  kl_watcher_mod(KlEventCtx *ctx, KlSocketHandle fd, KlEventMask mask);
void kl_watcher_del(KlEventCtx *ctx, KlSocketHandle fd);
```

Watchers are heap-allocated and ctx-owned. `KlHttpServer` embeds `KlEventCtx ev`; prefer `kl_http_server_event_ctx(server)` (the `&server->ev` field remains a supported facet) when calling watcher functions from server context. Uses tagged pointers (LSB=1) to distinguish watcher events from connection events in the event loop dispatch.

### Dispatch Helpers

Two helpers eliminate the tagged-pointer boilerplate for client-side event loops:

```c
/* Dispatch a single event: returns 1 if watcher, 0 if not (static inline in event_ctx.h) */
int kl_event_dispatch(KlEventCtx *ctx, const KlEvent *event);

/* Run one tick: wait + dispatch all watchers. Stack-buffers ≤64 events (in async.c) */
int kl_event_ctx_run(KlEventCtx *ctx, int max_events, int timeout_ms);
```

**`kl_event_dispatch`**: unmasks the tagged pointer, calls `on_ready`, re-arms. Server uses this inline for mixed connection+watcher dispatch:
```c
for (int i = 0; i < n; i++) {
    if (kl_event_dispatch(kl_http_server_event_ctx(s), &events[i])) continue;
    /* handle connection events ... */
}
```

**`kl_event_ctx_run`**: standalone event loop tick for clients and thread pools (all FDs are watcher-owned):
```c
while (!done) {
    if (kl_event_ctx_run(&ev, 16, 1000) < 0) break;
}
```

### KlAsyncOp: Connection Suspension

Suspend a connection for an async operation. The connection is removed from the event loop and exempt from idle timeouts while suspended.

```c
int  kl_async_suspend(KlHttpServer *s, KlHttpConn *conn, KlAsyncOp *op, KlAsyncToken *token);
int  kl_async_complete(KlHttpServer *s, KlAsyncToken token);   /* 0, or -1: not pending (stale/duplicate) */
int  kl_async_cancel(KlHttpServer *s, KlAsyncToken token);
KlHttpConn *kl_async_conn(const KlHttpServer *s, KlAsyncToken token);   /* NULL unless still pending */
int  kl_async_suspended(const KlHttpServer *s, const KlHttpConn *conn);
```

**Identity.** Every suspension gets its own `KlAsyncToken` (server, connection slot, a per-server 64-bit
generation that is never 0). Copy it into the work's own state when the work starts and present that
copy to complete or cancel: only the newest suspension of an op can be ended, a duplicate or stale
call returns -1, and the check reads the KEEL-owned connection slot, never the op, so it is safe after
the op storage was freed or reused. `kl_async_suspend` refuses an op that is still pending, and a
connection that is not handling a request (only the handler's frame, `PROCESSING`, and, on a
streaming route only, a body frame, `READING_BODY`; a plain route's body reader, `on_complete` and
post-body middleware must not suspend). The `KlHttpServer` itself must outlive every `kl_async_*` call made with it.

**Storage.** Zero-initialise the op before its first suspension. It must stay valid until its terminal
callback (`on_resume` / `on_cancel`) is entered; that callback may free or reuse it.

Three callbacks per op (separate because deadline semantics differ per use case):
- `on_resume`: called by `kl_async_complete`. Building the response (on `kl_http_conn_response(op->conn)`,
  from here or from the `done_fn` that ran first) is enough: `kl_async_complete` transitions the connection
  to sending on its own. `KlHttpConn` is opaque, so a caller could not set the state anyway
- `on_deadline`: called when `deadline_ms` reached (sleep = success, HTTP = timeout). It completes or
  cancels with the token, or sets a new, future `deadline_ms`; if it does none of these (or is NULL),
  the sweep cancels that suspension. A suspension with no deadline, or one re-armed indefinitely, is
  unbounded by application choice
- `on_cancel`: called if connection dies while suspended, including (by default) when its client hangs up: a FIN or a reset, watched without reading (`KlHttpServerConfig.suspended_hangup`: `CANCEL` default / `RESET_ONLY` / `OFF`; prompt on loops with `KL_EVENT_CAP_HANGUP`, a best-effort 1 s peek sweep elsewhere)

**Important**: the `kl_async_*` calls (suspend, complete, cancel, and the queries `kl_async_conn` / `kl_async_suspended`) are NOT thread-safe; they manipulate the ops linked list and call `kl_event_add`. They require the server loop's execution context. That means either the thread running `kl_http_server_run` (a watcher callback, a timer, the thread pool's `done_fn`), or a thread that thread has handed control to through a synchronizing primitive while it stays blocked until control returns. Such a hand-off is annotated with `kl_http_server_exec_transfer_in()` / `kl_http_server_exec_transfer_out()`, which annotate but do not synchronize. A `KEEL_DEBUG` build (`make debug`) asserts the invariant while the run loop is running; release builds compile it out.

**Frame rule**: `kl_http_request_send_response` / `kl_http_request_await_body` advance a request only when the innermost frame on the calling thread drives its connection (its handler, a body reader's callback, an op's `on_resume`, or a thread such a frame handed its execution context to with `kl_http_server_exec_transfer_in`; a frame of another connection never counts, even one on top of this connection's); elsewhere they return -1 and change nothing. `kl_async_suspend` and `kl_http_request_end_keepalive` need the same frame (see `async.h` and `http_request.h` for which frames each accepts). `kl_async_complete` / `kl_async_cancel` need only the token and the loop's execution context, never a frame; `kl_http_request_pause_body` / `_resume_body` may be called from anywhere on the loop. Outside a frame, a suspended HTTP/1.x request's storage (the request, its headers, its response) is used only through `kl_async_conn(token)` while that token is pending and the caller holds the loop's execution context; never keep that pointer. An HTTP/1.x request that is not suspended (one parked with `kl_http_request_await_body` included) has no out-of-frame access beyond the narrow authorities that follow. The other out-of-frame authorities are separate and narrow: an HTTP/2 stream's producer until the stream-close notification (it installs `kl_http_response_stream_on_close` before the handler returns; the stream slot is reused after close), an HTTP/1.x response's `on_drain` callback during the call, and a kept request pointer for `kl_http_request_pause_body` / `_resume_body` only, which the caller stops using no later than its body reader's `destroy` (without a reader or a suspension Keel reports no end; see `docs/contracts/streaming.md`, "Lifetime"). No other out-of-frame access exists: an HTTP/2 stream's request, and its response unless begun as a stream, are used only in its handler's frame; the HTTP/2 producer authority covers its begun response only.

**Token**: pass NULL to `kl_async_suspend` only for a suspension that ends by a cancel KEEL makes (hang-up, connection death, teardown, an unresolved deadline). Anything that resumes successfully, a deadline-driven sleep included, keeps its token.

### Typical async flow

```c
void handler(KlHttpRequest *req, KlHttpResponse *res, void *user_data) {
    KlHttpServer *srv = user_data;
    KlHttpConn *conn = kl_http_request_conn(req);

    /* Set up async op (caller-owned, zero-initialised, valid until on_resume/on_cancel) */
    MyCtx *ctx = calloc(1, sizeof *ctx);
    ctx->op.on_resume = my_resume;
    ctx->op.on_cancel = my_cancel;

    /* Create the completion signal channel (kl_wakeup_open: portable, watchable everywhere) */
    kl_wakeup_open(&ctx->wakeup);
    kl_watcher_add(kl_http_server_event_ctx(srv), ctx->wakeup.rd, KL_EVENT_READ, my_watcher, ctx);

    /* Suspend the connection; the watcher completes it with kl_async_complete(srv, ctx->tok) */
    kl_async_suspend(srv, conn, &ctx->op, &ctx->tok);

    /* Trigger completion later: kl_wakeup_signal(&ctx->wakeup) from any thread */
}
```

## Thread Pool Pattern

`KlThreadPool` bridges blocking work (SQLite, file I/O, DNS, crypto) and the event loop. Submit work from the event loop, execute on a worker thread, signal completion back via a `KlWakeup` + `KlWatcher`.

### Architecture

```
Event loop thread                    Worker threads (N)
─────────────────                    ─────────────────
kl_thread_pool_submit()
  → push to work_queue               pthread_cond_wait
  → pthread_cond_signal ──────────→  wake, pop work item
                                     execute work_fn(user_data)
                                     push to done_queue
kl_event_wait fires                  write(pipe_wr, "1") ←──────┘
  → watcher on pipe_rd
  → drain done_queue
  → call done_fn(user_data) on event loop thread
```

### API

```c
KlThreadPool *kl_thread_pool_create(KlEventCtx *ctx, const KlThreadPoolConfig *cfg);
int            kl_thread_pool_submit(KlThreadPool *pool, const KlWorkItem *item);
void           kl_thread_pool_free(KlThreadPool *pool);
size_t         kl_thread_pool_stack_size(const KlThreadPool *pool);
```

`KlThreadPoolConfig` (zero-initialise; every 0/NULL selects the default): `num_workers` (0 = CPU
count), `queue_capacity` (0 = 64), `alloc` (NULL = the ctx's), `stack_size` (worker stack in bytes,
0 = 8 MiB). Workers get an explicit stack because a platform default can be as small as 128 KiB
(musl). A size below the platform minimum is rounded up to it, and on POSIX to a page multiple; a
size the platform cannot apply starts the worker with the default stack instead, and
`kl_thread_pool_stack_size` then returns 0 (else the size every worker got). The stack is reserved
address space, committed only as it grows.

### Three Callbacks

| Callback | Thread | When | Purpose |
|----------|--------|------|---------|
| `work_fn` | Worker | Item dequeued | Execute blocking work (SQLite, I/O) |
| `done_fn` | Event loop | Pipe watcher fires | Resume connection via `kl_async_complete` |
| `cancel_fn` | Event loop | `kl_thread_pool_free` drains remaining items | Free resources for items that never ran (may be NULL) |

### Thread Safety

Thread safety is guaranteed by construction:
- `work_fn` runs on a worker thread with no lock held
- `done_fn` runs on the event loop thread (pipe watcher callback); safe to call `kl_async_complete`
- Workers never call `kl_async_complete` directly; they push to the done queue and write a byte to the pipe
- All queue access is protected by a single mutex

### Backpressure

`submit()` returns `-1` when `inflight >= done_cap` (where `done_cap = queue_capacity + num_workers`). The `inflight` counter tracks items across all three stages (work queue + executing + done queue), preventing done queue overflow.

### Shutdown Sequence

`kl_thread_pool_free()`:
1. Set `shutdown = 1`, broadcast `work_avail`
2. `pthread_join` all workers (waits for in-flight work to complete)
3. Remove pipe watcher from event loop
4. Drain done queue → call `done_fn` for each
5. Drain work queue → call `cancel_fn` for each (if non-NULL)
6. Close pipe, destroy mutex/condvar, free all memory

### Usage with KlAsyncOp

```c
typedef struct {
    KlAsyncOp op;
    KlAsyncToken tok;      /* this suspension's identity, captured before the work starts */
    KlHttpServer *server;
    /* ... blocking work context ... */
} MyWork;

static void my_work_fn(void *ud) {
    MyWork *w = ud;
    /* runs on worker thread; do blocking I/O here */
}

static void my_done_fn(void *ud) {
    MyWork *w = ud;
    /* runs on event loop thread; safe to resume connection. A cancelled suspension (the client
     * hung up, a deadline passed) refuses the token: kl_async_conn is NULL, complete returns -1. */
    KlHttpConn *c = kl_async_conn(w->server, w->tok);
    if (c) kl_http_response_json(kl_http_conn_response(c), 200, "{}", 2);
    kl_async_complete(w->server, w->tok);
}

/* In handler: */
kl_async_suspend(srv, conn, &work->op, &work->tok);
KlWorkItem item = { .work_fn = my_work_fn, .done_fn = my_done_fn, .user_data = work };
kl_thread_pool_submit(pool, &item);
```

## Testing

Tests use Sheredom's utest.h (single-header, `vendor/utest.h`). Each `tests/test_*.c` file is compiled as a standalone executable.

```bash
make test                           # run all tests
make debug && make test             # run under ASan + UBSan
./tests/test_body_reader            # run a single test suite
```

Test files are auto-discovered via `$(wildcard tests/test_*.c tests/protocols/*/test_*.c)` in the Makefile.

Test naming: `UTEST(suite, test_name)`, e.g. `UTEST(mp, boundary_spanning)`.

## Common Patterns

- **Error handling**: Functions return `int`: negative on error, 0 or positive on success
- **Resource cleanup**: Always pair `_init`/`_free`. Response has `_reset` for keep-alive reuse.
- **Loop teardown**: `kl_event_ctx_free` delivers no further callback. Release every object built on a
  ctx first, and drive confirmed-close objects (datagram, stream-based, listener) to `on_close`, then
  free the ctx. Afterwards only `kl_timer_cancel` / `kl_watcher_del` / `kl_watcher_mod` are defined
  (see `event_ctx.h`). `kl_http_server_free` follows the same order: suspended ops' `on_cancel`, the
  WebSocket `on_close` and the HTTP/2 stream close notifications run before it frees its ctx (what
  they may do there is listed on `kl_http_server_free` in `http_server.h`)
- **Overflow guards**: Before `a + b`, check `a > SIZE_MAX/2 || b > SIZE_MAX/2`. Before `n * size`, check `n > SIZE_MAX / size`.
- **Header access**: Use `kl_http_request_header(req, "Content-Type")`: case-insensitive, returns null-terminated value or NULL if missing
- **Body access**: Cast `req->body_reader` to the concrete type (`KlHttpBufReader *`, `KlHttpMultipartReader *`)

## Debugging

```bash
make debug          # clean + rebuild with -fsanitize=address,undefined -g -O0
make test           # run tests under sanitizers
```

ASan catches: heap/stack buffer overflow, use-after-free, double-free, memory leaks.
UBSan catches: signed overflow, null dereference, misaligned access, shift overflow.

## Static Analysis

```bash
make analyze        # Clang static analyzer via scan-build (--status-bugs fails on warnings)
make cppcheck       # cppcheck with --enable=all (--error-exitcode=1 fails on issues)
```

Both targets should exit cleanly with no findings before merging.

## Local Gates

Fast, dependency-free `make` targets that enforce structure and hygiene. All should pass before a
change is merged (they run in CI too):

```bash
# Text hygiene
make check-no-milestones   # no milestone/phase/finding archaeology in C/H comments (comments-only, splice-aware)
make check-no-em-dash      # no em-dash (U+2014) in any tracked non-binary file (byte-exact, self-canaried)
# Layout + seams
make check-old-layout      # no resurrected pre-restructure layout (protocols/, parsers/, flat integrations, ...)
make check-test-layout     # tests live at their authorized homes (tests/, tests/protocols/<family>/)
make check-protocol-home   # protocol code stays under src/protocols/<family>/
make check-substrate-purity        # substrate never includes a protocol header (gate G1)
make check-protocol-no-integration # protocols never include an integration header (gate G2)
make check-integration-seam        # integrations reach core only via include/keel/ or the frozen seam (gate G3)
make check-sockaddr-neutral        # no compile-time socket/address ABI assumptions
make check-cloexec                 # every descriptor Keel creates is close-on-exec (+ -selftest)
make check-no-dgram-life           # the completion-lifetime token (KlCompLife) keeps its transport-neutral name
make check-pipe-seam               # pipe I/O in its mechanics TUs, off the socket axis; POSIX pipe creation in its PAL; no SIGPIPE disposition change; no process management (+ -selftest)
make check-readiness-identity      # readiness registrations use &conn->stream (+ -selftest)
make check-symbol-namespace        # every exported kl_ symbol is public, kl_internal_, or an inventoried porting interface (+ -selftest; -freestanding gates the freestanding archives with llvm-nm)
# Stale-name + docs + W^X
make check-no-kludp        # the deleted KlUdp/kl_udp_* object API cannot reappear
make check-no-httplegacy   # the renamed HTTP taxonomy keeps no pre-rename object-type, constant, or function names
make check-msvc-parity     # the MSVC suite set stays derived from the Windows set minus documented exclusions
make audit-msvc-exclusions # (opt-in, needs a sourced MSVC env) build+run the excluded suites: any that now pass should be re-enrolled
make check-doc-refs        # every in-repo link in the living-architecture docs resolves
make wx-guard              # no runtime-codegen surface (mmap PROT_EXEC, dlopen, JIT, popen, ...) under src/
```

## Fuzz Testing

Seven libFuzzer targets cover the untrusted-input attack surface:

```bash
# Requires clang with libFuzzer support
# Linux:  make fuzz CC=clang
# macOS:  make fuzz CC=/opt/homebrew/opt/llvm@18/bin/clang

# Run a fuzzer (Ctrl-C to stop):
./fuzz/fuzz_parser fuzz/corpus_parser/                   # HTTP parser + chunked decoder
./fuzz/fuzz_multipart fuzz/corpus_multipart/             # multipart/form-data parser
./fuzz/fuzz_websocket fuzz/corpus_websocket/             # WebSocket frame decoder
./fuzz/fuzz_response_parser fuzz/corpus_response_parser/ # client-side response parser
./fuzz/fuzz_dns fuzz/corpus_dns/                         # DNS response parser
./fuzz/fuzz_proxy fuzz/corpus_proxy/                     # PROXY protocol v1/v2 + CIDR
./fuzz/fuzz_url fuzz/corpus_url/                         # URL parser (redirect Location)
```

The fuzzers link a **separately-instrumented** build of the library
(`libkeel_fuzz.a`, `.fuzz.o` objects): every library object is compiled with
SanitizerCoverage (`-fsanitize=fuzzer-no-link`) + ASan + UBSan, so libFuzzer
actually explores AND memory-checks the parsers. (Linking the plain `libkeel.a`
would fuzz only the harness: no coverage, no ASan on library code.) Corpus files
in `fuzz/corpus_*/` are seeds; crashes are saved automatically.

An 8th target, `fuzz/fuzz_decompress` (gzip/deflate + decompression-bomb cap),
needs the optional miniz backend and is built on demand:

```bash
make fuzz-decompress KEEL_COMPRESS=miniz MINIZ_DIR=/path/to/miniz CC=clang
```
