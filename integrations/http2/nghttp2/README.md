# Keel ⇄ nghttp2 integration

First-party adapters implementing Keel's HTTP/2 **session** vtables on top of
[nghttp2](https://github.com/nghttp2/nghttp2):

- **client**: `KlHttp2ClientSession` (`include/keel/http2_client.h`)
- **server**: `KlHttp2ServerSession` (`include/keel/http2_server.h`)

Keel's HTTP/2 code is framing-agnostic: it drives a session vtable and never
speaks HPACK/frames itself. These adapters plug nghttp2 in behind that seam.
nghttp2 is confined to the adapter `.c` files; **no nghttp2 type appears in
`keel_http2_nghttp2.h` or any Keel core header**.

This lives **outside** the dependency-light core: plain `make` / `make test`
never touch nghttp2.

## Bring your own nghttp2

nghttp2 is **not vendored and never downloaded**. Supply it yourself via
`NGHTTP2_DIR` (a system prefix or a source tree) or let the build fall back to
`pkg-config --cflags/--libs libnghttp2`.

The adapters use the **classic** nghttp2 API (`nghttp2_submit_request`,
`nghttp2_session_mem_recv`, the `ssize_t` send / data-source callbacks), which is
present and non-deprecated across a wide version range; no `*2` (`size_t`) API
is required.

### Version matrix

| nghttp2 | Status | Notes |
|---------|--------|-------|
| 1.64.x | Supported | Primary local target (Homebrew `libnghttp2`). |
| 1.59.x | Supported | Validated in CI-parity container (Ubuntu 24.04) under ASan+UBSan+LSan. |
| 1.x (≥ ~1.0) | Expected to work | Classic API only; no `*2` calls. |

Recommended: **1.61.0 or later**, or a distribution build carrying the backport.
From 1.61.0 nghttp2 caps the CONTINUATION frames of one header block
(CVE-2024-28182); upstream releases before 1.61.0 do not cap CONTINUATION
frames; distributions such as Ubuntu 24.04 (1.59.0-1ubuntu0.4) carry the
backport (`nghttp2_option_set_max_continuations` is exported). A header block
nghttp2 reads but ignores (trailers on a stream it already closed, the rest of a
refused block) reaches none of the adapter's callbacks, so neither the adapter's
header-list budget nor `header_timeout_ms` applies to it: without the cap its
size is bounded by nothing.

> On Homebrew the headers ship in the **`libnghttp2`** formula, not `nghttp2`
> (which is the CLI tools). Use `NGHTTP2_DIR=$(brew --prefix libnghttp2)`.

## Build

```sh
make integration-nghttp2 NGHTTP2_DIR=$(brew --prefix libnghttp2)   # from repo root
# or directly:
cd integrations/http2/nghttp2 && make NGHTTP2_DIR=$(brew --prefix libnghttp2)
```

Produces `libkeel_http2_nghttp2.a` (both client + server adapter objects).

## Link & wire up

```sh
cc app.c \
   -Iinclude -Iintegrations/http2/nghttp2 \
   -L. -lkeel -Lintegrations/http2/nghttp2 -lkeel_http2_nghttp2 \
   $(pkg-config --libs libnghttp2)
```

Client:

```c
KlHttp2ClientConfig cfg = {
    .tls     = &my_tls_cfg,
    .session = kl_http2_nghttp2_client_session,   // factory
};
KlHttp2ClientConn *c = kl_http2_client_connect(ev, &alloc, &cfg, url, on_err, ud);
```

Server:

```c
KlHttp2ServerConfig h2 = { .factory = kl_http2_nghttp2_server_session };
// wire into the server's HTTP/2 upgrade path (KlHttp2ServerConfig)
```

Requests are issued with `:scheme` `https` (the Keel h2 client is TLS-oriented;
h2c cleartext is out of scope for this adapter).

## Test

```sh
make integration-nghttp2 NGHTTP2_DIR=... && \
  (cd integrations/http2/nghttp2 && make test NGHTTP2_DIR=...)   # roundtrip + e2e
```

Three levels of coverage, all under [`tests/`](tests/):

1. **`tests/test_roundtrip.c`**: pairs the client and server sessions **in memory**
   (no sockets, no Keel event loop), feeding each side's `on_send` output into the
   other's `recv`, so a full `GET / → 200`+body is exercised through real nghttp2
   framing. Validates both adapters against each other.
2. **`tests/e2e_socket.c`** (`make e2e`): end-to-end over a **real loopback socket +
   Keel event loop**: the Keel nghttp2 **client** (`kl_http2_client_connect`,
   cleartext h2c) against the Keel nghttp2 **server** (`KlHttpServerConfig.h2`, entered via
   h2c prior-knowledge). Drives both adapters through the actual Keel driver paths.
3. **`make interop-curl`** (`tests/interop_server.c`): third-party interop: stands
   up the Keel nghttp2 server and hits it with `curl --http2-prior-knowledge`.
   Requires a curl built with HTTP2 (`curl -V`).

> **Maintainer note: client connection preface.** Keel hands the server session the
> client's connection preface whole, the 24-byte `PRI * HTTP/2.0...` magic included, on
> every entry path (h2c prior knowledge on readiness and completion loops, h2c Upgrade,
> ALPN h2), and nghttp2 consumes it itself (its default; `no_recv_client_magic` is not
> set).

> **Client submit timing.** `kl_http2_client_request` returns `-1` until the async
> connect reaches its ACTIVE state (no connection-ready callback is exposed), so
> a caller submitting immediately after `kl_http2_client_connect` must retry until it
> succeeds; see the loop in `e2e_socket.c`.

### Conformance + third-party interop

Needs the `nghttp2` CLI tools + `h2spec` (`brew install nghttp2 h2spec`; the
`nghttp2` formula is the tools, separate from the `libnghttp2` library formula):

```sh
make h2spec          NGHTTP2_DIR=...   # HTTP/2 protocol conformance vs KEEL server
make h2load          NGHTTP2_DIR=...   # concurrent-stream load vs KEEL server
make interop-nghttpd NGHTTP2_DIR=...   # KEEL client vs a third-party nghttpd
make interop-curl    NGHTTP2_DIR=...   # curl --http2-prior-knowledge vs KEEL server
```

All four interop directions pass: KEEL client ⇄ KEEL server (`e2e`), curl →
KEEL server, **h2load → KEEL server (10 000 requests × 8 conns × 20 streams, 0
failed, all 2xx)**, and **KEEL client → nghttpd (HTTP/2 200)**.

**h2spec conformance.** KEEL scores **~137/146** (a few `Timeout`-based cases are
timing-sensitive and jitter 135–137). The residual failures are **shared with
nghttp2's own reference server**; `nghttpd` itself scores **138/146**, failing
the same `STREAM_CLOSED`/`PROTOCOL_ERROR` cases (nghttp2 ignores late frames on
closed streams, which RFC 7540 §5.1 permits; h2spec's strict expectation is not
met by nghttp2 either). So KEEL is at reference-server parity within jitter. The
one KEEL-specific delta is an abortive close (RST) where the reference does a
graceful FIN; a core connection-teardown behavior, out of scope for the adapter.

Getting there fixed three real adapter/integration bugs, all in
`http2_nghttp2_server.c` (+ a `want_read` vtable method in `http2_server.h`):
- **`no_recv_client_magic`** (above): the initial connect fix.
- **`want_read`** → KEEL (`h2.c`) closes once the session wants neither read nor
  write (a terminated session, e.g. after a GOAWAY), instead of lingering until
  the peer times out.
- **deferred flush while inside `recv`**: KEEL's `h2.c` flushes from inside
  `on_stream_end` (invoked within `nghttp2_session_mem_recv`); calling
  `nghttp2_session_send` re-entrantly there corrupted processing of later frames
  in the same batch. The adapter defers the flush; `h2.c` flushes again right
  after `mem_recv` returns.
- **flush-on-fatal**: a fatal `mem_recv` queues a GOAWAY; flush it before
  reporting close so the peer sees the GOAWAY, not a bare reset.

Run the in-memory + e2e tests under ASan+UBSan+LSan in the Linux container for
leak/UAF coverage:

```sh
container run --rm -v "$PWD:/src" ubuntu:24.04 bash -c '
  apt-get update && apt-get install -y build-essential libnghttp2-dev pkg-config
  cd /src && cc -g -O1 -fsanitize=address,undefined \
    -Iinclude -Iintegrations/http2/nghttp2 $(pkg-config --cflags libnghttp2) \
    integrations/http2/nghttp2/http2_nghttp2_client.c integrations/http2/nghttp2/http2_nghttp2_server.c \
    integrations/http2/nghttp2/tests/test_roundtrip.c src/allocator.c \
    $(pkg-config --libs libnghttp2) -o /tmp/rt && ASAN_OPTIONS=detect_leaks=1 /tmp/rt'
```

## Ownership notes

- **Client:** per-stream state (accumulated response headers + a copy of the
  request body) hangs off nghttp2's per-stream `user_data` and is freed exactly
  once on stream close. The request body is copied at submit time (Keel's
  copied-immediately write contract), so the caller may free it at once.
- **Server:** request headers are accumulated per stream and delivered in a
  single `on_request` call (the driver copies out during that call); response
  bodies are copied at submit time because nghttp2 pulls DATA frames
  asynchronously, and freed on stream close. A streamed response
  (`submit_stream_response`) has no copy here: its data provider pulls the
  body from Keel (`read_body`), which holds it in the stream's own bounded
  buffer; nghttp2 calls it only while the stream's flow-control windows have
  room, and `NGHTTP2_ERR_DEFERRED` parks the stream until `resume_body`.
- **Stream activity:** `stream_activity` counts the start of every header block
  and every HEADERS and DATA frame received or sent, and credit connection-level
  WINDOW_UPDATEs give back for DATA sent (the client consuming a response), once half of what is
  owed, 16 KiB or the rest has come back since the last count; never a control
  frame alone, so Keel's idle timeout closes a connection with no open
  stream that only sends PINGs (or never opens its window for an answer). Each request is also bounded
  by `body_timeout_ms` from its head (Keel answers 408 on the stream; the adapter
  then resets the half-closed stream with NO_ERROR, after which nghttp2 closes it,
  reports the close once, and still credits the connection window for DATA the
  client had in flight).
- **Header blocks:** `receiving_headers` names the header block in progress
  (from `on_begin_headers` until its HEADERS is received, or until any frame
  other than CONTINUATION begins), so Keel bounds a trickled block by
  `header_timeout_ms`. A block it refuses (too many fields: the stream is reset)
  stops being reported at the refusal, or when its stream closes. A block nghttp2
  ignores (trailers on a stream it already closed, or the rest of a refused block
  that spans frames) gets no `on_begin_headers` and is not reported: it has no
  time bound, and its size is bounded only by nghttp2 itself (see the version
  note above).
- **Short writes:** nghttp2's send callback re-queues whatever the Keel `send`
  callback leaves unsent (`return < len` → nghttp2 buffers the tail), so frames
  are never truncated under backpressure.

## Compatibility promise

Source + static-relink only. The adapters track the public `KlHttp2ClientSession` /
`KlHttp2ServerSession` vtables in `include/keel/`.

## Authenticated hybrid TLS over loopback

The opt-in POSIX `pq-wire` target links both Keel clients, the Keel server and the nghttp2
session adapters to the core archive built in the root. Use a clean build for each backend
and provider. Provide nghttp2 as above and an OpenSSL prefix containing the CLI, headers
and libraries. Select that prefix at runtime too if it is outside the loader search path.

```sh
make BACKEND=poll
make -C integrations/http2/nghttp2 pq-wire OPENSSL_DIR="$OPENSSL_PREFIX" NGHTTP2_DIR="$NGHTTP2_PREFIX"
make -C integrations/http2/nghttp2 pq-wire OPENSSL_DIR="$OPENSSL_PREFIX" NGHTTP2_DIR="$NGHTTP2_PREFIX" WIRE_AUTH=ML-DSA-65
```

The first invocation generates disposable P-256 credentials. The second requires ML-DSA-65
for the CA and both endpoints, including provider support for TLS authentication. The test
generates a fresh trust store, checks client and server purposes and the server IP SAN, and
requires mTLS. Only this test includes the OpenSSL adapter source to configure and observe
the private contexts. Both peers must report TLS 1.3, X25519MLKEM768, the expected leaf
key type, verified peers and the selected ALPN. Unsupported profiles fail this dedicated
target. The executable has a 30-second alarm. Bound the entire CI job separately to cover
compilation, CLI calls and sanitizer startup.

Success requires two pooled HTTP/1.1 POSTs on one TLS session, verified client identity in
the HTTP/1.1 handler, a WSS binary echo on a separate upgraded connection and two concurrent
HTTP/2 streams with distinct IDs and checked responses. Payloads span multiple TLS records.
Treat only a zero exit and the final JSON pass record as evidence. A failed loopback bind,
certificate creation alone or h2 selection alone leaves protocol qualification open.
The target does not cover proxying, TLS resumption or drain with active connections.
