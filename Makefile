CC      = cc
AR      = ar
NM      = nm
UNAME_S := $(shell uname -s)
LDFLAGS =

# The ONE place compilers differ: normalized build-intent variables (CC_STD, CC_WARN, OBJ_OUT,
# AR_CMD, ...) mapped onto GCC/Clang or MSVC cl. Nothing below here tests which compiler is in use.
#   make              GCC or Clang
#   make CC=cl        MSVC, after `source scripts/msvc-env.sh` (see docs/build.md)
include mk/toolchain.mk
include mk/alloc_alignment.mk

# Windows detection: explicit `make OS=windows` (e.g. MinGW cross-compile from
# Linux: make CC=x86_64-w64-mingw32-gcc OS=windows) or a native MSYS2/MinGW shell
# where uname reports MINGW*/MSYS*. Selects the Winsock select() event backend + Winsock.
ifeq ($(OS),windows)
  WINDOWS := 1
endif
ifneq ($(findstring MINGW,$(UNAME_S)),)
  WINDOWS := 1
endif
ifneq ($(findstring MSYS,$(UNAME_S)),)
  WINDOWS := 1
endif

# Detect Cosmopolitan toolchain (cosmocc, x86_64-unknown-cosmo-cc, etc.)
ifneq ($(findstring cosmo,$(CC)),)
  COSMO := 1
endif
# Fat cosmo compiler creates dual-arch objects (.aarch64/ counterparts)
ifeq ($(CC),cosmocc)
  COSMO_FAT := 1
endif
# ── Embedder hooks ───────────────────────────────────────────────────────────
#
# Keel is normally vendored into a larger tree (Hull, and anything else that
# embeds it), and that tree needs Keel's TUs built with the SAME flags as its
# own. Before these hooks there was no supported way to do that: CFLAGS and
# VENDOR_CFLAGS are set per platform branch below with a hardcoded -O2, so an
# embedder could only override them wholesale - which means restating every one
# of Keel's own flags, per platform, and re-doing it on every Keel release.
#
# KEEL_OPT           optimization level for Keel's own TUs.
# KEEL_VENDOR_OPT    optimization level for the VENDORED TUs (llhttp, the miniz
#                    adapter). Defaults to KEEL_OPT, so setting only KEEL_OPT
#                    behaves exactly as before.
# KEEL_EXTRA_CFLAGS  appended to both, LAST, so they win over everything here.
# KEEL_EXTRA_LDFLAGS appended to LDFLAGS, likewise.
#
# Defaults are exactly the previous behaviour, so a build that sets none of
# them is byte-for-byte unchanged.
#
# The concrete case that motivated this: Hull builds on Windows with cosmocc,
# whose gcc wedges indefinitely (~0 CPU, not an ICE) on large TUs at -O2, so
# Hull builds everything at -O0 there. Keel silently ignored that and kept
# building at -O2, which wedged the build. Hull's LTO and CFI flags reached
# Keel just as far - nowhere.
#
# Why the level is TWO knobs rather than one. The wedge was observed in the
# VENDORED TUs, not in Keel's own, so an embedder that lowers the level to get a
# build at all had to lower it everywhere, and Keel's whole library was then
# compiled unoptimized. That is a real cost rather than a theoretical one: at
# -O0 Keel's .text is about a third larger and none of it is optimized, which an
# embedder pays on every call and, through reduced code density, on process
# start too. Splitting the knob lets a build keep Keel's own TUs optimized while
# lowering only the TUs that cannot take it:
#
#     make KEEL_OPT=-O2 KEEL_VENDOR_OPT=-O0
#
# Spelled by the toolchain (-O2 / /O2). An embedder overriding it passes its own compiler spelling.
KEEL_OPT ?= $(CC_OPT_DEFAULT)
# Defaulting to KEEL_OPT is what keeps every existing invocation unchanged: a tree that sets only
# KEEL_OPT still gets that level everywhere, exactly as it did before this split.
KEEL_VENDOR_OPT ?= $(KEEL_OPT)

# _FORTIFY_SOURCE is built on __builtin_object_size, which folds to "unknown"
# without optimization: at -O0 the flag is a silent no-op AND gcc warns about
# it, which Keel's -Werror turns into a hard build failure. So it is gated on
# the level actually in use rather than assumed. (Hull gates its own the same
# way; see mk/hardening.mk there.)
KEEL_FORTIFY := $(if $(filter -O0 /Od,$(KEEL_OPT)),,-U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=3)
ifdef COSMO
  # Cosmopolitan: force poll backend, omit -D_DEFAULT_SOURCE and -fstack-protector-strong
  # Note: plain ar is used instead of cosmoar (cosmoar fails with recursive .aarch64/ lookups)
  # APE binaries have their own non-relocatable layout; no PIE / RELRO / FORTIFY here.
  CFLAGS  = $(CC_QUIET) $(CC_STD) $(CC_WARN) $(CC_WERROR) $(KEEL_OPT) \
            $(KEEL_ALLOC_INCFLAG) -Iinclude -Ivendor/llhttp
  VENDOR_CFLAGS = $(CC_QUIET) $(CC_STD) $(KEEL_VENDOR_OPT) $(CC_DEFS) -Iinclude -Ivendor/llhttp
  EVENT_SRC = src/event_poll.c
  FILE_IO_SRC = src/file_io.c
else ifdef WINDOWS
  # Windows (MinGW-w64): select() event backend + Winsock socket provider, its own
  # TUs (event_winselect.c / socket_winsock.c / platform_win.c; no #ifdef in the
  # POSIX TUs). PE has no ELF -z RELRO / _FORTIFY_SOURCE=3; keep CFLAGS simple.
  CFLAGS  = $(CC_QUIET) $(CC_STD) $(CC_WARN) $(CC_WERROR) $(KEEL_OPT) \
            $(CC_HARDEN) $(CC_DEFS) $(KEEL_ALLOC_INCFLAG) -Iinclude -Ivendor/llhttp
  VENDOR_CFLAGS = $(CC_QUIET) $(CC_STD) $(KEEL_VENDOR_OPT) $(CC_DEFS) -Iinclude -Ivendor/llhttp
  # Event backend: select() (readiness, the default; BACKEND=winselect, or the old name
  # BACKEND=wsapoll, which selects the same TU) or IOCP (completion, BACKEND=iocp). The WSAPoll
  # backend was replaced: WSAPoll cannot block until a half-closed socket is writable again
  # (docs/architecture/windows_readiness_backend.md).
  # The IOCP TU is the only place the completion model lives; no #ifdef leaks into
  # the shared/POSIX TUs. socket_winsock.c stays linked either way (kl_sockdef_*
  # defaults + the Winsock load constructor the IOCP provider reuses).
  ifeq ($(BACKEND),iocp)
    EVENT_SRC = src/event_iocp.c
    # Completion axis: event_iocp.c implements the completion backend (completion.h
    # primitives + kl_comp_ops_builtin). The generic driver + dispatch (COMPLETION_CORE)
    # are always linked; this flag suppresses the readiness kl_comp_ops_builtin stub.
    COMPLETION_BACKEND = 1
  else
    EVENT_SRC = src/event_winselect.c
  endif
  SOCKET_SRC = src/socket_winsock.c
  PLATFORM_SRC = src/platform_win.c
  PLATFORM_WAKEUP_SRC = src/platform_wakeup_win.c
  # PAL threading (src/platform_thread.h): CreateThread + SRWLOCK + CONDITION_VARIABLE.
  PLATFORM_THREAD_SRC = src/platform_thread_win.c
  PLATFORM_SOCKET_SRC = src/platform_socket_win.c   # PAL socket runtime: WSAStartup under InitOnce
  PLATFORM_PIPE_SRC = src/platform_pipe_win.c       # PAL named pipes: CreateFileW client open
  SERVER_PLAT_SRC = src/protocols/http/http_server_plat_win.c
  UNIX_NODE_SRC = src/unix_socket_node_win.c   # identity-anchored AF_UNIX node lifecycle (NTFS)
  DGRAM_SRC = src/socket_dgram_win.c   # Winsock datagram ops (KlSocketProvider.dgram)
  UDP_CMSG_SRC = src/udp_cmsg_win.c    # shared WSARecvMsg fetch + pktinfo parse (IOCP + dgram)
  DNS_SYS_SRC = src/protocols/dns/dns_sys_win.c
  FILE_IO_SRC = src/file_io.c
  TEST_COMPAT_SRC = tests/net_compat_win.c
  # advapi32: ACL/SID/token APIs (unix_socket_node_win.c); shell32: SHGetFolderPath (test
  # trusted-dir setup). Spelled per toolchain in mk/toolchain.mk.
  LDFLAGS += $(LD_WIN_PLATFORM)
  EXE = .exe
else
  # Build hardening (parity with Hull's W^X posture in docs/security.md):
  #   -fPIE / -pie           : ASLR for executables linking libkeel.a
  #   -fstack-protector-strong : stack canaries on functions with buffers
  #   -D_FORTIFY_SOURCE=3    : runtime checks on str/mem calls (glibc 2.34+ / gcc 12+ / clang 9+).
  #                            Older toolchains emit a noisy warning and behave as =2; leave loud.
  # Some toolchain spec files (Alpine/musl, hardened Debian, etc.) pre-set
  # _FORTIFY_SOURCE at the command line. Undefine first so our value wins
  # without provoking a "macro redefined" warning that -Werror would
  # promote to a hard error.
  CFLAGS  = $(CC_QUIET) $(CC_STD) $(CC_WARN) $(CC_WERROR) $(KEEL_OPT) \
            $(KEEL_FORTIFY) \
            $(CC_HARDEN) $(CC_PIE) \
            $(KEEL_ALLOC_INCFLAG) -Iinclude -Ivendor/llhttp
  VENDOR_CFLAGS = $(CC_QUIET) $(CC_STD) $(KEEL_VENDOR_OPT) $(CC_PIE) -Iinclude -Ivendor/llhttp
  # Use -Wl,-pie so clang routes the flag to the linker without flagging
  # it as "unused during compilation"; Keel's one-shot compile+link
  # rules (tests/, examples/) combined with -Werror would otherwise
  # promote that warning to a hard error.
  LDFLAGS += $(LD_PIE)

  # Platform event loop backend
  ifeq ($(UNAME_S),Linux)
    ifeq ($(BACKEND),iouring)
      # io_uring is completion-native (PAL 8f): BACKEND=iouring builds the completion backend
      # (event_iouring.c driving completion.h via SQE/CQE + completion_driver.c). The old
      # readiness-adapted io_uring TU + file_io_iouring.c were retired (8f-5d); benchmarks put
      # the readiness POLL_ADD adapter ~2–2.3× slower than completion on both x86 and ARM
      # (docs/phase8f5_iouring_default_migration_design.md). File responses ride zero-copy
      # splice (8f-2), so the io_uring file backend is gone; FILE_IO_SRC is the POSIX file_io.c.
      EVENT_SRC = src/event_iouring.c
      FILE_IO_SRC = src/file_io.c
      COMPLETION_BACKEND = 1
      LDFLAGS += -luring
    else ifeq ($(BACKEND),poll)
      EVENT_SRC = src/event_poll.c
      FILE_IO_SRC = src/file_io.c
    else ifeq ($(BACKEND),pollcomp)
      # Portable completion backend over poll() (PAL 8d-0.5): event_pollcomp.c implements
      # the completion backend on POSIX, so the completion model is runtime-testable off
      # Windows. The generic driver + dispatch (COMPLETION_CORE) are always linked; this
      # flag suppresses the readiness kl_comp_ops_builtin stub.
      # event_pollcomp.c is now a PURE runtime provider (no kl_event_*_builtin /
      # kl_comp_ops_builtin; so it can be injected into a default libkeel, RC-2); the
      # compiled-in-default glue (kl_event_*_builtin + kl_comp_ops_builtin, forwarding to
      # the provider ops) lives in event_pollcomp_builtin.c, linked ONLY for this BACKEND.
      EVENT_SRC = src/event_pollcomp.c src/event_pollcomp_builtin.c
      FILE_IO_SRC = src/file_io.c
      COMPLETION_BACKEND = 1
    else
      EVENT_SRC = src/event_epoll.c
      FILE_IO_SRC = src/file_io.c
    endif
    CFLAGS += -D_DEFAULT_SOURCE
    VENDOR_CFLAGS += -D_DEFAULT_SOURCE
    FUZZ_PLATFORM_CFLAGS += -D_DEFAULT_SOURCE $(KEEL_LFS_DEFS)
    # Linux linker hardening: RELRO + BIND_NOW + non-executable stack.
    # ld64 (macOS) rejects -z flags, so gate to Linux.
    LDFLAGS += -lpthread -Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack
  else
    ifeq ($(BACKEND),poll)
      EVENT_SRC = src/event_poll.c
    else ifeq ($(BACKEND),pollcomp)
      # Portable completion backend over poll() (PAL 8d-0.5); see the Linux branch.
      # event_pollcomp.c = pure runtime provider; event_pollcomp_builtin.c = the compiled-in
      # glue (kl_event_*_builtin + kl_comp_ops_builtin). See the Linux pollcomp block (RC-2).
      EVENT_SRC = src/event_pollcomp.c src/event_pollcomp_builtin.c
      COMPLETION_BACKEND = 1
    else
      EVENT_SRC = src/event_kqueue.c
    endif
    FILE_IO_SRC = src/file_io.c
  endif
endif

# Large-file support, build-wide on Linux: a 64-bit off_t (and the pread / sendfile / fstat that
# take it) in every TU, so a file offset past 2 GiB reaches the kernel intact on a 32-bit build. It
# is a no-op where off_t is already 64 bits (every 64-bit target, musl). Applied with `override`
# below, like the embedder hooks, so it survives the debug / coverage sub-makes that set CFLAGS on
# the command line: off_t must not differ between TUs. No public header uses off_t or struct stat
# (file offsets and sizes are uint64_t), so a consumer's own _FILE_OFFSET_BITS does not change
# Keel's ABI.
ifeq ($(UNAME_S),Linux)
  ifndef WINDOWS
    ifndef COSMO
      KEEL_LFS_DEFS = -D_FILE_OFFSET_BITS=64
    endif
  endif
endif

# Header dependency tracking, where the compiler can emit it. Empty under MSVC (see mk/toolchain.mk):
# those builds do not track headers, so run `make clean` after editing one. CI always builds clean.
CFLAGS += $(CC_DEPFLAGS)
VENDOR_CFLAGS += $(CC_DEPFLAGS)

# Core library: parser-agnostic
# Socket provider + platform services: POSIX defaults; the Windows branch sets
# the socket_winsock.c / platform_win.c siblings.
SOCKET_SRC ?= src/socket_posix.c
PLATFORM_SRC ?= src/platform_posix.c
PLATFORM_WAKEUP_SRC ?= src/platform_wakeup_posix.c
# PAL threading (src/platform_thread.h): the pthreads backend.
PLATFORM_THREAD_SRC ?= src/platform_thread_posix.c
# PAL socket runtime (platform_socket.h): brings ws2_32 up on Windows, a no-op where there is no
# socket runtime to start. Replaces the retired GCC/Clang load-time Winsock constructor.
PLATFORM_SOCKET_SRC ?= src/platform_socket_posix.c
SERVER_PLAT_SRC ?= src/protocols/http/http_server_plat_posix.c
# AF_UNIX filesystem-node lifecycle (substrate transport module; see src/unix_socket_node.h).
UNIX_NODE_SRC ?= src/unix_socket_node_posix.c
# The POSIX datagram data-plane (KlDatagramOps) for the POSIX socket provider, and
# the shared cmsg parsers the POSIX completion backends (io_uring/pollcomp) reuse.
DGRAM_SRC ?= src/socket_dgram_posix.c
UDP_CMSG_SRC ?= src/udp_cmsg.c
# Test-harness network helpers: per-platform sibling TU (mirrors SOCKET_SRC), so
# tests/net_compat.h stays logic-#ifdef-free. Linked into each test binary.
TEST_COMPAT_SRC ?= tests/net_compat_posix.c
# DNS config discovery (nameservers/hosts/search): POSIX resolv.conf/hosts; the
# Windows branch swaps the iphlpapi sibling. dns_resolver.c itself is #ifdef-free
# and runs over the udp + socket.h seams.
DNS_SYS_SRC ?= src/protocols/dns/dns_sys_posix.c
# Completion axis core (RC-1; split in freestanding B2a). The generic tick
# (completion_core.c: kl_internal_comp_run, routes non-generic completion kinds through the two
# opaque KlEventCtx hooks so it references neither the server nor UDP handlers) + the
# server/TLS leg (completion_http_server.c: the KlHttpConn state machine + kl_internal_http_comp_* orchestration
# + the HTTP kl_internal_comp_* wrappers) + the h2/ws legs (completion_http2.c / completion_ws.c) + the
# runtime-dispatch surface (completion_dispatch.c: the neutral kl_internal_comp_*_raw primitives, routed to the
# compiled-in backend or a runtime provider) are linked on EVERY build. On a readiness build they are
# never called (gated by KL_EVENT_CAP_COMPLETION); on a completion build the dispatch reaches the
# backend's kl_comp_ops_builtin. KEEL_NO_COMPLETION swaps in aborting stubs: the neutral surface in
# completion_absent.c + the HTTP surface in completion_http_absent.c (R2f); the axis is compiled out.
ifdef KEEL_NO_COMPLETION
  COMPLETION_CORE = src/completion_absent.c src/protocols/http/completion_http_absent.c
  # Expose the build config to code so a TU can compile out completion-only cases (here the axis is
  # stubbed to abort()). No library source branches on this; only tests that exercise a completion
  # loop directly (e.g. the completion case in test_datagram_ops_vtable.c) use it.
  CFLAGS += -DKEEL_NO_COMPLETION
else
  COMPLETION_CORE = src/completion_core.c src/protocols/http/completion_http_server.c \
                    src/protocols/http2/completion_http2.c src/protocols/websocket/completion_ws.c src/completion_dispatch.c
  # A readiness EVENT_SRC (epoll/kqueue/poll/winselect) has no completion backend, so it
  # needs the kl_comp_ops_builtin→NULL stub the dispatch falls back to (never dereferenced).
  # A completion backend (COMPLETION_BACKEND=1) provides its own kl_comp_ops_builtin.
  ifndef COMPLETION_BACKEND
    COMPLETION_CORE += src/completion_readiness_stub.c
  endif
endif
# Named pipes (src/pipe_stream.c, <keel/pipe.h>). The PAL open/close is per-OS (a POSIX build reports
# UNSUPPORTED: its local IPC is AF_UNIX). The byte I/O is IOCP-native: event_iocp.c defines the
# completion_pipe.h ops, and EVERY other engine links the absent stub, whose availability check makes
# kl_pipe_connect fail with KL_PIPE_UNSUPPORTED before any OS call. No readiness emulation.
PLATFORM_PIPE_SRC ?= src/platform_pipe_posix.c
COMPLETION_PIPE_SRC = $(if $(filter src/event_iocp.c,$(EVENT_SRC)),,src/completion_pipe_absent.c)
CORE_SRC = src/allocator.c src/allocator_default_stdlib.c src/kl_cstr.c src/error.c src/version.c src/sockaddr.c $(SOCKET_SRC) $(UNIX_NODE_SRC) $(PLATFORM_SRC) $(PLATFORM_WAKEUP_SRC) $(PLATFORM_SOCKET_SRC) src/protocols/http/http_response.c src/protocols/http/http_router.c \
           src/protocols/http/http_connection.c src/protocols/http/http_server.c src/protocols/http/http_server_core.c src/protocols/http/http_server_activation.c src/protocols/http/http_proto_hooks.c $(SERVER_PLAT_SRC) src/event_ctx.c src/protocols/http/async.c src/timer.c \
           src/protocols/http/http_body_reader_buffer.c \
           src/protocols/http/http_body_reader_multipart.c src/protocols/http/http1_chunked.c src/protocols/http/http_cors.c \
           src/protocols/websocket/websocket.c src/protocols/websocket/http_server_ws.c src/protocols/websocket/websocket_client.c \
           src/protocols/http2/http2_server.c src/protocols/http2/http2_client.c src/thread_pool.c $(PLATFORM_THREAD_SRC) src/wakeup.c src/url.c \
           src/protocols/http/http_client_common.c src/protocols/http/http_client_sync.c src/protocols/http/http_client_async.c \
           src/protocols/http/http_client_proxy.c \
           src/protocols/http/http_client_pool.c src/protocols/http/http_redirect.c src/protocols/http/http_sse.c \
           src/resolver_cache.c src/protocols/proxy_protocol/proxy_protocol.c src/datagram_slots.c src/datagram_send.c src/datagram_recv.c src/datagram_close.c src/datagram_core.c src/completion_life.c src/datagram.c src/datagram_batch.c src/datagram_open.c $(DGRAM_SRC) $(UDP_CMSG_SRC) \
           src/protocols/dns/dns_resolver.c $(DNS_SYS_SRC) src/resolve_sync.c \
           src/protocols/http/http_compress.c src/decompress.c src/drain.c src/internal_trace.c src/stream.c src/stream_write.c src/stream_read.c src/stream_close.c \
           src/connect_op.c src/listener.c src/pipe_stream.c $(PLATFORM_PIPE_SRC) $(COMPLETION_PIPE_SRC) \
           $(COMPLETION_CORE) $(FILE_IO_SRC) src/event_dispatch.c $(EVENT_SRC)

# The built-in DNS resolver now builds on every platform: dns_resolver.c is
# #ifdef-free (over the udp + socket.h seams) and DNS_SYS_SRC swaps the config-
# discovery TU (dns_sys_posix.c / dns_sys_win.c iphlpapi), so no filtering is
# needed here.

# Default parser backend (llhttp)
LLHTTP_SRC = src/protocols/http/http1_parser_llhttp.c src/protocols/http/http1_response_parser_llhttp.c \
             vendor/llhttp/llhttp.c vendor/llhttp/api.c vendor/llhttp/http.c

# Optional mbedTLS backend (bring-your-own; mbedTLS is not vendored). The adapter
# now lives in integrations/tls/mbedtls/ (out of the dependency-light core); it still
# builds on POSIX and Windows (its BIO I/O goes through the socket seam). Point
# MBEDTLS_DIR at a source tree (include/ + library/) OR a system prefix (include/ +
# lib/, e.g. `MBEDTLS_DIR=$(brew --prefix mbedtls)`); if unset, the compiler's
# default search paths are used (e.g. MSYS2 /mingw64).
#   make KEEL_TLS=mbedtls [MBEDTLS_DIR=/path]
# `make integration-mbedtls` builds the adapter standalone (integrations/tls/mbedtls/).
ifdef KEEL_TLS
ifeq ($(KEEL_TLS),mbedtls)
  # -Isrc: the adapter includes the internal socket seam ("socket.h").
  # -Iintegrations/tls/mbedtls: its public header <keel_tls_mbedtls.h>.
  CFLAGS  += -Isrc -Iintegrations/tls/mbedtls
  ifdef MBEDTLS_DIR
    CFLAGS  += -I$(MBEDTLS_DIR)/include -I$(MBEDTLS_DIR)/library
    LDFLAGS += -L$(MBEDTLS_DIR)/library -L$(MBEDTLS_DIR)/lib
  endif
  ifdef MBEDTLS_CONFIG_FILE
    CFLAGS += -I$(MBEDTLS_DIR) -DMBEDTLS_CONFIG_FILE='"$(MBEDTLS_CONFIG_FILE)"'
  endif
  LDFLAGS += -lmbedtls -lmbedx509 -lmbedcrypto   # after -lkeel in the link line
  TLS_MBEDTLS_SRC = integrations/tls/mbedtls/tls_mbedtls.c
  TLS_MBEDTLS_OBJ = integrations/tls/mbedtls/tls_mbedtls.o
endif
endif
TLS_MBEDTLS_OBJ ?=

# Optional miniz compression backend: make KEEL_COMPRESS=miniz MINIZ_DIR=/path/to/miniz
ifdef KEEL_COMPRESS
ifeq ($(KEEL_COMPRESS),miniz)
  MINIZ_DIR ?= ../miniz
  # -Iintegrations/codec/miniz: the adapter TUs + examples reach the miniz ADAPTER headers
  # (compress_miniz.h/decompress_miniz.h, now beside the adapter TUs, R3.1/§10.1 P2) via a bare
  # include; -I$(MINIZ_DIR): the external BYO <miniz.h>.
  MINIZ_CFLAGS = -Iintegrations/codec/miniz -I$(MINIZ_DIR) -DMINIZ_NO_ARCHIVE_APIS -DMINIZ_NO_STDIO
  CFLAGS += $(MINIZ_CFLAGS)
  COMPRESS_MINIZ_SRC = integrations/codec/miniz/compress_miniz.c integrations/codec/miniz/decompress_miniz.c
  COMPRESS_MINIZ_OBJ = integrations/codec/miniz/compress_miniz.o integrations/codec/miniz/decompress_miniz.o
endif
endif
COMPRESS_MINIZ_OBJ ?=

# Embedder-supplied flags, appended AFTER every block above so they win over
# Keel's own choices - that is the whole point of a hook. Applied to
# VENDOR_CFLAGS too: the vendored TUs (llhttp, the miniz adapter) are exactly
# where the Windows -O2 wedge was observed, so a hook reaching only CFLAGS
# would have missed it.
# `override`, not a plain +=, because a variable set on make's COMMAND LINE
# beats an ordinary += in the makefile. Keel's own `debug` and `coverage`
# targets recurse with CFLAGS=... LDFLAGS=... on the command line, so without
# override the hooks silently vanish from core compilation and linking while
# still applying to VENDOR_CFLAGS (which those targets do not set). That split
# is worse than losing them outright: under LTO it yields an archive of mixed
# LTO and non-LTO objects, which is exactly the state the hook exists to avoid.
# KEEL_EXTRA_* reaches the sub-make on its own, via MAKEFLAGS.
# Large-file support (KEEL_LFS_DEFS, above) rides the same override, ahead of the hooks.
override CFLAGS        += $(KEEL_LFS_DEFS)
override VENDOR_CFLAGS += $(KEEL_LFS_DEFS)
override CFLAGS        += $(KEEL_EXTRA_CFLAGS)
override VENDOR_CFLAGS += $(KEEL_EXTRA_CFLAGS)
# The build's one allocation alignment (mk/alloc_alignment.mk), on every compile.
override CFLAGS        += $(KEEL_ALLOC_CFLAG)
override LDFLAGS       += $(KEEL_EXTRA_LDFLAGS)

# Per-backend object tree (#280). Objects used to be written beside their sources, at paths that do
# not mention the backend, so `make BACKEND=iocp` followed by a plain `make` recompiled only the few
# TUs whose SOURCES differ and reused the rest, packing objects from two backends into one
# libkeel.a. That produced false test failures (capability negotiation and provider selection fail
# when the compiled-in provider and the loop disagree) and, when both event backends landed in the
# archive, duplicate-symbol link errors. Neither pointed at the real cause.
#
# EVENT_SRC names the backend uniquely (event_winselect / event_iocp / event_epoll / event_kqueue /
# event_poll / event_pollcomp / event_iouring), so it is the natural build id; BACKEND itself is
# empty for each platform's default. KEEL_NO_COMPLETION and COSMO change the shape of the same
# EVENT_SRC, so they discriminate too.
# $(firstword ...): EVENT_SRC is TWO files for the pollcomp backend
# (event_pollcomp.c + event_pollcomp_builtin.c). Without firstword the id became two words, OBJDIR
# expanded to two paths, and every object path was mangled: the build died with
#   No rule to make target `build/event_pollcomp', needed by `libkeel.a'
# on exactly the two jobs that use it. The first file names the backend uniquely on its own.
# The toolchain is part of the build identity, not just the backend. An MSVC object and a MinGW object
# of the same TU are not interchangeable, and the archive path is shared, so without this a
# `make CC=cl` after a `make` would mix the two into one libkeel.a -- the same class of failure as the
# per-backend mixing that #280 fixed, and just as confusing to diagnose. With it, the two toolchains
# keep separate object trees and the KEEL_STAMP rule makes the archive stale when you switch.
KEEL_BUILD_ID = $(basename $(notdir $(firstword $(EVENT_SRC))))$(if $(KEEL_NO_COMPLETION),-nocomp)$(if $(COSMO),-cosmo)$(if $(filter msvc,$(TOOLCHAIN)),-msvc)
OBJDIR = build/$(KEEL_BUILD_ID)
CORE_OBJ = $(CORE_SRC:%.c=$(OBJDIR)/%.o)
LLHTTP_OBJ = $(LLHTTP_SRC:%.c=$(OBJDIR)/%.o)
# NOT named LIB. LIB is MSVC's linker search-path ENVIRONMENT variable (vcvars64 sets it, and
# scripts/msvc-env.sh exports it), and make re-exports any variable it reassigns that also came from
# the environment -- so a makefile `LIB` silently replaces the linker's search path in every recipe and
# an MSVC link fails unable to find the CRT. Verified, not theorised. Same reasoning applies to
# INCLUDE, LINK and CL: never use those as make variable names here.
KEEL_LIB = libkeel.a

all: $(KEEL_LIB)

# The allocation alignment this build uses, where it came from, and what it was checked against.
.PHONY: alloc-alignment
alloc-alignment:
	@echo "KL_ALLOC_ALIGNMENT=$(KEEL_ALLOC_VALUE) platform=$(KEEL_ALLOC_PLATFORM) origin=[$(KEEL_ALLOC_ORIGIN)] allocator-guarantee=$(KEEL_ALLOC_GUARANTEE_EFF) compiler=[$(CC) $(KEEL_EXTRA_CFLAGS)]"
	@echo "configured include directory (put it ahead of include/ when compiling against this source tree): $(KEEL_ALLOC_INCDIR)"
# The value stated for a freestanding target (mk/alloc_alignment.mk), for the UEFI build scripts.
.PHONY: alloc-alignment-of
alloc-alignment-of:
	@echo "$(call keel_fs_alloc_alignment,$(FS_TARGET))$(call keel_fs_alloc_gen,$(call keel_fs_alloc_alignment,$(FS_TARGET)))"

# Include generated dependency files (after default target)
-include $(CORE_OBJ:.o=.d) $(LLHTTP_OBJ:.o=.d)
# The test binaries' own: each suite compiles and links in one step with -MMD -MP, which writes
# tests/<...>/<suite>.d naming the binary as its target. Without these, a change to a test header
# (tests/*.h: the stats probe, mock_tls.h, atomic_flags.h, ...) rebuilt nothing.
-include $(wildcard tests/*.d tests/protocols/*/*.d)

# `ar rcs` REPLACES members of the same name and leaves every other member in place, so archiving a
# different backend's objects over an existing libkeel.a keeps the old backend's event TU: the
# archive ends up with both event_winselect.o and event_iocp.o and the link fails on duplicate
# symbols. Per-backend object directories alone do not prevent that, because the ARCHIVE path is
# shared. Remove it first so each archive is built from exactly one backend's objects (#280).
LIB_OBJ = $(CORE_OBJ) $(LLHTTP_OBJ) $(TLS_MBEDTLS_OBJ) $(COMPRESS_MINIZ_OBJ)

