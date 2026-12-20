#ifndef KEEL_EVENT_CTX_H
#define KEEL_EVENT_CTX_H

#include <keel/allocator.h>
#include <keel/error.h>
#include <keel/event.h>
#include <keel/handle.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif


/* ── KlWatcher: generic FD callback ──────────────────────────────── */

/**
 * @brief Callback invoked when a watched FD becomes ready.
 * @param fd     File descriptor that fired.
 * @param ready  Bitmask of ready events (KL_EVENT_READ, KL_EVENT_WRITE).
 * @param user_data Opaque pointer passed to kl_watcher_add.
 */
typedef void (*KlWatcherFn)(KlSocketHandle fd, KlEventMask ready, void *user_data);

/**
 * @brief A registered FD watcher: an opaque, heap-allocated, ctx-owned handle.
 *
 * The layout is private to the substrate (src/event_ctx_internal.h); callers never construct or read
 * one. kl_watcher_add() returns int and the watcher travels as a tagged pointer resolved inside the
 * substrate (see kl_event_dispatch), so no consumer needs the fields.
 */
typedef struct KlWatcher KlWatcher;

/* ── KlEventCtx: composable event loop + watcher context ────────── */

/** @brief Timer heap entry: opaque handle; layout private to the substrate
 *  (src/event_ctx_internal.h). Callers use the int64 id from kl_timer_add(). */
typedef struct KlTimerEntry KlTimerEntry;

/* Internal socket provider (src/socket.h). Carried as an opaque pointer so the
 * provider vtable stays internal; this is NOT the public provider-selection
 * API (that is a later phase). NULL selects the built-in POSIX path. */
struct KlSocketProvider;

/**
 * @brief Composable event loop context.
 *
 * Contains the platform event loop, allocator, and watcher list.
 * Embedded in KlHttpServer via composition. Can also be used standalone
 * (e.g. by KlHttpClient, KlThreadPool) without requiring a full server.
 */
typedef struct KlEventCtx {
    KlEventLoop loop;             /**< Platform event loop */
    KlAllocator *alloc;           /**< borrowed: must outlive ctx */
    KlWatcher *watchers;          /**< Head of ctx-owned watcher list */
    int dispatch_dirty;       /**< set by kl_watcher_add/mod/del (kept for compatibility; the re-arm after a callback now checks the dispatched watcher itself) */
    KlError last_error;       /**< diagnostic: set at point of return -1 */
    /* Timer heap */
    KlTimerEntry *timers;     /**< min-heap array (NULL until first add) */
    int timer_count;          /**< entries in heap */
    int timer_cap;            /**< allocated slots */
    int64_t timer_next_id;    /**< monotonic ID counter */
    /* Internal: socket provider for transports created on this ctx (opaque;
     * NULL = POSIX). Set by tests / future providers, not public API. */
    const struct KlSocketProvider *sockets;
    /* Internal completion-dispatch hook (opaque; set by the server when its features are used,
     * NULL otherwise). The completion loop routes the non-generic connection completion kinds through it
     * so a client-only build links neither the server nor the datagram stack. The event arg is a
     * const KlCompletionEvent* (opaque here, exactly as KlEventOps.completion). */
    void (*comp_conn_dispatch)(struct KlEventCtx *ctx, const void *ev);  /* ACCEPT/READ/WRITE → server */
    /* Watcher pointer-reuse ABA remedy. `dispatch_depth` counts nested
     * kl_event_ctx_dispatch_begin/end brackets; `retired` chains watcher nodes deleted DURING a
     * bracketed batch (threaded through KlWatcher.next), so a freed node's address cannot be reused
     * by a mid-batch kl_watcher_add before the batch's remaining events are dispatched. Reclaimed
     * when the outermost bracket closes (depth → 0). KlEventCtx's struct layout is INTERNAL and not
     * ABI-stable; embedders recompile when it changes. */
    int         dispatch_depth;
    KlWatcher  *retired;
    /* Watcher registration identity: the last generation handed to a new watcher node (see
     * KlWatcher.gen in event_ctx_internal.h). Monotonic per ctx. */
    uint64_t    watcher_gen;
    /* Set only while kl_watcher_rearm re-arms a registration unchanged (the dispatch re-arm after a
     * callback, or an explicit kl_watcher_rearm): a backend may treat that kl_event_mod as a repeat
     * of the registration rather than a new one (the IOCP engine then skips its handle check). */
    int         rearming;
    /* Datagram completions (DGRAM_RECV/DGRAM_SEND) are routed by each token's own KlCompLifeDispatchFn
     * (life->dispatch), not a ctx-global hook. */
} KlEventCtx;

