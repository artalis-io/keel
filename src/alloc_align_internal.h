/*
 * alloc_align_internal.h: INTERNAL. Compile-time bound on the alignment of objects Keel places in
 * memory it obtains from a KlAllocator.
 *
 * Keel allocates its own objects (loop and connection state, parser and client objects, datagram
 * slots, header arrays, ...) through kl_malloc/kl_realloc and uses the returned block as storage
 * for those types. KL_ALLOC_ALIGN_BOUND_ is the alignment those types may require: 8, the alignment
 * of a block from UEFI Boot Services AllocatePool (EDK2 MdeModulePkg/Core/Dxe/Mem/Pool.c returns
 * POOL_HEAD.Data, 24 bytes past an 8-byte-granular head), the weakest allocator in the tree, and no
 * more than the default stdlib allocator returns on any supported target. The bound is a constant
 * rather than max_align_t because max_align_t varies with the compiler and, on some targets, with
 * include order, while the objects Keel allocates contain nothing wider than a pointer, a 64-bit
 * integer or a double.
 *
 * KL_ALLOC_ALIGN_ASSERT_(type) fails the build if `type` needs more. It generates no code. Not
 * installed; no ABI commitment.
 */
#ifndef KEEL_SRC_ALLOC_ALIGN_INTERNAL_H
#define KEEL_SRC_ALLOC_ALIGN_INTERNAL_H

#define KL_ALLOC_ALIGN_BOUND_ 8

#define KL_ALLOC_ALIGN_ASSERT_(type) \
    _Static_assert(_Alignof(type) <= KL_ALLOC_ALIGN_BOUND_, \
                   "alignof(" #type ") exceeds the KlAllocator alignment bound")

#endif /* KEEL_SRC_ALLOC_ALIGN_INTERNAL_H */
