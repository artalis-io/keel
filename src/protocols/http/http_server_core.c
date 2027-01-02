/*
 * http_server_core.c: the model-blind, freestanding-safe half of the KlHttpServer.
 *
 * The model-blind, freestanding-safe half of the server (docs/archive/phases/phase10_uefi_server_design.md),
 * mirroring the client's async.c -> event_ctx.c split. This TU holds the
 * server API + run machinery that touches ONLY the completion / connection-pool /
 * router / timer seams: no OS sockets, no signals, no systemd, no self-pipe, no
 * readiness event loop, no stdio. A freestanding completion server (EFI_TCP4 +
 * the EFI completion backend) links it WITHOUT dragging in http_server.c's hosted half.
 *
 * The hosted half stays byte-identical in http_server.c: kl_internal_http_server_log/kl_internal_http_server_log_errno (stdio),
 * TCP/AF_UNIX bind + listen, systemd socket activation, signal handling, the
 * stop-wakeup self-pipe, and the readiness kl_http_server_run wait/accept/dispatch loop
 * (which delegates its completion branch to kl_internal_http_server_completion_tick here; a freestanding
 * server enters the same tick through kl_internal_http_server_run_completion_loop, which adds the first-tick
 * registration claim).
 */

#include <keel/clock.h>
#include <keel/http_server.h>
#include <keel/async.h>
#include <keel/timer.h>
#include <keel/http_request.h>
#include "http_internal.h"
#include "../../allocator_validate.h"   /* kl_allocator_ops_valid: valid-allocator gate */
#include "completion_io.h"    /* kl_internal_comp_cancel, kl_internal_comp_stream_server_available (neutral seam) */
#include "completion_http.h" /* kl_internal_http_comp_run / _quiesce_accepts / _post_read (HTTP orchestration) */
#include "event_caps.h"   /* kl_internal_event_caps: completion vs readiness pause/resume */
#include "platform.h"     /* kl_monotonic_ms */
#include "http_proto_hooks.h"  /* ws/h2 upgrade seam: sweep/drain reach ws/h2 through it */
#include <keel/http1_parser.h>       /* kl_http1_parser_llhttp (default request parser) */
#include <keel/event_ctx.h>    /* kl_event_ctx_init_ex / kl_watcher_add */
#ifndef KEEL_FREESTANDING
#include <keel/proxy_protocol.h> /* KlCidr / kl_cidr_parse_list (PROXY allowlist) */
#include <keel/file_io.h>        /* kl_file_io_create (async file I/O backend) */
#endif
#include <string.h>
#include <stdint.h>
#include <assert.h>
#include "kl_atomic.h"    /* lock-free int atomics for the running/draining flags */

/* Layout guard for KlHttpServer.unix_node. The storage itself needs only
 * KL_UNIX_NODE_STORAGE_ALIGN, which http_server_plat_*.c assert. This pins the alignment the
 * public header has always given the union (that of long double, void * and long long, the widest
 * of which is 16 on x86-64), because KlHttpServer's layout follows it: dropping a member, say long
 * double, would take the union from 16 to 8 on x86-64 and silently move every member after it.
 * It names the union's own type (the tag exists for this), so it stays exact whatever the other
 * members of KlHttpServer carry. */
_Static_assert(_Alignof(union KlHttpServerUnixNode) >= _Alignof(long double) &&
               _Alignof(union KlHttpServerUnixNode) >= _Alignof(long long) &&
               _Alignof(union KlHttpServerUnixNode) >= _Alignof(void *),
               "KlHttpServer.unix_node must keep its published alignment");

/* Same tick bound http_server.c's readiness loop uses; a local copy keeps this TU
 * independent of http_server.c (both are plain compile-time constants). */
#define KL_POLL_TIMEOUT_MS 1000

/* ── Stop-wakeup self-pipe (hosted only) ──────────────────────────────────────
 * kl_http_server_stop() writes a byte to wake the run loop promptly. A freestanding EFI
 * server has no self-pipe (no OS pipe/socketpair, no kl_http_server_stop caller), it
 * runs the completion loop directly, so both the helpers and their init call are
 * compiled out under KEEL_FREESTANDING. */
#ifndef KEEL_FREESTANDING
static void kl_http_server_on_wakeup(KlSocketHandle fd, KlEventMask ready, void *user_data) {
    (void)ready; (void)user_data;
    kl_plat_wakeup_drain(fd);
}

/* Open the stop-wakeup self-pipe and register its read end as a run-loop watcher. Best-
 * effort: on failure the loop simply falls back to tick-timeout stop latency. Called at the
 * end of kl_http_server_init, after the event ctx + provider are wired (so the watcher registers
 * correctly on both readiness and completion loops). */
static void kl_http_server_wakeup_init(KlHttpServer *s) {
    s->stop_wake_rd = s->stop_wake_wr = KL_INVALID_SOCKET;
    KlPlatWakeup w;
    if (kl_plat_wakeup_open(&w) < 0) return;
    if (kl_watcher_add(&s->ev, w.rd, KL_EVENT_READ, kl_http_server_on_wakeup, s) < 0) {
        kl_plat_wakeup_close(&w);
        return;
    }
    s->stop_wake_rd = w.rd;
    s->stop_wake_wr = w.wr;
}
#endif /* !KEEL_FREESTANDING */

/* ── Server construction (model-blind: pool + router + event ctx + provider) ───
 * A freestanding EFI server constructs a KlHttpServer from the archive alone. The
 * hosted-only pieces
 * (the ws/h2/proxy upgrade-hook installers, the PROXY-protocol CIDR allowlist, the
 * async file-I/O backend, and the stop self-pipe) are compiled out under
 * KEEL_FREESTANDING (a freestanding server is pure HTTP/1.1, no PROXY, no async
 * file I/O, no self-pipe). Everything else is platform-neutral. */
/* True iff every REQUIRED KlHttp1RequestParser op is present. Core calls parse,
 * reset, and destroy unconditionally over a connection's lifetime, so a parser
 * factory that returns a table missing any of them would fault later. Validated
 * once per pool slot at server init (not in a hot path). */
static int http1_request_parser_vtable_valid(const KlHttp1RequestParser *p) {
    return p && p->parse && p->reset && p->destroy;
}

/* Free the parsed PROXY trust list on a kl_http_server_init failure: a caller does not call
 * kl_http_server_free after a failed init, so every failure path after the list is allocated
 * must release it. */
static void server_init_free_cidrs(KlHttpServer *s) {
    if (s->proxy_cidrs) {
        kl_free(&s->alloc_storage, s->proxy_cidrs, (size_t)s->proxy_cidr_count * sizeof(KlCidr));
        s->proxy_cidrs = NULL;
        s->proxy_cidr_count = 0;
    }
}