/**
 * @brief Initialize an event context with the given allocator.
 * @param ctx   Event context to initialize.
 * @param alloc Allocator (borrowed, must outlive ctx).
 * @return 0 on success, -1 on failure.
 */
int  kl_event_ctx_init(KlEventCtx *ctx, KlAllocator *alloc);

/**
 * @brief Initialize an event context on a runtime event backend.
 *
 * Like kl_event_ctx_init, but installs @p event_provider (e.g. lwIP) as the
 * loop's backend instead of the compiled-in default. A NULL provider is
 * identical to kl_event_ctx_init. The provider must be paired with a compatible
 * socket provider (KlEventCtx.sockets / KlHttpServerConfig.sockets) that it can poll.
 *
 * @param ctx            Event context to initialize.
 * @param alloc          Allocator (borrowed, must outlive ctx).
 * @param event_provider Runtime event backend, or NULL for the default.
 * @return 0 on success, -1 on failure.
 */
int  kl_event_ctx_init_ex(KlEventCtx *ctx, KlAllocator *alloc,
                          const KlEventProvider *event_provider);

/**
 * @brief Free all watchers and timers and close the event loop.
 *
 * DELIVERS NO FURTHER CALLBACK to anything attached to the loop:
 *   - a pending timer is discarded without firing (even one already due);
 *   - a registered watcher is removed without its callback (even if its handle is already ready);
 *   - on a completion engine (IOCP / io_uring / pollcomp), every posted operation is cancelled
 *     without a terminal event (its memory reclaimed, or retained where stated below), so an object
 *     waiting on one never sees its on_data terminal, on_close, done callback or detachment.
 * On the readiness engines and pollcomp, everything the loop itself allocated is freed, and the free
 * leaves no registration or operation referencing an attached object's storage (each is removed, or
 * cancelled and dequeued, before the call returns). IOCP cancels every posted operation and frees
 * each one only after dequeuing its completion, so it never frees memory the kernel may still write
 * (a watch waiting to be re-armed owns no kernel I/O and is freed at once). That rule has two
 * consequences on IOCP (modeled in verification/tla/completion_retire, finding F1):
 *   - Deliberate retention of watch probes. A watcher's probe (a zero-byte receive that moves no
 *     data) posted on a handle value that Windows reused after a socket was closed without
 *     kl_watcher_del can complete on another loop's port, or on none (see kl_event_del in event.h).
 *     When nothing has been dequeued for about 2 s, or the port fails, AND every operation still
 *     outstanding is a watch probe (normally only such lost probes; after a port failure, any),
 *     the close stops waiting: it frees the loop's own state and closes the port, but keeps those
 *     probes' operation records allocated instead of freeing them, because the kernel may still
 *     write them and another loop may still dequeue one (it drops a foreign one untouched). A
 *     retained record is never dereferenced afterwards: the kernel writes only its OVERLAPPED, and
 *     another loop's drain reads only its owner tag. This is retention for memory safety, not an
 *     accidental leak. No caller memory is involved. The records stay allocated from the context's
 *     KlAllocator for the life of the process (an allocator torn down after the free defeats it),
 *     with no limit across repeated closes. Any
 *     dequeue restarts the 2 s budget, another loop's packet included, so the close gives up only
 *     once such foreign packets stop arriving on this port.
 *   - Unbounded wait for every other operation. A receive into an attached stream's or connection's
 *     buffer, a send, an accept, a connect, a datagram or a pipe operation completes on this loop's
 *     port, so the close waits for its completion with no time limit and never retains it. If such
 *     a completion never arrives, the call does not return. That includes a failed port: with a
 *     non-probe operation outstanding, the close retries the port forever. While any such operation
 *     is outstanding, outstanding probes are waited for too.
 * io_uring gives the same no-reference guarantee by its own means: it cancels every posted
 * operation and reaps each one's final completion before releasing anything, even when another
 * process still holds the ring. If that takes longer than one second, the loop keeps
 * the memory it owns, and the ring, for the life of the process instead of freeing them; that
 * includes a datagram receive buffer, which the operation's token reference keeps alive. Kept memory
 * stays allocated from the context's KlAllocator, so an allocator torn down after the free defeats
 * it. Each close that keeps memory this way keeps one ring descriptor plus that memory, with no limit
 * across repeated closes. It keeps waiting, however long, for a posted receive into an attached
 * stream's buffer. A fork()ed child that frees a loop it inherited retires nothing (the operations
 * are the parent's): its teardown does not queue, submit, cancel or reap on the shared ring, and it
 * closes its copy of the ring and frees its own memory. Running an inherited loop from a child is
 * unsupported. Driving it does nothing, so a confirmed-detachment close begun there (a KlDatagram's,
 * say) never reaches its close callback. Once teardown has begun (kl_event_ctx_teardown_begin, which
 * this free and kl_http_server_free call first), every submission from the child is refused,
 * including one from a callback the teardown runs. What the free cannot do
 * is finish those objects' lifecycles, which is why the order below is the caller's job.
 *
 * ORDER, the caller's side of the contract:
 *   1. Release every object built on this context first, each through its own close/free. For an
 *      object with a confirmed-detachment close (KlDatagram, a KlStream-based transport such as a
 *      KlPipeStream, KlListener and the pipe listener), drive the loop until its close callback
 *      has fired, because detachment needs the loop.
 *   2. Then call kl_event_ctx_free, and never from inside a callback the loop is dispatching (a
 *      debug build asserts; otherwise the call is refused and does nothing).
 *
 * After the free, calling into an object that was attached to this context is UNDEFINED, with these
 * exceptions:
 *   - kl_timer_cancel returns -1 (nothing is pending);
 *   - kl_watcher_del and kl_watcher_mod do nothing.
 * In particular, on a completion engine, closing a KlDatagram, destroying the built-in DNS resolver,
 * and cancelling or freeing an async HTTP client that is connecting or owns its resolver all reach the
 * released loop. The ctx storage itself may be re-initialised with kl_event_ctx_init.
 *
 * KlAsyncOp is different only because kl_http_server_free cancels every suspended op (on_cancel runs)
 * before it frees the server's own loop.
 *
 * Begins teardown itself (kl_event_ctx_teardown_begin) before releasing anything.
 */
