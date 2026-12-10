/*
 * allocator_contract.h: a reusable checker for the KlAllocator contract ("Obligations of every
 * allocator" in <keel/allocator.h>), driven through kl_malloc / kl_realloc / kl_free.
 *
 * Header-only and framework-neutral, so a utest suite and a plain harness (the mock-EFI one) run the
 * same checks: kl_alloc_contract_check() returns the number of violations and keeps the first one's
 * description in the run. Point it at any allocator; it asks for at most max_size bytes at a time
 * and releases everything it allocates, with the size the contract names.
 *
 * What it checks, for every size in a spread from 1 byte to max_size:
 *   - malloc: a usable block, aligned to KL_ALLOC_ALIGNMENT;
 *   - realloc growth and shrink: a usable block of new_size bytes, aligned, with every one of the
 *     first min(old_size, new_size) bytes kept (a position-dependent pattern, so a shifted or partial
 *     copy is caught), released with new_size; also a chain of resizes up and back down;
 *   - realloc of NULL with old_size 0: a new block, usable for all new_size bytes, aligned, released
 *     with new_size;
 *   - the same allocator through a by-value copy of the KlAllocator (same ops, same ctx): a block from
 *     one is resized and released through the other;
 *   - failure, when the run supplies inject_failure: a realloc that fails returns NULL and leaves the
 *     original block whole (every byte, its alignment), still the caller's: it is then resized or
 *     released with old_size as before.
 *
 * What it cannot see from outside: that the original allocation has ended after a successful
 * realloc, and that the caller's release sizes are the ones the allocator expects. A wrapper that
 * records each live block does that (tests/test_allocator.c).
 *
 * Alignment is checked as ((uintptr_t)p % KL_ALLOC_ALIGNMENT) == 0, as the rest of the suite does.
 * Nothing else here depends on the host allocator beyond the C standard.
 */
#ifndef KL_TEST_ALLOCATOR_CONTRACT_H
#define KL_TEST_ALLOCATOR_CONTRACT_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <keel/allocator.h>

typedef struct {
    KlAllocator *a;            /* the allocator under test */
    /* Optional (NULL: the failure checks are skipped). Called with armed = 1 to make the allocator's
     * next malloc or realloc fail, and with armed = 0 to withdraw that before any other call. */
    void (*inject_failure)(void *arg, int armed);
    void *inject_arg;
    size_t max_size;           /* largest block asked for; 0 selects 300000 (past glibc's mmap threshold) */
    /* Results. */
    int checks;                /* individual expectations evaluated */
    int failures;              /* expectations that did not hold */
    char first[256];           /* description of the first failure */
} KlAllocContractRun;

static unsigned char kl_ac_byte(size_t i, unsigned seed) {
    return (unsigned char)((i * 251u) ^ ((i >> 8) * 113u) ^ (seed * 29u) ^ 0x5au);
}

static void kl_ac_fill(unsigned char *p, size_t from, size_t to, unsigned seed) {
    for (size_t i = from; i < to; i++) p[i] = kl_ac_byte(i, seed);
}

/* Index of the first byte in [0, n) that does not hold the pattern, or n when all do. */
static size_t kl_ac_first_bad(const unsigned char *p, size_t n, unsigned seed) {
    for (size_t i = 0; i < n; i++)
        if (p[i] != kl_ac_byte(i, seed)) return i;
    return n;
}

static int kl_ac_aligned(const void *p) {
    return ((uintptr_t)p % (uintptr_t)KL_ALLOC_ALIGNMENT) == 0;
}

static void kl_ac_expect(KlAllocContractRun *r, int ok, const char *what, size_t x, size_t y) {
    r->checks++;
    if (ok) return;
    if (r->failures++ == 0)
        snprintf(r->first, sizeof r->first, "%s (%zu, %zu)", what, x, y);
}

