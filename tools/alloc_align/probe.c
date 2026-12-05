/*
 * tools/alloc_align/probe.c: the header-first probe mk/alloc_alignment.mk runs (compile only,
 * never linked or run) to learn the compiler's alignof(max_align_t) for the build's target and
 * flags. The candidate N is passed as KEEL_ALLOC_PROBE_N, with a keel/alloc_config.h configured to
 * N on the include path ahead of include/ (so <keel/allocator.h> accepts it); the TU compiles only
 * when N is that alignment.
 *
 * <keel/allocator.h> comes first, exactly as in a Keel translation unit: its first include is
 * <stddef.h>, which fixes the max_align_t definition on toolchains where that depends on include
 * order.
 */
#include <keel/allocator.h>

_Static_assert(_Alignof(max_align_t) == KEEL_ALLOC_PROBE_N, "not this candidate");
