# mk/alloc_alignment.mk: the one allocation alignment of a Keel build (KL_ALLOC_ALIGNMENT, see
# include/keel/allocator.h). Included by the root Makefile.
#
# The value is fixed once per build and handed to every consumer of the build as the same literal:
# a generated keel/alloc_config.h under build/alloc_config/<n>/ (build/alloc_config_fs/<n>/ for
# freestanding targets) that every in-tree compile finds
# ahead of include/ (the source copy of that header carries no value), -DKL_ALLOC_ALIGNMENT=<n> on
# every compile, the installed <keel/alloc_config.h>, keel.pc's Cflags, and keel_alloc.mk (written
# next to libkeel.a for the in-tree integration builds). Nothing downstream recomputes it.
#
# HOSTED. The allocator environment (a C library on a target) is named by preprocessing
# tools/alloc_align/platform.c with the build's compiler and flags; musl, which defines no macro of
# its own, is recognised from the compiler's target triple (see below). For an environment in the
# table, the value is, in order of precedence:
#   1. KEEL_ALLOC_ALIGNMENT=<n> given on the make command line or in the environment (explicit);
#   2. the value pinned for the environment in the table below (pinned);
#   3. the compiler's alignof(max_align_t) for the build's target and flags, from the header-first
#      probe tools/alloc_align/probe.c (probed; compile only, nothing runs),
# and it must be a power of two no greater than the guarantee the table documents for that
# allocator. KEEL_ALLOC_GUARANTEE cannot change a documented guarantee: on an environment in the
# table, a KEEL_ALLOC_GUARANTEE that differs from it is a build error. An environment NOT in the
# table (uClibc, DragonFly and other BSDs, illumos, an unrecognised libc, newlib/picolibc and other
# bare-metal C libraries, a musl toolchain whose triple does not say musl) fails the build
# unless both KEEL_ALLOC_ALIGNMENT=<n> and KEEL_ALLOC_GUARANTEE=<n> (the alignment your C library
# documents for malloc) are given. Every type Keel allocates is checked against the value at
# compile time (KL_STATIC_ASSERT_ALLOC_ALIGN), so a value too small for Keel fails the build.
#
# FREESTANDING. Every freestanding target states its value below; a target without one fails the
# build (no probe: the allocator is the platform's, not the compiler's).
#
#   make alloc-alignment                 (root Makefile) prints the value, where it came from, the
#                                        guarantee it was checked against, and the generated
#                                        include directory a source-tree embedder must use
#   make alloc-alignment-of FS_TARGET=t  prints the value stated for freestanding target t
#
# Only KEEL_ALLOC_ALIGNMENT and (for an environment not in the table) KEEL_ALLOC_GUARANTEE are knobs.
# Every other name this file defines, the classification and every keel_* helper included, is refused
# when it comes from outside (see "Internal names are not knobs" below).

# ── Internal names are not knobs ──────────────────────────────────────────────────────────────────
# Threat model. The build refuses every way of setting a configuration name other than the
# documented knobs from OUTSIDE its own files: the command line (which includes MAKEFLAGS and a
# parent make's command line), the environment (including `make -e`), `--eval`, and `override`
# (from `--eval=override ...` or from an extra makefile read before this one, `-f extra.mk -f
# Makefile`). Makefile code that includes Keel's Makefile (or is read after it, `-f Makefile -f
# extra.mk`) and then redefines its internals is equivalent to editing Keel's build files and is out
# of scope: no check written in make can run after the last makefile that redefines it.
#
# First, before anything here is defined or used. A name set from outside would replace this file's
# definition (a helper such as keel_alloc_check or keel_alloc_resolve, a table row, the
# classification) and let a build claim an alignment its allocator does not guarantee, so every
# variable named keel_*, KEEL_ALLOC_*, KEEL_FS_ALLOC_* or KEEL_FS_ALIGN_* whose origin is "command
# line", "environment", "environment override" or "override" at this point stops the build (this
# file's own one `override`, of KEEL_ALLOC_GEN_ROOT, comes after the check). Allowed:
# KEEL_ALLOC_ALIGNMENT; KEEL_ALLOC_GUARANTEE (which mk accepts only for an environment not in the
# table); KEEL_ALLOC_GEN_ROOT from the command line only (validated below); and the gate's
# KEEL_ALLOC_SELFTEST=1 with KEEL_ALLOC_PLATFORM on the command line, for `make alloc-alignment`
# alone, which prints and builds nothing (tools/check_alloc_align.sh). The check uses no helper
# variable (a helper could be replaced), only built-in functions on $(.VARIABLES) and $(origin), and
# its loop variable is a foreach-local name.
ifneq ($(filter command environment override,$(firstword $(origin keel__v))),)
  $(error keel__v is internal to mk/alloc_alignment.mk and cannot be set from the $(origin keel__v))
