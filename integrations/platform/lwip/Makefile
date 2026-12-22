# integrations/platform/lwip: Keel on the lwIP TCP/IP stack (socket + event providers).
#
# Bring-your-own lwIP: NOT vendored. Point LWIP_DIR at an lwIP checkout that also
# carries contrib/ports/unix (the host arch/sys port), e.g.:
#     make check LWIP_DIR=/path/to/lwip                 # build-gate (no lwIP lib)
#     make test  LWIP_DIR=/path/to/lwip                 # loopback runtime test
#
# `check` compiles the providers against your lwIP + the public Keel headers; a
# clean compile proves Keel's public KlSocketProvider + KlEventProvider API is
# sufficient to author an lwIP platform using no internal Keel or host types.
# `test` builds a small lwIP (core + unix port) and runs a real Keel server +
# client over lwIP's loopback netif. lwIP is readiness-only (lwip_poll).

KEEL_ROOT ?= ../../..
# The allocation alignment libkeel.a was built with: the root Makefile writes it next to the archive
# (keel_alloc.mk): the configured include directory, which must precede include/, and the define.
# Never recomputed here, so this adapter always agrees with the library it links.
-include $(KEEL_ROOT)/keel_alloc.mk
KEEL_ALLOC_CFLAG ?= $(error $(KEEL_ROOT)/keel_alloc.mk not found: build core first (cd $(KEEL_ROOT) && make))
LWIP_DIR  ?= ../../../../lwip
CC        ?= cc

LWIP_INC = -I$(LWIP_DIR)/src/include -I$(LWIP_DIR)/contrib/ports/unix/port/include
CFLAGS  ?= -std=c11 -O2 -Wall -Wextra -Werror -fstack-protector-strong
# KEEL_PLATFORM_LWIP routes keel/net.h to lwip/sockets.h instead of the host
# <sys/socket.h>, so a TU that also includes lwIP's headers has one consistent set
# of socket types/macros (no PF_INET6 / MSG_* redefinition clashes).
# -I. first so our lwipopts.h + keel_lwip.h win; then Keel public headers + lwIP.
CFLAGS  += -DKEEL_PLATFORM_LWIP=1 -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include $(LWIP_INC)
# _DEFAULT_SOURCE: defines SSIZE_MAX so lwIP's arch.h uses the host ssize_t
# (else it typedefs ssize_t=int, clashing with <sys/types.h>); also exposes
# usleep() used by the loopback test under -std=c11.
# Large-file support, as libkeel's own Linux build has (KEEL_LFS_DEFS in the top Makefile): the
# raw glue's file send preads at offsets past 2 GiB, which a 32-bit off_t would wrap. Every rule
# below that names -D_DEFAULT_SOURCE carries it, so each TU here agrees on off_t (no Keel header
# carries an off_t, so this does not have to match libkeel's own build).
LFS_DEFS :=
ifeq ($(shell uname -s),Linux)
LFS_DEFS := -D_FILE_OFFSET_BITS=64
endif
CFLAGS  += -D_DEFAULT_SOURCE $(LFS_DEFS)

# ── build-gate: providers compile against public Keel API + lwIP headers ──────
check: socket_lwip.o event_lwip.o resolve_sync_lwip.o platform_wakeup_lwip.o
	@echo "integrations/platform/lwip: providers compile against $(LWIP_DIR) (public API sufficient)"

# socket_lwip now carries the datagram data-plane too (KlDatagramOps folded onto the
# provider, Stage 3 of the A2 refactor), so it uses only public Keel headers; there
# is no separate udp_io_lwip link artifact.
socket_lwip.o: socket_lwip.c keel_lwip.h lwipopts.h
	$(CC) $(CFLAGS) -c -o $@ $<
event_lwip.o: event_lwip.c keel_lwip.h lwipopts.h
	$(CC) $(CFLAGS) -c -o $@ $<
# resolve_sync_lwip / platform_wakeup_lwip override internal Keel seams, so they need
# internal headers (-Isrc: resolve_sync.h, platform.h) alongside lwIP's netdb/sockets.
resolve_sync_lwip.o: resolve_sync_lwip.c lwipopts.h
	$(CC) $(CFLAGS) -I$(KEEL_ROOT)/src -c -o $@ $<
