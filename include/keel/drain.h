#ifndef KEEL_DRAIN_H
#define KEEL_DRAIN_H

#include <keel/allocator.h>
#include <keel/handle.h>   /* kl_ssize_t */
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif


/**
 * @brief Write function for KlDrain.
 *
 * @param data Data to write.
 * @param len  Data length.
 * @param ctx  Writer context.
 * @return >0 bytes written, 0 would-block, -1 error.
 */
typedef kl_ssize_t (*KlDrainWriteFn)(const char *data, size_t len, void *ctx);

/**
 * @brief Drain callback: fired when buffer transitions non-empty → empty.
 */
typedef void (*KlDrainCb)(void *ctx);

/**
 * @brief Backpressure write buffer.
 *
 * Sits between a producer (SSE, compress stream, WebSocket, etc.) and a
 * writer function. When the writer returns would-block (0), KlDrain buffers
 * the remaining data. The caller composes KlDrain with KlWatcher / KlAsyncOp
 * to resume on write-readiness; KlDrain itself has zero event loop dependency.
 *
 * Caller-owned struct (stack-allocatable). NOT thread-safe.
 */
typedef struct {
    KlDrainWriteFn  write_fn;    /**< Underlying writer */
    void           *write_ctx;   /**< Writer context */
    KlDrainCb       on_drain;    /**< Optional: buffer-drained callback */
    void           *drain_ctx;   /**< Callback context */
    KlAllocator    *alloc;       /**< For buffer allocation */
    char           *buf;         /**< Pending data (lazy-allocated) */
    size_t          buf_len;     /**< Bytes pending */
    size_t          buf_cap;     /**< Buffer capacity */
    size_t          max_size;    /**< 0 = unlimited, else hard cap */
    int             error;       /**< Sticky error flag */
    /* ── Write-queue reservation + low-water extension (internal; API in src/drain_reserve.h) ──
     * Storage for the preallocated, allocation-free reservation path and the low-water
     * writable notification. Plain KlDrain users never touch these; they stay zero unless
     * Keel uses its own reservation and low-water calls on the drain. */
    int             prealloc;    /**< 1 = buf preallocated to a fixed capacity (no hot-path realloc) */
    size_t          low_water;   /**< low-water mark; on_writable fires when buf_len crosses <= this (0 = off) */
    KlDrainCb       on_writable; /**< low-water writable callback (distinct from on_drain = empty) */
    void           *writable_ctx;/**< on_writable context */
} KlDrain;

/**
 * @brief Initialize a drain buffer.
 *
 * Buffer is lazy-allocated on first would-block.
 *
 * @param d        Drain handle (caller-owned).
 * @param write_fn Underlying writer.
 * @param write_ctx Writer context.
 * @param alloc    Allocator for buffer.
 */
void kl_drain_init(KlDrain *d, KlDrainWriteFn write_fn, void *write_ctx,
                   KlAllocator *alloc);

/**
 * @brief Set maximum buffer size.
 *
 * @param d        Drain handle.
 * @param max_size Hard cap on buffered bytes (0 = unlimited).
 */
void kl_drain_set_max_size(KlDrain *d, size_t max_size);

/**
 * @brief Register a drain callback.
 *
 * Fires when buffer transitions from non-empty to empty.
 *
 * @param d   Drain handle.
 * @param cb  Callback (NULL to clear).
 * @param ctx Callback context.
 */
void kl_drain_on_drain(KlDrain *d, KlDrainCb cb, void *ctx);

/**
 * @brief Write data through the drain.
 *
 * If buffer is non-empty, first tries to write the buffered bytes (as a flush
 * would, until would-block), then appends behind whatever is still pending
 * (preserves ordering). Otherwise writes directly; buffers only the unaccepted
 * remainder on partial/EAGAIN. Never fires on_drain (or any other callback),
 * even when the buffered bytes go out here: the caller is the producer.
 *
 * @param d    Drain handle.
 * @param data Data to write.
 * @param len  Data length.
 * @return 0 on success (all written or buffered), -1 on error.
 */
int kl_drain_write(KlDrain *d, const char *data, size_t len);

/**
 * @brief Flush buffered data.
 *
 * Loops write_fn on buffered data. Fires on_drain when buffer empties.
 *
 * The result is decided before on_drain runs (on_drain may free the drain, so nothing reads it
 * afterwards): a callback that writes again can leave bytes buffered although this returned 0. An
 * owner whose drain outlives the callback re-checks kl_drain_pending() before treating 0 as
 * "everything is out".
 *
 * @param d Drain handle.
 * @return 0=drained (before on_drain ran), 1=more pending, -1=error.
 */
int kl_drain_flush(KlDrain *d);

/**
 * @brief Check if data is pending.
 *
 * @param d Drain handle.
 * @return 1 if data pending, 0 if empty.
 */
int kl_drain_pending(const KlDrain *d);

/**
 * @brief Get number of buffered bytes.
 *
 * @param d Drain handle.
 * @return Bytes pending in buffer.
 */
size_t kl_drain_buffered(const KlDrain *d);

/**
 * @brief Peek at the pending bytes (no copy).
 *
 * Returns a pointer to the contiguous buffered bytes (length = kl_drain_buffered()).
 * Valid until the next kl_drain_write/flush/consume/free. Used by a transport that
 * flushes the buffer itself (e.g. the completion loop posting an overlapped send) rather
 * than via the write_fn. Returns NULL if empty.
 *
 * @param d Drain handle.
 * @return Pointer to pending bytes, or NULL.
 */
const char *kl_drain_data(const KlDrain *d);

/**
 * @brief Drop @p n bytes from the front of the buffer (they were sent by other means).
 *
 * The counterpart to kl_drain_data(): after a transport flushes some/all pending bytes
 * itself, it consumes them here. Clamped to the buffered count; fires the on_drain
 * callback if the buffer becomes empty (parity with kl_drain_flush).
 *
 * @param d Drain handle.
 * @param n Bytes to drop from the front.
 */
void kl_drain_consume(KlDrain *d, size_t n);

/**
 * @brief Free drain buffer.
 *
 * Frees the internal buffer. Does not free the drain struct itself
 * (caller-owned). Safe to call on an already-freed drain.
 *
 * @param d Drain handle.
 */
void kl_drain_free(KlDrain *d);

#ifdef __cplusplus
}
#endif

#endif /* KEEL_DRAIN_H */
