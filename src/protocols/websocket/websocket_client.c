/*
 * websocket_client.c: Async WebSocket client
 *
 * State machine: CONNECTING -> TLS_HANDSHAKE -> WS_HANDSHAKE -> OPEN -> CLOSING -> CLOSED
 *
 * Reuses KlWsFrameParser for parsing server frames (unmasked).
 * Client frames are masked with a random 4-byte key per RFC 6455 Section 5.3.
 */

#include <keel/websocket_client.h>
#include <keel/timer.h>
#include <keel/url.h>
#include <keel/drain.h>
#include "../../allocator_validate.h"
#include "kl_cstr.h"   /* kl_ascii_strn?casecmp: ASCII, locale-free, portable */

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>

#include "sha1.h"
#include "base64.h"
#include "utf8.h"
#include "ws_close.h"
#include "socket.h"
#include "resolve_sync.h" /* kl_resolve_sync: blocking name resolution -> KlSockAddr */
#include "platform.h"
#include "url_internal.h"   /* kl_url_authority: the Host header */

/* ── Connection states ──────────────────────────────────────────── */

typedef enum {
    WSC_CONNECTING,
    WSC_TLS_HANDSHAKE,
    WSC_WS_HANDSHAKE,
    WSC_OPEN,
    WSC_CLOSING,
    WSC_CLOSED
} WscState;

/* ── Connection struct ──────────────────────────────────────────── */

struct KlWsClientConn {
    KlSocketHandle   fd;
    WscState         state;
    KlEventCtx      *ev;
    KlAllocator     *alloc;
    KlWsClientCallbacks cbs;
    void            *user_data;

    /* Config */
    size_t           max_frame_size;
    KlTlsConfig     *tls_cfg;

    /* TLS (NULL if ws://) */
    KlTls           *tls;
    char             host_buf[256];

    /* WS handshake */
    char             ws_key_b64[KL_WS_CLIENT_KEY_B64_SIZE];
    char            *upgrade_buf;      /* send buffer for HTTP upgrade request */
    size_t           upgrade_len;
    size_t           upgrade_cap;      /* allocated size of upgrade_buf (what kl_free is given) */
    size_t           upgrade_sent;
    char            *handshake_buf;    /* receive buffer for HTTP response */
    size_t           handshake_len;
    size_t           handshake_cap;

    /* Frame parser + message assembly */
    KlWsFrameParser  fp;
    uint8_t          ctrl_buf[125];   /* current control frame payload, gathered across reads */
    size_t           ctrl_len;
    char            *msg_buf;          /* assembled message data */
    size_t           msg_len;
    size_t           msg_cap;
    int              msg_opcode;       /* first fragment's opcode */
    uint32_t         utf8_state;       /* incremental UTF-8 validation */

    /* Close handshake state */
    int              close_sent;
    int              close_received;

    /* Auto-ping keep-alive */
    int              ping_interval_ms;
    int64_t          ping_timer_id;     /* -1 = no timer */

    /* An error found inside a public call (kl_ws_client_close) is reported from the loop, never
     * from inside the call: the caller may free the connection right after it returns. */
    int64_t          error_timer_id;    /* -1 = no report pending */
    const char      *error_msg;         /* what that report says (a string literal) */

    /* Outbound backpressure: buffers unsent frame bytes on would-block and
     * flushes them on write-readiness.  Preserves frame integrity
     * on non-blocking sockets / TLS WANT_WRITE. */
    KlDrain          out_drain;
    int              out_drain_ready;   /* drain initialized */

    /* Callbacks may free the connection (kl_ws_client_free). While the event handler is on the
     * stack the free is deferred: the connection is closed at once, and the memory is released
     * when the handler unwinds, so nothing after a callback touches freed memory. */
    char             req_protocol[128]; /* Sec-WebSocket-Protocol requested ("" = too long to keep) */
    int              protocol_requested;
    int              in_event;          /* depth: inside wsc_on_event */
    int              free_requested;    /* kl_ws_client_free was called from a callback */
};

/* Largest upgrade response accepted. A server that never ends its headers otherwise grows the
 * buffer without bound. */
#define KL_WS_CLIENT_HANDSHAKE_MAX ((size_t)16 * 1024)

/* Hard cap on buffered outbound bytes.  A peer that never reads would
 * otherwise let the buffer grow without bound; exceeding this aborts the
 * connection cleanly rather than exhausting memory. */
#define KL_WS_CLIENT_MAX_DRAIN ((size_t)4 * 1024 * 1024)   /* 4 MB */

/* ── Forward declarations ───────────────────────────────────────── */

static void wsc_on_event(KlSocketHandle fd, KlEventMask ready, void *user_data);
static void wsc_error(KlWsClientConn *ws, const char *msg);
static void wsc_close_connection(KlWsClientConn *ws);
static int  wsc_process_frames(KlWsClientConn *ws, const uint8_t *data, size_t len);
static void wsc_handle_open(KlWsClientConn *ws);
static void wsc_ping_timer(void *user_data);
static void wsc_error_timer(void *user_data);
static void wsc_free_now(KlWsClientConn *ws);
static void wsc_finish_close(KlWsClientConn *ws, uint16_t code, const char *reason, size_t len);
static void wsc_fail(KlWsClientConn *ws, uint16_t code, const char *msg);

/* ── I/O abstraction (plain or TLS) ────────────────────────────── */

static kl_ssize_t wsc_write(KlWsClientConn *ws, const void *buf, size_t len)
{
    if (ws->tls)
        return ws->tls->write(ws->tls, ws->fd, buf, len);
    return kl_sock_send(ws->ev->sockets, ws->fd, buf, len);
}

static kl_ssize_t wsc_read(KlWsClientConn *ws, void *buf, size_t len)
{
    if (ws->tls)
        return ws->tls->read(ws->tls, ws->fd, buf, len);
    return kl_sock_recv(ws->ev->sockets, ws->fd, buf, len);
}

/* A -1 from wsc_read/wsc_write that only means "try again when ready". Only a plaintext socket
 * call can be: a TLS -1 is an error or a close (TLS reports WANT_READ/WANT_WRITE as 0). The
 * provider classifies it (kl_sock_io_status), so a provider that reports by status rather than
 * through a hosted errno is read correctly. */
static int wsc_would_block(const KlWsClientConn *ws)
{
    return !ws->tls && kl_sock_io_status(ws->ev ? ws->ev->sockets : NULL) == KL_IO_WOULD_BLOCK;
}

/* KlDrain writer: adapts wsc_write's kl_ssize_t contract to the drain's
 * (>0 bytes written, 0 would-block, -1 error).  Both plain-socket EAGAIN
 * and TLS WANT_READ/WANT_WRITE (which wsc_write returns as 0) map to
 * would-block, so the drain buffers the unsent tail instead of the frame
 * being truncated or the connection aborted. */
