/*
 * test_websocket_client_peer.c: the WebSocket client against a raw peer that sends exactly the bytes
 * each case needs (audit L12).
 *
 * Freeing the connection from a callback. kl_ws_client_free from on_close, on_message or on_open is
 * the natural pattern; on_close used to run BEFORE the connection was closed, and the frame loop kept
 * using the connection after on_message, so the free was a use-after-free. The client's allocator
 * here POISONS and QUARANTINES every freed block (as in test_http_client_free_in_done): a later read
 * sees garbage and a later write is caught by the final check, with or without a sanitizer.
 *
 * Protocol violations from the server (RFC 6455): a masked frame (5.1) and an invalid close frame
 * (7.4: a code that may not appear on the wire, or a reason that is not UTF-8) must fail the
 * connection with a close frame carrying 1002 / 1007, not be accepted. An upgrade response that never
 * ends its headers must not grow the client's buffer without bound.
 *
 * The peer's state is static: a failed ASSERT returns without joining its thread, and a thread left
 * running on a reused stack frame would turn a clean failure into a crash.
 */
#include "utest.h"
#include <keel/keel.h>
#include <keel/websocket.h>
#include <keel/websocket_client.h>
#include "net_compat.h"
#include "platform_thread.h"
#include "platform_socket.h"   /* kl_internal_plat_socket_runtime_init */
#include "sha1.h"
#include "base64.h"
#include "mock_tls.h"   /* identity TLS: a record held in the engine, served in pieces */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── Poisoning, quarantining allocator ──────────────────────────────────────────────────────── */

#define QMAX 4096
static struct { unsigned char *p; size_t n; } g_q[QMAX];
static int g_nq;

/* When set, the allocation of exactly this size fails (the growth-test gate). The client runs on
 * the test thread, the peer on its own with raw sockets, so the gate is race-free. */
static size_t g_fail_size;

static void *q_malloc(void *c, size_t n) {
    (void)c;
    if (g_fail_size && n == g_fail_size) return NULL;
    return malloc(n ? n : 1);
}
static void *q_realloc(void *c, void *p, size_t o, size_t n) { (void)c; (void)o; return realloc(p, n ? n : 1); }
static void q_free(void *c, void *p, size_t n) {
    (void)c;
    if (!p) return;
    memset(p, 0xDD, n);
    if (g_nq < QMAX) { g_q[g_nq].p = p; g_q[g_nq].n = n; g_nq++; }
    else free(p);
}
static KlAllocator g_qa = { q_malloc, q_realloc, q_free, NULL };

static int quarantine_check_and_release(void) {
    int written = 0;
    for (int i = 0; i < g_nq; i++) {
        for (size_t k = 0; k < g_q[i].n; k++)
            if (g_q[i].p[k] != 0xDD) { written++; break; }
        free(g_q[i].p);
    }
    g_nq = 0;
    return written;
}

/* ── Raw peer ───────────────────────────────────────────────────────────────────────────────── */

typedef struct {
    KlSocketHandle listen_fd;
    int            port;
    const unsigned char *after;     /* bytes sent right after the 101, in the same write */
    size_t         after_len;
    int            raw_reply;       /* send `after` INSTEAD of a 101 (handshake cases) */
    const char    *upgrade_value;   /* the 101's Upgrade value (NULL = "websocket") */
    const char    *extra_headers;   /* extra 101 header lines, each ending in \r\n (NULL = none) */
    unsigned char  got[256];        /* what the client sent after the upgrade request */
    size_t         got_len;
    char           req_head[2048];  /* the upgrade request itself, as received */
    KlPlatThread   tid;
} Peer;

static int peer_listen(Peer *p) {
    memset(p, 0, sizeof(*p));
    if (kl_internal_plat_socket_runtime_init() != 0) return -1;
    KlSocketHandle fd = (KlSocketHandle)socket(AF_INET, SOCK_STREAM, 0);
    if (!kl_handle_valid(fd)) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t al = sizeof(a);
    if (bind((int)fd, (struct sockaddr *)&a, sizeof(a)) != 0 || listen((int)fd, 4) != 0 ||
        getsockname((int)fd, (struct sockaddr *)&a, &al) != 0) {
        kl_test_closesock(fd);
        return -1;
    }
    p->listen_fd = fd;
    p->port = ntohs(a.sin_port);
    return 0;
}

static void accept_value(const char *req, char out[64]) {
    out[0] = '\0';
    const char *k = strstr(req, "Sec-WebSocket-Key: ");
    if (!k) return;
    k += strlen("Sec-WebSocket-Key: ");
    const char *e = strstr(k, "\r\n");
    if (!e || e - k > 64) return;
    char cat[128];
    size_t kl = (size_t)(e - k);
    memcpy(cat, k, kl);
    memcpy(cat + kl, KL_WS_MAGIC_GUID, strlen(KL_WS_MAGIC_GUID));
    uint8_t dig[20];
    kl_sha1(cat, kl + strlen(KL_WS_MAGIC_GUID), dig);
    size_t ol = 0;
    kl_base64_encode(dig, sizeof dig, out, &ol);
    out[ol] = '\0';
}