# Objects are compiled against the build's KL_ALLOC_ALIGNMENT; a change of value (another compiler,
# target, flags or KEEL_ALLOC_ALIGNMENT) recompiles them, so every assertion in the archive was
# checked against the value keel_alloc.mk records. The stamp is rewritten only when the value changes.
# FORCE stays: the value is evaluated lazily (so `make clean` never probes), which rules out naming
# the stamp after the value in a prerequisite list, and a value-named stamp would also miss a switch
# BACK to an earlier value whose stamp is older than the objects. Running the rule every time and
# rewriting the file only on a change is what makes the dependency exact.
KEEL_ALLOC_STAMP = $(OBJDIR)/.alloc_alignment
$(KEEL_ALLOC_STAMP): FORCE
	@mkdir -p $(dir $@); v='$(KEEL_ALLOC_CFLAG)'; \
	if [ "$$(cat $@ 2>/dev/null)" != "$$v" ]; then printf '%s\n' "$$v" > $@; fi
$(LIB_OBJ): $(KEEL_ALLOC_STAMP)

# Which backend the CURRENT libkeel.a was archived from. Only one of these exists at a time, so
# switching BACKEND makes the archive out of date even when that backend's objects are already built
# and older than the archive. Without it, build winselect -> build iocp -> build winselect leaves an IOCP
# archive in place: make sees libkeel.a newer than every winselect object and skips the rule, and the
# test run that follows is measuring the wrong backend. Per-backend object directories do not help
# there, because the ARCHIVE path is what is stale (#280).
# The pair check-backend-isolation switches between. Windows has two native backends; on Linux the
# readiness default plus the portable completion double are always available. Override to test others:
#   make check-backend-isolation KEEL_ISOLATION_BACKENDS="iouring poll"
# The backend event TUs, as archive member names. event_ctx.o and event_dispatch.o are part of every
# build and are deliberately NOT in this list.
KEEL_EVENT_TU_RE = ^event_(epoll|kqueue|poll|pollcomp|iouring|winselect|iocp)[.]o$$

ifdef WINDOWS
  KEEL_ISOLATION_BACKENDS ?= winselect iocp
else
  KEEL_ISOLATION_BACKENDS ?= poll pollcomp
endif

KEEL_STAMP = build/.archived-$(KEEL_BUILD_ID)
$(KEEL_STAMP):
	@mkdir -p $(dir $@)
	@rm -f $(dir $@).archived-*
	@touch $@

# $(KEEL_STAMP) is a real prerequisite, not order-only: order-only would never mark the archive out
# of date, which is the whole point. It is therefore excluded from the ar arguments by using
# $(LIB_OBJ) rather than $^.
$(KEEL_LIB): $(KEEL_STAMP) $(LIB_OBJ)
	@rm -f $@ .aarch64/$@   # ar rcs REPLACES same-named members and keeps the rest; start clean
	@# The archive's allocation alignment, for the in-tree integration builds that link it.
	@printf '%s\n' '# Generated with $(KEEL_LIB): the KL_ALLOC_ALIGNMENT it was built with, and the configured' \
	  '# include directory (relative to KEEL_ROOT) that must precede include/.' \
	  'KEEL_ALLOC_CFLAG := -I$$(KEEL_ROOT)/$(KEEL_ALLOC_INCDIR) $(KEEL_ALLOC_CFLAG)' > $(dir $(KEEL_LIB))keel_alloc.mk
	@# Only this value's configured directory survives an archive build: an embedder still pointing at
	@# one made for an earlier value now gets "not configured" instead of a silent mismatch.
	@# Removed: an entry whose name is all digits, that is a directory and that holds
	@# keel/alloc_config.h, other than this value's. Nothing else under the (validated, internal) root.
	@r='$(KEEL_ALLOC_GEN_ROOT)'; case "$$r" in ''|/*|.|..|*..*) echo "refusing to clean '$$r'" >&2; exit 1;; esac; \
	for d in "$$r"/*; do n=$${d##*/}; \
	  case "$$n" in ''|*[!0-9]*) continue;; esac; [ "$$n" = "$(KEEL_ALLOC_VALUE)" ] && continue; \
	  [ -d "$$d" ] && [ ! -L "$$d" ] && [ -f "$$d/keel/alloc_config.h" ] || continue; \
	  rm -rf "$$r/$$n"; done
ifdef COSMO_FAT
	@# Fat cosmocc: use single-arch cosmo ar (not cosmoar which fails with .aarch64/ recursion,
	@# and not macOS ar which creates BSD archives that GNU ld.bfd can't resolve symbols from)
	x86_64-unknown-cosmo-ar rcs $@ $(LIB_OBJ)
	@mkdir -p .aarch64
	@aarch64-unknown-cosmo-ar rcs .aarch64/$@ $(foreach o,$(LIB_OBJ),$(dir $(o)).aarch64/$(notdir $(o)))
else ifdef COSMO
	@# Single-arch cosmo: use the AR passed by the caller (e.g. x86_64-unknown-cosmo-ar)
	$(AR) rcs $@ $(LIB_OBJ)
else
	$(AR_CMD)$@ $(LIB_OBJ)
endif

# $(EXTRA_INC) is an empty-by-default per-target include add-on. Protocol objects reach the substrate
# internal seams (socket.h, stream_io.h, http2_internal.h, ...) via -Isrc and the HTTP-family
# coordination seam (http_internal.h, http_proto_hooks.h, completion_internal.h) via -Isrc/protocols/http.
# Substrate recipes get NEITHER (empty EXTRA_INC), keeping the boundary honest (check-substrate-purity).
# EXTRA_INC (target-specific, never a command-line var) survives builds that OVERRIDE CFLAGS on the
# sub-make command line (debug/asan/coverage), unlike a target-specific `CFLAGS +=`, and portably
# across GNU Make 3.81 (macOS) which does not prefer the more-specific `src/protocols/%.o` pattern.
%.o: %.c
	$(CC) $(CFLAGS) $(EXTRA_INC) -c $(OBJ_OUT)$@ $<