void kl_event_ctx_free(KlEventCtx *ctx);

/**
 * @brief Mark the start of teardown on @p ctx: the loop decides whether this process owns it.
 *
 * Call it once the context itself is being torn down, before releasing the objects built on it and
 * ahead of any callback that teardown runs: not while the loop is meant to keep running.
 * kl_http_server_free and kl_event_ctx_free call it first themselves. An embedder that tears down
 * its own objects on a context one by one calls it before the first of them.
 *
 * What it does depends on the engine; readiness engines, IOCP and pollcomp do nothing. On io_uring:
 *   - In the process that owns the loop: nothing queued is dropped. A request queued but not yet
 *     handed to the kernel (a server's last response, say) is still submitted by the next drain, as
 *     are requests posted after this call. But teardown never flushes the queue on its own, except
 *     in the accept shutdown, which submits the queue only after it has neutered its queued accepts:
 *     once this call has run, a post or a watcher removal that finds the submission queue full fails
 *     or is deferred instead of submitting it, because the queue may hold requests whose descriptors
 *     the teardown has since closed. kl_event_ctx_free calls this again before it removes its
 *     watchers; what is still queued when the loop closes is never submitted.
 *   - In a child created with fork() (no exec), which shares the parent's ring: the loop compares
 *     the calling process with its owner, once, and refuses every later submission. A post, a
 *     cancel or a drain fails as an ordinary error, including one made from a callback the
 *     teardown runs (an on_cancel that writes). Without this, such a post would land in the ring
 *     the child shares with the parent and could run in the parent. The shared queue is left as it
 *     is.
 *
 * Remaining gap: a child that frees objects one by one without calling this first, and posts from
 * one of their callbacks before any teardown entry point of the loop has run, still reaches the
 * shared ring. kl_thread_pool_free does not call it (the pool may be freed while its loop runs on);
 * a thread pool cannot be freed in a forked child anyway, whose worker threads did not survive the
 * fork. Running an inherited loop from a child is unsupported in any case.
 *
 * Idempotent: calling it again, or freeing the context afterwards, is safe. NULL, or a context whose
 * loop is already closed: does nothing. Thread: the loop thread, like every other teardown call.
 */