static void peer_thread(void *arg) {
    Peer *p = arg;
    if (kl_test_poll1(p->listen_fd, 0, 5000) <= 0) return;
    KlSocketHandle c = (KlSocketHandle)accept((int)p->listen_fd, NULL, NULL);
    if (!kl_handle_valid(c)) return;
    char req[2048];
    size_t got = 0;
    while (got < sizeof(req) - 1 && kl_test_poll1(c, 0, 3000) > 0) {
        long n = kl_test_sockread(c, req + got, sizeof(req) - 1 - got);
        if (n <= 0) break;
        got += (size_t)n;
        req[got] = '\0';
        if (strstr(req, "\r\n\r\n")) break;
    }
    memcpy(p->req_head, req, got + 1);
    static unsigned char out[32 * 1024];
    size_t ol = 0;
    if (!p->raw_reply) {
        char acc[64];
        accept_value(req, acc);
        ol = (size_t)snprintf((char *)out, sizeof out,
                              "HTTP/1.1 101 Switching Protocols\r\nUpgrade: %s\r\n"
                              "Connection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n%s\r\n",
                              p->upgrade_value ? p->upgrade_value : "websocket", acc,
                              p->extra_headers ? p->extra_headers : "");
    }
    if (p->after_len)                     /* after may be NULL (memcpy's source must not be) */
        memcpy(out + ol, p->after, p->after_len);
    ol += p->after_len;
    (void)kl_test_sockwrite(c, out, ol);
    /* Record what the client sends back (its close frame), until it closes. In a handshake case
     * hold the connection longer than the client waits, so only the client's own limit can end
     * the handshake, not this peer's close. */
    while (kl_test_poll1(c, 0, p->raw_reply ? 8000 : 3000) > 0) {
        long n = kl_test_sockread(c, p->got + p->got_len, sizeof(p->got) - p->got_len);
        if (n <= 0) break;
        p->got_len += (size_t)n;
        if (p->got_len == sizeof(p->got)) break;
    }
    kl_test_closesock(c);
}

static void peer_finish(Peer *p) {
    kl_internal_plat_thread_join(&p->tid);
    kl_test_closesock(p->listen_fd);
}

/* The status code of the first close frame the client sent (client frames are masked), or 0. */
static int client_close_code(const Peer *p) {
    if (p->got_len < 8 || (p->got[0] & 0x0F) != KL_WS_OP_CLOSE || !(p->got[1] & 0x80)) return 0;
    size_t plen = p->got[1] & 0x7F;
    if (plen < 2) return 0;
    const unsigned char *key = p->got + 2;
    return ((p->got[6] ^ key[0]) << 8) | (p->got[7] ^ key[1]);
}

/* ── Client side ────────────────────────────────────────────────────────────────────────────── */

typedef struct {
    int opened, messages, closed, errors;
    int free_in;   /* 1 = on_open, 2 = on_message, 3 = on_close: free the connection there */
    char last[2048];   /* payload of the last on_message (growth tests) */
    size_t last_len;
    int last_bin;
    const char *last_err;   /* last on_error message, or NULL */
    KlWsClientConn *ws;
} Cli;

static void c_open(KlWsClientConn *ws, void *ud) {
    Cli *c = ud; c->opened++;
    if (c->free_in == 1) { kl_ws_client_free(ws); c->ws = NULL; }
}
static void c_msg(KlWsClientConn *ws, const char *d, size_t n, int bin, void *ud) {
    Cli *c = ud; c->messages++;
    c->last_len = n;                                       /* the full length, even when truncated */
    size_t take = n < sizeof c->last ? n : sizeof c->last;
    memcpy(c->last, d, take);
    c->last_bin = bin;
    (void)ws;
    if (c->free_in == 2) { kl_ws_client_free(ws); c->ws = NULL; }
}
static void c_close(KlWsClientConn *ws, uint16_t code, const char *r, size_t rl, void *ud) {
    (void)code; (void)r; (void)rl;
    Cli *c = ud; c->closed++;
    if (c->free_in == 3) { kl_ws_client_free(ws); c->ws = NULL; }
}
static void c_err(KlWsClientConn *ws, const char *msg, void *ud) {
    (void)ws;
    Cli *c = ud; c->errors++; c->last_err = msg;
    if (c->free_in == 4) { kl_ws_client_free(ws); c->ws = NULL; }
}

