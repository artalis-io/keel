# Keel compatibility promise (Phase 6)

The contract for how Keel's public API evolves, so consumers (and the first-party
integrations) know what they can rely on. Authoritative; paired with the
`KL_VERSION_*` macros in `keel.h` and the `kl_version()` runtime accessors.

## The promise: source + static-relink

Keel guarantees **source and static-relink compatibility** within a major
version, **not** binary (ABI) compatibility.

- **Source compatible:** code that compiles against version *X* compiles against
  any *X.y.z* with y/z ≥, without edits.
- **Static-relink:** you rebuild your objects against the new headers and
  re-link the new `libkeel.a`. Because Keel is a static library that consumers
  embed (and because callers allocate many Keel structs *by value*; see below),
  a version bump is a **recompile**, never a drop-in `.so` swap.

Keel does **not** ship a versioned shared object or promise stable struct sizes
across versions. This is deliberate: it keeps the core dependency-light and
W^X/static-linking friendly (`keel.h` forbids `dlopen`/JIT; see `SECURITY.md`)
and avoids the ABI-freezing complexity that a plugin/shared-object model demands.

## Versioning (SemVer)

`KL_VERSION_MAJOR.MINOR.PATCH` (the current value is in the root `VERSION` file), also as the
packed `KL_VERSION_NUMBER` (e.g. `30300` for 3.3.0) for `#if` gating, and at runtime via
`kl_version()` / `kl_version_number()`, which report the *linked library*, so a
consumer that relinks a newer Keel can verify it at runtime.

- **MAJOR**: a breaking change to existing public API (removed/renamed function,
  changed signature or semantics, reordered struct fields or enum values).
- **MINOR**: additive, source-compatible: new functions, new trailing struct
  fields, new enum values appended at the end. **Requires a recompile** (struct
  sizes may grow) but no source edits.
- **PATCH**: bug fixes, no API surface change.

## What the public API is

Every symbol `libkeel.a` exports falls in exactly one of three categories, and
`make check-symbol-namespace` fails a build that exports a `kl_` symbol outside them:

1. **Public application API.** The declarations in the supported public headers: `include/keel/*.h`
   as installed (with the generated `<keel/alloc_config.h>` and the opt-in `*_detail.h` /
   `*_native.h` headers), and the headers each first-party integration installs. These names use
   the `kl_` prefix. Only these constitute the public API.
2. **Supported porting interfaces.** A small, explicitly inventoried set of `kl_` hooks that a
   freestanding or platform port defines (a freestanding archive, or an integration object built
   against the seam headers, leaves them undefined) or replaces at link time. They are listed by
   name, signature and role under [Stable within a major version](#stable-within-a-major-version),
   and with their evidence in `tools/data/porting_interface.tsv`. They are stable within 4.x;
   incompatible changes happen only in the next major release; additions are announced in the
   CHANGELOG. Their declarations live in private headers under `src/` (the porting blocks are marked
   there); they are not application API, and an application never calls them.
3. **Private implementation.** Every other exported function or object is a cross-file internal
   with the `kl_internal_` prefix. It is internal and may change or disappear in any release without
   notice. A consumer must not declare, call or define a `kl_internal_` symbol. The rename that
   introduced the prefix is recorded old to new in `tools/data/internal_symbols.tsv`.

The private headers under `src/` (the integration seam headers included) are not public headers.
The first-party integrations that drive Keel's completion machinery (the lwIP raw provider and the
UEFI providers) call private `kl_internal_` symbols through those seam headers, so they must be built
from the same Keel release as the library they link. A static consumer's own symbols must not use
the `kl_` prefix. Functions local to one translation unit stay `static` and are not exported at all.

## Stable within a major version

- Public function names, signatures, and documented semantics.
- The order and meaning of existing fields in public structs.
- Existing `KlError` and other enum values.
- The function-pointer order of published vtables (`KlTls`, `KlHttpBodyReader`,
  `KlHttp2ClientSession`, `KlHttp2ServerSession`, `KlResolver`, `KlCompress`, …).
  New ops are only appended at the end (see the append-only policy below).