int kl_http_server_init(KlHttpServer *s, const KlHttpServerConfig *config) {
    if (!s || !config) {
        if (s) s->last_error = KL_ERR_INVALID_ARG;
        return -1;
    }
    memset(s, 0, sizeof(*s));

    /* The stop path stores to s->running from a signal handler (POSIX) or a console control handler
     * (Windows), so that store must be lock-free. Where the implementation promises that for every int
     * at compile time this is free; where it only says "it depends on the object" the standard requires
     * asking about the actual object, which is what this does -- here, during ordinary initialisation,
     * with the real addresses, and never for the first time from inside a handler.
     *
     * Refusing here rather than merely skipping the handler install: a server whose stop flag is not
     * lock-free cannot offer the graceful-stop contract the rest of the API documents, and silently
     * downgrading to a potentially locking atomic on the handler path is the outcome this check exists
     * to prevent. First thing after the memset, so there is nothing acquired to unwind. */
    if (!kl_atomic_int_is_lock_free(&s->running) || !kl_atomic_int_is_lock_free(&s->draining) ||
        !kl_atomic_int_is_lock_free(&s->stop_requested)) {
        s->last_error = KL_ERR_UNSUPPORTED;
        return -1;
    }

    s->listen_fd = KL_INVALID_SOCKET;
    s->stop_wake_rd = s->stop_wake_wr = KL_INVALID_SOCKET;

    /* A caller-supplied socket provider becomes active as ev.sockets below and drives
     * every connection's I/O through the kl_sock_* dispatchers. Reject a malformed one
     * (non-NULL provider with a NULL ops table) before acquiring any resources; NULL
     * means the built-in default. Individual ops stay optional (native fallback). */
    if (!kl_socket_provider_ops_valid(config->sockets)) {
        s->last_error = KL_ERR_INVALID_ARG;
        return -1;
    }
    /* The AF_UNIX node-cleanup state (opaque unix_node storage) is left zeroed by the memset above;
     * the substrate module treats a zeroed state as "not open", so no explicit init is needed here
     * and this stays platform-neutral (the module is POSIX-only). */

#ifndef KEEL_FREESTANDING
    /* Register the WebSocket / HTTP-2 upgrade tables so http_connection.c's dispatch is
     * wired (idempotent; also pulls server_ws.o / server_h2.o out of the static
     * archive). A freestanding HTTP/1.1 server never links these; the seam stays
     * NULL and the core runs pure HTTP/1.1. */
    kl_internal_ws_server_hooks_install();
    kl_internal_http2_server_hooks_install();
    kl_internal_proxy_hooks_install();   /* PROXY parser + CIDR match (proxy_protocol.c) */
#endif

    /* Apply defaults */
    s->config = *config;
    if (s->config.transport != KL_HTTP_SERVER_TRANSPORT_TCP &&
        s->config.transport != KL_HTTP_SERVER_TRANSPORT_UNIX) {
        s->last_error = KL_ERR_INVALID_ARG;
        return -1;
    }
    if (s->config.unix_socket_path &&
        s->config.transport == KL_HTTP_SERVER_TRANSPORT_TCP) {
        s->config.transport = KL_HTTP_SERVER_TRANSPORT_UNIX;
    }
    /* listen_fd: 0 = disabled, > 0 = adopt (fds 0-2 are stdio, not listeners).
     * Reject a negative value rather than silently ignoring it. */
    if (s->config.listen_fd < 0) {
        s->last_error = KL_ERR_INVALID_ARG;
        return -1;
    }
    if (s->config.suspended_hangup != KL_HTTP_SUSPEND_HANGUP_CANCEL &&
        s->config.suspended_hangup != KL_HTTP_SUSPEND_HANGUP_RESET_ONLY &&
        s->config.suspended_hangup != KL_HTTP_SUSPEND_HANGUP_OFF) {
        s->last_error = KL_ERR_INVALID_ARG;
        return -1;
    }
    if (s->config.bind_addr == NULL)
        s->config.bind_addr = "0.0.0.0";
    if (s->config.max_connections <= 0)
        s->config.max_connections = KL_HTTP_SERVER_DEFAULT_MAX_CONNS;
    if (s->config.read_timeout_ms <= 0)
        s->config.read_timeout_ms = KL_HTTP_SERVER_DEFAULT_READ_TIMEOUT;
    if (s->config.parser == NULL)
        s->config.parser = kl_http1_parser_llhttp;
    if (s->config.max_body_size == 0)
        s->config.max_body_size = KL_HTTP_SERVER_DEFAULT_MAX_BODY_SIZE;
    /* Post-rejection drain bounds (#278). Both are caps, not targets: the drain stops at whichever
     * comes first.
     *
     * Each field is normalised INDEPENDENTLY, because this struct's rule is that a zero member selects
     * that member's default. The first version coupled them, applying defaults only when BOTH were
     * zero, which made the documented way to disable the drain (zero both) the exact configuration
     * that enabled it, and left "exactly one zero" as an undocumented accidental off switch (#293).
     *
     * reject_drain_disable is now the only off switch and it DOMINATES: the numeric fields are zeroed
     * so the runtime gate in kl_internal_http_conn_begin_drain sees 0 and skips, which is also why that gate
     * needs no separate flag. After this, a zero cap or timeout reaching a connection means disabled
     * and nothing else. */
    if (s->config.reject_drain_disable) {
        s->config.reject_drain_max_bytes = 0;     /* ignored while disabled, by contract */
        s->config.reject_drain_timeout_ms = 0;
    } else {
        if (s->config.reject_drain_max_bytes == 0)
            s->config.reject_drain_max_bytes = KL_HTTP_SERVER_DEFAULT_REJECT_DRAIN_BYTES;
        if (s->config.reject_drain_timeout_ms == 0)
            s->config.reject_drain_timeout_ms = KL_HTTP_SERVER_DEFAULT_REJECT_DRAIN_MS;
    }
    if (s->config.max_header_size == 0)
        s->config.max_header_size = KL_HTTP_CONN_READ_BUF_SIZE;
    if (s->config.max_header_size > SIZE_MAX / 2) {
        s->last_error = KL_ERR_OVERFLOW;
        return -1;
    }

    /* Set up allocator. A freestanding server (like the freestanding client) has no
     * stdlib default allocator in the archive; the caller MUST supply one (the EFI
     * pool allocator on UEFI); falling back to kl_allocator_default() would drag
     * malloc/free/stdio into the freestanding closure. */
    if (s->config.alloc) {
        /* A caller-supplied allocator is copied by value below; a malformed one (a
         * required op is NULL) would fault the first allocation. Validate before
         * copying, and do not silently fall back to the default. */
        if (!kl_allocator_ops_valid(s->config.alloc)) {
            s->last_error = KL_ERR_INVALID_ARG;
            return -1;
        }
        s->alloc_storage = *s->config.alloc;
    } else {
#ifndef KEEL_FREESTANDING
        s->alloc_storage = kl_allocator_default();
#else
        s->last_error = KL_ERR_INVALID_ARG;
        return -1;
#endif
    }
    KlAllocator *alloc = &s->alloc_storage;

    /* Init subsystems */
    if (kl_http_router_init(&s->router, alloc) < 0) {
        s->last_error = KL_ERR_ALLOC;
        return -1;
    }
    if (kl_internal_http_conn_pool_init(&s->pool, s->config.max_connections, alloc) < 0) {
        s->last_error = KL_ERR_ALLOC;
        kl_http_router_free(&s->router);
        return -1;
    }

    /* Copy TLS config if provided */
    if (s->config.tls) {
        s->tls_storage = *s->config.tls;
        s->config.tls = &s->tls_storage;
    }

    /* Copy HTTP/2 config if provided */
    if (s->config.h2) {
        s->h2_storage = *s->config.h2;
        s->config.h2 = &s->h2_storage;
    }

    /* Copy compress config if provided */
    if (s->config.compress) {
        s->compress_storage = *s->config.compress;
        s->config.compress = &s->compress_storage;
    }

    /* Parse the PROXY protocol trusted-source CIDR allowlist (if any). Freestanding
     * has no PROXY support; proxy_protocol.c is not in the archive. */
    s->proxy_cidrs = NULL;
    s->proxy_cidr_count = 0;
#ifndef KEEL_FREESTANDING
    if (s->config.proxy_trusted_cidrs) {
        KlCidr tmp[64];
        int cn = kl_cidr_parse_list(s->config.proxy_trusted_cidrs, tmp,
                                    (int)(sizeof(tmp) / sizeof(tmp[0])));
        if (cn < 0) {
            s->last_error = KL_ERR_INVALID_ARG;
            kl_internal_http_conn_pool_free(&s->pool);
            kl_http_router_free(&s->router);
            return -1;
        }
        if (cn > 0) {
            s->proxy_cidrs = kl_malloc(alloc, (size_t)cn * sizeof(KlCidr));
            if (!s->proxy_cidrs) {
                s->last_error = KL_ERR_ALLOC;
                kl_internal_http_conn_pool_free(&s->pool);
                kl_http_router_free(&s->router);
                return -1;
            }
            memcpy(s->proxy_cidrs, tmp, (size_t)cn * sizeof(KlCidr));
            s->proxy_cidr_count = cn;
        }
    }
#endif

    /* Create parsers and propagate config for each connection slot */
    for (int i = 0; i < s->pool.capacity; i++) {
        s->pool.conns[i].parser = s->config.parser(alloc);
        if (!s->pool.conns[i].parser) {
            s->last_error = KL_ERR_ALLOC;
            server_init_free_cidrs(s);   /* allocated above; only kl_http_server_free frees it */
            kl_internal_http_conn_pool_free(&s->pool);
            kl_http_router_free(&s->router);
            return -1;
        }
        if (!http1_request_parser_vtable_valid(s->pool.conns[i].parser)) {
            /* Malformed parser vtable (a required op is NULL): reject before the
             * server accepts traffic. Guard destroy (it may be the missing op),
             * clear the slot so pool_free skips it, and fail with an arg error. */
            KlHttp1RequestParser *p = s->pool.conns[i].parser;
            if (p->destroy) p->destroy(p);
            s->pool.conns[i].parser = NULL;
            s->last_error = KL_ERR_INVALID_ARG;
            server_init_free_cidrs(s);   /* allocated above; only kl_http_server_free frees it */
            kl_internal_http_conn_pool_free(&s->pool);
            kl_http_router_free(&s->router);
            return -1;
        }
        s->pool.conns[i].access_log = s->config.access_log;
        s->pool.conns[i].server_draining = &s->draining;
        s->pool.conns[i].access_log_data = s->config.access_log_data;
        s->pool.conns[i].h2_config = s->config.h2;  /* NULL if disabled */
        s->pool.conns[i].router = &s->router;
        s->pool.conns[i].stream.ctx = &s->ev;   /* for the socket provider (ctx->sockets) */
        s->pool.conns[i].max_body_size = s->config.max_body_size;
        s->pool.conns[i].stream_capacity = s->config.stream_capacity;
        s->pool.conns[i].reject_drain_max_bytes = s->config.reject_drain_max_bytes;
        s->pool.conns[i].reject_drain_timeout_ms = s->config.reject_drain_timeout_ms;
        s->pool.conns[i].answer_linger_ms = (uint32_t)s->config.read_timeout_ms;
        s->pool.conns[i].max_header_size = s->config.max_header_size;
    }

    /* A NULL HTTP/2 session factory would be called on the first HTTP/2 connection: reject it up
     * front, as a TLS config without a factory is. */
    if (s->config.h2 && !s->config.h2->factory) {
        s->last_error = KL_ERR_INVALID_ARG;
        server_init_free_cidrs(s);   /* allocated above; only kl_http_server_free frees it */
        kl_internal_http_conn_pool_free(&s->pool);
        kl_http_router_free(&s->router);
        return -1;
    }

    /* Pre-allocate TLS sessions (one per connection slot) */
    if (s->config.tls) {
        /* A NULL factory would crash on the first call below; reject it up front (no
         * sessions allocated yet, so pool_free touches no tls). */
        if (!s->config.tls->factory) {
            s->last_error = KL_ERR_TLS_VTABLE;
            server_init_free_cidrs(s);   /* allocated above; only kl_http_server_free frees it */
            kl_internal_http_conn_pool_free(&s->pool);
            kl_http_router_free(&s->router);
            return -1;
        }
        for (int i = 0; i < s->pool.capacity; i++) {
            s->pool.conns[i].tls = s->config.tls->factory(
                s->config.tls->ctx, alloc);
            if (!s->pool.conns[i].tls) {
                s->last_error = KL_ERR_TLS_INIT;
                server_init_free_cidrs(s);   /* allocated above; only kl_http_server_free frees it */
                kl_internal_http_conn_pool_free(&s->pool);
                kl_http_router_free(&s->router);
                return -1;
            }
            /* Validate the vtable (all 7 required ops; alpn_protocol etc. optional). A
             * session missing a required op, notably `destroy`, must NOT reach
             * kl_internal_http_conn_pool_free, which would call the NULL op. Free it here via its own
             * destroy only when present, clear the slot, THEN run pool cleanup. */
            if (!kl_tls_vtable_valid(s->pool.conns[i].tls)) {
                s->last_error = KL_ERR_TLS_VTABLE;
                if (s->pool.conns[i].tls->destroy)
                    s->pool.conns[i].tls->destroy(s->pool.conns[i].tls);
                s->pool.conns[i].tls = NULL;
                server_init_free_cidrs(s);   /* allocated above; only kl_http_server_free frees it */
                kl_internal_http_conn_pool_free(&s->pool);
                kl_http_router_free(&s->router);
                return -1;
            }
        }
    }

    /* Init event context: must happen before thread pool / watcher registration.
     * A configured event_provider (e.g. lwIP / EFI) installs its own backend. */
    if (kl_event_ctx_init_ex(&s->ev, alloc, s->config.event_provider) < 0) {
        s->last_error = KL_ERR_EVENT_INIT;
        server_init_free_cidrs(s);   /* allocated above; only kl_http_server_free frees it */
        kl_internal_http_conn_pool_free(&s->pool);
        kl_http_router_free(&s->router);
        return -1;
    }
    /* A completion loop drives every connection through the provider's accept, receive, send and
     * cancel operations. Those slots are optional in KlCompletionOps (a client-only or datagram-only
     * provider leaves them out), so refuse a loop that lacks any of them here rather than call a NULL
     * slot at the first accept, or never release a connection whose receive cannot be cancelled. */
    if ((kl_internal_event_caps(&s->ev.loop) & KL_EVENT_CAP_COMPLETION) &&
        !kl_internal_comp_stream_server_available(&s->ev)) {
        s->last_error = KL_ERR_UNSUPPORTED;
        kl_event_ctx_free(&s->ev);
        server_init_free_cidrs(s);   /* allocated above; only kl_http_server_free frees it */
        kl_internal_http_conn_pool_free(&s->pool);
        kl_http_router_free(&s->router);
        return -1;
    }
    /* Route all socket ops (listen socket + accepted conns) through the selected
     * provider; NULL = built-in default. */
    s->ev.sockets = s->config.sockets;

    /* A completion loop needs an overlapped provider, which the default (or a
     * readiness) provider is not. If the configured provider is incompatible with the
     * loop, adopt the backend's own native provider (kl_internal_event_native_provider, NULL on
     * readiness backends, the overlapped provider on completion backends). This makes a
     * completion backend a source-compatible drop-in: a server written for epoll works
     * unchanged. An explicitly-configured compatible provider is kept; a still-
     * incompatible pairing is rejected below. */
    if (!kl_internal_event_ctx_sockets_compatible(&s->ev)) {
        const struct KlSocketProvider *np = kl_internal_event_native_provider(&s->ev.loop);
        if (np && kl_socket_provider_ops_valid(np)) s->ev.sockets = np;
    }

    /* Negotiate the event loop against the socket provider now that both are wired
     * onto the ctx. Reject an incoherent pairing here rather than failing obscurely at
     * add-to-loop. */
    if (!kl_internal_event_ctx_sockets_compatible(&s->ev)) {
        s->last_error = KL_ERR_SOCKET;
        kl_event_ctx_free(&s->ev);
        server_init_free_cidrs(s);   /* allocated above; only kl_http_server_free frees it */
        kl_internal_http_conn_pool_free(&s->pool);
        kl_http_router_free(&s->router);
        return -1;
    }

    /* Preallocate the completion-mode TLS ciphertext scratch (one stable buffer per slot) at
     * init, NEVER in the event-loop hot path. Only for TLS + a completion event
     * model: the HTTP completion adapter reads ciphertext into it, and readiness TLS decrypts
     * straight from the socket so needs none. The event model is only known now (post event-ctx
     * init). Unwinds like the negotiation failure above; pool_free reclaims any already set. */
    if (s->config.tls && (kl_internal_event_caps(&s->ev.loop) & KL_EVENT_CAP_COMPLETION)) {
        for (int i = 0; i < s->pool.capacity; i++) {
            s->pool.conns[i].comp_cipher = kl_malloc(alloc, KL_COMP_CIPHER_SIZE);
            if (!s->pool.conns[i].comp_cipher) {
                s->last_error = KL_ERR_ALLOC;
                kl_event_ctx_free(&s->ev);
                server_init_free_cidrs(s);   /* allocated above; only kl_http_server_free frees it */
                kl_internal_http_conn_pool_free(&s->pool);
                kl_http_router_free(&s->router);
                return -1;
            }
            s->pool.conns[i].comp_cipher_cap = KL_COMP_CIPHER_SIZE;
        }
    }

    /* Create async file I/O backend (NULL if backend doesn't support it). Freestanding
     * has no async file I/O: file_io.c is not in the archive; s->file_io stays NULL. */
#ifndef KEEL_FREESTANDING
    s->file_io = kl_file_io_create(&s->ev.loop, alloc);
#endif
    for (int i = 0; i < s->pool.capacity; i++)
        s->pool.conns[i].file_io = s->file_io;

    /* Self-pipe wakeup so kl_http_server_stop() wakes the run loop promptly (both axes). */
#ifndef KEEL_FREESTANDING
    kl_http_server_wakeup_init(s);
#endif

    return 0;
}