static void run_case_cfg(Peer *p, Cli *c, const KlWsClientConfig *cfg) {
    KlAllocator a = kl_allocator_default();
    KlEventCtx ev;
    if (kl_event_ctx_init(&ev, &a) != 0) return;
    char url[64];
    snprintf(url, sizeof url, "ws://127.0.0.1:%d/", p->port);
    KlWsClientCallbacks cbs = { .on_open = c_open, .on_message = c_msg,
                                .on_close = c_close, .on_error = c_err };
    kl_internal_plat_thread_create(&p->tid, peer_thread, p);
    c->ws = kl_ws_client_connect(&ev, &g_qa, cfg, url, &cbs, c);
    for (int i = 0; i < 300 && c->ws && !c->closed && !c->errors; i++)
        (void)kl_event_ctx_run(&ev, 16, 10);
    for (int i = 0; i < 5; i++) (void)kl_event_ctx_run(&ev, 16, 1);   /* stale events, if any */
    if (c->ws) kl_ws_client_free(c->ws);
    kl_event_ctx_free(&ev);
    peer_finish(p);
}

static void run_case(Peer *p, Cli *c) { run_case_cfg(p, c, NULL); }

/* An unmasked server frame: FIN + opcode, 7-bit length, payload. */
static size_t frame(unsigned char *o, int op, const void *pl, size_t n) {
    o[0] = (unsigned char)(0x80 | op);
    o[1] = (unsigned char)n;
    memcpy(o + 2, pl, n);
    return 2 + n;
}

/* An unmasked server frame with a 16-bit extended payload length (126..65535). */
static size_t frame16(unsigned char *o, int op, const void *pl, size_t n) {
    o[0] = (unsigned char)(0x80 | op);
    o[1] = 126;                                              /* 7-bit marker; no MASK bit */
    o[2] = (unsigned char)(n >> 8);
    o[3] = (unsigned char)n;
    memcpy(o + 4, pl, n);
    return 4 + n;
}

/* ── Freeing from a callback ────────────────────────────────────────────────────────────────── */

UTEST(wsc_peer, free_in_on_close_is_safe) {
    static Peer p; ASSERT_EQ(peer_listen(&p), 0);
    static unsigned char f[16];
    const unsigned char code[2] = { 0x03, 0xE8 };            /* 1000 */
    p.after = f; p.after_len = frame(f, KL_WS_OP_CLOSE, code, 2);
    Cli c; memset(&c, 0, sizeof c); c.free_in = 3;
    run_case(&p, &c);
    ASSERT_EQ(c.closed, 1);
    ASSERT_EQ(quarantine_check_and_release(), 0);           /* was: written after free */
}

UTEST(wsc_peer, free_in_on_message_is_safe) {
    static Peer p; ASSERT_EQ(peer_listen(&p), 0);
    static unsigned char f[32];
    size_t n = frame(f, KL_WS_OP_TEXT, "one", 3);
    n += frame(f + n, KL_WS_OP_TEXT, "two", 3);              /* a second frame in the same read */
    p.after = f; p.after_len = n;
    Cli c; memset(&c, 0, sizeof c); c.free_in = 2;
    run_case(&p, &c);
    ASSERT_EQ(c.messages, 1);                                /* nothing after the free */
    ASSERT_EQ(quarantine_check_and_release(), 0);
}

UTEST(wsc_peer, free_in_on_open_with_frames_behind_is_safe) {
    static Peer p; ASSERT_EQ(peer_listen(&p), 0);
    static unsigned char f[16];
    p.after = f; p.after_len = frame(f, KL_WS_OP_TEXT, "hi", 2);   /* arrives with the 101 */
    Cli c; memset(&c, 0, sizeof c); c.free_in = 1;
    run_case(&p, &c);
    ASSERT_EQ(c.opened, 1);
    ASSERT_EQ(c.messages, 0);
    ASSERT_EQ(quarantine_check_and_release(), 0);
}

/* ── Protocol violations ────────────────────────────────────────────────────────────────────── */

UTEST(wsc_peer, masked_server_frame_fails_with_1002) {
    static Peer p; ASSERT_EQ(peer_listen(&p), 0);
    static const unsigned char masked[] = { 0x81, 0x82, 1, 2, 3, 4, 'h' ^ 1, 'i' ^ 2 };
    p.after = masked; p.after_len = sizeof masked;
    Cli c; memset(&c, 0, sizeof c);
    run_case(&p, &c);
    ASSERT_EQ(c.messages, 0);                                /* was: delivered as "hi" */
    ASSERT_EQ(c.errors, 1);
    ASSERT_EQ(client_close_code(&p), 1002);
    (void)quarantine_check_and_release();
}

