# TLS provider and firmware qualification

Keel drives transport progress. The application and its TLS provider select and enforce
groups, peer trust, hostname verification, signature algorithms and minimum protocol.
An application requiring a particular group must configure and check it in the provider.
The generic `KlTls` contract does not expose a negotiated group or ticket import/export.
A TLS 1.3 cipher suite or ALPN selection cannot establish either the group or authentication
algorithm. These tests describe interoperability only.

## Scope of the results

2026-12-31, cached Keel `0cb405a3637b4daa91cd93047d72f052a6d9d3f5`, Darwin 25.6.0 arm64.
The remote ref could not be refreshed. The plain kqueue core built with Apple Clang 17.
Provider tests used local Homebrew headers and dynamic libraries, Clang 22.1.8 with
ASan and UBSan on the adapters and tests. The core and provider libraries were
uninstrumented. The socket path used Unix socket pairs and the memory path manually
transferred ciphertext. Neither ran an event backend or a TCP application.
The focused tests used temporary copies with provider instrumentation. The complete
mbedTLS and LibreSSL e2e suites failed when loopback bind was denied. The default
Apple sanitizer launches also timed out before test output.

**T** means exercised successfully here, **I** implemented in the adapter but untested,
**D** documented upstream only, **U** unavailable in this configuration and **?** unknown.
An unavailable dependency leaves its runtime capabilities unknown.

| Build | TLS 1.3 | Hybrid exchange | Standalone TLS ML-KEM | Negotiated group observation | TLS resumption |
|---|---|---|---|---|---|
| OpenSSL 3.6.3 | T | T, three groups below | T, 768 and 1024 | T, SSL_get0_group_name | T, memory BIO |
| OpenSSL 4.1.1 | T | T, same | T, 768 and 1024 | T, same | T, memory BIO |
| LibreSSL 4.3.2 | T | T, X25519MLKEM768 | U, names 768 and 1024 rejected | T, ServerHello callback | ? |
| mbedTLS 3.6.2 hosted | T | U, groups 4588 and 4589 | U, 513 | ? | ? |
| BoringSSL, no local build | D | D, group 4588 | D, 514 | D, SSL_get_group_id | ? |
| mbedTLS with Keel EFI config | U | U | U | ? | ? |

| Build | ML-DSA-65 X.509 parse including public key | ML-DSA-65 verify | ML-DSA-65 server auth | ML-DSA-65 client auth | Classical mTLS |
|---|---|---|---|---|---|
| OpenSSL 3.6.3 | T | T | T | T | T |
| OpenSSL 4.1.1 | T | T | T | T | T |
| LibreSSL 4.3.2 | U, subject only observed | U | U | U | T, required |
| mbedTLS 3.6.2 hosted | U | U, parse failed | U | U | T, optional server verification with external client. U for client presentation through adapter |
| BoringSSL | ? | ? | ? | ? | I, shared adapter |
| mbedTLS with Keel EFI config | U | U | U | U | I, server only |

The OpenSSL tests constrained both peers to a single group, with explicit negotiated
group and identity checks. X25519, X25519MLKEM768, SecP256r1MLKEM768 and
SecP384r1MLKEM1024 each ran with P-256 and ML-DSA-65 chains. Standalone MLKEM768 and
MLKEM1024 ran with P-256. Each of the 20 provider/profile pairs passed two full
socket trials, nine full memory trials and one resumed memory trial. Resumption
tested explicit test-side ticket transfer and retained identity. Count it separately
from a new certificate exchange. See `docs/operations/pq_transport.md` for the
OpenSSL test programme.