/* ── Server teardown (model-blind: close sockets, free pool/router, destroy ctx) ──
 * A freestanding EFI server tears
 * itself down from the archive alone (then kl_uefi_shutdown() releases the EFI providers
 * before ExitBootServices). kl_internal_http_conn_pool_free closes every accepted child's socket
 * (draining its EFI tokens), so after this the socket provider's live count is 0: the
 * precondition for a clean ExitBootServices. Hosted-only pieces (async-op cancel, the
 * self-pipe, the AF_UNIX unlink) are compiled out under KEEL_FREESTANDING. */
void kl_http_server_free(KlHttpServer *s) {
    /* Teardown begins on the loop first, before any callback below can post into it: a fork()ed
     * child freeing a server it inherited has its submissions refused from here on. */
    kl_event_ctx_teardown_begin(&s->ev);
    /* Invalidate the accept liveness token BEFORE any teardown: a slot lease released
     * while connections drain below must see accept_alive == 0 and no-op, never touching the
     * about-to-be-destroyed listener/pool. Ordered first, before the pool is freed. */
    s->accept_alive = 0;
    /* The free is in progress from here on: its terminal callbacks run outside every frame, and
     * kl_async_suspend admits them while this is set (the cancel pass below cancels what they
     * suspend). Set before the first one runs, and never cleared: nothing runs the loop again. */
    s->freeing = 1;

#ifndef KEEL_FREESTANDING
    /* Cancel all active async ops (idempotent terminal: fires on_cancel once, removes
     * each op from the list). Freestanding has no async suspend (no thread pool). */
    kl_internal_async_cancel_all(s);
#endif

    if (s->file_io) {                 /* NULL on freestanding (kl_file_io_create guarded) */
        s->file_io->destroy(s->file_io);
        s->file_io = NULL;
    }

    /* Complete the accept listener's close/detachment contract WHILE the event context, listen
     * handle, and pool still exist: the listener must reach CLOSED here
     * rather than being abandoned LISTENING with a held reservation + posted accepts. */
    if (s->accept_via_listener) {
        kl_listener_close(&s->accept_listener);
        /* Readiness close disarms the listen interest and returns every credit synchronously, so
         * the listener is already detached. A COMPLETION close only REQUESTED cancellation; the
         * posted accepts retire only once physically completed + reaped. Do it in a guaranteed,
         * memory-safe, no-completion-lost order:
         *   (1) close the listen socket: freestanding-safe; forces every posted IOCP AcceptEx to
         *       complete (closesocket cancels its overlapped I/O). kl_internal_http_server_close_listener below
         *       then only does the owned-AF_UNIX node removal (fd already invalid).
         *   (2) kl_internal_comp_shutdown_accepts: the backend GUARANTEES every posted accept will complete
         *       (io_uring unconditionally submits a cancel per accept; pollcomp marks them aborted;
         *       IOCP relies on the closed listen socket). Returns -1 only if it could not force.
         *   (3) reap through the NORMAL completion path until confirmed detachment: each kl_internal_comp_run
         *       DEQUEUES every completion before freeing it (no OVERLAPPED use-after-free) and routes
         *       every dequeued entry ordinarily; accepts retire the listener; unrelated read/write/
         *       udp/watcher completions get their normal teardown handling, NONE lost. Guaranteed to
         *       terminate: the forced accept completions are pending and each blocking drain reaps
         *       them. If the force failed we skip the loop (the backend close is the physical
         *       backstop) rather than risk an unbounded wait. */
        if ((kl_internal_event_caps(&s->ev.loop) & KL_EVENT_CAP_COMPLETION) &&
            !kl_listener_is_detached(&s->accept_listener)) {
            if (kl_handle_valid(s->listen_fd)) {
                kl_sock_close(s->ev.sockets, s->listen_fd);
                s->listen_fd = KL_INVALID_SOCKET;
            }
            /* Force + teardown-reap (see kl_internal_http_comp_quiesce_accepts): a teardown-specific
             * dispatcher routes ONLY ACCEPT to the listener and drops every other completion
             * without dispatch, so no HTTP step / consumer callback / timer runs here; safe now
             * that async ops + file_io are already destroyed. Returns -1 only if the force could
             * not be guaranteed, in which case the backend close below is the physical backstop. */
            (void)kl_internal_http_comp_quiesce_accepts(s);
        }
    }

    /* Close the listen socket. Hosted also unlinks an owned AF_UNIX path; a freestanding
     * EFI server has only the TCP listener, so close it directly. */
#ifndef KEEL_FREESTANDING
    kl_internal_http_server_close_listener(s);
#else
    if (kl_handle_valid(s->listen_fd)) {
        kl_sock_close(s->ev.sockets, s->listen_fd);
        s->listen_fd = KL_INVALID_SOCKET;
    }
#endif

    /* Terminate the protocol sessions while the event context is still alive. The order of the
     * whole teardown is: end the suspended ops (on_cancel) and stop accepting (above), then end
     * the sessions (WebSocket on_close, each HTTP/2 stream's close notification), free the event
     * context, and only then release the connections and the remaining infrastructure.
     *
     * Inside those terminal callbacks the loop is live but no longer runs: kl_timer_add /
     * kl_timer_cancel and kl_watcher_add / _mod / _del work, and what they arm is released by the
     * event context free below without ever being delivered. Every slot is closing before the
     * first of them runs, so a posted send is refused on a completion loop and kl_async_suspend is
     * refused; an HTTP/2 stream write is only queued, and a WebSocket write on readiness is best
     * effort. kl_http_server_stop sets flags and signals the stop wakeup, whose pipe is closed only
     * after this pass. Calling kl_http_server_run or kl_http_server_free from them is not allowed.
     * (The on_cancel callbacks above ran before any slot was marked: see kl_http_server_free in
     * http_server.h for what they may do.)
     *
     * Completion ownership: the connections' posted receives and sends stay posted through this
     * pass and are reclaimed, never dispatched, by kl_event_ctx_free; none of them references
     * session memory (receives land in the slot's read_buf, sends in its output queue, both freed
     * by kl_internal_http_conn_pool_free after the reclaim), so no completion is delivered after a session's
     * terminal callback and no buffer is freed under a posted operation. */
    kl_internal_http_conn_pool_end_sessions(&s->pool);

    /* Tear down the stop-wakeup self-pipe (never opened on freestanding, stop_wake_rd
     * stays KL_INVALID_SOCKET, so this is skipped). */
    if (kl_handle_valid(s->stop_wake_rd)) {
        kl_watcher_del(&s->ev, s->stop_wake_rd);
        KlPlatWakeup w = { s->stop_wake_rd, s->stop_wake_wr };
        kl_plat_wakeup_close(&w);
        s->stop_wake_rd = s->stop_wake_wr = KL_INVALID_SOCKET;
    }
    kl_event_ctx_free(&s->ev);
    if (s->proxy_cidrs) {             /* NULL on freestanding (PROXY block guarded in init) */
        kl_free(&s->alloc_storage, s->proxy_cidrs,
                (size_t)s->proxy_cidr_count * sizeof(KlCidr));
        s->proxy_cidrs = NULL;
        s->proxy_cidr_count = 0;
    }
    kl_internal_http_conn_pool_free(&s->pool);      /* closes every live accepted-child socket; its
                                            * sessions already ended above */
    /* No carry pass runs during the free (it runs only inside the loop), and the pool's marks went
     * with it: the count returns to 0. */
    s->carry_due_count = 0;
    s->carry_pass_running = 0;
    kl_http_router_free(&s->router);
    if (s->config.tls && s->config.tls->ctx_destroy) {
        s->config.tls->ctx_destroy(s->config.tls->ctx);
    }
    if (s->config.compress && s->config.compress->ctx_destroy) {
        s->config.compress->ctx_destroy(s->config.compress->ctx);
    }
}

/* ── HTTP/2 settle pass ───────────────────────────────────────────────────────
 * Run once per loop iteration, last before the wait, on both event models: everything that can
 * write ran in the previous iteration (dispatch, sweeps, deadlines, timers), so output an HTTP/2
 * producer wrote from outside its connection's events is flushed here, outside every producer's
 * call, rather than from a timer that could fail to arm. Each connection is settled at most once
 * per pass, so a producer that writes from every edge costs one flush per iteration, not a loop
 * that never waits. */
void kl_internal_http_server_settle_h2(KlHttpServer *s) {
    /* No HTTP/2 configured: no connection can reach the HTTP2 state, so no scan. */
    if (!s->config.h2) return;
    const KlHttp2ServerHooks *h2h = kl_internal_http2_server_hooks();
    if (!h2h || !h2h->settle) return;
    for (int i = 0; i < s->pool.capacity; i++) {
        KlHttpConn *c = &s->pool.conns[i];
        if (c->state == KL_HTTP_CONN_HTTP2) h2h->settle(c);
    }
}