UTEST(wsc_peer, close_code_not_allowed_on_the_wire_fails_with_1002) {
    static Peer p; ASSERT_EQ(peer_listen(&p), 0);
    static unsigned char f[16];
    const unsigned char code[2] = { 0x03, 0xED };            /* 1005: never sent on the wire */
    p.after = f; p.after_len = frame(f, KL_WS_OP_CLOSE, code, 2);
    Cli c; memset(&c, 0, sizeof c);
    run_case(&p, &c);
    ASSERT_EQ(c.closed, 0);                                  /* was: on_close(1005) */
    ASSERT_EQ(c.errors, 1);
    ASSERT_EQ(client_close_code(&p), 1002);                  /* was: the 1005 echoed back */
    (void)quarantine_check_and_release();
}

UTEST(wsc_peer, close_reason_not_utf8_fails_with_1007) {
    static Peer p; ASSERT_EQ(peer_listen(&p), 0);
    static unsigned char f[16];
    const unsigned char pl[4] = { 0x03, 0xE8, 0xC3, 0x28 };  /* 1000 + an invalid UTF-8 pair */
    p.after = f; p.after_len = frame(f, KL_WS_OP_CLOSE, pl, sizeof pl);
    Cli c; memset(&c, 0, sizeof c);
    run_case(&p, &c);
    ASSERT_EQ(c.closed, 0);
    ASSERT_EQ(c.errors, 1);
    ASSERT_EQ(client_close_code(&p), 1007);
    (void)quarantine_check_and_release();
}

/* The Host header carries the port when it is not the scheme's default (RFC 9110 7.2). The upgrade
 * request wrote only the host, so a server on another port (every test peer here) saw the wrong
 * authority, and a virtual-hosted WebSocket server could route the upgrade to the wrong site. */
UTEST(wsc_peer, upgrade_request_host_carries_a_non_default_port) {
    static Peer p; ASSERT_EQ(peer_listen(&p), 0);
    static unsigned char f[16];
    const unsigned char pl[2] = { 0x03, 0xE8 };               /* a normal close ends the case */
    p.after = f; p.after_len = frame(f, KL_WS_OP_CLOSE, pl, sizeof pl);
    Cli c; memset(&c, 0, sizeof c);
    run_case(&p, &c);
    (void)quarantine_check_and_release();
    char want[64];
    snprintf(want, sizeof want, "Host: 127.0.0.1:%d\r\n", p.port);
    ASSERT_TRUE(strstr(p.req_head, "GET / HTTP/1.1") != NULL);
    ASSERT_TRUE(strstr(p.req_head, want) != NULL);   /* was "Host: 127.0.0.1", the port dropped */
}

UTEST(wsc_peer, valid_close_is_echoed_and_reported) {
    static Peer p; ASSERT_EQ(peer_listen(&p), 0);
    static unsigned char f[16];
    const unsigned char pl[4] = { 0x0F, 0xA0, 'o', 'k' };    /* 4000 (application range) */
    p.after = f; p.after_len = frame(f, KL_WS_OP_CLOSE, pl, sizeof pl);
    Cli c; memset(&c, 0, sizeof c);
    run_case(&p, &c);
    ASSERT_EQ(c.closed, 1);
    ASSERT_EQ(c.errors, 0);
    ASSERT_EQ(client_close_code(&p), 4000);
    (void)quarantine_check_and_release();
}

UTEST(wsc_peer, endless_handshake_response_is_capped) {
    static Peer p; ASSERT_EQ(peer_listen(&p), 0);
    static unsigned char big[24 * 1024];
    const char *h = "HTTP/1.1 101 Switching Protocols\r\nX-Pad: ";
    size_t hl = strlen(h);
    memcpy(big, h, hl);
    memset(big + hl, 'a', sizeof big - hl);                  /* the headers never end */
    p.after = big; p.after_len = sizeof big; p.raw_reply = 1;
    Cli c; memset(&c, 0, sizeof c);
    run_case(&p, &c);
    ASSERT_EQ(c.opened, 0);
    ASSERT_EQ(c.errors, 1);                                  /* was: kept reading and growing */
    (void)quarantine_check_and_release();
}

/* ── The handshake is a WebSocket handshake ─────────────────────────────────────────────────── */
/* A 101 with the right accept value was enough. It must also upgrade to "websocket", and must not
 * negotiate an extension the client never offered (its frames would then carry RSV bits the client
 * cannot read). */
UTEST(wsc_peer, upgrade_to_another_protocol_is_refused) {
    static Peer p; ASSERT_EQ(peer_listen(&p), 0);
    p.upgrade_value = "h2c";
    Cli c; memset(&c, 0, sizeof c);
    run_case(&p, &c);
    ASSERT_EQ(c.opened, 0);                                  /* was: opened */
    ASSERT_EQ(c.errors, 1);
    (void)quarantine_check_and_release();
}