static kl_ssize_t wsc_drain_write_fn(const char *data, size_t len, void *ctx)
{
    KlWsClientConn *ws = ctx;
    kl_ssize_t r = wsc_write(ws, data, len);
    if (r > 0) return r;
    if (r == 0) return 0;  /* TLS WANT_*, treat as would-block */
    /* Only a plaintext socket write can be "would block" here: a TLS -1 is a real error (TLS reports
     * a full buffer as 0), and errno after it is whatever an earlier call left. Ask the provider,
     * which also covers one that reports would-block by status rather than errno. */
    if (wsc_would_block(ws))
        return 0;
    return -1;
}

/* Register READ interest, plus WRITE while outbound data is pending, so the
 * event loop wakes us to flush the drain.  kl_watcher_mod arms immediately. */
static void wsc_update_write_interest(KlWsClientConn *ws)
{
    if (!kl_handle_valid(ws->fd)) return;
    KlEventMask mask = KL_EVENT_READ;
    if (kl_drain_pending(&ws->out_drain))
        mask |= KL_EVENT_WRITE;
    kl_watcher_mod(ws->ev, ws->fd, mask);
}

/* ── Random bytes for mask key ──────────────────────────────────── */

/* 0, or -1 when the OS has no entropy to give: the caller fails rather than send a predictable
 * mask (RFC 6455 section 10.3) or handshake key. */
static int wsc_random_bytes(uint8_t *buf, size_t len)
{
    return kl_plat_random(buf, len);
}

/* ── Generate WebSocket key ─────────────────────────────────────── */

static int wsc_generate_key(KlWsClientConn *ws)
{
    uint8_t raw[16];
    if (wsc_random_bytes(raw, sizeof(raw)) != 0)
        return -1;
    size_t out_len;
    kl_base64_encode(raw, sizeof(raw), ws->ws_key_b64, &out_len);
    return 0;
}

/* ── Validate Sec-WebSocket-Accept ──────────────────────────────── */

static int wsc_validate_accept(const KlWsClientConn *ws, const char *accept_val,
                                size_t accept_len)
{
    /* Compute expected: SHA-1(key + magic GUID) -> base64 */
    size_t key_len = strlen(ws->ws_key_b64);
    size_t guid_len = strlen(KL_WS_MAGIC_GUID);
    char concat[64 + 36 + 1];
    if (key_len + guid_len >= sizeof(concat))
        return -1;
    memcpy(concat, ws->ws_key_b64, key_len);
    memcpy(concat + key_len, KL_WS_MAGIC_GUID, guid_len);
    concat[key_len + guid_len] = '\0';

    uint8_t sha[20];
    kl_sha1(concat, key_len + guid_len, sha);

    char expected[32];
    size_t exp_len;
    kl_base64_encode(sha, 20, expected, &exp_len);

    if (accept_len != exp_len)
        return -1;
    return memcmp(accept_val, expected, exp_len) == 0 ? 0 : -1;
}

/* ── Build HTTP upgrade request ─────────────────────────────────── */

static int wsc_build_upgrade(KlWsClientConn *ws, const KlUrl *url,
                              const char *protocol)
{
    /* Host carries the port when it is not the scheme's default, and brackets an IPv6 literal. */
    char authority[300];
    int alen = kl_url_authority(url, authority, sizeof authority);
    if (alen < 0) return -1;

    /* Estimate buffer size */
    size_t cap = KL_WS_CLIENT_UPGRADE_BUF_INIT + url->path_len + (size_t)alen;
    ws->upgrade_buf = kl_malloc(ws->alloc, cap);
    if (!ws->upgrade_buf) return -1;

    int off = snprintf(ws->upgrade_buf, cap,
        "GET %.*s HTTP/1.1\r\n"
        "Host: %.*s\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "Sec-WebSocket-Key: %s\r\n",
        (int)url->path_len, url->path,
        alen, authority,
        ws->ws_key_b64);

    if (off < 0 || (size_t)off >= cap) {
        kl_free(ws->alloc, ws->upgrade_buf, cap);
        ws->upgrade_buf = NULL;
        return -1;
    }

    if (protocol) {
        size_t pl = strlen(protocol);
        if (pl < sizeof(ws->req_protocol)) memcpy(ws->req_protocol, protocol, pl + 1);
        ws->protocol_requested = 1;
        int n = snprintf(ws->upgrade_buf + off, cap - (size_t)off,
                         "Sec-WebSocket-Protocol: %s\r\n", protocol);
        if (n < 0 || (size_t)(off + n) >= cap) {
            kl_free(ws->alloc, ws->upgrade_buf, cap);
            ws->upgrade_buf = NULL;
            return -1;
        }
        off += n;
    }

    int n = snprintf(ws->upgrade_buf + off, cap - (size_t)off, "\r\n");
    if (n < 0 || (size_t)(off + n) >= cap) {
        kl_free(ws->alloc, ws->upgrade_buf, cap);
        ws->upgrade_buf = NULL;
        return -1;
    }
    off += n;

    ws->upgrade_len = (size_t)off;
    ws->upgrade_cap = cap;                       /* until a shrink succeeds below */
    ws->upgrade_sent = 0;

    /* Shrink to actual size */
    if ((size_t)off < cap) {
        char *shrunk = kl_malloc(ws->alloc, (size_t)off);
        if (shrunk) {
            memcpy(shrunk, ws->upgrade_buf, (size_t)off);
            kl_free(ws->alloc, ws->upgrade_buf, cap);
            ws->upgrade_buf = shrunk;
            ws->upgrade_cap = (size_t)off;
        }
        /* else: keep oversized buffer, not an error */
    }

    return 0;
}

/* ── Parse HTTP upgrade response ────────────────────────────────── */