endif
$(foreach keel__v,$(filter-out KEEL_ALLOC_ALIGNMENT KEEL_ALLOC_GUARANTEE KEEL_ALLOC_SELFTEST KEEL_ALLOC_GEN_ROOT KEEL_ALLOC_PLATFORM,\
    $(filter keel_% KEEL_ALLOC_% KEEL_FS_ALLOC_% KEEL_FS_ALIGN_%,$(.VARIABLES))),\
  $(if $(filter command environment override,$(firstword $(origin $(keel__v)))),\
    $(error $(keel__v) is internal to mk/alloc_alignment.mk and cannot be set from the $(origin $(keel__v)))))
ifneq ($(filter environment override,$(firstword $(origin KEEL_ALLOC_GEN_ROOT))),)
  $(error KEEL_ALLOC_GEN_ROOT is internal and cannot come from the $(origin KEEL_ALLOC_GEN_ROOT); unset it)
endif
ifneq ($(filter environment override,$(firstword $(origin KEEL_ALLOC_PLATFORM))),)
  $(error KEEL_ALLOC_PLATFORM cannot be set from the $(origin KEEL_ALLOC_PLATFORM): the build classifies its allocator itself; for an environment it does not know, give KEEL_ALLOC_ALIGNMENT and KEEL_ALLOC_GUARANTEE)
endif
ifneq ($(filter command,$(firstword $(origin KEEL_ALLOC_PLATFORM))),)
  ifneq ($(KEEL_ALLOC_SELFTEST)|$(strip $(MAKECMDGOALS)),1|alloc-alignment)
    $(error KEEL_ALLOC_PLATFORM cannot be set from the $(origin KEEL_ALLOC_PLATFORM): the build classifies its allocator itself; for an environment it does not know, give KEEL_ALLOC_ALIGNMENT and KEEL_ALLOC_GUARANTEE)
  endif
endif

KEEL_ALLOC_MK_DIR := $(dir $(lastword $(MAKEFILE_LIST)))
# The tree root, relative (empty from the root Makefile), so every path below stays relative: cl
# under MSYS2 cannot take an absolute POSIX path (docs/msvc_build.md).
KEEL_ALLOC_ROOT := $(patsubst %mk/,%,$(KEEL_ALLOC_MK_DIR))
keel_rparen := )