void kl_event_ctx_teardown_begin(KlEventCtx *ctx);

/* ── Watcher API (operates on KlEventCtx, not KlHttpServer) ──────────── */

/**
 * @brief Register a file descriptor with the event loop.
 *
 * When the FD becomes ready (readable/writable per mask), on_ready is
 * called on the event loop thread.  The watcher is heap-allocated and
 * owned by the context; call kl_watcher_del to remove and free.
 *
 * If the FD is already watched on @p ctx, the existing watcher is updated in place (an upsert): its
 * interest becomes @p mask and its callback and user_data become @p on_ready and @p user_data. No
 * second watcher is created.
 *
 * On failure (-1):
 *   - a new watcher: none remains. No watcher is linked (a kl_watcher_del of the FD is a no-op), and
 *     the backend keeps no registration that can report: none at all, or, on IOCP, at most a probe
 *     already marked removed, which is retired without being reported.
 *   - an upsert: the previous registration is kept whole. The watcher keeps its old callback,
 *     user_data and interest, and the backend its previous interest; the next event goes to the old
 *     callback with the old user_data.
 *   - @p user_data is not retained either way: the caller still owns it and may free it at once.
 * No callback ever observes a partly applied change.
 *
 * Success (0) means the registration was accepted, not that the backend can report on the FD. A
 * descriptor that is not open, or that the backend cannot poll, is refused by epoll and kqueue but
 * accepted by others:
 *   - poll, lwIP sockets: nothing is reported for it;
 *   - io_uring: its poll request fails when the kernel processes it, and nothing is reported;
 *   - pollcomp: it is reported with an empty ready mask;
 *   - Windows select(): any valid handle value is accepted; a handle that is not a socket is found
 *     only by a later wait;
 *   - lwIP raw, UEFI: any handle is recorded.
 * On io_uring an accepted interest may also be armed later (see kl_watcher_mod).
 *
 * Residual limitations (the guarantees above assume the caller's side of kl_watcher_del: the FD
 * stays open while it is watched, and is deleted before it is closed):
 *   - kqueue, FD closed by another thread DURING the call: part of the change may fail, but closing
 *     a descriptor removes every filter on it, so no filter of the closed file survives; an upsert
 *     then fails with the registration gone rather than kept.
 *   - kqueue, FD closed EARLIER without kl_watcher_del and its number reused by another open file:
 *     the backend's record of which filters it registered no longer matches the kernel, so a
 *     refused change may leave a filter on the new file, reporting to the previous binding (the
 *     watcher's old callback and user_data).
 *   - io_uring in a child created with fork() (no exec): an add fails; a change or re-arm returns 0
 *     and has no effect (the ring is the parent's; see kl_event_ctx_teardown_begin).
 *
 * @return 0 on success, -1 on failure.
 */