- The supported porting interfaces: their names, signatures and roles below. Incompatible changes
  happen only in the next major release; additions are announced in the CHANGELOG. Role *define*: a
  freestanding archive (or an integration object built against the seam headers) leaves the symbol
  undefined and the port defines it. Role *override*: a platform integration replaces the hosted
  definition at link time.

  | Symbol and signature | Role | Declared in |
  |---|---|---|
  | `int kl_event_init_builtin(KlEventLoop *loop)` | define | `src/event_builtin.h` |
  | `int kl_event_add_builtin(KlEventLoop *loop, KlSocketHandle fd, KlEventMask mask, void *udata)` | define | `src/event_builtin.h` |
  | `int kl_event_mod_builtin(KlEventLoop *loop, KlSocketHandle fd, KlEventMask mask, void *udata)` | define | `src/event_builtin.h` |
  | `int kl_event_del_builtin(KlEventLoop *loop, KlSocketHandle fd)` | define | `src/event_builtin.h` |
  | `int kl_event_wait_builtin(KlEventLoop *loop, KlEvent *out, int max, int timeout_ms)` | define | `src/event_builtin.h` |
  | `void kl_event_close_builtin(KlEventLoop *loop)` | define | `src/event_builtin.h` |
  | `unsigned kl_event_caps_builtin(const KlEventLoop *loop)` | define | `src/event_builtin.h` |
  | `const struct KlSocketProvider *kl_event_native_provider_builtin(const KlEventLoop *loop)` | define | `src/event_builtin.h` |
  | `const KlCompletionOps *kl_comp_ops_builtin(void)` | define | `src/completion.h` |
  | `int kl_plat_random(void *buf, size_t len)` | define | `src/platform.h` |
  | `int kl_plat_file_pread(int fd, void *buf, size_t count, long long offset)` | define | `src/platform.h` |
  | `void kl_plat_file_close(int fd)` | define | `src/platform.h` |
  | `int kl_plat_wakeup_open(KlPlatWakeup *w)` | override | `src/platform.h` |
  | `void kl_plat_wakeup_signal(const KlPlatWakeup *w)` | override | `src/platform.h` |
  | `void kl_plat_wakeup_drain(KlSocketHandle rd)` | override | `src/platform.h` |
  | `void kl_plat_wakeup_close(KlPlatWakeup *w)` | define, override | `src/platform.h` |
  | `int kl_resolve_sync(const char *host, uint16_t port, int socktype, KlSockAddr *out, int max, int *n)` | define, override | `src/resolve_sync.h` |
  | `int kl_sockdef_set_nonblocking(KlSocketHandle fd)`, `int kl_sockdef_set_blocking(KlSocketHandle fd)` | define | `src/socket.h` |
  | `void kl_sockdef_set_cloexec(KlSocketHandle fd)`, `void kl_sockdef_set_nosigpipe(KlSocketHandle fd)` | define | `src/socket.h` |
  | `int kl_sockdef_set_reuseaddr(KlSocketHandle fd, int on)`, `int kl_sockdef_set_reuseport(KlSocketHandle fd, int on)`, `int kl_sockdef_set_ipv6only(KlSocketHandle fd, int on)`, `int kl_sockdef_set_tcp_nodelay(KlSocketHandle fd, int on)`, `int kl_sockdef_set_cork(KlSocketHandle fd, int on)` | define | `src/socket.h` |
  | `KlSocketHandle kl_sockdef_socket(int domain, int type, int protocol)` | define | `src/socket.h` |
  | `int kl_sockdef_connect(KlSocketHandle fd, const KlSockAddr *addr)`, `int kl_sockdef_bind(KlSocketHandle fd, const KlSockAddr *addr)`, `int kl_sockdef_get_local_addr(KlSocketHandle fd, KlSockAddr *addr)` | define | `src/socket.h` |
  | `int kl_sockdef_listen(KlSocketHandle fd, int backlog)`, `KlSocketHandle kl_sockdef_accept(KlSocketHandle fd, KlSockAddr *peer)` | define | `src/socket.h` |
  | `int kl_sockdef_close(KlSocketHandle fd)`, `int kl_sockdef_shutdown(KlSocketHandle fd, KlShutdownHow how)`, `int kl_sockdef_get_so_error(KlSocketHandle fd, int *out_err)` | define | `src/socket.h` |
  | `kl_ssize_t kl_sockdef_send(KlSocketHandle fd, const void *buf, size_t len)`, `kl_ssize_t kl_sockdef_recv(KlSocketHandle fd, void *buf, size_t len)`, `kl_ssize_t kl_sockdef_recv_peek(KlSocketHandle fd, void *buf, size_t len)` | define | `src/socket.h` |
  | `kl_ssize_t kl_sockdef_writev(KlSocketHandle fd, const KlIoVec *iov, int iovcnt)`, `kl_ssize_t kl_sockdef_sendfile(KlSocketHandle out_fd, int in_fd, uint64_t *offset, size_t count)` | define | `src/socket.h` |
  | `const struct KlDatagramOps *kl_sockdef_dgram(void)`, `KlIoStatus kl_sockdef_io_status(void)`, `int kl_sockdef_dgram_send_dropped(void)` | define | `src/socket.h` |

The private TLS I/O observer forwards the complete stream socket interface, so an
observer-enabled freestanding client references the full documented stream
`kl_sockdef_*` default hook set. A port that previously supplied only the subset
selected by the linker must also supply the remaining defaults; unsupported
operations may continue to fail closed. The UEFI test stubs provide a complete
stream default set without introducing hosted system calls. Completing those
stubs does not implement unsupported firmware operations or qualify firmware TLS.

## May evolve without a major bump (minor)

- **Appending a trailing field** to a caller-allocated struct. Callers that
  zero-initialize (designated initializers or `memset`) are unaffected in source;
  they recompile for the new `sizeof`. Worked precedent: `KlAsyncOp._terminal`
  (Phase 4): internal, zero-initialized, set only by Keel. (Since replaced by `_gen` in the
  breaking suspension-identity change, which also changed the `kl_async_*` signatures; see the
  CHANGELOG.)