/* Must the wait not block: did something become due for the settle pass after it ran (a producer
 * that wrote from an edge or close notification it fired, or from any callback the loop ran after
 * it, such as a completion loop's writable edges)? Checked last before the wait. */
int kl_internal_http_server_settle_h2_due(const KlHttpServer *s) {
    if (!s->config.h2) return 0;
    const KlHttp2ServerHooks *h2h = kl_internal_http2_server_hooks();
    if (!h2h || !h2h->settle_due) return 0;
    for (int i = 0; i < s->pool.capacity; i++) {
        const KlHttpConn *c = &s->pool.conns[i];
        /* A completion connection closing over a posted receive keeps its state until that
         * receive retires: nothing is due for it, and counting it would keep the loop from waiting. */
        if (c->state == KL_HTTP_CONN_HTTP2 && !c->comp_closing && h2h->settle_due(c)) return 1;
    }
    return 0;
}

/* ── Dispatch carry ────────────────────────────────────────────────────────────
 * docs/architecture/dispatch_carry.md; declarations in http_internal.h. Freestanding-safe: the EFI
 * server's completion loop runs the same pass and due check. */

void kl_internal_http_conn_carry_mark(KlHttpConn *c) {
    KlHttpServer *s = kl_http_server_of_conn(c);
    if (!s || c->carry_due) return;
    c->carry_due = 1;
    s->carry_due_count++;
}

void kl_internal_http_conn_carry_clear(KlHttpServer *s, KlHttpConn *c) {
    if (!c->carry_due) return;
    c->carry_due = 0;
    if (s->carry_due_count > 0) s->carry_due_count--;
}

void kl_internal_http_conn_carry_mark_held(KlHttpConn *c, KlHttpConnState st) {
    if (c->comp_driven) return;
    switch (st) {
    case KL_HTTP_CONN_READING_BODY:
        if (c->body_kept > 0 || c->body_complete_owed) { kl_internal_http_conn_carry_mark(c); return; }
        break;
    case KL_HTTP_CONN_READING:
    case KL_HTTP_CONN_WEBSOCKET:
    case KL_HTTP_CONN_HTTP2:
        break;
    case KL_HTTP_CONN_PROXY_HEADER:
    case KL_HTTP_CONN_TLS_HANDSHAKE:
    case KL_HTTP_CONN_PROCESSING:
    case KL_HTTP_CONN_SENDING:
    case KL_HTTP_CONN_DRAINING:
    case KL_HTTP_CONN_SUSPENDED:
    case KL_HTTP_CONN_CLOSED:
        return;
    }
    /* KlTls.pending() is nonzero whenever a read would return data without another socket read
     * (tls.h): what it counts no readiness event will report. */
    if (c->tls && c->tls->pending && c->tls->pending(c->tls) > 0)
        kl_internal_http_conn_carry_mark(c);
}

void kl_internal_http_conn_carry_resumed(KlHttpConn *c) {
    const KlHttpServer *s = kl_http_server_of_conn(c);
    if (!s) return;
    c->carry_resume_iter = s->carry_iter;
    if (s->carry_pass_running) c->carry_fired = 1;
}

int kl_internal_http_conn_resumed_this_iteration(const KlHttpConn *c) {
    const KlHttpServer *s = kl_http_server_of_conn(c);
    return s && s->carry_iter != 0 && c->carry_resume_iter == s->carry_iter;
}

int kl_internal_http_conn_carry_drivable(const KlHttpConn *c) {
    if (c->comp_closing) return 0;
    switch (c->state) {
    case KL_HTTP_CONN_READING:
    case KL_HTTP_CONN_WEBSOCKET:
    case KL_HTTP_CONN_HTTP2:
        return 1;
    case KL_HTTP_CONN_READING_BODY:
        /* Not paused, and not complete (parked) unless kept bytes or an owed on_complete remain. */
        return !c->stream.read_paused &&
               (!kl_http_conn_body_done(c) || c->body_kept > 0 || c->body_complete_owed);
    case KL_HTTP_CONN_PROXY_HEADER:
    case KL_HTTP_CONN_TLS_HANDSHAKE:
    case KL_HTTP_CONN_PROCESSING:
    case KL_HTTP_CONN_SENDING:
    case KL_HTTP_CONN_DRAINING:
    case KL_HTTP_CONN_SUSPENDED:
    case KL_HTTP_CONN_CLOSED:
        return 0;
    }
    return 0;
}

/* The carry pass: in pool order, each marked, drivable connection not already fired in this pass is
 * fired, cleared and driven once, from no frame of its own (dispatch_depth 0), with the same authority
 * an event drive has. A drive's own exit marks again what it leaves held; carry_fired keeps it from a
 * second drive in this pass. A handler a drive runs may resume another connection: the resume entry
 * points fire it (kl_internal_http_conn_carry_resumed), so it waits for the next pass even when its slot comes
 * later. A marked connection that is not drivable (sending, suspended, paused, parked, closing) keeps
 * its mark and is skipped. */
void kl_internal_http_server_carry(KlHttpServer *s, KlHttpCarryDriveFn drive) {
    s->carry_iter++;              /* a new iteration starts with its pre-wait block */
    if (s->carry_due_count == 0) return;
    for (int i = 0; i < s->pool.capacity; i++) s->pool.conns[i].carry_fired = 0;
    s->carry_pass_running = 1;
    for (int i = 0; i < s->pool.capacity; i++) {
        KlHttpConn *c = &s->pool.conns[i];
        if (!c->carry_due || c->carry_fired) continue;
        if (!kl_internal_http_conn_carry_drivable(c)) continue;
        c->carry_fired = 1;
        kl_internal_http_conn_carry_clear(s, c);
        drive(s, c);
    }
    s->carry_pass_running = 0;
}

/* Unlike the writable-edge rule, a connection fired in this pass and marked again counts: its next
 * drive needs the next pass, and each drive consumes held input or clears the mark, so the zero
 * waits this asks for end with the input. A marked connection that is not drivable does not count. */
int kl_internal_http_server_carry_due(const KlHttpServer *s) {
    if (s->carry_due_count == 0) return 0;
    for (int i = 0; i < s->pool.capacity; i++) {
        const KlHttpConn *c = &s->pool.conns[i];
        if (c->carry_due && kl_internal_http_conn_carry_drivable(c)) return 1;
    }
    return 0;
}

void kl_internal_http_server_carry_check(const KlHttpServer *s) {
#ifdef KEEL_DEBUG
    int marks = 0;
    for (int i = 0; i < s->pool.capacity; i++) marks += s->pool.conns[i].carry_due ? 1 : 0;
    assert(marks == s->carry_due_count && "carry_due_count out of step with the marks");
#else
    (void)s;
#endif
}

/* ── Completion run-loop tick (the freestanding server's whole loop body) ──────
 * One iteration of the completion event loop, factored out of kl_http_server_run so
 * BOTH the hosted completion backends (io_uring/IOCP/pollcomp) and a freestanding
 * EFI server share it verbatim. Uses only completion/timer/async seams. Returns 0
 * to continue the loop, -1 to break (the completion tick reported a fatal error).
 * The caller owns the `while (running)` guard + drain/running atomics.
 *
 * Two entries. kl_internal_http_server_run_completion_loop is the run entry of a server that never calls
 * kl_http_server_run (a freestanding one drives it in a loop of its own): it closes registration
 * on its first tick, before the tick accepts or matches anything. kl_internal_http_server_completion_tick
 * is the same tick without that check, for kl_http_server_run, which closed registration before
 * its loop (its only caller; the hosted loop does no per-tick registration work). */
int kl_internal_http_server_run_completion_loop(KlHttpServer *s) {
    if (!kl_atomic_load_int(&s->run_started)) (void)kl_internal_http_server_open_run(s);
    return kl_internal_http_server_completion_tick(s);
}

int kl_internal_http_server_completion_tick(KlHttpServer *s) {
    /* Bound the tick by the nearest async-op deadline / timer so they fire on time
     * (the completion loop is a full event loop; watchers relayed via
     * KL_COMP_WATCHER; timers + async deadlines serviced here). */
    kl_internal_http_server_carry_check(s);
    /* The pre-wait block, in order: the carry pass (held input marked in the previous iteration,
     * one drive per marked connection), the HTTP/2 settle pass, the writable stream edges, then the
     * due checks, last, so a mark or an output a callback of the passes sets keeps the wait from
     * blocking (docs/architecture/dispatch_carry.md, 4.3). */
    kl_internal_http_server_carry(s, kl_internal_http_comp_carry_drive);
    /* HTTP/2 output written outside its connection's events goes first: a producer it notifies
     * may install a writable callback, whose edge the pass below fires. */
    kl_internal_http_server_settle_h2(s);
    /* Last tick's dispatch, sweeps and timers may have installed a writable callback on a stream
     * whose output already went: its edge fires here, before the wait, as readiness's write watch
     * (kl_internal_async_sync_stream_interest) would. An edge's producer may write HTTP/2 output, which
     * the settle check below then does not leave waiting for the next wake-up. */
    const int edge_due = kl_internal_http_comp_stream_edges(s);
    const int h2_due = kl_internal_http_server_settle_h2_due(s);
    const int carry_due = kl_internal_http_server_carry_due(s);
    uint64_t cnow = kl_monotonic_ms();
    int cwait = (edge_due || h2_due || carry_due) ? 0 : KL_POLL_TIMEOUT_MS;
    for (const KlAsyncOp *aop = s->async_ops; aop; aop = aop->next) {
        if (aop->deadline_ms > 0) {
            if (cnow >= aop->deadline_ms) { cwait = 0; break; }
            uint64_t rem = aop->deadline_ms - cnow;
            if (rem < (uint64_t)cwait) cwait = (int)rem;
        }
    }
    if (s->accept_backoff_until > cnow && s->accept_backoff_until - cnow < (uint64_t)cwait)
        cwait = (int)(s->accept_backoff_until - cnow);   /* wake to post the accept again */
    cwait = kl_timer_next_timeout(&s->ev, cwait);
    cwait = kl_internal_http_server_drain_wait(s, cnow, cwait);
    if (kl_internal_http_comp_run(s, cwait) < 0)
        return -1;
    cnow = kl_monotonic_ms();
    /* Idle-timeout sweep on the completion loop too (slowloris defense); the
     * completion path never falls through to the readiness sweep in http_server.c. */
    kl_internal_http_server_sweep_conn_timeouts(s, cnow, 1);
#ifndef KEEL_FREESTANDING
    kl_internal_async_sweep_deadlines(s, cnow);              /* async-op deadlines (none can exist freestanding) */
#endif
    kl_timer_fire(&s->ev);                          /* due one-shot timers */
    kl_internal_http_server_drain_progress(s, cnow);              /* graceful drain (completion loop) */
    return 0;
}

/* ── Idle-timeout sweep + graceful-drain (shared by both run-loop branches) ────
 * Moved here from http_server.c so the freestanding completion server has them
 * in-archive. WebSocket/HTTP-2 are reached only through the upgrade seam, so these
 * name no ws/h2 symbol; a freestanding HTTP/1.1 build leaves the hooks NULL. */

