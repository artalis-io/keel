/*
 * http_client_pool.c: HTTP client connection pool
 *
 * Flat array of KlHttpClientPoolEntry with linear scan. Pool sizes are
 * small (32-128 max), so linear scan is cache-friendly and simpler
 * than a hash map.
 */

#include <keel/clock.h>
#include <keel/http_client_pool.h>
#include "http_client_pool_internal.h"
#include "http_client_internal.h"   /* the provider-aware acquire/release/discard the clients use */
#include "../../allocator_validate.h"   /* kl_allocator_ops_valid: valid-allocator gate */
#include <keel/http_connection.h>  /* kl_monotonic_ms */
#include <keel/timer.h>
#include "socket.h"
#include "kl_cstr.h"   /* kl_streq: locale-free exact host-key compare */

#include <string.h>

/* The provider of a connection handed in or asked for through the public acquire/release/discard,
 * which carry none: the pool ctx's (NULL = the built-in default). The clients pass their own. */
static inline const KlSocketProvider *cpool_sp(const KlHttpClientPool *pool) {
    return (pool && pool->ev_ctx) ? pool->ev_ctx->sockets : NULL;
}

/* ── Entry helpers ───────────────────────────────────────────────── */

/* The TLS identity a connection is pooled under: the config's context (trust store, verification
 * policy, client identity) and factory. {NULL, NULL} for plaintext, and for the legacy entry points,
 * which carry no config: those match only each other. */
typedef struct { const KlTlsCtx *ctx; KlTlsFactory factory; } PoolTlsKey;

static PoolTlsKey pool_tls_key(const KlTlsConfig *tls) {
    PoolTlsKey k = { NULL, NULL };
    if (tls) { k.ctx = tls->ctx; k.factory = tls->factory; }
    return k;
}

static int entry_matches(const KlHttpClientPoolEntry *e,
                          const char *host, int port, int is_tls, PoolTlsKey tk,
                          const char *proxy_host, int proxy_port)
{
    if (!kl_handle_valid(e->fd) || e->port != port || e->is_tls != is_tls ||
        !kl_streq(e->host, host))
        return 0;
    if (e->tls_ctx != tk.ctx || e->tls_factory != tk.factory)
        return 0;                       /* made under another TLS config */

    /* Proxy key comparison (host keys are exact/case-sensitive) */
    if (proxy_host)
        return e->proxy_port == proxy_port &&
               kl_streq(e->proxy_host, proxy_host);

    /* Direct: match only direct entries */
    return e->proxy_host[0] == '\0';
}

static void entry_close(KlHttpClientPoolEntry *e)
{
    if (e->tls) {
        e->tls->shutdown(e->tls, e->fd);
        e->tls->destroy(e->tls);
        e->tls = NULL;
    }
    if (kl_handle_valid(e->fd)) {
        kl_sock_close(e->sockets, e->fd);   /* the provider the connection was made through */
        e->fd = KL_INVALID_SOCKET;
    }
}

/* ── Idle timer callback ─────────────────────────────────────────── */

static void idle_timer_cb(void *user_data)
{
    KlHttpClientPoolEntry *e = user_data;
    KlHttpClientPool *pool = e->pool;

    /* Entry may have been acquired/evicted since timer was scheduled */
    if (kl_handle_valid(e->fd)) {
        entry_close(e);
        e->timer_id = -1;
        pool->active--;
    }
}

/* ── Public API ──────────────────────────────────────────────────── */

int kl_http_client_pool_init(KlHttpClientPool *pool, const KlHttpClientPoolConfig *cfg,
                   KlAllocator *alloc, KlEventCtx *ev_ctx)
{
    if (!pool)
        return -1;

    memset(pool, 0, sizeof(*pool));

    /* A NULL/malformed allocator is invalid (no default); reject after zeroing pool so
     * its error surface is set deterministically, before any allocation. */
    if (!kl_allocator_ops_valid(alloc)) {
        pool->last_error = KL_ERR_INVALID_ARG;
        return -1;
    }

    int cap = (cfg && cfg->capacity > 0) ? cfg->capacity
                                          : KL_HTTP_CLIENT_POOL_DEFAULT_CAPACITY;
    int mph = (cfg && cfg->max_per_host > 0) ? cfg->max_per_host
                                               : KL_HTTP_CLIENT_POOL_DEFAULT_MAX_PER_HOST;
    uint64_t idle = (cfg && cfg->idle_ms > 0) ? cfg->idle_ms
                                                : KL_HTTP_CLIENT_POOL_DEFAULT_IDLE_MS;

    /* Overflow guard */
    if ((size_t)cap > SIZE_MAX / sizeof(KlHttpClientPoolEntry)) {
        pool->last_error = KL_ERR_OVERFLOW;
        return -1;
    }

    KlHttpClientPoolEntry *entries = kl_malloc(alloc,
                                            (size_t)cap * sizeof(KlHttpClientPoolEntry));
    if (!entries) {
        pool->last_error = KL_ERR_ALLOC;
        return -1;
    }

    /* Mark all slots free. The pool back-pointer is set here (not just on
     * insert) so every slot's idle-timer callback can reach the pool; a slot's
     * provider is recorded when a connection is released into it. */
    for (int i = 0; i < cap; i++) {
        entries[i].fd = KL_INVALID_SOCKET;
        entries[i].tls = NULL;
        entries[i].timer_id = -1;
        entries[i].host[0] = '\0';
        entries[i].proxy_host[0] = '\0';
        entries[i].proxy_port = 0;
        entries[i].pool = pool;
        entries[i].sockets = NULL;
    }

    pool->entries = entries;
    pool->capacity = cap;
    pool->active = 0;
    pool->max_per_host = mph;
    pool->idle_ms = idle;
    pool->alloc = alloc;
    pool->ev_ctx = ev_ctx;
    pool->last_error = KL_ERR_NONE;

    return 0;
}

