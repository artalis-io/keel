/*
 * event_ctx.c: KlEventCtx lifecycle + the generic KlWatcher FD-callback API +
 * kl_event_ctx_run (the portable wait/dispatch or completion tick).
 *
 * The CLIENT-usable half of async.c: it references only the event/timer/socket-provider
 * seams (no KlHttpServer / KlHttpConn / connection state machine), so a completion HTTP
 * client can link it WITHOUT dragging in the server connection driver. The
 * server-side connection-suspension API (kl_async_suspend/complete/cancel) stays
 * in async.c, which references kl_internal_http_conn_on_writable / kl_internal_http_server_conn_release /
 * kl_internal_http_comp_resume: the exact server symbols that must not leak
 * into the freestanding client archive.
 */
#include <keel/event_ctx.h>
#include <keel/timer.h>
#include <stdint.h>
#include <limits.h>            /* INT_MAX: dispatch-depth overflow guard */
#ifndef KEEL_FREESTANDING
#include <assert.h>            /* debug precondition in kl_event_ctx_free (hosted only) */
#endif
#include "socket.h"        /* kl_socket_provider_has_cap + KL_SOCK_CAP_* (caps negotiation) */
#include "event_ctx_internal.h"  /* KlWatcher/KlTimerEntry layouts (opaque on the public surface) */
#include "event_caps.h"
#include "allocator_validate.h"   /* kl_allocator_ops_valid: valid-allocator gate */
#include "completion_io.h"   /* kl_internal_comp_run: the generic completion tick */
#include "completion.h"      /* kl_internal_comp_teardown_begin_raw */
#include "watcher_internal.h"   /* kl_internal_watcher_add_detached: completion connect */

/* ── Tagged pointer helpers ────────────────────────────────────────── */

static void *watcher_tag(const KlWatcher *w) {
    return (void *)((uintptr_t)w | 1);
}

/* ── KlEventCtx ───────────────────────────────────────────────────── */

int kl_event_ctx_init_ex(KlEventCtx *ctx, KlAllocator *alloc,
                         const KlEventProvider *event_provider) {
    /* A NULL allocator is invalid here (no documented default); so is a non-NULL one
     * missing a required op. Reject before storing ctx->alloc or allocating anything. */
    if (!ctx || !kl_allocator_ops_valid(alloc)) {
        if (ctx) ctx->last_error = KL_ERR_INVALID_ARG;
        return -1;
    }
    ctx->alloc = alloc;
    ctx->watchers = NULL;
    ctx->dispatch_dirty = 0;
    ctx->dispatch_depth = 0;          /* batch-dispatch reclamation */
    ctx->retired = NULL;
    ctx->watcher_gen = 0;
    ctx->rearming = 0;                /* set only around kl_watcher_rearm's kl_event_mod */
    ctx->last_error = KL_ERR_NONE;
    ctx->timers = NULL;
    ctx->timer_count = 0;
    ctx->timer_cap = 0;
    ctx->timer_next_id = 0;
    ctx->sockets = NULL;              /* POSIX by default (internal seam) */
    ctx->comp_conn_dispatch = NULL;   /* set by the server on its completion path */
    ctx->loop.alloc = alloc;
    ctx->loop.ops = NULL;             /* set by kl_event_init[_provider] below */
    /* A runtime provider (e.g. lwIP) supplies its own event backend; NULL uses
     * the compiled-in default. Both leave the rest of the ctx identical. */
    /* A malformed event provider (a required op is NULL) is bad input, distinct from
     * a complete provider whose init() fails: report it as KL_ERR_INVALID_ARG before
     * any slot is touched. A NULL ops table means "use the compiled-in default"
     * (handled inside kl_event_init_provider), not malformed. */
    if (event_provider && event_provider->ops &&
        !kl_event_ops_required_valid(event_provider->ops)) {
        ctx->last_error = KL_ERR_INVALID_ARG;
        return -1;
    }
    int r = event_provider ? kl_event_init_provider(&ctx->loop, event_provider)
                           : kl_event_init(&ctx->loop);
    if (r < 0) {
        ctx->last_error = KL_ERR_EVENT_INIT;
        return -1;
    }
    return 0;
}

