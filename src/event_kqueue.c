#include <keel/event.h>
#include "event_builtin.h"
#include "event_caps.h"
#include "event_hangup.h"
#include <sys/event.h>
#include <fcntl.h>       /* FD_CLOEXEC on the kqueue descriptor */
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#define KL_EVENT_BATCH 256  /* internal stack buffer for kernel events */

/* Backend-private state: the kqueue instance descriptor. Allocated through loop->alloc at init and
 * released at close; kept in loop->_backend, never on the public KlEventLoop layout. */
typedef struct {
    int fd;
    /* Per descriptor (indexed by fd, grown on demand): which filters this loop has registered
     * (KQ_READ, KQ_WRITE) and whether it is a hang-up registration (KQ_HUP: KL_EVENT_HANGUP interest
     * alone, decided by the interest registered, never by the caller's udata). Updated only after
     * the kernel has accepted a change, and cleared by kl_event_del. add and mod read it to know which
     * filters a call creates, so a refused call can delete exactly those (see kq_rollback). */
    unsigned char *reg;
    size_t reg_cap;
} KlKqueueState;

#define KQ_READ  0x01u
#define KQ_WRITE 0x02u
#define KQ_HUP   0x04u
#define KQ_REG_INITIAL 64u   /* descriptors the record covers from init */

/* Make room for fd's entry. The only allocation add and mod make, done before any kernel change, so
 * an allocation failure leaves the registration as it was. -1 on allocation failure or a negative fd. */
static int kq_reserve(KlEventLoop *loop, KlKqueueState *st, KlSocketHandle fd) {
    if (fd < 0) return -1;
    size_t i = (size_t)fd;
    if (i < st->reg_cap) return 0;
    size_t cap = st->reg_cap ? st->reg_cap : KQ_REG_INITIAL;
    while (cap <= i) {
        if (cap > SIZE_MAX / 2) return -1;
        cap *= 2;
    }
    unsigned char *n = kl_realloc(loop->alloc, st->reg, st->reg_cap, cap);
    if (!n) return -1;
    memset(n + st->reg_cap, 0, cap - st->reg_cap);
    st->reg = n;
    st->reg_cap = cap;
    return 0;
}

static unsigned kq_reg(const KlKqueueState *st, uintptr_t ident) {
    return ident < st->reg_cap ? st->reg[ident] : 0u;
}

static int kq_is_hup(const KlKqueueState *st, uintptr_t ident) {
    return (kq_reg(st, ident) & KQ_HUP) != 0;
}

/* Apply `n` (at most 2) changes with EV_RECEIPT: the kernel processes every change and reports each
 * one's result, instead of stopping at the first failure with the earlier ones applied. Returns the
 * KQ_READ / KQ_WRITE bits of the changes that were applied, and sets *failed when any was not (or the
 * call itself failed, when what was applied is unknown and the caller treats it as none). */
static unsigned kq_apply(const KlKqueueState *st, struct kevent *changes, int n, int *failed) {
    struct kevent res[2];
    unsigned done = 0;
    *failed = 0;
    if (n == 0) return 0;
    for (int i = 0; i < n; i++) changes[i].flags |= EV_RECEIPT;
    int r = kevent(st->fd, changes, n, res, n, NULL);
    if (r < 0) { *failed = 1; return 0; }
    for (int i = 0; i < r; i++) {
        unsigned bit = res[i].filter == EVFILT_READ ? KQ_READ : res[i].filter == EVFILT_WRITE ? KQ_WRITE : 0u;
        if (!(res[i].flags & EV_ERROR) || res[i].data == 0) done |= bit;
        else *failed = 1;
    }
    if (r < n) *failed = 1;   /* a change with no receipt: not known to be applied */
    return done;
}

/* Delete the filters in `created` (KQ_READ / KQ_WRITE), which the refused call that is rolling back
 * had no registration of before it. EV_DELETE allocates nothing; it can fail only for a descriptor
 * that is no longer open (a close in breach of del-before-close), and closing a descriptor removes
 * every filter on it, so no filter this call created survives either way. A filter the call did not
 * manage to create answers ENOENT, which changes nothing. */
