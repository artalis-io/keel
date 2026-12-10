/*
 * event_lwip_grow_test.c: allocation-failure coverage for the lwIP readiness
 * provider's registration arrays (event_lwip.c grow_arrays).
 *
 * The provider keeps two parallel arrays (fds, udata) that grow together when a
 * registration exceeds the capacity. This test drives that growth through
 * kl_event_add with an allocator that fails chosen realloc calls, and checks
 * that every array's allocated extent always equals the size its later resize
 * and free pass: the allocator records each live block's size, moves every
 * successful realloc to a new block (poisoning and releasing the old one), and
 * counts every resize or free whose stated size differs from the record.
 *
 * No lwIP stack is started: init, add, mod, del and close touch only the
 * provider's own arrays (no lwip_* call), so this runs anywhere the provider
 * links. Exit 0 on success.
 */
#include <keel/keel.h>
#include "keel_lwip.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── size-tracking, always-moving, failure-injecting allocator ─────────────── */

#define TA_MAX_BLOCKS 64

typedef struct {
    void  *ptr[TA_MAX_BLOCKS];
    size_t size[TA_MAX_BLOCKS];
    int    live;          /* blocks currently allocated */
    int    size_errors;   /* a resize or free stated a size other than the record */
    int    unknown;       /* a resize or free named a pointer that is not live */
    int    reallocs;      /* realloc calls since the last ta_arm */
    unsigned fail_mask;   /* bit n set: fail realloc call n+1 after ta_arm */
} TrackAlloc;

static int ta_find(TrackAlloc *t, void *p) {
    for (int i = 0; i < TA_MAX_BLOCKS; i++)
        if (t->ptr[i] == p && p) return i;
    return -1;
}

static void *ta_new(TrackAlloc *t, size_t size) {
    int i;
    for (i = 0; i < TA_MAX_BLOCKS && t->ptr[i]; i++) {}
    if (i == TA_MAX_BLOCKS) return NULL;
    void *p = malloc(size);
    if (!p) return NULL;
    t->ptr[i] = p;
    t->size[i] = size;
    t->live++;
    return p;
}

static void ta_release(TrackAlloc *t, int i) {
    memset(t->ptr[i], 0xA5, t->size[i]);   /* poison: a stale reader sees garbage */
    free(t->ptr[i]);
    t->ptr[i] = NULL;
    t->size[i] = 0;
    t->live--;
}

static void *ta_malloc(void *ctx, size_t size) { return ta_new(ctx, size); }

static void *ta_realloc(void *ctx, void *ptr, size_t old_size, size_t new_size) {
    TrackAlloc *t = ctx;
    int n = t->reallocs++;
    int i = ta_find(t, ptr);
    if (i < 0) { t->unknown++; return NULL; }
    if (t->size[i] != old_size) t->size_errors++;
    if (n < 32 && (t->fail_mask & (1u << n))) return NULL;   /* block unchanged */
    void *np = ta_new(t, new_size);
    if (!np) return NULL;
    size_t keep = t->size[i] < new_size ? t->size[i] : new_size;
    memcpy(np, ptr, keep);
    ta_release(t, i);                                       /* always moves */
    return np;
}

static void ta_free(void *ctx, void *ptr, size_t size) {
    TrackAlloc *t = ctx;
    if (!ptr) return;
    int i = ta_find(t, ptr);
    if (i < 0) { t->unknown++; return; }
    if (t->size[i] != size) t->size_errors++;
    ta_release(t, i);
}

static void ta_arm(TrackAlloc *t, unsigned fail_mask) {
    t->reallocs = 0;
    t->fail_mask = fail_mask;
}

/* ── test driver ────────────────────────────────────────────────────────────── */

static int g_failures;

#define CHECK(cond, ...) do {                                             \
        if (!(cond)) {                                                    \
            fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
            fprintf(stderr, __VA_ARGS__);                                 \
            fprintf(stderr, "\n");                                        \
            g_failures++;                                                 \
        }                                                                 \
    } while (0)

#define FAR_FD   1000   /* grows the fd index once, before the arrays fill */
#define INIT_CAP 64     /* event_lwip.c INITIAL_CAP */

static int tag[4096];
static void *ud(int fd) { return &tag[fd]; }

/* Register fds so that `want` slots are in use, with FAR_FD among them. */
static int fill(KlEventLoop *loop, int *next_fd, int want) {
    for (int used = (*next_fd) + 1; used < want; used++) {   /* +1: FAR_FD */
        if (kl_event_add(loop, (KlSocketHandle)*next_fd, KL_EVENT_READ, ud(*next_fd)) != 0) return -1;
        (*next_fd)++;
    }
    return 0;
}

