#ifndef KEEL_ALLOCATOR_H
#define KEEL_ALLOCATOR_H

#include <stddef.h>
#include <keel/alloc_config.h>

/* ── Allocation alignment ──────────────────────────────────────────────────────────────────────────
 *
 * KL_ALLOC_ALIGNMENT is the alignment, in bytes, of every block a KlAllocator returns to Keel. It
 * is an alignment the configured allocator environment guarantees: the build's value never exceeds
 * the documented guarantee of that environment's allocator, and may be lower (8 on macOS arm64 and
 * with MSVC, for example). It is a guaranteed minimum, not the largest alignment the CPU or the
 * compiler supports: an object that needs more cannot be placed in a block from a KlAllocator as it
 * is.
 *
 * Obligations of every allocator (the default one and every custom one). Keel does not check them
 * at run time:
 *   - A successful malloc(ctx, size) returns a pointer aligned to KL_ALLOC_ALIGNMENT.
 *   - realloc(ctx, ptr, old_size, new_size), for a live block ptr this allocator returned (from
 *     malloc or realloc) at old_size bytes, and a new_size greater than zero:
 *       Success: it returns a pointer to a block of at least new_size usable bytes, aligned to
 *       KL_ALLOC_ALIGNMENT, whether the block moved or not, grew or shrank. The first
 *       min(old_size, new_size) bytes hold what the original held there; bytes past old_size are
 *       indeterminate. The block belongs to the same allocator and is owned by the caller, who
 *       releases it through that allocator with size new_size. The original allocation has ended,
 *       even when the returned pointer equals ptr: the caller must not access, resize or free it,
 *       and no pointer into it kept from before the call stays valid.
 *       Failure: it returns NULL and leaves the original block allocated and unchanged (its
 *       contents, its size and its alignment), still owned by the caller, who releases it as
 *       before, with old_size.
 *   - realloc(ctx, NULL, 0, new_size), with a new_size greater than zero, requests a new block:
 *     its success and failure are those of malloc(ctx, new_size).
 *   - A new_size of 0 is not part of the contract: its outcome is unspecified, and no allocator is
 *     required to handle it (see kl_realloc).
 *   The same allocator means the same ops and the same ctx. A KlAllocator is copied by value, so a
 *   copy with the same ops and ctx is the same allocator: a block from one may be resized or
 *   released through the other.
 *   An allocator that keeps a bookkeeping header in front of each block must make the header a
 *   multiple of KL_ALLOC_ALIGNMENT and get the underlying block at that alignment or better.
 *   The ops check Keel applies where it accepts an allocator verifies that malloc, realloc and free
 *   are present, never what they return.
 *
 * What Keel establishes at compile time, at no run-time cost: KL_ALLOC_ALIGNMENT is a positive
 * power of two, and every type Keel places in memory from an allocator needs no more than
 * KL_ALLOC_ALIGNMENT (KL_STATIC_ASSERT_ALLOC_ALIGN at each allocating file). A build where that does
 * not hold does not compile.
 *
 * The value is fixed once per library build by the build configuration (mk/alloc_alignment.mk):
 * the value configured for the allocator environment (a C library on a target, or a freestanding
 * platform's allocator), or else the compiler's alignof(max_align_t), and never more than that
 * environment's allocator is documented to guarantee. Consumers never compute it: it reaches them in
 * a configured <keel/alloc_config.h>, either the installed one (`make install`; `pkg-config --cflags
 * keel` also passes -DKL_ALLOC_ALIGNMENT=<n>) or, for a translation unit compiled against this
 * source tree, the one the build generates in build/alloc_config/<n>/, which must come ahead of
 * include/ on the include path (`make alloc-alignment` prints it; every compile in Keel's own
 * Makefile does this). Re-read it after any reconfiguration: building the archive removes the
 * configured directories of every other value, so a stale one stops compiling rather than
 * silently disagreeing with the library.
 *
 * What this header enforces: compiled against include/ alone (the source copy of alloc_config.h
 * carries no value) it does not compile, with or without a -DKL_ALLOC_ALIGNMENT; with a configured
 * alloc_config.h, a KL_ALLOC_ALIGNMENT defined to anything other than the configured value does not
 * compile. What it cannot check: that the configured header comes from the same build as the
 * libkeel.a that is linked. Rebuild consumers whenever the library is rebuilt with another compiler,
 * target or ABI-affecting flags. */
