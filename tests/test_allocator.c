#include "utest.h"
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <keel/allocator.h>

UTEST(allocator, default_malloc_free) {
    KlAllocator a = kl_allocator_default();
    void *p = kl_malloc(&a, 128);
    ASSERT_TRUE(p != NULL);
    kl_free(&a, p, 128);
}

UTEST(allocator, default_realloc) {
    KlAllocator a = kl_allocator_default();
    void *p = kl_malloc(&a, 64);
    ASSERT_TRUE(p != NULL);
    void *p2 = kl_realloc(&a, p, 64, 256);
    ASSERT_TRUE(p2 != NULL);
    kl_free(&a, p2, 256);
}

/* Tracking allocator for leak detection */
typedef struct {
    int allocs;
    int frees;
    size_t total_allocated;
} TrackCtx;

static void *track_malloc(void *ctx, size_t size) {
    TrackCtx *t = ctx;
    t->allocs++;
    t->total_allocated += size;
    return malloc(size);
}

static void *track_realloc(void *ctx, void *ptr, size_t old_size, size_t new_size) {
    TrackCtx *t = ctx;
    t->total_allocated -= old_size;
    t->total_allocated += new_size;
    return realloc(ptr, new_size);
}

static void track_free(void *ctx, void *ptr, size_t size) {
    TrackCtx *t = ctx;
    t->frees++;
    t->total_allocated -= size;
    free(ptr);
}

UTEST(allocator, custom_tracking) {
    TrackCtx track = {0};
    KlAllocator a = {
        .malloc = track_malloc,
        .realloc = track_realloc,
        .free = track_free,
        .ctx = &track,
    };

    void *p1 = kl_malloc(&a, 100);
    void *p2 = kl_malloc(&a, 200);
    ASSERT_EQ(track.allocs, 2);
    ASSERT_EQ(track.total_allocated, (size_t)300);

    kl_free(&a, p1, 100);
    kl_free(&a, p2, 200);
    ASSERT_EQ(track.frees, 2);
    ASSERT_EQ(track.total_allocated, (size_t)0);
}

UTEST(allocator, realloc_tracking) {
    TrackCtx track = {0};
    KlAllocator a = {
        .malloc = track_malloc,
        .realloc = track_realloc,
        .free = track_free,
        .ctx = &track,
    };

    void *p = kl_malloc(&a, 64);
    ASSERT_EQ(track.total_allocated, (size_t)64);

    p = kl_realloc(&a, p, 64, 256);
    ASSERT_EQ(track.total_allocated, (size_t)256);

    kl_free(&a, p, 256);
    ASSERT_EQ(track.total_allocated, (size_t)0);
}

/* kl_free of NULL is a no-op: a custom allocator's free never sees NULL. The contract does not ask a
 * free hook to accept NULL, and a tracking or arena allocator that subtracts `size` would corrupt its
 * accounting (several unwind paths free members that were never allocated). */
static int g_null_frees;
static void nullcount_free(void *ctx, void *ptr, size_t size) { (void)ctx; (void)size; if (!ptr) g_null_frees++; else free(ptr); }
static void *plain_malloc(void *ctx, size_t n) { (void)ctx; return malloc(n ? n : 1); }
static void *plain_realloc(void *ctx, void *p, size_t o, size_t n) { (void)ctx; (void)o; return realloc(p, n ? n : 1); }

UTEST(allocator, free_of_null_never_reaches_the_hook) {
    KlAllocator a = { plain_malloc, plain_realloc, nullcount_free, NULL };
    g_null_frees = 0;
    kl_free(&a, NULL, 64);
    ASSERT_EQ(g_null_frees, 0);                  /* was 1 */
}

/* ── KL_ALLOC_ALIGNMENT (allocator.h): what the default allocator must deliver ───────────────────── */

/* A size the C library must refuse, positive, used to make realloc fail. Under AddressSanitizer an
 * allocation that large is reported unless the allocator may return NULL; ask it to. */
#if defined(__SANITIZE_ADDRESS__)
#  define KL_TEST_ASAN 1
#elif defined(__has_feature)
#  if __has_feature(address_sanitizer)
#    define KL_TEST_ASAN 1
#  endif
#endif
#ifdef KL_TEST_ASAN
const char *__asan_default_options(void);
const char *__asan_default_options(void) { return "allocator_may_return_null=1"; }
#endif

static int kl_test_aligned(const void *p) {
    return ((uintptr_t)p % (uintptr_t)KL_ALLOC_ALIGNMENT) == 0;
}

UTEST(allocator, default_malloc_is_kl_alloc_aligned) {
    KlAllocator a = kl_allocator_default();
    for (size_t n = 1; n <= 65536; n = n * 3 / 2 + 1) {
        void *p = kl_malloc(&a, n);
        ASSERT_TRUE(p != NULL);
        EXPECT_TRUE(kl_test_aligned(p));
        kl_free(&a, p, n);
    }
}

UTEST(allocator, default_realloc_keeps_kl_alloc_alignment) {
    KlAllocator a = kl_allocator_default();
    for (size_t n = 1; n <= 65536; n = n * 3 / 2 + 1) {
        unsigned char *p = kl_malloc(&a, n);
        ASSERT_TRUE(p != NULL);
        memset(p, 0x3c, n);
        unsigned char *g = kl_realloc(&a, p, n, n * 2 + 7);          /* grow */
        ASSERT_TRUE(g != NULL);
        EXPECT_TRUE(kl_test_aligned(g));
        EXPECT_EQ(g[n - 1], 0x3c);
        unsigned char *s = kl_realloc(&a, g, n * 2 + 7, n / 2 + 1);  /* shrink */
        ASSERT_TRUE(s != NULL);
        EXPECT_TRUE(kl_test_aligned(s));
        EXPECT_EQ(s[0], 0x3c);
        kl_free(&a, s, n / 2 + 1);
    }
}

UTEST(allocator, failed_positive_realloc_leaves_original_intact) {
    KlAllocator a = kl_allocator_default();
    unsigned char *o = kl_malloc(&a, 64);
    ASSERT_TRUE(o != NULL);
    memset(o, 0xa5, 64);
    /* Positive, and beyond PTRDIFF_MAX, so no C library (and no sanitizer allocator, whose cap is
     * 3 GiB on 32-bit targets) can satisfy it. SIZE_MAX / 2 is not enough: on a 32-bit target it is
     * 2 GiB, which an ASan heap can map, and the realloc then frees the original. */
    void *f = kl_realloc(&a, o, 64, SIZE_MAX - 4095);
    if (f != NULL) {
        kl_free(&a, f, SIZE_MAX - 4095);    /* o is gone; never read it */
        ASSERT_TRUE(f == NULL);
    }
    for (int i = 0; i < 64; i++) EXPECT_EQ(o[i], 0xa5);
    EXPECT_TRUE(kl_test_aligned(o));
    kl_free(&a, o, 64);
}

UTEST_MAIN();
