#include <keel/event.h>
#include "event_builtin.h"
#include "event_caps.h"
#include "event_hangup.h"
#include <sys/epoll.h>
#include <errno.h>
#include <unistd.h>

#define KL_EVENT_BATCH 256  /* internal stack buffer for kernel events */

/* Backend-private state: the epoll instance descriptor. Allocated through loop->alloc at init and
 * released at close; kept in loop->_backend, never on the public KlEventLoop layout. */
typedef struct {
    int fd;
} KlEpollState;

int kl_event_init_builtin(KlEventLoop *loop) {
    loop->_backend = NULL;  /* deterministic: no state until it is fully built */
    KlEpollState *st = kl_malloc(loop->alloc, sizeof(*st));
    if (!st) return -1;     /* allocator failure: nothing created, _backend stays NULL */
    /* -1 is the descriptor sentinel (epoll_create1 returns it on failure, and close() skips a
     * negative fd). The state is published only with a valid descriptor. */
    st->fd = epoll_create1(EPOLL_CLOEXEC);   /* never inherited by an embedder's children */
    if (st->fd < 0) {
        kl_free(loop->alloc, st, sizeof(*st));  /* kernel-object failure: unwind exactly once */
        return -1;
    }
    loop->_backend = st;
    return 0;
}

static uint32_t mask_to_epoll(KlEventMask mask) {
    uint32_t ev = EPOLLET;  /* edge-triggered */
    if (mask & KL_EVENT_READ)  ev |= EPOLLIN;
    if (mask & KL_EVENT_WRITE) ev |= EPOLLOUT;
    if (kl_hup_wanted(mask))   ev |= EPOLLRDHUP;   /* the peer's FIN, never readable data */
    return ev;
}

int kl_event_add_builtin(KlEventLoop *loop, KlSocketHandle fd, KlEventMask mask, void *udata) {
    KlEpollState *st = loop->_backend;
    struct epoll_event ev = {
        .events = mask_to_epoll(mask),
        .data.ptr = udata,
    };
    return epoll_ctl(st->fd, EPOLL_CTL_ADD, fd, &ev);
}

int kl_event_mod_builtin(KlEventLoop *loop, KlSocketHandle fd, KlEventMask mask, void *udata) {
    KlEpollState *st = loop->_backend;
    struct epoll_event ev = {
        .events = mask_to_epoll(mask),
        .data.ptr = udata,
    };
    return epoll_ctl(st->fd, EPOLL_CTL_MOD, fd, &ev);
}

int kl_event_del_builtin(KlEventLoop *loop, KlSocketHandle fd) {
    KlEpollState *st = loop->_backend;
    return epoll_ctl(st->fd, EPOLL_CTL_DEL, fd, NULL);
}

int kl_event_wait_builtin(KlEventLoop *loop, KlEvent *out, int max, int timeout_ms) {
    KlEpollState *st = loop->_backend;
    struct epoll_event events[KL_EVENT_BATCH];
    int batch = max < KL_EVENT_BATCH ? max : KL_EVENT_BATCH;
    int n = epoll_wait(st->fd, events, batch, timeout_ms);
    if (n < 0) return errno == EINTR ? 0 : -1;   /* a signal interrupted the wait: an empty tick */

    int count = 0;
    for (int i = 0; i < n; i++) {
        uint32_t e = events[i].events;
        if (e & EPOLLRDHUP) {
            /* EPOLLRDHUP is reported only to a registration that asked for it, which only a hang-up
             * registration does (decided by interest, never by udata). RDHUP is the FIN; ERR, or HUP
             * (both directions shut, which only a reset does to a connection that has not shut its own
             * side down), is a failure. A TCP reset or error also shuts the receive side, so it always
             * carries RDHUP here (measured). */
            out[count].udata = events[i].data.ptr;
            out[count].ready = kl_hup_ready(1, e & EPOLLHUP, e & EPOLLERR, 1);
            count++;
            continue;
        }
        out[count].udata = events[i].data.ptr;
        out[count].ready = 0;
        if (e & (EPOLLIN | EPOLLHUP | EPOLLERR))
            out[count].ready |= KL_EVENT_READ;
        if (e & EPOLLOUT)
            out[count].ready |= KL_EVENT_WRITE;
        count++;
    }

    return count;
}

void kl_event_close_builtin(KlEventLoop *loop) {
    KlEpollState *st = loop->_backend;
    if (!st) return;                            /* idempotent */
    if (st->fd >= 0) close(st->fd);             /* close any descriptor, including 0 */
    kl_free(loop->alloc, st, sizeof(*st));
    loop->_backend = NULL;                      /* reset: resource released exactly once */
}

/* epoll is a readiness poller of native OS descriptors. */
unsigned kl_event_caps_builtin(const KlEventLoop *loop) {
    (void)loop;
    return KL_EVENT_CAP_READINESS | KL_EVENT_CAP_NATIVE_FD | KL_EVENT_CAP_HANGUP;
}

/* Readiness loop: the default POSIX provider works; nothing to auto-wire. */
const struct KlSocketProvider *kl_event_native_provider_builtin(const KlEventLoop *loop) {
    (void)loop;
    return NULL;
}

/* Every object type this file places in memory obtained from a KlAllocator. Kept at the end of
 * the file, with its include, so no line above moves (line numbers reach the code via assert). */
#include "alloc_align_internal.h"
KL_ALLOC_ALIGN_ASSERT_(KlEpollState);