# Library objects live under $(OBJDIR) so two backends cannot share one object path. mkdir -p per
# object keeps the rule independent of any directory-creation ordering.
$(OBJDIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(EXTRA_INC) -c $(OBJ_OUT)$@ $<

src/protocols/%.o: EXTRA_INC = -Isrc -Isrc/protocols/http -Isrc/protocols/http2
$(OBJDIR)/src/protocols/%.o: EXTRA_INC = -Isrc -Isrc/protocols/http -Isrc/protocols/http2

# The lwIP-raw completion backend (integrations/platform/lwip/event_lwip_raw.o +
# lwip_raw_glue.o) is a RUNTIME PROVIDER built next to a STOCK libkeel, NOT compiled into
# the core lib (BACKEND=lwipraw was retired in RC-3). Its object build rules live in
# integrations/platform/lwip/Makefile (loopback-raw), which supplies the BYO lwIP include dirs.

# Vendor code: relaxed warnings. Spelled out per file rather than as a pattern rule because an
# EXPLICIT rule beats a pattern rule in every make version, whereas the more-specific of two
# competing patterns does not on GNU Make 3.81 (macOS); without that the $(OBJDIR)/%.o rule would
# claim these and compile vendor sources with -Werror.
$(OBJDIR)/vendor/llhttp/llhttp.o: vendor/llhttp/llhttp.c
	@mkdir -p $(dir $@)
	$(CC) $(VENDOR_CFLAGS) -c $(OBJ_OUT)$@ $<
$(OBJDIR)/vendor/llhttp/api.o: vendor/llhttp/api.c
	@mkdir -p $(dir $@)
	$(CC) $(VENDOR_CFLAGS) -c $(OBJ_OUT)$@ $<
$(OBJDIR)/vendor/llhttp/http.o: vendor/llhttp/http.c
	@mkdir -p $(dir $@)
	$(CC) $(VENDOR_CFLAGS) -c $(OBJ_OUT)$@ $<

# The in-tree paths stay defined: fuzz, freestanding and the smoke targets build vendor objects
# beside their sources, and those builds are not backend-varying.
vendor/llhttp/llhttp.o: vendor/llhttp/llhttp.c
	$(CC) $(VENDOR_CFLAGS) -c $(OBJ_OUT)$@ $<
vendor/llhttp/api.o: vendor/llhttp/api.c
	$(CC) $(VENDOR_CFLAGS) -c $(OBJ_OUT)$@ $<
vendor/llhttp/http.o: vendor/llhttp/http.c
	$(CC) $(VENDOR_CFLAGS) -c $(OBJ_OUT)$@ $<

# Examples
EXAMPLES = examples/hello_server examples/rest_api_server examples/middleware \
           examples/static_files examples/streaming examples/body_readers \
           examples/websocket_server examples/websocket_client \
           examples/async examples/thread_pool \
           examples/h2_server examples/h2_client \
           examples/client examples/async_client examples/async_thread_pool \
           examples/custom_allocator examples/custom_socket_provider \
 examples/url_parser \
           examples/sse examples/streaming_client examples/timer \
           examples/redirect_client \
           examples/unix_socket_server

# proxy_client is POSIX-only: the Keel half is portable, but the example is
# self-contained and its local target-server + CONNECT-relay harness is written
# straight against BSD sockets (sys/socket.h, poll, read/write/close on int fds),
# which MinGW does not provide. Excluded on Windows rather than carrying a Winsock
# rewrite of demo scaffolding; the proxy code paths it exercises are covered on
# Windows by the client suites.
ifneq ($(WINDOWS),1)
EXAMPLES += examples/proxy_client
endif

examples/%: examples/%.c $(KEEL_LIB)
	$(CC) $(CFLAGS) -o $@ $< $(LD_SEP) $(LD_KEEL) $(LDFLAGS)

# The async examples under clients that hang up early, and a shutdown with work queued
# (tools/smoke_examples_async.sh). The -asan variant rebuilds everything with sanitizers, where the
# smoke is a lifetime check of the examples' two-owner contexts.
smoke-examples-async: examples/async examples/thread_pool examples/async_thread_pool
	sh tools/smoke_examples_async.sh

smoke-examples-async-asan:
	$(MAKE) clean
	$(MAKE) debug
	$(MAKE) CFLAGS="$(DEBUG_CFLAGS)" LDFLAGS="$(DEBUG_LDFLAGS)" examples/async examples/thread_pool examples/async_thread_pool
	sh tools/smoke_examples_async.sh

.PHONY: smoke-examples-async smoke-examples-async-asan

# TLS example: only built when KEEL_TLS=mbedtls
ifeq ($(KEEL_TLS),mbedtls)
EXAMPLES += examples/tls_server examples/tls_client
endif

# Compression example: only built when KEEL_COMPRESS=miniz
ifeq ($(KEEL_COMPRESS),miniz)
EXAMPLES += examples/compress_server examples/decompress_client
endif

examples: $(EXAMPLES)

# Tests: relax pedantic warnings triggered by utest.h vendor macros
# test_iocp_engine.c requires the IOCP backend (asserts COMPLETION caps +
# kl_internal_socket_provider_iocp); exclude by default, add back only for that backend.
# Discovery is recursive over the protocol test dirs (one family level deep, no `**`
# needed; make-3.81-safe). Tests follow the ownership of the impl they exercise
# (docs/archive/freezes/protocols_restructure_freeze.md §9).
TEST_SRC = $(filter-out tests/test_iocp_engine.c tests/test_unix_socket_node_win.c tests/test_ctrl_handler_win.c tests/test_iouring_sqe_fail.c tests/test_iouring_retire.c, $(wildcard tests/test_*.c tests/protocols/*/test_*.c))
ifeq ($(BACKEND),iocp)
  TEST_SRC += tests/test_iocp_engine.c
endif
# test_datagram_public.c drives a scripted COMPLETION mock (a KL_EVENT_CAP_COMPLETION loop +
# kl_internal_comp_post_dgram_*) with no readiness path; the KEEL_NO_COMPLETION build stubs those entry points
# to abort() (completion_absent.c), so these completion-axis tests cannot run there; exclude them
# (mirrors the readiness-adapting test_datagram_live, which DOES run under KEEL_NO_COMPLETION).
ifdef KEEL_NO_COMPLETION
  TEST_SRC := $(filter-out tests/test_datagram_public.c tests/test_stream_single_shot.c \
                           tests/test_watcher_aba.c, $(TEST_SRC))
endif
TEST_BIN = $(TEST_SRC:.c=)

# Curated-suite resolver (§9.4/§9.5): map a BARE suite name to its source wherever it lives
# (flat tests/ or nested tests/protocols/<fam>/), then derive the platform binary WITH $(EXE).
# Keeps the curated suite-name lists stable while the binaries resolve to nested paths and carry the
# correct Windows extension. Fail-loud: the resolver requires EXACTLY ONE source, so a misspelled/
# stale suite name cannot silently drop coverage and a duplicate basename cannot build an ambiguous
# target: zero matches -> unknown-suite error; >1 -> ambiguity error; one -> the binary.
# Resolves against the FILESYSTEM ($(wildcard ...)), NOT the config-filtered $(TEST_SRC): a curated set
# legitimately names suites a given config excludes from the default `make test` (e.g. iocp_engine is
# absent unless BACKEND=iocp), and a curated BIN var is expanded at PARSE time via its target's
# prerequisites; filtering by TEST_SRC would false-error every build. This matches the original
# `addprefix` behavior (which never filtered by config), now with path resolution + fail-loud checks.
test_src_for = $(wildcard tests/test_$(1).c tests/protocols/*/test_$(1).c)
test_bin_for = $(patsubst %.c,%$(EXE),$(if $(call test_src_for,$(1)),$(if $(word 2,$(call test_src_for,$(1))),$(error curated test suite '$(1)' is ambiguous: $(call test_src_for,$(1))),$(call test_src_for,$(1))),$(error curated test suite '$(1)' is unknown: no tests/test_$(1).c or tests/protocols/*/test_$(1).c)))

# Per-platform test-network helpers (net_compat_posix.c / net_compat_win.c),
# linked into every test binary. Under $(OBJDIR) for the same reason library objects are:
# two toolchains must not share one object path. It used to build in-tree via the generic
# %.o rule, so switching between `make` and `make CC=cl` silently relinked a stale object
# of the wrong ABI (MinGW -fstack-protector-strong leaves __stack_chk_fail unresolved
# against the MSVC CRT).
TEST_COMPAT_OBJ = $(TEST_COMPAT_SRC:%.c=$(OBJDIR)/%.o)
# Keep the compat .o from being auto-deleted as a pattern-rule intermediate
# (it's a prerequisite of the tests/% pattern rule, so Make would otherwise
# rebuild it on every invocation).
.SECONDARY: $(TEST_COMPAT_OBJ)

# A test may need to know that its loop is io_uring, which shares its caps and provider ops with other
# completion backends, or kqueue, which shares them with the other readiness backends. Test objects
# only: the library is compiled without it.
TEST_BACKEND_DEF := $(if $(filter src/event_iouring.c,$(EVENT_SRC)),-DKEEL_TEST_BACKEND_IOURING) \
                    $(if $(filter src/event_kqueue.c,$(EVENT_SRC)),-DKEEL_TEST_BACKEND_KQUEUE)

tests/%: tests/%.c $(KEEL_LIB) $(TEST_COMPAT_OBJ)
	$(CC) $(CFLAGS) $(TEST_BACKEND_DEF) -Wno-pedantic -Wno-sign-compare -Wno-unused-result -Itests -Ivendor -Isrc -Isrc/protocols/http -Isrc/protocols/http2 -Isrc/protocols/websocket -o $@ $< $(LD_SEP) $(TEST_COMPAT_OBJ) $(LD_KEEL) $(LDFLAGS)

# io_uring L2 SQ-exhaustion regression (excluded from the default wildcard; enrolled in
# IOURING_TEST_SUITES, so only built under BACKEND=iouring). Links a -DKEEL_IOURING_TEST_HOOKS copy of
# the io_uring backend AHEAD of libkeel.a: as a direct object it defines every event_iouring symbol,
# so the archive's non-hooked member is never pulled (no duplicate), and the hooked iou_sqe()
# (deterministic SQ-exhaustion) is the one exercised.
tests/test_iouring_sqe_fail: tests/test_iouring_sqe_fail.c $(KEEL_LIB) $(TEST_COMPAT_OBJ)
	$(CC) $(CFLAGS) -DKEEL_IOURING_TEST_HOOKS -c -o tests/event_iouring_hooked.o src/event_iouring.c
	$(CC) $(CFLAGS) -Wno-pedantic -Wno-sign-compare -Wno-unused-result -Itests -Ivendor -Isrc -Isrc/protocols/http -Isrc/protocols/http2 -Isrc/protocols/websocket -o $@ $< tests/event_iouring_hooked.o $(TEST_COMPAT_OBJ) $(LD_SEP) $(LD_KEEL) $(LDFLAGS)

# io_uring loop-close retirement (excluded from the default wildcard; enrolled in IOURING_TEST_SUITES).
# Links its own -DKEEL_IOURING_TEST_HOOKS copy of the backend, as test_iouring_sqe_fail does, for the
# retirement perturbations (lost cancels, injected EINTR, refused submissions) and its record.
tests/test_iouring_retire: tests/test_iouring_retire.c $(KEEL_LIB) $(TEST_COMPAT_OBJ)
	$(CC) $(CFLAGS) -DKEEL_IOURING_TEST_HOOKS -c -o tests/event_iouring_hooked_retire.o src/event_iouring.c
	$(CC) $(CFLAGS) -Wno-pedantic -Wno-sign-compare -Wno-unused-result -Itests -Ivendor -Isrc -Isrc/protocols/http -Isrc/protocols/http2 -Isrc/protocols/websocket -o $@ $< tests/event_iouring_hooked_retire.o $(TEST_COMPAT_OBJ) $(LD_SEP) $(LD_KEEL) $(LDFLAGS)

# A failed start restores the signal handlers it installed. Links a -DKEEL_HTTP_SERVER_TEST_HOOKS
# copy of the server ahead of libkeel.a (as test_iouring_sqe_fail does the io_uring backend), whose
# hook makes the readiness accept path fail to start.
tests/test_server_start_fail: tests/test_server_start_fail.c $(KEEL_LIB) $(TEST_COMPAT_OBJ)
	$(CC) $(CFLAGS) -DKEEL_HTTP_SERVER_TEST_HOOKS -Isrc -Isrc/protocols/http -c -o tests/http_server_hooked.o src/protocols/http/http_server.c
	$(CC) $(CFLAGS) -Wno-pedantic -Wno-sign-compare -Wno-unused-result -Itests -Ivendor -Isrc -Isrc/protocols/http -Isrc/protocols/http2 -Isrc/protocols/websocket -o $@ $< tests/http_server_hooked.o $(TEST_COMPAT_OBJ) $(LD_SEP) $(LD_KEEL) $(LDFLAGS)

# The console control handler cannot stop a server its caller has freed (Windows only; enrolled in
# WIN_TEST_SUITES and WIN_IOCP_TEST_SUITES, excluded from the POSIX wildcard). Links a -DKEEL_HTTP_SERVER_PLAT_TEST_HOOKS copy
# of http_server_plat_win.c ahead of libkeel.a (as test_server_start_fail does the server), which
# exposes the handler and a hook it calls while it holds the server.
CTRL_HOOKED_OBJ = $(OBJDIR)/tests/http_server_plat_win_hooked.o
tests/test_ctrl_handler_win$(EXE): tests/test_ctrl_handler_win.c src/protocols/http/http_server_plat_win.c $(KEEL_LIB) $(TEST_COMPAT_OBJ)
	@mkdir -p $(OBJDIR)/tests
	$(CC) $(CFLAGS) -DKEEL_HTTP_SERVER_PLAT_TEST_HOOKS -Isrc -Isrc/protocols/http -Isrc/protocols/http2 -c $(OBJ_OUT)$(CTRL_HOOKED_OBJ) src/protocols/http/http_server_plat_win.c
	$(CC) $(CFLAGS) $(CC_FORCE_INC)win_prelude.h $(CC_TEST_RELAX) -Itests -Ivendor -Isrc -Isrc/protocols/http -Isrc/protocols/http2 -Isrc/protocols/websocket $(TEST_OBJ_TMP) $(EXE_OUT)$@ $< $(LD_SEP) $(CTRL_HOOKED_OBJ) $(TEST_COMPAT_OBJ) $(LD_KEEL) $(LDFLAGS)

# The IOCP engine suite (BACKEND=iocp only). Links a -DKEEL_IOCP_TEST_HOOKS copy of the IOCP backend
# ahead of libkeel.a (as smoke_iocp does): its hooks lower the per-call send cap and TransmitFile
# chunk, so a send completes part-way on a small buffer, and report a send op's kernel state, so the
# cancel-versus-partial-send interleavings are placed exactly.
IOCP_ENGINE_HOOKED_OBJ = $(OBJDIR)/tests/event_iocp_engine_hooked.o
tests/test_iocp_engine$(EXE): tests/test_iocp_engine.c src/event_iocp.c $(KEEL_LIB) $(TEST_COMPAT_OBJ)
	@mkdir -p $(OBJDIR)/tests
	$(CC) $(CFLAGS) -DKEEL_IOCP_TEST_HOOKS -c $(OBJ_OUT)$(IOCP_ENGINE_HOOKED_OBJ) src/event_iocp.c
	$(CC) $(CFLAGS) $(CC_FORCE_INC)win_prelude.h $(CC_TEST_RELAX) -Itests -Ivendor -Isrc -Isrc/protocols/http -Isrc/protocols/http2 -Isrc/protocols/websocket $(TEST_OBJ_TMP) $(EXE_OUT)$@ $< $(LD_SEP) $(IOCP_ENGINE_HOOKED_OBJ) $(TEST_COMPAT_OBJ) $(LD_KEEL) $(LDFLAGS)

# The SIGTERM/SIGINT handler cannot stop a server its caller has freed (POSIX only: never in the
# Windows suite lists). Links a -DKEEL_HTTP_SERVER_PLAT_TEST_HOOKS copy of http_server_plat_posix.c
# ahead of libkeel.a (as test_server_start_fail does the server), which exposes the handler and a
# hook it calls once it has loaded the server.
tests/test_signal_handler_posix: tests/test_signal_handler_posix.c src/protocols/http/http_server_plat_posix.c $(KEEL_LIB) $(TEST_COMPAT_OBJ)
	@mkdir -p $(OBJDIR)/tests
	$(CC) $(CFLAGS) -DKEEL_HTTP_SERVER_PLAT_TEST_HOOKS -Isrc -Isrc/protocols/http -c -o $(OBJDIR)/tests/http_server_plat_posix_hooked.o src/protocols/http/http_server_plat_posix.c
	$(CC) $(CFLAGS) -Wno-pedantic -Wno-sign-compare -Wno-unused-result -Itests -Ivendor -Isrc -Isrc/protocols/http -o $@ $< $(OBJDIR)/tests/http_server_plat_posix_hooked.o $(TEST_COMPAT_OBJ) $(LD_SEP) $(LD_KEEL) $(LDFLAGS)

test: $(TEST_BIN)
	@failed=0; \
	for t in $(TEST_BIN); do \
		echo "--- $$t ---"; \
		./$$t || failed=1; \
	done; \
	if [ $$failed -eq 1 ]; then echo "SOME TESTS FAILED"; exit 1; fi

# Windows unit-test subset (see docs/phase6_winsock_design.md Part C). 71 of the
# 105 suites run on the Windows runner. Tier 1: platform-neutral logic. Tier 2:
# socket/thread runtime (select/Winsock/winpthreads). Tier 3: suites whose POSIX
# network idioms (<sys/socket.h> etc., socketpair/pipe/close/read/write/fcntl/poll)
# are routed through tests/net_compat.h, including the mock-TLS suites (tls,
# tls_integration, peer_cert), which exercise the TLS server/client integration
# against an in-test mock KlTls and need no mbedTLS.
#
# What is still not listed, and why. Genuinely POSIX-only: unix_socket (SO_PEERCRED).
# Still not listed:
#   udp_cmsg      - tests src/udp_cmsg.h, the POSIX-only helper. Windows has the separate
#                   udp_cmsg_win.c, so the gap is a NEW Windows-side suite, not a port of this one.
#   datagram_live - now COMPILES on Windows (its includes are routed and its cmsg oracle is
#                   correctly guarded), but stays out: it is a live-networking suite whose RX TOS
#                   behaviour is host-dependent. recv_tos_capture_verifies passed here and FAILED
#                   on the GitHub runner, which delivers a TOS that is neither the sent mark nor
#                   the -1 sentinel. Root cause is #276 (the send never marks, because Windows
#                   leaves KL_DGRAM_CAP_TOS ungranted). Enrol it once #276 is fixed, not before.
# stream_transport runs on the Windows select() backend only: it builds its own readiness accept loop, so it is
# readiness-by-construction like event / event_ctx / socket_provider.
# Needs real work: dns_resolver, which links against kl_socket_provider_posix (absent on
# Windows) and wants a Windows-native mock-UDP-nameserver + hosts/resolv.conf harness; it is
# covered here meanwhile by smoke-dns.
# (The real mbedTLS backend is validated separately by `make KEEL_TLS=mbedtls smoke-tls`;
# mbedTLS is BYO and stays out of CI.)
WIN_TEST_SUITES = allocator allocator_validate alpn anon_pipe async atomic_lock_free cloexec completion_output http2_tls_positive_control http_tls_positive_discard ctrl_handler_win http_stream_relay stream_termination stream_fail platform_random fd_type_convention compress compress_bounded compress_vtable connect_op cross_module \
                   datagram_batch completion_life datagram_multicast datagram_open datagram_ops_vtable \
                   datagram_public datagram_socket decompress dgram_close dgram_core dgram_recv \
                   dgram_recv_classify dgram_send dgram_slots drain error event_hangup event event_caps event_ctx event_fairness \
                   event_provider event_provider_vtable file_io http1_chunked http1_parser \
                   http1_parser_vtable http1_response_parser http2 http2_client http2_client_hostname_fail \
                   http2_client_vtable http2_overflow http_async http_body_limit http_server_body_limit http_body_reader http_body_reader_vtable \
                   http_client http_client_free_in_done http_client_happy_eyeballs http_client_hostname_fail http_client_pool \
                   http_client_alloc_sizes http_client_deadline http_client_backpressure http_client_eof http_client_proxy http_client_stream http_connection http_cors http_integration \
                   http_multipart_stream http_overflow http_proto_hooks http_redirect http_request \
                   http_response http_router http_router_sealed http_server_integration http_server_state http_server_stats \
                   http_split_request http_body_complete http_request_frame http_body_truncated http_dispatch_carry http_end_keepalive http_sse http_suspend_hangup http_stream_begin_suspended http_response_commit http_access_log http_response_headers http2_response_headers http_tls http_tls_positive_control io_status kl_cstr kl_cstr_builtin listener loop_teardown peer_addr peer_cert pipe_stream \
                   dns_ns_select proxy_protocol read_flow_control reject_drain resolver_cache resolver_vtable sockaddr \
                   socket_provider socket_provider_vtable socket_runtime socket_runtime_first_use stream stream_close stream_close_live stream_read stream_transport stream_writable \
                   thread_pool timeout timer tls tls_client_split tls_integration tls_vtable transport_public \
                   unix_socket_node_win url version wakeup watcher_aba watcher_failure websocket websocket_client \
                   websocket_client_hostname_fail websocket_overflow websocket_client_peer websocket_split_frames ws_tls_positive_control ws_tls_terminal_clock ws_server_close
WIN_TEST_BIN = $(foreach s,$(WIN_TEST_SUITES),$(call test_bin_for,$(s)))

# Windows IOCP backend (BACKEND=iocp) test subset. Mirrors the Completion (io_uring) unit-suite
# job: the suites here run DIRECTLY over the completion backend, not just transitively through the
# HTTP smokes. The list is the intersection of WIN_TEST_SUITES (runs on Windows) and
# IOURING_TEST_SUITES (vetted against a completion backend), minus the exclusions below; every
# member was confirmed to pass twice in a row over IOCP before being enrolled.
#
# stream_single_shot is a BARE-stream test (raw kl_internal_comp_post_recv/_send + drain, no HTTP connection
# driver), so it validates the IOCP single-shot completion contract natively; it skips on a
# readiness build. test_event_caps is a *readiness*-backend suite (it asserts READINESS caps), so it
# runs in the Windows select()/POSIX jobs, NOT here.
#
# EXCLUDED, and why:
# (wakeup and http_client were excluded for #265; both are fixed and enrolled below.)
#   http_integration- the #267 segfault that excluded it is fixed, and 31 of its 32 cases are now
#                     solid on IOCP (streaming_mid_stream_early_exit[_on_error] were the last two,
#                     fixed with #270). post_413 is the only one left: 0 failures in 20 ISOLATED
#                     runs, but 3 of 8 runs of the full suite, so it is contention-sensitive rather
#                     than broken. Enrolling the suite today would buy two cases of coverage at the
#                     price of a ~37% flaky CI job. Tracked separately; enrol when that clears.
# Enrol each as its fix lands, rather than widening the list past what actually passes.
WIN_IOCP_TEST_SUITES = allocator allocator_validate alpn anon_pipe async atomic_lock_free cloexec completion_output http2_tls_positive_control http_tls_positive_discard ctrl_handler_win http_stream_relay stream_termination stream_fail platform_random fd_type_convention compress compress_bounded compress_vtable connect_op \
                        cross_module datagram_batch completion_life datagram_multicast datagram_open \
                        datagram_ops_vtable datagram_public datagram_socket decompress dgram_close \
                        dgram_core dgram_recv dgram_recv_classify dgram_send dgram_slots drain error event_fairness event_hangup \
                        event_provider event_provider_vtable file_io http1_chunked http1_parser \
                        http1_parser_vtable http1_response_parser http2 http2_client \
                        http2_client_hostname_fail http2_client_vtable http2_overflow http_async \
                        http_body_limit http_server_body_limit http_body_reader http_body_reader_vtable http_client http_client_free_in_done http_client_happy_eyeballs \
                        http_client_hostname_fail http_client_pool http_client_alloc_sizes http_client_deadline http_client_backpressure http_client_eof http_client_proxy http_client_stream \
                        http_connection http_cors http_multipart_stream http_overflow http_proto_hooks \
                        http_redirect http_request http_response http_router http_router_sealed http_server_integration \
                        http_server_state http_server_stats http_split_request http_body_complete http_request_frame http_body_truncated http_dispatch_carry http_end_keepalive http_sse http_suspend_hangup http_stream_begin_suspended http_response_commit http_access_log http_response_headers http2_response_headers http_tls http_tls_positive_control io_status iocp_engine kl_cstr \
                        kl_cstr_builtin listener loop_teardown peer_addr peer_cert pipe_stream proxy_protocol read_flow_control \
                        reject_drain resolver_cache resolver_vtable sockaddr socket_provider_vtable socket_runtime socket_runtime_first_use stream \
                        stream_close stream_close_live stream_read stream_single_shot stream_writable thread_pool timeout timer tls \
                        tls_integration tls_vtable transport_public url version wakeup watcher_aba watcher_failure websocket \
                        websocket_client websocket_client_hostname_fail websocket_overflow websocket_client_peer websocket_split_frames ws_tls_positive_control ws_tls_terminal_clock ws_server_close
WIN_IOCP_TEST_BIN = $(foreach s,$(WIN_IOCP_TEST_SUITES),$(call test_bin_for,$(s)))

# The MSVC suite set is DERIVED from WIN_TEST_SUITES minus documented exclusions, not curated
# separately. A new Windows suite is therefore enrolled in MSVC coverage by default; keeping it out
# takes an explicit entry below with a reason. The invariant: any Windows semantic suite that does
# not test a compiler/toolchain-specific path runs under BOTH MinGW and MSVC.
#
# (was: harnesses that included <pthread.h> directly.) All of them now use the PAL thread seam
# src/platform_thread.h, so the list is empty. It stays here as the named home for a future
# exclusion of this kind -- and as the record that the migration completed rather than stalled.
MSVC_EXCLUDE_PTHREAD =
#
# (was: tests that hand a fabricated descriptor to a CRT call, which the UCRT answered by
# TERMINATING the process where POSIX returns EBADF.) tests/net_compat_win.c now installs a
# no-op invalid-parameter handler before the first test, so the CRT reports through errno like
# every other platform, and the list is empty.
MSVC_EXCLUDE_UCRT =
#
# MSVC 19.44 internal compiler error (C1001, compiler file p2/main.cpp) on this TU, at every
# optimisation level including /Od and under both /std:c11 and /std:c17. A compiler defect, not a
# Keel one: the compiler crashes rather than rejecting the code. Revisit on a newer toolset.
MSVC_EXCLUDE_ICE = http2
#
MSVC_EXCLUDE = $(MSVC_EXCLUDE_PTHREAD) $(MSVC_EXCLUDE_UCRT) $(MSVC_EXCLUDE_ICE)
# Derive from the suite set for the backend actually being built: IOCP is a completion engine
# with its own eligible set (WIN_IOCP_TEST_SUITES), not the readiness one.
MSVC_BASE_SUITES = $(if $(filter iocp,$(BACKEND)),$(WIN_IOCP_TEST_SUITES),$(WIN_TEST_SUITES))
MSVC_TEST_SUITES ?= $(filter-out $(MSVC_EXCLUDE),$(MSVC_BASE_SUITES))

# On Windows the test binaries need the `.exe` suffix and the win_prelude.h
# force-include (utest.h QueryPerformanceCounter clash). POSIX builds fall through
# to the extension-less `tests/%` rule above, so `test-win` also runs natively as
# a subset sanity check.
ifeq ($(WINDOWS),1)
tests/test_%$(EXE): tests/test_%.c $(KEEL_LIB) $(TEST_COMPAT_OBJ)
	@mkdir -p $(OBJDIR)/tests
	$(CC) $(CFLAGS) $(CC_FORCE_INC)win_prelude.h $(CC_TEST_RELAX) -Itests -Ivendor -Isrc -Isrc/protocols/http -Isrc/protocols/http2 -Isrc/protocols/websocket $(TEST_OBJ_TMP) $(EXE_OUT)$@ $< $(LD_SEP) $(TEST_COMPAT_OBJ) $(LD_KEEL) $(LDFLAGS)
# Nested protocol tests (§9): the flat `tests/test_%$(EXE)` rule can't match `tests/protocols/...`,
# so mirror it for the nested `.exe` targets (POSIX uses the extension-less `tests/%` rule above).
tests/protocols/%$(EXE): tests/protocols/%.c $(KEEL_LIB) $(TEST_COMPAT_OBJ)
	@mkdir -p $(OBJDIR)/tests
	$(CC) $(CFLAGS) $(CC_FORCE_INC)win_prelude.h $(CC_TEST_RELAX) -Itests -Ivendor -Isrc -Isrc/protocols/http -Isrc/protocols/http2 -Isrc/protocols/websocket $(TEST_OBJ_TMP) $(EXE_OUT)$@ $< $(LD_SEP) $(TEST_COMPAT_OBJ) $(LD_KEEL) $(LDFLAGS)
endif

# Native MSVC (CC=cl). See docs/build.md; the supported invocation is:
#
#     source scripts/msvc-env.sh
#     make CC=cl test-msvc
#
# DERIVED from the backend-appropriate Windows suite set (above), not curated: every Windows suite
# runs under MSVC unless an exclusion list names it with a reason. These are ordinary Keel suites,
# so the same sources also run under GCC/MinGW and the set cannot drift into MSVC-only test code.
# test_bin_for (not a hand-rolled tests/test_$(s) path) so tests/protocols/ suites can enrol.
MSVC_TEST_BIN = $(foreach s,$(MSVC_TEST_SUITES),$(call test_bin_for,$(s)))

test-msvc: $(MSVC_TEST_BIN)
	@sh tools/run_suites.sh "MSVC" "$(ISOLATED_SUITES)" $(MSVC_TEST_BIN)

# A native MSVC build must not drag in a MinGW runtime: that is the whole point for a consumer that
# builds its stack with cl. Checks the actual import table of a linked executable rather than trusting
# the flags, because a stray -lgcc or a MinGW-built object would show up here and nowhere else.
# A PUBLIC-API-ONLY consumer, built with no -Isrc. The test suites in test-msvc link against the
# archive too, but they reach internal headers, so they cannot answer a consumer's actual question:
# is the installed surface sufficient, compiled by cl, linked against a lib.exe archive? This is the
# acceptance property OTTO cares about, reduced to something Keel can run in its own CI.
MSVC_CONSUMER_BIN = build/msvc-consumer$(EXE)

check-msvc-consumer: $(KEEL_LIB)
	@mkdir -p build $(OBJDIR)/tests
	$(CC) $(CFLAGS) $(TEST_OBJ_TMP) $(EXE_OUT)$(MSVC_CONSUMER_BIN) tools/msvc_consumer.c $(LD_SEP) $(LD_KEEL) $(LD_THREAD) $(LDFLAGS)
	@./$(MSVC_CONSUMER_BIN)
# The MSVC set is derived (see MSVC_TEST_SUITES above); this makes that stay true. Passes both
# backend base sets, because the select() and IOCP backends derive from different Windows suite lists and a
# contract that only holds for the default backend is not a contract. The exclusion lists go
# through too, so the gate can tell "excluded on purpose" from "quietly missing".
check-msvc-parity:
	@MAKEFILE="$(firstword $(MAKEFILE_LIST))" sh tools/check_msvc_parity.sh --selftest
	@$(MAKE) --no-print-directory check-msvc-parity-one
	@$(MAKE) --no-print-directory check-msvc-parity-one BACKEND=iocp

# One backend per invocation, because MSVC_TEST_SUITES derives from the backend being built.
# ENROLLED_CUR is that variable ITSELF, not a re-derivation, so a command-line or environment
# override of it (it is ?=) shows up as a violation instead of being quietly reproduced.
check-msvc-parity-one:
	@LABEL="$(if $(filter iocp,$(BACKEND)),iocp,winselect)" \
	  BASE_CUR="$(MSVC_BASE_SUITES)" ENROLLED_CUR="$(MSVC_TEST_SUITES)" \
	  BASE_WSAPOLL="$(WIN_TEST_SUITES)" BASE_IOCP="$(WIN_IOCP_TEST_SUITES)" \
	  EXCL_ALL="$(MSVC_EXCLUDE)" MSVC_EXCLUDE_PTHREAD="$(MSVC_EXCLUDE_PTHREAD)" \
	  MSVC_EXCLUDE_UCRT="$(MSVC_EXCLUDE_UCRT)" MSVC_EXCLUDE_ICE="$(MSVC_EXCLUDE_ICE)" \
	  MAKEFILE="$(firstword $(MAKEFILE_LIST))" sh tools/check_msvc_parity.sh

# An exclusion that has quietly become runnable should not stay an exclusion. Opt-in rather than
# part of the gate: it BUILDS AND RUNS each excluded suite, needs a sourced MSVC environment, and
# a UCRT fast-fail or a compiler ICE is not something to discover inside a lint. Run it when a
# toolchain moves; if a suite passes here, drop it from its list.
audit-msvc-exclusions:
	@echo "auditing $(words $(MSVC_EXCLUDE)) excluded suite(s) against the current toolchain:"; \
	freed=""; still=0; \
	for b in $(foreach x,$(MSVC_EXCLUDE),$(call test_bin_for,$(x))); do \
	  s=$$(basename "$$b" | sed -e "s/^test_//" -e "s/$(EXE)$$//"); \
	  if $(MAKE) -s CC=cl "$$b" >/dev/null 2>&1 && "./$$b" >/dev/null 2>&1; then \
	    echo "  NOW PASSES: $$s  (remove it from its MSVC_EXCLUDE_* list)"; freed="$$freed $$s"; \
	  else echo "  still excluded: $$s"; still=$$((still+1)); fi; \
	done; \
	if [ -n "$$freed" ]; then echo "audit-msvc-exclusions: FAIL -$$freed can be re-enrolled"; exit 1; fi; \
	echo "audit-msvc-exclusions: OK ($$still exclusion(s) still necessary)"

check-msvc-no-mingw: $(MSVC_TEST_BIN)
	@bad=0; \
	for t in $(MSVC_TEST_BIN); do \
		deps=$$(dumpbin /nologo /dependents "$$t" 2>/dev/null | tr "A-Z" "a-z"); \
		if [ -z "$$deps" ]; then echo "check-msvc-no-mingw: dumpbin unavailable (source scripts/msvc-env.sh)"; exit 1; fi; \
		for dll in libgcc libwinpthread libstdc++ msys- cygwin1 libatomic; do \
			if echo "$$deps" | grep -q "$$dll"; then echo "$$t depends on $$dll"; bad=1; fi; \
		done; \
	done; \
	if [ $$bad -eq 1 ]; then echo "check-msvc-no-mingw: FAILED (MinGW runtime dependency)"; exit 1; fi; \
	echo "check-msvc-no-mingw: OK ($(words $(MSVC_TEST_BIN)) binaries, no MinGW runtime imports)"
test-win: $(WIN_TEST_BIN)
	@sh tools/run_suites.sh "WINDOWS" "$(ISOLATED_SUITES)" $(WIN_TEST_BIN)


test-win-iocp: $(WIN_IOCP_TEST_BIN)
	@sh tools/run_suites.sh "WINDOWS IOCP" "$(ISOLATED_SUITES)" $(WIN_IOCP_TEST_BIN)

# Plaintext TCP link + roundtrip smoke test: the cross-platform link gate
# (the Windows CI runs this to prove the TCP core links and serves). Standalone
# (not a utest suite), so it needs -lpthread explicitly (Windows LDFLAGS omits it).
SMOKE_BIN = tests/protocols/http/smoke_tcp$(EXE)
smoke-tcp: $(SMOKE_BIN)
	./$(SMOKE_BIN)
$(SMOKE_BIN): tests/protocols/http/smoke_tcp.c $(KEEL_LIB)
	$(CC) $(CFLAGS) -o $@ $< $(LD_SEP) $(LD_KEEL) $(LD_THREAD) $(LDFLAGS)

# End-to-end HTTP-over-IOCP roundtrip (Windows, BACKEND=iocp). The runtime gate for
# the completion connection driver; build libkeel with BACKEND=iocp first so the
# server runs on the IOCP completion loop. Links a -DKEEL_IOCP_TEST_HOOKS copy of the IOCP
# backend AHEAD of libkeel.a (as a direct object it defines every event_iocp symbol, so the
# archive's member is never pulled): only that copy reads KEEL_IOCP_TF_CHUNK, which the smoke sets
# to exercise the chunked TransmitFile path. The library never reads it.
SMOKE_IOCP_BIN = tests/smoke_iocp$(EXE)
smoke-iocp: $(SMOKE_IOCP_BIN)
	./$(SMOKE_IOCP_BIN)
$(SMOKE_IOCP_BIN): tests/smoke_iocp.c src/event_iocp.c $(KEEL_LIB)
	$(CC) $(CFLAGS) -DKEEL_IOCP_TEST_HOOKS -c -o tests/event_iocp_hooked.o src/event_iocp.c
	$(CC) $(CFLAGS) -o $@ $< tests/event_iocp_hooked.o $(LD_SEP) $(LD_KEEL) $(LD_THREAD) $(LDFLAGS)

# TLS-over-IOCP roundtrip (Windows, BACKEND=iocp) via the identity mock TLS: runtime
# gate for event_iocp.c's IOCP-specific TLS mechanics (KL_IOCP_TLS_RECV, feed-in-drain,
# overlapped ciphertext WSASend). No mbedTLS needed.
SMOKE_IOCP_TLS_BIN = tests/smoke_iocp_tls$(EXE)
smoke-iocp-tls: $(SMOKE_IOCP_TLS_BIN)
	./$(SMOKE_IOCP_TLS_BIN)
$(SMOKE_IOCP_TLS_BIN): tests/smoke_iocp_tls.c $(KEEL_LIB)
	$(CC) $(CFLAGS) -o $@ $< $(LD_SEP) $(LD_KEEL) $(LD_THREAD) $(LDFLAGS)

# Async/thread-pool over IOCP (Windows, BACKEND=iocp): runtime gate for the IOCP watcher
# relay (overlapped WSARecv on the loopback wakeup surfaces KL_COMP_WATCHER). 8e-2c.
SMOKE_IOCP_ASYNC_BIN = tests/smoke_iocp_async$(EXE)
smoke-iocp-async: $(SMOKE_IOCP_ASYNC_BIN)
	./$(SMOKE_IOCP_ASYNC_BIN)
$(SMOKE_IOCP_ASYNC_BIN): tests/smoke_iocp_async.c $(KEEL_LIB)
	$(CC) $(CFLAGS) -o $@ $< $(LD_SEP) $(LD_KEEL) $(LD_THREAD) $(LDFLAGS)

# End-to-end HTTP-over-completion roundtrip on POSIX (BACKEND=pollcomp). The runtime
# gate for the platform-independent completion driver off Windows; build libkeel with
# BACKEND=pollcomp first so the server runs on the poll() completion loop. Proves the
# completion axis is portable (driver reused verbatim) and makes it CI-testable.
SMOKE_POLLCOMP_BIN = tests/smoke_pollcomp$(EXE)
smoke-pollcomp: $(SMOKE_POLLCOMP_BIN)
	./$(SMOKE_POLLCOMP_BIN)
$(SMOKE_POLLCOMP_BIN): tests/smoke_pollcomp.c $(KEEL_LIB)
	$(CC) $(CFLAGS) -o $@ $< $(LD_SEP) $(LD_KEEL) $(LD_THREAD) $(LDFLAGS)

# TLS-over-completion roundtrip on POSIX via the identity mock TLS (no mbedTLS). Runs the
# completion driver's TLS paths (comp_tls_drive / send_response / file / stream) for real.
SMOKE_POLLCOMP_TLS_BIN = tests/smoke_pollcomp_tls$(EXE)
smoke-pollcomp-tls: $(SMOKE_POLLCOMP_TLS_BIN)
	./$(SMOKE_POLLCOMP_TLS_BIN)
$(SMOKE_POLLCOMP_TLS_BIN): tests/smoke_pollcomp_tls.c $(KEEL_LIB)
	$(CC) $(CFLAGS) -o $@ $< $(LD_SEP) $(LD_KEEL) $(LD_THREAD) $(LDFLAGS)

# WebSocket-over-completion roundtrip on POSIX via pollcomp; runs comp_ws_drive (8e-1).
SMOKE_POLLCOMP_WS_BIN = tests/protocols/websocket/smoke_pollcomp_ws$(EXE)
smoke-pollcomp-ws: $(SMOKE_POLLCOMP_WS_BIN)
	./$(SMOKE_POLLCOMP_WS_BIN)
$(SMOKE_POLLCOMP_WS_BIN): tests/protocols/websocket/smoke_pollcomp_ws.c $(KEEL_LIB)
	$(CC) $(CFLAGS) -Isrc -o $@ $< $(LD_SEP) $(LD_KEEL) $(LD_THREAD) $(LDFLAGS)

# Async/thread-pool handler over completion via pollcomp; runs the watcher relay + async
# resume (8e-2b): a thread-pool wakeup watcher fires on the completion loop and resumes.
SMOKE_POLLCOMP_ASYNC_BIN = tests/smoke_pollcomp_async$(EXE)
smoke-pollcomp-async: $(SMOKE_POLLCOMP_ASYNC_BIN)
	./$(SMOKE_POLLCOMP_ASYNC_BIN)
$(SMOKE_POLLCOMP_ASYNC_BIN): tests/smoke_pollcomp_async.c $(KEEL_LIB)
	$(CC) $(CFLAGS) -o $@ $< $(LD_SEP) $(LD_KEEL) $(LD_THREAD) $(LDFLAGS)

# LC-0 PROOF: async KlHttpClient connect+GET over the pollcomp completion loop: the completion
# CONNECT contract (KL_COMP_CONNECT / kl_internal_comp_post_connect) driving the client's connect over
# the completion axis instead of the readiness WRITE-watcher shim. Build with BACKEND=pollcomp
# first so both the server and the client's KlEventCtx run on the poll() completion loop.
SMOKE_POLLCOMP_CLIENT_BIN = tests/smoke_pollcomp_client$(EXE)
# The async KlHttpClient connect+GET over a pollcomp COMPLETION loop: the LC-0 proof. The smoke
# wires kl_internal_socket_provider_pollcomp() + the compiled-in ctx, so it is built BACKEND=pollcomp
# (the completion backend compiled in), mirroring smoke-pollcomp-asan.
smoke-pollcomp-client:
	$(MAKE) clean
	$(MAKE) BACKEND=pollcomp $(KEEL_LIB)
	$(CC) $(CFLAGS) -Isrc -o $(SMOKE_POLLCOMP_CLIENT_BIN) tests/smoke_pollcomp_client.c \
	      $(LD_SEP) $(LD_KEEL) $(LD_THREAD) $(LDFLAGS)
	./$(SMOKE_POLLCOMP_CLIENT_BIN)

# Completion roundtrips (plaintext, TLS-via-mock, and WebSocket) under ASan+UBSan with
# leak detection (Linux CI). Builds the pollcomp lib + the smokes WITH sanitizer flags (so
# they link the ASan runtime the instrumented lib needs), then runs them: leak/UAF/
# overflow coverage of the completion driver, the pollcomp op-table, and the TLS/h2/WS
# buffers the plain build can't give.
smoke-pollcomp-asan:
	$(MAKE) clean
	$(MAKE) BACKEND=pollcomp debug
	$(CC) -std=c11 $(SMOKE_SAN_DEFS) -g -O0 -fsanitize=address,undefined $(KEEL_ALLOC_INCFLAG) -Iinclude $(KEEL_ALLOC_CFLAG) -Ivendor/llhttp \
	      -o $(SMOKE_POLLCOMP_BIN) tests/smoke_pollcomp.c -L. -lkeel -lpthread
	$(CC) -std=c11 $(SMOKE_SAN_DEFS) -g -O0 -fsanitize=address,undefined $(KEEL_ALLOC_INCFLAG) -Iinclude $(KEEL_ALLOC_CFLAG) -Ivendor/llhttp \
	      -o $(SMOKE_POLLCOMP_TLS_BIN) tests/smoke_pollcomp_tls.c -L. -lkeel -lpthread
	$(CC) -std=c11 $(SMOKE_SAN_DEFS) -g -O0 -fsanitize=address,undefined $(KEEL_ALLOC_INCFLAG) -Iinclude $(KEEL_ALLOC_CFLAG) -Ivendor/llhttp -Isrc \
	      -o $(SMOKE_POLLCOMP_WS_BIN) tests/protocols/websocket/smoke_pollcomp_ws.c -L. -lkeel -lpthread
	$(CC) -std=c11 $(SMOKE_SAN_DEFS) -g -O0 -fsanitize=address,undefined $(KEEL_ALLOC_INCFLAG) -Iinclude $(KEEL_ALLOC_CFLAG) -Ivendor/llhttp \
	      -o $(SMOKE_POLLCOMP_ASYNC_BIN) tests/smoke_pollcomp_async.c -L. -lkeel -lpthread
	$(CC) -std=c11 $(SMOKE_SAN_DEFS) -g -O0 -fsanitize=address,undefined $(KEEL_ALLOC_INCFLAG) -Iinclude $(KEEL_ALLOC_CFLAG) -Ivendor/llhttp \
	      -o $(SMOKE_POLLCOMP_CLIENT_BIN) tests/smoke_pollcomp_client.c -L. -lkeel -lpthread
	# LeakSanitizer runs by default under ASan on Linux (CI); macOS ASan runs without it.
	./$(SMOKE_POLLCOMP_BIN)
	./$(SMOKE_POLLCOMP_TLS_BIN)
	./$(SMOKE_POLLCOMP_WS_BIN)
	./$(SMOKE_POLLCOMP_ASYNC_BIN)
	./$(SMOKE_POLLCOMP_CLIENT_BIN)

# RC-2 PROOF: a DEFAULT (epoll/kqueue, readiness-compiled) libkeel serving GET / over a
# RUNTIME-INJECTED pollcomp completion backend; impossible before the provider/glue split.
# Build the default lib (NO BACKEND=), compile event_pollcomp.c as an EXTRA object (the pure
# provider form: no kl_event_*_builtin / kl_comp_ops_builtin → no clash with the default
# backend's _builtin or the readiness kl_comp_ops_builtin stub already in libkeel.a), then
# link smoke_completion_inject.c against libkeel.a + that one object. The smoke sets
# KlHttpServerConfig.event_provider = kl_internal_event_provider_pollcomp() so the server runs on the injected
# completion loop. Proves the completion axis is genuinely runtime-injectable (RC-2).
SMOKE_INJECT_BIN = tests/smoke_completion_inject$(EXE)
SMOKE_INJECT_OBJ = src/event_pollcomp.inject.o
smoke-completion-inject:
	$(MAKE) clean
	$(MAKE) $(KEEL_LIB)
	# The injected provider TU, compiled against the SAME CFLAGS as the default lib.
	$(CC) $(CFLAGS) -Isrc -c -o $(SMOKE_INJECT_OBJ) src/event_pollcomp.c
	$(CC) $(CFLAGS) -Isrc -o $(SMOKE_INJECT_BIN) tests/smoke_completion_inject.c \
	      $(SMOKE_INJECT_OBJ) $(LD_SEP) $(LD_KEEL) $(LD_THREAD) $(LDFLAGS)
	./$(SMOKE_INJECT_BIN)

# ASan+UBSan variant of the RC-2 proof (leak detection on the injected-completion path).
smoke-completion-inject-asan:
	$(MAKE) clean
	$(MAKE) debug
	$(CC) -std=c11 $(SMOKE_SAN_DEFS) -g -O0 -fsanitize=address,undefined $(KEEL_ALLOC_INCFLAG) -Iinclude $(KEEL_ALLOC_CFLAG) -Ivendor/llhttp -Isrc \
	      -c -o $(SMOKE_INJECT_OBJ) src/event_pollcomp.c
	$(CC) -std=c11 $(SMOKE_SAN_DEFS) -g -O0 -fsanitize=address,undefined $(KEEL_ALLOC_INCFLAG) -Iinclude $(KEEL_ALLOC_CFLAG) -Ivendor/llhttp -Isrc \
	      -o $(SMOKE_INJECT_BIN) tests/smoke_completion_inject.c \
	      $(SMOKE_INJECT_OBJ) -L. -lkeel -lpthread
	ASAN_OPTIONS=detect_leaks=1 ./$(SMOKE_INJECT_BIN)

# Same, for the io_uring completion backend (Linux only, needs io_uring). LeakSanitizer here
# covers the io_uring op/registered-buffer/splice/watcher lifecycle the plain smoke can't:
# the gap that let an 8f-5d/teardown watch leak reach main before this target existed.
smoke-iouring-asan:
	$(MAKE) clean
	$(MAKE) BACKEND=iouring debug
	$(CC) -std=c11 $(SMOKE_SAN_DEFS) -g -O0 -fsanitize=address,undefined $(KEEL_ALLOC_INCFLAG) -Iinclude $(KEEL_ALLOC_CFLAG) -Ivendor/llhttp \
	      -o $(SMOKE_IOURING_BIN) tests/smoke_iouring.c -L. -lkeel -lpthread -luring
	$(CC) -std=c11 $(SMOKE_SAN_DEFS) -g -O0 -fsanitize=address,undefined $(KEEL_ALLOC_INCFLAG) -Iinclude $(KEEL_ALLOC_CFLAG) -Ivendor/llhttp \
	      -o $(SMOKE_IOURING_ASYNC_BIN) tests/smoke_iouring_async.c -L. -lkeel -lpthread -luring
	$(CC) -std=c11 $(SMOKE_SAN_DEFS) -g -O0 -fsanitize=address,undefined $(KEEL_ALLOC_INCFLAG) -Iinclude $(KEEL_ALLOC_CFLAG) -Ivendor/llhttp \
	      -o $(SMOKE_IOURING_CLIENT_BIN) tests/smoke_iouring_client.c -L. -lkeel -lpthread -luring
	./$(SMOKE_IOURING_BIN)
	./$(SMOKE_IOURING_ASYNC_BIN)
	./$(SMOKE_IOURING_CLIENT_BIN)

# End-to-end HTTP-over-completion roundtrip on the completion-native io_uring backend
# (Linux, BACKEND=iouring). The runtime gate for event_iouring.c; build libkeel
# with BACKEND=iouring first so the server runs on the io_uring completion loop. The
# THIRD completion backend proving the driver is reused verbatim (after IOCP + pollcomp),
# and the first production Linux one.
SMOKE_IOURING_BIN = tests/smoke_iouring$(EXE)
smoke-iouring: $(SMOKE_IOURING_BIN)
	./$(SMOKE_IOURING_BIN)
$(SMOKE_IOURING_BIN): tests/smoke_iouring.c $(KEEL_LIB)
	$(CC) $(CFLAGS) -o $@ $< $(LD_SEP) $(LD_KEEL) $(LD_THREAD) $(LDFLAGS)

# Async/thread-pool over the io_uring completion loop: the watcher relay via a single-shot
# IORING_OP_POLL_ADD (a thread-pool wakeup fires on the completion loop and resumes).
SMOKE_IOURING_ASYNC_BIN = tests/smoke_iouring_async$(EXE)
smoke-iouring-async: $(SMOKE_IOURING_ASYNC_BIN)
	./$(SMOKE_IOURING_ASYNC_BIN)
$(SMOKE_IOURING_ASYNC_BIN): tests/smoke_iouring_async.c $(KEEL_LIB)
	$(CC) $(CFLAGS) -o $@ $< $(LD_SEP) $(LD_KEEL) $(LD_THREAD) $(LDFLAGS)

# LC-0: async KlHttpClient connect+GET over the io_uring completion loop: connect driven via
# IORING_OP_CONNECT (kl_internal_comp_post_connect → KL_COMP_CONNECT → he_on_writable). Build with
# BACKEND=iouring first.
SMOKE_IOURING_CLIENT_BIN = tests/smoke_iouring_client$(EXE)
smoke-iouring-client: $(SMOKE_IOURING_CLIENT_BIN)
	./$(SMOKE_IOURING_CLIENT_BIN)
$(SMOKE_IOURING_CLIENT_BIN): tests/smoke_iouring_client.c $(KEEL_LIB)
	$(CC) $(CFLAGS) -o $@ $< $(LD_SEP) $(LD_KEEL) $(LD_THREAD) $(LDFLAGS)

# Phase 8f-3: unit-test suites that run over the io_uring completion backend: a
# regression gate alongside the smokes. Two groups: backend-agnostic logic suites (they
# don't touch the event loop) + protocol/loop suites that drive the loop through the
# backend-neutral kl_http_server_run / kl_event_ctx_run path. Run under
# `make BACKEND=iouring test-iouring`.
#
# 56 suites. Grown incrementally: 8f-3 baseline (29) → 8f-5b +5 (the 5a provider auto-wire:
# client_happy_eyeballs, client_pool, error, server_stats, timeout; a default-provider
# server/client now auto-adopts the completion loop's overlapped provider instead of being
# rejected at kl_http_server_init) → +2 (integration, server_integration) once the completion
# run loop got prompt teardown (kl_http_server_stop self-pipe wakeup) and graceful-drain progress
# (kl_internal_http_server_drain_progress ran in the completion branch too; it previously never exited
# drain mode, hanging server_integration's drain tests) → +1 (request) once the completion
# path null-terminated parsed request fields: that was done at the shared conn_dispatch_request
# core (not the readiness call site), so both event models get it and can't drift) → +1
# (the datagram completion UDP recv captured the datagram's local (dest) address via an IP_PKTINFO
# cmsg, a shared kl_internal_udp_parse_local() reused by the readiness recv and the completion backends
# (io_uring/pollcomp), so source-pinned reply-from works over completion; the completion recv cmsg
# parity, GRO segment size via kl_internal_udp_parse_gro + MSG_TRUNC truncation counting, is exercised through
# the datagram suites). D2 note: the former udp / udp_server / udp_multicast suites were migrated to
# datagram_socket + datagram_multicast (broadcast is now a deterministic getsockopt check, not a
# readiness-only synchronous-EACCES send probe).
# → +4 (client, client_stream, redirect, dns_resolver) once kl_internal_comp_run fired due timers
# (kl_timer_fire) like the readiness kl_event_ctx_run does; without it every timer-driven async
# op stalled over completion (client Happy-Eyeballs delay + request deadline, DNS timeout /
# retransmit / deferred completion, redirect chains).
# → +4 (tls_integration, peer_cert, cross_module, unix_socket) once their per-file readiness-only
# mock TLS was replaced by the shared completion-capable tests/mock_tls.h (feed_input/drain_output),
# so comp_on_accept accepts the TLS conn and comp_tls_drive runs, the TLS-over-completion path the
# smokes already cover, now at unit granularity too (peer_cert installs its canned cert via the
# mock's mock_tls_peer_cert_fn hook). See docs/archive/audits/keel_axis_audit.md third pass.
#
# Still excluded, NOT blocked by backend bugs (see docs/phase8f5 §3 + the axis-audit third pass):
# raw kl_event_wait drivers (event, event_ctx; a completion loop has no readiness kl_event_wait,
# only kl_internal_comp_run) and readiness-cap / provider-negotiation assertions (event_caps,
# socket_provider) are inherently readiness-axis. udp_multicast: broadcast_flag_gates_send asserts
# a *synchronous* EACCES that only holds for readiness (completion sends are queued async).
# Backend-specific: iocp_engine.
# → +1 (peer_addr) once the completion driver grew a PROXY-header phase (comp_drive_proxy +
# kl_internal_http_conn_ingest_proxy): a trusted-source PROXY header is now parsed over the completion loop (the
# recv is plaintext during KL_HTTP_CONN_PROXY_HEADER even for a TLS conn), so its proxy_v1/v2_trusted
# tests pass. (This replaced the #134 fail-loud init rejection.)
# → +5 (alpn, event_provider, sockaddr, stream_transport, version): backend-agnostic unit/seam
# suites with no readiness kl_event_wait driver: pure value tests (sockaddr, version), the ALPN
# selection + stream-transport vtables (mock-TLS / in-memory, no event model), and the event-
# PROVIDER injection seam (which is backend-neutral, unlike the readiness-axis event/event_caps/
# event_ctx below). Verified passing under `make BACKEND=iouring test-iouring` in the Apple
# container (kernel 6.18) on an ext4 checkout. See docs/phase8f5_iouring_default_migration_design.md §3.
#
# → +1 (async) once two fixes landed (2026-08-03): (a) a TEST-FIXTURE gap: the suspend/resume
# tests acquired a bare conn and left conn->ctx NULL, so the completion resume path NULL-derefed in
# kl_internal_comp_post_send (iou_state = c->ctx->loop._backend); now the fixtures set conn->ctx = &s.ev
# mirroring http_server.c:419, and the watcher/loop tests drive kl_event_ctx_run (the portable wait+
# dispatch tick) instead of a raw readiness kl_event_wait; and (b) a real io_uring BACKEND bug:
# kl_event_mod re-arming an already-armed watch to a new mask no-op'd (iou_arm_watch's
# `if (w->armed) return 0`), so READ→WRITE interest never fired when the old condition couldn't
# occur; kl_event_mod_builtin now retargets the in-flight poll atomically via
# io_uring_prep_poll_update (IORING_POLL_UPDATE_EVENTS). test_async is 19/19 over io_uring (verified
# under ASan+UBSan in the Apple container).
#
# → +1 (watcher_aba): its batch-reclamation cases run on mock loops, and its connect cases (a connect
# posted on a watcher that is then deleted, its control, a refused post) need the compiled-in
# completion backend, so they run here and on pollcomp and IOCP (the WIN_IOCP list already has it).
IOURING_TEST_SUITES = allocator alpn anon_pipe async cloexec completion_output http2_tls_positive_control http_tls_positive_discard http_stream_relay stream_termination stream_fail compress compress_bounded cross_module datagram_batch completion_life datagram_live loop_teardown \
                          datagram_multicast datagram_public datagram_socket decompress dgram_close dgram_core \
                          dgram_recv dgram_recv_classify dgram_send dgram_slots dns_resolver drain error event_fairness event_hangup \
                          event_provider file_io http1_chunked http1_parser http1_response_parser http2 http2_client \
                          http2_overflow http_async http_body_limit http_server_body_limit http_body_reader http_client http_client_free_in_done http_client_happy_eyeballs \
                          http_client_pool http_client_alloc_sizes http_client_backpressure http_client_eof http_client_proxy http_client_stream http_connection http_cors \
                          http_integration http_multipart_stream http_overflow http_redirect http_request \
                          http_response http_router http_router_sealed http_server_integration http_server_stats http_split_request http_body_complete http_request_frame http_body_truncated http_dispatch_carry http_end_keepalive http_sse http_suspend_hangup http_stream_begin_suspended http_response_commit http_access_log http_tls http_tls_positive_control \
                          iouring_retire iouring_sqe_fail peer_addr peer_cert proxy_protocol read_flow_control reject_drain \
                          resolver_cache sockaddr stream_single_shot stream_transport thread_pool timeout timer tls \
                          tls_integration udp_cmsg unix_socket url version wakeup watcher_aba watcher_failure websocket websocket_client \
                          websocket_overflow websocket_client_peer websocket_split_frames ws_tls_positive_control ws_tls_terminal_clock
IOURING_TEST_BIN = $(foreach s,$(IOURING_TEST_SUITES),$(call test_bin_for,$(s)))
# Suites that need a FRESH PROCESS PER TEST rather than sharing one (#307).
#
# reject_drain measured a failure rate that rose with the number of server lifecycles already run in
# the same process -- 0/100 alone, 10/100 after two, 23/100 after eleven -- and dropped to 0/100 when
# the target ran in a fresh process after identical work. It was measuring accumulated process state,
# not the drain path. One process per test removed it entirely (0 failures in 900 executions against
# 6 failed cycles in 50 sharing a process). tools/run_suites.sh carries the full measurements.
#
# Per-suite, not global: it costs a process launch per test, which is real time under sanitizers, and
# nothing else has shown this behaviour.
ISOLATED_SUITES ?= reject_drain

# Suites held out of the completion lanes entirely. EMPTY, and meant to stay that way: reject_drain
# was the only entry and process isolation fixed it, so it is enrolled everywhere again rather than
# excluded. Kept as the mechanism, because the next known-unstable suite should be documented here
# rather than quietly deleted from a list.
COMPLETION_EXCLUDE ?=

# ---------------------------------------------------------------------------
# Portable completion double (BACKEND=pollcomp): unit suites
# ---------------------------------------------------------------------------
#
# pollcomp exists to let the COMPLETION DRIVER be exercised anywhere: it is a poll()-based double for
# the completion seam, with no kernel version requirement, no liburing, and no Windows. Until now it
# ran smoke tests only, so the one completion backend that works on every POSIX runner -- and the only
# one that can run under ASan/UBSan -- had no unit-suite coverage at all, while IOCP ran ~97 suites and
# io_uring ~72.
#
# The list is DERIVED, not chosen: it is exactly the suites already passing on BOTH existing completion
# backends (WIN_IOCP_TEST_SUITES and IOURING_TEST_SUITES), minus the ones that are Windows-only by
# construction (iocp_engine, unix_socket_node_win, the PAL socket-runtime pair) or io_uring-only
# (iouring_sqe_fail). Passing on two independent completion backends is the strongest available
# predictor for a third, and deriving the list means it cannot drift into a hand-curated wish list.
#
# Deliberately NOT the readiness-axis suites (event, event_caps, event_ctx): those drive
# kl_event_wait directly, which is a readiness concept, and they are excluded from every completion
# backend for that reason.
#
# Regenerate after changing either source list:
#   make print-pollcomp-suites
# The derived eligible set, before exclusions. POLLCOMP_TEST_SUITES below is this minus
# COMPLETION_EXCLUDE, which is what the lanes actually run.
POLLCOMP_ELIGIBLE ?= allocator alpn anon_pipe async cloexec completion_output http2_tls_positive_control http_tls_positive_discard http_stream_relay stream_termination stream_fail compress compress_bounded cross_module datagram_batch completion_life loop_teardown \
                        datagram_multicast datagram_public datagram_socket decompress dgram_close \
                        dgram_core dgram_recv dgram_recv_classify dgram_send dgram_slots drain error event_fairness event_hangup \
                        event_provider file_io http1_chunked http1_parser http1_response_parser http2 \
                        http2_client http2_overflow http_async http_body_limit http_server_body_limit http_body_reader http_client \
                        http_client_free_in_done http_client_happy_eyeballs http_client_pool http_client_alloc_sizes http_client_backpressure http_client_eof http_client_proxy http_client_stream \
                        http_connection http_cors http_multipart_stream http_overflow http_redirect \
                        http_request http_response http_router http_router_sealed http_server_integration http_server_stats \
                        http_split_request http_body_complete http_request_frame http_body_truncated http_dispatch_carry http_end_keepalive http_sse http_suspend_hangup http_stream_begin_suspended http_response_commit http_access_log http_tls http_tls_positive_control peer_addr peer_cert proxy_protocol read_flow_control \
                        reject_drain resolver_cache sockaddr stream_single_shot thread_pool timeout \
                        timer tls tls_integration url version wakeup watcher_aba watcher_failure websocket websocket_client \
                        websocket_overflow websocket_client_peer websocket_split_frames ws_tls_positive_control ws_tls_terminal_clock
POLLCOMP_TEST_SUITES = $(filter-out $(COMPLETION_EXCLUDE),$(POLLCOMP_ELIGIBLE))
POLLCOMP_TEST_BIN = $(foreach s,$(POLLCOMP_TEST_SUITES),$(call test_bin_for,$(s)))

test-pollcomp: $(POLLCOMP_TEST_BIN)
	@sh tools/run_suites.sh "pollcomp" "$(ISOLATED_SUITES)" $(POLLCOMP_TEST_BIN)

# The ELIGIBLE list must stay equal to its own derivation. Checked before exclusions on purpose: the
# exclusion set is a separate, deliberate subtraction, and folding it in here would leave the gate
# unable to tell a derivation drift from an exclusion change.
# Without this the two drift the moment a suite
# is enrolled on IOCP or io_uring: the comment would still claim the list is derived while it had become
# hand-maintained, which is worse than never having claimed it.
check-pollcomp-suite-list:
	@derived=$$(\
	    echo $(sort $(filter-out iocp_engine unix_socket_node_win socket_runtime socket_runtime_first_use iouring_sqe_fail,\
	        $(filter $(WIN_IOCP_TEST_SUITES),$(IOURING_TEST_SUITES))))); \
	literal=$$(echo $(sort $(POLLCOMP_ELIGIBLE))); \
	if [ "$$derived" != "$$literal" ]; then \
	  echo "check-pollcomp-suite-list: POLLCOMP_ELIGIBLE has drifted from its derivation."; \
	  echo "  derived: $$derived"; \
	  echo "  literal: $$literal"; \
	  echo "  Re-derive with: make print-pollcomp-suites"; \
	  exit 1; \
	fi; \
	echo "check-pollcomp-suite-list: OK ($(words $(POLLCOMP_ELIGIBLE)) eligible = derivation; $(words $(POLLCOMP_TEST_SUITES)) run after excluding [$(COMPLETION_EXCLUDE)])"
# The derivation above, as a command, so the list can be re-derived rather than re-reasoned.
print-pollcomp-suites:
	@echo $(sort $(filter-out iocp_engine unix_socket_node_win socket_runtime socket_runtime_first_use iouring_sqe_fail,\
	          $(filter $(WIN_IOCP_TEST_SUITES),$(IOURING_TEST_SUITES))))
test-iouring: $(IOURING_TEST_BIN)
	@sh tools/run_suites.sh "iouring" "$(ISOLATED_SUITES)" $(IOURING_TEST_BIN)

# Public KlDatagram link + roundtrip smoke: the runtime proof of the facade's completion fd↔loop
# registration (7B-7). On BACKEND=iocp it exercises CreateIoCompletionPort (the Windows IOCP CI gate);
# pollcomp/io_uring/readiness run it too (their kl_event_add is inert / a readiness watcher).
SMOKE_DATAGRAM_BIN = tests/smoke_datagram$(EXE)
smoke-datagram: $(SMOKE_DATAGRAM_BIN)
	./$(SMOKE_DATAGRAM_BIN)
$(SMOKE_DATAGRAM_BIN): tests/smoke_datagram.c $(KEEL_LIB)
	$(CC) $(CFLAGS) -o $@ $< $(LD_SEP) $(LD_KEEL) $(LDFLAGS)

# DNS resolver link + init/resolve smoke test: the Windows CI gate for
# dns_sys_win.c (iphlpapi config discovery). Single-threaded event loop.
SMOKE_DNS_BIN = tests/protocols/dns/smoke_dns$(EXE)
smoke-dns: $(SMOKE_DNS_BIN)
	./$(SMOKE_DNS_BIN)
$(SMOKE_DNS_BIN): tests/protocols/dns/smoke_dns.c $(KEEL_LIB)
	$(CC) $(CFLAGS) -o $@ $< $(LD_SEP) $(LD_KEEL) $(LDFLAGS)

# TLS handshake smoke test: a real mbedTLS handshake + request/response over
# loopback with an embedded self-signed cert. The local/BYO validation gate for
# the mbedTLS backend on both POSIX and Windows (mbedTLS stays out of CI). Needs
# KEEL_TLS=mbedtls (else tls_mbedtls.o isn't in the lib). Standalone → -lpthread
# explicitly (Windows LDFLAGS omits it); mbedTLS libs ride in LDFLAGS.
#   make KEEL_TLS=mbedtls MBEDTLS_DIR=$(brew --prefix mbedtls) smoke-tls
SMOKE_TLS_BIN = integrations/tls/mbedtls/tests/smoke_tls$(EXE)
smoke-tls: $(SMOKE_TLS_BIN)
	./$(SMOKE_TLS_BIN)
$(SMOKE_TLS_BIN): integrations/tls/mbedtls/tests/smoke_tls.c $(KEEL_LIB)
	$(CC) $(CFLAGS) -Isrc -o $@ $< $(LD_SEP) $(LD_KEEL) $(LD_THREAD) $(LDFLAGS)

# Buffered-BIO (completion-mode) TLS validation for 8b-5: a full mbedTLS handshake
# + app data via feed_input/drain_output, no socket. Local/BYO gate (KEEL_TLS=mbedtls).
SMOKE_TLS_COMP_BIN = integrations/tls/mbedtls/tests/smoke_tls_completion$(EXE)
smoke-tls-completion: $(SMOKE_TLS_COMP_BIN)
	./$(SMOKE_TLS_COMP_BIN)
$(SMOKE_TLS_COMP_BIN): integrations/tls/mbedtls/tests/smoke_tls_completion.c $(KEEL_LIB)
	$(CC) $(CFLAGS) -Isrc -o $@ $< $(LD_SEP) $(LD_KEEL) $(LD_THREAD) $(LDFLAGS)

# Bounded-streaming relay over real mbedTLS on its upstream hop: the relay suite
# (tests/protocols/http/test_http_stream_relay.c) built with -DKEEL_RELAY_MBEDTLS. Any backend;
# local/BYO gate (mbedTLS out of CI):
#   make relay-tls KEEL_TLS=mbedtls MBEDTLS_DIR=$(brew --prefix mbedtls) [BACKEND=...]
RELAY_TLS_BIN = tests/protocols/http/test_http_stream_relay_tls$(EXE)
relay-tls: $(RELAY_TLS_BIN)
	./$(RELAY_TLS_BIN)
$(RELAY_TLS_BIN): tests/protocols/http/test_http_stream_relay.c $(KEEL_LIB) $(TEST_COMPAT_OBJ)
	$(CC) $(CFLAGS) -Wno-pedantic -Wno-sign-compare -Wno-unused-result -DKEEL_RELAY_MBEDTLS -Itests -Ivendor -Isrc -Isrc/protocols/http -Iintegrations/tls/mbedtls -o $@ $< $(TEST_COMPAT_OBJ) $(LD_SEP) $(LD_KEEL) $(LD_THREAD) $(LDFLAGS)

# End-to-end real-mbedTLS over a completion event loop + real socket (broadens the in-memory
# smoke-tls-completion above): smoke_tls.c with the server pinned to the completion provider.
# Build against a completion backend so kl_internal_socket_provider_pollcomp() links:
#   make BACKEND=pollcomp KEEL_TLS=mbedtls MBEDTLS_DIR=$(brew --prefix mbedtls) smoke-tls-completion-e2e
# Local/BYO gate (mbedTLS out of CI).
SMOKE_TLS_E2E_BIN = integrations/tls/mbedtls/tests/smoke_tls_completion_e2e$(EXE)
smoke-tls-completion-e2e: $(SMOKE_TLS_E2E_BIN)
	./$(SMOKE_TLS_E2E_BIN)
$(SMOKE_TLS_E2E_BIN): integrations/tls/mbedtls/tests/smoke_tls.c $(KEEL_LIB)
	$(CC) $(CFLAGS) -Isrc -DSMOKE_TLS_COMPLETION -o $@ $< $(LD_SEP) $(LD_KEEL) $(LD_THREAD) $(LDFLAGS)

# Optional first-party integrations (integrations/): bring-your-own libraries,
# never required by `make` / `make test`. Each target skips with a notice when
# its BYO library var is unset (MBEDTLS_DIR / NGHTTP2_DIR), so `integrations` and
# `integration-test` are safe with only some libraries present.
#   make integration-mbedtls MBEDTLS_DIR=$(brew --prefix mbedtls)
#   make integration-nghttp2 NGHTTP2_DIR=$(brew --prefix nghttp2)
#   make integrations        MBEDTLS_DIR=... NGHTTP2_DIR=...
#   make integration-test    MBEDTLS_DIR=... NGHTTP2_DIR=...
integration-mbedtls:
	$(MAKE) -C integrations mbedtls MBEDTLS_DIR=$(MBEDTLS_DIR)
integration-openssl:
	$(MAKE) -C integrations openssl OPENSSL_DIR=$(OPENSSL_DIR)
integration-boringssl:
	$(MAKE) -C integrations boringssl BORINGSSL_DIR=$(BORINGSSL_DIR)
integration-libressl:
	$(MAKE) -C integrations libressl LIBRESSL_DIR=$(LIBRESSL_DIR)
integration-nghttp2:
	$(MAKE) -C integrations nghttp2 NGHTTP2_DIR=$(NGHTTP2_DIR)
integration-lwip:
	$(MAKE) -C integrations lwip LWIP_DIR=$(LWIP_DIR)
integrations:
	$(MAKE) -C integrations all MBEDTLS_DIR=$(MBEDTLS_DIR) OPENSSL_DIR=$(OPENSSL_DIR) LIBRESSL_DIR=$(LIBRESSL_DIR) NGHTTP2_DIR=$(NGHTTP2_DIR) LWIP_DIR=$(LWIP_DIR)
integration-test:
	$(MAKE) -C integrations test MBEDTLS_DIR=$(MBEDTLS_DIR) OPENSSL_DIR=$(OPENSSL_DIR) LIBRESSL_DIR=$(LIBRESSL_DIR) NGHTTP2_DIR=$(NGHTTP2_DIR)
.PHONY: integration-mbedtls integration-openssl integration-boringssl integration-libressl integration-nghttp2 integration-lwip integrations integration-test

# Install / uninstall
PREFIX  ?= /usr/local
DESTDIR ?=

# DESTDIR stages into a build root; PREFIX is the logical install prefix baked into keel.pc and the
# runtime paths. Both are preserved: every path below is $(DESTDIR)$(PREFIX)/...
install: $(KEEL_LIB) keel.pc
	install -d $(DESTDIR)$(PREFIX)/lib
	install -d $(DESTDIR)$(PREFIX)/include/keel
	install -d $(DESTDIR)$(PREFIX)/lib/pkgconfig
	install -m 644 $(KEEL_LIB) $(DESTDIR)$(PREFIX)/lib/
	@# Install ONLY the reviewed public headers (docs/f2/public_headers.txt), never a wildcard, so an
	@# internal header placed in include/keel/ cannot leak into the installed surface.
	@set -e; while IFS= read -r h; do \
	  case "$$h" in ''|\#*) continue ;; esac; \
	  install -m 644 include/keel/$$h $(DESTDIR)$(PREFIX)/include/keel/$$h; \
	done < docs/f2/public_headers.txt
	@# keel/alloc_config.h is installed with this build's allocation alignment filled in (the source
	@# copy carries none), so installed consumers get the value without computing it.
	@sed 's|^/\* @KL_ALLOC_ALIGNMENT_CONFIGURED@ \*/$$|#define KL_ALLOC_ALIGNMENT_CONFIGURED $(KEEL_ALLOC_VALUE)|' \
	  include/keel/alloc_config.h > $(DESTDIR)$(PREFIX)/include/keel/alloc_config.h
	@grep -q '^#define KL_ALLOC_ALIGNMENT_CONFIGURED $(KEEL_ALLOC_VALUE)$$' $(DESTDIR)$(PREFIX)/include/keel/alloc_config.h \
	  || { echo "install: keel/alloc_config.h was not configured"; exit 1; }
	install -m 644 keel.pc $(DESTDIR)$(PREFIX)/lib/pkgconfig/

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/lib/$(KEEL_LIB)
	rm -f $(DESTDIR)$(PREFIX)/lib/pkgconfig/keel.pc
	@# Remove ONLY the headers Keel installed (the reviewed manifest); leave any unrelated file intact.
	@while IFS= read -r h; do \
	  case "$$h" in ''|\#*) continue ;; esac; \
	  rm -f $(DESTDIR)$(PREFIX)/include/keel/$$h; \
	done < docs/f2/public_headers.txt
	@# Remove the directories Keel created only when now empty: rmdir fails harmlessly (preserving the
	@# directory) if anything unrelated remains. Never rm -rf a shared dir.
	-rmdir $(DESTDIR)$(PREFIX)/include/keel 2>/dev/null || true
	-rmdir $(DESTDIR)$(PREFIX)/lib/pkgconfig 2>/dev/null || true

# The authoritative version. Single source of truth (R3-1): the root VERSION file feeds keel.pc,
# include/keel/version.h, and the SBOM through tools/version_sync.sh. Read once at parse time.
KEEL_VERSION := $(shell cat VERSION 2>/dev/null)

# keel.pc reflects the current PREFIX and the single-source version. Regenerate it whenever the
# configuration changes (not only when keel.pc.in does): rebuild the content each time and replace the
# file only when it differs, so its mtime advances exactly on a real change and a stale prefix or
# version can never be installed. @VERSION@ is substituted from VERSION so keel.pc.in holds no literal.
# What a downstream consumer must add to link the STATIC archive, and it has to match what this
# Makefile actually links or the .pc file is decoration. POSIX needs pthreads; Windows needs the
# Win32 networking/crypto libraries and NOT pthreads, because the PAL uses Win32 threads. It was
# hardcoded to -lpthread, which is exactly backwards on Windows: nothing there provides the
# Winsock symbols, so a consumer could not statically link installed Keel at all. Spelled per
# toolchain (mk/toolchain.mk), so a .pc generated from an MSVC build names .lib files.
PC_LIBS_PRIVATE = $(strip $(if $(filter 1,$(WINDOWS)),$(LD_WIN_PLATFORM),$(LD_THREAD)) $(if $(filter iouring,$(BACKEND)),-luring))

keel.pc: keel.pc.in VERSION FORCE
	@sed -e 's|@PREFIX@|$(PREFIX)|g' -e 's|@VERSION@|$(KEEL_VERSION)|g' -e 's|@LIBS_PRIVATE@|$(PC_LIBS_PRIVATE)|g' \
	     -e 's|@ALLOC_ALIGNMENT@|$(KEEL_ALLOC_VALUE)|g' $< > $@.tmp; \
	 if cmp -s $@.tmp $@ 2>/dev/null; then rm -f $@.tmp; \
	 else mv $@.tmp $@; echo "keel.pc: regenerated (prefix=$(PREFIX), version=$(KEEL_VERSION))"; fi

# Regenerate every derived version value from VERSION (version.h + SBOM); keel.pc regenerates on build.
version-sync:
	@sh tools/version_sync.sh --generate

# Default-deny version-drift gate: fail if any machine-readable version value disagrees with VERSION,
# or if a stray KL_VERSION_* literal or a keel.pc.in version literal reappears. Self-canaried.
check-version-drift:
	@sh tools/version_sync.sh --selftest
	@sh tools/version_sync.sh --check

# R3-4: build the deterministic source release archive + SHA-256 manifest into dist/ (gitignored).
# Builds artifacts only; does not sign, tag, or publish.
release:
	@sh tools/release_build.sh dist

# Verify the deterministic release artifacts: build twice + compare, extract, match the tracked
# manifest, prove VERSION/version.h/kl_version()/pkg-config/SBOM/archive-name/checksum agreement, build +
# test + staged install + out-of-tree C and C++ consumers from the extracted tree, and check for path
# leakage. Self-canaried. --verify is untagged; check-release-artifacts-strict requires the v$(VERSION) tag.
check-release-artifacts:
	@MAKE="$(MAKE)" sh tools/release_verify.sh --selftest
	@sh tools/release_reproduce.sh --selftest
	@MAKE="$(MAKE)" sh tools/release_verify.sh --verify

check-release-artifacts-strict:
	@MAKE="$(MAKE)" sh tools/release_verify.sh --selftest
	@sh tools/release_reproduce.sh --selftest
	@MAKE="$(MAKE)" sh tools/release_verify.sh --strict

# Verify a published (or CI-built) archive against the signed commit it came from: tag and commit
# signatures (by the published release key, or KEY: another full fingerprint; SINCE: also every
# commit since that ref), the
# checksum manifest, the gzip header, and a byte-for-byte reproduction of the archive's tar stream
# with git archive. Reads only. Example:
#   make release-reproduce REF=v4.0.0 ARCHIVE=dl/keel-4.0.0.tar.gz   (SINCE defaults to v3.6.0)
release-reproduce:
	@test -n "$(REF)" && test -n "$(ARCHIVE)" || { echo "usage: make release-reproduce REF=<tag or commit> ARCHIVE=<keel-X.Y.Z.tar.gz> [KEY=<full fingerprint>] [SINCE=<ref>]"; exit 2; }
	@sh tools/release_reproduce.sh $(if $(KEY),--key $(KEY)) $(if $(SINCE),--since $(SINCE)) "$(REF)" "$(ARCHIVE)"

# Local workflow lint (NOT a CI gate): parse every workflow as YAML and run actionlint for workflow/action validity
# (shellcheck of embedded run: scripts is disabled; this gate is about malformed workflow edits, not
# script style). Catches a broken .github/workflows edit before it is pushed.
check-workflows:
	@py=""; \
	for c in python3 python; do \
	  if command -v $$c >/dev/null 2>&1 && $$c -c "import yaml" >/dev/null 2>&1; then py=$$c; break; fi; \
	done; \
	if [ -n "$$py" ]; then \
	  for f in .github/workflows/*.yml; do \
	    $$py -c "import sys,yaml; yaml.safe_load(open(sys.argv[1]))" "$$f" || \
	      { echo "check-workflows: FAIL - $$f is not valid YAML"; exit 1; }; \
	  done; \
	else \
	  echo "check-workflows: SKIPPED the YAML parse (no python with PyYAML; tried python3, python)"; \
	fi; \
	if command -v actionlint >/dev/null 2>&1; then \
	  actionlint -shellcheck= .github/workflows/*.yml || { echo "check-workflows: FAIL - actionlint"; exit 1; }; \
	  echo "check-workflows: OK (YAML parse + actionlint)"; \
	else \
	  echo "check-workflows: OK (YAML parse; actionlint not installed, install it for full workflow linting)"; \
	fi

# R3-5: the release-candidate aggregate. Runs the readiness gates in a fail-fast order: version-drift,
# workflow + documentation/text checks, the public/coverage/allocator/eventloop gates, install +
# out-of-tree consumer, the deterministic release-artifact verification, a release build, the full test
# suite, and the sanitizer suite. Heavy (multiple full builds + test runs); intended for RC validation.
rc-validate:
	@echo "== rc-validate: version single-source =="
	@$(MAKE) --no-print-directory check-version-drift
	@echo "== rc-validate: workflow + documentation/text gates =="
	@$(MAKE) --no-print-directory check-workflows check-doc-refs check-no-em-dash check-no-milestones
	@# Establish a clean, non-instrumented release library BEFORE any gate that links a consumer against
	@# libkeel.a. The sanitizer run below (debug-test) rebuilds libkeel.a with -fsanitize=address and
	@# leaves it instrumented; without this boundary the NEXT rc-validate (or any workspace where ASan
	@# was already built) would link the plain consumer probes against an instrumented archive and fail
	@# on undefined __asan_* symbols. Cleaning once here, at the aggregate level, keeps the individual
	@# consumer gates non-destructive and makes rc-validate self-contained and repeatable.
	@echo "== rc-validate: clean release library (non-instrumented; repeatable regardless of prior state) =="
	@$(MAKE) --no-print-directory clean
	@$(MAKE) --no-print-directory
	@echo "== rc-validate: public-surface + install gates =="
	@$(MAKE) --no-print-directory check-public-headers check-public-coverage check-allocator-boundaries check-no-eventloop-fd
	@$(MAKE) --no-print-directory check-install check-installed-consumer
	@echo "== rc-validate: deterministic release artifacts =="
	@$(MAKE) --no-print-directory check-release-artifacts
	@echo "== rc-validate: release build =="
	@$(MAKE) --no-print-directory release
	@echo "== rc-validate: full test suite =="
	@$(MAKE) --no-print-directory test
	@echo "== rc-validate: sanitizers (ASan + UBSan) =="
	@$(MAKE) --no-print-directory debug-test
	@echo "== rc-validate: OK =="

FORCE:

clean:
	rm -f $(CORE_OBJ) $(LLHTTP_OBJ) $(TLS_MBEDTLS_OBJ) $(KEEL_LIB) $(TEST_BIN) $(dir $(KEEL_LIB))keel_alloc.mk
	rm -f tests/protocols/http/smoke_tcp tests/protocols/http/smoke_tcp.exe \
	      tests/protocols/dns/smoke_dns tests/protocols/dns/smoke_dns.exe \
	      integrations/tls/mbedtls/tests/smoke_tls integrations/tls/mbedtls/tests/smoke_tls.exe \
	      integrations/tls/mbedtls/tests/smoke_tls_completion integrations/tls/mbedtls/tests/smoke_tls_completion.exe \
	      integrations/tls/mbedtls/tests/smoke_tls_completion_e2e integrations/tls/mbedtls/tests/smoke_tls_completion_e2e.exe
	rm -f $(WIN_TEST_BIN) tests/test_*.exe tests/net_compat_posix.o tests/net_compat_win.o
	rm -f $(FUZZ_REPLAY_BIN) fuzz/replay_*.d
	# Nested protocol-test artifacts (§9): $(TEST_BIN) already covers the extensionless
	# binaries; these globs sweep ONLY the Windows .exe, dep files, and macOS .dSYM bundles
	# (never .c/.h; a `test_*` glob would delete the sources too).
	rm -f tests/protocols/*/test_*.exe tests/protocols/*/smoke_*.exe tests/protocols/*/*.d
	rm -f tests/test_*.d tests/smoke_*.d
	rm -rf tests/protocols/*/*.dSYM
	rm -rf build   # the per-backend object tree (#280) covers every library object
	# Completion-backend + completion-axis objects are build-conditional (EVENT_SRC per
	# BACKEND; the readiness-stub / KEEL_NO_COMPLETION absent TU per config), so they
	# escape $(CORE_OBJ) on a default clean; remove them unconditionally to prevent a
	# stale cross-toolchain object (e.g. a MinGW completion_core.o) surviving into a
	# later native build.
	rm -f src/event_iocp.o src/event_pollcomp.o src/event_pollcomp_builtin.o src/event_iouring.o
	rm -f src/completion_core.o src/protocols/http/completion_http_server.o src/protocols/http2/completion_http2.o src/protocols/websocket/completion_ws.o
	rm -f src/completion_dispatch.o src/completion_readiness_stub.o src/completion_absent.o
	rm -f tests/smoke_iouring tests/smoke_iouring_async tests/smoke_iouring_client
	rm -f tests/smoke_pollcomp_client tests/smoke_pollcomp_client.exe
	rm -f tests/smoke_iocp tests/smoke_iocp.exe tests/event_iocp_hooked.o tests/smoke_pollcomp tests/smoke_pollcomp.exe
	rm -f tests/smoke_iocp_tls tests/smoke_iocp_tls.exe tests/smoke_pollcomp_tls tests/smoke_pollcomp_tls.exe
	rm -f tests/smoke_iocp_async tests/smoke_iocp_async.exe
	rm -f tests/protocols/websocket/smoke_pollcomp_ws tests/protocols/websocket/smoke_pollcomp_ws.exe
	rm -f tests/smoke_pollcomp_async tests/smoke_pollcomp_async.exe
	rm -f tests/smoke_completion_inject tests/smoke_completion_inject.exe src/event_pollcomp.inject.o
	rm -f src/file_io.o
	rm -f src/event_ctx.o src/error.o src/timer.o src/thread_pool.o src/drain.o integrations/tls/mbedtls/tls_mbedtls.o integrations/codec/miniz/compress_miniz.o integrations/codec/miniz/decompress_miniz.o
	rm -f libkeel_freestanding.a libkeel_freestanding_selfcontained.a
	rm -f libkeel_freestanding*.a libkeel_freestanding_selfcontained*.a
	rm -f libkeel_freestanding_server*.a
	rm -f keel_freestanding.efi keel_freestanding_*.efi keel_freestanding*.lib
	find . -name '*.freestanding.o' -delete
	find . -name '*.fs_*.o' -delete
	find . -name '*.sc.o' -delete
	find . -name '*.link_*.o' -delete
	find . -name '*.compose_*.o' -delete
	rm -f libkeel_freestanding_compose_*.a keel_freestanding_dgram_compose*.efi keel_freestanding_dns_compose*.efi
	rm -rf .aarch64 src/.aarch64 src/protocols/*/.aarch64 vendor/llhttp/.aarch64
	rm -f examples/hello examples/hello_server examples/rest_api examples/rest_api_server examples/middleware examples/static_files examples/streaming examples/body_readers examples/websocket examples/websocket_server examples/websocket_client examples/tls examples/tls_server examples/tls_client examples/async examples/thread_pool examples/h2_server examples/h2_client examples/client examples/async_client examples/async_thread_pool examples/custom_allocator examples/custom_socket_provider examples/url_parser examples/sse examples/streaming_client examples/timer examples/redirect_client examples/proxy_client examples/compress_server examples/decompress_client
	rm -f $(BENCH_SERVER)
	rm -f fuzz/fuzz_parser fuzz/fuzz_multipart fuzz/fuzz_websocket fuzz/fuzz_response_parser fuzz/fuzz_dns fuzz/fuzz_proxy fuzz/fuzz_url fuzz/fuzz_decompress
	-$(MAKE) -C integrations clean
	rm -f $(FUZZ_LIB) src/*.fuzz.o vendor/llhttp/*.fuzz.o
	find src/protocols -name '*.o' -delete 2>/dev/null || true
	find . -name '*.d' -delete
	rm -f keel.pc
	rm -f coverage.info
	rm -rf coverage_html
	find . -name '*.gcda' -delete
	find . -name '*.gcno' -delete

# Debug build with sanitizers: make debug
# KEEL_DEBUG enables debug-only contract checks (the async loop-thread assertion, async.c).
DEBUG_CFLAGS  = -std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Werror -g -O0 -DKEEL_DEBUG \
                -fsanitize=address,undefined -fno-omit-frame-pointer \
                $(KEEL_ALLOC_INCFLAG) -Iinclude $(KEEL_ALLOC_CFLAG) -Ivendor/llhttp
ifeq ($(UNAME_S),Linux)
  DEBUG_CFLAGS += -D_DEFAULT_SOURCE
endif
# The sanitized smoke recipes compile their harnesses with their own flags rather than DEBUG_CFLAGS;
# they need the same platform feature macro, or strict -std=c11 hides POSIX declarations (nanosleep,
# usleep, strnlen) on glibc.
SMOKE_SAN_DEFS =
ifeq ($(UNAME_S),Linux)
  SMOKE_SAN_DEFS = -D_DEFAULT_SOURCE $(KEEL_LFS_DEFS)
endif
DEBUG_LDFLAGS = -fsanitize=address,undefined

# ---------------------------------------------------------------------------
# Sanitized COMPLETION lanes
# ---------------------------------------------------------------------------
#
# Sanitized completion coverage already exists, but ONLY as smoke roundtrips: smoke-pollcomp-asan,
# smoke-completion-inject-asan and smoke-iouring-asan each drive a handful of end-to-end exchanges.
# What has never run is a UNIT SUITE on a completion backend under sanitizers -- `debug-test` builds
# the DEFAULT backend, epoll on Linux, so the ~65 suites have only ever been sanitized on readiness.
#
# That distinction is the whole gap. The completion axis is where lifetime, ownership, cancel/retire
# and callback-order bugs live, because a completion op outlives the call that posted it; and a smoke
# roundtrip exercises the happy path, while the unit suites are what deliberately abort, cancel, reset
# and tear down mid-flight. #307 lived in exactly that space: a connection-lifetime bug in
# test_reject_drain that survived multiple CI runs as an unattributable "Segmentation fault", and that
# one sanitized run of THAT SUITE named immediately (src/event_iouring.c:174, member access within
# null pointer). The smoke lanes could not have caught it; they never run that suite.
#
# TWO lanes, because they answer different questions:
#
#   pollcomp  the portable double. Deterministic, no kernel or liburing dependency, runs anywhere a
#             POSIX build does. The better STANDING oracle: a failure here is a bug in the completion
#             driver itself rather than in one kernel implementation of it.
#   iouring   the real native completion backend. Catches what a double cannot, at the cost of
#             depending on the runner kernel.
#
# KEEL_EXTRA_LDFLAGS rather than plain LDFLAGS for -luring: `debug` overrides LDFLAGS on the sub-make
# command line, which a makefile `+=` cannot modify, and the embedder hooks are `override +=`
# specifically so they survive that (see the KEEL_OPT/KEEL_EXTRA block at the top).

# DERIVED from the lanes they sanitize, not listed again. The invariant this expresses is:
#
#     every suite eligible for the completion axis runs in the sanitized lane too, unless it is in
#     COMPLETION_EXCLUDE
#
# rather than "these happen to be the suites somebody listed today". Adding a completion-compatible
# suite therefore gives unsanitized AND sanitized coverage in one step, and holding one back requires
# consciously adding a documented exclusion that applies to both. check-completion-lane-parity below
# makes that machine-checkable instead of a convention.
#
# POLLCOMP_TEST_SUITES has already had COMPLETION_EXCLUDE subtracted, so the sanitized pollcomp set is
# it, unchanged -- there is deliberately no second list to drift. IOURING_TEST_SUITES is the older
# hand-curated list (its enrolment history is documented above it), so the same subtraction is applied
# to it here.
POLLCOMP_SAN_SUITES = $(POLLCOMP_TEST_SUITES)
IOURING_SAN_SUITES  = $(filter-out $(COMPLETION_EXCLUDE),$(IOURING_TEST_SUITES))
POLLCOMP_SAN_BIN = $(foreach s,$(POLLCOMP_SAN_SUITES),$(call test_bin_for,$(s)))
IOURING_SAN_BIN  = $(foreach s,$(IOURING_SAN_SUITES),$(call test_bin_for,$(s)))

# Run targets. Invoked by the debug-* wrappers below with the sanitizer flags already in CFLAGS, so
# the test binaries are built sanitized by the ordinary rules rather than by a parallel recipe.
test-pollcomp-san: $(POLLCOMP_SAN_BIN)
	@sh tools/run_suites.sh "sanitized pollcomp" "$(ISOLATED_SUITES)" $(POLLCOMP_SAN_BIN)

test-iouring-san: $(IOURING_SAN_BIN)
	@sh tools/run_suites.sh "sanitized iouring" "$(ISOLATED_SUITES)" $(IOURING_SAN_BIN)

# The set relationship, made enforceable rather than conventional:
#
#   sanitized pollcomp  ==  the pollcomp lane           (which is already eligible - exclusions)
#   sanitized io_uring   ==  IOURING_TEST_SUITES - COMPLETION_EXCLUDE
#
# Without this the two could drift silently, and the failure mode is the quiet one: a suite enrolled
# on the completion axis but never sanitized there looks exactly like a suite that is covered. That is
# the shape of gap that hid #307 for months, so it gets a gate rather than a comment.
check-completion-lane-parity:
	@pl=$$(echo $(sort $(POLLCOMP_TEST_SUITES))); ps=$$(echo $(sort $(POLLCOMP_SAN_SUITES))); \
	if [ "$$pl" != "$$ps" ]; then \
	  echo "check-completion-lane-parity: the sanitized pollcomp set differs from the pollcomp lane."; \
	  echo "  lane:      $$pl"; echo "  sanitized: $$ps"; exit 1; \
	fi; \
	il=$$(echo $(sort $(filter-out $(COMPLETION_EXCLUDE),$(IOURING_TEST_SUITES)))); \
	is=$$(echo $(sort $(IOURING_SAN_SUITES))); \
	if [ "$$il" != "$$is" ]; then \
	  echo "check-completion-lane-parity: the sanitized io_uring set differs from its lane minus exclusions."; \
	  echo "  expected:  $$il"; echo "  sanitized: $$is"; exit 1; \
	fi; \
	echo "check-completion-lane-parity: OK (pollcomp $(words $(POLLCOMP_SAN_SUITES)), io_uring $(words $(IOURING_SAN_SUITES)); excluded [$(COMPLETION_EXCLUDE)])"

debug-pollcomp:
	$(MAKE) clean
	$(MAKE) BACKEND=pollcomp CFLAGS="$(DEBUG_CFLAGS)" LDFLAGS="$(DEBUG_LDFLAGS)"
	$(MAKE) BACKEND=pollcomp CFLAGS="$(DEBUG_CFLAGS)" LDFLAGS="$(DEBUG_LDFLAGS)" test-pollcomp-san

debug-iouring:
	$(MAKE) clean
	$(MAKE) BACKEND=iouring CFLAGS="$(DEBUG_CFLAGS)" LDFLAGS="$(DEBUG_LDFLAGS)" KEEL_EXTRA_LDFLAGS=-luring
	$(MAKE) BACKEND=iouring CFLAGS="$(DEBUG_CFLAGS)" LDFLAGS="$(DEBUG_LDFLAGS)" KEEL_EXTRA_LDFLAGS=-luring test-iouring-san
debug:
	$(MAKE) clean
	$(MAKE) CFLAGS="$(DEBUG_CFLAGS)" LDFLAGS="$(DEBUG_LDFLAGS)"

debug-test: debug
	$(MAKE) test CFLAGS="$(DEBUG_CFLAGS)" LDFLAGS="$(DEBUG_LDFLAGS)"

# Code coverage (Linux, requires lcov/genhtml)
COVERAGE_CFLAGS = -std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Werror \
                  -g -O0 --coverage $(KEEL_ALLOC_INCFLAG) -Iinclude $(KEEL_ALLOC_CFLAG) -Ivendor/llhttp
ifeq ($(UNAME_S),Linux)
  COVERAGE_CFLAGS += -D_DEFAULT_SOURCE
endif
COVERAGE_LDFLAGS = --coverage

coverage:
	$(MAKE) clean
	$(MAKE) CFLAGS="$(COVERAGE_CFLAGS)" LDFLAGS="$(COVERAGE_LDFLAGS)"
	$(MAKE) test CFLAGS="$(COVERAGE_CFLAGS)" LDFLAGS="$(COVERAGE_LDFLAGS)"
	lcov --capture --directory . --output-file coverage.info --ignore-errors inconsistent
	lcov --remove coverage.info '*/vendor/*' '*/tests/*' --output-file coverage.info --ignore-errors inconsistent
	genhtml coverage.info --output-directory coverage_html
	@echo "Coverage report: coverage_html/index.html"

# Static analysis
analyze:
	scan-build --status-bugs $(MAKE) clean all

# Address-neutrality gate (PAL: KlSockAddr). The HTTP/connection protocol layer
# must speak KlSockAddr only; no platform struct sockaddr, no getaddrinfo/inet_*,
# no direct socket-header include. Address<->platform marshalling is confined to
# the socket providers + the resolve_sync / sockaddr_native seams. Mechanical
# backstop for docs/archive/designs/keel_sockaddr_design.md (Phase F); mirrors axis-audit Goal 4.
AXIS_PROTO_TUS = src/protocols/http/http_client_common.c src/protocols/http/http_client_sync.c src/protocols/http/http_client_async.c \
                 src/protocols/http/http_client_proxy.c \
                 src/protocols/http2/http2_client.c src/protocols/websocket/websocket_client.c \
                 src/protocols/http/http_connection.c src/protocols/http/http_server.c src/protocols/http2/http2_server.c src/protocols/websocket/websocket.c src/protocols/websocket/http_server_ws.c \
                 src/protocols/http/http_sse.c src/protocols/http/http_response.c src/protocols/http/http_redirect.c src/protocols/http/http_client_pool.c \
                 src/resolver_cache.c
check-sockaddr-neutral:
	@bad=0; \
	for f in $(AXIS_PROTO_TUS); do \
	  if grep -nE 'struct sockaddr|\bgetaddrinfo[[:space:]]*\(|\bfreeaddrinfo[[:space:]]*\(|\binet_(pton|ntop)[[:space:]]*\(|#[[:space:]]*include[[:space:]]*<(netdb\.h|netinet/|arpa/inet|sys/socket|sys/un\.h)>' "$$f"; then \
	    echo "AXIS VIOLATION: $$f names a platform socket address type/call"; bad=1; \
	  fi; \
	done; \
	if [ $$bad -ne 0 ]; then echo "check-sockaddr-neutral: FAILED"; exit 1; fi; \
	echo "check-sockaddr-neutral: OK ($(words $(AXIS_PROTO_TUS)) protocol TUs are KlSockAddr-only)"

# Tier-1 transport-boundary gate (R1). Complements check-sockaddr-neutral (host socket-ADDRESS types).
# DEFAULT-DENY: EVERY src/*.c + src/protocols/*/*.c is treated as an above-transport (protocol/util) TU that
# must NOT reach below the Tier-1 transports (KlListener/KlStream/KlDatagram) into engine/provider
# internals; no platform networking/event system header, no raw completion seam (completion.h), no
# completion tick (completion_io.h) or HTTP completion seam (completion_http.h); UNLESS it is in
# TIER1_INFRA: the layer that legitimately bridges
# Tier-1 to the engine/provider (event backends, socket providers, platform glue, the completion
# driver/adapters, the transport state machines, and the run-loop / async-connect drivers). This is
# the mechanical classification rule: a NEWLY ADDED protocol TU is governed automatically (it is not
# in TIER1_INFRA), so a new file cannot silently include completion.h/a platform header the way the
# old AXIS_PROTO_TUS-only manifest allowed (e.g. the src/protocols/http/ TUs http_router.c / http_cors.c /
# http1_chunked.c / http_body_reader_*.c / http1_parser_llhttp.c are now covered). A new INFRASTRUCTURE TU that needs these headers must be added to
# TIER1_INFRA below, with a reason. Include-based → robust vs the WSA*/overlapped mentions that appear
# only in explanatory comments (http_connection.c / http_response.c / http_client_sync.c). Backstop for
# docs/architecture/invariants.md I10; mirrors axis-audit Goal 4.
#
# TIER1_INFRA: the engine/provider/bridge layer (wildcards so new backends auto-classify; explicit
# for the transport machines + run-loop/async drivers). http_server.c / http_client_async.c live here because
# they drive the loop / async connect via the Keel completion tick (completion_io.h). Everything NOT here
# is governed.
TIER1_INFRA = $(wildcard src/event_*.c) $(wildcard src/socket_*.c) $(wildcard src/completion_*.c) \
              $(wildcard src/platform_*.c) $(wildcard src/protocols/http/http_server_plat_*.c) $(wildcard src/protocols/http/completion_*.c) $(wildcard src/protocols/http2/completion_*.c) $(wildcard src/protocols/websocket/completion_*.c) $(wildcard src/protocols/dns/dns_sys_*.c) \
              $(wildcard src/udp_cmsg*.c) $(wildcard src/stream*.c) $(wildcard src/datagram*.c) $(wildcard src/unix_socket_node*.c) \
              src/listener.c src/connect_op.c src/pipe_stream.c \
              src/event_ctx.c src/protocols/http/async.c src/protocols/http/http_server_core.c src/protocols/http/http_server.c src/protocols/http/http_client_async.c
# The forbidden-header regex (shared by the file scan and the self-canary below). Covers the
# completion + readiness/event platform interfaces (epoll/kqueue/eventfd/poll/select/io_uring/IOCP)
# and the socket-ADDRESS headers, plus the internal completion.h / completion_io.h / completion_http.h seams.
TIER1_FORBIDDEN_RE = \#[[:space:]]*include[[:space:]]*<(sys/epoll|sys/event|sys/eventfd|sys/poll|sys/select|poll|liburing|mswsock|winsock2|windows|netinet|arpa/inet|sys/socket|sys/un|netdb)\.h>|\#[[:space:]]*include[[:space:]]*<(netinet/|arpa/)|\#[[:space:]]*include[[:space:]]*"(completion|completion_io|completion_http|completion_pipe|platform_pipe)\.h"
# Named-pipe seam gate (docs/architecture/windows_named_pipes.md §6). Win32 pipe I/O stays in the two
# mechanics TUs and is overlapped only; no pipe symbol reaches the socket axis or a protocol TU; the
# transport names no consumer protocol. Default-deny over every tracked src/include/integrations file,
# self-canaried (tools/check_pipe_seam.sh).
check-pipe-seam:
	@sh tools/check_pipe_seam.sh

# Stale-name gate: the completion-lifetime token (KlCompLife, src/completion_life.{h,c}) was renamed
# from its datagram-era name once Windows Named Pipe streams became its second owner. Rejects the old
# names in code and living docs (docs/archive keeps them as history). Self-canaried.
check-no-dgram-life:
	@sh tools/check_no_dgram_life.sh

# Exported-symbol namespace gate: every exported kl_ symbol of the built archive is declared in the
# code of a supported public header, named kl_internal_ (private implementation), or a row of the
# porting-interface inventory (tools/data/porting_interface.tsv, each row with documented evidence and
# the pinned compatibility text); a stale or undocumented row fails too. The inventory is the only
# exception list. Self-canaried (-selftest). The -freestanding form builds every freestanding archive
# (serially: the recipes share object names) and gates each with llvm-nm, which the cross-target
# (PE) archives need; it fails when llvm-nm is not available.
check-symbol-namespace: $(KEEL_LIB)
	@NM="$(NM)" sh tools/check_symbol_namespace.sh $(KEEL_LIB)

check-symbol-namespace-selftest:
	@CC="$(CC)" sh tools/check_symbol_namespace.sh --selftest

FREESTANDING_ARCHIVE_TARGETS = freestanding-lib freestanding-lib-server freestanding-lib-dgram freestanding-lib-dns \
    freestanding-lib-selfcontained freestanding-lib-server-selfcontained freestanding-lib-dns-selfcontained \
    freestanding-lib-dgram-selfcontained
check-symbol-namespace-freestanding:
	@case "$(FREESTANDING_NM)" in *llvm-nm*) ;; *) echo "check-symbol-namespace-freestanding: llvm-nm not found (FREESTANDING_NM=$(FREESTANDING_NM)); it is required for the cross-target archives"; exit 1 ;; esac
	@for t in $(FREESTANDING_ARCHIVE_TARGETS); do $(MAKE) --no-print-directory $$t >/dev/null || { echo "check-symbol-namespace-freestanding: $$t failed"; exit 1; }; done
	@n=0; for a in libkeel_freestanding*.a; do [ -f "$$a" ] || continue; n=$$((n+1)); printf '%s: ' "$$a"; \
	  NM="$(FREESTANDING_NM)" sh tools/check_symbol_namespace.sh "$$a" || exit 1; done; \
	[ $$n -gt 0 ] || { echo "check-symbol-namespace-freestanding: no freestanding archive was built"; exit 1; }; \
	echo "check-symbol-namespace-freestanding: OK ($$n archives)"

# Close-on-exec gate: every descriptor Keel creates is close-on-exec, so an embedder that spawns
# children never hands them Keel's own event-loop, wakeup or splice descriptors. Covers creation
# sites tests/test_cloexec.c cannot reach at run time (lazy / rare paths). Self-canaried.
check-cloexec:
	@sh tools/check_cloexec.sh

# The CRust probe against a staged install of this build; writes build/alloc_align_probe.txt.
alloc-align-probe:
	@rm -rf build/alloc_align_stage; mkdir -p build/alloc_align_stage
	@$(MAKE) -s install DESTDIR=build/alloc_align_stage PREFIX=/keel >/dev/null
	@KEEL_ALLOC_VALUE='$(KEEL_ALLOC_VALUE)' KEEL_EXTRA_CFLAGS='$(KEEL_EXTRA_CFLAGS)' CC='$(CC)' \
	 KEEL_ALLOC_INFO='platform=$(KEEL_ALLOC_PLATFORM) origin=[$(KEEL_ALLOC_ORIGIN)] allocator-guarantee=$(KEEL_ALLOC_GUARANTEE_EFF)' \
	 sh tools/alloc_align/crust_probe.sh build/alloc_align_stage/keel/include build/alloc_align_probe.txt
	@rm -rf build/alloc_align_stage

# The KL_ALLOC_ALIGNMENT configuration contract (allocator.h, mk/alloc_alignment.mk): accept/reject
# compile probes for C, C++ and cl (when on PATH), self-canaried. Uses this build's value.
check-alloc-align:
	@CAA_VALUE='$(KEEL_ALLOC_VALUE)' CAA_INCDIR='$(KEEL_ALLOC_INCDIR)' \
	 CAA_PLATFORM='$(KEEL_ALLOC_PLATFORM)' CAA_GUARANTEE_TABLE='$(KEEL_ALLOC_GUARANTEE_TABLE)' \
	 MAKE='$(MAKE)' CC='$(CC)' CXX='$(CXX)' KEEL_EXTRA_CFLAGS='$(KEEL_EXTRA_CFLAGS)' sh tools/check_alloc_align.sh

# TLA+ models (verification/tla/README.md). check-tla runs TLC (the pinned tla2tools.jar, SHA-256
# verified, cached under ~/.cache/keel-tla, fetched on first use) over every model config and checks
# each against the outcome it declares: the fixed configs complete with no error, each negative
# control (MC_Buggy_*, MC_Defect_*, MC_Limit_*) and witness config violates exactly its named property
# with its triggering steps in the trace. Needs a JDK 11+. Two tiers (tools/check_tla.sh); when CI runs
# which is the policy in verification/tla/README.md ("Tiers"):
#   check-tla (= check-tla-full)  the full qualification: every config, negative controls included.
#                                 CI runs it on a pull request or push to main whose scope needs it
#                                 (check-tla-scope), nightly, on release/** branches and on demand;
#                                 required before a release (policy: no release target depends on it).
#   check-tla-subset              a bounded subset of the full tier for fast feedback, run by CI on
#                                 every pull request whose scope does not need the full tier (which
#                                 then runs instead): for a model with a tiers.txt manifest only its
#                                 `subset` configs. Not a qualification, and never a substitute for the
#                                 full tier where that is required: the claims tiers.txt lists
#                                 full-only are not checked.
#   check-tla-scope               which tier a change needs: `full` or `subset` with the reasons, for the
#                                 change from TLA_BASE (default origin/main) to this working tree
#                                 (tools/tla_scope.sh; TLA_LABELS passes pull request labels).
# Both first validate the manifests and the coverage record (verification/tla/coverage.tsv) without
# TLC; check-tla-manifest does only that (no JDK). check-tla-record rewrites the record after a
# reviewed change. TLC_JOBS processes run at once (default: one per CPU, capped by RAM); each is TLC
# -workers 1 -fp 0 -seed 0 -lncheck final, so the results do not depend on it. check-tla-sync is the
# dependency-free drift gate: every symbol a spec's Models: block cites still exists, and no modeled
# file changed since its reviewed base (verification/tla/*/model-sync.txt) without the spec or a
# recorded "model unchanged" reason. Self-tested.
check-tla:
	@sh tools/check_tla.sh --tier full

check-tla-full: check-tla

check-tla-subset:
	@sh tools/check_tla.sh --tier subset

check-tla-manifest:
	@sh tools/check_tla.sh --check-manifest

check-tla-record:
	@sh tools/check_tla.sh --record

check-tla-selftest:
	@sh tools/check_tla.sh --selftest
	@sh tools/tla_scope.sh --selftest

TLA_BASE ?= origin/main
TLA_LABELS ?=
check-tla-scope:
	@sh tools/tla_scope.sh --base '$(TLA_BASE)' --labels '$(TLA_LABELS)'

check-tla-sync:
	@sh tools/check_tla_sync.sh

check-tla-sync-selftest:
	@sh tools/check_tla_sync.sh --selftest

check-tier1-boundary:
	@bad=0; \
	for f in src/*.c src/protocols/*/*.c; do \
	  case " $(TIER1_INFRA) " in *" $$f "*) continue ;; esac; \
	  if grep -nE '$(TIER1_FORBIDDEN_RE)' "$$f"; then \
	    echo "TIER-1 VIOLATION: $$f (above the transport boundary) includes a platform/backend header"; bad=1; \
	  fi; \
	done; \
	if [ $$bad -ne 0 ]; then echo "check-tier1-boundary: FAILED, an above-transport TU reaches a backend header; if it is infrastructure, add it to TIER1_INFRA with a reason"; exit 1; fi; \
	for h in '<poll.h>' '<sys/poll.h>' '<sys/select.h>' '<sys/epoll.h>' '<winsock2.h>' '"completion.h"' '"completion_io.h"' '"completion_http.h"' '"completion_pipe.h"' '"platform_pipe.h"'; do \
	  if ! printf '#include %s\n' "$$h" | grep -qE '$(TIER1_FORBIDDEN_RE)'; then \
	    echo "check-tier1-boundary: SELF-TEST FAILED, the forbidden-header regex no longer matches $$h"; exit 1; \
	  fi; \
	done; \
	echo "check-tier1-boundary: OK (default-deny: every src/ + src/protocols/ TU stays above Tier-1 except $(words $(TIER1_INFRA)) allowlisted infrastructure TUs; self-canary green)"

# Documentation-reference gate (R0). Every in-repo path a living-architecture doc links to must
# resolve to a file that exists; so an architecture claim can never point at code/contract/gate
# that has been renamed or deleted. Narrow by construction: only the two living docs are scanned,
# only markdown links (`](target)`), and each target is resolved relative to the doc's directory
# (so `../include/keel/stream.h`, `datagram_contract.md`, `audits/README.md` all check). External
# (http/mailto) and pure `#anchor` links are skipped. Backstop for docs/architecture/invariants.md.
# The release documents (CHANGELOG.md and the migration guides) are scanned too, and for them every
# repository path written in backticks as `docs/...md` must also exist (resolved from the repository
# root), so a release note cannot cite a guide or contract that is not in the tree.
DOC_REF_FILES = docs/architecture/overview.md docs/architecture/invariants.md \
                CHANGELOG.md $(sort $(wildcard docs/migrations/*.md))
DOC_PATH_FILES = CHANGELOG.md $(sort $(wildcard docs/migrations/*.md))
check-allocator-boundaries:
	@sh tools/f2_allocator_boundaries.sh --selftest
	@sh tools/f2_allocator_boundaries.sh

# F2-1b: mechanical enforcement of the public-header contract against the accepted inventories and
# classifications. Composes: extraction canaries + exact inventory/classification joins
# (f2_public_inventory.sh), standalone staged C11/C++11 header compilation with a negative canary
# (f2_standalone_headers.sh), and the linkage guards with their negative controls (f2_opaque_probe.sh,
# f2_cxx_link_test.sh). No behavior; purely a gate.
check-install:
	@MAKE="$(MAKE)" sh tools/f2_install_test.sh

# F2-3: build, link, and RUN an out-of-tree C consumer against the INSTALLED library using only a
# staged prefix + pkg-config (logical PREFIX and DESTDIR staging), confirming no repo/vendor include
# leakage and that keel.pc selects the right library + platform-private link flags.
check-installed-consumer:
	@MAKE="$(MAKE)" sh tools/f2_installed_consumer.sh

# The MSVC-side equivalent of check-public-headers' standalone property. Separate target rather than a
# bilingual rewrite of a working gate: tools/f2_standalone_headers.sh spells -fsyntax-only and has a C++
# pass that would need different flags entirely. Needs `source scripts/msvc-env.sh` first.
check-msvc-headers:
	@KEEL_ALLOC_CFLAG='$(KEEL_ALLOC_INCFLAG) $(KEEL_ALLOC_CFLAG)' sh tools/msvc_standalone_headers.sh

check-public-headers:
	@sh tools/f2_public_inventory.sh --selftest
	@sh tools/f2_public_inventory.sh --check
	@MAKE="$(MAKE)" sh tools/f2_standalone_headers.sh
	@MAKE="$(MAKE)" sh tools/f2_opaque_probe.sh >/dev/null && echo "opaque-probe: OK (opaque public types reject layout access; pointer use links; C + C++)"
	@MAKE="$(MAKE)" sh tools/f2_cxx_link_test.sh >/dev/null && echo "cxx-link: OK (C++ links the C archive with guards; unguarded linkage fails)"
	@echo "check-public-headers: OK"

# F2-4: the public-function coverage manifest is an exact, default-deny join - every public function is
# classified with concrete evidence (no unreviewed rows, no empty citations). Delegates to the exact
# coverage-manifest check (and its extraction canaries) in f2_public_inventory.sh.
check-public-coverage:
	@sh tools/f2_public_inventory.sh --selftest
	@sh tools/f2_public_inventory.sh --check
	@echo "check-public-coverage: OK"

# The release-readiness records (docs/release/) cite contracts, models and gates the same way.
DOC_REF_FILES += $(sort $(wildcard docs/release/*.md))
check-doc-refs:
	@bad=0; \
	for doc in $(DOC_REF_FILES); do \
	  if [ ! -f "$$doc" ]; then echo "check-doc-refs: MISSING doc $$doc"; bad=1; continue; fi; \
	  dir=`dirname "$$doc"`; \
	  refs=`grep -oE '\]\([^)]+\)' "$$doc" | sed -E 's/^\]\(//; s/\)$$//'`; \
	  for ref in $$refs; do \
	    case "$$ref" in \
	      http://*|https://*|mailto:*|\#*) continue ;; \
	    esac; \
	    path=`printf '%s' "$$ref" | sed -E 's/#.*$$//'`; \
	    [ -z "$$path" ] && continue; \
	    if [ ! -e "$$dir/$$path" ]; then echo "check-doc-refs: $$doc -> broken link: $$path"; bad=1; fi; \
	  done; \
	done; \
	for doc in $(DOC_PATH_FILES); do \
	  for path in `grep -oE '\`docs/[^\` ]+\.md' "$$doc" | sed 's/^\`//' | LC_ALL=C sort -u`; do \
	    if [ ! -e "$$path" ]; then echo "check-doc-refs: $$doc -> missing document: $$path"; bad=1; fi; \
	  done; \
	done; \
	if [ $$bad -ne 0 ]; then echo "check-doc-refs: FAILED"; exit 1; fi; \
	echo "check-doc-refs: OK ($(words $(DOC_REF_FILES)) docs, all in-repo links resolve; $(words $(DOC_PATH_FILES)) release docs, every cited docs/ path exists)"

# Test-layout ownership gate (§9.6). Enforces the EXACT authorized test-source layout recorded in
# tests/test-layout.manifest (basename→path map), so a protocol test cannot drift to the wrong home
# and a new/renamed/duplicated test cannot land unclassified. Rejects: (a) a file whose real path is
# not the manifested one (mismatch, wrong family/dir), (b) a basename at two paths (duplicate/leftover
# copy), (c) any test_*.c/smoke_*.c not in the manifest (unknown), (d) a tests/protocols/<x>/ dir where
# <x> is not one of the five frozen families. Scopes to test_*.c + smoke_*.c (helpers/fixtures/
# freestanding harnesses are not suites). Self-canary included.
TEST_LAYOUT_FAMILIES = http http2 websocket dns proxy_protocol
check-test-layout:
	@bad=0; tmp=`mktemp`; \
	git ls-files 'tests/test_*.c' 'tests/smoke_*.c' 'tests/protocols/*/test_*.c' 'tests/protocols/*/smoke_*.c' | LC_ALL=C sort > $$tmp; \
	unknown=`grep -vxF -f tests/test-layout.manifest $$tmp || true`; \
	missing=`grep -vxF -f $$tmp tests/test-layout.manifest || true`; \
	if [ -n "$$unknown" ]; then echo "$$unknown" | sed 's/^/  UNMAPPED (mismatch\/unknown path): /'; bad=1; fi; \
	if [ -n "$$missing" ]; then echo "$$missing" | sed 's/^/  MISSING (manifested but absent): /'; bad=1; fi; \
	dups=`awk -F/ '{print $$NF}' $$tmp | LC_ALL=C sort | uniq -d`; \
	if [ -n "$$dups" ]; then echo "$$dups" | sed 's/^/  DUPLICATE basename: /'; bad=1; fi; \
	rm -f $$tmp; \
	for d in `git ls-files 'tests/protocols/*/*' | sed -E 's#tests/protocols/([^/]+)/.*#\1#' | LC_ALL=C sort -u`; do \
	  case " $(TEST_LAYOUT_FAMILIES) " in *" $$d "*) ;; *) echo "  UNKNOWN family dir: tests/protocols/$$d/"; bad=1 ;; esac; \
	done; \
	if ! grep -qxF 'tests/protocols/http/test_http_overflow.c' tests/test-layout.manifest; then \
	  echo "check-test-layout: SELF-TEST FAILED, manifest lost a known split file"; exit 1; fi; \
	if grep -qxF 'tests/test_overflow.c' tests/test-layout.manifest; then \
	  echo "check-test-layout: SELF-TEST FAILED, manifest still lists a retired pre-split path"; exit 1; fi; \
	if [ $$bad -ne 0 ]; then echo "check-test-layout: FAILED, the test tree diverges from tests/test-layout.manifest (§9.6); update the manifest in the SAME commit that moves a test"; exit 1; fi; \
	echo "check-test-layout: OK (`wc -l < tests/test-layout.manifest | tr -d ' '` authorized test sources; families: $(TEST_LAYOUT_FAMILIES))"

# Stale-name gate (D3-3): the KlUdp/KlUdpServer object API was deleted; fail if it reappears in the
# code tree (src/ include/ tests/ integrations/). TWO INDEPENDENT scans, so an allowed cmsg helper on a
# line can NEVER conceal a forbidden name (a whole-line `grep -v` filter would let `KlUdp x; kl_udp_win_is_icmp_report()`
# through):
#   1. Object TYPES (KlUdp / KlUdpServer / KlUdpConfig / KlUdpTransport / KlUdpDatagram / KlUdpHandlerFn /
#      KlUdpRxMeta); rejected EVERYWHERE, no allowlist, no file exclusion (they are fully deleted, incl.
#      inside the cmsg TUs).
#   2. Function TOKENS (kl_udp_<name>): each occurrence extracted INDIVIDUALLY (grep -o → one token per
#      output line, keeping its file:line), then only the retained Winsock inline helper family
#      kl_udp_win_* is allowed (the shared cmsg helpers are private, kl_internal_udp_*, which this token
#      regex never extracts). A token
#      like kl_udp_init on a mixed line is surfaced on its own output line and cannot be masked.
# Historical design docs under docs/ are NOT scanned; their recorded history stands. Binary files are
# skipped (-I). Permanent mixed-line canary proves an allowed helper conceals neither KlUdp nor kl_udp_init.
KLUDP_TYPES_RE = \bKlUdp(Server|Config|Transport|Datagram|HandlerFn|RxMeta)?\b
KLUDP_FN_RE    = kl_udp_[A-Za-z0-9_]+
KLUDP_FN_ALLOW = kl_udp_win_[a-z0-9_]+
check-no-kludp:
	@bad=0; \
	canary='KlUdp x; kl_udp_win_is_icmp_report(e); kl_udp_init(b)'; \
	if ! printf '%s\n' "$$canary" | grep -qE '$(KLUDP_TYPES_RE)'; then \
	  echo "check-no-kludp: SELF-TEST FAILED, object-type regex no longer detects KlUdp on a mixed line"; exit 1; fi; \
	leak=`printf '%s\n' "$$canary" | grep -oE '$(KLUDP_FN_RE)' | grep -vxE '$(KLUDP_FN_ALLOW)'`; \
	if [ "$$leak" != "kl_udp_init" ]; then \
	  echo "check-no-kludp: SELF-TEST FAILED, a cmsg helper concealed kl_udp_init on a mixed line (surfaced: '$$leak')"; exit 1; fi; \
	types=`grep -rInE '$(KLUDP_TYPES_RE)' src include tests integrations 2>/dev/null`; \
	if [ -n "$$types" ]; then echo "$$types"; echo "check-no-kludp: FAILED, a deleted KlUdp object TYPE reappeared (rejected tree-wide)"; bad=1; fi; \
	fns=`grep -rInoE '$(KLUDP_FN_RE)' src include tests integrations 2>/dev/null | grep -vE ':($(KLUDP_FN_ALLOW))$$'`; \
	if [ -n "$$fns" ]; then echo "$$fns"; echo "check-no-kludp: FAILED, a deleted kl_udp_* object function reappeared (allowlist: the kl_udp_win_* inline helpers only)"; bad=1; fi; \
	if [ $$bad -ne 0 ]; then exit 1; fi; \
	echo "check-no-kludp: OK (object types rejected tree-wide; every kl_udp_* token is a retained Winsock inline helper)"

# Stale-name gate (T4): the HTTP taxonomy rename (KlServer->KlHttpServer, KlClient->KlHttpClient,
# KlRequest/KlResponse/KlConn/KlRouter/.../KlH2*->KlHttp*/KlHttp1*/KlHttp2*, kl_server_/kl_client_/kl_h2_
# -> kl_http_*, KL_H2_/KL_CLIENT_/... -> KL_HTTP*) is complete; fail if any OLD public name reappears in
# code or LIVING docs. FOUR INDEPENDENT scans (the check-no-kludp lesson -- a whole-line
# grep -v cannot mask a forbidden token co-located with an allowed one):
#   1. Object TYPES -- the exact freeze-S9 identifier list, \b-anchored (so KlConn never matches the
#      generic KlConnectOp; longer names precede their prefixes so KlClientPool wins over KlClient).
#   2. Constant PREFIXES/tokens -- the old KL_ families (KL_CONN_/KL_BODY_/KL_CLIENT_/KL_H2_/KL_PARSE_/
#      KL_CHUNK_/KL_MP_/KL_CORS_/KL_CPOOL_/KL_REDIRECT_/KL_TRANSPORT_/KL_LOG_) + the exact stragglers.
#   3. Function TOKENS -- old kl_ families extracted individually (grep -o); the retained generic roots
#      (kl_socket_/kl_stream_/kl_datagram_/kl_event_/kl_compress_/kl_decompress_/kl_ws_/...) never match,
#      and the new kl_http*/kl_internal_comp_http2_ names are outside every pattern.
#   4. Deleted module FILENAMES -- the old header/TU names (server.h, request.h, connection.c, server_h2.c,
#      client_async.c, h2_client.h, proto_hooks.c, keel_h2_nghttp2.h, ...) so living docs/comments never
#      point at a nonexistent file. Bare-anchored for unambiguous names; the two basenames that also exist
#      as retained example scenarios (sse.c, h2_client.c) are flagged ONLY when path-qualified as src/, so
#      examples/sse.c and examples/h2_client.c (and the example-only h2_server.c) stay allowed.
# SCAN SET = code (src include tests examples bench fuzz integrations) + the LIVING docs:
# README/CLAUDE/AGENTS/CONTRIBUTING, examples' & integrations' READMEs (via their dirs), site/index.html,
# and the docs/ that describe CURRENT public behavior/API -- the living architecture docs
# (architecture/overview, architecture/invariants, architecture/public_api) plus the contracts,
# operations, and roadmap docs (contracts/{alpn_policy,async_lifecycle,compatibility,stream,streaming},
# operations/capability_matrix, roadmap/roadmap). OUTSIDE the scan set BY DESIGN (they
# record old names as history): genuine design/audit/phase records under docs/ (phase*/r3*/*_design/*audit,
# datagram/pal/dns/udp designs), this freeze, the taxonomy prompts, generated docs/api/, untracked
# site/build/, and the Makefile itself (it DEFINES the regexes+canaries below, so it would self-match --
# exactly as check-no-kludp's KLUDP_* block contains KlUdp/kl_udp_; its comments are reconciled by hand).
# Binary files skipped (-I). Permanent mixed-line canaries prove a co-located new name masks neither an old
# type/constant nor an old function token.
check-no-httplegacy:
	@sh tools/check_no_httplegacy.sh

# ── R4 boundary gates (frozen §6.2): FINAL src/protocols/ + integrations/<role>/<backend>/ layout ──
# Permanently enforce the three-axis ownership split. Default-deny, self-canaried, file:line, binary-
# skip, BSD+GNU-portable. G1–G3 classify EVERY #include token (both <...> and "...") against
# inventories DERIVED FROM THE TREE (tools/check_boundaries.sh), so neither an include-search-path
# escape (<http_internal.h>) nor a newly named header can slip past a fixed regex. G4 is a committed
# ownership manifest (src/substrate-tus.manifest) so a NEW bare-src .c fails until it is declared
# substrate or moved under src/protocols/<fam>/; the case dynamic derivation cannot decide.
#   G1 check-substrate-purity        : src/*.{c,h} (substrate) may not include a protocol header
#   G2 check-protocol-no-integration : src/protocols/**/*.{c,h} may not include an integration adapter header
#   G3 check-integration-seam        : integrations reach src/ only via the frozen §6.3 seam allowlist; never a protocol header
#   G4 check-protocol-home           : every bare-src .c is manifest-declared substrate; protocol impl .c lives only under src/protocols/<fam>/
check-substrate-purity:
	@sh tools/check_boundaries.sh G1

check-protocol-no-integration:
	@sh tools/check_boundaries.sh G2

check-integration-seam:
	@sh tools/check_boundaries.sh G3

check-protocol-home:
	@bad=0; \
	git ls-files 'src/*.c' | grep -vE '^src/protocols/' | LC_ALL=C sort > /tmp/keel_g4_tracked; \
	grep -vE '^[[:space:]]*(#|$$)' src/substrate-tus.manifest | LC_ALL=C sort > /tmp/keel_g4_manifest; \
	if grep -qxF 'src/http_router.c' /tmp/keel_g4_manifest; then \
	  echo "check-protocol-home: SELF-TEST FAILED, manifest unexpectedly declares a protocol .c (src/http_router.c) as substrate"; rm -f /tmp/keel_g4_tracked /tmp/keel_g4_manifest; exit 1; fi; \
	unclassified=`grep -vxFf /tmp/keel_g4_manifest /tmp/keel_g4_tracked`; \
	if [ -n "$$unclassified" ]; then echo "$$unclassified"; echo "check-protocol-home: FAILED (G4), bare-src .c not declared in src/substrate-tus.manifest (unclassified addition; declare it substrate there OR move it under src/protocols/<fam>/)"; bad=1; fi; \
	stale=`grep -vxFf /tmp/keel_g4_tracked /tmp/keel_g4_manifest`; \
	if [ -n "$$stale" ]; then echo "$$stale"; echo "check-protocol-home: FAILED (G4), src/substrate-tus.manifest lists a bare-src .c that no longer exists"; bad=1; fi; \
	rm -f /tmp/keel_g4_tracked /tmp/keel_g4_manifest; \
	if [ $$bad -ne 0 ]; then exit 1; fi; \
	echo "check-protocol-home: OK (G4, every bare-src .c is manifest-declared substrate; protocol impl .c lives only under src/protocols/<fam>/)"

# check-old-layout (S4-1): the single authoritative resurrection gate. Rejects re-introduction of
# every deleted layout: top-level protocols/, old flat integration homes, spikes/, parsers/, and an
# unclassified integration file at a backend root (exact ownership via integrations/non-test-files.
# manifest, case 5). Absorbs the former check-no-interim-paths. Protocol test placement inside the
# tests/ tree stays owned by check-test-layout. See tools/check_old_layout.sh.
check-old-layout:
	@sh tools/check_old_layout.sh

# F2-D resurrection gate: KlEventLoop.fd stays removed (the epoll/kqueue descriptor is backend-owned
# private state in loop->_backend). Default-deny, self-canaried, file:line diagnostics. Standalone
# only; not enrolled in the aggregate/remote CI gate set until F2-6.
check-no-eventloop-fd:
	@sh tools/check_no_eventloop_fd.sh

# Comments-only milestone/phase archaeology gate (C2-6). Scans every tracked first-party .c/.h
# (vendor/ excluded), extracting COMMENT text only via a real C-comment state machine; so string
# literals, including the UEFI/lwIP self-test CI-oracle output markers ("6.4c: GO", "S-4: GO",
# "P9-3 PASS"), are naturally ignored, and rejects historical milestone/phase/finding/step token
# families. Historical matching is PRECISE so legitimate local scenario catalogs pass (raw_send
# B1..B11, raw_dns B1/B2) and ordinary text is not caught (UTF-8 is not F-8, E2E is not E2, lowercase
# "phase 1"/"two-phase" prose is not a milestone). NO file, line, or marker exceptions. Positive +
# negative self-canaries run first and abort if the scanner regresses. Design/history docs under
# docs/ are NOT scanned; their recorded milestone history stands (as the other stale-name gates do).
check-no-milestones:
	@perl tools/check_no_milestones.pl

# Em-dash gate (C3-7). Rejects the exact codepoint U+2014 anywhere in a tracked, non-binary file
# (git ls-files -z, only vendor/ excluded, binaries skipped by a raw-byte NUL check). Full-text, no format allowlist
# and no other exceptions. The script is itself em-dash-free (the four
# glyphs it reasons about are written as \x byte escapes). Positive + negative self-canaries
# (U+2014 flags; box-drawing U+2500 / en-dash U+2013 / minus U+2212 do not) run before the tree scan.
check-no-em-dash:
	@perl tools/check_no_em_dash.pl

# Axis-ownership guard: the AF_UNIX filesystem-node lifecycle stays in the substrate module
# (src/unix_socket_node*.c) and must not return to src/protocols/ (comments/strings stripped).
check-no-fsnode-in-protocols:
	@perl tools/check_no_fsnode_in_protocols.pl

# Site gate (C5-4). Offline, dependency-free validator for site/ (core Perl only):
# required deployable assets, unique ids, internal-fragment + local-asset resolution,
# JSON-LD parsing, required metadata, table captions/scopes, landmarks, decorative-SVG
# treatment, absence of runtime third-party resources, full class-to-stylesheet coverage
# (escaped selectors accounted for), and two isolated builds with matching manifests + hashes.
# Delegates to the site Makefile so there is one implementation; never touches site/build/.
check-site:
	@$(MAKE) -C site check


# Scoped suppressions for documented false-positives (not real defects):
#  - dns_resolver.c unusedStructMember / knownConditionTrueFalse: cppcheck explores the
#    KEEL_FREESTANDING config, where the DNS-over-TCP fallback (the whole KlDnsTcp struct usage +
#    its functions) is `#ifndef KEEL_FREESTANDING`-compiled-out and dns_hosts_lookup is a stub that
#    returns 0 (no filesystem). Both are fully used in the hosted build; the findings exist only in
#    that stub config.
#  - event_{iocp,iouring,pollcomp}.c constParameterCallback: `life` on cancel_dgram/retire_dgram is
#    fixed non-const by the KlCompletionOps vtable signature; const-ing one impl would mismatch the
#    vtable and require casting the installed function pointers, which cppcheck itself warns about.
# The allocation alignment reaches cppcheck through the configured include directory only, never as
# a -D: any -D makes cppcheck check just that one configuration (every other macro undefined), which
# lands on the #error of a platform the build is not for. -U_MSVC_LANG: the sources are C, and only
# MSVC's C++ mode defines it (allocator.h's C++ branch), so it is not a configuration to explore.
cppcheck:
	cppcheck --enable=all --inline-suppr --suppress=missingIncludeSystem \
	  --suppress=unusedFunction --suppress=checkersReport \
	  --suppress=toomanyconfigs --suppress=staticFunction \
	  --suppress=normalCheckLevelMaxBranches \
	  --suppress=unmatchedSuppression \
	  --suppress=unusedStructMember:src/protocols/dns/dns_resolver.c \
	  --suppress=knownConditionTrueFalse:src/protocols/dns/dns_resolver.c \
	  --suppress=constParameterCallback:src/event_iocp.c \
	  --suppress=constParameterCallback:src/event_iouring.c \
	  --suppress=constParameterCallback:src/event_pollcomp.c \
	  -UKEEL_PLATFORM_LWIP -U_MSVC_LANG \
	  --error-exitcode=1 $(KEEL_ALLOC_INCFLAG) -Iinclude -Ivendor/llhttp -Isrc -Isrc/protocols/http -Isrc/protocols/http2 -Isrc/protocols/websocket src/

# Readiness event-identity audit gate (step 6B-2): every readiness kl_event_add/mod must register
# the raw KlStream (&conn->stream) as udata, not a bare KlHttpConn. Pointer equality (stream is the
# leading member) hides regressions from behavioral tests. tools/check_readiness_identity.pl parses
# whole call expressions (balanced parens), so it catches BOTH single-line and multiline calls. The
# completion accept path (completion_http_server.c) still registers KlHttpConn until 6B-3 and is excluded.
check-readiness-identity:
	@perl tools/check_readiness_identity.pl \
	     src/protocols/http/http_server.c src/protocols/http/async.c src/protocols/http/http_server_core.c src/protocols/http/completion_http_server.c \
	     src/protocols/websocket/http_server_ws.c \
	  && echo "readiness-identity: OK, all connection registrations use &conn->stream"

# Exhaustiveness of KlHttpConnState dispatch. The compiler does the real work: -Wall enables
# -Wswitch, which errors under -Werror when an enum switch omits a member and has no default:.
# A default: silences that completely, so this gate keeps the default: out, which is the part review
# does not catch. See docs/contracts/early_rejection_drain.md; #270 is the cost of not having it.
# Backend isolation (#280): build two backends back to back WITHOUT cleaning and assert the archive
# contains exactly one event backend. Deliberately NOT in CI: each CI job builds a single backend
# from a fresh checkout, so CI cannot observe the failure this guards, and wiring it in would add two
# full library builds to a job for no signal. It is the switching workflow, a developer concern, so
# it is a local target you can run after touching the object or archive rules.
check-backend-isolation:
	@set -e; \
	a=$(word 1,$(KEEL_ISOLATION_BACKENDS)); b=$(word 2,$(KEEL_ISOLATION_BACKENDS)); \
	echo "building $$a, then $$b, with no clean in between"; \
	$(MAKE) BACKEND=$$a >/dev/null; \
	$(MAKE) BACKEND=$$b >/dev/null; \
	n=$$($(AR) t $(KEEL_LIB) | grep -cE '$(KEEL_EVENT_TU_RE)' || true); \
	if [ "$$n" != "1" ]; then \
	  echo "check-backend-isolation: FAIL - $(KEEL_LIB) holds $$n event backends:"; \
	  $(AR) t $(KEEL_LIB) | grep -E '$(KEEL_EVENT_TU_RE)'; \
	  echo "  A backend switch reused objects or kept stale archive members. See the OBJDIR and"; \
	  echo "  KEEL_STAMP comments in this Makefile."; exit 1; \
	fi; \
	$(MAKE) BACKEND=$$a >/dev/null; \
	m=$$($(AR) t $(KEEL_LIB) | grep -cE '$(KEEL_EVENT_TU_RE)' || true); \
	if [ "$$m" != "1" ]; then \
	  echo "check-backend-isolation: FAIL - switching back left $$m event backends"; exit 1; \
	fi; \
	echo "backend-isolation: OK ($$a <-> $$b, one event backend per archive, no clean needed)"

# Every native socket-runtime boundary must state the PAL invariant (src/platform_socket.h). Keel used
# to get this from a GCC/Clang load-time constructor; MSVC has none, so it is now a convention in the
# source, and this keeps the convention true. See tools/check_winsock_init.pl for why it matters.
check-winsock-init:
	@perl tools/check_winsock_init.pl $(wildcard src/*_win.c src/protocols/*/*_win.c) \
	  src/socket_winsock.c src/event_winselect.c src/event_iocp.c src/resolve_sync.c \
	  tests/net_compat_win.c tests/test_datagram_public.c tests/loopback_listener.h

check-winsock-init-selftest:
	@perl tools/check_winsock_init.pl tests/fixtures/winsock_init_good.c >/dev/null 	  && echo "selftest: good fixture PASSED (as expected)" 	  || { echo "selftest FAIL: clean fixture was flagged"; exit 1; }
	@if perl tools/check_winsock_init.pl tests/fixtures/winsock_init_bad.c 2>/dev/null; then 	  echo "selftest FAIL: an ungated Winsock call was NOT flagged"; exit 1; 	 else 	  echo "selftest: ungated fixture flagged (as expected)"; 	fi

check-state-dispatch:
	@perl tools/check_state_dispatch.pl src/protocols/http/http_server.c src/protocols/http/async.c src/protocols/http/completion_http_server.c src/protocols/http/http_server_core.c

# Self-test: a clean fixture must pass, and one whose default: hides a missing state must fail.
check-state-dispatch-selftest:
	@perl tools/check_state_dispatch.pl tests/fixtures/state_dispatch_good.c >/dev/null \
	  && echo "selftest: good fixture PASSED (as expected)" \
	  || { echo "selftest FAIL: clean fixture was flagged"; exit 1; }
	@if perl tools/check_state_dispatch.pl tests/fixtures/state_dispatch_bad.c 2>/dev/null; then \
	  echo "selftest FAIL: a default: over KlHttpConnState was NOT flagged"; exit 1; \
	else \
	  echo "selftest: default: fixture flagged (as expected)"; \
	fi

# Self-test the audit gate against fixtures with single-line AND multiline violations (must FAIL)
# and a clean fixture (must PASS), proving the gate actually detects multiline regressions.
check-readiness-identity-selftest:
	@perl tools/check_readiness_identity.pl tests/fixtures/readiness_identity_good.c \
	  && echo "selftest: good fixture PASSED (as expected)" \
	  || { echo "selftest FAIL: clean fixture was flagged"; exit 1; }
	@if perl tools/check_readiness_identity.pl tests/fixtures/readiness_identity_bad.c 2>/dev/null; then \
	  echo "selftest FAIL: bad fixture (single-line + multiline violations) was NOT flagged"; exit 1; \
	else \
	  echo "selftest: bad fixture flagged (as expected)"; \
	fi

# W^X / no-runtime-codegen regression guard.
# See SECURITY.md "Architectural Guarantees" for the invariant.
wx-guard:
	@sh tests/no_codegen_surface.sh

# Fuzz testing (requires clang with libFuzzer)
# On Linux: make fuzz CC=clang
# On macOS: make fuzz CC=/opt/homebrew/opt/llvm@18/bin/clang
FUZZ_CFLAGS = -std=c11 -g -O1 -fsanitize=fuzzer,address,undefined \
              -fno-omit-frame-pointer $(KEEL_ALLOC_INCFLAG) -Iinclude $(KEEL_ALLOC_CFLAG) -Ivendor/llhttp

# The fuzzers link a SEPARATE instrumented build of the library: every library
# object is compiled with SanitizerCoverage (-fsanitize=fuzzer-no-link) + ASan +
# UBSan, so libFuzzer actually explores the parsers AND memory-checks them.
# Linking the plain libkeel.a (uninstrumented) would fuzz only the harness: no
# coverage feedback and, worse, no ASan on the library code. Objects use a
# .fuzz.o suffix so they never collide with the normal build. `-w` because the
# production build already enforces -Werror; here we only want instrumentation.
FUZZ_INSTR_CFLAGS = -std=c11 -g -O1 -fsanitize=fuzzer-no-link,address,undefined \
                    -fno-omit-frame-pointer -w $(KEEL_ALLOC_INCFLAG) -Iinclude $(KEEL_ALLOC_CFLAG) -Ivendor/llhttp \
                    $(FUZZ_PLATFORM_CFLAGS) $(MINIZ_CFLAGS)
FUZZ_LIB = libkeel_fuzz.a
FUZZ_LIB_OBJ = $(CORE_SRC:%.c=%.fuzz.o) $(LLHTTP_SRC:%.c=%.fuzz.o) \
               $(COMPRESS_MINIZ_SRC:%.c=%.fuzz.o)

%.fuzz.o: %.c
	$(CC) $(FUZZ_INSTR_CFLAGS) $(EXTRA_INC) -c -o $@ $<
# Protocol + interim-src fuzz objects need the same seam includes as their plain-object twins.
src/protocols/%.fuzz.o: EXTRA_INC = -Isrc -Isrc/protocols/http -Isrc/protocols/http2

$(FUZZ_LIB): $(FUZZ_LIB_OBJ)
	$(AR) rcs $@ $^

fuzz/fuzz_parser: fuzz/fuzz_parser.c $(FUZZ_LIB)
	$(CC) $(FUZZ_CFLAGS) -o $@ $< $(FUZZ_LIB) $(LDFLAGS)

fuzz/fuzz_multipart: fuzz/fuzz_multipart.c $(FUZZ_LIB)
	$(CC) $(FUZZ_CFLAGS) -o $@ $< $(FUZZ_LIB) $(LDFLAGS)

fuzz/fuzz_websocket: fuzz/fuzz_websocket.c $(FUZZ_LIB)
	$(CC) $(FUZZ_CFLAGS) -o $@ $< $(FUZZ_LIB) $(LDFLAGS)

fuzz/fuzz_response_parser: fuzz/fuzz_response_parser.c $(FUZZ_LIB)
	$(CC) $(FUZZ_CFLAGS) -o $@ $< $(FUZZ_LIB) $(LDFLAGS)

fuzz/fuzz_dns: fuzz/fuzz_dns.c $(FUZZ_LIB)
	$(CC) $(FUZZ_CFLAGS) -o $@ $< $(FUZZ_LIB) $(LDFLAGS)

fuzz/fuzz_proxy: fuzz/fuzz_proxy.c $(FUZZ_LIB)
	$(CC) $(FUZZ_CFLAGS) -o $@ $< $(FUZZ_LIB) $(LDFLAGS)

fuzz/fuzz_url: fuzz/fuzz_url.c $(FUZZ_LIB)
	$(CC) $(FUZZ_CFLAGS) -o $@ $< $(FUZZ_LIB) $(LDFLAGS)

# Decompression fuzzer needs the miniz backend compiled into FUZZ_LIB:
#   make fuzz-decompress KEEL_COMPRESS=miniz MINIZ_DIR=/path/to/miniz CC=clang
fuzz/fuzz_decompress: fuzz/fuzz_decompress.c $(FUZZ_LIB)
	$(CC) $(FUZZ_CFLAGS) $(MINIZ_CFLAGS) -o $@ $< $(FUZZ_LIB) $(LDFLAGS)
fuzz-decompress: fuzz/fuzz_decompress

# Opt-in regression test for the streaming gzip trailer (CRC32 + ISIZE) verification in
# decompress_miniz.c. Bring-your-own miniz (any source layout under MINIZ_DIR):
#   make decompress-miniz-test MINIZ_DIR=/path/to/miniz
# (The miniz codec backend is otherwise not exercised in CI.) Built with ASan+UBSan;
# miniz sources are compiled with relaxed warnings, the adapters + test under -Werror.
decompress-miniz-test: $(KEEL_LIB)
	@test -n "$(MINIZ_DIR)" || { echo "decompress-miniz-test: set MINIZ_DIR=/path/to/miniz"; exit 1; }
	@set -e; mzobj=""; \
	for f in $(MINIZ_DIR)/*.c; do \
	  o="integrations/codec/miniz/tests/mz_$$(basename $$f .c).o"; \
	  $(CC) -w -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -I$(MINIZ_DIR) -DMINIZ_NO_ARCHIVE_APIS -DMINIZ_NO_STDIO -c -o "$$o" "$$f"; \
	  mzobj="$$mzobj $$o"; \
	done; \
	$(CC) -std=c11 -g -O1 -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Werror -Wno-unused-function \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  $(KEEL_ALLOC_INCFLAG) -Iinclude $(KEEL_ALLOC_CFLAG) -Iintegrations/codec/miniz -I$(MINIZ_DIR) -Ivendor -DMINIZ_NO_ARCHIVE_APIS -DMINIZ_NO_STDIO \
	  -o integrations/codec/miniz/tests/test_decompress_trailer \
	  integrations/codec/miniz/tests/test_decompress_trailer.c \
	  integrations/codec/miniz/compress_miniz.c integrations/codec/miniz/decompress_miniz.c \
	  $$mzobj -L. -lkeel; \
	./integrations/codec/miniz/tests/test_decompress_trailer; \
	$(CC) -std=c11 -g -O1 -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Werror -Wno-unused-function \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  $(KEEL_ALLOC_INCFLAG) -Iinclude $(KEEL_ALLOC_CFLAG) -Iintegrations/codec/miniz -I$(MINIZ_DIR) -Ivendor -DMINIZ_NO_ARCHIVE_APIS -DMINIZ_NO_STDIO \
	  -o integrations/codec/miniz/tests/test_http_gzip_pause \
	  integrations/codec/miniz/tests/test_http_gzip_pause.c \
	  integrations/codec/miniz/compress_miniz.c integrations/codec/miniz/decompress_miniz.c \
	  $$mzobj -L. -lkeel -lpthread; \
	./integrations/codec/miniz/tests/test_http_gzip_pause; \
	$(CC) -std=c11 -g -O1 -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Werror -Wno-unused-function \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  $(KEEL_ALLOC_INCFLAG) -Iinclude $(KEEL_ALLOC_CFLAG) -Iintegrations/codec/miniz -I$(MINIZ_DIR) -Ivendor -DMINIZ_NO_ARCHIVE_APIS -DMINIZ_NO_STDIO \
	  -o integrations/codec/miniz/tests/test_compress_bounded_miniz \
	  integrations/codec/miniz/tests/test_compress_bounded_miniz.c \
	  integrations/codec/miniz/compress_miniz.c integrations/codec/miniz/decompress_miniz.c \
	  $$mzobj -L. -lkeel -lpthread; \
	./integrations/codec/miniz/tests/test_compress_bounded_miniz; \
	$(CC) -std=c11 -g -O1 -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Werror -Wno-unused-function \
	  -fsanitize=address,undefined -fno-sanitize-recover=all -D_DEFAULT_SOURCE \
	  $(KEEL_ALLOC_INCFLAG) -Iinclude $(KEEL_ALLOC_CFLAG) -Iintegrations/codec/miniz -I$(MINIZ_DIR) -Ivendor -DMINIZ_NO_ARCHIVE_APIS -DMINIZ_NO_STDIO \
	  -o integrations/codec/miniz/tests/test_http_gzip_backpressure \
	  integrations/codec/miniz/tests/test_http_gzip_backpressure.c \
	  integrations/codec/miniz/compress_miniz.c integrations/codec/miniz/decompress_miniz.c \
	  $$mzobj -L. -lkeel -lpthread; \
	./integrations/codec/miniz/tests/test_http_gzip_backpressure
	@rm -f integrations/codec/miniz/tests/mz_*.o integrations/codec/miniz/tests/test_decompress_trailer \
	  integrations/codec/miniz/tests/test_http_gzip_pause integrations/codec/miniz/tests/test_compress_bounded_miniz \
	  integrations/codec/miniz/tests/test_http_gzip_backpressure

fuzz: fuzz/fuzz_parser fuzz/fuzz_multipart fuzz/fuzz_websocket fuzz/fuzz_response_parser fuzz/fuzz_dns \
      fuzz/fuzz_proxy fuzz/fuzz_url

# Corpus replay without libFuzzer: each harness linked with fuzz/replay_main.c against the plain
# libkeel.a and run once over its checked-in corpus. Any compiler, any word size; the memory check
# comes from the flags the library and harness are built with, e.g. the 32-bit CI job's
#   make fuzz-replay KEEL_EXTRA_CFLAGS="-m32 -fsanitize=address,undefined ..." KEEL_EXTRA_LDFLAGS=...
FUZZ_REPLAY_TARGETS = parser multipart websocket response_parser dns proxy url
FUZZ_REPLAY_BIN = $(FUZZ_REPLAY_TARGETS:%=fuzz/replay_%$(EXE))
fuzz/replay_%$(EXE): fuzz/fuzz_%.c fuzz/replay_main.c $(KEEL_LIB)
	$(CC) $(CFLAGS) -o $@ $< fuzz/replay_main.c $(LD_SEP) $(LD_KEEL) $(LDFLAGS)
fuzz-replay: $(FUZZ_REPLAY_BIN)
	@for t in $(FUZZ_REPLAY_TARGETS); do \
	  printf '%s: ' "$$t"; ./fuzz/replay_$$t$(EXE) fuzz/corpus_$$t/* || exit 1; \
	done

# API documentation (requires Doxygen)
docs:
	doxygen Doxyfile

# Benchmark server + suite
BENCH_SERVER = bench/bench_server

$(BENCH_SERVER): bench/bench_server.c $(KEEL_LIB)
	$(CC) $(CFLAGS) -o $@ $< $(LD_SEP) $(LD_KEEL) $(LDFLAGS)

# Compile-only benchmark build (no wrk run): a public-API consumer outside src/tests/examples,
# so headline renames (KlHttpServer/Request/Response, …) that miss bench/ are caught at compile time.
# Part of the per-increment validation matrix.
bench-build: $(BENCH_SERVER)
	@echo "bench-build: OK ($(BENCH_SERVER) compiles against the public API)"

bench: $(BENCH_SERVER)
	./bench/bench.sh

# Compare the Linux event backends (epoll / io_uring readiness / io_uring completion) on
# one host, PAL 8f step 4. Builds + benchmarks each in turn; see bench/bench_compare.sh.
bench-compare:
	./bench/bench_compare.sh

# Smoke test all examples end-to-end
smoke: examples
	sh tests/e2e_examples.sh

# ── Freestanding public-header gate (step A3) ──────────────────────────────
# Proves the client/protocol subset of the public headers compiles with NO
# hosted libc (-ffreestanding, full -Werror) and that none of them pull a
# POSIX socket/system header. The in-gate vs out-of-gate header list (http_response.h
# and file_io.h are now in-gate after off_t→uint64_t; why resolver.h / udp*.h /
# http_server.h stay out) is documented at the top of tests/freestanding_headers.c.
#
# The dep proof matches the FORBIDDEN header paths *exactly at a leaf boundary*
# (e.g. .../sys/socket.h, .../strings.h) so it flags only headers our code
# actually includes, never the C-standard-header machinery a libc's <stddef.h>/
# <stdint.h> legitimately uses (macOS pulls sys/_types/_size_t.h; glibc pulls
# bits/*). That keeps the gate portable across libc implementations.
FREESTANDING_CFLAGS = -std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Werror \
                      -ffreestanding -DKEEL_FREESTANDING $(call keel_fs_alloc_flags,native) -Iinclude -Ivendor/llhttp
# POSIX/system headers that MUST NOT appear as a dependency leaf.
FREESTANDING_FORBIDDEN = sys/socket.h sys/types.h sys/uio.h sys/un.h strings.h \
                         netinet/in.h netinet/ip.h netinet/tcp.h arpa/inet.h \
                         netdb.h poll.h sys/poll.h unistd.h sys/epoll.h \
                         sys/event.h winsock2.h ws2tcpip.h

freestanding-headers:
	@echo "== compile: freestanding public-header subset (-ffreestanding -Werror) =="
	$(CC) $(FREESTANDING_CFLAGS) -c tests/freestanding_headers.c -o /tmp/keel_freestanding.o
	@rm -f /tmp/keel_freestanding.o
	@echo "== dep proof: no POSIX/system header may be pulled =="
	@$(CC) -ffreestanding -DKEEL_FREESTANDING $(call keel_fs_alloc_flags,native) -Iinclude -Ivendor/llhttp -M \
	    tests/freestanding_headers.c 2>/dev/null \
	  | tr ' \\' '\n\n' | sed '/^$$/d' > /tmp/keel_freestanding.deps
	@bad=0; \
	for h in $(FREESTANDING_FORBIDDEN); do \
	  if grep -E "(^|/)$$h$$" /tmp/keel_freestanding.deps >/dev/null 2>&1; then \
	    echo "  FREESTANDING LEAK: a gate header pulls <$$h>"; \
	    grep -E "(^|/)$$h$$" /tmp/keel_freestanding.deps; bad=1; \
	  fi; \
	done; \
	if [ $$bad -ne 0 ]; then echo "freestanding-headers: FAILED"; rm -f /tmp/keel_freestanding.deps; exit 1; fi; \
	echo "  zero POSIX headers pulled, gate deps (keel + C-standard only):"; \
	grep -E 'include/keel/' /tmp/keel_freestanding.deps | sed 's/^/    /'; \
	rm -f /tmp/keel_freestanding.deps; \
	echo "freestanding-headers (tests/freestanding_headers.c): OK"
	@echo "== compile: keel/freestanding.h umbrella (-ffreestanding -Werror) =="
	@printf '#include <keel/freestanding.h>\nint kl_fs_umbrella_probe;\n' > /tmp/keel_fs_umbrella.c
	$(CC) $(FREESTANDING_CFLAGS) -c /tmp/keel_fs_umbrella.c -o /tmp/keel_fs_umbrella.o
	@rm -f /tmp/keel_fs_umbrella.o
	@echo "== dep proof: keel/freestanding.h pulls no POSIX/system header =="
	@$(CC) -ffreestanding -DKEEL_FREESTANDING $(call keel_fs_alloc_flags,native) -Iinclude -Ivendor/llhttp -M \
	    /tmp/keel_fs_umbrella.c 2>/dev/null \
	  | tr ' \\' '\n\n' | sed '/^$$/d' > /tmp/keel_fs_umbrella.deps
	@bad=0; \
	for h in $(FREESTANDING_FORBIDDEN); do \
	  if grep -E "(^|/)$$h$$" /tmp/keel_fs_umbrella.deps >/dev/null 2>&1; then \
	    echo "  FREESTANDING LEAK: keel/freestanding.h pulls <$$h>"; \
	    grep -E "(^|/)$$h$$" /tmp/keel_fs_umbrella.deps; bad=1; \
	  fi; \
	done; \
	rm -f /tmp/keel_fs_umbrella.c /tmp/keel_fs_umbrella.deps; \
	if [ $$bad -ne 0 ]; then echo "freestanding-headers: FAILED (umbrella)"; exit 1; fi; \
	echo "freestanding-headers (keel/freestanding.h): OK"

# ── Freestanding client archive + undefined-symbol whitelist gate (F0) ─────────
# Builds libkeel_freestanding.a from a client-only, completion-only source
# manifest and proves, via nm + tests/freestanding_symbol_gate.sh, that the
# archive's undefined-symbol closure is within a documented whitelist: the
# C-runtime memory/string surface (memcpy/memmove/memset/memcmp/strlen/strcmp/
# strncmp/strcasecmp/strchr/strstr/strtol/snprintf + their FORTIFY __*_chk
# wrappers, + malloc/free/realloc + fprintf/abort/stderr), the KEEL platform +
# resolution hooks (kl_plat_* / kl_monotonic_ms / kl_resolve_sync), and the
# socket/event/completion PROVIDER ops reached via vtable (kl_sockdef_* /
# kl_event_*_builtin / kl_comp_ops_builtin), the injection points a freestanding
# build fills with its own provider. It contains NO server (kl_http_conn_*/kl_http_server_*/
# comp_on_*/router), thread_pool/pthread, kl_udp_*, kl_dns_*, file_io, or
# OS-syscall/errno symbol; the gate FAILS if any appears. This is the concrete
# payoff of the freestanding phase and the launch point for the UEFI spike
# (docs/phase10_uefi_feasibility_design.md, F-0).
#
# The manifest is genuinely client + completion only: the KlEventCtx/watcher half
# of async.c was split into event_ctx.c (the server-suspend half, which pulls the
# server connection driver, stays in async.c and is EXCLUDED), and the built-in
# DNS auto-create in http_client_async.c is #ifdef'd out under KEEL_FREESTANDING (a
# freestanding client resolves via cfg->resolver or a numeric address; DNS/UDP is
# out of the minimal archive). socket_posix.c (the hosted socket PROVIDER) is
# deliberately NOT in the manifest; a freestanding build supplies its own
# provider, so the kl_sockdef_* ops are legitimately undefined (whitelisted).
# completion_life.c is a hard LINK dependency of completion_core.c: the generic
# completion loop's datagram-completion release site (7B-2a) calls
# kl_internal_comp_life_dispatch/target/release. That branch is dead on the client (no
# KL_COMP_DGRAM_* events ever arrive), but the symbols must resolve; and
# completion_life.c is a transport-neutral refcount token (alloc-only, no UDP/DNS
# I/O, no syscall), so it is completion infrastructure, not the UDP/DNS surface
# the gate forbids. Every archive carrying completion_core.c must carry it.
FREESTANDING_CLIENT_SRC = \
    src/error.c src/version.c src/allocator.c src/kl_cstr.c \
    src/sockaddr.c src/url.c src/timer.c src/event_ctx.c src/event_dispatch.c \
    src/completion_dispatch.c src/completion_core.c src/completion_life.c \
    src/protocols/http/http_client_common.c src/protocols/http/http_client_async.c src/protocols/http/http_client_proxy.c src/protocols/http/http_client_pool.c src/decompress.c \
    src/connect_op.c \
    src/protocols/http/http1_response_parser_llhttp.c \
    vendor/llhttp/llhttp.c vendor/llhttp/api.c vendor/llhttp/http.c

# Freestanding, cross-representative toolchain. Prefer clang (SanitizerCoverage-
# grade freestanding + the exact flags a UEFI/PE build uses); fall back to cc.
FREESTANDING_LIB_CC := $(shell command -v clang >/dev/null 2>&1 && echo clang || echo $(CC))

# ── MULTI-ARCH (B1, F-6 "test AArch64 early") ────────────────────────────────
# The archive is cross-compiled + symbol-gated for BOTH x86_64 AND aarch64 PE
# targets: UEFI ships on ARM64 too, and the compiler-runtime helper closure
# differs by arch (this is exactly what B1 proves; see the __chkstk note in
# tests/freestanding_symbol_gate.sh, and that NO __aarch64_* outline atomics /
# division helpers appear). Each triple is built with clang --target=<triple>,
# archived, and run through the symbol gate. A triple whose clang backend/headers
# are unavailable is SKIPPED with a printed note (never a build failure), and the
# recipe reports which triples actually ran. When clang is not the freestanding
# toolchain (the cc/gcc fallback, no cross --target without a sysroot), the list
# collapses to the single native host target, preserving the pre-B1 behavior.
FREESTANDING_TARGETS ?= x86_64-unknown-windows aarch64-unknown-windows
FREESTANDING_IS_CLANG := $(shell $(FREESTANDING_LIB_CC) --version 2>/dev/null | grep -qi clang && echo yes)
# The cross archives hold PE/COFF objects; GNU binutils nm/ar may not read every
# COFF variant reliably: GNU ar writes an aarch64 COFF archive with no symbol
# index, so the aarch64 link finds no library symbol at all. Prefer the LLVM
# tools: llvm-nm / llvm-ar on PATH, else the ones installed beside the
# freestanding clang (Debian/Ubuntu put only versioned names such as llvm-ar-18
# on PATH; clang -print-prog-name finds its own), else the project's $(NM)/$(AR).
freestanding_llvm_tool = $(shell command -v $(1) >/dev/null 2>&1 && echo $(1) || \
  { p=$$($(FREESTANDING_LIB_CC) -print-prog-name=$(1) 2>/dev/null); \
    [ -x "$$p" ] && echo "$$p" || echo $(2); })
FREESTANDING_NM := $(call freestanding_llvm_tool,llvm-nm,$(NM))
FREESTANDING_AR := $(call freestanding_llvm_tool,llvm-ar,$(AR))

# Freestanding cross-target shim headers: the few hosted C-library headers clang's
# -ffreestanding does NOT provide (string.h / stdlib.h / stdio.h / sys/types.h /
# errno.h) + the Winsock type/constant shims src/sockcompat.h's _WIN32 branch
# expects. Declarations only, no logic; a real UEFI/EDK2 build supplies the
# equivalents. Injected via -isystem for the cross-target builds only; see
# tests/freestanding/shim/README.md.
FREESTANDING_SHIM = tests/freestanding/shim

# -mno-red-zone is x86-only (UEFI interrupt safety). Per-target: only x86_64 gets
# it; the existing probe is x86-only, so the aarch64 pass drops it (clang would
# ignore it but we keep the flag set honest per the task). The cc fallback probes
# once so it stays portable on a native-ARM host.
FREESTANDING_REDZONE := $(shell echo 'int x;' | $(FREESTANDING_LIB_CC) -mno-red-zone -x c -c -o /dev/null - >/dev/null 2>&1 && echo -mno-red-zone)
# Base flags shared by native + cross builds (target triple + red-zone added per pass).
FREESTANDING_LIB_CFLAGS = -std=c11 -ffreestanding -fshort-wchar \
                          -fno-stack-protector -fno-builtin -DKEEL_FREESTANDING \
                          -Ibuild/alloc_config_fs/$$FSALIGN -Iinclude -DKL_ALLOC_ALIGNMENT=$$FSALIGN -Ivendor/llhttp -Isrc
FREESTANDING_LIB = libkeel_freestanding.a

# Server-only include dirs: the protocol-internal headers http_connection.c pulls
# (http_internal.h via source-dir search; http2_internal.h from the sibling http2/
# dir, which source-dir search cannot reach). Kept OUT of the global flags so the
# client / datagram / DNS archives never see protocol internals; passed only to the
# server archive builds (fs_build_and_gate arg 4).
FREESTANDING_SERVER_INC = -Isrc/protocols/http -Isrc/protocols/http2
FREESTANDING_LIB_OBJ = $(FREESTANDING_CLIENT_SRC:.c=.freestanding.o)

%.freestanding.o: %.c
	$(KEEL_FS_ALLOC_GEN_ALL)FSALIGN=$(call keel_fs_alloc_alignment,native); $(FREESTANDING_LIB_CC) $(FREESTANDING_LIB_CFLAGS) $(FREESTANDING_REDZONE) -w -c -o $@ $<

# fs_build_and_gate: $(1)=source list  $(2)=archive base name  $(3)=gate mode ("" or selfcontained)
#   $(4)=extra per-file CFLAGS (self-contained fortify/lowering knobs).
# Loops over FREESTANDING_TARGETS (clang) or a single native pass (cc fallback),
# skipping any triple clang can't target; fails only if a supported triple's gate
# fails. Reports the triples that ran.
define fs_build_and_gate
	@ran=""; skipped=""; \
	if [ "$(FREESTANDING_IS_CLANG)" = yes ]; then TARGETS="$(FREESTANDING_TARGETS)"; else TARGETS="__native__"; fi; \
	for tgt in $$TARGETS; do \
	  $(KEEL_FS_ALIGN_SH) \
	  if [ "$$tgt" = __native__ ]; then \
	    TARGETFLAG=""; RZ="$(FREESTANDING_REDZONE)"; SHIMFLAG=""; label="native ($(FREESTANDING_LIB_CC))"; arch="$$tgt"; \
	  else \
	    if ! echo 'int x;' | $(FREESTANDING_LIB_CC) --target=$$tgt -ffreestanding -c -x c -o /dev/null - >/dev/null 2>&1; then \
	      echo "  SKIP $$tgt (clang backend/headers unavailable)"; skipped="$$skipped $$tgt"; continue; \
	    fi; \
	    TARGETFLAG="--target=$$tgt"; SHIMFLAG="-isystem $(FREESTANDING_SHIM)"; label="$$tgt"; \
	    case "$$tgt" in x86_64*) RZ="-mno-red-zone";; *) RZ="";; esac; \
	  fi; \
	  if [ "$$tgt" = __native__ ]; then archive="$(2).a"; else archive="$(2)_$${tgt%%-*}.a"; fi; \
	  echo "== [$$label] freestanding archive ($$archive) =="; \
	  objs=""; \
	  for f in $(1); do \
	    o=$${f%.c}.fs_$$tgt.o; \
	    $(FREESTANDING_LIB_CC) $$TARGETFLAG $(FREESTANDING_LIB_CFLAGS) $$RZ $$SHIMFLAG $(4) -w -c -o $$o $$f || { echo "  CC FAIL $$f ($$tgt)"; rm -f $$objs; exit 1; }; \
	    objs="$$objs $$o"; \
	  done; \
	  $(FREESTANDING_AR) rcs $$archive $$objs; \
	  sh tests/freestanding_symbol_gate.sh $$archive $(FREESTANDING_NM) $(3) || { rm -f $$objs; exit 1; }; \
	  rm -f $$objs; \
	  lastarchive="$$archive"; \
	  ran="$$ran $$label"; \
	done; \
	if [ -z "$$ran" ]; then echo "freestanding: NO target could be built (all skipped:$$skipped)"; exit 1; fi; \
	if [ "$(FREESTANDING_IS_CLANG)" = yes ] && [ -f "$(2)_x86_64.a" ]; then cp "$(2)_x86_64.a" "$(2).a"; \
	  echo "== canonical archive: $(2).a (from x86_64; also per-arch $(2)_<arch>.a) =="; \
	elif [ "$(FREESTANDING_IS_CLANG)" = yes ] && [ -n "$$lastarchive" ] && [ -f "$$lastarchive" ]; then cp "$$lastarchive" "$(2).a"; \
	  echo "== canonical archive: $(2).a (also per-arch $(2)_<arch>.a) =="; \
	else echo "== archive: $(2).a (native single-target build) =="; fi; \
	echo "== freestanding archive gated OK for:$$ran ==$${skipped:+ (skipped:$$skipped)}"
