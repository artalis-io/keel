/*
 * completion_ws.c - the WebSocket-over-completion leg of the completion driver: the WS
 * connection drive. Reaches back into
 * the server TU for kl_internal_comp_close / kl_internal_comp_tls_flush (completion_internal.h); reuses the
 * transport-agnostic WS frame core (kl_ws_server_*) verbatim; no WebSocket-protocol code
 * and no IOCP/pollcomp symbol appears here.
 */
#include <keel/http_server.h>
#include <keel/http_connection.h>
#include <keel/websocket_server.h> /* kl_internal_ws_server_on_readable_data: WS over completion */
#include "websocket_server_internal.h"
#include "completion_http.h"     /* kl_internal_comp_post_recv (HTTP wrapper): pulls the neutral completion.h */
#include "completion_internal.h" /* kl_internal_comp_close / kl_internal_comp_tls_flush */
#include "http_proto_hooks.h"         /* completion-drive seam registration */
#include <stdint.h>
#include <sys/types.h>           /* kl_ssize_t (TLS read return): previously pulled
                                    transitively via http_response.h before off_t neutralization */

/* Drive an established WebSocket connection over the completion loop. Feed
 * received bytes to the transport-agnostic WS frame core (kl_internal_ws_server_on_readable_data,
 * the analogue of kl_internal_http2_server_feed); its callbacks emit frames through conn_write (the
 * memory-BIO out ring for TLS) which we flush (plus any drain-buffered output). Reuses
 * the WS core + KlTls vtable verbatim: no WebSocket-protocol code and no IOCP/pollcomp
 * symbol appears here, so the completion axis stays out of the WS layer entirely. */
void kl_internal_comp_ws_drive(struct KlHttpServer *s, KlHttpConn *c) {
    if (c->tls) {
        /* A parsed Close may owe its reply in the WS drain while read-generated
         * control owns the provider. Keep the protocol alive only to flush that
         * held reply; no further TLS input or application callbacks are wanted. */
        if (c->comp_tlsq_then_close) {
            if (c->comp_tls_control_pending) return;
            unsigned gen = c->comp_gen;
            int st = KL_HTTP_CONN_WEBSOCKET;
            if (kl_internal_ws_server_drain_pending(c))
                st = kl_internal_ws_server_on_writable(c);
            if (c->comp_gen != gen || c->comp_closing) return;
            if (st != KL_HTTP_CONN_WEBSOCKET) { kl_internal_comp_close(s, c); return; }
            if (kl_internal_ws_server_drain_pending(c)) return;
            kl_internal_comp_close_after_output(s, c);
            return;
        }
        for (;;) {
            kl_ssize_t p = c->tls->read(c->tls, c->stream.fd, c->stream.read_buf, c->stream.read_cap);
            if (p < 0) { kl_internal_comp_close(s, c); return; }
            if (p == 0) {                              /* WANT_READ: need the network */
                int output = kl_internal_comp_tls_control_flush(c);
                if (output < 0) { kl_internal_comp_close(s, c); return; }
                if (output > 0) return; /* accepted send owns the next bounded drain */
                /* ...once the queued frames are out: a client that does not read its frames is not
                 * read either, so its output cannot pile up without bound. */
                kl_internal_comp_recv_after_output(s, c);
                return;
            }
            /* Positive reads can generate control output too. Admit it before a
             * callback can write application frames or the next record is read. */
            unsigned gen = c->comp_gen;
            int output = kl_internal_comp_tls_control_flush(c);
            if (output < 0) { kl_internal_comp_close(s, c); return; }
            if (c->comp_gen != gen || c->comp_closing) return;
            KlHttpConnState st = (KlHttpConnState)kl_internal_ws_server_on_readable_data(
                                 c, (uint8_t *)c->stream.read_buf, (size_t)p);
            if (c->comp_gen != gen || c->comp_closing) return;
            if (st == KL_HTTP_CONN_WEBSOCKET && kl_internal_ws_server_drain_pending(c))
                st = (KlHttpConnState)kl_internal_ws_server_on_writable(c);   /* flush buffered frames */
            if (c->comp_gen != gen || c->comp_closing) return;
            /* Closing (a Close frame answered or sent): close once the queued frames are out. */
            if (st != KL_HTTP_CONN_WEBSOCKET) {
                kl_internal_comp_close_after_output(s, c);
                return;
            }
            if (c->comp_tls_control_pending) return;
            /* Read again until WANT_READ (which posts the recv): pending() counts only the current
             * record's decrypted remainder, not whole records the engine holds as ciphertext. */
        }
    }
    /* Plaintext: the received frame bytes are already in read_buf; the callbacks emit through
     * conn_write, which on a completion loop puts the frames on the connection's output queue (one
     * ordered overlapped send at a time, never a send on the loop thread). */
    KlHttpConnState st = (KlHttpConnState)kl_internal_ws_server_on_readable_data(
                         c, (uint8_t *)c->stream.read_buf, c->stream.read_len);
    c->stream.read_len = 0;
    if (st == KL_HTTP_CONN_WEBSOCKET && kl_internal_ws_server_drain_pending(c))
        st = (KlHttpConnState)kl_internal_ws_server_on_writable(c);
    /* Closing (a Close frame answered or sent): close once the queued frames are out. */
    if (st != KL_HTTP_CONN_WEBSOCKET) { kl_internal_comp_close_after_output(s, c); return; }
    /* Read again once the frames are out: a client that does not read its frames is not read. */
    kl_internal_comp_recv_after_output(s, c);
}

/* Completion-drive seam registration (http_proto_hooks.h): completion_http_server.c reaches
 * WebSocket-over-completion only through this table. The installer (called by
 * completion_http_server.c) registers it and pulls this object out of the archive. */
static const KlWsCompHooks kl_ws_comp_hooks_table = { .drive = kl_internal_comp_ws_drive };

void kl_internal_ws_comp_hooks_install(void) {
    kl_internal_ws_comp_hooks_set(&kl_ws_comp_hooks_table);
}