/* Release a connection and resume the listen socket if it was paused due to pool
 * exhaustion. Called from the event loop, timeout sweep, and async completion. */
void kl_internal_http_server_conn_release(KlHttpServer *s, KlHttpConn *c) {
    /* A committed response the driver did not finish ends with its connection: its access log entry
     * (FAILED unless it was in fact transmitted in full), first, while the request, the slot's
     * buffers and the server are all intact. When this release is what cancels a suspension (the
     * connection died while suspended) the entry runs before that op's on_cancel; when the
     * suspension was cancelled first (async_cancel_close, then this release; kl_http_server_free's
     * cancel pass, then the session-end pass) it runs after it. Once per response: the deferred
     * release (the last completion calls this a second time) finds it logged. */
    kl_internal_http_conn_log_ended(c);
    /* A mark never outlives its connection: cleared here, on a direct release and again on the
     * deferred one (the last completion calls this a second time). */
    kl_internal_http_conn_carry_clear(s, c);
    /* Completion loop: an op still posted on this connection will complete against it, so the slot
     * cannot go back to the pool yet. Cancel what is posted and let the last completion release it
     * (completion_http_server.c). A second release meanwhile is the same request: a no-op. */
    if (c->comp_closing) return;
    /* A suspended connection that dies (its client reset, a send failed) ends its async op here:
     * on_cancel, as the contract says, and the op leaves the server's list, so a later
     * kl_async_complete is a no-op instead of resuming a slot already back in the pool.
     * Freestanding has no async suspend (async.c is not built there). */
#ifndef KEEL_FREESTANDING
    if (c->async_op) kl_internal_async_cancel_detached(s, c);
#endif
    if (c->comp_ops > 0) {
        c->comp_closing = 1;
        kl_internal_comp_cancel(&s->ev, c->stream.fd);
        return;
    }
    if (s->accept_via_listener) {
        /* Split-credit accept path: return the physical KlHttpConn to the pool FIRST, then
         * consume the admission lease. The lease's release returns the credit and resumes the
         * listener, which may immediately reserve + arm + accept, so the KlHttpConn must already be
         * back on the free list before the notification fires. */
        KlSlotLease lease = c->slot_lease;
        memset(&c->slot_lease, 0, sizeof(lease));   /* clear the owned copy on the conn */
        kl_internal_http_conn_release(&s->pool, c);
        kl_slot_lease_release(&lease);
        return;
    }
    kl_internal_http_conn_release(&s->pool, c);
    if (s->listen_paused && s->pool.free_list) {
        kl_event_add(&s->ev.loop, s->listen_fd, KL_EVENT_READ, NULL);
        s->listen_paused = 0;
    }
}

static const char kl_408_response[] =
    "HTTP/1.1 408 Request Timeout\r\n"
    "Content-Length: 0\r\n"
    "Connection: close\r\n"
    "\r\n";

/* The sweep's graceful end of an HTTP/2 connection (its session done, or timed out idle after its
 * GOAWAY): the protocol's linger (h2h->finish), driven on the connection's own model as the dispatch
 * would (readiness: the drain's interest armed; completion: the output sent, the half-close after
 * it, a receive posted). 1 if it lingers or was closed, 0 to close it as before (a failed session,
 * the drain disabled, a connection the completion driver does not own). */
static int server_h2_finish(KlHttpServer *s, KlHttpConn *tc, int completion_loop, int timed_out) {
    const KlHttp2ServerHooks *h2h = kl_internal_http2_server_hooks();
    if (!h2h || !h2h->finish || (completion_loop && !tc->comp_driven)) return 0;
    if (h2h->finish(tc, timed_out) != KL_HTTP_CONN_DRAINING) return 0;
    if (completion_loop) {
        kl_internal_http_comp_linger(s, tc);
    } else if (kl_event_mod(&s->ev.loop, tc->stream.fd, kl_internal_http_server_drain_mask(s, tc),
                            &tc->stream) < 0) {
        kl_event_del(&s->ev.loop, tc->stream.fd);
        kl_internal_http_server_conn_release(s, tc);
    }
    return 1;
}