endef

freestanding-lib:
	@echo "== freestanding client archive: toolchain = $(FREESTANDING_LIB_CC); targets = $(if $(FREESTANDING_IS_CLANG),$(FREESTANDING_TARGETS),native) =="
	@rm -f $(FREESTANDING_LIB)
	$(call fs_build_and_gate,$(FREESTANDING_CLIENT_SRC),libkeel_freestanding,,)

# ── Freestanding SERVER archive (Phase 10 UEFI server, S-1) ───────────────────
# The model-blind HTTP/1.1 server core (http_server_core.c) + the completion server
# driver (completion_http_server.c over completion_core.c) + protocol layer
# (http_connection.c, http_response.c, http_router.c, http1_chunked.c, drain.c, http_body_reader_buffer.c,
# the request parser, proxy_protocol.c) + the ws/h2 upgrade-seam storage
# (http_proto_hooks.c, tables NOT installed → HTTP/1.1 only). NO http_server.c (hosted:
# bind/listen/systemd/signals/readiness loop), NO http_server_ws.c/http2_server.c
# (WebSocket/HTTP-2 out of scope), NO OS sockets; a freestanding build injects its
# own socket + completion providers (EFI_TCP4 + the EFI completion backend). The
# symbol gate proves the undefined closure is the SAME documented whitelist as the
# client archive (C-runtime mem*/str* + kl_plat_*/kl_monotonic_ms + provider ops):
# a freestanding server pulls no OS-syscall/errno/thread/udp/dns/file_io symbol.
FREESTANDING_SERVER_SRC = \
    src/error.c src/version.c src/allocator.c src/kl_cstr.c src/sockaddr.c \
    src/timer.c src/event_ctx.c src/event_dispatch.c \
    src/completion_dispatch.c src/completion_core.c src/completion_life.c src/protocols/http/completion_http_server.c \
    src/listener.c src/stream.c \
    src/protocols/http/http_connection.c src/protocols/http/http_response.c src/protocols/http/http_router.c src/protocols/http/http1_chunked.c src/drain.c \
    src/protocols/http/http_body_reader_buffer.c src/protocols/http/http_server_core.c src/protocols/http/http_proto_hooks.c \
    src/protocols/http/http1_parser_llhttp.c \
    vendor/llhttp/llhttp.c vendor/llhttp/api.c vendor/llhttp/http.c