int kl_event_ctx_init(KlEventCtx *ctx, KlAllocator *alloc) {
    return kl_event_ctx_init_ex(ctx, alloc, NULL);
}

void kl_event_ctx_teardown_begin(KlEventCtx *ctx) {
    if (!ctx || !ctx->loop._backend) return;
    if (kl_internal_event_caps(&ctx->loop) & KL_EVENT_CAP_COMPLETION)
        kl_internal_comp_teardown_begin_raw(ctx);
}

void kl_event_ctx_free(KlEventCtx *ctx) {
    if (!ctx) return;
    /* Freeing a ctx DURING batch dispatch is a CALLER BUG; captured events on the live
     * dispatch stack may still reference retired nodes. Precondition: dispatch_depth == 0. Assert
     * loudly in hosted debug builds; in non-assert (and freestanding) builds FAIL CLOSED; return
     * before touching anything, so a precondition violation does not leave a partially destroyed
     * context (timers/watchers freed, loop closed, retired leaked). Checked FIRST, before any free. */
#ifndef KEEL_FREESTANDING
    assert(ctx->dispatch_depth == 0);
#endif
    if (ctx->dispatch_depth != 0)
        return;
    kl_event_ctx_teardown_begin(ctx);   /* idempotent: a free that began it already is unaffected */

    if (ctx->timers)
        kl_free(ctx->alloc, ctx->timers,
                (size_t)ctx->timer_cap * sizeof(KlTimerEntry));
    ctx->timers = NULL;
    ctx->timer_count = 0;
    ctx->timer_cap = 0;
    /* At depth 0 the retired list is normally already empty (drained when the outermost bracket
     * closed); defensively reclaim any stragglers. */
    while (ctx->retired) {
        KlWatcher *w = ctx->retired;
        ctx->retired = w->next;
        kl_free(ctx->alloc, w, sizeof(KlWatcher));
    }
    while (ctx->watchers) {
        KlWatcher *w = ctx->watchers;
        ctx->watchers = w->next;
        kl_event_del(&ctx->loop, w->fd);
        kl_free(ctx->alloc, w, sizeof(KlWatcher));
    }
    kl_event_close(&ctx->loop);
}

/* Negotiate an event loop against a socket provider. Pure over the
 * two axes (event model × handle domain), taking the loop caps explicitly so it is
 * unit-testable without a real backend. Reads only capability bits, never
 * crosses the socket↔event seam. A NULL provider is the built-in POSIX default. */
int kl_internal_caps_compatible(unsigned ev_caps, const struct KlSocketProvider *sockets) {
    if (ev_caps & KL_EVENT_CAP_COMPLETION) {
        /* Completion model: the provider must route I/O through the
         * loop's overlapped submit path rather than synchronous send/recv. Also reject it
         * fail-loud when the completion axis was compiled out (KEEL_NO_COMPLETION): the
         * driver/dispatch are absent, so a completion loop cannot be driven. Keeps that
         * build knob out of the shared negotiation; the axis TU reports its presence. */
        if (!kl_internal_completion_axis_available()) return 0;
        return kl_socket_provider_has_cap(sockets, KL_SOCK_CAP_OVERLAPPED);
    }
    /* Readiness model (shipped): provider exposes native fds AND the loop is a
     * native-fd readiness poller. */
    int provider_native = kl_socket_provider_has_cap(sockets, KL_SOCK_CAP_NATIVE_FD);
    int loop_watches_fds =
        (ev_caps & (KL_EVENT_CAP_READINESS | KL_EVENT_CAP_NATIVE_FD)) ==
        (KL_EVENT_CAP_READINESS | KL_EVENT_CAP_NATIVE_FD);
    return provider_native && loop_watches_fds;
}