BoringSSL evidence is limited to the [upstream SSL header](https://raw.githubusercontent.com/google/boringssl/main/include/openssl/ssl.h)
as read on 2026-12-31. It also names SSL_SIGN_ML_DSA_65. A constant does not establish
X.509 or handshake support. Pin the actual BoringSSL revision before qualification.
Its [build](../../integrations/tls/boringssl/Makefile#L31) needs a separate prefix
and a C++ runtime. It shares the OpenSSL adapter with LibreSSL, including conditional
time and peer accessors in `integrations/tls/openssl/tls_openssl.c:760-819`.
All four providers are optional. No provider is linked by the default core build.

## Repeating the checks

Use a fresh build directory per provider prefix and an authorized loopback host for
the full suites. The existing suites exercise the baseline. Add the observations
below when evaluating a new provider as their default results alone cannot prove
a hybrid profile.

```sh
make
make -C integrations/tls/mbedtls CC=clang MBEDTLS_DIR="$MBEDTLS_DIR" test cn-canon e2e
make -C integrations/tls/libressl CC=clang LIBRESSL_DIR="$LIBRESSL_DIR" test e2e
make -C integrations/tls/boringssl CC=clang BORINGSSL_DIR="$BORINGSSL_DIR" test e2e
```

* LibreSSL. Use a test-only `SSL_CTX_set1_groups_list` on both contexts with
  `X25519MLKEM768`. Register `SSL_CTX_set_msg_callback` and inspect the ServerHello
  key_share extension (51) on send and receive. Both BIO paths selected
  [group 4588](https://www.iana.org/assignments/tls-parameters#tls-parameters-8)
  and exchanged data. The socket test verified a required P-256 client certificate.
  The list setter rejected SecP256r1MLKEM768, SecP384r1MLKEM1024, MLKEM768
  and MLKEM1024 by name. That result applies to this configuration interface.
* mbedTLS. Build with TLS 1.3 and ephemeral exchange enabled. In a test copy,
  after `mbedtls_ssl_config_defaults` in both constructors, use
  `mbedtls_ssl_conf_min_tls_version` and `mbedtls_ssl_conf_groups` with a
  static one-group list terminated by zero. Group 23 passed both BIO paths.
  Groups 4588, 4589 and 513 individually returned -28800 (feature unavailable)
  on the client. Check `mbedtls_ssl_get_version` on successful handshakes.
  The optional client-auth tests distinguished trusted and untrusted clients.
  The adapter lacks a client certificate setter
  (`integrations/tls/mbedtls/tests/tls_e2e.c:2259-2265`). All 12 CN/SAN
  canonicalization tests passed. Keep the existing
  [session ticket version restrictions](../../integrations/tls/mbedtls/README.md#version-matrix).
* Certificate control. Generate one disposable self-signed P-256 certificate and one
  ML-DSA-65 certificate with OpenSSL 4.1.1. Run each provider's `openssl x509`
  with `-noout -subject` and separately `-noout -pubkey`. Verify with
  `openssl verify -check_ss_sig -CAfile cert.pem cert.pem`. Both OpenSSL versions
  passed both controls. LibreSSL could print the ML-DSA subject but rejected its
  public key and failed verification. mbedTLS `cert_app mode=file filename=cert.pem`
  parsed P-256 and failed parsing ML-DSA-65 with -9774. Verify the TLS
  CertificateVerify algorithm separately in live connections.

## Size and ownership inventory

Source lines refer to the snapshot above. Limits here describe specific buffers.

| Source | Finding | Classification |
|---|---|---|
| `include/keel/tls.h:37-74` | CNs 256 bytes each, SAN 512, SHA-256 hex 65 including terminator. Check verified, hostname and field presence. DER belongs to session until reset/destroy. | Compatibility limitation for long identities |
| `integrations/tls/openssl/tls_openssl.c:849-885`, `integrations/tls/mbedtls/tls_mbedtls.c:530-560` | OpenSSL grows a session buffer for the leaf. mbedTLS exposes retained DER. Neither field represents an entire chain. | No action required |
| `integrations/tls/openssl/tls_openssl.c:116-131,163-171,459-463`, `integrations/tls/mbedtls/tls_mbedtls.c:94-116,138,356` | Each completion input and output staging buffer grows from 4 KiB to 256 KiB. No inference about maximum certificate size follows. Exercise multirecord chains and concurrent pressure. | Compatibility limitation |
| `integrations/tls/mbedtls/tests/tls_e2e.c:124-126,167-171` | Stack arrays for key and certificate PEM are each 4096 bytes. A 5444-byte DER leaf cannot fit even before PEM expansion. | Confirmed test limitation |
| mbedTLS 3.6.2 installed `mbedtls/ssl.h:395-400` | Default input and output record content limits of 16384 bytes. Qualify chain fragmentation independently. | Provider limitation |
| `integrations/tls/mbedtls/tls_mbedtls.c:69-70,645-665` | Seven ALPN names plus sentinel, 256 bytes of storage. | No action required for h2 and http/1.1 |

## lwIP

No lwIP source tree with the Unix port was available. These are configuration
limits. Runtime packet peaks, fragmentation behaviour and heap use remain unknown.

| Reference settings | Hosted BSD sockets | Raw NO_SYS |
|---|---|---|
| Source | `integrations/platform/lwip/lwipopts.h:73-87` | `integrations/platform/lwip/lwipopts_raw.h:79-117` |
| Heap, TCP segment pool, pbuf pool | 512 KiB, 128, 128 | 1 MiB, 192, 128 |
| TCP send buffer and receive window, each | 11680 bytes | 17520 bytes |
| TCP MSS | 1460 bytes | 1460 bytes |

The raw test runs both endpoints in one stack. Its EC fixture and explicitly insecure
client (`integrations/platform/lwip/tests/raw_tls_test.c:82-103,149`) establish
transport only. Before claiming authenticated TLS, add a verified CA/hostname case
and an untrusted-peer failure. Use the existing `loopback-tls` and
`loopback-raw-tls-asan` targets in `integrations/platform/lwip` with
`LWIP_DIR` and `MBEDTLS_DIR`. Instrument a test build for peak pbuf and TCP
segment occupancy, heap, retained receives, ERR_MEM retries, time to writable
progress and abort cleanup. Exercise asymmetric windows with a chain spanning
records and concurrent transfers. Window stalls are an unverified concern.

## UEFI transition proposal

The current [configuration](../../integrations/platform/uefi/mbedtls_config_uefi.h#L76)
selects TLS 1.2 for client and server, ECDHE_RSA, ECDHE_ECDSA and RSA exchange.
It includes P-256, P-384, P-521 and Curve25519. TLS 1.3 and PSA Crypto are
excluded (lines 151-154). This is a compatibility limitation. The UEFI test
scripts generate RSA-2048 certificates (`tests/run_u4.sh:74`, `tests/run_s6.sh:61`
under that integration).

| Cross-target | Core-only EFI link harness, file bytes | TLS adapter object, text + data bytes | Largest static adapter frame |
|---|---:|---:|---:|
| x86-64 | 184832 | 6702 + 136 | 408 bytes |
| AArch64 | 173056 | 5948 + 136 | 416 bytes |

Reproduce the core harness with `make freestanding-link`. For the separate adapter
object use `tests/build_u4.sh:55-80,109-126` with the installed mbedTLS 3.6.2
headers, Clang 22.1.8, `-O2 -fstack-usage`, alignment 8 and
`--target={x86_64,aarch64}-unknown-windows` (omit `-mno-red-zone` on AArch64).
Inspect `llvm-size` and the compiler's .su files. Both largest frames are
`tls_peer_cert`. The two measurements use different artifacts. Do not add them
to estimate a TLS image. Full TLS linking needs the provider release sources,
which were unavailable. No firmware ran. Call-chain stack peaks, pool usage,
PQ image size and hardware interoperability remain unmeasured.

1. Preserve the existing profile. Evaluate an additional freestanding mbedTLS
   build with TLS 1.3, PSA initialization, explicit entropy and time hooks.
   First prove verified classical TLS. The measured 3.6.2 limitations above
   require separate evidence for any PQ-capable build. Retain the current
   provider until a replacement is separately approved.
2. Compare candidate maintained providers for freestanding C ABI, no hosted
   imports, custom allocator and BIO support, RNG and clock access, cancellation,
   retained peer identity and both client and server roles. Reusing the hosted
   OpenSSL family requires a separate firmware port qualification. Preserve EFI
   AllocatePool/FreePool, EFI_RNG, advancing certificate time and teardown
   before ExitBootServices (`mbedtls_platform_uefi.c:6-21,54-100`).
3. Rebuild identical verified workloads for each profile. Record PE section
   deltas, peak and residual pool bytes by owner, sampled stack high water,
   handshake latency and watchdog margin. Require negative tests for absent
   entropy, bad time, expired or untrusted certificates, allocation failure,
   cancellation and fragmented input. Keep all test-only entropy fallbacks off.
4. Use integrity-verified release sources in the harness cache and review the
   download path before running. Start with `U4_MODE=prod` for the verified
   QEMU/OVMF client and `U4_CERT=expired` as a negative control. Exercise the
   S6 server with a verifying peer. Repeat on each physical target, including
   constrained memory and shutdown. Treat each firmware result separately.