- **New functions** (e.g. `kl_async_cancel` in Phase 4, `kl_version` in Phase 6).
- **New enum values appended** at the end.
- **New optional config knobs** as trailing fields (0 = prior default; the exception is
  [correctness, security and default behavior](#correctness-security-and-default-behavior)).

Because callers embed structs like `KlHttpServerConfig`, `KlAsyncOp`, and `KlHttpClientConfig`
by value, appending a field changes `sizeof`; hence the recompile. Never insert
or reorder existing fields within a major version.

## Extending vtables and configs: append-only, zero-default

Keel's sole forward extensibility policy for public configuration structs and
provider/vtable types is **append-only, zero-default** evolution (rationale and
the rejected alternatives are recorded in `docs/archive/f2/f2_c_extensibility_decision.md`):

1. **Append only.** A public caller-constructed config or vtable grows only by
   APPENDING trailing members. Never reorder, insert-in-the-middle, remove,
   rename-in-place, retype, or resize an existing member.
2. **Zero is the default.** Every appended member's zero/NULL value MUST be a
   valid, behavior-preserving default ("not supplied" / "use the built-in
   default"). A feature whose off-state is not zero needs a new function or an
   opt-in flag, not a silent field. (Exception, minor releases only:
   [correctness, security and default behavior](#correctness-security-and-default-behavior).)
3. **Callers zero-initialize and recompile.** Consumers zero-initialize (`= {0}`,
   a designated initializer, or `memset`) and recompile against the header they
   build against. That recompile, already required by source + static-relink, is
   the only migration cost of an appended member: C zero-fills omitted trailing
   members, so existing designated and `memset`-zero initializers stay correct.
4. **Optional ops are NULL-checked; a required subset is validated once.** Core
   NULL-checks optional appended vtable ops; a required subset is enforced at an
   installation/factory/init boundary by a `*_vtable_valid` validator (as `KlTls`
   does via `kl_tls_vtable_valid`), not repeatedly in hot paths. A provider built
   against a newer header that leaves a new optional slot zero is treated as
   "not supplied".
5. **Callback and factory signatures are frozen.** Extend behavior by APPENDING a
   new vtable slot, never by changing an existing callback's or factory's
   signature; pass new construction inputs through the owning config or context.
6. **Keep any slot marked "MUST stay last"** (for example `KlEventOps.completion`)
   last.

Keel does **not** use a `struct_size`/`api_version` field. Such a field only
detects an old-binary-vs-new-binary mismatch, which the source + static-relink
promise and the W^X/no-dlopen posture (no runtime binary plugin ever meets the
library) make impossible; append-only zero-default already delivers compatible
growth with less apparatus. Each config and vtable header states its own
required-versus-optional members and its append point, so this contract is not
restated per type.

## Correctness, security and default behavior

Correctness and security fixes may change observable behavior where previous behavior violated a
documented contract, permitted malformed protocol output, compromised resource bounds, or resulted
in unsafe or indefinite operation. Such changes must be documented in the release notes. Where
practical, an explicit configuration option may preserve previous behavior, provided doing so does
not compromise protocol integrity or memory safety.

Changes to existing defaults in a minor release are permitted when all of the following conditions
hold:

1. The change addresses a demonstrated correctness, security or resource-exhaustion problem rather
   than a preference or speculative improvement.
2. The new default is appropriate for ordinary applications and consistent with the library's
   documented guarantees.
3. Existing explicit configurations retain their meaning wherever doing so remains safe, and an
   explicit compatibility option is provided where practical.
4. The behavioral change, its rationale and any required migration steps are documented in the
   CHANGELOG and applicable public API documentation.

Defaults changed under this section in the release after 3.5.0:

| Field | Old zero | New zero | Compatibility option |
|---|---|---|---|
| `KlHttpMultipartConfig.max_headers_size` | unlimited | `KL_HTTP_MP_DEFAULT_MAX_HEADERS_SIZE` (8 KiB) | `SIZE_MAX` |
| `KlHttpServerConfig.header_timeout_ms` (appended) | n/a (no head deadline existed) | `read_timeout_ms` | any negative value |

## Integrations

The first-party adapters in `integrations/` implement **existing core vtables**
(`KlTls` for mbedTLS; `KlHttp2ClientSession`/`KlHttp2ServerSession` for nghttp2). They
track those vtables and are versioned with the core; a vtable change is a source
change the adapter recompiles against. No integration adds a type to a core
public header, and none uses dynamic loading, a plugin registry, or global
mutable backend registration (see `integrations/README.md`).

## Out of scope (by policy)

Keel will not add (and a compatibility bump will never introduce) dynamic
loading (`dlopen`), runtime plugin discovery, executable memory, or global
mutable backend registration. Backends are selected at build time (`BACKEND=`,
`KEEL_TLS=`) or wired explicitly via a provider/vtable the caller passes in.

## Supported platforms and backends

Which toolchains, event backends, socket/platform providers, and integrations are supported (and at
what level: standing CI, strict compile gate, local-only, or bring-your-own) is documented separately
and authoritatively in [platform support](../operations/platform_support.md). This contract governs how
the API evolves; that document governs where it is built and tested.