UTEST(wsc_peer, unoffered_extension_is_refused) {
    static Peer p; ASSERT_EQ(peer_listen(&p), 0);
    p.extra_headers = "Sec-WebSocket-Extensions: permessage-deflate\r\n";
    Cli c; memset(&c, 0, sizeof c);
    run_case(&p, &c);
    ASSERT_EQ(c.opened, 0);                                  /* was: opened */
    ASSERT_EQ(c.errors, 1);
    (void)quarantine_check_and_release();
}

/* ── Fragmentation (RFC 6455 5.4) ───────────────────────────────────────────────────────────── */
static size_t frag(unsigned char *o, int fin, int op, const void *pl, size_t n) {
    o[0] = (unsigned char)((fin ? 0x80 : 0) | op);
    o[1] = (unsigned char)n;
    if (n) memcpy(o + 2, pl, n);
    return 2 + n;
}

/* A new data frame while a fragmented message is open is a protocol error; it used to replace the
 * open message silently. */
UTEST(wsc_peer, new_message_inside_a_fragmented_one_fails_with_1002) {
    static Peer p; ASSERT_EQ(peer_listen(&p), 0);
    static unsigned char f[32];
    size_t n = frag(f, 0, KL_WS_OP_TEXT, "a", 1);
    n += frag(f + n, 1, KL_WS_OP_TEXT, "b", 1);
    p.after = f; p.after_len = n;
    Cli c; memset(&c, 0, sizeof c);
    run_case(&p, &c);
    ASSERT_EQ(c.messages, 0);                                /* was: "b" delivered */
    ASSERT_EQ(c.errors, 1);
    ASSERT_EQ(client_close_code(&p), 1002);
    (void)quarantine_check_and_release();
}

/* An empty first fragment starts a message; its continuation completes it. */
UTEST(wsc_peer, empty_first_fragment_starts_the_message) {
    static Peer p; ASSERT_EQ(peer_listen(&p), 0);
    static unsigned char f[32];
    size_t n = frag(f, 0, KL_WS_OP_TEXT, NULL, 0);
    n += frag(f + n, 1, KL_WS_OP_CONTINUATION, "x", 1);
    p.after = f; p.after_len = n;
    Cli c; memset(&c, 0, sizeof c);
    run_case(&p, &c);
    ASSERT_EQ(c.errors, 0);                                  /* was: "continuation without start" */
    ASSERT_EQ(c.messages, 1);
    (void)quarantine_check_and_release();
}

/* ── A large 101 inside one TLS record ───────────────────────────────── */
/* The handshake read takes at most the free handshake buffer (511 bytes at first). Over TLS the
 * rest of a larger 101 stays inside the TLS engine, not the socket, and the client waited for the
 * socket to become readable again: it never did, so the handshake hung. The identity mock TLS
 * holds the whole 101 as one record and serves it in pieces, as a real TLS engine does. */
UTEST(wsc_peer, large_101_in_one_tls_record_completes_the_handshake) {
    static Peer p; ASSERT_EQ(peer_listen(&p), 0);
    static char pad[700];
    memset(pad, 'p', sizeof pad - 3);
    memcpy(pad + sizeof pad - 3, "\r\n", 3);
    static char extra[800];
    snprintf(extra, sizeof extra, "X-Pad: %s", pad);          /* pushes the 101 past 511 bytes */
    p.extra_headers = extra;
    size_t len_101 = strlen("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
                            "Connection: Upgrade\r\nSec-WebSocket-Accept: ") + 28 + 2 +
                     strlen(extra) + 2;
    kl_atomic_store_int(&mock_tls_split_after, (int)(0));                                  /* the first record is the 101 */
    kl_atomic_store_int(&mock_tls_split_record, (int)(len_101));

    Cli c; memset(&c, 0, sizeof c);
    KlAllocator a = kl_allocator_default();
    KlEventCtx ev;
    ASSERT_EQ(kl_event_ctx_init(&ev, &a), 0);
    char url[64];
    snprintf(url, sizeof url, "wss://127.0.0.1:%d/", p.port);
    KlWsClientCallbacks cbs = { .on_open = c_open, .on_message = c_msg,
                                .on_close = c_close, .on_error = c_err };
    KlTlsConfig tls = { .ctx = NULL, .factory = mock_tls_create };
    KlWsClientConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.tls = &tls;
    kl_internal_plat_thread_create(&p.tid, peer_thread, &p);
    c.ws = kl_ws_client_connect(&ev, &g_qa, &cfg, url, &cbs, &c);
    /* Well before the peer gives up (it holds the connection for seconds): a client stuck on the
     * held bytes only gets going again when the peer closes, which is not completing a handshake. */
    uint64_t t0 = kl_monotonic_ms();
    while (kl_monotonic_ms() - t0 < 500 && c.ws && !c.opened && !c.closed && !c.errors)
        (void)kl_event_ctx_run(&ev, 16, 10);
    int opened = c.opened;
    if (c.ws) kl_ws_client_free(c.ws);
    for (int i = 0; i < 5; i++) (void)kl_event_ctx_run(&ev, 16, 1);
    kl_event_ctx_free(&ev);
    peer_finish(&p);
    kl_atomic_store_int(&mock_tls_split_after, (int)(0));
    kl_atomic_store_int(&mock_tls_split_record, (int)(0));
    ASSERT_EQ(opened, 1);                                      /* was 0: the handshake hung */
    (void)quarantine_check_and_release();
}