# ── Allocator environments: the malloc guarantee of each (bytes) ───────────────────────────────────
# A row is a C library's allocator on a target (named by tools/alloc_align/platform.c), never a word
# size: the guarantee belongs to the allocator implementation. KL_ALLOC_ALIGNMENT is the minimum
# alignment that environment guarantees, not the largest alignment the CPU or compiler supports.
# Evidence kinds: documented (vendor documentation, quoted), source (allocator source), measured
# (observed here; supporting only). A pinned value is used instead of the probe.
#
# linux-glibc-x86_64, linux-glibc-aarch64: glibc malloc. 16, documented. glibc manual, "Aligned
#   Memory Blocks": "The address of a block returned by malloc or realloc in GNU systems is always a
#   multiple of eight (or sixteen on 64-bit systems)." Measured 16 on both.
KEEL_ALLOC_GUARANTEE_linux-glibc-x86_64  := 16
KEEL_ALLOC_GUARANTEE_linux-glibc-aarch64 := 16
# linux-glibc-i386: glibc malloc on i386 Linux. 8, documented (same sentence). Pinned to 8: the
#   compilers disagree on alignof(max_align_t) there (gcc 16, clang 8), and glibc's 16 on i386
#   (2.26+, source: sysdeps/i386/malloc-alignment.h) is not documented. Keel's allocated types need
#   at most 4 on i386. Provisional until target qualification confirms it.
KEEL_ALLOC_GUARANTEE_linux-glibc-i386 := 8
KEEL_ALLOC_PIN_linux-glibc-i386       := 8
# linux-musl-x86_64, linux-musl-aarch64, linux-musl-i386: musl's malloc (mallocng, musl 1.2.1+).
#   16, source: src/malloc/mallocng/meta.h `#define UNIT 16`; a slot starts UNIT bytes into its
#   group and every stride is a multiple of UNIT (get_stride, enframe), and get_meta asserts a slot
#   pointer is 16-aligned. (The older oldmalloc used SIZE_ALIGN 4 * sizeof(size_t), also >= 16.)
#   musl defines no identifying macro, so platform.c reports "linux-nonglibc-<arch>" for a Linux
#   libc that is not glibc, bionic or uClibc, and this file maps it to linux-musl-<arch> when the
#   compiler's target triple (`$(CC) -dumpmachine`, e.g. x86_64-alpine-linux-musl) names musl. A
#   musl toolchain whose triple does not say so (a musl-gcc wrapper over a glibc compiler) stays
#   unrecognised and must state its value. Measured on Alpine x86-64 (docker node:20-alpine).
KEEL_ALLOC_GUARANTEE_linux-musl-x86_64  := 16
KEEL_ALLOC_GUARANTEE_linux-musl-aarch64 := 16
KEEL_ALLOC_GUARANTEE_linux-musl-i386    := 16
# darwin-libsystem: the macOS system malloc (libSystem). 16, documented. malloc(3): "The allocated
#   memory is aligned such that it can be used for any data type, including AltiVec- and SSE-related
#   types." (16-byte types). Measured 16 (arm64).
KEEL_ALLOC_GUARANTEE_darwin-libsystem := 16
# freebsd-libc: FreeBSD's malloc, jemalloc. 8, documented: malloc(3), IMPLEMENTATION NOTES
#   ("Allocation requests that are no more than half the quantum (8 or 16, depending on
#   architecture) are rounded up to the nearest power of two that is at least sizeof(double)"; "All
#   other object size classes are multiples of the quantum"), with objects laid out at multiples of
#   their class size in page-aligned extents: a small block can be only 8-aligned. Pinned to 8 (the
#   compiler's alignof(max_align_t) is 16 on amd64/arm64). Runtime not qualified.
KEEL_ALLOC_GUARANTEE_freebsd-libc := 8
KEEL_ALLOC_PIN_freebsd-libc       := 8
# netbsd-libc: NetBSD's malloc, jemalloc. 8, documented: jemalloc(3) on NetBSD-current (jemalloc
#   5.4), the same size-class text as FreeBSD's. Older NetBSD releases are not verified. Pinned to
#   8. Runtime not qualified.
KEEL_ALLOC_GUARANTEE_netbsd-libc := 8
KEEL_ALLOC_PIN_netbsd-libc       := 8
# openbsd-libc: OpenBSD's malloc. 16, source: lib/libc/stdlib/malloc.c, MALLOC_MINSHIFT 4 and
#   MALLOC_MINSIZE (1UL << MALLOC_MINSHIFT); a chunk is placed at a multiple of its bucket size (a
#   multiple of MALLOC_MINSIZE), and a large allocation moved toward the end of its page is rounded
#   down with ~(MALLOC_MINSIZE - 1). Runtime not qualified.
KEEL_ALLOC_GUARANTEE_openbsd-libc := 16
# android-bionic: Android's malloc: scudo since Android 11, jemalloc before it. 8. Source: scudo
#   standalone/platform.h, SCUDO_MIN_ALIGNMENT_LOG FIRST_32_SECOND_64(3, 4) (16 on 64-bit, 8 on
#   32-bit); jemalloc as for FreeBSD (8 for its smallest classes). Which allocator runs depends on the
#   Android release, not the build, so the row takes the weaker. Pinned to 8. Runtime not qualified.
KEEL_ALLOC_GUARANTEE_android-bionic := 8
KEEL_ALLOC_PIN_android-bionic       := 8
# windows-mscrt-*: the Microsoft C runtime's malloc (msvcrt or UCRT; MinGW-w64 and clang link one of
#   them, MSVC links UCRT). Documented, Microsoft Learn, malloc: "In Visual C++, the fundamental
#   alignment is the alignment that's required for a double, or 8 bytes. In code that targets 64-bit
#   platforms, it's 16 bytes."
#   windows-mscrt-i386 (MinGW-w64): pinned to 8. MinGW-w64 gcc's alignof(max_align_t) is 8 or 16
#   depending on include order there, and the CRT guarantees 8. Provisional until target
#   qualification confirms it (a run on Windows x86).
#   *-msvc: MSVC's C mode has no max_align_t; pinned to MSVC's fundamental alignment (that of
#   double, 8; its C++ std::max_align_t is double).
KEEL_ALLOC_GUARANTEE_windows-mscrt-x86_64        := 16
KEEL_ALLOC_GUARANTEE_windows-mscrt-i386          := 8
KEEL_ALLOC_PIN_windows-mscrt-i386                := 8
KEEL_ALLOC_GUARANTEE_windows-mscrt-x86_64-msvc   := 16
KEEL_ALLOC_GUARANTEE_windows-mscrt-aarch64-msvc  := 16
KEEL_ALLOC_GUARANTEE_windows-mscrt-i386-msvc     := 8
KEEL_ALLOC_PIN_windows-mscrt-x86_64-msvc         := 8
KEEL_ALLOC_PIN_windows-mscrt-aarch64-msvc        := 8
KEEL_ALLOC_PIN_windows-mscrt-i386-msvc           := 8
# cosmopolitan-dlmalloc: Cosmopolitan libc's malloc, dlmalloc with MALLOC_ALIGNMENT
#   2 * sizeof(void *) (third_party/dlmalloc/platform.inc), 16 on its 64-bit targets. Source;
#   measured 16 (aarch64 slice).
KEEL_ALLOC_GUARANTEE_cosmopolitan-dlmalloc := 16