void kl_http_client_pool_free(KlHttpClientPool *pool)
{
    if (!pool || !pool->entries)
        return;

    for (int i = 0; i < pool->capacity; i++) {
        if (kl_handle_valid(pool->entries[i].fd)) {
            /* Cancel idle timer if ev_ctx is available */
            if (pool->ev_ctx && pool->entries[i].timer_id >= 0)
                kl_timer_cancel(pool->ev_ctx, pool->entries[i].timer_id);
            entry_close(&pool->entries[i]);
        }
    }

    kl_free(pool->alloc, pool->entries,
            (size_t)pool->capacity * sizeof(KlHttpClientPoolEntry));
    pool->entries = NULL;
    pool->capacity = 0;   /* no slots over a table that is gone */
    pool->active = 0;
}

/* ── Acquire (test-on-borrow) ────────────────────────────────────── */

static int pool_acquire(KlHttpClientPool *pool, const KlSocketProvider *sp,
                        const char *host, int port, int is_tls,
                        PoolTlsKey tk, const char *proxy_host, int proxy_port,
                        KlHttpClientPoolConn *conn)
{
    if (!pool || !host || !conn)
        return -1;

    for (int i = 0; i < pool->capacity; i++) {
        KlHttpClientPoolEntry *e = &pool->entries[i];
        if (!entry_matches(e, host, port, is_tls, tk, proxy_host, proxy_port))
            continue;
        if (e->sockets != sp)
            continue;                   /* made through another provider: its I/O is not ours */

        /* Test-on-borrow: peek for a peer close. Ensure the fd is non-blocking
         * first (it already is in production, the async client sets it) so the
         * MSG_PEEK returns EAGAIN on an idle connection instead of blocking. This
         * is the portable replacement for the old per-call MSG_DONTWAIT, which
         * Winsock lacks. */
        (void)kl_sock_set_nonblocking(e->sockets, e->fd);
        char peek;
        kl_ssize_t r = kl_sock_recv_peek(e->sockets, e->fd, &peek, 1);
        /* r==0 → peer closed; r<0 that is not would-block → real error; r>0 → the server sent
         * something unasked (a stray response, a 408 before closing), which the next request would
         * read as its own response: all stale. Classify via the seam (portable, no errno read). */
        if (r >= 0 || kl_sock_io_status(e->sockets) != KL_IO_WOULD_BLOCK) {
            /* Stale connection: close and skip */
            if (pool->ev_ctx && e->timer_id >= 0)
                kl_timer_cancel(pool->ev_ctx, e->timer_id);
            entry_close(e);
            e->timer_id = -1;
            pool->active--;
            continue;
        }

        /* Hit: cancel idle timer, populate conn, clear slot */
        if (pool->ev_ctx && e->timer_id >= 0)
            kl_timer_cancel(pool->ev_ctx, e->timer_id);

        conn->fd = e->fd;
        conn->tls = e->tls;
        conn->reused = 1;
        conn->_entry = NULL;

        e->fd = KL_INVALID_SOCKET;
        e->tls = NULL;
        e->timer_id = -1;
        e->host[0] = '\0';
        pool->active--;

        return 0;  /* hit */
    }

    return 1;  /* miss */
}

int kl_http_client_pool_acquire(KlHttpClientPool *pool, const char *host, int port,
                      int is_tls, const char *proxy_host, int proxy_port,
                      KlHttpClientPoolConn *conn)
{
    return pool_acquire(pool, cpool_sp(pool), host, port, is_tls, pool_tls_key(NULL), proxy_host,
                        proxy_port, conn);
}