/* ── A Close that cannot be sent ─────────────────────────────────────── */
/* kl_ws_client_close fails the connection when its Close frame cannot be sent. It reported that by
 * calling on_error from inside the public call: an on_error that frees the connection (the natural
 * pattern) freed it under the caller, and a caller doing close() then free() freed it twice. No
 * callback runs inside close: the error arrives from the loop, and a free before then cancels it.
 * The mock TLS fails every write once the connection is open (a broken link). */
static void open_over_mock_tls(Peer *p, Cli *c, KlEventCtx *ev) {
    char url[64];
    snprintf(url, sizeof url, "wss://127.0.0.1:%d/", p->port);
    KlWsClientCallbacks cbs = { .on_open = c_open, .on_message = c_msg,
                                .on_close = c_close, .on_error = c_err };
    KlTlsConfig tls = { .ctx = NULL, .factory = mock_tls_create };
    KlWsClientConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.tls = &tls;
    kl_internal_plat_thread_create(&p->tid, peer_thread, p);
    c->ws = kl_ws_client_connect(ev, &g_qa, &cfg, url, &cbs, c);
    uint64_t t0 = kl_monotonic_ms();
    while (kl_monotonic_ms() - t0 < 2000 && c->ws && !c->opened && !c->closed && !c->errors)
        (void)kl_event_ctx_run(ev, 16, 10);
}

UTEST(wsc_peer, close_then_free_with_an_unsendable_close_is_safe) {
    static Peer p; ASSERT_EQ(peer_listen(&p), 0);
    static Cli c; memset(&c, 0, sizeof c);
    c.free_in = 4;                                             /* on_error frees the connection */
    KlAllocator a = kl_allocator_default();
    KlEventCtx ev;
    ASSERT_EQ(kl_event_ctx_init(&ev, &a), 0);
    open_over_mock_tls(&p, &c, &ev);
    int opened = c.opened;

    kl_atomic_store_int(&mock_tls_write_fail, (int)(1));
    if (c.ws) kl_ws_client_close(c.ws, 1000, NULL, 0);
    int inside = c.errors;                                     /* on_error ran inside close */
    /* The caller frees right after close. Skipped only when on_error already freed it inside close
     * (the defect itself): a second free would then be a double free. */
    if (c.ws) { kl_ws_client_free(c.ws); c.ws = NULL; }
    for (int i = 0; i < 5; i++) (void)kl_event_ctx_run(&ev, 16, 1);
    int after_free = c.errors - inside;                        /* a report after the free */
    kl_atomic_store_int(&mock_tls_write_fail, (int)(0));
    kl_event_ctx_free(&ev);
    peer_finish(&p);
    int written = quarantine_check_and_release();

    ASSERT_EQ(opened, 1);
    ASSERT_EQ(inside, 0);                                      /* was 1: on_error freed it there */
    ASSERT_EQ(after_free, 0);                                  /* the free cancelled the report */
    ASSERT_EQ(written, 0);
}

UTEST(wsc_peer, unsendable_close_reports_the_error_from_the_loop) {
    static Peer p; ASSERT_EQ(peer_listen(&p), 0);
    static Cli c; memset(&c, 0, sizeof c);
    c.free_in = 4;
    KlAllocator a = kl_allocator_default();
    KlEventCtx ev;
    ASSERT_EQ(kl_event_ctx_init(&ev, &a), 0);
    open_over_mock_tls(&p, &c, &ev);
    int opened = c.opened;

    kl_atomic_store_int(&mock_tls_write_fail, (int)(1));
    if (c.ws) kl_ws_client_close(c.ws, 1000, NULL, 0);
    int inside = c.errors;
    for (int i = 0; i < 50 && c.ws && !c.errors; i++) (void)kl_event_ctx_run(&ev, 16, 10);
    int errors = c.errors;
    int freed = c.ws == NULL;                                  /* on_error freed it, from the loop */
    if (c.ws) { kl_ws_client_free(c.ws); c.ws = NULL; }
    kl_atomic_store_int(&mock_tls_write_fail, (int)(0));
    kl_event_ctx_free(&ev);
    peer_finish(&p);
    int written = quarantine_check_and_release();

    ASSERT_EQ(opened, 1);
    ASSERT_EQ(inside, 0);                                      /* was 1 */
    ASSERT_EQ(errors, 1);
    ASSERT_EQ(freed, 1);
    ASSERT_EQ(written, 0);
}