static void kq_rollback(const KlKqueueState *st, KlSocketHandle fd, unsigned created) {
    struct kevent ch[2];
    int n = 0;
    if (created & KQ_READ)  { EV_SET(&ch[n], fd, EVFILT_READ,  EV_DELETE | EV_RECEIPT, 0, 0, NULL); n++; }
    if (created & KQ_WRITE) { EV_SET(&ch[n], fd, EVFILT_WRITE, EV_DELETE | EV_RECEIPT, 0, 0, NULL); n++; }
    if (n) {
        struct kevent res[2];
        (void)kevent(st->fd, ch, n, res, n, NULL);
    }
}

int kl_event_init_builtin(KlEventLoop *loop) {
    loop->_backend = NULL;  /* deterministic: no state until it is fully built */
    KlKqueueState *st = kl_malloc(loop->alloc, sizeof(*st));
    if (!st) return -1;     /* allocator failure: nothing created, _backend stays NULL */
    /* -1 is the descriptor sentinel (kqueue returns it on failure, and close() skips a negative
     * fd). The state is published only with a valid descriptor. */
    /* The per-descriptor record starts with room for the first KQ_REG_INITIAL descriptors, as poll's
     * descriptor map does, so registering and removing them allocates nothing that outlives the
     * registration; a larger descriptor grows it (kq_reserve), and it is kept until the close. */
    st->reg_cap = KQ_REG_INITIAL;
    st->reg = kl_malloc(loop->alloc, st->reg_cap);
    if (!st->reg) {
        kl_free(loop->alloc, st, sizeof(*st));
        return -1;
    }
    memset(st->reg, 0, st->reg_cap);
    st->fd = kqueue();
    if (st->fd < 0) {
        kl_free(loop->alloc, st->reg, st->reg_cap);   /* kernel-object failure: unwind exactly once */
        kl_free(loop->alloc, st, sizeof(*st));
        return -1;
    }
    /* A kqueue is not inherited across fork(), but mark it close-on-exec anyway so the invariant has
     * no exceptions: every descriptor Keel creates is close-on-exec. */
    int fdf = fcntl(st->fd, F_GETFD, 0);
    if (fdf >= 0) (void)fcntl(st->fd, F_SETFD, fdf | FD_CLOEXEC);
    loop->_backend = st;
    return 0;
}

/* Failure atomicity (the contract on kl_watcher_add / kl_watcher_mod, event_ctx.h): a refused add or
 * mod leaves the descriptor's registration as it was. kevent applies a change list in order and, with
 * no room for results, stops at the first change that fails with the earlier ones applied: a READ|WRITE
 * add on a descriptor without a write filter (a kqueue descriptor) left the read filter registered
 * under the udata of a watcher the caller then freed. Every change list here is applied with
 * EV_RECEIPT, and a filter the refused call created is deleted again (kq_rollback). */
int kl_event_add_builtin(KlEventLoop *loop, KlSocketHandle fd, KlEventMask mask, void *udata) {
    KlKqueueState *st = loop->_backend;
    struct kevent changes[2];
    int n = 0;

    if (kq_reserve(loop, st, fd) < 0) return -1;
    const unsigned had = kq_reg(st, (uintptr_t)fd);
    /* A hang-up registration watches EVFILT_READ and is recorded as KQ_HUP: the wait reports only
     * the EV_EOF it carries (the FIN or a reset) and swallows a report for data alone. */
    const int hup = kl_hup_wanted(mask);
    const unsigned want = (((mask & KL_EVENT_READ) || hup) ? KQ_READ : 0u) |
                          ((mask & KL_EVENT_WRITE) ? KQ_WRITE : 0u);
    if (want & KQ_READ) {
        EV_SET(&changes[n], fd, EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, udata);
        n++;
    }
    if (want & KQ_WRITE) {
        EV_SET(&changes[n], fd, EVFILT_WRITE, EV_ADD | EV_CLEAR, 0, 0, udata);
        n++;
    }

    int failed;
    (void)kq_apply(st, changes, n, &failed);
    if (failed) {
        kq_rollback(st, fd, want & ~had);   /* only what this call created */
        return -1;
    }
    st->reg[fd] = (unsigned char)((had & (KQ_READ | KQ_WRITE)) | want | (hup ? KQ_HUP : 0u));
    return 0;
}