void kl_internal_http_server_sweep_conn_timeouts(KlHttpServer *s, uint64_t now, int completion_loop) {
    uint64_t timeout = (uint64_t)s->config.read_timeout_ms;
    uint64_t body_timeout = s->config.body_timeout_ms > 0
                            ? (uint64_t)s->config.body_timeout_ms
                            : timeout;
    /* < 0 disables the header deadline (the idle timeout alone, as before it existed). */
    const int header_deadline = s->config.header_timeout_ms >= 0;
    uint64_t header_timeout = s->config.header_timeout_ms > 0
                              ? (uint64_t)s->config.header_timeout_ms
                              : timeout;
    /* Completion: an accept post that failed for a moment left the listener paused with nothing
     * posted, and no connection may be left to free a slot and resume it. Try again every sweep
     * (a no-op while accepts are posted, or while the pool is full). */
    const int draining = kl_atomic_load_int(&s->draining);
    if (completion_loop && s->accept_via_listener && !draining)
        kl_listener_notify_slot_free(&s->accept_listener);
    for (int i = 0; i < s->pool.capacity; i++) {
        KlHttpConn *tc = &s->pool.conns[i];
        /* Completion: a posted send that moved bytes since the last sweep is progress, as a
         * completion would be. A response can be one send op until all of it is out (the engine
         * re-posts the rest of a partial send itself), so without this a long download that keeps
         * moving was cut off at the read timeout: checked first, so a connection closing once its
         * output is out (a streamed response ends that way) is covered too. */
        if (completion_loop) (void)kl_internal_http_conn_comp_note_progress(tc, now);
        /* Completion: a connection closing once its queued TLS output is out stays in the pool
         * until that output goes; a client that never reads must not hold the slot for good. */
        if (completion_loop &&
            (tc->state == KL_HTTP_CONN_CLOSED || tc->state == KL_HTTP_CONN_WEBSOCKET) &&
            tc->comp_tlsq_then_close &&
            !tc->comp_closing && now - tc->last_active_ms > timeout) {
            kl_internal_http_server_conn_release(s, tc);   /* cancels the send; its completion releases */
            continue;
        }
        if (tc->state == KL_HTTP_CONN_CLOSED || tc->state == KL_HTTP_CONN_PROCESSING)
            continue;
        /* Suspended: exempt from idle timeout; has its own deadline */
        if (tc->state == KL_HTTP_CONN_SUSPENDED)
            continue;
        /* Draining (#278): exempt from the idle timeout, which would otherwise try to send a 408 on
         * a connection whose final response is already out. It carries its own deadline, so a client
         * that simply stops sending is closed by the drain rather than left parked. */
        if (tc->state == KL_HTTP_CONN_DRAINING) {
            /* Completion: the posted receive is what drains (comp_on_read), so only the deadline is
             * checked here. kl_internal_http_conn_drain_step reads the socket synchronously, which on io_uring
             * and IOCP (blocking accepted sockets) parked the whole loop on a client that went quiet,
             * and with TLS took ciphertext away from the engine. The deadline counts from when the
             * drain's output is out: while that output is still queued ahead of the half-close
             * (comp_tlsq_then_shutwr), a send that moved since the last look restarted it above
             * (kl_internal_http_conn_comp_note_progress), so a client still reading the tail is not cut off
             * under it. Output that does not move leaves the deadline as it was set, and a client
             * that never reads is released then. */
            if (completion_loop) {
                if (now >= tc->drain_deadline_ms)
                    kl_internal_http_server_conn_release(s, tc);   /* cancels the receive; released by its completion */
                continue;
            }
            int was_stopped = tc->answer_linger_stopped;
            if (kl_internal_http_conn_drain_step(tc, now) == KL_HTTP_CONN_CLOSED) {   /* readiness */
                kl_event_del(&s->ev.loop, tc->stream.fd);
                kl_internal_http_server_conn_release(s, tc);
            } else if (tc->answer_linger_stopped && !was_stopped) {
                /* This read reached the linger's cap: read no more, watch only for the hang-up
                 * (where the loop can), as the dispatch's transition does. */
                if (kl_event_mod(&s->ev.loop, tc->stream.fd, kl_internal_http_server_drain_mask(s, tc),
                                 &tc->stream) < 0) {
                    kl_event_del(&s->ev.loop, tc->stream.fd);
                    kl_internal_http_server_conn_release(s, tc);
                }
            }
            continue;
        }
        /* WebSocket: exempt from HTTP idle timeout, check close deadline (seam). (Send progress,
         * HTTP/2's included, was counted at the top of the loop.) */
        if (tc->state == KL_HTTP_CONN_WEBSOCKET) {
            /* A terminal output fence already uses the close-after-output idle
             * window above; a WS handshake timer must not retire its held reply. */
            if (completion_loop && tc->comp_tlsq_then_close) continue;
            const KlWsServerHooks *wsh = kl_internal_ws_server_hooks();
            if (wsh) {
                if (wsh->auto_ping) wsh->auto_ping(tc, now, timeout);
                if (wsh->check_close_timeout && wsh->check_close_timeout(tc, now)) {
                    if (completion_loop && tc->comp_driven) {
                        /* Close once what is already queued is out, as a readiness close still
                         * delivers what the kernel holds: cancelling would drop frames sent before
                         * the one that ended the connection. A client that never reads is reaped by
                         * the close-after-output timeout above. */
                        kl_internal_http_comp_tls_finish(s, tc, 0);
                    } else if (completion_loop) {
                        kl_internal_comp_cancel(&s->ev, tc->stream.fd);
                    } else {
                        kl_event_del(&s->ev.loop, tc->stream.fd);
                        kl_internal_http_server_conn_release(s, tc);
                    }
                }
            }
            continue;
        }
        /* HTTP/2: a request still arriving is bounded by its own deadline (the expire hook); a
         * connection with no stream open and no stream activity is idle, and is timed out like any
         * other idle connection; one whose session is done (a graceful GOAWAY out, no stream left)
         * or failed is ended now. Two kinds of end:
         *   - graceful (a done session, an idle timeout): the GOAWAY, then the lingering half-close
         *     (h2h->finish): the client's frames that cross it are discarded, so the output already
         *     admitted (the GOAWAY, the end of a response) is not reset away;
         *   - a failed session (its transport broke): closed now, nothing can be delivered.
         * A forced end (the drain deadline, a second stop, kl_http_server_free) releases whatever is
         * left, lingering or not, and delivery is not guaranteed then. */
        if (tc->state == KL_HTTP_CONN_HTTP2) {
            /* A completion connection already being released (comp_closing: its posted ops are
             * cancelled, the last completion releases it) keeps its state until then: it is not
             * ended again, as the settle due check does not count it either. */
            if (tc->comp_closing) continue;
            const KlHttp2ServerHooks *h2h = kl_internal_http2_server_hooks();
            if (!h2h) continue;
            /* Each stream's request has the HTTP/1.1 body deadline (absolute, from its head): one
             * that has not ended in time is answered 408 on its own stream (flushed now, so it is
             * ahead of any FIN; the connection goes on). A header block has the head deadline: one
             * not complete in time ends the connection, as an idle one is ended. */
            int late_head = h2h->expire &&
                            h2h->expire(tc, now, body_timeout, header_deadline ? header_timeout : 0);
            int done = h2h->done && h2h->done(tc);
            if (!done && !late_head && !(h2h->idle && h2h->idle(tc, now, timeout)))
                continue;
            /* An idle or late-head close says so first: a graceful GOAWAY (RFC 9113 6.8), flushed.
             * A done session sent its GOAWAY already (a no-op here). */
            if (!done && h2h->drain_shutdown) h2h->drain_shutdown(tc);
            /* Graceful: the linger. A done session (its last stream answered, a 408 included) owes
             * the client that output: the answer's bounds. A timeout's end (not done: idle, or a
             * header block past its deadline, its GOAWAY just out) has the drain's short bounds, so
             * a client that timed out gets no second read_timeout. Either way the half-close follows
             * the output already handed to the transport. */
            if (server_h2_finish(s, tc, completion_loop, !done)) continue;
            /* A failed session, the drain disabled, a connection the completion driver does not
             * own: closed, as before the linger. */
            if (completion_loop && tc->comp_driven) {
                /* The GOAWAY is on the output queue (with TLS, possibly still in the engine): send
                 * it, then close once it is out. The receive still posted completes on its own. */
                kl_internal_http_comp_tls_finish(s, tc, 0);
            } else if (completion_loop) {
                kl_internal_http_server_conn_release(s, tc);   /* cancels the receive; released by it */
            } else {
                kl_event_del(&s->ev.loop, tc->stream.fd);
                kl_internal_http_server_conn_release(s, tc);
            }
            continue;
        }
        /* A graceful drain ends keep-alive: a connection that has answered a request and waits for
         * its next one, with nothing of it received (not in the read buffer, not held by the TLS
         * engine), is closed now rather than holding the drain until its deadline. Quietly: no
         * request is outstanding, so there is nothing to answer, and an HTTP client retries a request
         * on a reused connection it finds closed. A connection that has not sent its first request
         * yet is left to send it (or to its read timeout, or the drain's deadline). Idle as the read
         * timeout below means it (kl_internal_http_conn_idle). */
        if (draining && tc->served_request && kl_internal_http_conn_idle(tc)) {
            if (completion_loop) {
                kl_internal_comp_cancel(&s->ev, tc->stream.fd);   /* abort the receive → released by its completion */
            } else {
                kl_event_del(&s->ev.loop, tc->stream.fd);
                kl_internal_http_server_conn_release(s, tc);
            }
            continue;
        }
        /* TLS handshake time counts against read timeout */
        int timed_out = (now - tc->last_active_ms > timeout);
        /* Body deadline: absolute time from body start, not resettable. */
        if (!timed_out && tc->state == KL_HTTP_CONN_READING_BODY &&
            tc->body_start_ms > 0 &&
            now - tc->body_start_ms > body_timeout) {
            timed_out = 1;
        }
        /* Header deadline: absolute time from the accept (first request) or the request's first
         * bytes (keep-alive), not extended by further fragments (which do refresh last_active_ms).
         * Only before dispatch: once the head is complete the body deadline and the other phases'
         * rules apply. */
        if (!timed_out && header_deadline &&
            (tc->state == KL_HTTP_CONN_READING || tc->state == KL_HTTP_CONN_TLS_HANDSHAKE ||
             tc->state == KL_HTTP_CONN_PROXY_HEADER) &&
            tc->hdr_start_ms > 0 &&
            now - tc->hdr_start_ms > header_timeout) {
            timed_out = 1;
        }
        if (timed_out) {
            if (completion_loop && tc->comp_tls_control_pending) {
                /* A queued success can cross cancellation. The provider owns a paused
                 * control flight, so commit expiry before a late send can resume it. */
                kl_internal_http_server_conn_release(s, tc);
                continue;
            }
            /* Idle expiration, not a request timing out: no byte of a request has arrived since the
             * accept or the previous response (kl_internal_http_conn_idle), so nothing is outstanding and no
             * response is owed. Closed quietly, a FIN and no bytes, as the drain above closes it: an
             * unsolicited 408 is read by a keep-alive client as the answer to the request it may be
             * sending at that moment. Completion: the release cancels the posted receive and its
             * completion releases the slot (comp_closing), so input that crosses the cancel is not
             * read as a request. */
            if (kl_internal_http_conn_idle(tc)) {
                if (!completion_loop) kl_event_del(&s->ev.loop, tc->stream.fd);
                kl_internal_http_server_conn_release(s, tc);
                continue;
            }
            /* Cancel pending async file read before release (readiness io_uring path) */
            if (tc->file_io_phase == 1 && tc->file_io) {
                tc->file_io->cancel(tc->file_io, tc->stream.fd);
                tc->file_io_phase = 3;  /* FILE_IO_CANCELLING */
                continue;  /* wait for cancel CQE in next tick */
            }
            if (tc->file_io_phase == 3)
                continue;  /* FILE_IO_CANCELLING: still waiting */
            /* Completion, body read paused: nothing is posted, so there is no op to cancel and no
             * completion would ever release the slot (or carry a 408 out). Release it now. Nothing is
             * posted for a complete body never answered either, but that client is owed the 408: its
             * send carries it out below, and the drain posts its own receive. */
            const int unanswered = completion_loop && tc->state == KL_HTTP_CONN_READING_BODY &&
                                   !tc->comp_recv_posted && kl_http_conn_body_done(tc) &&
                                   !tc->comp_closing;   /* that one ends by its last completion */
            /* A body marked for the carry pass (resumed, or holding input in its engine) is read on
             * by that pass, as a posted receive would read it: it is owed the 408 below, not a
             * silent release. */
            if (completion_loop && tc->state == KL_HTTP_CONN_READING_BODY && !tc->comp_recv_posted &&
                !tc->carry_due && !unanswered) {
                kl_internal_http_server_conn_release(s, tc);
                continue;
            }
            /* A request timing out (part of a head, or a body, received): its best-effort 408 (skip
             * for TLS handshake, no HTTP framing yet). */
            if (tc->state == KL_HTTP_CONN_READING ||
                tc->state == KL_HTTP_CONN_READING_BODY) {
                kl_internal_http_conn_carry_clear(s, tc);   /* answered now: nothing held is read on */
                /* 408 is a final response too, so it goes through the same ownership point; a
                 * timed-out upload is precisely the case with unread body left (#278). A partial
                 * head (a slow drip cut off by the header deadline) has no framing yet, and its
                 * sender may still be sending. */
                KlHttpConnState rs = (tc->state == KL_HTTP_CONN_READING && tc->stream.read_len > 0)
                    ? kl_internal_http_conn_reject_head(tc, kl_408_response, sizeof(kl_408_response) - 1)
                    : kl_internal_http_conn_reject_final(tc, kl_408_response, sizeof(kl_408_response) - 1);
                /* Completion: the 408 is on the output queue (with TLS, possibly still in the
                 * engine), and the receive that is posted may never complete: send it now, then
                 * drain or close once it is out. */
                /* SENDING: the head of a streamed answer was already out, so no 408 was written; the
                 * answer is finished first (reading and discarding the body meanwhile), then the
                 * connection ends through the drain, on both loops. */
                if (rs == KL_HTTP_CONN_SENDING) {
                    if (completion_loop && tc->comp_driven) {
                        kl_internal_http_comp_resume(s, tc);
                    } else if (kl_event_mod(&s->ev.loop, tc->stream.fd,
                                            (KlEventMask)(KL_EVENT_WRITE |
                                                ((tc->reject_discard && !tc->reject_input_done)
                                                     ? KL_EVENT_READ : 0)),
                                            &tc->stream) < 0) {
                        kl_event_del(&s->ev.loop, tc->stream.fd);
                        kl_internal_http_server_conn_release(s, tc);
                    }
                    continue;
                }
                if (completion_loop && tc->comp_driven) {
                    if (unanswered && rs == KL_HTTP_CONN_DRAINING)
                        kl_internal_http_comp_linger(s, tc);
                    else
                        kl_internal_http_comp_tls_finish(s, tc, rs == KL_HTTP_CONN_DRAINING);
                    continue;
                }
                if (rs == KL_HTTP_CONN_DRAINING) {
                    /* Drain first; the branch above closes it when a bound is reached. Its interest
                     * is the drain's (a close_notify a full socket refused needs WRITE). */
                    if (kl_event_mod(&s->ev.loop, tc->stream.fd, kl_internal_http_server_drain_mask(s, tc),
                                     &tc->stream) < 0) {
                        kl_event_del(&s->ev.loop, tc->stream.fd);
                        kl_internal_http_server_conn_release(s, tc);
                    }
                    continue;
                }
            }
            if (completion_loop && (tc->state == KL_HTTP_CONN_TLS_HANDSHAKE ||
                                    tc->state == KL_HTTP_CONN_PROXY_HEADER)) {
                /* A successful packet may already be queued when cancellation reaches the
                 * backend. Commit the timeout before cancelling: the last completion releases
                 * the slot. A late PROXY header must not start a new handshake either. */
                kl_internal_http_server_conn_release(s, tc);
            } else if (completion_loop && tc->comp_ops > 0) {
                kl_internal_comp_cancel(&s->ev, tc->stream.fd);   /* abort op → release via its completion */
            } else if (completion_loop) {
                kl_internal_http_server_conn_release(s, tc);      /* nothing posted: no completion will */
            } else {
                kl_event_del(&s->ev.loop, tc->stream.fd);
                kl_internal_http_server_conn_release(s, tc);
            }
        }
    }
}

/* The first drain tick stops listening: a new connection is then refused at connect (and an owned
 * AF_UNIX node removed) instead of waiting in a backlog nobody accepts from, so a load balancer or a
 * fleet fails over at once; this also ends a readiness loop's wakeups on a listen socket it no longer
 * accepts from. Runs on the loop thread (kl_http_server_stop may be a signal handler). The listener's
 * own close contract is followed: readiness detaches at once; completion requests the cancel of every
 * posted accept, and the ordinary loop reaps them (kl_http_server_free completes the detachment if
 * the drain ends first). Autonomous completion backends (no counted listener) accept nothing during
 * a drain already and keep their listener until free. */
static void server_drain_stop_listening(KlHttpServer *s) {
    if (s->drain_listener_closed) return;
    s->drain_listener_closed = 1;
    if (!s->accept_via_listener) return;
    /* Completion: the close requests the cancel of every posted accept by the listen socket
     * (io_uring submits a cancel per op, pollcomp aborts them, IOCP cancels its AcceptEx), and closing
     * the socket below completes an IOCP AcceptEx too. Never kl_internal_comp_shutdown_accepts here: that is
     * the teardown quiesce, and on IOCP it makes the port drop every later completion. */
    kl_listener_close(&s->accept_listener);
    if (kl_internal_event_caps(&s->ev.loop) & KL_EVENT_CAP_COMPLETION) {
        if (kl_handle_valid(s->listen_fd)) {
            kl_sock_close(s->ev.sockets, s->listen_fd);
            s->listen_fd = KL_INVALID_SOCKET;
        }
    } else if (s->listen_registered) {
        kl_event_del(&s->ev.loop, s->listen_fd);
        s->listen_registered = 0;
    }
#ifndef KEEL_FREESTANDING
    kl_internal_http_server_close_listener(s);   /* closes the socket, removes an owned AF_UNIX node */
#else
    if (kl_handle_valid(s->listen_fd)) {
        kl_sock_close(s->ev.sockets, s->listen_fd);
        s->listen_fd = KL_INVALID_SOCKET;
    }
#endif
}

