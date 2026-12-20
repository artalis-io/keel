/*
 * platform_thread_win.c: the Win32 side of the platform_thread.h seam. See that header for why the seam exists and why
 * it is this small.
 *
 * SRWLOCK and CONDITION_VARIABLE rather than CreateMutex/CreateEvent: those are kernel objects,
 * nameable and shareable across processes, which this needs none of and pays for in every lock. SRW
 * locks and condition variables are process-local, need no handle, cannot fail to initialise, and
 * their wait semantics match pthreads closely enough that thread_pool.c needs no change beyond the
 * renamed calls. Used in EXCLUSIVE mode only: the pool has one lock protecting one queue, with no
 * reader/writer distinction to exploit.
 *
 * CreateThread rather than _beginthreadex: the worker runs no CRT function requiring per-thread CRT
 * state that CreateThread fails to set up on a modern UCRT, and avoiding the CRT wrapper keeps this
 * TU free of a <process.h> dependency. If a worker ever needs errno or strtok-style state, that trade
 * has to be revisited, which is why it is written down here.
 */
#include "platform_thread.h"
#include "platform.h"   /* kl_internal_plat_thread_tag */

#include <stdint.h>
#include <stdlib.h>

/* CreateThread wants DWORD WINAPI f(LPVOID); the seam's entry point returns void. This trampoline
 * carries the real function and argument, heap-allocated so it outlives kl_internal_plat_thread_create's frame and
 * freed by the thread itself. */
typedef struct { KlPlatThreadFn fn; void *arg; } WinStart;

static DWORD WINAPI win_trampoline(LPVOID p) {
    WinStart s = *(WinStart *)p;
    free(p);
    s.fn(s.arg);
    return 0;
}

int kl_internal_plat_thread_create(KlPlatThread *out, KlPlatThreadFn fn, void *arg) {
    if (!out || !fn) return -1;
    WinStart *s = malloc(sizeof(*s));
    if (!s) return -1;
    s->fn = fn; s->arg = arg;
    HANDLE h = CreateThread(NULL, 0, win_trampoline, s, 0, NULL);
    if (h == NULL) { free(s); return -1; }
    out->h = h;
    return 0;
}

/* STACK_SIZE_PARAM_IS_A_RESERVATION makes dwStackSize the reserved address space, committed as the
 * stack grows; without it the size would be committed up front. The reservation is rounded to the
 * allocation granularity here, as the kernel would, so the size reported back is the one asked of
 * it. Win32 refuses no request for being small, so there is no minimum to raise it to. */
int kl_internal_plat_thread_create_stack(KlPlatThread *out, KlPlatThreadFn fn, void *arg, size_t *stack_size) {
    if (!out || !fn || !stack_size || *stack_size == 0) return -1;
    WinStart *s = malloc(sizeof(*s));
    if (!s) return -1;
    s->fn = fn; s->arg = arg;

    SYSTEM_INFO si;
    GetSystemInfo(&si);
    size_t gran = si.dwAllocationGranularity ? (size_t)si.dwAllocationGranularity : (size_t)65536;
    size_t want = *stack_size;
    size_t rem = want % gran;
    HANDLE h = NULL;
    if (rem == 0 || want <= SIZE_MAX - (gran - rem)) {
        if (rem != 0) want += gran - rem;
        h = CreateThread(NULL, (SIZE_T)want, win_trampoline, s, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
        if (h != NULL) { out->h = h; *stack_size = want; return 0; }
    }
    /* The size could not be applied: start the thread as kl_internal_plat_thread_create does, and say so. */
    h = CreateThread(NULL, 0, win_trampoline, s, 0, NULL);
    if (h == NULL) { free(s); return -1; }
    out->h = h;
    *stack_size = 0;
    return 0;
}

void kl_internal_plat_thread_join(KlPlatThread *t) {
    if (!t || t->h == NULL) return;
    (void)WaitForSingleObject(t->h, INFINITE);
    (void)CloseHandle(t->h);      /* join is once-per-create, so the handle is released here */
    t->h = NULL;
}

/* InitializeSRWLock and InitializeConditionVariable return void and cannot fail, so these always
 * succeed; the int return exists to match the POSIX side, which can report pthread_*_init. */
int  kl_internal_plat_mutex_init(KlPlatMutex *m)    { if (!m) return -1; InitializeSRWLock(&m->l); return 0; }
void kl_internal_plat_mutex_lock(KlPlatMutex *m)    { if (m) AcquireSRWLockExclusive(&m->l); }
void kl_internal_plat_mutex_unlock(KlPlatMutex *m)  { if (m) ReleaseSRWLockExclusive(&m->l); }
void kl_internal_plat_mutex_destroy(KlPlatMutex *m) { (void)m; }   /* SRW locks own no resource to release */

int  kl_internal_plat_cond_init(KlPlatCond *c)      { if (!c) return -1; InitializeConditionVariable(&c->c); return 0; }
void kl_internal_plat_cond_signal(KlPlatCond *c)    { if (c) WakeConditionVariable(&c->c); }
void kl_internal_plat_cond_broadcast(KlPlatCond *c) { if (c) WakeAllConditionVariable(&c->c); }
void kl_internal_plat_cond_destroy(KlPlatCond *c)   { (void)c; }   /* likewise */

void kl_internal_plat_cond_wait(KlPlatCond *c, KlPlatMutex *m) {
    if (!c || !m) return;
    /* INFINITE matches pthread_cond_wait. A FALSE return means the wait failed rather than that the
     * predicate is unmet, and the caller re-checks its predicate in a loop either way, so there is
     * nothing useful to do with it here: returning lets that loop re-evaluate. The lock is held again
     * on every return path, failure included, which is what keeps the caller's loop correct. */
    (void)SleepConditionVariableSRW(&c->c, &m->l, INFINITE, 0);
}

/* platform.h: the calling thread's identity (unique among live threads). */
uint64_t kl_internal_plat_thread_tag(void) { return (uint64_t)GetCurrentThreadId(); }