static int wsc_parse_handshake_response(const KlWsClientConn *ws)
{
    /* Look for \r\n\r\n */
    const char *end = NULL;
    for (size_t i = 0; i + 3 < ws->handshake_len; i++) {
        if (ws->handshake_buf[i] == '\r' && ws->handshake_buf[i+1] == '\n' &&
            ws->handshake_buf[i+2] == '\r' && ws->handshake_buf[i+3] == '\n') {
            end = ws->handshake_buf + i + 4;
            break;
        }
    }
    if (!end) return 0;  /* incomplete */

    /* Check status line: "HTTP/1.1 101" */
    if (ws->handshake_len < 12) return -1;
    if (strncmp(ws->handshake_buf, "HTTP/1.1 101", 12) != 0)
        return -1;

    /* Find Sec-WebSocket-Accept, and check the rest of the handshake (RFC 6455 4.1): an upgrade to
     * "websocket", over a Connection that carries the upgrade token, with no extension (none was
     * offered) and no subprotocol other than one requested. */
    const char *p = ws->handshake_buf;
    const char *accept_val = NULL;
    size_t accept_len = 0;
    int upgrade_ok = 0, connection_ok = 0;

    while (p < end) {
        const char *line_end = strstr(p, "\r\n");
        if (!line_end) break;
        if (line_end == p) break;  /* empty line = end of headers */

        const char *colon = memchr(p, ':', (size_t)(line_end - p));
        if (colon) {
            size_t nlen = (size_t)(colon - p);
            const char *val = colon + 1;
            while (val < line_end && (*val == ' ' || *val == '\t')) val++;
            size_t vlen = (size_t)(line_end - val);
            while (vlen > 0 && (val[vlen - 1] == ' ' || val[vlen - 1] == '\t')) vlen--;
            if (nlen == 20 && kl_ascii_strncasecmp(p, "Sec-WebSocket-Accept", 20) == 0) {
                accept_val = val;
                accept_len = vlen;
            } else if (nlen == 7 && kl_ascii_strncasecmp(p, "Upgrade", 7) == 0) {
                upgrade_ok = vlen == 9 && kl_ascii_strncasecmp(val, "websocket", 9) == 0;
            } else if (nlen == 10 && kl_ascii_strncasecmp(p, "Connection", 10) == 0) {
                const char *vend = val + vlen;
                for (const char *t = val; t < vend; ) {   /* a token list: find "upgrade" */
                    while (t < vend && (*t == ',' || *t == ' ' || *t == '\t')) t++;
                    const char *te = t;
                    while (te < vend && *te != ',' && *te != ' ' && *te != '\t') te++;
                    if (te - t == 7 && kl_ascii_strncasecmp(t, "upgrade", 7) == 0) connection_ok = 1;
                    t = te;
                }
            } else if (nlen == 24 && kl_ascii_strncasecmp(p, "Sec-WebSocket-Extensions", 24) == 0) {
                if (vlen > 0) return -1;                  /* none was offered */
            } else if (nlen == 22 && kl_ascii_strncasecmp(p, "Sec-WebSocket-Protocol", 22) == 0) {
                if (!ws->protocol_requested) return -1;    /* none was requested */
                if (ws->req_protocol[0]) {                 /* must be one of those requested */
                    int found = 0;
                    const char *r = ws->req_protocol;
                    while (*r && !found) {
                        while (*r == ',' || *r == ' ') r++;
                        const char *re = r;
                        while (*re && *re != ',' && *re != ' ') re++;
                        if ((size_t)(re - r) == vlen && memcmp(r, val, vlen) == 0) found = 1;
                        r = re;
                    }
                    if (!found) return -1;
                }
            }
        }
        p = line_end + 2;
    }

    if (!accept_val || !upgrade_ok || !connection_ok)
        return -1;
    if (wsc_validate_accept(ws, accept_val, accept_len) != 0)
        return -1;

    return 1;  /* success */
}

/* ── Send masked frame ──────────────────────────────────────────── */

static int wsc_send_frame(KlWsClientConn *ws, int opcode, const char *data,
                           size_t len)
{
    uint8_t hdr[KL_WS_FRAME_HEADER_MAX];
    size_t hdr_len;

    /* FIN=1, no RSV, opcode */
    hdr[0] = (uint8_t)(KL_WS_FIN_BIT | (opcode & KL_WS_OPCODE_MASK));

    /* Client frames MUST be masked (RFC 6455 Section 5.3) */
    uint8_t mask_key[KL_WS_MASK_KEY_LEN];
    if (wsc_random_bytes(mask_key, KL_WS_MASK_KEY_LEN) != 0)
        return -1;                     /* nothing written: the stream stays frame-aligned */

    size_t mask_offset;
    if (len < 126) {
        hdr[1] = (uint8_t)(KL_WS_MASK_BIT | len);
        mask_offset = 2;
        hdr_len = 2 + KL_WS_MASK_KEY_LEN;
    } else if (len <= 65535) {
        hdr[1] = (uint8_t)(KL_WS_MASK_BIT | 126);
        hdr[2] = (uint8_t)(len >> 8);
        hdr[3] = (uint8_t)(len);
        mask_offset = 4;
        hdr_len = 4 + KL_WS_MASK_KEY_LEN;
    } else {
        hdr[1] = (uint8_t)(KL_WS_MASK_BIT | 127);
        uint64_t plen = (uint64_t)len;
        hdr[2] = (uint8_t)(plen >> 56);
        hdr[3] = (uint8_t)(plen >> 48);
        hdr[4] = (uint8_t)(plen >> 40);
        hdr[5] = (uint8_t)(plen >> 32);
        hdr[6] = (uint8_t)(plen >> 24);
        hdr[7] = (uint8_t)(plen >> 16);
        hdr[8] = (uint8_t)(plen >> 8);
        hdr[9] = (uint8_t)(plen);
        mask_offset = 10;
        hdr_len = 10 + KL_WS_MASK_KEY_LEN;
    }

    /* Append mask key to header */
    memcpy(hdr + mask_offset, mask_key, KL_WS_MASK_KEY_LEN);

    /* Write header + masked payload through the drain.  The drain writes what
     * it can immediately and buffers the remainder on would-block, preserving
     * frame ordering and integrity.  A drain error (e.g. buffer cap exceeded)
     * fails the send. */
    if (kl_drain_write(&ws->out_drain, (const char *)hdr, hdr_len) < 0) {
        wsc_update_write_interest(ws);
        return -1;
    }

    /* Send masked payload */
    if (len > 0) {
        /* Mask in chunks to avoid allocating a full copy for large frames */
        size_t sent = 0;
        uint8_t chunk[4096];
        while (sent < len) {
            size_t chunk_len = len - sent;
            if (chunk_len > sizeof(chunk)) chunk_len = sizeof(chunk);
            memcpy(chunk, data + sent, chunk_len);
            for (size_t i = 0; i < chunk_len; i++)
                chunk[i] ^= mask_key[(sent + i) & 3];
            if (kl_drain_write(&ws->out_drain, (const char *)chunk,
                               chunk_len) < 0) {
                wsc_update_write_interest(ws);
                return -1;
            }
            sent += chunk_len;
        }
    }

    /* Arm WRITE interest if any bytes are still buffered. */
    wsc_update_write_interest(ws);
    return 0;
}

/* ── Message assembly ───────────────────────────────────────────── */

static int wsc_msg_append(KlWsClientConn *ws, const char *data, size_t len)
{
    if (len == 0) return 0;

    if (ws->msg_len > SIZE_MAX / 2 || len > SIZE_MAX / 2)
        return -1;

    size_t needed = ws->msg_len + len;
    if (needed > ws->max_frame_size)
        return -1;

    if (needed > ws->msg_cap) {
        /* Checked growth: double only while the multiply cannot wrap; past doubling range,
         * skip the multiply and let the clamp below size the buffer exactly. Reaching that
         * state would require a prior successful allocation of over 8 EiB (growth is bounded
         * by max_frame_size), so this is arithmetic hardening, not a reachable defect; the
         * point is that no multiplication here can wrap, so the buffer's safety does not rest
         * on a clamp correcting a wrapped value. */
        size_t new_cap = ws->msg_cap;
        if (new_cap == 0) new_cap = 1024;
        else if (new_cap <= SIZE_MAX / 2) new_cap *= 2;
        if (new_cap < needed) new_cap = needed;
        char *new_buf = kl_malloc(ws->alloc, new_cap);
        if (!new_buf) return -1;
        if (ws->msg_buf) {
            memcpy(new_buf, ws->msg_buf, ws->msg_len);
            kl_free(ws->alloc, ws->msg_buf, ws->msg_cap);
        }
        ws->msg_buf = new_buf;
        ws->msg_cap = new_cap;
    }

    memcpy(ws->msg_buf + ws->msg_len, data, len);
    ws->msg_len += len;
    return 0;
}