/* ── Message-assembly buffer growth (wsc_msg_append) ────────────────────────── */
/* The reassembly buffer starts at 1024 and doubles (or jumps straight to the need). The cases
 * below drive every growth transition reachable through the public API: the initial allocation,
 * the 1024 → 2048 doubling, an extended-length frame that jumps straight to its need, the
 * configured message limit (exactly at, and one past), and an allocation failure at growth time.
 * The state where the doubling itself would wrap (msg_cap > SIZE_MAX/2) needs a prior successful
 * allocation of more than 8 EiB and is unreachable here; see the checked growth in
 * websocket_client.c. */

/* `parts` payloads of `part_len` bytes: fragment 0 opens a BINARY message, the rest continue, the
 * last carries FIN. Payload byte i is 'a' + (i % 26) across the whole message. */
static size_t fragments(unsigned char *o, int parts, size_t part_len) {
    static char pl[125];
    size_t n = 0;
    for (int i = 0; i < parts; i++) {
        for (size_t k = 0; k < part_len; k++)
            pl[k] = (char)('a' + ((i * part_len + k) % 26));
        int fin = (i == parts - 1);
        int op = (i == 0) ? KL_WS_OP_BINARY : KL_WS_OP_CONTINUATION;
        n += (size_t)frag(o + n, fin, op, pl, part_len);
    }
    return n;
}

UTEST(wsc_peer, fragmented_message_grows_across_the_initial_capacity) {
    static Peer p; ASSERT_EQ(peer_listen(&p), 0);
    static unsigned char f[2048];
    size_t n = fragments(f, 12, 100);                        /* 1200 bytes: 1024 → 2048 */
    n += (size_t)frame(f + n, KL_WS_OP_CLOSE, "\x03\xE8", 2);
    p.after = f; p.after_len = n;
    Cli c; memset(&c, 0, sizeof c);
    KlWsClientConfig cfg; memset(&cfg, 0, sizeof cfg);
    cfg.max_frame_size = 8192;
    run_case_cfg(&p, &c, &cfg);
    ASSERT_EQ(c.errors, 0);
    ASSERT_EQ(c.messages, 1);
    ASSERT_EQ(c.last_len, 1200);
    ASSERT_EQ(c.last_bin, 1);
    for (size_t k = 0; k < c.last_len; k++)
        ASSERT_EQ(c.last[k], (char)('a' + (k % 26)));        /* assembled in order, no gaps */
    ASSERT_EQ(quarantine_check_and_release(), 0);
}

UTEST(wsc_peer, single_extended_length_frame_grows_straight_to_its_need) {
    static Peer p; ASSERT_EQ(peer_listen(&p), 0);
    static unsigned char f[4096];
    static char pl[1500];
    for (size_t k = 0; k < sizeof pl; k++) pl[k] = (char)('A' + (k % 26));
    size_t n = frame16(f, KL_WS_OP_BINARY, pl, sizeof pl);   /* first growth: 1024 → 1500 */
    n += (size_t)frame(f + n, KL_WS_OP_CLOSE, "\x03\xE8", 2);
    p.after = f; p.after_len = n;
    Cli c; memset(&c, 0, sizeof c);
    KlWsClientConfig cfg; memset(&cfg, 0, sizeof cfg);
    cfg.max_frame_size = 4096;
    run_case_cfg(&p, &c, &cfg);
    ASSERT_EQ(c.errors, 0);
    ASSERT_EQ(c.messages, 1);
    ASSERT_EQ(c.last_len, 1500);
    ASSERT_EQ(memcmp(c.last, pl, sizeof pl), 0);
    ASSERT_EQ(quarantine_check_and_release(), 0);
}