/* malloc n bytes through al and fill them with the pattern; NULL (recorded) if malloc failed. */
static unsigned char *kl_ac_new(KlAllocContractRun *r, KlAllocator *al, size_t n, unsigned seed) {
    unsigned char *p = (unsigned char *)kl_malloc(al, n);
    kl_ac_expect(r, p != NULL, "malloc returned NULL", n, 0);
    if (!p) return NULL;
    kl_ac_expect(r, kl_ac_aligned(p), "malloc result not KL_ALLOC_ALIGNMENT-aligned", n, 0);
    kl_ac_fill(p, 0, n, seed);
    return p;
}

/* Resize p (holding the pattern over old_n bytes) to new_n through al and check the result. Returns
 * the new block, its first new_n bytes holding the pattern, or NULL after recording a failure, in
 * which case p has been released (with old_n, as the contract says for a failed realloc). */
static unsigned char *kl_ac_resize(KlAllocContractRun *r, KlAllocator *al, unsigned char *p,
                                   size_t old_n, size_t new_n, unsigned seed) {
    unsigned char *q = (unsigned char *)kl_realloc(al, p, old_n, new_n);
    kl_ac_expect(r, q != NULL, "realloc returned NULL", old_n, new_n);
    if (!q) { kl_free(al, p, old_n); return NULL; }
    kl_ac_expect(r, kl_ac_aligned(q), "realloc result not KL_ALLOC_ALIGNMENT-aligned", old_n, new_n);
    size_t keep = old_n < new_n ? old_n : new_n;
    size_t bad = kl_ac_first_bad(q, keep, seed);
    kl_ac_expect(r, bad == keep, "realloc lost a byte of the first min(old, new)", old_n, bad);
    kl_ac_fill(q, 0, new_n, seed);   /* every one of new_n bytes is usable (and the prefix restored) */
    return q;
}

