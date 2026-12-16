#ifndef KEEL_THREAD_POOL_H
#define KEEL_THREAD_POOL_H

#include <keel/allocator.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif


typedef struct KlEventCtx KlEventCtx;

/** @brief Work function: runs on a worker thread. */
typedef void (*KlWorkFn)(void *user_data);
/** @brief Done function: runs on the event loop thread after work completes. */
typedef void (*KlWorkDoneFn)(void *user_data);
/** @brief Cancel function: runs on shutdown if work item never started. */
typedef void (*KlWorkCancelFn)(void *user_data);

/**
 * @brief Work item: passed by pointer to kl_thread_pool_submit.
 * Copied into the internal queue (caller can stack-allocate).
 */
typedef struct KlWorkItem {
    KlWorkFn work_fn;           /**< Runs on worker thread */
    KlWorkDoneFn done_fn;       /**< Runs on event loop thread */
    KlWorkCancelFn cancel_fn;   /**< Runs on shutdown if item never started (may be NULL) */
    void *user_data;            /**< Opaque: passed to all three callbacks */
} KlWorkItem;

/**
 * @brief Thread pool configuration.
 * All fields have sensible defaults when set to 0/NULL.
 *
 * Append-only config (see docs/contracts/compatibility.md): callers
 * zero-initialize and recompile per major version; every member is optional and
 * its zero/NULL value selects the built-in default. New members are appended
 * after stack_size.
 *
 * Worker stack (stack_size): every worker thread is created with a stack of at
 * least this many bytes, 8 MiB when 0, so work_fn may recurse deeply on every
 * platform (a platform-default thread stack is as small as 128 KiB on musl).
 * The size is reserved address space, committed by the OS only as the stack
 * grows: 4 workers at 8 MiB reserve 32 MiB of virtual memory, not 32 MiB of RSS.
 * On a 32-bit host that reservation is a real share of the address space (many
 * workers at 8 MiB can exhaust it); a worker whose stack cannot be mapped falls
 * back to the default stack as described below.
 *   - Too small: a value below the platform minimum is ROUNDED UP to it, never
 *     refused (POSIX: PTHREAD_STACK_MIN), and on POSIX every value is then
 *     rounded up to a page multiple; Windows rounds the reservation to its
 *     allocation granularity.
 *   - Not applicable: when the size cannot be applied (the platform refuses it,
 *     or a thread cannot be created with it), the worker is started with the
 *     platform's default stack instead and pool creation still succeeds;
 *     kl_thread_pool_stack_size() then returns 0.
 */
typedef struct KlThreadPoolConfig {
    int num_workers;          /**< 0 = auto-detect via sysconf(_SC_NPROCESSORS_ONLN) */
    int queue_capacity;       /**< Items that may wait beyond one per worker: submit refuses once
                                   queue_capacity + num_workers are in flight (0 = 64) */
    KlAllocator *alloc;       /**< NULL = ctx's allocator */
    size_t stack_size;        /**< worker thread stack in bytes; 0 = default (8 MiB) */
} KlThreadPoolConfig;

typedef struct KlThreadPool KlThreadPool;

/**
 * @brief Create pool, start worker threads, register pipe watcher with ctx.
 * @param ctx  Event context (for event loop + allocator).
 * @param cfg  Configuration (NULL = all defaults).
 * @return Pool on success, NULL on failure.
 */
KlThreadPool *kl_thread_pool_create(KlEventCtx *ctx, const KlThreadPoolConfig *cfg);

/**
 * @brief The stack size every worker was started with.
 *
 * The value is fixed while kl_thread_pool_create runs and never changes after it
 * returns, so any thread that received the pool pointer after that return may
 * call this, until kl_thread_pool_free is requested.
 * @param pool Thread pool (NULL returns 0).
 * @return The size in bytes applied to every worker after rounding up (see
 *         KlThreadPoolConfig), or 0 when at least one worker was started with
 *         the platform's default stack because the requested size could not be
 *         applied.
 */
size_t kl_thread_pool_stack_size(const KlThreadPool *pool);

/**
 * @brief Submit work. Copies *item into the internal queue.
 * @param pool Thread pool.
 * @param item Work item (copied; caller can stack-allocate).
 * @return 0 on success, -1 if queue full (backpressure).
 */
int kl_thread_pool_submit(KlThreadPool *pool, const KlWorkItem *item);

/**
 * @brief Drain queue, join threads, remove watcher, free.
 * May be called from done_fn: destruction is deferred until that callback returns.
 * Once requested, the pool must not be used except that repeated free calls from
 * teardown callbacks are harmless. The event context must outlive destruction.
 */
void kl_thread_pool_free(KlThreadPool *pool);

#ifdef __cplusplus
}
#endif

#endif
