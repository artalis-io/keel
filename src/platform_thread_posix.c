/*
 * platform_thread_posix.c: the pthreads side of the platform_thread.h seam. See that header for why the seam exists and
 * why it is this small. Behaviour here is exactly what thread_pool.c did inline before the seam, so a
 * POSIX build is unchanged.
 */
#include "platform_thread.h"
#include "platform.h"   /* kl_internal_plat_thread_tag */

#include <limits.h>   /* PTHREAD_STACK_MIN, where the C library defines it there */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>   /* sysconf */

/* pthread entry points return void*; the seam's do not, because no caller uses the value. This
 * trampoline carries the real function and argument. Heap-allocated because it must outlive
 * kl_internal_plat_thread_create's frame, and freed by the thread itself. */
typedef struct { KlPlatThreadFn fn; void *arg; } PosixStart;

static void *posix_trampoline(void *p) {
    PosixStart s = *(PosixStart *)p;
    free(p);
    s.fn(s.arg);
    return NULL;
}

int kl_internal_plat_thread_create(KlPlatThread *out, KlPlatThreadFn fn, void *arg) {
    if (!out || !fn) return -1;
    PosixStart *s = malloc(sizeof(*s));   /* not the KlAllocator: this is the thread's own trampoline
                                           * state, invisible to callers and freed by the thread */
    if (!s) return -1;
    s->fn = fn; s->arg = arg;
    if (pthread_create(&out->t, NULL, posix_trampoline, s) != 0) { free(s); return -1; }
    return 0;
}

/* A reported minimum, or the conservative 16 KiB when the report is not positive. A function of its
 * argument so the check stays a runtime one in every configuration: PTHREAD_STACK_MIN is a constant
 * on most C libraries and a sysconf call on glibc 2.34+, which can fail. */
static size_t posix_stack_min_or_default(long reported) {
    return reported > 0 ? (size_t)reported : (size_t)16384;
}

/* The smallest stack pthread_attr_setstacksize accepts. PTHREAD_STACK_MIN may be a runtime
 * expression (glibc 2.34+) or absent; the sysconf name and a conservative constant stand in. */
static size_t posix_stack_min(void) {
#if defined(PTHREAD_STACK_MIN)
    return posix_stack_min_or_default((long)PTHREAD_STACK_MIN);
#elif defined(_SC_THREAD_STACK_MIN)
    return posix_stack_min_or_default(sysconf(_SC_THREAD_STACK_MIN));
#else
    return (size_t)16384;
#endif
}

/* Round a requested stack up to the floor, then to a page multiple (macOS and older glibc refuse
 * anything else). Returns 0, or -1 when the page rounding would overflow size_t. */
static int posix_stack_round(size_t want, size_t *out) {
    size_t floor_sz = posix_stack_min();
    if (want < floor_sz) want = floor_sz;
    long pg = sysconf(_SC_PAGESIZE);
    size_t page = pg > 0 ? (size_t)pg : (size_t)4096;
    size_t rem = want % page;
    if (rem != 0) {
        if (want > SIZE_MAX - (page - rem)) return -1;
        want += page - rem;
    }
    *out = want;
    return 0;
}

int kl_internal_plat_thread_create_stack(KlPlatThread *out, KlPlatThreadFn fn, void *arg, size_t *stack_size) {
    if (!out || !fn || !stack_size || *stack_size == 0) return -1;
    PosixStart *s = malloc(sizeof(*s));   /* as in kl_internal_plat_thread_create */
    if (!s) return -1;
    s->fn = fn; s->arg = arg;

    size_t want = 0;
    if (posix_stack_round(*stack_size, &want) == 0) {
        pthread_attr_t attr;
        if (pthread_attr_init(&attr) == 0) {
            int rc = pthread_attr_setstacksize(&attr, want);
            if (rc == 0) rc = pthread_create(&out->t, &attr, posix_trampoline, s);
            (void)pthread_attr_destroy(&attr);
            if (rc == 0) { *stack_size = want; return 0; }
        }
    }
    /* The size could not be applied: start the thread as kl_internal_plat_thread_create does, and say so. */
    if (pthread_create(&out->t, NULL, posix_trampoline, s) != 0) { free(s); return -1; }
    *stack_size = 0;
    return 0;
}

void kl_internal_plat_thread_join(KlPlatThread *t) { if (t) (void)pthread_join(t->t, NULL); }

int  kl_internal_plat_mutex_init(KlPlatMutex *m)    { return (m && pthread_mutex_init(&m->m, NULL) == 0) ? 0 : -1; }
void kl_internal_plat_mutex_lock(KlPlatMutex *m)    { if (m) (void)pthread_mutex_lock(&m->m); }
void kl_internal_plat_mutex_unlock(KlPlatMutex *m)  { if (m) (void)pthread_mutex_unlock(&m->m); }
void kl_internal_plat_mutex_destroy(KlPlatMutex *m) { if (m) (void)pthread_mutex_destroy(&m->m); }

int  kl_internal_plat_cond_init(KlPlatCond *c)      { return (c && pthread_cond_init(&c->c, NULL) == 0) ? 0 : -1; }
void kl_internal_plat_cond_signal(KlPlatCond *c)    { if (c) (void)pthread_cond_signal(&c->c); }
void kl_internal_plat_cond_broadcast(KlPlatCond *c) { if (c) (void)pthread_cond_broadcast(&c->c); }
void kl_internal_plat_cond_destroy(KlPlatCond *c)   { if (c) (void)pthread_cond_destroy(&c->c); }

void kl_internal_plat_cond_wait(KlPlatCond *c, KlPlatMutex *m) {
    if (c && m) (void)pthread_cond_wait(&c->c, &m->m);
}

/* platform.h: the calling thread's identity as an integer. pthread_t is opaque; on every supported
 * host it is an integer or a pointer no wider than 64 bits, copied as such (a wider one would be
 * truncated, which only weakens a debug check). */
uint64_t kl_internal_plat_thread_tag(void) {
    pthread_t t = pthread_self();
    uint64_t v = 0;
    memcpy(&v, &t, sizeof t < sizeof v ? sizeof t : sizeof v);
    return v;
}
