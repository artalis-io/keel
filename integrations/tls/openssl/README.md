# Keel ⇄ OpenSSL / LibreSSL / BoringSSL integration

A first-party adapter implementing Keel's `KlTls` transport vtable
(`include/keel/tls.h`) on top of [OpenSSL](https://www.openssl.org/) 3.x. The
**same** source (`tls_openssl.c`) also builds against
[LibreSSL](https://www.libressl.org/) and
[BoringSSL](https://boringssl.googlesource.com/boringssl/); the handful of API
divergences are gated with `#if defined(...)` and driven from
`integrations/tls/libressl/` and `integrations/tls/boringssl/` (see their READMEs).
Provides TLS 1.2/1.3 server support (with optional mTLS client-cert verification)
and client support.

Two transport modes over one custom `BIO_METHOD`:

- **Readiness / socket-BIO** (default): ciphertext I/O runs through Keel's
  internal socket seam (`kl_sock_send`/`kl_sock_recv`), so the same source works
  on POSIX and Windows and over non-kernel socket stacks (e.g. lwIP). Would-block
  maps to `BIO_set_retry_*` → `WANT_READ`/`WANT_WRITE`; a 0-byte recv is a clean
  EOF.
- **Completion / memory-BIO**: once `feed_input()` is first called, the session
  reads ciphertext from an internal in-buffer and appends outgoing ciphertext to
  an out-buffer (drained by `drain_output()`), never touching the fd. This is how
  the io_uring / IOCP / pollcomp / lwip-raw / UEFI completion backends drive TLS.

This lives **outside** the dependency-light core: plain `make` / `make test` in
the repo root never touch OpenSSL. You opt in explicitly.

## Bring your own OpenSSL

OpenSSL is **not vendored and never downloaded**. Supply it yourself, e.g.
Homebrew: `OPENSSL_DIR=$(brew --prefix openssl@3)`, or a distro's `libssl-dev`.
If `OPENSSL_DIR` is unset, the compiler's default search paths are used.

### Version matrix

This one adapter source (`tls_openssl.c`) is shared by three integration dirs (
`integrations/tls/openssl/`, `integrations/tls/boringssl/`, `integrations/tls/libressl/`) which
just compile it against their respective library. The public API is the
`kl_tls_openssl_*` names for all three (the name denotes the adapter family).

| Library | Status | Notes |
|---------|--------|-------|
| OpenSSL 4.x | Verified (e2e, both axes) | Validated on 4.1.0. Builds without deprecated APIs (`ASN1_STRING_get_length` guarded to 4.1+; const name/entry getters taken as const). |
| OpenSSL 3.x | Verified (e2e, both axes) | Primary target; validated on 3.0.x and 3.6.x. |
| LibreSSL | Verified (e2e, both axes) | Validated on 4.3.2 (Homebrew). See `integrations/tls/libressl/`. |
| OpenSSL 1.1.x | Supported | The peer-cert accessor guard covers `< 3.0.0` (`SSL_get_peer_certificate`), as does the non-const `X509_NAME_get_index_by_NID`; `ASN1_TIME_to_tm` is 1.1.1+. |
| BoringSSL | Same adapter; build-gated | One `OPENSSL_IS_BORINGSSL` guard; see `integrations/tls/boringssl/`. |

> Uses OpenSSL 3.x/4.x non-deprecated APIs (`SSL_get1_peer_certificate`,
> `X509_get0_notBefore`, `X509_VERIFY_PARAM_set1_host` (what OpenSSL 4's
> `SSL_set1_dnsname` replacement for the deprecated `SSL_set1_host` calls),
> `ASN1_TIME_to_tm`, `EVP_*`).

## Build

**Standalone `libkeel_openssl.a`** (core stays pure; link the adapter alongside):

```sh
cd integrations/tls/openssl && make OPENSSL_DIR=$(brew --prefix openssl@3)
```

## Link

```sh
cc app.c \
   -Iinclude -Iintegrations/tls/openssl \
   -L. -lkeel -Lintegrations/tls/openssl -lkeel_openssl \
   -L$OPENSSL_DIR/lib -lssl -lcrypto
```

`#include <keel_tls_openssl.h>` for the ctx constructors and the
`kl_tls_openssl_create` factory; wire them into `KlTlsConfig`:

```c
KlTlsCtx *ctx = kl_tls_openssl_ctx_create("cert.pem", "key.pem", NULL,
                                          KL_MTLS_NONE, &alloc);
KlHttpServerConfig config = {
    .tls = &(KlTlsConfig){
        .ctx = ctx,
        .factory = kl_tls_openssl_create,
        .ctx_destroy = kl_tls_openssl_ctx_destroy,
    },
    /* ... */
};
```

### Client (verifying by default)

Client contexts **verify the server certificate by default**. Pass a CA bundle
path (or `NULL` to use the system trust store, still verifying), then set the
expected hostname before the handshake:

```c
KlTlsCtx *ctx = kl_tls_openssl_client_ctx_create("/etc/ssl/certs/ca-bundle.crt",
                                                 &alloc);            /* verifies */
/* or kl_tls_openssl_client_ctx_create(NULL, &alloc) for the system trust store */
KlTls *tls = kl_tls_openssl_create(ctx, &alloc);
kl_tls_openssl_set_hostname(tls, "example.com");   /* SNI + hostname match */
```

To **disable** verification (tests, or cert-pinning done elsewhere) you must opt
in explicitly; this is encrypted but MITM-vulnerable:

```c
KlTlsCtx *ctx = kl_tls_openssl_client_ctx_create_insecure(&alloc);  /* verify-none */
```

For a client that must present a cert to an mTLS server, load it onto the client
ctx: `kl_tls_openssl_client_ctx_set_cert(ctx, cert, clen, key, klen)`.

By default a transport EOF without a TLS `close_notify` is treated as an error
(strict: a truncated close-delimited HTTPS response is not silently accepted).
Opt into the lenient legacy behavior with
`kl_tls_openssl_ctx_set_allow_truncation(ctx, 1)`.

## Test

```sh
# Link/relocation smoke:
make test OPENSSL_DIR=$(brew --prefix openssl@3)

# End-to-end (BOTH transport axes) under ASan+UBSan:
make e2e  OPENSSL_DIR=$(brew --prefix openssl@3)
```

`make e2e` builds and runs `tests/tls_e2e.c`, which generates a self-signed CA +
server + client leaf at runtime (OpenSSL library API, no files, no CLI) and
proves:

1. **Axis 1 (socket-BIO)**: a `socketpair()` carries ciphertext; both sessions
   handshake to completion on non-blocking fds; a payload round-trips both ways;
   **ALPN** negotiates `h2` (server preference); **mTLS** `peer_cert()` returns
   the verified client identity (CN, issuer, SAN, SHA-256 fingerprint, validity,
   DER).
2. **Axis 2 (memory-BIO)**: NO sockets; ciphertext is shuttled purely via
   `feed_input`/`drain_output`; handshake + app-data round-trip both ways; a
   clean `shutdown()` surfaces on the peer as `read()==-1` with `at_eof()==1`.
3. **Write failure** (a socket provider that takes part of a record, then fails the
   send once and would take bytes again): the write answers -1 and the session stays
   failed, as the `KlTls` write contract requires: later writes answer -1 and send
   nothing, `shutdown()` sends no close_notify and answers `KL_TLS_ERROR`, and the peer
   reads neither data after the failure nor a clean close; a would-block write and a
   write larger than a record still complete; `reset()` makes the session usable again.
   OpenSSL does not latch a transport write failure itself (`SSL_get_error(3)` leaves it
   to the caller), so the adapter does. A Keel server over the adapter then delivers no
   response whose TLS send failed, logs none, reuses no such connection and sends it no
   close_notify.

## Compatibility promise

Source + static-relink only: the adapter tracks the public `KlTls` vtable in
`include/keel/tls.h`. No OpenSSL/BoringSSL type ever appears in a Keel core
public header.

## Retrying writes and reading concurrently

A zero write return accepts no application bytes. Retain the same prefix until a
positive return acknowledges it; a moved buffer may contain an appended tail. The
adapter remembers the original public length, clamps the underlying retry to that
length, and acknowledges at most that prefix. Positive partial acceptance lets the
caller continue with the remaining bytes. A shorter nonempty retry is rejected
without new SSL I/O; zero-length calls remain no-ops on a nonfailed session.

A virtual `KlTls.read` call and an underlying `SSL_read` call are distinct. After
`SSL_write` wants write, the adapter defers the underlying read and returns zero.
When the write wants read, it permits the underlying read: consuming already
buffered plaintext can be necessary before the pending write can finish. Callers
must preserve write ownership while servicing justified read/write progress, rather
than interpreting every zero as an exclusive prohibition on virtual reads. A
positive read is not acknowledgement of application bytes offered to write.

Pending write ownership also prevents `SSL_shutdown` from replacing the unfinished
operation. Reset or destroy explicitly abandons it. Fatal write results remain
latched, including for later substantive virtual reads. The `pending()` hint
reports zero while the virtual read is deferred or a terminal failure is latched;
previously buffered plaintext becomes visible again when the write completes.

Fatal-read handling is a separate correction tracked in
[issue679](https://github.com/artalis-io/keel/issues/679). It preserves logical EOF
classification while rejecting further SSL read, write and shutdown after a
fatal result until reset. A logical EOF under an opt-in truncation policy is not
a clean TLS close alert. Component qualification and native backend/lifecycle
qualification remain separate; this guard does not establish full release readiness.

These are transport/provider responsibilities. Algorithm selection, certificate
policy and regulatory approval remain application/provider policy. Component
interoperability does not establish complete production or post-quantum readiness.

The upstream operation rules are documented in
[SSL_get_error](https://docs.openssl.org/3.6/man3/SSL_get_error/) and
[SSL_write](https://docs.openssl.org/3.6/man3/SSL_write/). The bounded-memory tests
exercise installed provider builds; they do not prove every upstream version or
provider-family compatibility path.