/* Negotiate the ctx's event loop against its socket provider. The
 * neutral meeting point: this ctx already holds both the loop and the provider, so
 * the socket seam and the event axis stay decoupled. Rejects an incoherent
 * pairing here rather than failing obscurely at kl_event_add. */
int kl_internal_event_ctx_sockets_compatible(const struct KlEventCtx *ctx) {
    if (!ctx) return 0;
    return kl_internal_caps_compatible(kl_internal_event_caps(&ctx->loop), ctx->sockets);
}

/* ── KlWatcher ─────────────────────────────────────────────────────── */

int kl_watcher_add(KlEventCtx *ctx, KlSocketHandle fd, KlEventMask mask,
                   KlWatcherFn on_ready, void *user_data)
{
    if (!ctx || !kl_handle_valid(fd) || !on_ready) return -1;

    /* Idempotent: if fd is already watched, update the existing watcher in
     * place rather than prepending a duplicate node.  A duplicate would
     * orphan the first node (leaked, never dispatched) on backends whose
     * kl_event_add tolerates re-add (kqueue, poll).  Mirrors the event_poll
     * upsert semantics. */
    for (KlWatcher *e = ctx->watchers; e; e = e->next) {
        if (e->fd == fd) {
            ctx->dispatch_dirty = 1;  /* suppress auto-rearm if in a callback */
            /* The node takes the new binding only once the backend has accepted the new interest. A
             * refused upsert leaves the previous registration whole: callback, user_data and mask in
             * the node, and the backend's interest as it was (each backend's kl_event_mod changes
             * nothing when it fails; event_ctx.h). The new user_data is not retained. The backend
             * cannot call back into the ctx, so nothing observes the node between the two steps. */
            if (kl_event_mod(&ctx->loop, fd, mask, watcher_tag(e)) < 0)
                return -1;
            e->mask = mask;
            e->on_ready = on_ready;
            e->user_data = user_data;
            return 0;
        }
    }

    KlAllocator *a = ctx->alloc;
    KlWatcher *w = kl_malloc(a, sizeof(KlWatcher));
    if (!w) return -1;

    w->fd = fd;
    w->mask = mask;
    w->connect_posted = 0;
    w->on_ready = on_ready;
    w->user_data = user_data;
    w->gen = ++ctx->watcher_gen;   /* a new registration, whatever address it reuses */
    w->next = ctx->watchers;
    ctx->watchers = w;

    if (kl_event_add(&ctx->loop, fd, mask, watcher_tag(w)) < 0) {
        /* A refused add leaves no registration in any backend (kqueue rolls back the filters it
         * created; IOCP leaves at most a probe marked removed, which is never reported), so no event
         * can name this node, and it is freed at once even inside a dispatch bracket. */
        ctx->watchers = w->next;
        kl_free(a, w, sizeof(KlWatcher));
        return -1;
    }

    return 0;
}

/* Detached watcher: the ctx-owned node without a kl_event_add. See watcher_internal.h.
 * The mask is stored (KL_EVENT_WRITE: the connect result) but no readiness watch is armed;
 * the completion connect fires the tagged pointer directly. A later kl_watcher_mod arms the
 * real readiness relay for the send/recv phase. Idempotent per fd. */