# ── Freestanding targets ───────────────────────────────────────────────────────────────────────────
# x86_64-/aarch64-unknown-windows are UEFI (PE/COFF). UEFI pool memory (AllocatePool, the allocator
# of integrations/platform/uefi) is 8-byte aligned. Source: EDK2 MdeModulePkg/Core/Dxe/Mem/Pool.c
# returns POOL_HEAD.Data, 24 bytes into a head whose size is rounded with ALIGN_VARIABLE
# (sizeof(UINTN) = 8 on 64-bit CPUs, MdePkg/Include/Base.h). The UEFI specification's statement of
# AllocatePool alignment could not be checked here and is not relied on.
# `native` is every in-tree freestanding build on the build host (the header gate, the host mock
# harnesses and the non-clang archive fallback). They model the freestanding allocator contract, not
# the host's: 8, and the host harnesses' allocators hand out blocks that are 8- but not 16-aligned.
KEEL_FS_ALLOC_TARGETS := x86_64-unknown-windows aarch64-unknown-windows native
KEEL_FS_ALLOC_ALIGNMENT_x86_64-unknown-windows  := 8
KEEL_FS_ALLOC_ALIGNMENT_aarch64-unknown-windows := 8
KEEL_FS_ALLOC_ALIGNMENT_native                  := 8