static void wsc_msg_reset(KlWsClientConn *ws)
{
    ws->msg_len = 0;
    ws->msg_opcode = 0;
    ws->utf8_state = KL_UTF8_ACCEPT;
}

/* ── State handlers ─────────────────────────────────────────────── */

static void wsc_handle_connecting(KlWsClientConn *ws)
{
    int err = 0;
    kl_sock_get_so_error(ws->ev->sockets, ws->fd, &err);
    if (err != 0) {
        wsc_error(ws, "connect failed");
        return;
    }

    if (ws->tls_cfg && ws->tls_cfg->factory) {
        ws->tls = ws->tls_cfg->factory(ws->tls_cfg->ctx, ws->alloc);
        if (!ws->tls) {
            wsc_error(ws, "TLS factory failed");
            return;
        }
        /* FAIL CLOSED on set_hostname failure: without hostname verification a
         * cert for the wrong host would verify against the CA chain alone.
         * wsc_error -> wsc_close_connection destroys ws->tls and the fd. */
        if (ws->host_buf[0] &&
            (!ws->tls->set_hostname || ws->tls->set_hostname(ws->tls, ws->host_buf) != 0)) {
            wsc_error(ws, "TLS set_hostname failed");
            return;
        }

        ws->state = WSC_TLS_HANDSHAKE;
        /* Fall through to TLS handshake */
        KlTlsResult r = ws->tls->handshake(ws->tls, ws->fd);
        if (r == KL_TLS_OK) {
            ws->state = WSC_WS_HANDSHAKE;
            kl_watcher_mod(ws->ev, ws->fd, KL_EVENT_WRITE);
        } else if (r == KL_TLS_WANT_READ) {
            kl_watcher_mod(ws->ev, ws->fd, KL_EVENT_READ);
        } else if (r == KL_TLS_WANT_WRITE) {
            kl_watcher_mod(ws->ev, ws->fd, KL_EVENT_WRITE);
        } else {
            wsc_error(ws, "TLS handshake failed");
        }
    } else {
        ws->state = WSC_WS_HANDSHAKE;
        kl_watcher_mod(ws->ev, ws->fd, KL_EVENT_WRITE);
    }
}

static void wsc_handle_tls_handshake(KlWsClientConn *ws)
{
    KlTlsResult r = ws->tls->handshake(ws->tls, ws->fd);
    if (r == KL_TLS_OK) {
        ws->state = WSC_WS_HANDSHAKE;
        kl_watcher_mod(ws->ev, ws->fd, KL_EVENT_WRITE);
    } else if (r == KL_TLS_WANT_READ) {
        kl_watcher_mod(ws->ev, ws->fd, KL_EVENT_READ);
    } else if (r == KL_TLS_WANT_WRITE) {
        kl_watcher_mod(ws->ev, ws->fd, KL_EVENT_WRITE);
    } else {
        wsc_error(ws, "TLS handshake failed");
    }
}

static void wsc_handle_ws_handshake(KlWsClientConn *ws, KlEventMask ready)
{
    /* Send upgrade request */
    if (ws->upgrade_sent < ws->upgrade_len) {
        if (!(ready & KL_EVENT_WRITE)) return;

        kl_ssize_t w = wsc_write(ws, ws->upgrade_buf + ws->upgrade_sent,
                               ws->upgrade_len - ws->upgrade_sent);
        if (w == 0 && ws->tls) {             /* TLS WANT_WRITE: wait for writable */
            kl_watcher_rearm(ws->ev, ws->fd);
            return;
        }
        if (w < 0) {
            if (wsc_would_block(ws)) {
                kl_watcher_rearm(ws->ev, ws->fd);
                return;
            }
            wsc_error(ws, "handshake send failed");
            return;
        }
        if (w == 0) {
            wsc_error(ws, "connection closed during handshake");
            return;
        }
        ws->upgrade_sent += (size_t)w;

        if (ws->upgrade_sent >= ws->upgrade_len) {
            /* Done sending, switch to reading response */
            kl_watcher_mod(ws->ev, ws->fd, KL_EVENT_READ);
        } else {
            kl_watcher_rearm(ws->ev, ws->fd);
        }
        return;
    }

    /* Read upgrade response */
    if (!(ready & KL_EVENT_READ)) return;

    if (!ws->handshake_buf) {
        ws->handshake_cap = KL_WS_CLIENT_UPGRADE_BUF_INIT;
        ws->handshake_buf = kl_malloc(ws->alloc, ws->handshake_cap);
        if (!ws->handshake_buf) {
            wsc_error(ws, "allocation failed");
            return;
        }
        ws->handshake_len = 0;
    }

hs_read_more:
    /* Grow if needed.  Always keep one spare byte for a NUL terminator so
     * the str*-based handshake parser (strstr/strncmp/strncasecmp) cannot
     * over-read past the end of the buffer (L4). */
    if (ws->handshake_len + 1 >= ws->handshake_cap) {
        if (ws->handshake_cap >= KL_WS_CLIENT_HANDSHAKE_MAX) {
            wsc_error(ws, "handshake response too large");
            return;
        }
        size_t new_cap = ws->handshake_cap * 2;
        char *new_buf = kl_malloc(ws->alloc, new_cap);
        if (!new_buf) {
            wsc_error(ws, "allocation failed");
            return;
        }
        memcpy(new_buf, ws->handshake_buf, ws->handshake_len);
        kl_free(ws->alloc, ws->handshake_buf, ws->handshake_cap);
        ws->handshake_buf = new_buf;
        ws->handshake_cap = new_cap;
    }

    /* Reserve the last byte for the NUL terminator written below. */
    kl_ssize_t nread = wsc_read(ws, ws->handshake_buf + ws->handshake_len,
                              ws->handshake_cap - ws->handshake_len - 1);
    if (nread == 0 && ws->tls) {             /* TLS WANT_READ: part of a record arrived */
        kl_watcher_rearm(ws->ev, ws->fd);
        return;
    }
    if (nread < 0) {
        if (wsc_would_block(ws)) {
            kl_watcher_rearm(ws->ev, ws->fd);
            return;
        }
        wsc_error(ws, "handshake read failed");
        return;
    }
    if (nread == 0) {
        wsc_error(ws, "connection closed during handshake");
        return;
    }
    ws->handshake_len += (size_t)nread;
    ws->handshake_buf[ws->handshake_len] = '\0';

    int rc = wsc_parse_handshake_response(ws);
    if (rc < 0) {
        wsc_error(ws, "invalid handshake response");
        return;
    }
    if (rc == 0) {
        /* Need more data. Over TLS it may already be decrypted and held by the engine (a record
         * larger than the buffer): the socket will not signal for it, so read it now. The buffer
         * cap (KL_WS_CLIENT_HANDSHAKE_MAX) bounds the loop. */
        if (ws->tls && ws->tls->pending && ws->tls->pending(ws->tls) > 0)
            goto hs_read_more;
        kl_watcher_rearm(ws->ev, ws->fd);
        return;
    }

    /* Compute leftover bytes after HTTP headers (may contain WS frame data
     * that arrived in the same TCP segment as the upgrade response) */
    size_t http_end_offset = 0;
    for (size_t i = 0; i + 3 < ws->handshake_len; i++) {
        if (ws->handshake_buf[i] == '\r' && ws->handshake_buf[i+1] == '\n' &&
            ws->handshake_buf[i+2] == '\r' && ws->handshake_buf[i+3] == '\n') {
            http_end_offset = i + 4;
            break;
        }
    }
    size_t leftover_len = ws->handshake_len - http_end_offset;
    char *leftover = NULL;
    if (leftover_len > 0) {
        leftover = kl_malloc(ws->alloc, leftover_len);
        if (!leftover) {
            /* Frames that arrived with the 101 would be lost and the parser would start
             * mid-stream: fail instead. */
            wsc_error(ws, "out of memory");
            return;
        }
        memcpy(leftover, ws->handshake_buf + http_end_offset, leftover_len);
    }

    /* Handshake complete: free handshake buffers */
    if (ws->upgrade_buf) {
        kl_free(ws->alloc, ws->upgrade_buf, ws->upgrade_cap);
        ws->upgrade_buf = NULL;
    }
    if (ws->handshake_buf) {
        kl_free(ws->alloc, ws->handshake_buf, ws->handshake_cap);
        ws->handshake_buf = NULL;
    }

    /* Init frame parser */
    kl_ws_frame_init(&ws->fp);

    ws->state = WSC_OPEN;
    kl_watcher_mod(ws->ev, ws->fd, KL_EVENT_READ);

    if (ws->ping_interval_ms > 0) {
        ws->ping_timer_id = kl_timer_add(ws->ev, (uint64_t)ws->ping_interval_ms,
                                          wsc_ping_timer, ws);
    }

    if (ws->cbs.on_open)
        ws->cbs.on_open(ws, ws->user_data);

    /* Feed leftover bytes into frame parser (data that arrived with the
     * HTTP upgrade response in the same TCP segment) */
    if (leftover && leftover_len > 0 && ws->state == WSC_OPEN && !ws->free_requested) {
        KlAllocator *alloc = ws->alloc;
        int pr = wsc_process_frames(ws, (const uint8_t *)leftover, leftover_len);
        kl_free(alloc, leftover, leftover_len);
        if (pr != 0) return;                 /* closed or failed: ws must not be touched */
    } else if (leftover) {
        kl_free(ws->alloc, leftover, leftover_len);
    }

    /* Frames already decrypted and held by the TLS engine (they came in the record that carried
     * the 101) will not make the socket readable: read them now. */
    if (ws->tls && ws->tls->pending && ws->state == WSC_OPEN && !ws->free_requested &&
        ws->tls->pending(ws->tls) > 0)
        wsc_handle_open(ws);
}