static int kl_alloc_contract_check(KlAllocContractRun *r) {
    KlAllocator *a = r->a;
    size_t max = r->max_size ? r->max_size : 300000;
    size_t sizes[64];
    size_t ns = 0;
    for (size_t n = 1; n <= max && ns < 60; n = n * 3 / 2 + 1) sizes[ns++] = n;
    sizes[ns++] = max;
    r->checks = 0;
    r->failures = 0;
    r->first[0] = '\0';

    /* malloc, and realloc of NULL with old_size 0: a new block of every size. */
    for (size_t i = 0; i < ns; i++) {
        size_t n = sizes[i];
        unsigned char *p = kl_ac_new(r, a, n, 1);
        if (p) {
            size_t bad = kl_ac_first_bad(p, n, 1);
            kl_ac_expect(r, bad == n, "malloc block not usable", n, bad);
            kl_free(a, p, n);
        }
        unsigned char *q = (unsigned char *)kl_realloc(a, NULL, 0, n);
        kl_ac_expect(r, q != NULL, "realloc(NULL, 0, n) returned NULL", n, 0);
        if (q) {
            kl_ac_expect(r, kl_ac_aligned(q), "realloc(NULL, 0, n) not KL_ALLOC_ALIGNMENT-aligned", n, 0);
            kl_ac_fill(q, 0, n, 2);
            size_t bad = kl_ac_first_bad(q, n, 2);
            kl_ac_expect(r, bad == n, "realloc(NULL, 0, n) block not usable", n, bad);
            kl_free(a, q, n);
        }
    }

    /* Growth and shrink from every size, to targets near and far. */
    for (size_t i = 0; i < ns; i++) {
        size_t n = sizes[i];
        size_t grow[3] = { n + 1, n * 2 + 7, n + 4096 };
        for (int g = 0; g < 3; g++) {
            size_t m = grow[g] > max ? max : grow[g];
            if (m <= n) continue;
            unsigned char *p = kl_ac_new(r, a, n, 3);
            unsigned char *q = p ? kl_ac_resize(r, a, p, n, m, 3) : NULL;
            if (q) kl_free(a, q, m);
        }
        size_t shrink[3] = { n - 1, n / 2 + 1, 1 };
        for (int s = 0; s < 3 && n > 1; s++) {
            size_t m = shrink[s];
            if (m >= n || m == 0) continue;
            unsigned char *p = kl_ac_new(r, a, n, 4);
            unsigned char *q = p ? kl_ac_resize(r, a, p, n, m, 4) : NULL;
            if (q) kl_free(a, q, m);
        }
    }

    /* A chain of resizes, as a growing buffer sees them: up from one byte to max, then back down. */
    {
        size_t cur = 1;
        unsigned char *p = (unsigned char *)kl_realloc(a, NULL, 0, cur);
        kl_ac_expect(r, p != NULL, "chain: realloc(NULL, 0, 1) returned NULL", cur, 0);
        if (p) kl_ac_fill(p, 0, cur, 5);
        while (p && cur < max) {
            size_t next = cur * 3 / 2 + 3;
            if (next > max) next = max;
            p = kl_ac_resize(r, a, p, cur, next, 5);
            cur = next;
        }
        while (p && cur > 1) {
            size_t next = cur / 3 + 1;
            if (next >= cur) next = cur - 1;
            p = kl_ac_resize(r, a, p, cur, next, 5);
            cur = next;
        }
        if (p) kl_free(a, p, cur);
    }

    /* The same allocator through a by-value copy: same ops and ctx, a separate KlAllocator object. */
    {
        KlAllocator copy = *a;
        for (size_t i = 0; i < ns; i += 3) {
            size_t n = sizes[i], m = n * 2 + 5 > max ? max : n * 2 + 5, s = n / 2 + 1;
            unsigned char *p = kl_ac_new(r, a, n, 6);                         /* from the original */
            unsigned char *q = p ? kl_ac_resize(r, &copy, p, n, m, 6) : NULL; /* grown via the copy */
            unsigned char *t = q ? kl_ac_resize(r, a, q, m, s, 6) : NULL;     /* shrunk via the original */
            if (t) kl_free(&copy, t, s);                                      /* released via the copy */
            unsigned char *u = kl_ac_new(r, &copy, n, 7);                     /* from the copy */
            if (u) kl_free(a, u, n);                                          /* released via the original */
        }
    }

    /* Failure: NULL, and the original whole and still the caller's. */
    if (r->inject_failure) {
        static const size_t pairs[][2] = {
            { 64, 128 }, { 64, 32 }, { 1, 4096 }, { 4096, 1 }, { 1000, 300000 }, { 300000, 1000 },
        };
        for (size_t i = 0; i < sizeof pairs / sizeof pairs[0]; i++) {
            size_t n = pairs[i][0] > max ? max : pairs[i][0];
            size_t m = pairs[i][1] > max ? max : pairs[i][1];
            if (n == m) continue;
            unsigned char *p = kl_ac_new(r, a, n, 8);
            if (!p) continue;
            r->inject_failure(r->inject_arg, 1);
            unsigned char *f = (unsigned char *)kl_realloc(a, p, n, m);
            r->inject_failure(r->inject_arg, 0);
            kl_ac_expect(r, f == NULL, "injected failure: realloc did not return NULL", n, m);
            if (f) { kl_free(a, f, m); continue; }   /* p has ended; never read it */
            size_t bad = kl_ac_first_bad(p, n, 8);
            kl_ac_expect(r, bad == n, "failed realloc changed the original", n, bad);
            kl_ac_expect(r, kl_ac_aligned(p), "failed realloc: original no longer aligned", n, m);
            if (i % 2 == 0) {
                kl_free(a, p, n);                    /* released as before, with old_size */
            } else {
                unsigned char *q = kl_ac_resize(r, a, p, n, m, 8);   /* still resizable */
                if (q) kl_free(a, q, m);
            }
        }
        /* A failed realloc(NULL, 0, n) is a failed malloc: NULL, nothing to release. */
        r->inject_failure(r->inject_arg, 1);
        void *z = kl_realloc(a, NULL, 0, 64);
        r->inject_failure(r->inject_arg, 0);
        kl_ac_expect(r, z == NULL, "injected failure: realloc(NULL, 0, n) did not return NULL", 64, 0);
        if (z) kl_free(a, z, 64);
    }
    return r->failures;
}

#endif