# $(call keel_fs_alloc_alignment,<target>): the stated value, or a build error.
keel_fs_alloc_alignment = $(or $(KEEL_FS_ALLOC_ALIGNMENT_$(1)),$(error freestanding target '$(1)' states no KL_ALLOC_ALIGNMENT: add KEEL_FS_ALLOC_ALIGNMENT_$(1) to mk/alloc_alignment.mk))
# $(call keel_fs_alloc_flags,<target>): the generated include directory (ahead of include/) and the
# define, for a freestanding compile of <target>.
keel_fs_alloc_flags = $(call keel_fs_alloc_gen,$(call keel_fs_alloc_alignment,$(1)))-I$(call keel_fs_alloc_incdir,$(call keel_fs_alloc_alignment,$(1))) -DKL_ALLOC_ALIGNMENT=$(call keel_fs_alloc_alignment,$(1))
# Every value the freestanding table uses, generated (expands to nothing).
KEEL_FS_ALLOC_GEN_ALL = $(foreach t,$(KEEL_FS_ALLOC_TARGETS),$(call keel_fs_alloc_gen,$(KEEL_FS_ALLOC_ALIGNMENT_$(t))))
# Shell fragment for recipes looping over targets in $$tgt: sets FSALIGN or fails the recipe.
KEEL_FS_ALIGN_SH = $(KEEL_FS_ALLOC_GEN_ALL)case "$$tgt" in $(foreach t,$(KEEL_FS_ALLOC_TARGETS),$(t)$(keel_rparen) FSALIGN=$(KEEL_FS_ALLOC_ALIGNMENT_$(t));;) __native__$(keel_rparen) FSALIGN=$(KEEL_FS_ALLOC_ALIGNMENT_native);; *$(keel_rparen) FSALIGN=;; esac; [ -n "$$FSALIGN" ] || { echo "freestanding target $$tgt states no KL_ALLOC_ALIGNMENT (mk/alloc_alignment.mk)" >&2; exit 1; };

# ── Hosted: platform, probe, check (lazy: evaluated once, and only when a recipe needs it) ──────────
ifeq ($(TOOLCHAIN),msvc)
  KEEL_ALLOC_PP    = $(CC) /nologo /EP $(KEEL_EXTRA_CFLAGS) -I$(KEEL_ALLOC_ROOT)include
  KEEL_ALLOC_PROBE = $(CC) /nologo $(CC_STD) /Zs $(KEEL_EXTRA_CFLAGS)
else
  KEEL_ALLOC_PP    = $(CC) -E -P $(KEEL_EXTRA_CFLAGS) -I$(KEEL_ALLOC_ROOT)include
  # -c rather than -fsyntax-only: cosmocc's fat wrapper does not support the latter. The object is
  # scratch (build/.alloc_probe.o) and is never linked.
  KEEL_ALLOC_PROBE = mkdir -p $(KEEL_ALLOC_ROOT)build && $(CC) $(CC_STD) -c -o $(KEEL_ALLOC_ROOT)build/.alloc_probe.o $(KEEL_EXTRA_CFLAGS)
endif

KEEL_ALLOC_PP_PLATFORM = $(or $(shell $(KEEL_ALLOC_PP) $(KEEL_ALLOC_ROOT)tools/alloc_align/platform.c 2>/dev/null | sed -n 's/^[[:space:]]*KEEL_ALLOC_PLATFORM="\([^"]*\)".*/\1/p' | head -n 1),unknown)
# linux-nonglibc-<arch> is musl when the compiler's target triple says so (musl has no macro).
keel_alloc_musl = $(if $(findstring musl,$(shell $(CC) $(KEEL_EXTRA_CFLAGS) -dumpmachine 2>/dev/null)),linux-musl-$(1),linux-nonglibc-$(1))
keel_alloc_resolve = $(if $(filter linux-nonglibc-%,$(1)),$(call keel_alloc_musl,$(patsubst linux-nonglibc-%,%,$(1))),$(1))
KEEL_ALLOC_PLATFORM = $(eval KEEL_ALLOC_PLATFORM := $(call keel_alloc_resolve,$(KEEL_ALLOC_PP_PLATFORM)))$(KEEL_ALLOC_PLATFORM)