/* Process WS frame data. Called from wsc_handle_open (normal reads) and
 * from handshake completion (leftover bytes). Returns 0 to rearm, -1 on
 * close/error (caller must not access ws after -1). */
static int wsc_process_frames(KlWsClientConn *ws, const uint8_t *data,
                               size_t len)
{
    size_t pos = 0;
    while (pos < len) {
        size_t payload_before = ws->fp.payload_read;
        size_t consumed = 0;
        int rc = kl_ws_frame_parse(&ws->fp, data + pos,
                                    len - pos, &consumed);

        if (rc < 0) {
            wsc_error(ws, "frame parse error");
            return -1;
        }

        /* RFC 6455 5.1: a client MUST close the connection on a masked frame from the server. */
        if (ws->fp.state != KL_WS_FRAME_HEADER && ws->fp.masked) {
            wsc_fail(ws, KL_WS_PROTOCOL_ERROR, "masked frame from server");
            return -1;
        }

        /* Extract payload bytes from this parse call */
        size_t payload_consumed = ws->fp.payload_read - payload_before;
        if (payload_consumed > 0 && ws->fp.state != KL_WS_FRAME_HEADER) {
            /* Payload bytes are at end of consumed range */
            size_t payload_offset = pos + consumed - payload_consumed;
            const char *payload_data = (const char *)(data + payload_offset);

            /* Frame size check */
            if (ws->fp.payload_len > ws->max_frame_size) {
                wsc_error(ws, "frame too large");
                return -1;
            }

            int opcode = ws->fp.opcode;
            /* A frame's payload can arrive over several reads; only its first chunk starts
             * anything. */
            int frame_start = (payload_before == 0);

            /* Control frames */
            if (opcode >= 0x8) {
                /* Gather the payload across reads (capped at 125 by the parser); act once the
                 * frame is complete, on all of it. */
                if (frame_start) ws->ctrl_len = 0;
                memcpy(ws->ctrl_buf + ws->ctrl_len, payload_data, payload_consumed);
                ws->ctrl_len += payload_consumed;
                payload_data = (const char *)ws->ctrl_buf;
                payload_consumed = ws->ctrl_len;
                if (rc == 1) {
                    if (opcode == KL_WS_OP_CLOSE) {
                        uint16_t code = 1005;            /* No Status Received */
                        const char *reason = NULL;
                        size_t reason_len = 0;
                        int bad = kl_ws_close_payload_check((const uint8_t *)payload_data,
                                                            payload_consumed);
                        if (bad) {                       /* RFC 6455 7.4 / 8.1 */
                            wsc_fail(ws, (uint16_t)bad, "invalid close frame");
                            return -1;
                        }
                        if (payload_consumed >= 2) {
                            code = (uint16_t)(((uint8_t)payload_data[0] << 8) |
                                              (uint8_t)payload_data[1]);
                            reason = payload_data + 2;
                            reason_len = payload_consumed - 2;
                        }
                        ws->close_received = 1;
                        if (!ws->close_sent) {
                            ws->close_sent = 1;
                            wsc_send_frame(ws, KL_WS_OP_CLOSE,
                                           payload_data, payload_consumed);
                        }
                        /* Close first, then notify: on_close is the last word on this
                         * connection, and it may free it. */
                        wsc_finish_close(ws, code, reason, reason_len);
                        return -1;
                    } else if (opcode == KL_WS_OP_PING) {
                        wsc_send_frame(ws, KL_WS_OP_PONG,
                                       payload_data, payload_consumed);
                    }
                    /* Pong: ignore */
                }
            } else {
                /* Data frame: reassemble. A new message starts only at the first chunk of a
                 * non-continuation frame; later chunks of the same frame just append. */
                int is_first = frame_start && (opcode != KL_WS_OP_CONTINUATION);
                if (is_first) {
                    if (ws->msg_opcode != 0) {           /* a message is already open */
                        wsc_fail(ws, KL_WS_PROTOCOL_ERROR, "new message inside a fragmented one");
                        return -1;
                    }
                    wsc_msg_reset(ws);
                    ws->msg_opcode = opcode;
                } else if (frame_start && ws->msg_opcode == 0) {
                    wsc_error(ws, "continuation without start");
                    return -1;
                }

                if (wsc_msg_append(ws, payload_data, payload_consumed) != 0) {
                    wsc_error(ws, "message too large");
                    return -1;
                }

                /* Incremental UTF-8 validation */
                if (ws->msg_opcode == KL_WS_OP_TEXT) {
                    kl_utf8_validate(&ws->utf8_state,
                                     (const uint8_t *)payload_data,
                                     payload_consumed);
                    if (ws->utf8_state == KL_UTF8_REJECT) {
                        wsc_error(ws, "invalid UTF-8");
                        return -1;
                    }
                }

                if (rc == 1 && ws->fp.fin) {
                    if (ws->msg_opcode == KL_WS_OP_TEXT &&
                        ws->utf8_state != KL_UTF8_ACCEPT) {
                        wsc_error(ws, "invalid UTF-8");
                        return -1;
                    }
                    if (ws->cbs.on_message)
                        ws->cbs.on_message(ws, ws->msg_buf, ws->msg_len,
                                           ws->msg_opcode == KL_WS_OP_BINARY,
                                           ws->user_data);
                    if (ws->free_requested || ws->state == WSC_CLOSED)
                        return -1;                       /* freed or closed in the callback */
                    wsc_msg_reset(ws);
                }
            }
        } else if (rc == 1) {
            /* Frame complete with no payload in this chunk */
            int opcode = ws->fp.opcode;
            if (opcode == KL_WS_OP_CLOSE) {
                ws->close_received = 1;
                if (!ws->close_sent) {
                    ws->close_sent = 1;
                    wsc_send_frame(ws, KL_WS_OP_CLOSE, NULL, 0);
                }
                wsc_finish_close(ws, 1005, NULL, 0);
                return -1;
            } else if (opcode == KL_WS_OP_PING) {
                wsc_send_frame(ws, KL_WS_OP_PONG, NULL, 0);
            } else if (opcode < 0x8 && (ws->fp.payload_len == 0 || ws->msg_opcode != 0)) {
                /* An empty data frame opens, continues or ends a message like any other; a final
                 * frame whose payload came in earlier reads ends its message. */
                if (ws->fp.payload_len == 0) {
                    if (opcode != KL_WS_OP_CONTINUATION) {
                        if (ws->msg_opcode != 0) {
                            wsc_fail(ws, KL_WS_PROTOCOL_ERROR, "new message inside a fragmented one");
                            return -1;
                        }
                        ws->msg_opcode = opcode;
                        ws->msg_len = 0;
                        ws->utf8_state = KL_UTF8_ACCEPT;
                    } else if (ws->msg_opcode == 0) {
                        wsc_fail(ws, KL_WS_PROTOCOL_ERROR, "continuation without start");
                        return -1;
                    }
                }
                if (!ws->fp.fin)
                    goto next_frame;
                if (ws->msg_opcode == KL_WS_OP_TEXT && ws->utf8_state != KL_UTF8_ACCEPT) {
                    wsc_fail(ws, 1007, "invalid UTF-8");
                    return -1;
                }
                if (ws->cbs.on_message)
                    ws->cbs.on_message(ws, ws->msg_buf ? ws->msg_buf : "",
                                       ws->msg_len,
                                       ws->msg_opcode == KL_WS_OP_BINARY,
                                       ws->user_data);
                if (ws->free_requested || ws->state == WSC_CLOSED)
                    return -1;                           /* freed or closed in the callback */
                wsc_msg_reset(ws);
            }
        }

    next_frame:
        pos += consumed;

        /* Reset frame parser for next frame */
        if (rc == 1)
            kl_ws_frame_init(&ws->fp);

        if (consumed == 0) break;
    }

    /* Check if close handshake complete */
    if (ws->close_sent && ws->close_received) {
        ws->state = WSC_CLOSED;
        wsc_close_connection(ws);
        return -1;
    }

    return 0;
}

