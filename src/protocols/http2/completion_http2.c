/*
 * completion_http2.c - the HTTP/2-over-completion leg of the completion driver: the
 * driver-owned h2 output capture and the h2 connection drive. Reaches back into the server TU for kl_internal_comp_close /
 * kl_internal_comp_tls_flush (completion_internal.h); reuses the h2 session vtable +
 * kl_internal_http2_server_feed verbatim; no IOCP/pollcomp symbol appears here.
 */
#include <keel/http_server.h>
#include <keel/http_connection.h>
#include "http_internal.h"            /* kl_internal_http2_server_feed */
#include "http2_internal.h"
#include "completion_http.h"     /* kl_internal_comp_post_send / post_recv (HTTP wrappers), pulls completion.h */
#include "completion_internal.h" /* kl_internal_comp_close / kl_internal_comp_tls_flush */
#include "http_proto_hooks.h"         /* completion-drive seam registration */

/* Drive an established HTTP/2 connection over the completion loop. Feed received
 * plaintext to the h2 session via kl_internal_http2_server_feed (which parses frames and flushes
 * produced output through conn_write: a synchronous blocking send for plaintext, the
 * memory-BIO ring for TLS), then read more. The h2 session vtable and kl_internal_http2_server_feed
 * are reused verbatim; this only inverts the transport, exactly as the HTTP/1.1 path
 * does. For TLS the received ciphertext was already fed to the engine (kl_internal_comp_drain);
 * read until WANT_READ so coalesced records aren't stranded. */
void kl_internal_comp_http2_drive(struct KlHttpServer *s, KlHttpConn *c) {
    if (c->tls) {
        /* Decrypt + feed every currently-available record (the h2 session writes its
         * output ciphertext into the memory-BIO out ring via conn_write→tls->write),
         * then move that ring onto the connection's output queue (one ordered overlapped send
         * at a time, so frames cannot reorder) and keep reading the client's frames while it goes
         * out (kl_internal_comp_recv_alongside_output). */
        for (;;) {
            kl_ssize_t p = c->tls->read(c->tls, c->stream.fd, c->stream.read_buf, c->stream.read_cap);
            if (p < 0) { kl_internal_comp_tls_read_failed(s, c); return; }   /* its close_notify keeps the queue */
            if (p == 0) break;                         /* WANT_READ, batch done */
            /* Preserve the plaintext once while giving read-generated control
             * output its bounded admission before the session emits replies. */
            unsigned gen = c->comp_gen;
            int output = kl_internal_comp_tls_control_flush(c);
            if (output < 0) { kl_internal_comp_close(s, c); return; }
            if (c->comp_gen != gen || c->comp_closing) return;
            KlHttpConnState st = kl_internal_http2_server_feed(c, c->stream.read_buf, (size_t)p);
            if (c->comp_gen != gen || c->comp_closing) return;
            if (st == KL_HTTP_CONN_DRAINING) {         /* done: the linger (later records discarded) */
                kl_internal_http_comp_linger(s, c);
                return;
            }
            if (st != KL_HTTP_CONN_HTTP2) {            /* send a GOAWAY the session queued, then close */
                if (kl_internal_comp_tls_flush(c) < 0) { kl_internal_comp_close(s, c); return; }
                kl_internal_comp_close_after_output(s, c);
                return;
            }
            if (c->comp_tls_control_pending) return;
            /* Read again until WANT_READ: pending() misses whole records held as ciphertext. */
        }
        int output = kl_internal_comp_tls_control_flush(c);
        if (output < 0) { kl_internal_comp_close(s, c); return; }
        if (output > 0) return; /* accepted send owns the next bounded drain */
        kl_internal_comp_recv_alongside_output(s, c);
        return;
    }
    /* Plaintext: the received frame bytes are already in read_buf (comp_on_read added this recv's
     * bytes). The session writes its frames through conn_write, which on a completion loop puts them
     * on the connection's output queue (one ordered overlapped send at a time, so frames cannot
     * reorder, and frames written between feeds, an upgrade's stream 1 or a drain's GOAWAY, join
     * them in order). Keep reading meanwhile: a busy stream must not hold back the client's frames
     * for the others. */
    KlHttpConnState st = kl_internal_http2_server_feed(c, c->stream.read_buf, c->stream.read_len);
    c->stream.read_len = 0;
    if (st == KL_HTTP_CONN_DRAINING) {                 /* done: the linger, once the output is out */
        kl_internal_http_comp_linger(s, c);
        return;
    }
    if (st != KL_HTTP_CONN_HTTP2) {                    /* send a GOAWAY the session queued, then close */
        kl_internal_comp_close_after_output(s, c);
        return;
    }
    kl_internal_comp_recv_alongside_output(s, c);
}

/* Completion-drive seam registration (http_proto_hooks.h): completion_http_server.c reaches
 * HTTP/2-over-completion only through this table. The installer (called by
 * completion_http_server.c) registers it and pulls this object out of the archive. */
static const KlHttp2CompHooks kl_http2_comp_hooks_table = {
    .drive = kl_internal_comp_http2_drive,
    .sent  = kl_internal_http2_server_comp_sent,
};

void kl_internal_http2_comp_hooks_install(void) {
    kl_internal_http2_comp_hooks_set(&kl_http2_comp_hooks_table);
}