void *kl_internal_watcher_add_detached(KlEventCtx *ctx, KlSocketHandle fd,
                              KlWatcherFn on_ready, void *user_data)
{
    if (!ctx || !kl_handle_valid(fd) || !on_ready) return NULL;

    for (KlWatcher *e = ctx->watchers; e; e = e->next) {
        if (e->fd == fd) {
            e->mask = KL_EVENT_WRITE;
            e->on_ready = on_ready;
            e->user_data = user_data;
            e->gen = ++ctx->watcher_gen;   /* now detached: not the registration a dispatch re-arms */
            return watcher_tag(e);
        }
    }

    KlAllocator *a = ctx->alloc;
    KlWatcher *w = kl_malloc(a, sizeof(KlWatcher));
    if (!w) return NULL;

    w->fd = fd;
    w->mask = KL_EVENT_WRITE;
    w->connect_posted = 0;
    w->on_ready = on_ready;
    w->user_data = user_data;
    w->gen = ++ctx->watcher_gen;   /* a new registration, whatever address it reuses */
    w->next = ctx->watchers;
    ctx->watchers = w;
    return watcher_tag(w);
}

int kl_watcher_mod(KlEventCtx *ctx, KlSocketHandle fd, KlEventMask mask) {
    if (!ctx || !kl_handle_valid(fd)) return -1;

    KlWatcher *w = ctx->watchers;
    while (w && w->fd != fd) w = w->next;
    if (!w) return -1;

    ctx->dispatch_dirty = 1;  /* suppress auto-rearm in kl_event_dispatch */
    /* The node's mask changes only once the backend has accepted it. A refused change keeps the
     * previous interest in the node and in the backend, so the dispatch re-arm after a callback (which
     * re-arms w->mask) re-installs the interest that is still registered, never the refused one. */
    if (kl_event_mod(&ctx->loop, fd, mask, watcher_tag(w)) < 0)
        return -1;
    w->mask = mask;
    return 0;
}

int kl_watcher_rearm(KlEventCtx *ctx, KlSocketHandle fd) {
    if (!ctx || !kl_handle_valid(fd)) return -1;

    const KlWatcher *w = ctx->watchers;
    while (w && w->fd != fd) w = w->next;
    if (!w) return 0;  /* removed during callback: safe no-op */

    ctx->rearming = 1;   /* a repeat of the registration, not a new one (see KlEventCtx.rearming) */
    int r = kl_event_mod(&ctx->loop, fd, w->mask, watcher_tag(w));
    ctx->rearming = 0;
    return r;
}

/* ── KEEL_DEBUG: a backend removal that kl_watcher_del could not confirm ──
 * kl_watcher_del removes the watcher whatever kl_event_del reports (event_ctx.h). Through the public
 * API, a refused removal means a caller breach: the descriptor was closed before its watcher was
 * deleted (epoll and kqueue refuse the removal). On epoll a registration may survive, while the
 * open file lives on under another descriptor, and report spuriously to a later watcher. Only a
 * backend that reports the refusal triggers this (epoll, kqueue); poll, Windows select() and the
 * completion backends return 0 for a close before delete, so it is not a general breach detector.
 * A debug build says so on stderr and counts it; it does not abort, because a -1 is
 * not always a breach: a readiness backend also returns -1 for a handle it holds no registration
 * for (a detached watcher on a readiness loop, which only white-box tests create; on kqueue, a
 * watcher added with an empty interest mask). Nothing is recovered. A release (or freestanding)
 * build compiles this to nothing. */
#if defined(KEEL_DEBUG) && !defined(KEEL_FREESTANDING)
#include <stdio.h>
#include "kl_atomic.h"
static int watcher_del_failures;
int keel__watcher_del_failures(void) { return kl_atomic_load_int(&watcher_del_failures); }
static void watcher_del_failed(KlSocketHandle fd, KlEventMask mask) {
    int n;
    do {
        n = kl_atomic_load_int(&watcher_del_failures);
    } while (n < INT_MAX && !kl_atomic_cas_int(&watcher_del_failures, n, n + 1));
    fprintf(stderr, "keel: KEEL_DEBUG: kl_watcher_del: the event backend refused to remove handle "
                    "%lld (interest %d); was it closed before its watcher was deleted? The watcher "
                    "is removed; on epoll a registration may survive if the open file lives on.\n",
            (long long)fd, (int)mask);
}
#define WATCHER_DEL_FAILED(fd, mask) watcher_del_failed((fd), (mask))
/* The dispatch re-arm after a callback, refused by the backend: the watcher stays linked but its
 * interest may no longer be armed. Through the public API this is:
 *  - a caller breach (the descriptor was closed in the callback without kl_watcher_del);
 *  - an allocation failure on the first arm of a detached watcher's relay (pollcomp, IOCP, io_uring);
 *  - on io_uring, a detached watcher's first arm that finds no SQE (a new watch is not deferred), or
 *    an idle arm with no SQE once kl_event_ctx_teardown_begin has run. Any other io_uring re-arm that
 *    finds no SQE is deferred to a later drain, not failed (event_iouring.c).
 * Reported and counted like a refused removal; not fatal. */