# Each candidate is tried with a keel/alloc_config.h configured to it (build/.alloc_probe/), ahead
# of include/, as every real compile is.
KEEL_ALLOC_PROBED = $(eval KEEL_ALLOC_PROBED := $(shell mkdir -p $(KEEL_ALLOC_ROOT)build/.alloc_probe/keel && \
    for n in 16 8 4 2 1 32 64 128 256 512 1024 2048 4096; do \
    sed "s|^/\* @KL_ALLOC_ALIGNMENT_CONFIGURED@ \*/$$|$(keel_hash)define KL_ALLOC_ALIGNMENT_CONFIGURED $$n|" \
        $(KEEL_ALLOC_ROOT)include/keel/alloc_config.h > $(KEEL_ALLOC_ROOT)build/.alloc_probe/keel/alloc_config.h && \
    $(KEEL_ALLOC_PROBE) -I$(KEEL_ALLOC_ROOT)build/.alloc_probe -I$(KEEL_ALLOC_ROOT)include -DKEEL_ALLOC_PROBE_N=$$n \
        $(KEEL_ALLOC_ROOT)tools/alloc_align/probe.c >/dev/null 2>&1 && { echo $$n; break; }; done))$(KEEL_ALLOC_PROBED)

# The documented guarantee of a known environment; KEEL_ALLOC_GUARANTEE only for an unknown one.
KEEL_ALLOC_GUARANTEE_TABLE = $(KEEL_ALLOC_GUARANTEE_$(KEEL_ALLOC_PLATFORM))
KEEL_ALLOC_GUARANTEE_EFF = $(or $(KEEL_ALLOC_GUARANTEE_TABLE),$(KEEL_ALLOC_GUARANTEE))
KEEL_ALLOC_ORIGIN = $(if $(KEEL_ALLOC_ALIGNMENT),explicit,$(if $(KEEL_ALLOC_PIN_$(KEEL_ALLOC_PLATFORM)),pinned for $(KEEL_ALLOC_PLATFORM),probed alignof(max_align_t)))
KEEL_ALLOC_RAW = $(or $(KEEL_ALLOC_ALIGNMENT),$(KEEL_ALLOC_PIN_$(KEEL_ALLOC_PLATFORM)),$(KEEL_ALLOC_PROBED))

keel_alloc_fail = $(error KL_ALLOC_ALIGNMENT: $(1) [platform $(KEEL_ALLOC_PLATFORM), $(KEEL_ALLOC_ORIGIN)])
keel_alloc_check = $(strip \
  $(if $(KEEL_ALLOC_GUARANTEE_TABLE),\
    $(if $(and $(KEEL_ALLOC_GUARANTEE),$(filter-out $(KEEL_ALLOC_GUARANTEE_TABLE),$(KEEL_ALLOC_GUARANTEE))),\
      $(call keel_alloc_fail,KEEL_ALLOC_GUARANTEE=$(KEEL_ALLOC_GUARANTEE) contradicts the documented guarantee $(KEEL_ALLOC_GUARANTEE_TABLE) of this allocator (mk/alloc_alignment.mk); it applies only to environments not in the table)),\
    $(if $(and $(KEEL_ALLOC_ALIGNMENT),$(KEEL_ALLOC_GUARANTEE)),,\
      $(call keel_alloc_fail,this allocator environment is not in mk/alloc_alignment.mk; state its malloc alignment: make KEEL_ALLOC_GUARANTEE=<what your C library documents> KEEL_ALLOC_ALIGNMENT=<n no greater than that>))) \
  $(if $(KEEL_ALLOC_RAW),,$(call keel_alloc_fail,no value: the probe failed; set KEEL_ALLOC_ALIGNMENT=<n>)) \
  $(if $(shell v=$(KEEL_ALLOC_RAW); g=$(KEEL_ALLOC_GUARANTEE_EFF); [ "$$v" -gt 0 ] 2>/dev/null && [ $$((v & (v - 1))) -eq 0 ] && [ "$$v" -le "$$g" ] && echo ok),,\
    $(call keel_alloc_fail,$(KEEL_ALLOC_RAW) is not a power of two no greater than the allocator guarantee $(KEEL_ALLOC_GUARANTEE_EFF))) \
  $(KEEL_ALLOC_RAW))