UTEST(wsc_peer, frame_larger_than_double_the_initial_capacity_grows_to_its_need) {
    static Peer p; ASSERT_EQ(peer_listen(&p), 0);
    static unsigned char f[4096];
    static char pl[3000];
    for (size_t k = 0; k < sizeof pl; k++) pl[k] = (char)('0' + (k % 10));
    /* needed (3000) > 2 * msg_cap (1024): doubling alone cannot satisfy the need; growth must
     * jump straight to it (the `new_cap < needed` clamp), not allocate an undersized buffer. */
    size_t n = frame16(f, KL_WS_OP_BINARY, pl, sizeof pl);
    n += (size_t)frame(f + n, KL_WS_OP_CLOSE, "\x03\xE8", 2);
    p.after = f; p.after_len = n;
    Cli c; memset(&c, 0, sizeof c);
    KlWsClientConfig cfg; memset(&cfg, 0, sizeof cfg);
    cfg.max_frame_size = 4096;
    run_case_cfg(&p, &c, &cfg);
    ASSERT_EQ(c.errors, 0);
    ASSERT_EQ(c.messages, 1);
    ASSERT_EQ(c.last_len, 3000);
    ASSERT_EQ(memcmp(c.last, pl, sizeof c.last), 0);       /* the captured prefix */
    ASSERT_EQ(quarantine_check_and_release(), 0);
}

UTEST(wsc_peer, message_exactly_at_the_configured_limit_is_delivered) {
    static Peer p; ASSERT_EQ(peer_listen(&p), 0);
    static unsigned char f[2048];
    size_t n = fragments(f, 11, 100);                        /* 1100 == max_frame_size */
    n += (size_t)frame(f + n, KL_WS_OP_CLOSE, "\x03\xE8", 2);
    p.after = f; p.after_len = n;
    Cli c; memset(&c, 0, sizeof c);
    KlWsClientConfig cfg; memset(&cfg, 0, sizeof cfg);
    cfg.max_frame_size = 1100;
    run_case_cfg(&p, &c, &cfg);
    ASSERT_EQ(c.errors, 0);
    ASSERT_EQ(c.messages, 1);
    ASSERT_EQ(c.last_len, 1100);
    ASSERT_EQ(quarantine_check_and_release(), 0);
}

UTEST(wsc_peer, message_one_fragment_past_the_configured_limit_fails) {
    static Peer p; ASSERT_EQ(peer_listen(&p), 0);
    static unsigned char f[2048];
    size_t n = fragments(f, 12, 100);                        /* 1200 > max_frame_size */
    p.after = f; p.after_len = n;
    Cli c; memset(&c, 0, sizeof c);
    KlWsClientConfig cfg; memset(&cfg, 0, sizeof cfg);
    cfg.max_frame_size = 1100;
    run_case_cfg(&p, &c, &cfg);
    ASSERT_EQ(c.messages, 0);
    ASSERT_EQ(c.errors, 1);                                  /* "message too large" */
    ASSERT_EQ(quarantine_check_and_release(), 0);
}

UTEST(wsc_peer, frame_declared_past_the_limit_is_rejected_before_assembly) {
    static Peer p; ASSERT_EQ(peer_listen(&p), 0);
    static unsigned char f[64];
    static const char pl[8] = {0};
    /* The header declares 2000 bytes; the frame-size check fires before any payload is appended. */
    size_t n = frame16(f, KL_WS_OP_BINARY, pl, sizeof pl);   /* header lies: says 2000 */
    f[2] = (unsigned char)(2000 >> 8);
    f[3] = (unsigned char)2000;
    p.after = f; p.after_len = n;
    Cli c; memset(&c, 0, sizeof c);
    KlWsClientConfig cfg; memset(&cfg, 0, sizeof cfg);
    cfg.max_frame_size = 1100;
    run_case_cfg(&p, &c, &cfg);
    ASSERT_EQ(c.messages, 0);
    ASSERT_EQ(c.errors, 1);                                  /* "frame too large" */
    ASSERT_EQ(quarantine_check_and_release(), 0);
}

UTEST(wsc_peer, growth_allocation_failure_fails_the_connection_and_keeps_ownership) {
    static Peer p; ASSERT_EQ(peer_listen(&p), 0);
    /* Message 1 fits the initial 1024 buffer. Message 2 forces the 1024 → 2048 doubling; the
     * gate fails exactly that malloc. A failed growth must leave the live buffer alone (the old
     * block is still owned, freed once at teardown) and report the error. */
    static unsigned char f[2048];
    size_t n = fragments(f, 3, 100);                         /* 300 bytes: delivered */
    n += (size_t)fragments(f + n, 12, 100);                  /* 1200 bytes: growth fails */
    p.after = f; p.after_len = n;
    Cli c; memset(&c, 0, sizeof c);
    KlWsClientConfig cfg; memset(&cfg, 0, sizeof cfg);
    cfg.max_frame_size = 8192;
    g_fail_size = 2048;
    run_case_cfg(&p, &c, &cfg);
    g_fail_size = 0;
    ASSERT_EQ(c.messages, 1);                                /* the first message was delivered */
    ASSERT_EQ(c.errors, 1);                                  /* the second failed, no retry loop */
    ASSERT_EQ(quarantine_check_and_release(), 0);            /* no use-after-free on teardown */
}

UTEST_MAIN();