static int watcher_rearm_failures;
int keel__watcher_rearm_failures(void) { return kl_atomic_load_int(&watcher_rearm_failures); }
static void watcher_rearm_failed(KlSocketHandle fd, KlEventMask mask) {
    int n;
    do {
        n = kl_atomic_load_int(&watcher_rearm_failures);
    } while (n < INT_MAX && !kl_atomic_cas_int(&watcher_rearm_failures, n, n + 1));
    fprintf(stderr, "keel: KEEL_DEBUG: the event backend refused to re-arm handle %lld (interest %d) "
                    "after its watcher's callback; the watcher stays linked and may not be armed.\n",
            (long long)fd, (int)mask);
}
#define WATCHER_REARM_FAILED(fd, mask) watcher_rearm_failed((fd), (mask))
#else
#define WATCHER_DEL_FAILED(fd, mask) ((void)0)
#define WATCHER_REARM_FAILED(fd, mask) ((void)0)
#endif

void kl_watcher_del(KlEventCtx *ctx, KlSocketHandle fd) {
    if (!ctx || !kl_handle_valid(fd)) return;

    KlAllocator *a = ctx->alloc;
    KlWatcher **pp = &ctx->watchers;
    while (*pp) {
        if ((*pp)->fd == fd) {
            KlWatcher *w = *pp;
            /* A completion connect posted on fd that has not reported yet still names this node
             * (its tagged udata). Cancel it first, while the node is linked and fd still open:
             * after the cancel no drain surfaces that connect (KlCompletionOps.cancel), so no later
             * watcher at this address can receive it. The cancel invokes no callback and does not
             * re-enter the ctx (a provider assumption, completion.h), so pp stays valid. */
            if (w->connect_posted) {
                w->connect_posted = 0;
                kl_internal_comp_cancel(ctx, fd);
            }
            *pp = w->next;
            if (kl_event_del(&ctx->loop, fd) < 0)
                WATCHER_DEL_FAILED(fd, w->mask);   /* KEEL_DEBUG only; removed regardless */
            if (ctx->dispatch_depth > 0) {
                /* Deleted DURING a batch; defer the free so this node's address cannot be
                 * reused by a mid-batch kl_watcher_add before the batch's remaining events are
                 * dispatched (that reuse would let a stale event's pointer scan match the new
                 * watcher). Thread onto `retired` via the node's own next link; reclaimed when the
                 * outermost dispatch bracket closes. */
                w->next = ctx->retired;
                ctx->retired = w;
            } else {
                kl_free(a, w, sizeof(KlWatcher));
            }
            ctx->dispatch_dirty = 1;  /* suppress auto-rearm */
            return;
        }
        pp = &(*pp)->next;
    }
}

/* ── batch-dispatch reclamation (watcher pointer-reuse ABA remedy) ─── */

/* Free every watcher node deferred during a batch (chained through KlWatcher.next). */
static void kl_ctx_reclaim_retired(KlEventCtx *ctx) {
    while (ctx->retired) {
        KlWatcher *w = ctx->retired;
        ctx->retired = w->next;
        kl_free(ctx->alloc, w, sizeof(KlWatcher));
    }
}

