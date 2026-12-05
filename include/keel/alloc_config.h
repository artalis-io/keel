#ifndef KEEL_ALLOC_CONFIG_H
#define KEEL_ALLOC_CONFIG_H

/*
 * keel/alloc_config.h: the allocation alignment this Keel library was built with.
 *
 * In the source tree this file carries no value, and <keel/allocator.h> refuses to compile against
 * it. The build generates a configured copy, in which the marker line below is replaced by
 *
 *     #define KL_ALLOC_ALIGNMENT_CONFIGURED <n>
 *
 * in build/alloc_config/<n>/keel/ (every compile in Keel's Makefile puts that directory ahead of
 * include/; `make alloc-alignment` prints it), and `make install` installs the same configured copy,
 * so a consumer gets the library's value without computing it. See <keel/allocator.h>.
 * Macros only; safe for C, C++ and freestanding consumers.
 */

/* @KL_ALLOC_ALIGNMENT_CONFIGURED@ */

#endif /* KEEL_ALLOC_CONFIG_H */