static void wsc_handle_open(KlWsClientConn *ws)
{
    uint8_t buf[KL_WS_CLIENT_RECV_BUF_SIZE];
    int drains = 0;

read_more: ;
    kl_ssize_t nread = wsc_read(ws, buf, sizeof(buf));
    if (nread == 0 && ws->tls) {             /* TLS WANT_READ: part of a record arrived */
        kl_watcher_rearm(ws->ev, ws->fd);
        return;
    }
    if (nread < 0) {
        if (wsc_would_block(ws)) {
            kl_watcher_rearm(ws->ev, ws->fd);
            return;
        }
        /* A clean TLS close is -1 with at_eof: the same as a socket's end of stream. */
        if (!(ws->tls && ws->tls->at_eof && ws->tls->at_eof(ws->tls))) {
            wsc_error(ws, "read error");
            return;
        }
        nread = 0;
    }
    if (nread == 0) {
        /* Server closed connection */
        if (!ws->close_received)
            wsc_finish_close(ws, KL_WS_GOING_AWAY, NULL, 0);
        else {
            ws->state = WSC_CLOSED;
            wsc_close_connection(ws);
        }
        return;
    }

    if (wsc_process_frames(ws, buf, (size_t)nread) != 0)
        return;
    /* The socket will not signal readable again for plaintext the TLS engine already holds (a
     * record larger than this buffer): drain it now, bounded. */
    if (ws->tls && ws->tls->pending && ws->tls->pending(ws->tls) > 0 &&
        (ws->state == WSC_OPEN || ws->state == WSC_CLOSING) && !ws->free_requested &&
        ++drains < 256)
        goto read_more;
    kl_watcher_rearm(ws->ev, ws->fd);
}

/* ── Auto-ping timer callback ───────────────────────────────────── */

static void wsc_ping_timer(void *user_data) {
    KlWsClientConn *ws = user_data;
    if (ws->state != WSC_OPEN || ws->close_sent) return;
    kl_ws_client_send_ping(ws, NULL, 0);
    /* Re-add for recurring behavior */
    ws->ping_timer_id = kl_timer_add(ws->ev, (uint64_t)ws->ping_interval_ms,
                                      wsc_ping_timer, ws);
}

/* A deferred error report (wsc_error_later). The connection is already closed; on_error is the last
 * callback, and may free the connection: nothing touches it afterwards. */
static void wsc_error_timer(void *user_data) {
    KlWsClientConn *ws = user_data;
    ws->error_timer_id = -1;
    if (ws->cbs.on_error)
        ws->cbs.on_error(ws, ws->error_msg, ws->user_data);
}

/* Fail the connection from inside a public call: close it now, and report the error from a 0 ms
 * timer rather than call on_error under the caller. A free before the timer fires cancels it
 * (wsc_close_connection). If the timer cannot be added the connection is still closed, unreported. */
static void wsc_error_later(KlWsClientConn *ws, const char *msg) {
    ws->state = WSC_CLOSED;
    wsc_close_connection(ws);
    ws->error_msg = msg;
    ws->error_timer_id = kl_timer_add(ws->ev, 0, wsc_error_timer, ws);
}

