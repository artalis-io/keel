/*
 * tools/alloc_align/platform.c: names the allocator environment (C library + target) whose malloc
 * guarantee applies, for mk/alloc_alignment.mk. Preprocessed only (never compiled), with the same
 * compiler and ABI flags as the library, so -m32 and cross targets are seen as the compiler sees
 * them.
 *
 * It selects a row of the table in mk/alloc_alignment.mk (which documented malloc guarantee
 * applies); it never supplies the alignment value itself. A row is a C library on a target, because
 * the guarantee belongs to the allocator implementation, not to a word size. <limits.h> is included
 * so a C library that identifies itself through its headers (glibc: __GLIBC__; MinGW-w64:
 * __MSVCRT__ or _UCRT; bionic: __BIONIC__; uClibc: __UCLIBC__) can be told apart. Bionic and
 * uClibc are tested before glibc: uClibc-ng's <features.h> also defines __GLIBC__ (as 2), and its
 * malloc guarantees less than glibc's (MALLOC_ALIGNMENT = max(__alignof__(double), sizeof(size_t))). musl defines no
 * macro: a Linux libc that is none of those is reported as "linux-nonglibc-<arch>", and
 * mk/alloc_alignment.mk names it musl only if the compiler's target triple says so. A name with no
 * row in the table (uClibc, a non-glibc non-musl Linux libc, "unknown") makes the build require an
 * explicit value and guarantee. Names are string literals so that a predefined macro
 * (`linux` in GNU modes) cannot rewrite them. Anything not recognised is "unknown", which the build
 * refuses unless it is given an explicit value and guarantee.
 */
/* KEEL_ALLOC_PLATFORM_NO_LIBC_HEADER: for tools/check_alloc_align.sh, which preprocesses this file
 * with -undef and hand-set macros to check the classification of C libraries it cannot build for. */
#ifndef KEEL_ALLOC_PLATFORM_NO_LIBC_HEADER
#include <limits.h>
#endif

#if defined(__COSMOPOLITAN__)
KEEL_ALLOC_PLATFORM="cosmopolitan-dlmalloc"
#elif defined(_MSC_VER) && !defined(__clang__) && defined(_M_X64)
KEEL_ALLOC_PLATFORM="windows-mscrt-x86_64-msvc"
#elif defined(_MSC_VER) && !defined(__clang__) && defined(_M_ARM64)
KEEL_ALLOC_PLATFORM="windows-mscrt-aarch64-msvc"
#elif defined(_MSC_VER) && !defined(__clang__) && defined(_M_IX86)
KEEL_ALLOC_PLATFORM="windows-mscrt-i386-msvc"
#elif defined(_WIN32) && (defined(__MSVCRT__) || defined(_UCRT)) && defined(__x86_64__)
KEEL_ALLOC_PLATFORM="windows-mscrt-x86_64"
#elif defined(_WIN32) && (defined(__MSVCRT__) || defined(_UCRT)) && defined(__i386__)
KEEL_ALLOC_PLATFORM="windows-mscrt-i386"
#elif defined(__APPLE__) && defined(__MACH__) && (defined(__aarch64__) || defined(__x86_64__))
KEEL_ALLOC_PLATFORM="darwin-libsystem"
#elif defined(__BIONIC__) || defined(__ANDROID__)
KEEL_ALLOC_PLATFORM="android-bionic"
#elif defined(__linux__) && defined(__UCLIBC__)
KEEL_ALLOC_PLATFORM="linux-uclibc"
#elif defined(__linux__) && defined(__GLIBC__) && !defined(__UCLIBC__) && defined(__x86_64__) && defined(__LP64__)
KEEL_ALLOC_PLATFORM="linux-glibc-x86_64"
#elif defined(__linux__) && defined(__GLIBC__) && !defined(__UCLIBC__) && defined(__aarch64__)
KEEL_ALLOC_PLATFORM="linux-glibc-aarch64"
#elif defined(__linux__) && defined(__GLIBC__) && !defined(__UCLIBC__) && defined(__i386__)
KEEL_ALLOC_PLATFORM="linux-glibc-i386"
#elif defined(__linux__) && !defined(__GLIBC__) && defined(__x86_64__) && defined(__LP64__)
KEEL_ALLOC_PLATFORM="linux-nonglibc-x86_64"
#elif defined(__linux__) && !defined(__GLIBC__) && defined(__aarch64__)
KEEL_ALLOC_PLATFORM="linux-nonglibc-aarch64"
#elif defined(__linux__) && !defined(__GLIBC__) && defined(__i386__)
KEEL_ALLOC_PLATFORM="linux-nonglibc-i386"
#elif defined(__FreeBSD__)
KEEL_ALLOC_PLATFORM="freebsd-libc"
#elif defined(__OpenBSD__)
KEEL_ALLOC_PLATFORM="openbsd-libc"
#elif defined(__NetBSD__)
KEEL_ALLOC_PLATFORM="netbsd-libc"
#else
KEEL_ALLOC_PLATFORM="unknown"
#endif