int  kl_watcher_add(KlEventCtx *ctx, KlSocketHandle fd, KlEventMask mask,
                    KlWatcherFn on_ready, void *user_data);

/**
 * @brief Change the event interest mask for a registered watcher.
 *
 * On failure (-1) the previous interest is kept, in the watcher and in the backend: the watcher goes
 * on reporting what it reported before the call, and the re-arm after its callback re-installs that
 * interest, never the refused one. Callback and user_data are untouched.
 *
 * Success (0) means the change was accepted, not always that it is in effect:
 *   - io_uring, watcher with no poll in flight (inside its own callback, typically), no submission
 *     slot free: the arm is DEFERRED. The first later drain that obtains a slot posts it, once,
 *     before that drain waits; the watcher reports nothing in between. The re-arm after a callback
 *     (kl_watcher_rearm) is deferred the same way. Once kl_event_ctx_teardown_begin has run, such a
 *     change fails instead (-1, previous interest kept), and an arm still deferred is dropped: the
 *     watcher stays linked and reports nothing until it is deleted.
 *   - io_uring, watcher with a poll in flight: the change is a poll update, applied asynchronously
 *     when the kernel processes it (kernel 5.13 and later). An older kernel refuses the update after
 *     the call has returned 0, and the poll keeps its old interest until it fires.
 *   - IOCP, watcher with no probe in flight: 0 also when its probe could not be posted and will be
 *     retried by a later drain (no buffers or memory for now), when the handle names no socket (the
 *     watch is orphaned and reports nothing: a close-before-delete breach), or when the socket is in
 *     error (reported on every drain).
 *   - the same residual limitations as kl_watcher_add (kqueue breaches, io_uring after fork()).
 *
 * @return 0 on success, -1 if the FD is not watched or the backend refused the change.
 */
int  kl_watcher_mod(KlEventCtx *ctx, KlSocketHandle fd, KlEventMask mask);

/**
 * @brief Remove a watcher and deregister its FD from the event loop.
 *
 * A watcher is identified by (ctx, fd). The removal is logical at once and does not depend on the
 * backend: the watcher is unlinked from @p ctx whatever kl_event_del reports (its result is not
 * returned). From the moment this returns:
 *   - its callback is never invoked again, including for events of the batch being dispatched that
 *     were drained before the removal (they are discarded);
 *   - its storage is released at once, or, when the call is made during a bracketed batch
 *     (inside a callback that Keel's own loops dispatch, or anywhere within a
 *     kl_event_ctx_dispatch_begin/_end bracket), when the outermost bracket closes; it is never
 *     dereferenced after the removal, and within a bracketed batch no watcher added later in it can
 *     reuse it. An external dispatcher that calls kl_event_dispatch without the bracket gets the
 *     immediate free (see the BATCH CONTRACT at kl_event_dispatch below);
 *   - the backend registration is gone, or the backend retires it itself (the provider requirement
 *     at kl_event_del);
 *   - kl_watcher_del cancels a connect posted on the fd: on a completion engine, a connect posted on
 *     the FD (KlCompletionOps.post_connect, reported to a detached watcher) that has not reported
 *     yet is cancelled by the completion engine, once, before the watcher is unlinked,
 *     so it is never reported afterwards, to this watcher or to a later one at its storage.
 * The first two hold even when the backend removal fails.
 *
 * Through the public API, a failed backend removal that can leave a registration behind arises only
 * from a caller breach: the FD was closed before this call, or, on epoll, its open file is kept
 * alive under another descriptor. (A backend also fails a removal when it holds nothing for the FD,
 * as kqueue does for a watcher added with an empty interest mask; nothing is left behind then.) A
 * registration left behind may still report. Keel has no recovery for it: those reports
 * are dropped while no watcher occupies the removed watcher's storage, and once a later watcher
 * reuses that storage they arrive as spurious readiness for the new watcher, with its own FD and
 * user_data. A KEEL_DEBUG build reports each failed removal (see kl_watcher_del in event_ctx.c).
 * That report fires only where the backend reports the refusal (epoll, kqueue); poll, Windows
 * select() and the completion backends return 0 for a close before delete, so it is not a general
 * breach detector.
 *
 * The caller's side:
 *   - delete while the FD is still open, and before closing it;
 *   - do not rely on closing the number to end a registration while the open file lives on under
 *     another descriptor (dup, fork, descriptor passing): on epoll the registration belongs to the
 *     open file, so delete first;
 *   - treat readiness as a hint: a callback tolerates a report with nothing to do (a read or write
 *     that would block).
 * The per-backend consequences of closing a watched FD without this call are at kl_event_del.
 */