/* Flush buffered outbound data on write-readiness. */
static void wsc_handle_writable(KlWsClientConn *ws)
{
    if (kl_drain_flush(&ws->out_drain) < 0) {
        wsc_error(ws, "write error");
        return;
    }
    /* Drops WRITE interest once fully drained; keeps it while pending. */
    wsc_update_write_interest(ws);
}

/* ── Event callback ─────────────────────────────────────────────── */

static void wsc_on_event_body(KlWsClientConn *ws, KlEventMask ready);

/* Every user callback fires from inside this handler. A kl_ws_client_free from one of them is
 * deferred to here, after the handler has stopped touching the connection. */
static void wsc_on_event(KlSocketHandle fd, KlEventMask ready, void *user_data)
{
    KlWsClientConn *ws = user_data;
    (void)fd;
    ws->in_event++;
    wsc_on_event_body(ws, ready);
    if (--ws->in_event == 0 && ws->free_requested)
        wsc_free_now(ws);                     /* destructive tail: no ws access after this */
}

static void wsc_on_event_body(KlWsClientConn *ws, KlEventMask ready)
{
    switch (ws->state) {
    case WSC_CONNECTING:
        wsc_handle_connecting(ws);
        break;
    case WSC_TLS_HANDSHAKE:
        wsc_handle_tls_handshake(ws);
        break;
    case WSC_WS_HANDSHAKE:
        wsc_handle_ws_handshake(ws, ready);
        break;
    case WSC_OPEN:
    case WSC_CLOSING:
        if (ready & KL_EVENT_WRITE) {
            wsc_handle_writable(ws);
            if (ws->state == WSC_CLOSED)
                break;
        }
        if (ready & KL_EVENT_READ)
            wsc_handle_open(ws);
        break;
    case WSC_CLOSED:
        break;
    }
}

/* ── Error + cleanup helpers ────────────────────────────────────── */

static void wsc_close_connection(KlWsClientConn *ws)
{
    if (ws->ping_timer_id >= 0) {
        kl_timer_cancel(ws->ev, ws->ping_timer_id);
        ws->ping_timer_id = -1;
    }
    if (ws->error_timer_id >= 0) {
        kl_timer_cancel(ws->ev, ws->error_timer_id);
        ws->error_timer_id = -1;
    }
    if (kl_handle_valid(ws->fd)) {
        kl_watcher_del(ws->ev, ws->fd);
        if (ws->tls) {
            ws->tls->shutdown(ws->tls, ws->fd);
            ws->tls->destroy(ws->tls);
            ws->tls = NULL;
        }
        kl_sock_close(ws->ev->sockets, ws->fd);
        ws->fd = KL_INVALID_SOCKET;
    }
}

/* The connection is over: close it, then tell the user. on_close is the last callback, and the
 * user may free the connection in it (deferred by wsc_on_event). */
static void wsc_finish_close(KlWsClientConn *ws, uint16_t code, const char *reason, size_t len)
{
    ws->state = WSC_CLOSED;
    wsc_close_connection(ws);
    if (ws->cbs.on_close)
        ws->cbs.on_close(ws, code, reason, len, ws->user_data);
}

/* Fail the connection for a protocol violation (RFC 6455 7.1.7): send a close frame with `code`,
 * then close and report the error. */
static void wsc_fail(KlWsClientConn *ws, uint16_t code, const char *msg)
{
    if (!ws->close_sent) {
        uint8_t b[2] = { (uint8_t)(code >> 8), (uint8_t)code };
        ws->close_sent = 1;
        (void)wsc_send_frame(ws, KL_WS_OP_CLOSE, (const char *)b, sizeof b);
        (void)kl_drain_flush(&ws->out_drain);   /* best effort before the socket closes */
    }
    wsc_error(ws, msg);
}

/* A received close payload is invalid if it is one byte long, carries a status code that may not
 * appear on the wire (RFC 6455 7.4.1/7.4.2: below 1000, 1004-1006, 1015, unassigned 1016-2999,
 * 5000 and up), or a reason that is not UTF-8. Returns the close code to fail with, or 0 if valid. */
static void wsc_error(KlWsClientConn *ws, const char *msg)
{
    ws->state = WSC_CLOSED;
    wsc_close_connection(ws);
    if (ws->cbs.on_error)
        ws->cbs.on_error(ws, msg, ws->user_data);
}

/* ── Public API ─────────────────────────────────────────────────── */

