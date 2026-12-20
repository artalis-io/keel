/*
 * event_ctx_internal.h: INTERNAL substrate-private layouts for the event context.
 *
 * Holds the concrete definitions of KlWatcher and KlTimerEntry, which are opaque handles on the
 * public surface (forward-declared in <keel/event_ctx.h>). Include this ONLY from substrate
 * implementation TUs that manage the watcher list or timer heap (src/event_ctx.c, src/timer.c) and
 * from explicitly-justified white-box tests. No public header, protocol TU, or integration TU needs
 * these layouts: a watcher travels as a tagged pointer (LSB=1) resolved inside the substrate, and a
 * timer is referenced by its int64 id.
 */
#ifndef KEEL_SRC_EVENT_CTX_INTERNAL_H
#define KEEL_SRC_EVENT_CTX_INTERNAL_H

#include <keel/event_ctx.h>   /* KlWatcher/KlTimerEntry forward decls, KlWatcherFn, KlSocketHandle, KlEventMask */
#include <keel/timer.h>       /* KlTimerFn */
#include <stdint.h>

/* A registered FD watcher: heap-allocated, ctx-owned, singly linked. */
struct KlWatcher {
    KlSocketHandle fd;       /* Watched file descriptor */
    KlEventMask mask;        /* Event interest mask */
    /* 1 while a completion connect posted on fd may still report to this watcher: set by
     * kl_internal_comp_post_connect when the backend accepted the post (the node is the connect's tagged
     * udata), cleared when that KL_COMP_CONNECT is dispatched (before on_ready) and by
     * kl_watcher_del, which cancels the connect (kl_internal_comp_cancel) before it unlinks the node. */
    unsigned char connect_posted;
    KlWatcherFn on_ready;    /* Callback when FD is ready */
    void *user_data;         /* Opaque user pointer */
    struct KlWatcher *next;  /* Next watcher in the ctx-owned list */
    /* The registration's identity: a value from the ctx's counter, assigned when the node is
     * created, and again when an in-place upsert makes it detached (kl_internal_watcher_add_detached), so the
     * dispatch does not re-arm it (that upsert does not remove an existing backend registration, which
     * stays live); an ordinary upsert keeps it. A node allocated at a
     * freed node's address is a different registration and gets a different generation, so "same
     * address" never stands in for "same watcher" (the re-arm after a callback relies on this). */
    uint64_t gen;
};

/* Timer heap entry: stored in the KlEventCtx.timers min-heap array. */
struct KlTimerEntry {
    uint64_t  deadline_ms;   /* Absolute monotonic deadline. */
    KlTimerFn cb;            /* Callback invoked on expiry. */
    void     *user_data;     /* Opaque pointer passed to cb. */
    int64_t   id;            /* Monotonic timer ID. */
};

#if defined(KEEL_DEBUG) && !defined(KEEL_FREESTANDING)
/* KEEL_DEBUG only (event_ctx.c): how many times, process-wide, kl_watcher_del found that the event
 * backend did not confirm its removal (kl_event_del returned -1). Each one is also reported on
 * stderr. For tests; absent from a release build. keel__watcher_rearm_failures counts the same for
 * the dispatch re-arm after a watcher's callback (kl_watcher_rearm returned -1). */
int keel__watcher_del_failures(void);
int keel__watcher_rearm_failures(void);
#endif

#endif /* KEEL_SRC_EVENT_CTX_INTERNAL_H */