freestanding-lib-server:
	@echo "== freestanding SERVER archive: toolchain = $(FREESTANDING_LIB_CC); targets = $(if $(FREESTANDING_IS_CLANG),$(FREESTANDING_TARGETS),native) =="
	@rm -f libkeel_freestanding_server.a
	$(call fs_build_and_gate,$(FREESTANDING_SERVER_SRC),libkeel_freestanding_server,,$(FREESTANDING_SERVER_INC))

# ── Freestanding DATAGRAM archive (Phase 10 6.4a-1: KlUdp + the Tier-1 machine) ──
# OPT-IN layer: the DNS/UDP surface is deliberately OUT of the minimal client
# archive (FREESTANDING_CLIENT_SRC), so a datagram-free EFI client stays small; a
# consumer that wants KlUdp over a freestanding datagram provider (the future
# EFI_UDP4 backend, 6.4b) links THIS archive instead. The Tier-1 datagram machine
# (slots/send/recv/close/life) + KlUdp + the base TUs they need (allocator/sockaddr/
# event_ctx/event_dispatch/completion_dispatch+core). NO dns_resolver.c (that rides ON
# TOP of this layer; see the freestanding DNS layer / FREESTANDING_DNS_SRC below), NO
# socket PROVIDER (a freestanding build injects EFI_UDP4). The symbol gate proves the
# undefined closure is the SAME documented whitelist as the client/server archives
# (C-runtime mem* + kl_plat_*/provider ops): no OS-syscall/errno/getaddrinfo/fopen.
FREESTANDING_DGRAM_SRC = \
    src/error.c src/allocator.c src/kl_cstr.c src/sockaddr.c src/timer.c \
    src/event_ctx.c src/event_dispatch.c \
    src/completion_dispatch.c src/completion_core.c \
    src/datagram_slots.c src/datagram_send.c src/datagram_recv.c \
    src/datagram_close.c src/datagram_core.c src/completion_life.c src/datagram.c src/datagram_open.c