KlWsClientConn *kl_ws_client_connect(KlEventCtx *ev, KlAllocator *alloc,
                                      const KlWsClientConfig *cfg,
                                      const char *url,
                                      const KlWsClientCallbacks *cbs,
                                      void *user_data)
{
    if (!ev || !kl_allocator_ops_valid(alloc) || !url)
        return NULL;

    KlUrl parsed;
    if (kl_url_parse(url, &parsed) != 0)
        return NULL;
    if (!parsed.is_ws)
        return NULL;
    /* UNIX socket target (ws+unix:// / wss+unix://): no host/port. Normalize
     * the Host header to "localhost"; the connection goes to parsed.unix_path. */
    if (parsed.is_unix) {
        parsed.host = "localhost";
        parsed.host_len = 9;
    }

    KlTlsConfig *tls_cfg = cfg ? cfg->tls : NULL;
    /* Fail closed: a TLS config with no factory cannot secure the connection. */
    if (parsed.is_https && (!tls_cfg || !tls_cfg->factory))
        return NULL;
    if (!parsed.is_https)
        tls_cfg = NULL;

    /* Host for the upgrade request (SNI too when wss). */
    char host_buf[256];
    if (parsed.host_len >= sizeof(host_buf))
        return NULL;
    memcpy(host_buf, parsed.host, parsed.host_len);
    host_buf[parsed.host_len] = '\0';

    KlSocketHandle fd;
    int rc = -1;
    if (parsed.is_unix) {
        /* Connect directly to the UNIX socket, bypassing DNS. */
        KlSockAddr usa;
        if (kl_sockaddr_from_unix(&usa, parsed.unix_path) != 0)
            return NULL;

        fd = kl_sock_socket(ev->sockets, AF_UNIX, SOCK_STREAM, 0);
        if (!kl_handle_valid(fd))
            return NULL;
        kl_sock_set_cloexec(ev->sockets, fd);   /* never inherited by an embedder's children */
        kl_sock_set_nosigpipe(ev->sockets, fd);
        if (kl_sock_set_nonblocking(ev->sockets, fd) < 0) {
            kl_sock_close(ev->sockets, fd);
            return NULL;
        }
        rc = kl_sock_connect(ev->sockets, fd, &usa);
        if (rc < 0 && kl_sock_io_status(ev->sockets) != KL_IO_PENDING) {
            kl_sock_close(ev->sockets, fd);
            return NULL;
        }
    } else {
        /* DNS resolve → KlSockAddr (blocking; async client owns the resolver) */
        KlSockAddr addrs[KL_RESOLVE_MAX_ADDRS];
        int naddr = 0;
        if (kl_resolve_sync(host_buf, (uint16_t)parsed.port, SOCK_STREAM,
                            addrs, KL_RESOLVE_MAX_ADDRS, &naddr) != 0)
            return NULL;
        const KlSockAddr *csa = &addrs[0];
        int family = (kl_sockaddr_family(csa) == KL_AF_INET6) ? AF_INET6 : AF_INET;

        /* Create non-blocking socket */
        fd = kl_sock_socket(ev->sockets, family, SOCK_STREAM, 0);
        if (!kl_handle_valid(fd))
            return NULL;

        kl_sock_set_cloexec(ev->sockets, fd);   /* never inherited by an embedder's children */
        kl_sock_set_nosigpipe(ev->sockets, fd);
        if (kl_sock_set_nonblocking(ev->sockets, fd) < 0) {
            kl_sock_close(ev->sockets, fd);
            return NULL;
        }

        rc = kl_sock_connect(ev->sockets, fd, csa);

        if (rc < 0 && kl_sock_io_status(ev->sockets) != KL_IO_PENDING) {
            kl_sock_close(ev->sockets, fd);
            return NULL;
        }
    }

    /* Allocate connection */
    KlWsClientConn *ws = kl_malloc(alloc, sizeof(KlWsClientConn));
    if (!ws) {
        kl_sock_close(ev->sockets, fd);
        return NULL;
    }
    memset(ws, 0, sizeof(*ws));

    ws->fd = fd;
    /* A connect that completed at once may go straight to the upgrade only without TLS; with TLS it
     * must take the CONNECTING path, which sets up the session (wsc_handle_connecting). Skipping it
     * sent the upgrade, and every frame after it, in plaintext. */
    ws->state = (rc == 0 && !(tls_cfg && tls_cfg->factory)) ? WSC_WS_HANDSHAKE : WSC_CONNECTING;
    ws->ev = ev;
    ws->alloc = alloc;
    ws->tls_cfg = tls_cfg;
    ws->max_frame_size = (cfg && cfg->max_frame_size > 0) ? cfg->max_frame_size
                                                            : KL_WS_CLIENT_DEFAULT_MAX_FRAME;
    ws->ping_interval_ms = cfg ? cfg->ping_interval_ms : 0;
    ws->ping_timer_id = -1;
    ws->error_timer_id = -1;
    if (cbs)
        ws->cbs = *cbs;
    ws->user_data = user_data;

    /* Outbound backpressure buffer (lazy-allocated on first would-block). */
    kl_drain_init(&ws->out_drain, wsc_drain_write_fn, ws, alloc);
    kl_drain_set_max_size(&ws->out_drain, KL_WS_CLIENT_MAX_DRAIN);
    ws->out_drain_ready = 1;

    memcpy(ws->host_buf, host_buf, parsed.host_len + 1);

    /* Generate WebSocket key and build upgrade request */
    if (wsc_generate_key(ws) != 0 ||
        wsc_build_upgrade(ws, &parsed, cfg ? cfg->protocol : NULL) != 0) {
        kl_sock_close(ev->sockets, fd);
        kl_free(alloc, ws, sizeof(KlWsClientConn));
        return NULL;
    }

    /* Register watcher: connect in progress, wait for writable */
    if (kl_watcher_add(ev, fd, KL_EVENT_WRITE, wsc_on_event, ws) != 0) {
        if (ws->upgrade_buf)
            kl_free(alloc, ws->upgrade_buf, ws->upgrade_cap);
        kl_sock_close(ev->sockets, fd);
        kl_free(alloc, ws, sizeof(KlWsClientConn));
        return NULL;
    }

    return ws;
}

int kl_ws_client_send_text(KlWsClientConn *ws, const char *data, size_t len)
{
    if (!ws || ws->state != WSC_OPEN || ws->close_sent) return -1;
    return wsc_send_frame(ws, KL_WS_OP_TEXT, data, len);
}

int kl_ws_client_send_binary(KlWsClientConn *ws, const char *data, size_t len)
{
    if (!ws || ws->state != WSC_OPEN || ws->close_sent) return -1;
    return wsc_send_frame(ws, KL_WS_OP_BINARY, data, len);
}

int kl_ws_client_send_ping(KlWsClientConn *ws, const char *data, size_t len)
{
    if (!ws || ws->state != WSC_OPEN || ws->close_sent) return -1;
    if (len > 125) return -1;
    return wsc_send_frame(ws, KL_WS_OP_PING, data, len);
}

void kl_ws_client_close(KlWsClientConn *ws, uint16_t code, const char *reason,
                          size_t reason_len)
{
    if (!ws || ws->state != WSC_OPEN || ws->close_sent) return;

    ws->close_sent = 1;
    ws->state = WSC_CLOSING;

    /* Build close payload */
    uint8_t buf[127];
    size_t plen = 0;
    if (code != 0) {
        buf[0] = (uint8_t)(code >> 8);
        buf[1] = (uint8_t)(code);
        plen = 2;
        if (reason && reason_len > 0) {
            if (reason_len > 123) reason_len = 123;
            memcpy(buf + 2, reason, reason_len);
            plen += reason_len;
        }
    }

    /* No Close went out (no entropy for the mask, a write error): there is no closing handshake to
     * wait for, so fail the connection now rather than sit in CLOSING until the peer acts. The error
     * is reported from the loop: on_error may free the connection, and the caller may be about to. */
    if (wsc_send_frame(ws, KL_WS_OP_CLOSE, (const char *)buf, plen) < 0)
        wsc_error_later(ws, "close frame could not be sent");
}

void kl_ws_client_free(KlWsClientConn *ws)
{
    if (!ws) return;
    if (ws->in_event) {                       /* called from a callback: finish it on unwind */
        ws->free_requested = 1;
        ws->state = WSC_CLOSED;
        wsc_close_connection(ws);
        return;
    }
    wsc_free_now(ws);
}

static void wsc_free_now(KlWsClientConn *ws)
{
    wsc_close_connection(ws);

    if (ws->upgrade_buf) {
        kl_free(ws->alloc, ws->upgrade_buf, ws->upgrade_cap);
        ws->upgrade_buf = NULL;
    }
    if (ws->handshake_buf) {
        kl_free(ws->alloc, ws->handshake_buf, ws->handshake_cap);
        ws->handshake_buf = NULL;
    }
    if (ws->msg_buf) {
        kl_free(ws->alloc, ws->msg_buf, ws->msg_cap);
        ws->msg_buf = NULL;
    }
    if (ws->out_drain_ready) {
        kl_drain_free(&ws->out_drain);
        ws->out_drain_ready = 0;
    }

    KlAllocator *alloc = ws->alloc;
    kl_free(alloc, ws, sizeof(KlWsClientConn));
}

/* Every object type this file places in memory obtained from a KlAllocator. Kept at the end of
 * the file, with its include, so no line above moves (line numbers reach the code via assert). */
#include "../../alloc_align_internal.h"
KL_ALLOC_ALIGN_ASSERT_(KlWsClientConn);