# ── The generated, configured keel/alloc_config.h ─────────────────────────────────────────────────
# build/alloc_config/<n>/keel/alloc_config.h: the source copy with the value filled in, exactly as
# `make install` installs it. Every in-tree compile puts that directory on the include path AHEAD of
# include/, so the value is checked inside the header (KL_ALLOC_ALIGNMENT_CONFIGURED) and not only
# passed on the command line. Rewritten only when its content changes.
# The hosted build's configured directories live under KEEL_ALLOC_GEN_ROOT (one per value; the
# archive rule removes those of every other value, so a stale one cannot outlive a reconfiguration);
# a build that keeps its own archive elsewhere (the UEFI host harnesses) gives its own root.
# Freestanding targets use build/alloc_config_fs/<n>, which no hosted archive build touches.
#
# The root is internal. Only the make command line may set it (the UEFI harnesses do, for their own
# build directory), never the environment, and it must be a relative path under build/ without ".."
# (the archive rule deletes inside it). Anything else stops the build before any recipe runs.
ifeq ($(origin KEEL_ALLOC_GEN_ROOT),command line)
  keel_alloc_root_ok := $(shell r='$(KEEL_ALLOC_GEN_ROOT)'; case "$$r" in \
      build/?*$(keel_rparen) case "$$r" in *..*|*//*|*/|*[!A-Za-z0-9_./-]*$(keel_rparen) ;; *$(keel_rparen) echo ok ;; esac ;; esac)
  ifneq ($(keel_alloc_root_ok),ok)
    $(error KEEL_ALLOC_GEN_ROOT='$(KEEL_ALLOC_GEN_ROOT)' refused: it must be a relative path under build/, without "..")
  endif
  override KEEL_ALLOC_GEN_ROOT := $(KEEL_ALLOC_ROOT)$(KEEL_ALLOC_GEN_ROOT)
else
  KEEL_ALLOC_GEN_ROOT := $(KEEL_ALLOC_ROOT)build/alloc_config
endif
keel_alloc_incdir = $(KEEL_ALLOC_GEN_ROOT)/$(1)
keel_fs_alloc_incdir = $(KEEL_ALLOC_ROOT)build/alloc_config_fs/$(1)
keel_hash := \#
keel_alloc_gen = $(call keel_alloc_gen_in,$(call keel_alloc_incdir,$(1)),$(1))
keel_fs_alloc_gen = $(call keel_alloc_gen_in,$(call keel_fs_alloc_incdir,$(1)),$(1))
# $(call keel_alloc_gen_in,<dir>,<n>): write <dir>/keel/alloc_config.h configured to <n>.
keel_alloc_gen_in = $(shell d='$(1)/keel'; mkdir -p "$$d" && \
    sed 's|^/\* @KL_ALLOC_ALIGNMENT_CONFIGURED@ \*/$$|$(keel_hash)define KL_ALLOC_ALIGNMENT_CONFIGURED $(2)|' \
        '$(KEEL_ALLOC_ROOT)include/keel/alloc_config.h' > "$$d/alloc_config.h.tmp" && \
    { cmp -s "$$d/alloc_config.h.tmp" "$$d/alloc_config.h" && rm -f "$$d/alloc_config.h.tmp" || mv "$$d/alloc_config.h.tmp" "$$d/alloc_config.h"; })

# The authoritative value of this build; the generated include directory (made when the value is
# first needed); and the define every compile gets.
KEEL_ALLOC_VALUE = $(eval KEEL_ALLOC_VALUE := $(keel_alloc_check))$(call keel_alloc_gen,$(KEEL_ALLOC_VALUE))$(KEEL_ALLOC_VALUE)
KEEL_ALLOC_INCDIR = $(call keel_alloc_incdir,$(KEEL_ALLOC_VALUE))
KEEL_ALLOC_INCFLAG = -I$(KEEL_ALLOC_INCDIR)
KEEL_ALLOC_CFLAG = -DKL_ALLOC_ALIGNMENT=$(KEEL_ALLOC_VALUE)