int kl_event_mod_builtin(KlEventLoop *loop, KlSocketHandle fd, KlEventMask mask, void *udata) {
    /*
     * Two phases, so that the only change that can fail for a live descriptor (creating a filter: the
     * kernel allocates, or the descriptor does not support it) happens before anything is changed:
     *  1. create each wanted filter the descriptor does not have yet, DISABLED. If one is refused,
     *     delete the ones created and return -1: the registration is as it was.
     *  2. enable the wanted filters and disable the unwanted existing ones (EV_ADD on an existing
     *     filter updates it in place, udata included; EV_ENABLE re-enables a disabled one). Every
     *     filter exists by now, so nothing allocates, and this fails only for a descriptor that is no
     *     longer open (a caller breach).
     * An unwanted filter the descriptor does not have is left absent (it used to be created disabled,
     * which made every mod of a descriptor without a write filter fail). The mask may request READ,
     * WRITE, or both (e.g., HTTP/2 connections need simultaneous read+write).
     */
    KlKqueueState *st = loop->_backend;
    struct kevent changes[2];
    int n = 0, failed;

    if (kq_reserve(loop, st, fd) < 0) return -1;
    const unsigned had = kq_reg(st, (uintptr_t)fd) & (KQ_READ | KQ_WRITE);
    const int hup = kl_hup_wanted(mask);   /* see kl_event_add_builtin */
    const unsigned want = (((mask & KL_EVENT_READ) || hup) ? KQ_READ : 0u) |
                          ((mask & KL_EVENT_WRITE) ? KQ_WRITE : 0u);

    const unsigned create = want & ~had;
    if (create & KQ_READ) {
        EV_SET(&changes[n], fd, EVFILT_READ, EV_ADD | EV_DISABLE | EV_CLEAR, 0, 0, udata);
        n++;
    }
    if (create & KQ_WRITE) {
        EV_SET(&changes[n], fd, EVFILT_WRITE, EV_ADD | EV_DISABLE | EV_CLEAR, 0, 0, udata);
        n++;
    }
    (void)kq_apply(st, changes, n, &failed);
    if (failed) {
        kq_rollback(st, fd, create);
        return -1;
    }

    const unsigned have = had | create;
    n = 0;
    if (have & KQ_READ) {
        EV_SET(&changes[n], fd, EVFILT_READ,
               (want & KQ_READ) ? (EV_ADD | EV_ENABLE | EV_CLEAR) : (EV_ADD | EV_DISABLE), 0, 0, udata);
        n++;
    }
    if (have & KQ_WRITE) {
        EV_SET(&changes[n], fd, EVFILT_WRITE,
               (want & KQ_WRITE) ? (EV_ADD | EV_ENABLE | EV_CLEAR) : (EV_ADD | EV_DISABLE), 0, 0, udata);
        n++;
    }
    (void)kq_apply(st, changes, n, &failed);
    /* The hang-up mark follows the interest only once the interest is in place. A phase-2 failure
     * (the descriptor is no longer open: its filters went with it) keeps the old mark and returns -1. */
    const unsigned hup_bit = failed ? (kq_reg(st, (uintptr_t)fd) & KQ_HUP) : (hup ? KQ_HUP : 0u);
    st->reg[fd] = (unsigned char)(have | hup_bit);
    return failed ? -1 : 0;
}

