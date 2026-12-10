#include "utest.h"
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <keel/allocator.h>
#include "allocator_contract.h"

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
    void *q = realloc(ptr, new_size);
    if (!q) return NULL;                         /* failed: the old block, and the count, stand */
    t->total_allocated -= old_size;
    t->total_allocated += new_size;
    return q;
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

/* The tracking double counts only what the C library did: a realloc it refuses leaves the block
 * allocated at its old size, so the count must not move. */
UTEST(allocator, tracking_double_counts_nothing_for_a_failed_realloc) {
    TrackCtx track = {0};
    KlAllocator a = { .malloc = track_malloc, .realloc = track_realloc, .free = track_free, .ctx = &track };
    unsigned char *p = kl_malloc(&a, 64);
    ASSERT_TRUE(p != NULL);
    void *f = kl_realloc(&a, p, 64, SIZE_MAX - 4095);   /* refused (see below) */
    if (f != NULL) {
        kl_free(&a, f, SIZE_MAX - 4095);
        ASSERT_TRUE(f == NULL);
    }
    EXPECT_EQ(track.total_allocated, (size_t)64);         /* was 64 - 64 + (SIZE_MAX - 4095) */
    kl_free(&a, p, 64);
    EXPECT_EQ(track.total_allocated, (size_t)0);
    EXPECT_EQ(track.allocs, track.frees);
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

/* ── The realloc contract (allocator.h, "Obligations of every allocator") ──────────────────────────
 *
 * tests/allocator_contract.h holds the checker; it runs here against the default allocator, alone
 * and under two wrappers over it: one that fails on demand, one that records every live block. */

static int kl_test_contract(KlAllocContractRun *run) {
    int n = kl_alloc_contract_check(run);
    if (n) printf("  allocator contract: %d of %d checks failed; first: %s\n", n, run->checks, run->first);
    return n;
}

UTEST(allocator_contract, default_allocator) {
    KlAllocator a = kl_allocator_default();
    KlAllocContractRun run = { .a = &a };
    ASSERT_EQ(kl_test_contract(&run), 0);
    ASSERT_GT(run.checks, 1000);
}

/* A wrapper that fails on demand over the default allocator: armed, its next malloc or realloc
 * returns NULL without reaching the default one; otherwise it forwards. */
typedef struct { KlAllocator under; int armed; int injected; } FailWrap;
static void *failw_malloc(void *ctx, size_t n) {
    FailWrap *w = ctx;
    if (w->armed) { w->armed = 0; w->injected++; return NULL; }
    return kl_malloc(&w->under, n);
}
static void *failw_realloc(void *ctx, void *p, size_t o, size_t n) {
    FailWrap *w = ctx;
    if (w->armed) { w->armed = 0; w->injected++; return NULL; }
    return kl_realloc(&w->under, p, o, n);
}
static void failw_free(void *ctx, void *p, size_t n) { FailWrap *w = ctx; kl_free(&w->under, p, n); }
static void failw_inject(void *arg, int armed) { ((FailWrap *)arg)->armed = armed; }

UTEST(allocator_contract, failed_realloc_keeps_the_original) {
    FailWrap w = { kl_allocator_default(), 0, 0 };
    KlAllocator a = { failw_malloc, failw_realloc, failw_free, &w };
    KlAllocContractRun run = { .a = &a, .inject_failure = failw_inject, .inject_arg = &w };
    ASSERT_EQ(kl_test_contract(&run), 0);
    ASSERT_EQ(w.injected, 7);                    /* six resizes and one realloc(NULL, 0, n) */
}

/* A wrapper that records each live block of the default allocator with its size and checks every
 * call against the record: realloc's ptr and old_size, and free's ptr and size. A call that does not
 * match is counted and NOT forwarded (the default allocator never sees a stale or missized block).
 * Addresses are compared as uintptr_t taken while the block is live, never by reading freed memory.
 *
 * TRACK_FORWARD hands realloc to the default allocator. TRACK_RETIRE resizes itself so that an old
 * pointer stays a valid object after a successful realloc: a shrink keeps the block in place (same
 * pointer, new size), a growth moves to a new block and parks the old one until the wrapper is torn
 * down. Only that mode can present an old pointer back without undefined behaviour. */
enum { TRACK_FORWARD, TRACK_RETIRE };
#define TRACK_LIVE 64
#define TRACK_RETIRED 64
typedef struct {
    KlAllocator under;
    int mode;
    uintptr_t addr[TRACK_LIVE];
    size_t size[TRACK_LIVE];
    void *retired[TRACK_RETIRED];
    size_t retired_size[TRACK_RETIRED];
    int nretired;
    int live, violations, bad_free, bad_realloc;
} SizeTrack;

static int track_find(SizeTrack *t, uintptr_t p) {
    for (int i = 0; i < TRACK_LIVE; i++) if (t->size[i] && t->addr[i] == p) return i;
    return -1;
}
static void track_add(SizeTrack *t, void *p, size_t n) {
    for (int i = 0; i < TRACK_LIVE; i++)
        if (!t->size[i]) { t->addr[i] = (uintptr_t)p; t->size[i] = n; t->live++; return; }
    t->violations++;                             /* more live blocks than the test ever holds */
}
static void track_drop(SizeTrack *t, int i) { t->size[i] = 0; t->addr[i] = 0; t->live--; }
static void track_retire(SizeTrack *t, void *p, size_t n) {
    if (t->nretired == TRACK_RETIRED) {          /* oldest out */
        kl_free(&t->under, t->retired[0], t->retired_size[0]);
        memmove(t->retired, t->retired + 1, sizeof t->retired[0] * (TRACK_RETIRED - 1));
        memmove(t->retired_size, t->retired_size + 1, sizeof t->retired_size[0] * (TRACK_RETIRED - 1));
        t->nretired--;
    }
    t->retired[t->nretired] = p;
    t->retired_size[t->nretired++] = n;
}
static void track_teardown(SizeTrack *t) {
    for (int i = 0; i < t->nretired; i++) kl_free(&t->under, t->retired[i], t->retired_size[i]);
    t->nretired = 0;
}

static void *trackw_malloc(void *ctx, size_t n) {
    SizeTrack *t = ctx;
    void *p = kl_malloc(&t->under, n);
    if (p) track_add(t, p, n);
    return p;
}
static void *trackw_realloc(void *ctx, void *p, size_t o, size_t n) {
    SizeTrack *t = ctx;
    if (!p) {
        if (o != 0) { t->violations++; t->bad_realloc++; }
        return trackw_malloc(ctx, n);
    }
    int i = track_find(t, (uintptr_t)p);
    if (i < 0 || t->size[i] != o) { t->violations++; t->bad_realloc++; return NULL; }
    if (t->mode == TRACK_FORWARD) {
        void *q = kl_realloc(&t->under, p, o, n);
        if (!q) return NULL;                     /* the record stays: the original is unchanged */
        track_drop(t, i);
        track_add(t, q, n);
        return q;
    }
    if (n <= o) { t->size[i] = n; return p; }    /* in place: the same pointer, a new allocation */
    void *q = kl_malloc(&t->under, n);
    if (!q) return NULL;
    memcpy(q, p, o);
    track_drop(t, i);
    track_retire(t, p, o);
    track_add(t, q, n);
    return q;
}
static void trackw_free(void *ctx, void *p, size_t n) {
    SizeTrack *t = ctx;
    int i = track_find(t, (uintptr_t)p);
    if (i < 0 || t->size[i] != n) { t->violations++; t->bad_free++; return; }
    track_drop(t, i);
    kl_free(&t->under, p, n);
}

/* The checker's own releases match the contract: every free after a realloc names new_size, every
 * realloc names the block's current size, and nothing is left live. */
UTEST(allocator_contract, release_after_realloc_uses_new_size) {
    for (int mode = TRACK_FORWARD; mode <= TRACK_RETIRE; mode++) {
        SizeTrack t;
        memset(&t, 0, sizeof t);
        t.under = kl_allocator_default();
        t.mode = mode;
        KlAllocator a = { trackw_malloc, trackw_realloc, trackw_free, &t };
        KlAllocContractRun run = { .a = &a };
        EXPECT_EQ(kl_test_contract(&run), 0);
        EXPECT_EQ(t.violations, 0);
        EXPECT_EQ(t.live, 0);
        track_teardown(&t);
    }
}

/* The tracker flags what the contract forbids after a successful realloc: releasing the old pointer
 * when the block moved, and releasing with old_size when it stayed in place (the original allocation
 * has ended either way). Neither reaches the default allocator; the correct release then succeeds. */
UTEST(allocator_contract, tracker_flags_a_release_of_the_ended_original) {
    SizeTrack t;
    memset(&t, 0, sizeof t);
    t.under = kl_allocator_default();
    t.mode = TRACK_RETIRE;
    KlAllocator a = { trackw_malloc, trackw_realloc, trackw_free, &t };

    unsigned char *p = kl_malloc(&a, 64);        /* moved: growth */
    ASSERT_TRUE(p != NULL);
    memset(p, 0x11, 64);
    unsigned char *q = kl_realloc(&a, p, 64, 256);
    ASSERT_TRUE(q != NULL);
    ASSERT_TRUE(q != p);
    for (int i = 0; i < 64; i++) EXPECT_EQ(q[i], 0x11);
    kl_free(&a, p, 64);                          /* the old pointer: flagged */
    EXPECT_EQ(t.bad_free, 1);
    kl_free(&a, q, 64);                          /* the new pointer with old_size: flagged */
    EXPECT_EQ(t.bad_free, 2);
    EXPECT_TRUE(kl_realloc(&a, p, 64, 512) == NULL); /* resizing the old pointer: flagged */
    EXPECT_EQ(t.bad_realloc, 1);
    kl_free(&a, q, 256);                         /* the contract's release */
    EXPECT_EQ(t.bad_free, 2);

    unsigned char *r = kl_malloc(&a, 256);       /* in place: shrink to the same pointer */
    ASSERT_TRUE(r != NULL);
    unsigned char *s = kl_realloc(&a, r, 256, 32);
    ASSERT_TRUE(s == r);
    kl_free(&a, r, 256);                         /* the ended original's size: flagged */
    EXPECT_EQ(t.bad_free, 3);
    kl_free(&a, s, 32);
    EXPECT_EQ(t.bad_free, 3);

    EXPECT_EQ(t.violations, 4);
    EXPECT_EQ(t.live, 0);
    track_teardown(&t);
}

/* The checker is not vacuous: allocators that break one clause each are caught. Each is a wrapper
 * over the default allocator, kept small (max_size 4096). */
typedef struct { KlAllocator under; int flaw; int armed; } Flawed;
enum { FLAW_LOSES_LAST_BYTE, FLAW_NULL_PTR_FAILS, FLAW_IGNORES_FAILURE };
static void *flawed_malloc(void *ctx, size_t n) {
    Flawed *f = ctx;
    if (f->armed && f->flaw != FLAW_IGNORES_FAILURE) { f->armed = 0; return NULL; }
    return kl_malloc(&f->under, n);
}
static void *flawed_realloc(void *ctx, void *p, size_t o, size_t n) {
    Flawed *f = ctx;
    if (f->armed && f->flaw != FLAW_IGNORES_FAILURE) { f->armed = 0; return NULL; }
    if (!p) return f->flaw == FLAW_NULL_PTR_FAILS ? NULL : kl_malloc(&f->under, n);
    if (f->flaw != FLAW_LOSES_LAST_BYTE) return kl_realloc(&f->under, p, o, n);
    unsigned char *q = kl_malloc(&f->under, n);  /* copies all but the last kept byte */
    if (!q) return NULL;
    size_t keep = o < n ? o : n;
    memcpy(q, p, keep - 1);
    q[keep - 1] = (unsigned char)~((unsigned char *)p)[keep - 1];
    kl_free(&f->under, p, o);
    return q;
}
static void flawed_free(void *ctx, void *p, size_t n) { Flawed *f = ctx; kl_free(&f->under, p, n); }
static void flawed_inject(void *arg, int armed) { ((Flawed *)arg)->armed = armed; }

UTEST(allocator_contract, checker_catches_deficient_allocators) {
    for (int flaw = FLAW_LOSES_LAST_BYTE; flaw <= FLAW_IGNORES_FAILURE; flaw++) {
        Flawed f = { kl_allocator_default(), flaw, 0 };
        KlAllocator a = { flawed_malloc, flawed_realloc, flawed_free, &f };
        KlAllocContractRun run = { .a = &a, .inject_failure = flawed_inject, .inject_arg = &f, .max_size = 4096 };
        EXPECT_GT(kl_alloc_contract_check(&run), 0);
        EXPECT_TRUE(run.first[0] != '\0');
    }
}

UTEST_MAIN();