freestanding-lib-dgram:
	@echo "== freestanding DATAGRAM archive: toolchain = $(FREESTANDING_LIB_CC); targets = $(if $(FREESTANDING_IS_CLANG),$(FREESTANDING_TARGETS),native) =="
	@rm -f libkeel_freestanding_dgram.a
	$(call fs_build_and_gate,$(FREESTANDING_DGRAM_SRC),libkeel_freestanding_dgram,,)

# The full 6.4a-1 gate: compile (fs archive, per target) + undefined-host-symbol
# (freestanding_symbol_gate.sh, run inside fs_build_and_gate) + COMPOSITION link
# (freestanding-dgram-link, the client + datagram archives link together with no
# duplicate/unresolved across their overlapping base objects) + forbidden-header
# (below). The cross-target build already proves no host POSIX header is reachable
# (the macOS/host include tree is off the --target=windows search path), so the
# dep-scan is belt-and-suspenders: it FAILS if any FREESTANDING_FORBIDDEN header is
# pulled from OUTSIDE the freestanding shim (the shim's winsock2.h/ws2tcpip.h, the
# intended replacements sockcompat's _WIN32 branch selects, are allowed).
freestanding-dgram: freestanding-lib-dgram freestanding-dgram-link
	@echo "== dep proof: datagram TUs pull no HOST forbidden header (shim replacements OK) =="
	@if [ "$(FREESTANDING_IS_CLANG)" != yes ]; then \
	  echo "  SKIP header dep-scan (non-clang; the cross-target compile + symbol gate above proves it)"; \
	else \
	  bad=0; \
	  for f in $(FREESTANDING_DGRAM_SRC); do \
	    $(FREESTANDING_LIB_CC) --target=x86_64-unknown-windows -ffreestanding -DKEEL_FREESTANDING \
	      -isystem $(FREESTANDING_SHIM) $(call keel_fs_alloc_flags,x86_64-unknown-windows) -Iinclude -Ivendor/llhttp -Isrc -M $$f 2>/dev/null \
	      | tr ' \\' '\n\n' | sed '/^$$/d' > /tmp/keel_dgram_fs.deps; \
	    for h in $(FREESTANDING_FORBIDDEN); do \
	      if grep -E "(^|/)$$h$$" /tmp/keel_dgram_fs.deps | grep -v "$(FREESTANDING_SHIM)/" >/dev/null 2>&1; then \
	        echo "  FREESTANDING LEAK: $$f pulls host <$$h>"; bad=1; \
	      fi; \
	    done; \
	  done; \
	  rm -f /tmp/keel_dgram_fs.deps; \
	  if [ $$bad -ne 0 ]; then echo "freestanding-dgram: header gate FAILED"; exit 1; fi; \
	  echo "  zero HOST forbidden headers pulled (only shim + keel + C-standard)"; \
	fi
	@echo "== freestanding-dgram gate OK (compile + forbidden-header + undefined-host-symbol + composition) =="