int kl_event_del_builtin(KlEventLoop *loop, KlSocketHandle fd) {
    KlKqueueState *st = loop->_backend;
    struct kevent changes[2];
    if (fd >= 0 && (size_t)fd < st->reg_cap) st->reg[fd] = 0;   /* clearing never allocates */
    /* EV_RECEIPT: kevent processes EVERY change and reports each one's result. Without it (and with
     * no event list) it stops at the first failing change, so a registration with only one filter
     * (a WRITE-only watcher has no EVFILT_READ: ENOENT) kept its other filter, which went on
     * delivering events with a udata the caller had freed. A missing filter is expected; 0 if at least
     * one filter was removed and nothing else failed. */
    struct kevent res[2];
    EV_SET(&changes[0], fd, EVFILT_READ, EV_DELETE | EV_RECEIPT, 0, 0, NULL);
    EV_SET(&changes[1], fd, EVFILT_WRITE, EV_DELETE | EV_RECEIPT, 0, 0, NULL);
    int n = kevent(st->fd, changes, 2, res, 2, NULL);
    if (n < 0) return -1;
    int removed = 0, failed = 0;
    for (int i = 0; i < n; i++) {
        if (!(res[i].flags & EV_ERROR) || res[i].data == 0) removed++;
        else if (res[i].data != ENOENT) failed++;
    }
    return (removed > 0 && !failed) ? 0 : -1;
}

int kl_event_wait_builtin(KlEventLoop *loop, KlEvent *out, int max, int timeout_ms) {
    KlKqueueState *st = loop->_backend;
    struct kevent events[KL_EVENT_BATCH];
    int batch = max < KL_EVENT_BATCH ? max : KL_EVENT_BATCH;
    struct timespec ts;
    struct timespec *tsp = NULL;

    if (timeout_ms >= 0) {
        ts.tv_sec = timeout_ms / 1000;
        ts.tv_nsec = (timeout_ms % 1000) * 1000000L;
        tsp = &ts;
    }

    int n = kevent(st->fd, NULL, 0, events, batch, tsp);
    if (n < 0) return errno == EINTR ? 0 : -1;   /* a signal interrupted the wait: an empty tick */

    int count = 0;
    for (int i = 0; i < n; i++) {
        if (events[i].filter == EVFILT_READ && kq_is_hup(st, events[i].ident)) {
            /* A hang-up registration. EV_EOF: the peer's FIN, or a reset (an errno in fflags). A
             * report for data alone is swallowed (EV_CLEAR: one per arrival, no spin). */
            if (!(events[i].flags & EV_EOF)) continue;
            out[count].udata = events[i].udata;
            out[count].ready = KL_EVENT_HANGUP | (events[i].fflags ? KL_EVENT_ERROR : 0);
            count++;
            continue;
        }
        out[count].udata = events[i].udata;
        out[count].ready = 0;
        if (events[i].filter == EVFILT_READ)
            out[count].ready |= KL_EVENT_READ;
        if (events[i].filter == EVFILT_WRITE)
            out[count].ready |= KL_EVENT_WRITE;
        count++;
    }

    return count;
}

void kl_event_close_builtin(KlEventLoop *loop) {
    KlKqueueState *st = loop->_backend;
    if (!st) return;                            /* idempotent */
    if (st->fd >= 0) close(st->fd);             /* close any descriptor, including 0 */
    if (st->reg) kl_free(loop->alloc, st->reg, st->reg_cap);
    kl_free(loop->alloc, st, sizeof(*st));
    loop->_backend = NULL;                      /* reset: resource released exactly once */
}

/* kqueue is a readiness poller of native OS descriptors. */
unsigned kl_event_caps_builtin(const KlEventLoop *loop) {
    (void)loop;
    return KL_EVENT_CAP_READINESS | KL_EVENT_CAP_NATIVE_FD | KL_EVENT_CAP_HANGUP;
}

/* Readiness loop: the default POSIX provider works; nothing to auto-wire. */
const struct KlSocketProvider *kl_event_native_provider_builtin(const KlEventLoop *loop) {
    (void)loop;
    return NULL;
}

/* Every object type this file places in memory obtained from a KlAllocator. */
KL_STATIC_ASSERT_ALLOC_ALIGN(KlKqueueState);