void kl_watcher_del(KlEventCtx *ctx, KlSocketHandle fd);

/**
 * @brief Re-arm a watcher after its callback fires.
 *
 * Required for one-shot backends (io_uring POLL_ADD).  Safe no-op if
 * the watcher was removed during the callback.  On persistent backends
 * (epoll, kqueue) this is a harmless re-register.  It re-arms the watcher's current interest; on
 * io_uring a re-arm that finds no submission slot is deferred to a later drain and returns 0 (see
 * kl_watcher_mod).  -1 means the backend refused. Through the public API:
 *   - a FD closed before its watcher was deleted (a caller breach);
 *   - an allocation failure on the first arm of a completion connect's watcher (pollcomp, IOCP,
 *     io_uring);
 *   - io_uring: that first arm finding no submission slot (a new watch is not deferred), or a re-arm
 *     with no slot once kl_event_ctx_teardown_begin has run.
 */
int  kl_watcher_rearm(KlEventCtx *ctx, KlSocketHandle fd);

/* ── Dispatch helpers ─────────────────────────────────────────────── */

/**
 * @brief Dispatch a single event if it is a watcher (tagged pointer).
 *
 * Checks the LSB tag on event->udata.  If set, unmasks the KlWatcher*,
 * calls on_ready, re-arms for one-shot backends, and returns 1.
 * If the tag is clear (connection, listen socket, etc.) returns 0;
 * the caller handles it.
 *
 * BATCH CONTRACT (watcher ABA safety). A single kl_event_dispatch call (one event, not part
 * of a drained batch) is always safe: a watcher deleted in its callback is freed immediately (no
 * sibling event can reference it). A caller that drains MULTIPLE events (kl_event_wait /
 * a completion drain) and dispatches them one-by-one MUST bracket the dispatch loop with
 * kl_event_ctx_dispatch_begin/end. The bracket defers freeing of watchers deleted mid-batch until
 * the batch ends, so a deleted node's address cannot be reused by a mid-batch kl_watcher_add and
 * then matched by a later stale event's pointer scan (which would misdeliver it to the new watcher).
 * Keel's own loops (kl_event_ctx_run, the completion loop, the server readiness loop) do this internally;
 * external custom batch dispatchers are responsible for the brackets.
 *
 * @return 1 if a watcher was dispatched, 0 otherwise.
 */
/*
 * INTERNAL link-support symbol, NOT application API. Required only by the kl_event_dispatch() inline
 * below: it handles the watcher case, which needs the opaque KlWatcher layout, so the inline stays
 * layout-free. The keel__ prefix marks it internal and keeps it out of the public API inventory; it
 * stays inside the extern "C" block so C++ consumers of the inline link to it correctly. @p watcher is
 * the unmasked tagged pointer; it performs the ABA validity walk, invokes on_ready, and re-arms (a
 * stale/already-retired node is a no-op). Do not call it directly.
 */
void keel__event_dispatch_watcher(KlEventCtx *ctx, void *watcher, KlEventMask ready);