# Composition link probe (6.4a-1 review): the intended EFI build consumes the client
# AND datagram freestanding layers together, and both self-contained archives share
# overlapping base objects (allocator/event_ctx/sockaddr/completion_*/kl_cstr_builtin).
# Static-archive member extraction is link-order-sensitive, so PROVE they compose:
# link the shared entry (freestanding_link_main.c, compiled with -DKEEL_FS_LINK_DGRAM so
# efi_main also references the KlUdp API) against the datagram-SC then client-SC archive
# (the intended EFI order) into a CRT-less PE image, for BOTH PE targets. The link fails
# on any duplicate or unresolved symbol; on-demand extraction must pick ONE copy of each
# shared base object. Needs clang + lld PE (skips with a note otherwise, like freestanding-link).
FREESTANDING_DGRAM_SC_SRC = $(FREESTANDING_DGRAM_SRC) src/kl_cstr_builtin.c

freestanding-dgram-link:
	@echo "== freestanding COMPOSITION link (6.4a-1): client + datagram archives, both PE targets =="
	@if [ "$(FREESTANDING_IS_CLANG)" != yes ]; then echo "  SKIP (needs clang PE cross target + lld)"; exit 0; fi
	@lld_ok=0; \
	if echo 'int mainCRTStartup(void){return 0;}' | $(FREESTANDING_LIB_CC) --target=x86_64-unknown-windows -ffreestanding -nostdlib -fuse-ld=lld -Wl,-entry:mainCRTStartup -Wl,-subsystem:efi_application -x c - -o /tmp/keel_lld_probe2.efi >/dev/null 2>&1; then lld_ok=1; fi; \
	rm -f /tmp/keel_lld_probe2.efi; \
	if [ $$lld_ok -ne 1 ]; then echo "  SKIP (lld PE backend unavailable in this toolchain)"; exit 0; fi; \
	linked=""; \
	for tgt in $(FREESTANDING_TARGETS); do \
	  $(KEEL_FS_ALIGN_SH) \
	  if ! echo 'int x;' | $(FREESTANDING_LIB_CC) --target=$$tgt -ffreestanding -c -x c -o /dev/null - >/dev/null 2>&1; then echo "  SKIP $$tgt (backend unavailable)"; continue; fi; \
	  case "$$tgt" in x86_64*) RZ="-mno-red-zone"; efi=keel_freestanding_dgram_compose.efi;; *) RZ=""; efi=keel_freestanding_dgram_compose_$${tgt%%-*}.efi;; esac; \
	  echo "== [$$tgt] build client-SC + datagram-SC archives + composition entry =="; \
	  cobjs=""; for f in $(FREESTANDING_SC_SRC); do o=$${f%.c}.compose_c_$$tgt.o; $(FREESTANDING_LIB_CC) --target=$$tgt $(FREESTANDING_LIB_CFLAGS) $$RZ -isystem $(FREESTANDING_SHIM) $(FREESTANDING_SC_EXTRA) -w -c -o $$o $$f || { rm -f $$cobjs; exit 1; }; cobjs="$$cobjs $$o"; done; \
	  carc=libkeel_freestanding_compose_client_$$tgt.a; $(FREESTANDING_AR) rcs $$carc $$cobjs; \
	  dobjs=""; for f in $(FREESTANDING_DGRAM_SC_SRC); do o=$${f%.c}.compose_d_$$tgt.o; $(FREESTANDING_LIB_CC) --target=$$tgt $(FREESTANDING_LIB_CFLAGS) $$RZ -isystem $(FREESTANDING_SHIM) $(FREESTANDING_SC_EXTRA) -w -c -o $$o $$f || { rm -f $$cobjs $$carc $$dobjs; exit 1; }; dobjs="$$dobjs $$o"; done; \
	  darc=libkeel_freestanding_compose_dgram_$$tgt.a; $(FREESTANDING_AR) rcs $$darc $$dobjs; \
	  mo=tests/freestanding_link_main.compose_$$tgt.o; \
	  $(FREESTANDING_LIB_CC) --target=$$tgt $(FREESTANDING_LIB_CFLAGS) $$RZ -isystem $(FREESTANDING_SHIM) -DKEEL_FS_LINK_DGRAM -w -c -o $$mo $(FREESTANDING_LINK_MAIN) || { rm -f $$cobjs $$carc $$dobjs $$darc; exit 1; }; \
	  echo "== [$$tgt] LINK entry + datagram-SC + client-SC (intended EFI order), -nostdlib -fuse-ld=lld =="; \
	  if $(FREESTANDING_LIB_CC) --target=$$tgt -ffreestanding -fno-stack-protector -fno-builtin -nostdlib -fuse-ld=lld -Wl,-entry:efi_main -Wl,-subsystem:efi_application -o $$efi $$mo $$darc $$carc; then \
	    echo "  COMPOSE LINK OK (no duplicate/unresolved symbol): $$efi"; \
	    $(FREESTANDING_READOBJ) --file-headers $$efi 2>/dev/null | grep -iE 'Format|Machine|Subsystem' | sed 's/^/    /' || true; \
	    linked="$$linked $$efi"; \
	  else echo "  COMPOSE LINK FAILED for $$tgt"; rm -f $$cobjs $$carc $$dobjs $$darc $$mo $$efi; exit 1; fi; \
	  rm -f $$cobjs $$carc $$dobjs $$darc $$mo; \
	done; \
	if [ -z "$$linked" ]; then echo "freestanding-dgram-link: no arch linked"; exit 1; fi; \
	echo "== freestanding-dgram-link: OK, client + datagram archives compose:$$linked =="