platform_wakeup_lwip.o: platform_wakeup_lwip.c lwipopts.h
	$(CC) $(CFLAGS) -I$(KEEL_ROOT)/src -c -o $@ $<

# ── loopback runtime test: a real Keel server + client over lwIP loopback ─────
# Runs against a STOCK libkeel.a: no -DKEEL_PLATFORM_LWIP library build. Since the
# KlSockAddr neutralization (docs/keel_sockaddr_design.md) core speaks KlSockAddr
# only; socket_lwip.c marshals KlSockAddr <-> lwIP sockaddr at the provider
# boundary and server bind parses the numeric address via kl_sockaddr_parse, so no
# host-layout sockaddr ever reaches lwIP. `make -C ../../.. && make loopback LWIP_DIR=...`
# builds the stock lib, a minimal lwIP (core+IPv4+api+unix port), and runs the test.
KEEL_LIB ?= $(KEEL_ROOT)/libkeel.a
LWIP_SRCS = $(wildcard $(LWIP_DIR)/src/core/*.c) \
            $(wildcard $(LWIP_DIR)/src/core/ipv4/*.c) \
            $(wildcard $(LWIP_DIR)/src/api/*.c) \
            $(LWIP_DIR)/src/netif/ethernet.c \
            $(LWIP_DIR)/contrib/ports/unix/port/sys_arch.c
liblwip.a: $(LWIP_SRCS)
	@echo "building lwIP ($(words $(LWIP_SRCS)) files) ..."
	@$(CC) -w -std=c11 -O2 -D_GNU_SOURCE -I. $(LWIP_INC) -c $(LWIP_SRCS)
	@$(AR) rcs $@ $(notdir $(LWIP_SRCS:.c=.o))

# Allocation-failure coverage for the readiness provider's registration arrays: a
# size-tracking allocator fails chosen reallocs of a growing kl_event_add. Starts no
# lwIP stack (the provider's add/mod/del/close make no lwip_* call). Run by `loopback`.
event-grow: socket_lwip.o event_lwip.o resolve_sync_lwip.o platform_wakeup_lwip.o liblwip.a
	@test -f "$(KEEL_LIB)" || { echo "build the stock lib first: make -C $(KEEL_ROOT)"; exit 1; }
	$(CC) $(CFLAGS) -o tests/event_lwip_grow_test tests/event_lwip_grow_test.c \
	  socket_lwip.o event_lwip.o resolve_sync_lwip.o platform_wakeup_lwip.o \
	  liblwip.a "$(KEEL_LIB)" -lpthread
	./tests/event_lwip_grow_test

loopback: event-grow socket_lwip.o event_lwip.o resolve_sync_lwip.o platform_wakeup_lwip.o liblwip.a
	@test -f "$(KEEL_LIB)" || { echo "build the stock lib first: make -C $(KEEL_ROOT)"; exit 1; }
	$(CC) $(CFLAGS) -I$(KEEL_ROOT)/src -o tests/lwip_loopback_test tests/lwip_loopback_test.c \
	  socket_lwip.o event_lwip.o resolve_sync_lwip.o platform_wakeup_lwip.o \
	  liblwip.a "$(KEEL_LIB)" -lpthread
	./tests/lwip_loopback_test
	@echo "integrations/platform/lwip: loopback runtime test OK (stock libkeel + lwIP provider)"

# ── optional HTTPS phase: TLS over lwIP (mbedTLS BIO → lwIP socket provider) ───
# Builds the mbedTLS adapter (../../tls/mbedtls) and links it into the loopback with
# -DLWT_TLS, so the test adds a genuine TLS handshake + request over lwIP, proving
# the mbedTLS socket-BIO routed through kl_socket_provider_lwip() (no lwIP-specific
# TLS code). BYO mbedTLS via MBEDTLS_DIR (a source tree or a system prefix):
#     make loopback-tls LWIP_DIR=/path/to/lwip MBEDTLS_DIR=/path/to/mbedtls
MBEDTLS_DIR ?=
MBEDTLS_INC  = $(if $(MBEDTLS_DIR),-I$(MBEDTLS_DIR)/include -I$(MBEDTLS_DIR)/library,)
MBEDTLS_LIB  = $(if $(MBEDTLS_DIR),-L$(MBEDTLS_DIR)/library -L$(MBEDTLS_DIR)/lib,) \
               -lmbedtls -lmbedx509 -lmbedcrypto

loopback-tls: socket_lwip.o event_lwip.o resolve_sync_lwip.o platform_wakeup_lwip.o liblwip.a
	@test -f "$(KEEL_LIB)" || { echo "build the stock lib first: make -C $(KEEL_ROOT)"; exit 1; }
	$(MAKE) -C ../../tls/mbedtls MBEDTLS_DIR=$(MBEDTLS_DIR)
	$(CC) $(CFLAGS) -DLWT_TLS -I../../tls/mbedtls $(MBEDTLS_INC) -I$(KEEL_ROOT)/src \
	  -o tests/lwip_loopback_test tests/lwip_loopback_test.c \
	  socket_lwip.o event_lwip.o resolve_sync_lwip.o platform_wakeup_lwip.o \
	  ../../tls/mbedtls/libkeel_mbedtls.a liblwip.a "$(KEEL_LIB)" $(MBEDTLS_LIB) -lpthread
	./tests/lwip_loopback_test
	@echo "integrations/platform/lwip: loopback + HTTPS runtime test OK (stock libkeel + lwIP + mbedTLS)"

# ── NO_SYS=1 raw (tcp_*) lwIP archive: shared foundation for the raw provider ──
# Builds a NO_SYS=1 lwIP (liblwip_raw.a) from lwipopts_raw.h: the base the KEEL
# lwIP-raw completion provider + its raw_*_test suite (loopback-raw, below) run
# on, entirely in-process (no tap, no root). (The original standalone feasibility
# proof, raw_loopback_spike.c, was retired once the provider suite subsumed it.)
#
# The trick to make the raw build pick up lwipopts_raw.h (lwIP's opt.h does an
# unconditional `#include "lwipopts.h"`): compile in a scratch dir (raw_build/)
# that contains a one-line lwipopts.h forwarding to ../lwipopts_raw.h, and put
# that dir FIRST on the include path; so it wins over the NO_SYS=0 lwipopts.h
# in `.`. Raw build uses ONLY src/core + src/core/ipv4 (+ netif/loopif when it
# exists as a .c; in STABLE-2_2_0 the loopif lives in core/netif.c under
# LWIP_HAVE_LOOPIF, so no extra netif file is needed). No src/api, no sys_arch.
# A self-contained arch port for NO_SYS=1: we deliberately do NOT use lwIP's
# contrib unix port (that's the threaded sys_arch; it defines LWIP_RAND() to
# lwip_port_rand() and drags in sys_arch.c). NO_SYS=1 needs only cc.h (compiler
# abstraction: byte order + printf format defines) and a trivial sys_arch.h.
RAW_BUILD  = raw_build
RAW_SRCS   = $(wildcard $(LWIP_DIR)/src/core/*.c) \
             $(wildcard $(LWIP_DIR)/src/core/ipv4/*.c)
RAW_INC    = -I$(RAW_BUILD) -I$(LWIP_DIR)/src/include

$(RAW_BUILD)/lwipopts.h:
	@mkdir -p $(RAW_BUILD)/arch
	@echo '#include "../lwipopts_raw.h"' > $@

# Minimal compiler-abstraction header (cc.h), no contrib port needed.
$(RAW_BUILD)/arch/cc.h: $(RAW_BUILD)/lwipopts.h
	@printf '%s\n' \
	  '#ifndef LWIP_ARCH_CC_H' \
	  '#define LWIP_ARCH_CC_H' \
	  '#include <sys/time.h>' \
	  '#define LWIP_TIMEVAL_PRIVATE 0' \
	  '#define LWIP_ERRNO_STDINCLUDE 1' \
	  '#include <endian.h>' \
	  '#ifndef BYTE_ORDER' \
	  '#define BYTE_ORDER LITTLE_ENDIAN' \
	  '#endif' \
	  '#include <inttypes.h>' \
	  '#define X8_F  "02" PRIx8' \
	  '#define U16_F PRIu16' \
	  '#define S16_F PRId16' \
	  '#define X16_F PRIx16' \
	  '#define U32_F PRIu32' \
	  '#define S32_F PRId32' \
	  '#define X32_F PRIx32' \
	  '#define SZT_F "zu"' \
	  '#endif' > $@

# Trivial sys_arch.h: NO_SYS=1 uses none of the sys_* prototypes, but lwIP still
# #includes this header. Empty guard is enough.
$(RAW_BUILD)/arch/sys_arch.h: $(RAW_BUILD)/lwipopts.h
	@printf '%s\n' \
	  '#ifndef LWIP_ARCH_SYS_ARCH_H' \
	  '#define LWIP_ARCH_SYS_ARCH_H' \
	  '#endif' > $@

RAW_ARCH = $(RAW_BUILD)/arch/cc.h $(RAW_BUILD)/arch/sys_arch.h

liblwip_raw.a: $(RAW_BUILD)/lwipopts.h $(RAW_ARCH) $(RAW_SRCS)
	@echo "building NO_SYS=1 lwIP ($(words $(RAW_SRCS)) files) ..."
	@$(CC) -w -std=c11 -O2 -D_DEFAULT_SOURCE $(LFS_DEFS) $(RAW_INC) -c $(RAW_SRCS)
	@$(AR) rcs $@ $(notdir $(RAW_SRCS:.c=.o))

# ── Phase 9 / RC-3: lwIP raw COMPLETION backend as a RUNTIME PROVIDER on a STOCK libkeel ──
# The completion counterpart of `loopback` (which rides a STOCK libkeel over the readiness
# lwIP provider); and now built the SAME way. RC-3 retired BACKEND=lwipraw: event_lwip_raw.c
# is a pure runtime KlEventProvider (no kl_event_*_builtin / kl_comp_ops_builtin), so it drops
# onto a STOCK libkeel whose always-linked completion driver + dispatch (completion_driver.c /
# completion_dispatch.c, present since RC-1) reach it via loop->ops->completion. See
# docs/completion_axis_runtime_design.md (RC-3) + docs/phase9_lwip_raw_design.md.
#
# Steps:
#   1. Build the NO_SYS=1 lwIP archive (liblwip_raw.a) + the raw_build scratch dir
#      (lwipopts.h forwarder + arch/cc.h), reusing the NO_SYS raw-build mechanism.
#   2. Build a STOCK libkeel (the DEFAULT readiness backend, epoll/kqueue; always carries
#      the completion driver + dispatch from RC-1). NO BACKEND= override.
#   3. Compile the lwip-raw PROVIDER objects (event_lwip_raw.o + lwip_raw_glue.o) against
#      the raw lwIP includes + the internal src/ seams.
#   4. Link + run raw_tick_test against those objects + the stock libkeel + liblwip_raw.a.
#
# raw_tick_test injects the provider at runtime: kl_event_ctx_init_ex(.., kl_event_provider_
# lwip_raw()) for P9-1, and KlHttpServerConfig.event_provider = kl_event_provider_lwip_raw() for the
# server cases (P9-2/3/4); the server auto-wires the paired overlapped socket provider from
# the loop's native_provider(). Existing readiness targets (loopback/loopback-tls)
# are untouched.
LWIPRAW_KEEL_LIB = $(KEEL_ROOT)/libkeel.a
# The lwip-raw provider objects. event_lwip_raw.c is OUR code (no lwIP headers); build it
# -Wall -Wextra -Werror against the internal src/ seams (completion.h/socket.h) + keel_lwip_raw.h.
# lwip_raw_glue.c is the lwIP-only TU, relaxed warnings (-w) against the NO_SYS=1 lwIP headers.
# event_lwip_raw.c is OUR code (no lwIP headers). lwip_raw_glue.c + lwip_raw_testclient.c are
# the lwIP-only TUs, relaxed warnings (-w) against the NO_SYS=1 lwIP headers. The glue also
# includes keel/allocator.h (KlAllocator only, no socket/net type, so the header seam holds),
# so it needs -I$(KEEL_ROOT)/include.
event_lwip_raw.o: event_lwip_raw.c keel_lwip_raw.h lwip_raw_glue.h
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -fstack-protector-strong -D_DEFAULT_SOURCE $(LFS_DEFS) \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src -c -o $@ $<

lwip_raw_glue.o: lwip_raw_glue.c lwip_raw_glue.h $(RAW_BUILD)/lwipopts.h $(RAW_ARCH)
	$(CC) -std=c11 -O2 -w -D_DEFAULT_SOURCE $(LFS_DEFS) $(RAW_INC) -I. \
	  $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -c -o $@ $<

tests/lwip_raw_testclient.o: tests/lwip_raw_testclient.c tests/lwip_raw_testclient.h $(RAW_BUILD)/lwipopts.h $(RAW_ARCH)
	$(CC) -std=c11 -O2 -w -D_DEFAULT_SOURCE $(LFS_DEFS) $(RAW_INC) -I. -c -o $@ $<

# raw_tick_test (lifetime/close/cancel) + raw_recv_test (Stage A: receive/concurrency/saturation/
# context) + raw_send_test (Stage B: bounded send/file) + raw_caps_test (Stage C: fail-early
# connect/bind/UDP capability contract). All use the public API + two internal seams (event_caps.h
# for the compatibility negotiation; the glue/testclient headers); hence -Isrc alongside -I. for
# keel_lwip_raw.h.
LWIPRAW_OBJS = event_lwip_raw.o lwip_raw_glue.o tests/lwip_raw_testclient.o
loopback-raw: $(LWIPRAW_OBJS) liblwip_raw.a
	@echo "building STOCK libkeel (default readiness backend + completion driver/dispatch) ..."
	$(MAKE) -C $(KEEL_ROOT)
	$(CC) -std=c11 -O2 -Wall -Wextra -D_DEFAULT_SOURCE $(LFS_DEFS) \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_tick_test tests/raw_tick_test.c \
	  $(LWIPRAW_OBJS) \
	  "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a -lpthread
	$(CC) -std=c11 -O2 -Wall -Wextra -D_DEFAULT_SOURCE $(LFS_DEFS) \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_recv_test tests/raw_recv_test.c \
	  $(LWIPRAW_OBJS) \
	  "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a -lpthread
	$(CC) -std=c11 -O2 -Wall -Wextra -D_DEFAULT_SOURCE $(LFS_DEFS) \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_send_test tests/raw_send_test.c \
	  $(LWIPRAW_OBJS) \
	  "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a -lpthread
	$(CC) -std=c11 -O2 -Wall -Wextra -D_DEFAULT_SOURCE $(LFS_DEFS) \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_caps_test tests/raw_caps_test.c \
	  $(LWIPRAW_OBJS) \
	  "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a -lpthread
	$(CC) -std=c11 -O2 -Wall -Wextra -D_DEFAULT_SOURCE $(LFS_DEFS) \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_client_test tests/raw_client_test.c \
	  $(LWIPRAW_OBJS) \
	  "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a -lpthread
	$(CC) -std=c11 -O2 -Wall -Wextra -D_DEFAULT_SOURCE $(LFS_DEFS) \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_pool_test tests/raw_pool_test.c \
	  $(LWIPRAW_OBJS) \
	  "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a -lpthread
	$(CC) -std=c11 -O2 -Wall -Wextra -D_DEFAULT_SOURCE $(LFS_DEFS) \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_he_test tests/raw_he_test.c \
	  $(LWIPRAW_OBJS) \
	  "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a -lpthread
	$(CC) -std=c11 -O2 -Wall -Wextra -D_DEFAULT_SOURCE $(LFS_DEFS) \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_udp_test tests/raw_udp_test.c \
	  $(LWIPRAW_OBJS) \
	  "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a -lpthread
	$(CC) -std=c11 -O2 -Wall -Wextra -D_DEFAULT_SOURCE $(LFS_DEFS) \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_dns_test tests/raw_dns_test.c \
	  $(LWIPRAW_OBJS) \
	  "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a -lpthread
	$(CC) -std=c11 -O2 -Wall -Wextra -D_DEFAULT_SOURCE $(LFS_DEFS) \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_datagram_test tests/raw_datagram_test.c \
	  $(LWIPRAW_OBJS) \
	  "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a -lpthread
	$(CC) -std=c11 -O2 -Wall -Wextra -D_DEFAULT_SOURCE $(LFS_DEFS) \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_drain_test tests/raw_drain_test.c \
	  $(LWIPRAW_OBJS) \
	  "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a -lpthread
	$(CC) -std=c11 -O2 -Wall -Wextra -D_DEFAULT_SOURCE $(LFS_DEFS) \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_teardown_test tests/raw_teardown_test.c \
	  $(LWIPRAW_OBJS) \
	  "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a -lpthread
	$(CC) -std=c11 -O2 -Wall -Wextra -D_DEFAULT_SOURCE $(LFS_DEFS) \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_ident_test tests/raw_ident_test.c \
	  $(LWIPRAW_OBJS) \
	  "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a -lpthread
	$(CC) -std=c11 -O2 -Wall -Wextra -D_DEFAULT_SOURCE $(LFS_DEFS) \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_connect_cancel_test tests/raw_connect_cancel_test.c \
	  $(LWIPRAW_OBJS) \
	  "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a -lpthread
	$(CC) -std=c11 -O2 -Wall -Wextra -D_DEFAULT_SOURCE $(LFS_DEFS) \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_eof_test tests/raw_eof_test.c \
	  $(LWIPRAW_OBJS) \
	  "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a -lpthread
	./tests/raw_tick_test
	./tests/raw_recv_test
	./tests/raw_send_test
	./tests/raw_caps_test
	./tests/raw_client_test
	./tests/raw_pool_test
	./tests/raw_he_test
	./tests/raw_udp_test
	./tests/raw_dns_test
	./tests/raw_datagram_test
	./tests/raw_drain_test
	./tests/raw_teardown_test
	./tests/raw_ident_test
	./tests/raw_connect_cancel_test
	./tests/raw_eof_test
	@echo "integrations/platform/lwip: P9/LC-1/LC-2/LC-3a/LC-3/7B-8 lwIP raw completion tests OK (runtime injection on stock libkeel)"

# ASan+UBSan+LSan variant: the lifetime/close/cancel + Stage-A receive/context cases need it.
# Builds a STOCK DEBUG libkeel (make -C .. debug) + sanitizer-instrumented provider objects + tests.
LWIPRAW_ASAN = -std=c11 -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer -D_DEFAULT_SOURCE $(LFS_DEFS)
# `make -C $(KEEL_ROOT) debug` runs the root `clean`, whose integrations-clean cascade removes this
# backend's raw_build tree; so re-materialize it (liblwip_raw.a pulls lwipopts.h + RAW_ARCH via its
# own prerequisites) AFTER the root build, before anything here compiles against $(RAW_INC).
loopback-raw-asan: $(RAW_BUILD)/lwipopts.h $(RAW_ARCH) liblwip_raw.a
	@echo "building STOCK DEBUG libkeel (ASan+UBSan) ..."
	$(MAKE) -C $(KEEL_ROOT) debug
	$(MAKE) liblwip_raw.a
	$(CC) $(LWIPRAW_ASAN) -Wall -Wextra -Werror \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src -c -o event_lwip_raw.o event_lwip_raw.c
	$(CC) $(LWIPRAW_ASAN) -w $(RAW_INC) -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include \
	  -c -o lwip_raw_glue.o lwip_raw_glue.c
	$(CC) $(LWIPRAW_ASAN) -w $(RAW_INC) -I. -c -o tests/lwip_raw_testclient.o \
	  tests/lwip_raw_testclient.c
	$(CC) $(LWIPRAW_ASAN) -Wall -Wextra \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_tick_test tests/raw_tick_test.c \
	  $(LWIPRAW_OBJS) \
	  "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a -lpthread
	$(CC) $(LWIPRAW_ASAN) -Wall -Wextra \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_recv_test tests/raw_recv_test.c \
	  $(LWIPRAW_OBJS) \
	  "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a -lpthread
	$(CC) $(LWIPRAW_ASAN) -Wall -Wextra \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_send_test tests/raw_send_test.c \
	  $(LWIPRAW_OBJS) \
	  "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a -lpthread
	$(CC) $(LWIPRAW_ASAN) -Wall -Wextra \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_caps_test tests/raw_caps_test.c \
	  $(LWIPRAW_OBJS) \
	  "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a -lpthread
	$(CC) $(LWIPRAW_ASAN) -Wall -Wextra \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_client_test tests/raw_client_test.c \
	  $(LWIPRAW_OBJS) \
	  "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a -lpthread
	$(CC) $(LWIPRAW_ASAN) -Wall -Wextra \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_pool_test tests/raw_pool_test.c \
	  $(LWIPRAW_OBJS) \
	  "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a -lpthread
	$(CC) $(LWIPRAW_ASAN) -Wall -Wextra \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_he_test tests/raw_he_test.c \
	  $(LWIPRAW_OBJS) \
	  "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a -lpthread
	$(CC) $(LWIPRAW_ASAN) -Wall -Wextra \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_udp_test tests/raw_udp_test.c \
	  $(LWIPRAW_OBJS) \
	  "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a -lpthread
	$(CC) $(LWIPRAW_ASAN) -Wall -Wextra \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_dns_test tests/raw_dns_test.c \
	  $(LWIPRAW_OBJS) \
	  "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a -lpthread
	$(CC) $(LWIPRAW_ASAN) -Wall -Wextra \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_datagram_test tests/raw_datagram_test.c \
	  $(LWIPRAW_OBJS) \
	  "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a -lpthread
	$(CC) $(LWIPRAW_ASAN) -Wall -Wextra \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_drain_test tests/raw_drain_test.c \
	  $(LWIPRAW_OBJS) \
	  "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a -lpthread
	$(CC) $(LWIPRAW_ASAN) -Wall -Wextra \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_teardown_test tests/raw_teardown_test.c \
	  $(LWIPRAW_OBJS) \
	  "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a -lpthread
	$(CC) $(LWIPRAW_ASAN) -Wall -Wextra \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_ident_test tests/raw_ident_test.c \
	  $(LWIPRAW_OBJS) \
	  "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a -lpthread
	$(CC) $(LWIPRAW_ASAN) -Wall -Wextra \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_connect_cancel_test tests/raw_connect_cancel_test.c \
	  $(LWIPRAW_OBJS) \
	  "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a -lpthread
	$(CC) $(LWIPRAW_ASAN) -Wall -Wextra \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_eof_test tests/raw_eof_test.c \
	  $(LWIPRAW_OBJS) \
	  "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a -lpthread
	ASAN_OPTIONS=detect_leaks=1 ./tests/raw_tick_test
	ASAN_OPTIONS=detect_leaks=1 ./tests/raw_recv_test
	ASAN_OPTIONS=detect_leaks=1 ./tests/raw_send_test
	ASAN_OPTIONS=detect_leaks=1 ./tests/raw_caps_test
	ASAN_OPTIONS=detect_leaks=1 ./tests/raw_client_test
	ASAN_OPTIONS=detect_leaks=1 ./tests/raw_pool_test
	ASAN_OPTIONS=detect_leaks=1 ./tests/raw_he_test
	ASAN_OPTIONS=detect_leaks=1 ./tests/raw_udp_test
	ASAN_OPTIONS=detect_leaks=1 ./tests/raw_dns_test
	ASAN_OPTIONS=detect_leaks=1 ./tests/raw_datagram_test
	ASAN_OPTIONS=detect_leaks=1 ./tests/raw_drain_test
	ASAN_OPTIONS=detect_leaks=1 ./tests/raw_teardown_test
	ASAN_OPTIONS=detect_leaks=1 ./tests/raw_ident_test
	ASAN_OPTIONS=detect_leaks=1 ./tests/raw_connect_cancel_test
	ASAN_OPTIONS=detect_leaks=1 ./tests/raw_eof_test
	@echo "integrations/platform/lwip: P9/LC-1/LC-2/LC-3a/LC-3/7B-8 lwIP raw completion tests OK under ASan+UBSan+LSan"

# ── LC-4: HTTPS (TLS) over the lwIP-raw COMPLETION backend (BYO mbedTLS, out of CI) ──
# The TLS counterpart of loopback-raw. Combines how loopback-tls (non-raw) links the mbedTLS adapter
# (../../tls/mbedtls/libkeel_mbedtls.a + $(MBEDTLS_LIB)) with how loopback-raw builds the raw provider
# objects ($(LWIPRAW_OBJS) + liblwip_raw.a on a STOCK libkeel). No lwip-raw TLS code exists. TLS
# rides two existing generic legs (client socket-BIO through the raw socket provider; server
# memory-BIO through completion_driver.c). See docs/phase10_lwip_raw_client_design.md §6 + §8 LC-4.
#
# Opt-in / out of standard CI (BYO mbedTLS), same posture as loopback-tls:
#     make loopback-raw-tls LWIP_DIR=/path/to/lwip MBEDTLS_DIR=<prefix>
loopback-raw-tls: $(LWIPRAW_OBJS) liblwip_raw.a
	@echo "building STOCK libkeel (default readiness backend + completion driver/dispatch) ..."
	$(MAKE) -C $(KEEL_ROOT)
	$(MAKE) -C ../../tls/mbedtls MBEDTLS_DIR=$(MBEDTLS_DIR)
	$(CC) -std=c11 -O2 -Wall -Wextra -D_DEFAULT_SOURCE $(LFS_DEFS) \
	  -I. -I../../tls/mbedtls $(MBEDTLS_INC) $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_tls_test tests/raw_tls_test.c \
	  $(LWIPRAW_OBJS) \
	  ../../tls/mbedtls/libkeel_mbedtls.a "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a $(MBEDTLS_LIB) -lpthread
	./tests/raw_tls_test
	@echo "integrations/platform/lwip: LC-4 HTTPS over lwIP raw completion OK (stock libkeel + lwIP raw + mbedTLS)"

# ASan+UBSan+LSan variant: the TLS handshake + memory-BIO drain path is the new memory surface.
loopback-raw-tls-asan: $(RAW_BUILD)/lwipopts.h $(RAW_ARCH) liblwip_raw.a
	@echo "building STOCK DEBUG libkeel (ASan+UBSan) ..."
	$(MAKE) -C $(KEEL_ROOT) debug
	$(MAKE) liblwip_raw.a
	$(MAKE) -C ../../tls/mbedtls MBEDTLS_DIR=$(MBEDTLS_DIR)
	$(CC) $(LWIPRAW_ASAN) -Wall -Wextra -Werror \
	  -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src -c -o event_lwip_raw.o event_lwip_raw.c
	$(CC) $(LWIPRAW_ASAN) -w $(RAW_INC) -I. $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include \
	  -c -o lwip_raw_glue.o lwip_raw_glue.c
	$(CC) $(LWIPRAW_ASAN) -w $(RAW_INC) -I. -c -o tests/lwip_raw_testclient.o \
	  tests/lwip_raw_testclient.c
	$(CC) $(LWIPRAW_ASAN) -Wall -Wextra \
	  -I. -I../../tls/mbedtls $(MBEDTLS_INC) $(KEEL_ALLOC_CFLAG) -I$(KEEL_ROOT)/include -I$(KEEL_ROOT)/src $(RAW_INC) \
	  -o tests/raw_tls_test tests/raw_tls_test.c \
	  $(LWIPRAW_OBJS) \
	  ../../tls/mbedtls/libkeel_mbedtls.a "$(LWIPRAW_KEEL_LIB)" liblwip_raw.a $(MBEDTLS_LIB) -lpthread
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 ./tests/raw_tls_test
	@echo "integrations/platform/lwip: LC-4 HTTPS over lwIP raw completion OK under ASan+UBSan+LSan"

clean:
	rm -f *.o *.a tests/*.o
	rm -f tests/lwip_loopback_test tests/event_lwip_grow_test \
	      tests/raw_tick_test tests/raw_recv_test tests/raw_send_test \
	      tests/raw_caps_test tests/raw_client_test tests/raw_he_test tests/raw_udp_test \
	      tests/raw_dns_test tests/raw_datagram_test tests/raw_drain_test tests/raw_tls_test \
	      tests/raw_teardown_test tests/raw_pool_test \
	      tests/raw_connect_cancel_test tests/raw_eof_test
	rm -rf tests/*.dSYM $(RAW_BUILD)

.PHONY: check event-grow loopback loopback-tls loopback-raw loopback-raw-asan loopback-raw-tls loopback-raw-tls-asan clean

# The adapter objects follow the archive's value: a rebuild of libkeel.a with another value rewrites
# keel_alloc.mk, which rebuilds them.
socket_lwip.o event_lwip.o resolve_sync_lwip.o platform_wakeup_lwip.o event_lwip_raw.o lwip_raw_glue.o tests/lwip_raw_testclient.o: $(KEEL_ROOT)/keel_alloc.mk