/* The draining flag stays set once a drain ends (and a stop after the run would set it again), so
 * the public query also requires the loop to be running: 0 once the drain has finished and the run
 * has returned. Both are lock-free atomic loads, so this stays safe from any thread. */
int kl_http_server_draining(const KlHttpServer *s) {
    return s ? (kl_atomic_load_int(&s->draining) && kl_atomic_load_int(&s->running)) : 0;
}

int kl_internal_http_server_drain_wait(const KlHttpServer *s, uint64_t now, int wait_ms) {
    if (!kl_atomic_load_int(&s->draining)) return wait_ms;
    if (now >= s->drain_deadline_ms) return 0;
    uint64_t rem = s->drain_deadline_ms - now;
    return (wait_ms < 0 || rem < (uint64_t)wait_ms) ? (int)rem : wait_ms;
}

void kl_internal_http_server_drain_progress(KlHttpServer *s, uint64_t now) {
    if (!kl_atomic_load_int(&s->draining)) return;
    server_drain_stop_listening(s);
    const KlWsServerHooks *wsh = kl_internal_ws_server_hooks();
    const KlHttp2ServerHooks *h2h = kl_internal_http2_server_hooks();
    for (int j = 0; j < s->pool.capacity; j++) {
        if (wsh && wsh->drain_close && s->pool.conns[j].state == KL_HTTP_CONN_WEBSOCKET)
            wsh->drain_close(&s->pool.conns[j]);
        if (h2h && h2h->drain_shutdown && s->pool.conns[j].state == KL_HTTP_CONN_HTTP2)
            h2h->drain_shutdown(&s->pool.conns[j]);
    }
    /* Active: not closed, or (completion) still has ops in flight, such as a TLS response closing once
     * its queued output is out. Stopping under it would cut that output off. */
    int active = 0;
    for (int j = 0; j < s->pool.capacity; j++)
        if (s->pool.conns[j].state != KL_HTTP_CONN_CLOSED || s->pool.conns[j].comp_ops > 0) active++;
    if (active == 0 || now >= s->drain_deadline_ms)
        kl_atomic_store_int(&s->running, 0);
}

/* ── Route + middleware registration (thin router wrappers, seam-only) ───────── */

/* The routing table is fixed once the run starts (http_server.h, kl_http_server_route): a connection
 * keeps the KlHttpRoute its request matched (c->route, an HTTP/2 stream's route) for the whole
 * request, and middleware runs from the tables in place, so a registration that grew an array would
 * leave them pointing into freed memory. The check costs one atomic load at registration, nothing
 * per request. run_started is atomic so that a registration from another thread is caught at best
 * effort without being a data race on the flag itself; the run claims it before anything of the
 * server is observable from another thread (the running flag, bound_port, the "listening" log). */
int kl_internal_http_server_open_run(KlHttpServer *s) {
    if (!kl_atomic_cas_int(&s->run_started, 0, 1)) return -1;
    kl_http_router_seal(&s->router);   /* also closes a direct kl_http_router_add(&s->router, ...) */
    return 0;
}

int kl_internal_http_server_registration_closed(KlHttpServer *s, const char *fn) {
    if (!kl_atomic_load_int(&s->run_started)) return 0;
    s->last_error = KL_ERR_INVALID_ARG;
#ifndef KEEL_FREESTANDING
    kl_internal_http_server_log(s, KL_HTTP_SERVER_LOG_ERROR,
                       "%s: refused, the routing table is fixed once kl_http_server_run has been "
                       "entered (register routes and middleware before running the server)", fn);
#else
    (void)fn;
#endif
#ifdef KEEL_DEBUG
    assert(0 && "route or middleware registered after kl_http_server_run was entered");
#endif
    return 1;
}

int kl_http_server_route(KlHttpServer *s, const char *method, const char *pattern,
                    KlHttpHandler handler, void *user_data,
                    KlHttpBodyReaderFactory body_reader) {
    if (!s) return -1;
    if (kl_internal_http_server_registration_closed(s, "kl_http_server_route")) return -1;
    return kl_http_router_add(&s->router, method, pattern, handler, user_data,
                         body_reader);
}

int kl_http_server_route_streaming(KlHttpServer *s, const char *method, const char *pattern,
                               KlHttpHandler handler, void *user_data,
                               KlHttpBodyReaderFactory body_reader) {
    if (!s) return -1;
    if (kl_internal_http_server_registration_closed(s, "kl_http_server_route_streaming")) return -1;
    return kl_http_router_add_streaming(&s->router, method, pattern, handler,
                                    user_data, body_reader);
}

int kl_http_server_route_streaming_async(KlHttpServer *s, const char *method,
                                       const char *pattern,
                                       KlHttpHandler handler, void *user_data,
                                       KlHttpBodyReaderFactory body_reader) {
    if (!s) return -1;
    if (kl_internal_http_server_registration_closed(s, "kl_http_server_route_streaming_async")) return -1;
    return kl_http_router_add_streaming_async(&s->router, method, pattern, handler,
                                            user_data, body_reader);
}

int kl_http_server_use(KlHttpServer *s, const char *method, const char *pattern,
                  KlHttpMiddleware fn, void *user_data) {
    if (!s) return -1;
    if (kl_internal_http_server_registration_closed(s, "kl_http_server_use")) return -1;
    return kl_http_router_use(&s->router, method, pattern, fn, user_data);
}

int kl_http_server_use_post(KlHttpServer *s, const char *method, const char *pattern,
                       KlHttpMiddleware fn, void *user_data) {
    if (!s) return -1;
    if (kl_internal_http_server_registration_closed(s, "kl_http_server_use_post")) return -1;
    return kl_http_router_use_post(&s->router, method, pattern, fn, user_data);
}

/* ── Read-side body flow control (event-axis-agnostic) ────────────────────────
 * Readiness drops/re-arms READ interest (kl_event_mod); completion stops posting /
 * re-posts the recv via the completion seam. Both idempotent; loop-thread only.
 * Interest changes apply only while the body is being read. In every other state only the flag
 * changes: a suspended fd carries only the hang-up watch (async.c; kl_async_complete re-arms with
 * the flag on resume), a sending connection carries the WRITE interest its answer needs, and the
 * transition into READING_BODY applies a pause set before it. A pending suspension keeps its
 * connection SUSPENDED (the request API's state writers refuse it), so neither call does any I/O
 * while one is pending, on either axis. */
void kl_http_request_pause_body(const KlHttpRequest *req) {
    KlHttpConn *c = req ? kl_http_request_conn(req) : NULL;
    if (!c || c->stream.read_paused) return;                 /* idempotent */
    c->stream.read_paused = 1;
    if (c->state != KL_HTTP_CONN_READING_BODY) return;       /* applied when the body is read */
    if (!(kl_internal_event_caps(&c->stream.ctx->loop) & KL_EVENT_CAP_COMPLETION))
        (void)kl_event_mod(&c->stream.ctx->loop, c->stream.fd, 0, &c->stream);   /* readiness: stop READ now */
    /* completion: comp_start_body_read skips the next recv; the in-flight recv may
     * deliver <=1 more chunk before the pause takes hold (bounded). */
}

void kl_http_request_resume_body(const KlHttpRequest *req) {
    KlHttpConn *c = req ? kl_http_request_conn(req) : NULL;
    if (!c) return;
    if (!c->stream.read_paused) return;                      /* idempotent: a no-op, defers nothing */
    c->stream.read_paused = 0;
    /* A pause lifted from outside the connection's own callbacks: its body waits for a later
     * iteration. Inside them (on_data pausing and resuming at once) nothing is deferred. */
    if (!kl_http_conn_in_driving_frame(c)) kl_internal_http_conn_carry_resumed(c);
    if (c->state != KL_HTTP_CONN_READING_BODY) return;       /* applied when the body is read */
    if (kl_http_conn_body_done(c) && !c->body_complete_owed) return;   /* nothing left to deliver */
    /* The body's callbacks never run inside this call: input the connection holds (kept bytes, an
     * owed on_complete, engine-held records) is marked for the carry pass, and a read the loop
     * reports is driven by the loop. */
    if (kl_internal_event_caps(&c->stream.ctx->loop) & KL_EVENT_CAP_COMPLETION) {
        kl_internal_http_comp_post_read(c);                    /* completion: re-post the body recv, or mark */
    } else {
        (void)kl_event_mod(&c->stream.ctx->loop, c->stream.fd, KL_EVENT_READ, &c->stream);   /* readiness: re-arm READ */
        kl_internal_http_conn_carry_mark_held(c, c->state);    /* engine-held records, kept bytes: no event reports them */
    }
}

/* ── Connection output seam (http_internal.h) ──────────────────────────────────────────────── */

/* A large drain backlog goes onto a completion output queue in pieces of at most this much, so its
 * whole length never has to fit the queue's admission allowance at once. */
#define KL_HTTP_COMP_WRITE_PIECE (64u * 1024u)

int kl_internal_http_conn_out_pending(const KlHttpConn *c) {
    return c->comp_tlsq_inflight || c->comp_tlsq_len > 0;
}

size_t kl_internal_http_conn_write_window(const KlHttpConn *c, size_t len) {
    if (c->comp_driven && len > KL_HTTP_COMP_WRITE_PIECE) return KL_HTTP_COMP_WRITE_PIECE;
    return len;
}

int kl_internal_http_conn_out_would_block(const KlHttpConn *c, size_t add) {
    return c->comp_driven && (c->comp_tls_control_pending ||
                              kl_internal_comp_ws_queue_full(c, add) || kl_internal_comp_http2_queue_full(c, add));
}

KlEventMask kl_internal_http_server_drain_mask(const KlHttpServer *s, const KlHttpConn *c) {
    return kl_internal_http_conn_drain_interest(c, (kl_internal_event_caps(&s->ev.loop) & KL_EVENT_CAP_HANGUP) != 0);
}

void kl_internal_http_conn_request_write(KlHttpConn *c) {
    /* Inside the connection's own event the dispatch transition recomputes the same mask after
     * this; a write from anywhere else (another connection's event, a timer, a thread-pool done_fn)
     * has no such event behind it, and the backlog would sit until the peer sent something. */
    if (!c || c->comp_driven || !c->stream.ctx) return;
    /* READ|WRITE is the mask of these two states only (never a suspended fd's hang-up watch). */
    if (c->state != KL_HTTP_CONN_WEBSOCKET && c->state != KL_HTTP_CONN_HTTP2) return;
    (void)kl_event_mod(&c->stream.ctx->loop, c->stream.fd,
                       (KlEventMask)(KL_EVENT_READ | KL_EVENT_WRITE), &c->stream);
}