# ── Freestanding DNS layer (6.4a-2) ───────────────────────────────────────────
# The stock async resolver (src/protocols/dns/dns_resolver.c) freestanding-enabled: it rides the
# datagram layer (KlUdp over a freestanding provider) for UDP-only Do53 against an
# EXPLICIT cfg->nameserver. dns_resolver.c compiles its three hosted-only surfaces
# out under KEEL_FREESTANDING (RFC 7766 TCP fallback, /etc/hosts, resolv.conf
# discovery), so the archive's undefined closure stays the SAME documented whitelist
# as the dgram archive (mem* + kl_cstr helpers + kl_plat_*/provider ops): NO fopen /
# errno / getaddrinfo / dns_sys / TCP-fallback symbol. This is the archive the future
# EFI_UDP4 backend (6.4b) links the built-in resolver from; the bespoke dns_uefi.c was
# retired against it separately (2026-08).
FREESTANDING_DNS_SRC = $(FREESTANDING_DGRAM_SRC) src/protocols/dns/dns_resolver.c

freestanding-lib-dns:
	@echo "== freestanding DNS archive: toolchain = $(FREESTANDING_LIB_CC); targets = $(if $(FREESTANDING_IS_CLANG),$(FREESTANDING_TARGETS),native) =="
	@rm -f libkeel_freestanding_dns.a
	$(call fs_build_and_gate,$(FREESTANDING_DNS_SRC),libkeel_freestanding_dns,,)

# Full DNS gate: compile (fs archive, per target) + undefined-host-symbol (gate script,
# inside fs_build_and_gate) + COMPOSITION link (freestanding-dns-link) + forbidden-header
# dep-scan (mirrors freestanding-dgram; belt-and-suspenders over the cross-target compile).
freestanding-dns: freestanding-lib-dns freestanding-dns-link
	@echo "== dep proof: DNS TUs pull no HOST forbidden header (shim replacements OK) =="
	@if [ "$(FREESTANDING_IS_CLANG)" != yes ]; then \
	  echo "  SKIP header dep-scan (non-clang; the cross-target compile + symbol gate above proves it)"; \
	else \
	  bad=0; \
	  for f in $(FREESTANDING_DNS_SRC); do \
	    $(FREESTANDING_LIB_CC) --target=x86_64-unknown-windows -ffreestanding -DKEEL_FREESTANDING \
	      -isystem $(FREESTANDING_SHIM) $(call keel_fs_alloc_flags,x86_64-unknown-windows) -Iinclude -Ivendor/llhttp -Isrc -M $$f 2>/dev/null \
	      | tr ' \\' '\n\n' | sed '/^$$/d' > /tmp/keel_dns_fs.deps; \
	    for h in $(FREESTANDING_FORBIDDEN); do \
	      if grep -E "(^|/)$$h$$" /tmp/keel_dns_fs.deps | grep -v "$(FREESTANDING_SHIM)/" >/dev/null 2>&1; then \
	        echo "  FREESTANDING LEAK: $$f pulls host <$$h>"; bad=1; \
	      fi; \
	    done; \
	  done; \
	  rm -f /tmp/keel_dns_fs.deps; \
	  if [ $$bad -ne 0 ]; then echo "freestanding-dns: header gate FAILED"; exit 1; fi; \
	  echo "  zero HOST forbidden headers pulled (only shim + keel + C-standard)"; \
	fi
	@echo "== freestanding-dns gate OK (compile + forbidden-header + undefined-host-symbol + composition) =="

# Composition link probe: the intended EFI build consumes the client AND DNS layers
# together (DNS pulls the datagram layer transitively). Link the shared entry
# (freestanding_link_main.c, -DKEEL_FS_LINK_DNS so efi_main references kl_dns_resolver_create)
# against the DNS-SC then client-SC archive (intended EFI order) into a CRT-less PE image,
# for BOTH PE targets. Fails on any duplicate/unresolved symbol; on-demand extraction must
# pick ONE copy of each shared base object (allocator/sockaddr/event_ctx/completion_*/
# kl_cstr_builtin/udp/datagram_*). Needs clang + lld PE (skips with a note otherwise).
FREESTANDING_DNS_SC_SRC = $(FREESTANDING_DNS_SRC) src/kl_cstr_builtin.c

freestanding-dns-link:
	@echo "== freestanding COMPOSITION link (6.4a-2): client + DNS archives, both PE targets =="
	@if [ "$(FREESTANDING_IS_CLANG)" != yes ]; then echo "  SKIP (needs clang PE cross target + lld)"; exit 0; fi
	@lld_ok=0; \
	if echo 'int mainCRTStartup(void){return 0;}' | $(FREESTANDING_LIB_CC) --target=x86_64-unknown-windows -ffreestanding -nostdlib -fuse-ld=lld -Wl,-entry:mainCRTStartup -Wl,-subsystem:efi_application -x c - -o /tmp/keel_lld_probe3.efi >/dev/null 2>&1; then lld_ok=1; fi; \
	rm -f /tmp/keel_lld_probe3.efi; \
	if [ $$lld_ok -ne 1 ]; then echo "  SKIP (lld PE backend unavailable in this toolchain)"; exit 0; fi; \
	linked=""; \
	for tgt in $(FREESTANDING_TARGETS); do \
	  $(KEEL_FS_ALIGN_SH) \
	  if ! echo 'int x;' | $(FREESTANDING_LIB_CC) --target=$$tgt -ffreestanding -c -x c -o /dev/null - >/dev/null 2>&1; then echo "  SKIP $$tgt (backend unavailable)"; continue; fi; \
	  case "$$tgt" in x86_64*) RZ="-mno-red-zone"; efi=keel_freestanding_dns_compose.efi;; *) RZ=""; efi=keel_freestanding_dns_compose_$${tgt%%-*}.efi;; esac; \
	  echo "== [$$tgt] build client-SC + DNS-SC archives + composition entry =="; \
	  cobjs=""; for f in $(FREESTANDING_SC_SRC); do o=$${f%.c}.compose_nc_$$tgt.o; $(FREESTANDING_LIB_CC) --target=$$tgt $(FREESTANDING_LIB_CFLAGS) $$RZ -isystem $(FREESTANDING_SHIM) $(FREESTANDING_SC_EXTRA) -w -c -o $$o $$f || { rm -f $$cobjs; exit 1; }; cobjs="$$cobjs $$o"; done; \
	  carc=libkeel_freestanding_compose_dnsclient_$$tgt.a; $(FREESTANDING_AR) rcs $$carc $$cobjs; \
	  nobjs=""; for f in $(FREESTANDING_DNS_SC_SRC); do o=$${f%.c}.compose_n_$$tgt.o; $(FREESTANDING_LIB_CC) --target=$$tgt $(FREESTANDING_LIB_CFLAGS) $$RZ -isystem $(FREESTANDING_SHIM) $(FREESTANDING_SC_EXTRA) -w -c -o $$o $$f || { rm -f $$cobjs $$carc $$nobjs; exit 1; }; nobjs="$$nobjs $$o"; done; \
	  narc=libkeel_freestanding_compose_dns_$$tgt.a; $(FREESTANDING_AR) rcs $$narc $$nobjs; \
	  mo=tests/freestanding_link_main.compose_dns_$$tgt.o; \
	  $(FREESTANDING_LIB_CC) --target=$$tgt $(FREESTANDING_LIB_CFLAGS) $$RZ -isystem $(FREESTANDING_SHIM) -DKEEL_FS_LINK_DNS -w -c -o $$mo $(FREESTANDING_LINK_MAIN) || { rm -f $$cobjs $$carc $$nobjs $$narc; exit 1; }; \
	  echo "== [$$tgt] LINK entry + DNS-SC + client-SC (intended EFI order), -nostdlib -fuse-ld=lld =="; \
	  if $(FREESTANDING_LIB_CC) --target=$$tgt -ffreestanding -fno-stack-protector -fno-builtin -nostdlib -fuse-ld=lld -Wl,-entry:efi_main -Wl,-subsystem:efi_application -o $$efi $$mo $$narc $$carc; then \
	    echo "  COMPOSE LINK OK (no duplicate/unresolved symbol): $$efi"; \
	    $(FREESTANDING_READOBJ) --file-headers $$efi 2>/dev/null | grep -iE 'Format|Machine|Subsystem' | sed 's/^/    /' || true; \
	    linked="$$linked $$efi"; \
	  else echo "  COMPOSE LINK FAILED for $$tgt"; rm -f $$cobjs $$carc $$nobjs $$narc $$mo $$efi; exit 1; fi; \
	  rm -f $$cobjs $$carc $$nobjs $$narc $$mo; \
	done; \
	if [ -z "$$linked" ]; then echo "freestanding-dns-link: no arch linked"; exit 1; fi; \
	echo "== freestanding-dns-link: OK, client + DNS archives compose:$$linked =="

# ── Self-contained freestanding archive (optional; bare target, no libc/EDK2) ──
# The default archive leaves mem*/strlen undefined for the platform to supply
# (libc / EDK2 BaseMemoryLib). This variant ALSO links the optional reference
# impls (src/kl_cstr_builtin.c) so the archive provides them itself, for a bare
# target that has neither. The gate runs in "selfcontained" mode: mem*/strlen must
# be DEFINED (not undefined) and the ONLY undefined symbols are the KEEL platform/
# provider hooks + the vendored-llhttp residual (+ the PE __chkstk on the cross
# targets). -fno-builtin + -fno-tree-loop-distribute-patterns stop the compiler
# lowering kl_cstr_builtin.c's byte loops back into self-calls; -D_FORTIFY_SOURCE=0
# avoids __*_chk. Built + gated for BOTH arches too (B1).
FREESTANDING_SC_SRC = $(FREESTANDING_CLIENT_SRC) src/kl_cstr_builtin.c
FREESTANDING_SC_LIB = libkeel_freestanding_selfcontained.a
FREESTANDING_SC_NOLOWER := $(shell echo 'int x;' | $(FREESTANDING_LIB_CC) -fno-tree-loop-distribute-patterns -x c -c -o /dev/null - >/dev/null 2>&1 && echo -fno-tree-loop-distribute-patterns)
FREESTANDING_SC_EXTRA = -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 $(FREESTANDING_SC_NOLOWER)

freestanding-lib-selfcontained:
	@echo "== self-contained freestanding archive: toolchain = $(FREESTANDING_LIB_CC); targets = $(if $(FREESTANDING_IS_CLANG),$(FREESTANDING_TARGETS),native) =="
	@rm -f $(FREESTANDING_SC_LIB)
	$(call fs_build_and_gate,$(FREESTANDING_SC_SRC),libkeel_freestanding_selfcontained,selfcontained,$(FREESTANDING_SC_EXTRA))

# Self-contained SERVER archive (Phase 10 UEFI server, S-4): the server core +
# protocol layer + in-archive mem*/strlen (kl_cstr_builtin.c), for a bare EFI target
# with no libc/EDK2 BaseMemoryLib. Same selfcontained gate as the client variant:
# mem*/strlen must be DEFINED; the only undefined symbols are the KEEL platform/
# provider hooks + the vendored-llhttp residual (+ PE __chkstk/_fltused). This is
# what build_s4.sh links the EFI_TCP4 plaintext HTTP server against.
FREESTANDING_SERVER_SC_SRC = $(FREESTANDING_SERVER_SRC) src/kl_cstr_builtin.c
FREESTANDING_SERVER_SC_LIB = libkeel_freestanding_server_selfcontained.a

freestanding-lib-server-selfcontained:
	@echo "== self-contained freestanding SERVER archive: toolchain = $(FREESTANDING_LIB_CC); targets = $(if $(FREESTANDING_IS_CLANG),$(FREESTANDING_TARGETS),native) =="
	@rm -f $(FREESTANDING_SERVER_SC_LIB)
	$(call fs_build_and_gate,$(FREESTANDING_SERVER_SC_SRC),libkeel_freestanding_server_selfcontained,selfcontained,$(FREESTANDING_SC_EXTRA) $(FREESTANDING_SERVER_INC))

# Self-contained DATAGRAM+DNS archive (6.4c UEFI EFI_UDP4 e2e): the datagram machine
# (udp + datagram_* + completion) + the STOCK src/protocols/dns/dns_resolver.c + in-archive mem*/
# strlen (kl_cstr_builtin.c), for a bare EFI target with no libc/EDK2 BaseMemoryLib.
# Same selfcontained gate: mem*/strlen must be DEFINED; the only undefined symbols are
# the KEEL platform/provider hooks (+ PE __chkstk/_fltused). build_dgram_dns.sh links
# this against the unified EFI socket provider (SOCK_DGRAM → EFI_UDP4) + event_efi so the
# stock resolver runs over KlUdp-over-EFI_UDP4 on real firmware (superseding the now-retired
# bespoke dns_uefi.c).
FREESTANDING_DNS_SC_LIB = libkeel_freestanding_dns_selfcontained.a

freestanding-lib-dns-selfcontained:
	@echo "== self-contained freestanding DNS archive: toolchain = $(FREESTANDING_LIB_CC); targets = $(if $(FREESTANDING_IS_CLANG),$(FREESTANDING_TARGETS),native) =="
	@rm -f $(FREESTANDING_DNS_SC_LIB)
	$(call fs_build_and_gate,$(FREESTANDING_DNS_SC_SRC),libkeel_freestanding_dns_selfcontained,selfcontained,$(FREESTANDING_SC_EXTRA))

# Self-contained freestanding DATAGRAM archive: the FREESTANDING_DGRAM_SRC layer (udp +
# datagram_* + the PUBLIC kl_datagram_* facade src/datagram.c + completion + event_ctx) +
# in-archive mem*/strlen (kl_cstr_builtin.c), with NO dns_resolver dead weight, for a bare
# EFI target with no libc/EDK2 BaseMemoryLib. Same selfcontained gate as the DNS variant.
# build_dgram_public.sh links this against the unified EFI socket provider (SOCK_DGRAM →
# EFI_UDP4) + event_efi so the PUBLIC KlDatagram close (7B-9) runs on real firmware.
FREESTANDING_DGRAM_SC_LIB = libkeel_freestanding_dgram_selfcontained.a

freestanding-lib-dgram-selfcontained:
	@echo "== self-contained freestanding DATAGRAM archive: toolchain = $(FREESTANDING_LIB_CC); targets = $(if $(FREESTANDING_IS_CLANG),$(FREESTANDING_TARGETS),native) =="
	@rm -f $(FREESTANDING_DGRAM_SC_LIB)
	$(call fs_build_and_gate,$(FREESTANDING_DGRAM_SC_SRC),libkeel_freestanding_dgram_selfcontained,selfcontained,$(FREESTANDING_SC_EXTRA))

# ── CRT-less PE/COFF link (B2, the milestone's last literal) ─────────────────
# LINKS libkeel_freestanding_selfcontained.a (mem*/strlen in-archive) into a
# PE/COFF EFI image with NO hosted CRT (-nostdlib, lld PE), proving the archive
# links freestanding. tests/freestanding_link_main.c is a minimal efi_main that
# references the client public API (pulling client_async/common + transitive
# objects) and DEFINES every seam the archive leaves undefined (platform hooks,
# kl_sockdef_*, kl_event_*_builtin/kl_comp_ops_builtin, the llhttp abort/fprintf/
# stderr residual, and __chkstk). It need not RUN; it must LINK with an empty
# undefined set. Success criterion: the link resolves with NO hosted CRT; the
# recipe prints the readobj header proving PE32+ EFI. Requires clang + lld (lld
# is clang's -fuse-ld=lld PE backend). If lld PE is unavailable, the recipe emits
# the strongest achievable proof (compile the entry to a COFF object for each arch
# + the empty self-contained undefined set from freestanding-lib-selfcontained)
# and documents the limitation rather than faking a PE image.
FREESTANDING_LINK_MAIN = tests/freestanding_link_main.c
FREESTANDING_EFI = keel_freestanding.efi
# readobj tool: prefer llvm-readobj (matches clang); fall back to a bare name.
FREESTANDING_READOBJ := $(shell command -v llvm-readobj >/dev/null 2>&1 && echo llvm-readobj || echo readobj)

freestanding-link:
	@echo "== CRT-less PE/COFF link (B2): toolchain = $(FREESTANDING_LIB_CC) =="
	@if [ "$(FREESTANDING_IS_CLANG)" != yes ]; then \
	  echo "  freestanding-link requires clang (PE cross target + lld); toolchain is $(FREESTANDING_LIB_CC); SKIP"; exit 0; \
	fi
	@lld_ok=0; \
	if echo 'int mainCRTStartup(void){return 0;}' | $(FREESTANDING_LIB_CC) --target=x86_64-unknown-windows -ffreestanding -nostdlib -fuse-ld=lld -Wl,-entry:mainCRTStartup -Wl,-subsystem:efi_application -x c - -o /tmp/keel_lld_probe.efi >/dev/null 2>&1; then lld_ok=1; fi; \
	rm -f /tmp/keel_lld_probe.efi; \
	linked=""; \
	for tgt in $(FREESTANDING_TARGETS); do \
	  $(KEEL_FS_ALIGN_SH) \
	  if ! echo 'int x;' | $(FREESTANDING_LIB_CC) --target=$$tgt -ffreestanding -c -x c -o /dev/null - >/dev/null 2>&1; then \
	    echo "  SKIP $$tgt (clang backend/headers unavailable)"; continue; \
	  fi; \
	  case "$$tgt" in x86_64*) RZ="-mno-red-zone"; efi="$(FREESTANDING_EFI)";; *) RZ=""; efi="keel_freestanding_$${tgt%%-*}.efi";; esac; \
	  echo "== [$$tgt] build self-contained archive + entry =="; \
	  objs=""; \
	  for f in $(FREESTANDING_SC_SRC); do \
	    o=$${f%.c}.link_$$tgt.o; \
	    $(FREESTANDING_LIB_CC) --target=$$tgt $(FREESTANDING_LIB_CFLAGS) $$RZ -isystem $(FREESTANDING_SHIM) $(FREESTANDING_SC_EXTRA) -w -c -o $$o $$f || { rm -f $$objs; exit 1; }; \
	    objs="$$objs $$o"; \
	  done; \
	  arc=libkeel_freestanding_selfcontained_$$tgt.a; \
	  $(FREESTANDING_AR) rcs $$arc $$objs; \
	  mo=tests/freestanding_link_main.link_$$tgt.o; \
	  $(FREESTANDING_LIB_CC) --target=$$tgt $(FREESTANDING_LIB_CFLAGS) $$RZ -isystem $(FREESTANDING_SHIM) -w -c -o $$mo $(FREESTANDING_LINK_MAIN) || { rm -f $$objs $$arc; exit 1; }; \
	  if [ $$lld_ok -eq 1 ]; then \
	    echo "== [$$tgt] LINK -nostdlib -fuse-ld=lld -subsystem:efi_application -> $$efi =="; \
	    if $(FREESTANDING_LIB_CC) --target=$$tgt -ffreestanding -fno-stack-protector -fno-builtin -nostdlib -fuse-ld=lld \
	        -Wl,-entry:efi_main -Wl,-subsystem:efi_application -o $$efi $$mo $$arc; then \
	      echo "  LINK OK (no hosted CRT): $$efi"; \
	      file $$efi 2>/dev/null || true; \
	      $(FREESTANDING_READOBJ) --file-headers $$efi 2>/dev/null | grep -iE 'Format|Machine|Magic|Subsystem' | sed 's/^/    /' || true; \
	      linked="$$linked $$efi"; \
	    else \
	      echo "  LINK FAILED for $$tgt"; rm -f $$objs $$arc $$mo; exit 1; \
	    fi; \
	  else \
	    echo "== [$$tgt] lld PE UNAVAILABLE; fallback proof: COFF entry object + archive built, gate its undefined set =="; \
	    file $$mo 2>/dev/null || true; \
	    sh tests/freestanding_symbol_gate.sh $$arc $(FREESTANDING_NM) selfcontained | grep -E 'OK|FAILED'; \
	    echo "  (documented fallback: PE image NOT produced; lld PE backend unavailable in this toolchain)"; \
	  fi; \
	  rm -f $$objs $$arc $$mo; \
	done; \
	if [ $$lld_ok -eq 1 ]; then \
	  if [ -z "$$linked" ]; then echo "freestanding-link: no arch linked"; exit 1; fi; \
	  echo "== freestanding-link: OK, CRT-less PE/COFF EFI image(s) linked:$$linked =="; \
	else \
	  echo "== freestanding-link: fallback proof only (lld PE unavailable); see note above =="; \
	fi

# ── Freestanding host mock harness (F-7) ──────────────────────────────────────
# Proves libkeel_freestanding.a's async client actually RUNS end-to-end on the
# host over MOCKED platform hooks + socket provider + completion event provider:
# no real syscalls, no loopback socket, deterministic (advanceable mock clock).
# The acceptance milestone from docs/phase10_uefi_feasibility_design.md ("performs
# an HTTP/1.1 GET over a mock completion provider") before any UEFI work.
#
# TOOLCHAIN CHOICE (documented, per the task): rather than linking the
# clang-freestanding ARCHIVE (whose objects are not ASan-instrumented), we compile
# the SAME FREESTANDING_CLIENT_SRC manifest with the HOST ASan/UBSan toolchain +
# -DKEEL_FREESTANDING into the harness. That way ASan/UBSan instrument the LIBRARY
# code too (not just the harness), so a use-after-free / leak inside the client's
# completion state machine, the whole point of F-7, is actually caught. The
# archive's link closure is still enforced separately by `make freestanding-lib`.
FREESTANDING_HARNESS_BIN = tests/freestanding_harness$(EXE)
FREESTANDING_HARNESS_SAN = -fsanitize=address,undefined -fno-omit-frame-pointer -g -O1
# Freestanding client TUs + the F-5 host platform TU + the harness, all one CC pass.
FREESTANDING_HARNESS_SRC = $(FREESTANDING_CLIENT_SRC) \
                           tests/freestanding_host_platform.c \
                           tests/freestanding_harness.c
FREESTANDING_HARNESS_CFLAGS = -std=c11 -DKEEL_FREESTANDING \
                              $(call keel_fs_alloc_flags,native) -Iinclude -Ivendor/llhttp -Isrc -Itests \
                              $(FREESTANDING_HARNESS_SAN)
freestanding-harness:
	@echo "== freestanding host mock harness (ASan+UBSan+LSan, -DKEEL_FREESTANDING) =="
	$(CC) $(FREESTANDING_HARNESS_CFLAGS) -w -o $(FREESTANDING_HARNESS_BIN) \
	    $(FREESTANDING_HARNESS_SRC)
	@echo "== run =="
	@# LSan (detect_leaks) is Linux-only; macOS ASan aborts at startup if asked for it.
	@# On macOS the harness's own counting allocator asserts live==0 per scenario, so
	@# leaks are still caught. In the Linux container both LSan AND the counter run.
	@LEAKS=$$(uname -s | grep -qi linux && echo detect_leaks=1 || echo detect_leaks=0); \
	ASAN_OPTIONS=$$LEAKS UBSAN_OPTIONS=halt_on_error=1 $(FREESTANDING_HARNESS_BIN)
	@rm -f $(FREESTANDING_HARNESS_BIN)

# Freestanding DNS harness (6.4a-2 review): RUNS the freestanding (UDP-only) resolver
# on the host under -DKEEL_FREESTANDING over a mock datagram provider + readiness loop,
# EXECUTING the truncation branch (TC → settle-empty → KL_ERR_DNS, no TCP, no timeout).
# Links the same TUs as the freestanding-dns archive + the F-5 host platform TU.
FREESTANDING_DNS_HARNESS_BIN = tests/freestanding_dns_harness$(EXE)
FREESTANDING_DNS_HARNESS_SRC = $(FREESTANDING_DNS_SRC) \
                               tests/freestanding_host_platform.c \
                               tests/freestanding_dns_harness.c
freestanding-dns-harness:
	@echo "== freestanding DNS host mock harness (ASan+UBSan+LSan, -DKEEL_FREESTANDING) =="
	$(CC) $(FREESTANDING_HARNESS_CFLAGS) -w -o $(FREESTANDING_DNS_HARNESS_BIN) \
	    $(FREESTANDING_DNS_HARNESS_SRC)
	@echo "== run =="
	@LEAKS=$$(uname -s | grep -qi linux && echo detect_leaks=1 || echo detect_leaks=0); \
	ASAN_OPTIONS=$$LEAKS UBSAN_OPTIONS=halt_on_error=1 $(FREESTANDING_DNS_HARNESS_BIN)
	@rm -f $(FREESTANDING_DNS_HARNESS_BIN)

# ── EFI_UDP4 datagram provider: freestanding-PE compile gate (6.4b step 4) ────────────
# The BYO EFI datagram-provider TUs (socket_efi_tcp4 unified stream+datagram, socket_efi_udp4,
# event_efi datagram completion wiring) must keep compiling for the REAL UEFI target, a PE/COFF
# cross build with no hosted libc, on BOTH arches UEFI ships (x86_64 + AArch64). This gate compiles
# them with the SAME flags the QEMU build (build_s4.sh) uses (-ffreestanding -fshort-wchar
# -mno-red-zone -DKEEL_FREESTANDING + the freestanding shim), plus -Wpedantic -Werror. Compile-only
# (-c); the actual EFI link + run is the QEMU/OVMF e2e (6.4c). Skips with a note off clang / a missing
# PE backend. Host correctness is covered by the mock-EFI harness (build_mock_efi_test.sh).
# Datagram build (KEEL_UEFI_DATAGRAM on): the unified provider + event_efi datagram completion +
# the EFI_UDP4 substrate. TCP-only build (KEEL_UEFI_DATAGRAM off): event_efi + socket_efi_tcp4 must
# compile with NO datagram code and NO kl_uefi_udp_*/KlCompLife references, the boundary that keeps
# U-3/U-4/U-7 + S-4/S-6/S-7 (which link event_efi.c but not the UDP provider) building. The gate
# proves BOTH configs compile, both arches. socket_efi_udp4.c is datagram-only (no TCP-only pass).
UEFI_DGRAM_TU     = integrations/platform/uefi/socket_efi_tcp4.c integrations/platform/uefi/socket_efi_udp4.c \
                    integrations/platform/uefi/event_efi.c
UEFI_TCPONLY_TU   = integrations/platform/uefi/socket_efi_tcp4.c integrations/platform/uefi/event_efi.c
UEFI_DGRAM_GATE_CFLAGS = -ffreestanding -fshort-wchar -fno-stack-protector -fno-builtin -std=c11 \
                         -DKEEL_FREESTANDING -isystem $(FREESTANDING_SHIM) \
                         -Ibuild/alloc_config_fs/$$FSALIGN -Iinclude -DKL_ALLOC_ALIGNMENT=$$FSALIGN -Ivendor/llhttp -Isrc -Iintegrations/platform/uefi \
                         -Wall -Wextra -Wpedantic -Werror
# UEFI_GATE_STRICT (set by CI, .github/workflows/ci.yml): every FREESTANDING_TARGETS arch MUST compile;
# no toolchain-absence SKIP is allowed to green-pass. Locally it is unset, so a dev without the clang PE
# cross target still gets an (announced) skip rather than a hard failure. Either way the gate counts the
# arches it actually compiled and refuses to print OK for arches it skipped (no false-green no-op).
uefi-dgram-gate:
	@echo "== EFI_UDP4 datagram provider: freestanding-PE compile gate (x86_64 + aarch64, -Werror -Wpedantic) =="
	@if [ "$(FREESTANDING_IS_CLANG)" != yes ]; then \
	  if [ -n "$(UEFI_GATE_STRICT)" ]; then echo "  FAIL: strict gate requires a clang PE cross target"; exit 1; fi; \
	  echo "  SKIP (needs a clang PE cross target; set UEFI_GATE_STRICT=1 to require it)"; exit 0; \
	fi
	@want=0; got=0; \
	for tgt in $(FREESTANDING_TARGETS); do \
	  $(KEEL_FS_ALIGN_SH) \
	  want=$$((want+1)); \
	  if ! echo 'int x;' | $(FREESTANDING_LIB_CC) --target=$$tgt -ffreestanding -c -x c -o /dev/null - >/dev/null 2>&1; then \
	    if [ -n "$(UEFI_GATE_STRICT)" ]; then echo "  FAIL: strict gate requires the $$tgt PE backend"; exit 1; fi; \
	    echo "  SKIP $$tgt (backend unavailable)"; continue; \
	  fi; \
	  case "$$tgt" in x86_64*) RZ="-mno-red-zone";; *) RZ="";; esac; \
	  for f in $(UEFI_DGRAM_TU); do \
	    $(FREESTANDING_LIB_CC) --target=$$tgt $$RZ $(UEFI_DGRAM_GATE_CFLAGS) -DKEEL_UEFI_DATAGRAM -c $$f -o /dev/null || \
	      { echo "  FAIL [$$tgt] (datagram) $$f"; exit 1; }; \
	  done; \
	  for f in $(UEFI_TCPONLY_TU); do \
	    $(FREESTANDING_LIB_CC) --target=$$tgt $$RZ $(UEFI_DGRAM_GATE_CFLAGS) -c $$f -o /dev/null || \
	      { echo "  FAIL [$$tgt] (TCP-only: KEEL_UEFI_DATAGRAM off) $$f"; exit 1; }; \
	  done; \
	  echo "  [$$tgt] EFI TUs compiled clean (datagram + TCP-only)"; got=$$((got+1)); \
	done; \
	if [ -n "$(UEFI_GATE_STRICT)" ] && [ "$$got" -lt "$$want" ]; then \
	  echo "  FAIL: strict gate compiled $$got/$$want arches"; exit 1; \
	fi; \
	if [ "$$got" -eq 0 ]; then echo "  SKIP: no PE arch compiled (no false green)"; exit 0; fi; \
	echo "== uefi-dgram-gate OK ($$got/$$want arch(es): datagram [tcp4+udp4+event_efi] + TCP-only [tcp4+event_efi]) =="

.PHONY: check-backend-isolation check-state-dispatch check-state-dispatch-selftest check-tla check-tla-full check-tla-subset check-tla-manifest check-tla-record check-tla-selftest check-tla-scope check-tla-sync check-tla-sync-selftest FORCE version-sync check-version-drift release check-release-artifacts check-release-artifacts-strict release-reproduce check-workflows rc-validate check-install check-installed-consumer check-public-headers check-public-coverage check-allocator-boundaries check-sockaddr-neutral check-tier1-boundary check-pipe-seam check-no-dgram-life check-symbol-namespace check-symbol-namespace-selftest check-symbol-namespace-freestanding check-cloexec check-doc-refs check-test-layout check-no-kludp check-no-httplegacy check-substrate-purity check-protocol-no-integration check-integration-seam check-protocol-home check-old-layout check-no-milestones check-no-em-dash check-no-eventloop-fd check-no-fsnode-in-protocols check-site freestanding-headers freestanding-lib freestanding-lib-dgram freestanding-dgram freestanding-dgram-link freestanding-lib-dns freestanding-dns freestanding-dns-link freestanding-dns-harness uefi-dgram-gate freestanding-lib-selfcontained freestanding-lib-server freestanding-lib-server-selfcontained freestanding-lib-dns-selfcontained freestanding-lib-dgram-selfcontained freestanding-link freestanding-harness
.PHONY: all test clean examples debug debug-test analyze cppcheck fuzz fuzz-replay docs smoke \
        smoke-tcp smoke-dns install uninstall coverage bench bench-build \
        smoke-completion-inject smoke-completion-inject-asan

# Print the resolved build id (debugging the per-backend object tree).
print-build-id:
	@echo "KEEL_BUILD_ID=[$(KEEL_BUILD_ID)] OBJDIR=[$(OBJDIR)] STAMP=[$(KEEL_STAMP)]"