#if !defined(KL_ALLOC_ALIGNMENT_CONFIGURED)
#  error "KL_ALLOC_ALIGNMENT is not configured: compile against an installed Keel (keel/alloc_config.h, pkg-config --cflags keel), or put the build's configured include directory (build/alloc_config/<n>, printed by make alloc-alignment) ahead of include/"
#elif !defined(KL_ALLOC_ALIGNMENT)
#  define KL_ALLOC_ALIGNMENT KL_ALLOC_ALIGNMENT_CONFIGURED
#elif (KL_ALLOC_ALIGNMENT) != (KL_ALLOC_ALIGNMENT_CONFIGURED)
#  error "KL_ALLOC_ALIGNMENT differs from the value this Keel library was built with (keel/alloc_config.h); remove the definition or rebuild Keel"
#endif
#if (KL_ALLOC_ALIGNMENT) <= 0 || ((KL_ALLOC_ALIGNMENT) & ((KL_ALLOC_ALIGNMENT) - 1)) != 0
#  error "KL_ALLOC_ALIGNMENT must be a positive power of two"
#endif

/**
 * @brief Fail the build unless @p type may live at the start of a block from a KlAllocator.
 *
 * A file-scope declaration that compiles to nothing. C11, or C++11 and later (in older C++ a use
 * of the macro is itself a compile error; including this header is not).
 */
#if defined(__cplusplus)
#  if __cplusplus >= 201103L || (defined(_MSVC_LANG) && _MSVC_LANG >= 201103L)
#    define KL_STATIC_ASSERT_ALLOC_ALIGN(type) \
         static_assert(alignof(type) <= (KL_ALLOC_ALIGNMENT), "alignof(" #type ") exceeds KL_ALLOC_ALIGNMENT")
#  else
#    define KL_STATIC_ASSERT_ALLOC_ALIGN(type) KL_STATIC_ASSERT_ALLOC_ALIGN_requires_Cxx11
#  endif
#else
#  define KL_STATIC_ASSERT_ALLOC_ALIGN(type) \
       _Static_assert(_Alignof(type) <= (KL_ALLOC_ALIGNMENT), "alignof(" #type ") exceeds KL_ALLOC_ALIGNMENT")
#endif
#ifdef __cplusplus
extern "C" {
#endif


/**
 * @brief Bring-your-own allocator vtable.
 *
 * All KEEL allocations go through this interface. Provide custom
 * implementations for arena/pool allocation, tracking, or sandboxing.
 *
 * Append-only vtable, copied by value (see docs/contracts/compatibility.md):
 * callers zero-initialize and recompile per major version. Required: malloc,
 * realloc, free (called by kl_malloc/kl_realloc/kl_free). Optional: ctx (NULL if
 * the implementation is stateless). New members are appended after ctx.
 */
typedef struct {
    void *(*malloc)(void *ctx, size_t size);                        /**< Allocate size bytes */
    void *(*realloc)(void *ctx, void *ptr, size_t old_size, size_t new_size); /**< Resize allocation (new_size > 0) */
    void  (*free)(void *ctx, void *ptr, size_t size);              /**< Free allocation */
    void *ctx;                                                     /**< User-provided context */
} KlAllocator;

/**
 * @brief Return the default stdlib-backed allocator.
 * @return Allocator wrapping malloc/realloc/free.
 */
KlAllocator kl_allocator_default(void);

/**
 * @brief Allocate memory through the given allocator.
 * @param a    Allocator to use.
 * @param size Bytes to allocate.
 * @return Pointer to allocated memory aligned to KL_ALLOC_ALIGNMENT, or NULL on failure.
 */
void *kl_malloc(KlAllocator *a, size_t size);

/**
 * @brief Reallocate memory through the given allocator.
 *
 * The allocator's realloc, under the contract in "Obligations of every allocator" above. On success
 * the original allocation has ended, even when the result equals @p ptr: the result holds the first
 * min(old_size, new_size) bytes of the original and is released with new_size. On failure the
 * original is unchanged and is released as before, with @p old_size.
 * @param a        Allocator to use: the one the block came from, or a copy with the same ops and
 *                 ctx.
 * @param ptr      A block from this allocator, of old_size bytes, or NULL to request a new block
 *                 (with old_size 0), whose success and failure are those of kl_malloc(a, new_size).
 * @param old_size The block's current size: the size it was allocated or last resized to; 0 when
 *                 @p ptr is NULL.
 * @param new_size Desired new size. Precondition: new_size > 0. Keel never resizes to zero, and a
 *                 zero size is not part of the allocator contract: no allocator is required to
 *                 handle it and its outcome is unspecified.
 * @return Pointer to a block of at least new_size bytes aligned to KL_ALLOC_ALIGNMENT, or NULL on
 *         failure. On failure the original allocation is left intact and still owned by the caller.
 */
void *kl_realloc(KlAllocator *a, void *ptr, size_t old_size, size_t new_size);

/**
 * @brief Free memory through the given allocator.
 * @param a    Allocator to use.
 * @param ptr  Pointer to free. NULL is a no-op: the allocator's free hook is never called with NULL,
 *             so a sized or tracking allocator never has to handle it.
 * @param size Size of the allocation being freed.
 */
void  kl_free(KlAllocator *a, void *ptr, size_t size);

#ifdef __cplusplus
}
#endif

#endif