/* The connection a request-API state writer may act on: the request's own, while that connection is
 * still handling a request. A released request names no connection (kl_internal_http_conn_release clears it,
 * and a kept-alive connection clears its request before reading the next head). Otherwise only the
 * states a request is handled in: its handler or a resume (PROCESSING), its body (READING_BODY), its
 * answer (SENDING, which a complete nested in a resume leaves before the resume asks for the body).
 * A pending suspension (SUSPENDED) is refused: the op owns the lifecycle until its terminal callback,
 * and kl_async_complete sets PROCESSING before on_resume, so the resume may await or send. Written
 * while the op is pending, READING_BODY or SENDING put a parked connection under the idle sweep (which
 * ended the suspension early), sent or replaced an answer behind the op, or read the body while
 * pending and answered it, after which the op was cancelled instead of resumed. SUSPENDED with no op
 * is a cancel's on_cancel, about to close. Every other state either precedes or follows request
 * handling: CLOSED, draining after its final answer (DRAINING), upgraded (WEBSOCKET, HTTP2), or
 * waiting for a head (the rest). A state written there would move a slot out of CLOSED, and the sweep
 * would release it a second time. A released slot is already refused by its cleared pointer; CLOSED
 * here covers a slot that is closed but not yet released, which on a completion loop is a client
 * that half-closed while output is still queued (kl_internal_comp_close_after_output: the request still
 * names the slot until the sweep or the last send releases it). A completion release deferred for
 * posted ops (comp_closing) keeps the state it had and the pointer too; a write then is harmless,
 * since the last completion releases the slot whatever its state.
 *
 * And only inside a frame that drives this connection (kl_http_conn_in_driving_frame: the handler, a
 * body reader's callback, an op's on_resume, or a thread one of them handed its execution context
 * to; kl_async_suspend reads the same authority). The writers only select the state that frame acts
 * on when it returns; outside every such frame (a timer, a watcher, a done_fn, on_deadline,
 * on_cancel, another connection's frame) no frame acts on it: it would be ignored, or taken up by
 * the connection's next event instead (an answer going out would stall).
 *
 * Once body processing ended in an error (body_cut) the body is never awaited again: that is what
 * keeps a second on_error from ever being delivered. The request may still be answered (@p answer:
 * kl_http_request_send_response) while it is handled in its body phase or a resume (READING_BODY,
 * PROCESSING): a body refused as it was read leaves it there, and its on_error, a frame of the
 * connection, may select the structured answer. A body cut short by the transport has already been
 * committed to CLOSED before its on_error runs (every cut site commits CLOSED first), so both
 * writers are refused there. This one check covers both writers. */
static KlHttpConn *request_handling_conn(const KlHttpRequest *req, int answer) {
    KlHttpConn *c = req ? kl_http_request_conn(req) : NULL;
    if (!c) return NULL;
    if (!kl_http_conn_in_driving_frame(c)) return NULL;
    if (c->body_cut && (!answer || (c->state != KL_HTTP_CONN_READING_BODY &&
                                    c->state != KL_HTTP_CONN_PROCESSING)))
        return NULL;
    switch (c->state) {
    case KL_HTTP_CONN_PROCESSING:
    case KL_HTTP_CONN_READING_BODY:
    case KL_HTTP_CONN_SENDING:
        return c;
    case KL_HTTP_CONN_SUSPENDED:
    case KL_HTTP_CONN_PROXY_HEADER:
    case KL_HTTP_CONN_TLS_HANDSHAKE:
    case KL_HTTP_CONN_READING:
    case KL_HTTP_CONN_WEBSOCKET:
    case KL_HTTP_CONN_HTTP2:
    case KL_HTTP_CONN_DRAINING:
    case KL_HTTP_CONN_CLOSED:
        return NULL;
    }
    return NULL;
}

/* Streaming-async yield: the public signal a streaming handler uses to park for more body. The
 * streaming dispatch (conn_invoke_streaming_handler) reads the connection state on return: READING_BODY
 * means "handler parked, keep feeding the body reader and re-enter it"; anything else means "handler
 * produced a response, send it". This is the public replacement for the direct conn->state write the
 * (now-opaque) KlHttpConn no longer permits. No event-axis work here: it only selects the state the
 * dispatch inspects; the actual reads are driven by the existing READING_BODY machinery. */
int kl_http_request_await_body(const KlHttpRequest *req) {
    KlHttpConn *c = request_handling_conn(req, 0);
    if (!c) {                                        /* refused before any write */
        /* Refused only because the body was refused (a request still handled, in a frame that drives
         * it): kl_internal_http_conn_answer_refused_body reads that after an on_resume. */
        KlHttpConn *h = request_handling_conn(req, 1);
        if (h && h->body_cut) h->await_refused = 1;
        return -1;
    }
    /* Only a streaming route reads its body after its handler runs (the dispatch's own discriminator);
     * a plain route's body was read before its handler, and a request with no route had its body, if
     * any, discarded before it was answered: nothing to await, and the request is answered as it
     * stands. */
    if (!c->route || !c->route->streaming_handler) return -1;
    c->state = KL_HTTP_CONN_READING_BODY;
    return 0;
}

/* Streaming-async completion: the send-side partner to kl_http_request_await_body. A streaming-async
 * handler that is resumed from the body reader's on_data (not via kl_async_complete) has no KlAsyncOp
 * to complete and is never re-invoked by the dispatch, which returns the connection state verbatim
 * (http_connection.c: `if (c->route->streaming_async) return c->state;`). After building its response on
 * kl_http_conn_response(), such a handler calls this to leave the connection in SENDING so the existing
 * write machinery flushes the response (partial/would-block-safe via the WRITE re-arm). It does NOT flush
 * synchronously (unlike kl_http_response_send); it only selects the state the dispatch inspects. This is
 * the public replacement for the direct conn->state = SENDING write the (now-opaque) KlHttpConn no longer
 * permits. Outside a streaming-async handler it has no useful effect, and on a connection that is not
 * handling a request, outside every frame that drives it, or whose body was cut short by the
 * transport (request_handling_conn), it does nothing and returns -1. */
int kl_http_request_send_response(const KlHttpRequest *req) {
    KlHttpConn *c = request_handling_conn(req, 1);
    if (!c) return -1;                               /* refused before any write */
    c->state = KL_HTTP_CONN_SENDING;
    return 0;
}

/* End keep-alive (http_request.h). The authority is the writers' frame rule and nothing else: the
 * innermost frame on the calling thread drives the request's connection. Then the request must
 * still name an HTTP/1.1 connection handling it; an upgraded one is refused, one already draining or
 * closing has the outcome already (0, nothing changed). A refusal changes nothing. The effect is
 * stores only (kl_internal_http_conn_end_keepalive_request): no I/O, no state change, no callback. */
int kl_http_request_end_keepalive(const KlHttpRequest *req) {
    KlHttpConn *c = req ? kl_http_request_conn(req) : NULL;
    if (!c || !kl_http_conn_in_driving_frame(c)) return -1;
    switch (c->state) {
    case KL_HTTP_CONN_READING:        /* the dispatch of its head: pre-body middleware */
    case KL_HTTP_CONN_PROCESSING:
    case KL_HTTP_CONN_READING_BODY:
    case KL_HTTP_CONN_SENDING:
    case KL_HTTP_CONN_SUSPENDED:
        break;
    case KL_HTTP_CONN_DRAINING:
    case KL_HTTP_CONN_CLOSED:
        return 0;                                   /* not reused already: nothing to change */
    case KL_HTTP_CONN_WEBSOCKET:
    case KL_HTTP_CONN_HTTP2:
    case KL_HTTP_CONN_PROXY_HEADER:
    case KL_HTTP_CONN_TLS_HANDSHAKE:
        return -1;
    }
    if (c->comp_closing) return 0;                  /* released with ops outstanding: closing */
    kl_internal_http_conn_end_keepalive_request(c);
    return 0;
}

/* ── Read-only load snapshot ──────────────────────────────────────────────── */
void kl_http_server_stats(const KlHttpServer *s, KlHttpServerStats *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!s) return;

    out->active_connections = s->pool.active_count;
    out->max_connections    = s->pool.capacity;
    /* Report from the active accept driver: the readiness listener owns pause state via
     * KL_LISTENER_STATE_PAUSED; the completion / legacy path uses s->listen_paused. */
    out->listen_paused      = s->accept_via_listener
        ? (kl_listener_state(&s->accept_listener) == KL_LISTENER_STATE_PAUSED)
        : s->listen_paused;

    /* Count suspended connections by walking the async ops list */
    int suspended = 0;
    for (const KlAsyncOp *op = s->async_ops; op; op = op->next)
        suspended++;
    out->async_suspended = suspended;
}

KlEventCtx *kl_http_server_event_ctx(KlHttpServer *s) {
    return s ? &s->ev : NULL;
}

const KlEventCtx *kl_http_server_event_ctx_const(const KlHttpServer *s) {
    return s ? &s->ev : NULL;
}

int kl_http_server_bound_port(const KlHttpServer *s) {
    return s ? kl_atomic_load_int(&s->bound_port) : -1;   /* any thread: see http_server.h */
}

/* Every object type this file places in memory obtained from a KlAllocator. */
KL_STATIC_ASSERT_ALLOC_ALIGN(KlCidr);

/* ── Configuration-phase setters ─────────────────────────────────────────────
 * The configuration phase is the span from a successful kl_http_server_init to the first serving
 * entry. Its end is the same run_started claim that closes route registration
 * (kl_internal_http_server_open_run, from kl_http_server_run and from the first tick of
 * kl_internal_http_server_run_completion_loop); nothing clears it again short of a new init, so a server that
 * ran and stopped is not back in its configuration phase. `running` is not that phase: it is
 * cleared by a stop and is still 0 for a run that returned at once.
 *
 * An initialised server owns its connection pool until kl_http_server_free releases it (pool.conns
 * NULL, capacity 0), and a failed init leaves none (its unwind frees the pool, or the init failed
 * before allocating it, after zeroing the struct); `freeing` covers the free's own callbacks. */
static int server_config_phase(KlHttpServer *s, const char *fn) {
    if (!s->pool.conns || s->freeing) {
        s->last_error = KL_ERR_INVALID_ARG;
        return 0;
    }
    if (kl_atomic_load_int(&s->run_started)) {
        s->last_error = KL_ERR_INVALID_ARG;
#ifndef KEEL_FREESTANDING
        kl_internal_http_server_log(s, KL_HTTP_SERVER_LOG_ERROR,
                           "%s: refused, the server's configuration is fixed once it has started "
                           "serving (set it before running the server)", fn);
#else
        (void)fn;
#endif
        return 0;
    }
    return 1;
}

/* Every copy of the limit: the configuration (what kl_http_server_init normalised) and each
 * connection slot's, which the HTTP/1.x paths read per request and the HTTP/2 path reads through the
 * stream's connection (h2c->conn). No slot is in use before the first serving entry, so every
 * connection the server ever accepts sees the new value. */
int kl_http_server_set_max_body_size(KlHttpServer *s, size_t n) {
    if (!s) return -1;
    if (!server_config_phase(s, "kl_http_server_set_max_body_size")) return -1;
    const size_t v = n ? n : KL_HTTP_SERVER_DEFAULT_MAX_BODY_SIZE;
    s->config.max_body_size = v;
    for (int i = 0; i < s->pool.capacity; i++)
        s->pool.conns[i].max_body_size = v;
    return 0;
}