/* Returns 0 on success (batch may be dispatched), -1 if the maximum nesting depth is reached
 * (pathological/unbalanced nesting). On -1 the caller MUST NOT dispatch the batch and MUST NOT call
 * kl_event_ctx_dispatch_end (the depth was not incremented). Guards against signed-overflow UB. */
int kl_event_ctx_dispatch_begin(KlEventCtx *ctx) {
    if (!ctx) return -1;
    if (ctx->dispatch_depth == INT_MAX) return -1;   /* refuse to overflow; do not dispatch */
    ctx->dispatch_depth++;
    return 0;
}

void kl_event_ctx_dispatch_end(KlEventCtx *ctx) {
    if (!ctx || ctx->dispatch_depth == 0) return;   /* underflow guard: an unmatched end is a no-op */
    if (--ctx->dispatch_depth == 0)                 /* reclaim only when the OUTERMOST bracket closes */
        kl_ctx_reclaim_retired(ctx);
}

/* ── kl_event_ctx_run ──────────────────────────────────────────────── */

#define KL_CTX_STACK_EVENTS 64

int kl_event_ctx_run(KlEventCtx *ctx, int max_events, int timeout_ms) {
    if (!ctx || max_events <= 0) return -1;

    /* Clamp timeout to next timer deadline */
    timeout_ms = kl_timer_next_timeout(ctx, timeout_ms);

    /* Completion loop: drive the generic completion tick instead of the
     * readiness wait/dispatch, so standalone consumers (UDP/DNS) run on a
     * completion loop too. Dead on readiness backends (none advertise COMPLETION),
     * so the path below is unchanged there (byte-identical). */
    if (kl_internal_event_caps(&ctx->loop) & KL_EVENT_CAP_COMPLETION)
        return kl_internal_comp_run(ctx, max_events, timeout_ms);

    KlEvent stack_buf[KL_CTX_STACK_EVENTS];
    KlEvent *events = stack_buf;

    if (max_events > KL_CTX_STACK_EVENTS) {
        if ((size_t)max_events > SIZE_MAX / sizeof(KlEvent)) return -1;
        events = kl_malloc(ctx->alloc, (size_t)max_events * sizeof(KlEvent));
        if (!events) return -1;
    }

    /* Open the batch bracket BEFORE kl_event_wait so the whole acquire→dispatch→cleanup
     * window is covered and an overflow refusal consumes no events. begin → wait → dispatch →
     * cleanup → end on every exit. */
    if (kl_event_ctx_dispatch_begin(ctx) < 0) {
        if (events != stack_buf)
            kl_free(ctx->alloc, events, (size_t)max_events * sizeof(KlEvent));
        return -1;   /* consumes no events (no wait yet) */
    }

    int n = kl_event_wait(&ctx->loop, events, max_events, timeout_ms);
    if (n > 0) {
        for (int i = 0; i < n; i++)
            kl_event_dispatch(ctx, &events[i]);
    }

    if (events != stack_buf)
        kl_free(ctx->alloc, events, (size_t)max_events * sizeof(KlEvent));

    kl_event_ctx_dispatch_end(ctx);   /* end after cleanup: reclaims deferred watcher nodes */

    /* Fire expired timers */
    kl_timer_fire(ctx);

    return n < 0 ? -1 : n;
}

KlEventLoop *kl_event_ctx_loop(KlEventCtx *ctx) {
    return ctx ? &ctx->loop : NULL;
}

const KlEventLoop *kl_event_ctx_loop_const(const KlEventCtx *ctx) {
    return ctx ? &ctx->loop : NULL;
}

/* kl_event_dispatch's watcher case, and a completion connect's (`connect`: clear the watcher's
 * posted connect once it is found live, before on_ready). */