/* One scenario: fill the initial capacity, fail the realloc calls of the growing add
 * named by fail_mask (1-based call n is bit n-1), then check the loop is intact, retry
 * the add without failures, grow once more, and close. */
static void scenario(const char *name, unsigned fail_mask, int expect_fail) {
    int failures_before = g_failures;
    TrackAlloc t;
    memset(&t, 0, sizeof(t));
    KlAllocator alloc = { .malloc = ta_malloc, .realloc = ta_realloc,
                          .free = ta_free, .ctx = &t };
    KlEventLoop loop;
    memset(&loop, 0, sizeof(loop));
    loop.alloc = &alloc;
    if (kl_event_init_provider(&loop, kl_event_provider_lwip()) != 0) {
        CHECK(0, "[%s] init", name);
        return;
    }
    int live_after_init = t.live;

    /* FAR_FD first: its fd-index growth happens now, so the growing add below
     * makes only the fds/udata reallocs. */
    CHECK(kl_event_add(&loop, FAR_FD, KL_EVENT_READ, ud(FAR_FD)) == 0, "[%s] add far", name);
    int next_fd = 0;
    CHECK(fill(&loop, &next_fd, INIT_CAP) == 0, "[%s] fill", name);   /* 64 slots in use */

    ta_arm(&t, fail_mask);
    int r = kl_event_add(&loop, (KlSocketHandle)next_fd, KL_EVENT_READ, ud(next_fd));
    ta_arm(&t, 0);
    if (expect_fail) {
        CHECK(r == -1, "[%s] growing add should fail, got %d", name, r);
        /* The failed fd is not registered; every earlier one still is. */
        CHECK(kl_event_mod(&loop, (KlSocketHandle)next_fd, KL_EVENT_WRITE, NULL) == -1,
              "[%s] failed fd registered", name);
        for (int fd = 0; fd < next_fd; fd++)
            CHECK(kl_event_mod(&loop, (KlSocketHandle)fd, KL_EVENT_READ, ud(fd)) == 0,
                  "[%s] fd %d lost", name, fd);
        CHECK(kl_event_mod(&loop, FAR_FD, KL_EVENT_READ, ud(FAR_FD)) == 0, "[%s] far lost", name);
        /* Retry without failures: must succeed. */
        CHECK(kl_event_add(&loop, (KlSocketHandle)next_fd, KL_EVENT_READ, ud(next_fd)) == 0,
              "[%s] retry add", name);
    } else {
        CHECK(r == 0, "[%s] growing add should succeed, got %d", name, r);
    }
    next_fd++;

    /* Grow once more (128 -> 256), then delete from the middle (swap-with-last). */
    CHECK(fill(&loop, &next_fd, 2 * INIT_CAP + 1) == 0, "[%s] second grow", name);
    for (int fd = 0; fd < next_fd; fd += 3)
        CHECK(kl_event_del(&loop, (KlSocketHandle)fd) == 0, "[%s] del %d", name, fd);
    for (int fd = 0; fd < next_fd; fd++)
        CHECK(kl_event_mod(&loop, (KlSocketHandle)fd, KL_EVENT_READ, ud(fd)) == (fd % 3 ? 0 : -1),
              "[%s] after del, fd %d", name, fd);

    kl_event_close(&loop);
    CHECK(t.size_errors == 0, "[%s] %d resize/free with a size other than the block's",
          name, t.size_errors);
    CHECK(t.unknown == 0, "[%s] %d resize/free of a pointer not allocated", name, t.unknown);
    CHECK(t.live == 0, "[%s] %d block(s) leaked (init made %d)", name, t.live, live_after_init);
    for (int i = 0; i < TA_MAX_BLOCKS; i++) if (t.ptr[i]) free(t.ptr[i]);
    printf("  %-52s %s\n", name, g_failures == failures_before ? "ok" : "FAILED");
}

/* The growing add makes the fds realloc (call 1), then the udata realloc (call 2).
 * A grow that undoes a partial step with a shrinking realloc of fds makes call 3:
 * the shrink-back scenarios below fail or allow that call, and pass equally when no
 * such call is made. */
int main(void) {
    printf("event_lwip grow_arrays allocation failure:\n");
    scenario("no failure",                                   0u,                    0);
    scenario("first realloc (fds) fails",                    1u << 0,               1);
    scenario("second (udata) fails, a shrink-back succeeds", 1u << 1,               1);
    scenario("second (udata) fails, a shrink-back fails",    (1u << 1) | (1u << 2), 1);
    scenario("second and every later realloc in the add fail", 0xFFFFFFFEu,         1);
    if (g_failures) {
        printf("event_lwip_grow_test: %d check(s) FAILED\n", g_failures);
        return 1;
    }
    printf("event_lwip_grow_test: OK\n");
    return 0;
}