int kl_http_client_pool_acquire_tls(KlHttpClientPool *pool, const char *host, int port,
                                    const KlTlsConfig *tls, const char *proxy_host,
                                    int proxy_port, KlHttpClientPoolConn *conn)
{
    return pool_acquire(pool, cpool_sp(pool), host, port, tls != NULL, pool_tls_key(tls), proxy_host,
                        proxy_port, conn);
}

int kl_http_client_pool_acquire_sp(KlHttpClientPool *pool, const KlSocketProvider *sp,
                                   const char *host, int port, const KlTlsConfig *tls,
                                   const char *proxy_host, int proxy_port,
                                   KlHttpClientPoolConn *conn)
{
    return pool_acquire(pool, sp, host, port, tls != NULL, pool_tls_key(tls), proxy_host,
                        proxy_port, conn);
}

/* ── Release ─────────────────────────────────────────────────────── */

static int pool_release(KlHttpClientPool *pool, const KlSocketProvider *sp,
                        KlHttpClientPoolConn *conn,
                        const char *host, int port, int is_tls, PoolTlsKey tk,
                        const char *proxy_host, int proxy_port)
{
    if (!pool || !conn || !host || !kl_handle_valid(conn->fd))
        return -1;

    size_t hlen = strlen(host);
    if (hlen >= KL_HTTP_CLIENT_HOSTNAME_MAX) {
        pool->last_error = KL_ERR_INVALID_ARG;
        kl_http_client_pool_discard_sp(sp, conn);
        return -1;
    }

    if (proxy_host && strlen(proxy_host) >= KL_HTTP_CLIENT_HOSTNAME_MAX) {
        pool->last_error = KL_ERR_INVALID_ARG;
        kl_http_client_pool_discard_sp(sp, conn);
        return -1;
    }

    /* Enforce max_per_host: evict oldest for this host if at limit. The budget is per (host key,
     * provider), as acquire matches: another provider's idle connection is not counted or evicted. */
    int host_count = 0;
    int oldest_idx = -1;
    uint64_t oldest_time = UINT64_MAX;

    for (int i = 0; i < pool->capacity; i++) {
        const KlHttpClientPoolEntry *e = &pool->entries[i];
        if (e->sockets == sp &&
            entry_matches(e, host, port, is_tls, tk, proxy_host, proxy_port)) {
            host_count++;
            if (e->idle_since_ms < oldest_time) {
                oldest_time = e->idle_since_ms;
                oldest_idx = i;
            }
        }
    }

    if (host_count >= pool->max_per_host && oldest_idx >= 0) {
        KlHttpClientPoolEntry *e = &pool->entries[oldest_idx];
        if (pool->ev_ctx && e->timer_id >= 0)
            kl_timer_cancel(pool->ev_ctx, e->timer_id);
        entry_close(e);
        e->timer_id = -1;
        e->host[0] = '\0';
        pool->active--;
    }

    /* Find a free slot */
    int slot = -1;
    for (int i = 0; i < pool->capacity; i++) {
        if (!kl_handle_valid(pool->entries[i].fd)) {
            slot = i;
            break;
        }
    }

    /* Pool full: evict globally oldest idle connection */
    if (slot < 0) {
        oldest_idx = -1;
        oldest_time = UINT64_MAX;
        for (int i = 0; i < pool->capacity; i++) {
            const KlHttpClientPoolEntry *e = &pool->entries[i];
            if (kl_handle_valid(e->fd) && e->idle_since_ms < oldest_time) {
                oldest_time = e->idle_since_ms;
                oldest_idx = i;
            }
        }
        if (oldest_idx >= 0) {
            KlHttpClientPoolEntry *e = &pool->entries[oldest_idx];
            if (pool->ev_ctx && e->timer_id >= 0)
                kl_timer_cancel(pool->ev_ctx, e->timer_id);
            entry_close(e);
            e->timer_id = -1;
            pool->active--;
            slot = oldest_idx;
        }
    }

    if (slot < 0) {
        /* Should not happen: pool is fully occupied with no evictable entry */
        kl_http_client_pool_discard_sp(sp, conn);
        return -1;
    }

    /* Populate slot */
    KlHttpClientPoolEntry *e = &pool->entries[slot];
    memcpy(e->host, host, hlen + 1);
    e->port = port;
    e->is_tls = is_tls;
    e->tls_ctx = tk.ctx;
    e->tls_factory = tk.factory;
    if (proxy_host) {
        size_t plen = strlen(proxy_host);
        memcpy(e->proxy_host, proxy_host, plen + 1);
        e->proxy_port = proxy_port;
    } else {
        e->proxy_host[0] = '\0';
        e->proxy_port = 0;
    }
    e->fd = conn->fd;
    e->tls = conn->tls;
    e->sockets = sp;
    e->idle_since_ms = kl_monotonic_ms();
    e->timer_id = -1;

    /* Schedule idle timer if ev_ctx is available */
    if (pool->ev_ctx) {
        e->pool = pool;
        e->timer_id = kl_timer_add(pool->ev_ctx, pool->idle_ms,
                                    idle_timer_cb, e);
    }

    pool->active++;

    /* Clear the conn handle */
    conn->fd = KL_INVALID_SOCKET;
    conn->tls = NULL;
    conn->reused = 0;
    conn->_entry = NULL;

    return 0;
}