static void dispatch_watcher(KlEventCtx *ctx, KlWatcher *w, KlEventMask ready, int connect) {
    /* A prior event in the SAME drain batch may already have freed this watcher (see the
     * kl_event_dispatch batch contract). Confirm the node is still linked by pointer identity
     * before touching it; NEVER dereference a possibly-freed node. */
    int w_live = 0;
    for (const KlWatcher *it = ctx->watchers; it; it = it->next)
        if (it == w) { w_live = 1; break; }
    if (!w_live)
        return;  /* watcher retired earlier in this batch; stale event, consumed */
    if (connect)
        w->connect_posted = 0;   /* the connect has reported: nothing left for kl_watcher_del to cancel */
    KlSocketHandle wfd = w->fd;   /* full handle width: intptr_t, NOT int; a completion backend
                                   * whose handle is a pointer (lwip-raw: a tcp_pcb*) would be
                                   * truncated + sign-extended by an int, breaking watcher rearm. */
    const KlEventMask mask_before = w->mask;
    const uint64_t gen = w->gen;
    ctx->dispatch_dirty = 0;
    w->on_ready(wfd, ready, w->user_data);  /* may kl_watcher_del/add/mod (sets dispatch_dirty) */
    /* Re-arm the SAME registration that was dispatched, and only if the callback neither removed it
     * nor changed its interest (kl_watcher_mod / an upsert re-arm by themselves). Adding or removing
     * OTHER watchers must not suppress it: a one-shot backend (io_uring's POLL_ADD) would then never
     * watch this fd again (a thread-pool wakeup whose done_fn completes a suspended op, which removes
     * that connection's hang-up watcher, is exactly that case). Identity is the node's address AND
     * its generation: the callback may have freed the node and a new watcher, even on the same fd with
     * the same mask, may occupy that address; it is a different registration and is not re-armed
     * here. The node is found by pointer comparison before anything in it is read. */
    const KlWatcher *same = NULL;
    for (const KlWatcher *it = ctx->watchers; it; it = it->next)
        if (it == w) { same = it; break; }
    /* A refused re-arm is not silent in a KEEL_DEBUG build. Release builds have nothing to recover
     * with: what can refuse it is listed at WATCHER_REARM_FAILED. */
    if (same && same->gen == gen && same->mask == mask_before && kl_watcher_rearm(ctx, wfd) < 0)
        WATCHER_REARM_FAILED(wfd, mask_before);
}

void keel__event_dispatch_watcher(KlEventCtx *ctx, void *watcher, KlEventMask ready) {
    dispatch_watcher(ctx, watcher, ready, 0);
}

void keel__event_dispatch_connect(KlEventCtx *ctx, const void *watcher_udata, KlEventMask ready) {
    uintptr_t tag = (uintptr_t)watcher_udata;
    if (!(tag & 1))
        return;   /* not a watcher tag: nothing to dispatch (kl_event_dispatch's return 0) */
    dispatch_watcher(ctx, (KlWatcher *)(tag & ~(uintptr_t)1), ready, 1);
}

void keel__watcher_connect_posted(KlEventCtx *ctx, const void *watcher_udata) {
    uintptr_t tag = (uintptr_t)watcher_udata;
    if (!ctx || !(tag & 1))
        return;
    const KlWatcher *target = (const KlWatcher *)(tag & ~(uintptr_t)1);
    for (KlWatcher *it = ctx->watchers; it; it = it->next)
        if (it == target) { it->connect_posted = 1; return; }
}

/* Every object type this file places in memory obtained from a KlAllocator. */
KL_STATIC_ASSERT_ALLOC_ALIGN(KlEvent);
KL_STATIC_ASSERT_ALLOC_ALIGN(KlTimerEntry);
KL_STATIC_ASSERT_ALLOC_ALIGN(KlWatcher);

/* watcher_tag sets bit 0 of a KlWatcher pointer, so the watcher must be at least 2-aligned. */
_Static_assert(_Alignof(KlWatcher) >= 2, "watcher pointers carry a tag in bit 0");
