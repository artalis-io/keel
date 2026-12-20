/*
 * watcher_internal.h: INTERNAL. Completion-connect watcher helpers.
 *
 * The async KlHttpClient drives connect over the completion axis (kl_internal_comp_post_connect) when the
 * loop advertises KL_EVENT_CAP_COMPLETION. Unlike the readiness path (which arms a
 * KL_EVENT_WRITE KlWatcher on the connecting fd), the completion path must NOT register a
 * backend readiness watch on the connecting fd (a completion backend would either poll it in
 * parallel with the connect op → a double fire, or, on IOCP, turn a WRITE watch into a
 * readable-only WSARecv that never fires). Instead it creates a *detached* KlWatcher: a
 * ctx-owned node (so the tagged pointer resolves in kl_event_dispatch when the connect
 * completion is relayed) with NO kl_event_add. kl_internal_comp_post_connect then carries the tagged
 * pointer and the backend fires the connect completion against it.
 *
 * Once connected, the client switches to the send/recv phase via the ordinary kl_watcher_mod
 * (which registers the real readiness relay on the completion backend), so the detached node
 * seamlessly becomes a normal watcher. Defined in async.c alongside the rest of the watcher
 * API. See docs/archive/phases/phase10_lwip_raw_client_design.md §3/§4 and the async client
 * (src/protocols/http/http_client_async.c).
 */
#ifndef KEEL_SRC_WATCHER_INTERNAL_H
#define KEEL_SRC_WATCHER_INTERNAL_H

#include <keel/event_ctx.h>

/* Create a ctx-owned KlWatcher for `fd` WITHOUT registering it with the event loop, and
 * return its tagged pointer (LSB=1): the value the completion driver hands back so
 * kl_event_dispatch resolves and calls on_ready. Idempotent per fd (updates an existing
 * node). Returns NULL on allocation failure. Used only for the completion connect phase. */
void *kl_internal_watcher_add_detached(KlEventCtx *ctx, KlSocketHandle fd,
                              KlWatcherFn on_ready, void *user_data);

/* The connect a successful kl_internal_comp_post_connect posted against `watcher_udata` (the tagged
 * pointer kl_internal_watcher_add_detached returned): mark the watcher it names, found by pointer identity
 * in ctx->watchers, as having that connect posted, so kl_watcher_del cancels it. A tag that names
 * no linked watcher (NULL included) matches nothing. Called only by kl_internal_comp_post_connect. */
void keel__watcher_connect_posted(KlEventCtx *ctx, const void *watcher_udata);

/* Dispatch a KL_COMP_CONNECT: kl_event_dispatch's watcher case for the connect's tagged pointer,
 * except that the watcher, found live by the same pointer scan, has its posted connect cleared
 * before on_ready runs (the connect has reported; a kl_watcher_del from on_ready cancels nothing).
 * A tag that names no linked watcher is consumed, as kl_event_dispatch does. Called only by the
 * completion tick (kl_internal_comp_run). */
void keel__event_dispatch_connect(KlEventCtx *ctx, const void *watcher_udata, KlEventMask ready);

#endif /* KEEL_SRC_WATCHER_INTERNAL_H */