int kl_http_client_pool_release(KlHttpClientPool *pool, KlHttpClientPoolConn *conn,
                      const char *host, int port, int is_tls,
                      const char *proxy_host, int proxy_port)
{
    return pool_release(pool, cpool_sp(pool), conn, host, port, is_tls, pool_tls_key(NULL),
                        proxy_host, proxy_port);
}

int kl_http_client_pool_release_tls(KlHttpClientPool *pool, KlHttpClientPoolConn *conn,
                                    const char *host, int port, const KlTlsConfig *tls,
                                    const char *proxy_host, int proxy_port)
{
    return pool_release(pool, cpool_sp(pool), conn, host, port, tls != NULL, pool_tls_key(tls),
                        proxy_host, proxy_port);
}

int kl_http_client_pool_release_sp(KlHttpClientPool *pool, const KlSocketProvider *sp,
                                   KlHttpClientPoolConn *conn, const char *host, int port,
                                   const KlTlsConfig *tls, const char *proxy_host, int proxy_port)
{
    return pool_release(pool, sp, conn, host, port, tls != NULL, pool_tls_key(tls), proxy_host,
                        proxy_port);
}

/* ── Discard ─────────────────────────────────────────────────────── */

void kl_http_client_pool_discard_sp(const KlSocketProvider *sp, KlHttpClientPoolConn *conn)
{
    if (!conn)
        return;

    if (conn->tls) {
        if (kl_handle_valid(conn->fd))
            conn->tls->shutdown(conn->tls, conn->fd);
        conn->tls->destroy(conn->tls);
        conn->tls = NULL;
    }
    if (kl_handle_valid(conn->fd)) {
        kl_sock_close(sp, conn->fd);
        conn->fd = KL_INVALID_SOCKET;
    }
    conn->reused = 0;
    conn->_entry = NULL;
}

/* cppcheck-suppress constParameterPointer ; kept non-const for API symmetry
   with the rest of the kl_http_client_pool_* family (which do mutate pool) */
void kl_http_client_pool_discard(KlHttpClientPool *pool, KlHttpClientPoolConn *conn)
{
    kl_http_client_pool_discard_sp(cpool_sp(pool), conn);
}

/* ── Maintenance ─────────────────────────────────────────────────── */

int kl_http_client_pool_evict_expired(KlHttpClientPool *pool)
{
    if (!pool || !pool->entries)
        return 0;

    uint64_t now = kl_monotonic_ms();
    int evicted = 0;

    for (int i = 0; i < pool->capacity; i++) {
        KlHttpClientPoolEntry *e = &pool->entries[i];
        if (!kl_handle_valid(e->fd))
            continue;

        /* Defensive: `now >= e->idle_since_ms` should always hold
         * because `kl_monotonic_ms` is monotonic, but explicit guard
         * means a hypothetical clock-skew event (kernel bug, CLOCK_*
         * choice change, suspended-VM resume bugs) can't underflow
         * unsigned subtraction and evict every live entry. */
        if (now >= e->idle_since_ms &&
            now - e->idle_since_ms >= pool->idle_ms) {
            if (pool->ev_ctx && e->timer_id >= 0)
                kl_timer_cancel(pool->ev_ctx, e->timer_id);
            entry_close(e);
            e->timer_id = -1;
            e->host[0] = '\0';
            pool->active--;
            evicted++;
        }
    }

    return evicted;
}

int kl_http_client_pool_idle_count(const KlHttpClientPool *pool)
{
    if (!pool)
        return 0;
    return pool->active;
}

int kl_http_client_pool_host_count(const KlHttpClientPool *pool, const char *host,
                         int port, int is_tls,
                         const char *proxy_host, int proxy_port)
{
    if (!pool || !host)
        return 0;

    int count = 0;
    for (int i = 0; i < pool->capacity; i++) {
        const KlHttpClientPoolEntry *e = &pool->entries[i];
        PoolTlsKey own = { e->tls_ctx, e->tls_factory };   /* count every TLS config's entries */
        if (entry_matches(e, host, port, is_tls, own, proxy_host, proxy_port))
            count++;
    }
    return count;
}

/* Every object type this file places in memory obtained from a KlAllocator. Kept at the end of
 * the file, with its include, so no line above moves (line numbers reach the code via assert). */
#include "../../alloc_align_internal.h"
KL_ALLOC_ALIGN_ASSERT_(KlHttpClientPoolEntry);