static inline int kl_event_dispatch(KlEventCtx *ctx, const KlEvent *event) {
    uintptr_t tag = (uintptr_t)event->udata;
    if (!(tag & 1))
        return 0;  /* not a watcher; caller handles (hot path stays inline, no call) */
    /* The watcher case needs the (opaque) KlWatcher layout, so it is handled by a real substrate
     * function; the unmasking is layout-free pointer arithmetic. */
    keel__event_dispatch_watcher(ctx, (void *)(tag & ~(uintptr_t)1), event->ready);
    return 1;
}

/**
 * @brief Open/close a batch-dispatch bracket (watcher ABA remedy).
 *
 * Bracket a loop that drains and dispatches multiple events. `begin` increments the nesting depth;
 * `end` decrements it and, when the OUTERMOST bracket closes (depth returns to 0), reclaims every
 * watcher node deleted during the batch. Nesting (a callback that runs its own tick) is supported;
 * reclamation happens only at depth 0. `end` guards against underflow (an unmatched end is a no-op).
 * A single unbatched kl_event_dispatch needs no bracket. See the kl_event_dispatch batch contract.
 *
 * `begin` RETURN CONTRACT: 0 on success (the batch may be dispatched); -1 if the maximum nesting
 * depth is reached (pathological/unbalanced nesting). On -1 the caller MUST NOT dispatch the batch
 * and MUST NOT call `end`; the depth was not incremented. This makes the increment overflow-safe.
 */
int  kl_event_ctx_dispatch_begin(KlEventCtx *ctx);
void kl_event_ctx_dispatch_end(KlEventCtx *ctx);

/**
 * @brief Run one tick of the event loop, dispatching all watcher events.
 *
 * Calls kl_event_wait, then kl_event_dispatch for each returned event.
 * Non-watcher events are silently skipped; this is intended for
 * standalone KlEventCtx usage (clients, thread pools) where all FDs
 * are watcher-owned.
 *
 * Uses a stack buffer for up to 64 events; heap-allocates via ctx->alloc
 * for larger requests.
 *
 * io_uring: a thread that submits work to a loop (by running it, or by freeing an object that
 * reaps its operations, such as kl_http_server_free) can later have its OWN blocking calls
 * interrupted with EINTR when that work completes. The kernel delivers a completion's task_work
 * to the thread that submitted the request and wakes it if it is asleep; a blocking call there,
 * for example a recv on a socket with SO_RCVTIMEO, then returns EINTR instead of restarting.
 * IORING_SETUP_COOP_TASKRUN does not prevent this (it skips only the kick to a running thread),
 * and DEFER_TASKRUN would require one thread to do every submission. As POSIX requires anyway,
 * retry a blocking call that fails with EINTR. Other backends do not interrupt the caller.
 *
 * @param ctx        Event context (loop + allocator + watchers).
 * @param max_events Maximum events to process per tick.
 * @param timeout_ms Timeout in milliseconds (-1 for infinite).
 * @return Number of events returned by kl_event_wait, or -1 on error.
 */
int kl_event_ctx_run(KlEventCtx *ctx, int max_events, int timeout_ms);

/**
 * @brief Borrowed accessor for the context's embedded event loop.
 *
 * Returns a pointer to the `KlEventLoop` owned by @p ctx, for the lower-level event API that
 * operates on a `KlEventLoop *` (for example `kl_event_add()`, `kl_event_mod()` and `kl_event_wait()`),
 * which `kl_event_ctx_run()` does not replace. Prefer this accessor over reaching into `ctx->loop`,
 * whose name and placement are not a stable contract.
 *
 * Ownership: borrowed; the loop is owned by @p ctx, so the caller must not free it or use it after
 * `kl_event_ctx_free(ctx)`. Lifetime: valid while @p ctx is initialized. Mutability: the returned
 * loop is live and driven by the context; the caller may pass it to the event API but must not
 * re-init or close it. NULL: returns NULL when @p ctx is NULL (deterministic).
 */
KlEventLoop       *kl_event_ctx_loop(KlEventCtx *ctx);
const KlEventLoop *kl_event_ctx_loop_const(const KlEventCtx *ctx);

#ifdef __cplusplus
}
#endif

#endif
