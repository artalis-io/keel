/*
 * tools/alloc_align/crust_probe.c: exposes an INSTALLED Keel's allocation alignment to a separate,
 * target-configured verifier (e.g. CRust) without running anything on the target.
 *
 * Compile it with the same compiler, target and flags as the consumer, against the installed headers
 * (`pkg-config --cflags keel`). Two modes, no run-time code in either:
 *   check:   -DKL_CRUST_EXPECT_ALIGN=<n> makes the compile itself the proof that the library's
 *            KL_ALLOC_ALIGNMENT is <n> (a mismatch is a compile error).
 *   extract: the object defines kl_crust_alloc_alignment, a read-only 64-bit unsigned integer whose
 *            value is KL_ALLOC_ALIGNMENT; read it from the object file (e.g. llvm-objdump -s, or the
 *            symbol's section contents) in the object's byte order.
 * The contract the value carries is documented in <keel/allocator.h>: every successful malloc and
 * realloc of a compliant KlAllocator returns storage aligned to KL_ALLOC_ALIGNMENT; a failed
 * positive-size realloc leaves the original allocation intact; every type Keel allocates needs no more.
 */
#include <keel/allocator.h>

#ifdef KL_CRUST_EXPECT_ALIGN
_Static_assert(KL_ALLOC_ALIGNMENT == KL_CRUST_EXPECT_ALIGN,
               "the installed Keel's KL_ALLOC_ALIGNMENT differs from the expected value");
#endif

extern const unsigned long long kl_crust_alloc_alignment;
const unsigned long long kl_crust_alloc_alignment = (unsigned long long)(KL_ALLOC_ALIGNMENT);
