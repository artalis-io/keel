/*
 * test_request_timeout.c: a request answered 408 before it ended is retired by the nghttp2 adapter.
 *
 * KEEL answers a request that has not ended within body_timeout_ms with a 408 on its stream and
 * forgets the stream (http2_server.c). The session must then finish the stream for good: the client
 * is told to stop (RST_STREAM NO_ERROR once the 408's END_STREAM is out, RFC 9113 8.1), the stream
 * is closed in nghttp2 and reported closed exactly once, DATA the client still had in flight reaches
 * no callback, and the connection's flow-control window is still replenished for those bytes, so
 * the other streams are not starved. Three orders are checked:
 *   1. 408 out, then more DATA on the stream (written as raw frames: the client's own session no
 *      longer sends on a stream it was told to reset), then a new request;
 *   2. 408 out, then the client's END_STREAM (it had sent it before hearing of the 408);
 *   3. the client's END_STREAM arrives after the 408 was submitted but before it went out.
 * And two on what the session reports to KEEL's timeouts. 4: the stream_activity count: credit a
 * connection-level WINDOW_UPDATE gives back for DATA the session sent (a stream-level one returns
 * the same bytes again and is not counted) counts once a meaningful share of what is
 * owed came back (half of it, 16 KiB, or the rest), so a client returning it a byte at a time buys
 * nothing, while a real client's updates count; credit beyond the DATA sent, and a PING, never do.
 * 5: receiving_headers: a request block refused for too many fields (its stream reset) is no
 * longer reported as arriving once it is complete.
 * Exits non-zero on failure.
 */
#include "keel_http2_nghttp2.h"
#include <keel/allocator.h>
#include <nghttp2/nghttp2.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BUF_CAP (1024 * 1024)
static unsigned char g_c2s[BUF_CAP], g_s2c[BUF_CAP];
static size_t g_c2s_len, g_s2c_len;
static KlHttp2ServerSession *g_ss;

/* Server-side observations, per stream id (1, 3, 5). */
static int g_req[8], g_end[8], g_reset[8];
static size_t g_data[8];
/* Client-side observations. */
static int g_status[8], g_cli_closed[8], g_rst[8], g_goaway;
static uint32_t g_rst_code[8];
static size_t g_body_left[8];      /* bytes the client body provider still hands out */
static int g_body_eof[8];          /* the provider ends the body (END_STREAM) on its next call */
static long long g_conn_credit;    /* the client's connection send window as the server sees it */

static int ix(uint32_t sid) { return sid < 8 ? (int)sid : 0; }

static int srv_on_request(void *ud, uint32_t sid, const char *m, size_t ml, const char *p, size_t pl,
                          const char *a, size_t al, const char **hn, const char **hv,
                          const size_t *hnl, const size_t *hvl, int nh) {
    (void)ud; (void)m; (void)ml; (void)p; (void)pl; (void)a; (void)al;
    (void)hn; (void)hv; (void)hnl; (void)hvl; (void)nh;
    g_req[ix(sid)]++;
    return 0;
}
static int srv_on_data(void *ud, uint32_t sid, const char *d, size_t n) {
    (void)ud; (void)d;
    g_data[ix(sid)] += n;
    return 0;
}
static int srv_on_stream_end(void *ud, uint32_t sid) { (void)ud; g_end[ix(sid)]++; return 0; }
static void srv_on_stream_reset(void *ud, uint32_t sid, uint32_t ec) {
    (void)ud; (void)ec;
    g_reset[ix(sid)]++;
}
static kl_ssize_t srv_send(void *ud, const void *d, size_t n) {
    (void)ud;
    if (g_s2c_len + n > BUF_CAP) return -1;
    memcpy(g_s2c + g_s2c_len, d, n);
    g_s2c_len += n;
    return (kl_ssize_t)n;
}

static ssize_t cli_send(nghttp2_session *s, const uint8_t *d, size_t n, int flags, void *ud) {
    (void)s; (void)flags; (void)ud;
    if (g_c2s_len + n > BUF_CAP) return NGHTTP2_ERR_WOULDBLOCK;
    memcpy(g_c2s + g_c2s_len, d, n);
    g_c2s_len += n;
    return (ssize_t)n;
}
static ssize_t cli_body(nghttp2_session *s, int32_t sid, uint8_t *buf, size_t len, uint32_t *flags,
                        nghttp2_data_source *src, void *ud) {
    (void)s; (void)src; (void)ud;
    int i = ix((uint32_t)sid);
    if (g_body_left[i] == 0) {
        if (g_body_eof[i]) { *flags |= NGHTTP2_DATA_FLAG_EOF; return 0; }
        return NGHTTP2_ERR_DEFERRED;
    }
    size_t n = len < g_body_left[i] ? len : g_body_left[i];
    memset(buf, 'u', n);
    g_body_left[i] -= n;
    if (g_body_left[i] == 0 && g_body_eof[i]) *flags |= NGHTTP2_DATA_FLAG_EOF;
    return (ssize_t)n;
}
static int cli_on_header(nghttp2_session *s, const nghttp2_frame *f, const uint8_t *name, size_t nl,
                         const uint8_t *value, size_t vl, uint8_t flags, void *ud) {
    (void)s; (void)flags; (void)ud;
    if (nl == 7 && memcmp(name, ":status", 7) == 0 && vl == 3)
        g_status[ix((uint32_t)f->hd.stream_id)] =
            (value[0] - '0') * 100 + (value[1] - '0') * 10 + (value[2] - '0');
    return 0;
}
static int cli_on_frame_recv(nghttp2_session *s, const nghttp2_frame *f, void *ud) {
    (void)s; (void)ud;
    int i = ix((uint32_t)f->hd.stream_id);
    if (f->hd.type == NGHTTP2_RST_STREAM) { g_rst[i]++; g_rst_code[i] = f->rst_stream.error_code; }
    if (f->hd.type == NGHTTP2_GOAWAY) g_goaway = 1;
    if (f->hd.type == NGHTTP2_WINDOW_UPDATE && f->hd.stream_id == 0)
        g_conn_credit += f->window_update.window_size_increment;
    return 0;
}
static int cli_on_frame_send(nghttp2_session *s, const nghttp2_frame *f, void *ud) {
    (void)s; (void)ud;
    if (f->hd.type == NGHTTP2_DATA) g_conn_credit -= (long long)f->hd.length;
    return 0;
}
static int cli_on_close(nghttp2_session *s, int32_t sid, uint32_t ec, void *ud) {
    (void)s; (void)ec; (void)ud;
    g_cli_closed[ix((uint32_t)sid)]++;
    return 0;
}

static nghttp2_session *g_cs;

static void to_server(void) {
    (void)nghttp2_session_send(g_cs);
    if (g_c2s_len) {
        (void)g_ss->recv(g_ss, g_c2s, g_c2s_len);
        g_c2s_len = 0;
    }
}
static void to_client(void) {
    if (g_ss->want_write(g_ss)) (void)g_ss->flush(g_ss);
    if (g_s2c_len) {
        (void)nghttp2_session_mem_recv(g_cs, g_s2c, g_s2c_len);
        g_s2c_len = 0;
    }
}
static void exchange(int rounds) {
    for (int i = 0; i < rounds; i++) { to_server(); to_client(); }
}

static int fail(const char *m) { fprintf(stderr, "FAIL: %s\n", m); return 1; }

#define NV(n, v) { (uint8_t *)(n), (uint8_t *)(v), sizeof(n) - 1, sizeof(v) - 1, NGHTTP2_NV_FLAG_NONE }

static void pair_open(KlAllocator *alloc, KlHttp2ServerCallbacks *scb) {
    memset(g_req, 0, sizeof g_req); memset(g_end, 0, sizeof g_end);
    memset(g_reset, 0, sizeof g_reset); memset(g_data, 0, sizeof g_data);
    memset(g_status, 0, sizeof g_status); memset(g_cli_closed, 0, sizeof g_cli_closed);
    memset(g_rst, 0, sizeof g_rst); memset(g_body_left, 0, sizeof g_body_left);
    memset(g_body_eof, 0, sizeof g_body_eof);
    g_goaway = 0;
    g_conn_credit = 65535;
    g_c2s_len = g_s2c_len = 0;
    g_ss = kl_http2_nghttp2_server_session(alloc, scb, NULL);
    nghttp2_session_callbacks *cbs = NULL;
    nghttp2_session_callbacks_new(&cbs);
    nghttp2_session_callbacks_set_send_callback(cbs, cli_send);
    nghttp2_session_callbacks_set_on_header_callback(cbs, cli_on_header);
    nghttp2_session_callbacks_set_on_frame_recv_callback(cbs, cli_on_frame_recv);
    nghttp2_session_callbacks_set_on_frame_send_callback(cbs, cli_on_frame_send);
    nghttp2_session_callbacks_set_on_stream_close_callback(cbs, cli_on_close);
    nghttp2_session_client_new(&g_cs, cbs, NULL);
    nghttp2_session_callbacks_del(cbs);
    (void)nghttp2_submit_settings(g_cs, NGHTTP2_FLAG_NONE, NULL, 0);
}
static void pair_close(void) {
    nghttp2_session_del(g_cs);
    g_ss->destroy(g_ss);
}

static int32_t post(int with_body) {
    nghttp2_nv nva[] = { NV(":method", "POST"), NV(":path", "/up"), NV(":scheme", "http"),
                         NV(":authority", "x") };
    nghttp2_data_provider prd;
    memset(&prd, 0, sizeof prd);
    prd.read_callback = cli_body;
    return nghttp2_submit_request(g_cs, NULL, nva, 4, with_body ? &prd : NULL, NULL);
}

/* What KEEL does at the deadline: a 408 on the stream, which it then forgets. */
static int answer_408(uint32_t sid) {
    const char *hn[] = { "content-type" };
    const char *hv[] = { "text/plain" };
    return g_ss->submit_response(g_ss, sid, 408, hn, hv, 1, "Request Timeout", 15);
}

/* Raw DATA frames on a stream: what a client that has not yet heard of the reset still sends. */
static void raw_data(uint32_t sid, size_t total, int end_stream) {
    static unsigned char frame[9 + 16384];
    while (total > 0) {
        size_t n = total < 16384 ? total : 16384;
        frame[0] = (unsigned char)(n >> 16); frame[1] = (unsigned char)(n >> 8);
        frame[2] = (unsigned char)n; frame[3] = 0x0;
        frame[4] = (unsigned char)((end_stream && n == total) ? 0x1 : 0);
        frame[5] = (unsigned char)((sid >> 24) & 0x7f); frame[6] = (unsigned char)(sid >> 16);
        frame[7] = (unsigned char)(sid >> 8); frame[8] = (unsigned char)sid;
        memset(frame + 9, 'z', n);
        (void)g_ss->recv(g_ss, frame, 9 + n);
        g_conn_credit -= (long long)n;
        total -= n;
    }
}

/* A raw control frame from the client: WINDOW_UPDATE (connection level) or PING. */
static void raw_window_update_on(uint32_t sid, uint32_t inc) {
    unsigned char f[13] = { 0, 0, 4, 0x8, 0, (unsigned char)((sid >> 24) & 0x7f),
                            (unsigned char)(sid >> 16), (unsigned char)(sid >> 8), (unsigned char)sid,
                            (unsigned char)((inc >> 24) & 0x7f), (unsigned char)(inc >> 16),
                            (unsigned char)(inc >> 8), (unsigned char)inc };
    (void)g_ss->recv(g_ss, f, sizeof f);
}
static void raw_window_update(uint32_t inc) { raw_window_update_on(0, inc); }
static void raw_ping(void) {
    unsigned char f[17] = { 0, 0, 8, 0x6, 0, 0, 0, 0, 0, 'p', 'i', 'n', 'g', 'p', 'i', 'n', 'g' };
    (void)g_ss->recv(g_ss, f, sizeof f);
}

int main(void) {
    KlAllocator alloc = kl_allocator_default();
    KlHttp2ServerCallbacks scb = {
        .on_request = srv_on_request, .on_data = srv_on_data, .on_stream_end = srv_on_stream_end,
        .on_stream_reset = srv_on_stream_reset, .send = srv_send,
    };

    /* 1. 408 out, then more DATA on the stream, then a new request. */
    pair_open(&alloc, &scb);
    int32_t s1 = post(1);
    g_body_left[1] = 20000;
    exchange(8);
    if (g_req[1] != 1 || g_data[1] != 20000) return fail("1: the request did not arrive");
    if (answer_408(1) != 0) return fail("1: submit 408");
    to_client();
    size_t data_before = g_data[1];
    if (g_status[1] != 408) return fail("1: the client did not get the 408");
    if (g_rst[1] != 1 || g_rst_code[1] != NGHTTP2_NO_ERROR)
        return fail("1: no RST_STREAM(NO_ERROR) after the 408");
    if (g_reset[1] != 1) return fail("1: the server session did not close the stream (once)");
    long long before = g_conn_credit;
    size_t inject = before > 49152 ? 49152 : (size_t)(before > 0 ? before : 0);
    raw_data((uint32_t)s1, inject, 0);                 /* in flight when the reset went out */
    to_client();
    if (g_data[1] != data_before) return fail("1: DATA after the 408 reached a callback");
    if (g_reset[1] != 1) return fail("1: a second close was reported");
    if (g_end[1] != 0) return fail("1: the dead stream reported an end");
    if (g_goaway) return fail("1: the late DATA failed the connection");
    if (g_conn_credit < 32768) {
        fprintf(stderr, "FAIL: 1: the connection window was not replenished (credit %lld after "
                        "%zu bytes on the dead stream)\n", g_conn_credit, inject);
        return 1;
    }
    long long credit_after = g_conn_credit;
    int32_t s3 = post(1);                              /* the next request, with a body */
    g_body_left[ix((uint32_t)s3)] = 30000;
    g_body_eof[ix((uint32_t)s3)] = 1;
    exchange(8);
    int i3 = ix((uint32_t)s3);
    if (g_req[i3] != 1 || g_data[i3] != 30000 || g_end[i3] != 1)
        return fail("1: the next request did not get through");
    if (!g_ss->want_read(g_ss)) return fail("1: the session stopped reading");
    printf("case 1: 408 + RST_STREAM(NO_ERROR); %zu bytes after the reset reached no callback; "
           "connection window %lld after them (was %lld); a 30000-byte request after it went "
           "through; 1 close report\n", inject, credit_after, before);
    pair_close();

    /* 2. 408 out, then the client's END_STREAM (sent before it heard of the 408). */
    pair_open(&alloc, &scb);
    (void)post(1);
    g_body_left[1] = 1000;
    exchange(8);
    if (answer_408(1) != 0) return fail("2: submit 408");
    if (g_ss->want_write(g_ss)) (void)g_ss->flush(g_ss);   /* out, not yet read by the client */
    raw_data(1, 100, 1);
    to_client();
    if (g_status[1] != 408) return fail("2: the client did not get the 408");
    if (g_reset[1] != 1) return fail("2: the stream was not closed exactly once");
    if (g_end[1] != 0 || g_data[1] != 1000) return fail("2: the late END_STREAM reached a callback");
    if (g_goaway) return fail("2: the late END_STREAM failed the connection");
    printf("case 2: the client's END_STREAM after the 408 reached no callback; 1 close report\n");
    pair_close();

    /* 3. The client's END_STREAM arrives after the 408 was submitted, before it went out. */
    pair_open(&alloc, &scb);
    (void)post(1);
    g_body_left[1] = 1000;
    exchange(8);
    if (answer_408(1) != 0) return fail("3: submit 408");
    raw_data(1, 100, 1);                               /* before the server flushes */
    to_client();
    exchange(2);
    if (g_status[1] != 408) return fail("3: the client did not get the 408");
    if (g_reset[1] != 1) return fail("3: the stream was not closed exactly once");
    if (g_goaway) return fail("3: the connection failed");
    printf("case 3: END_STREAM before the 408 went out: closed once (end reported %d, KEEL "
           "ignores it for a stream it forgot), RST %d\n", g_end[1], g_rst[1]);
    pair_close();

    /* 4. Credit returned for DATA sent is activity; credit beyond it, and a PING, are not. */
    pair_open(&alloc, &scb);
    (void)post(0);
    exchange(4);
    /* 100000 bytes against the default 65535-byte windows: 65535 are sent and the stream stays
     * open, waiting for credit (so a stream-level update reaches the session). */
    static char body4[100000];
    memset(body4, 'r', sizeof body4);
    const char *hn4[] = { "content-type" };
    const char *hv4[] = { "text/plain" };
    if (g_req[1] != 1) return fail("4: the request did not arrive");
    if (g_ss->submit_response(g_ss, 1, 200, hn4, hv4, 1, body4, sizeof body4) != 0)
        return fail("4: submit");
    while (g_ss->want_write(g_ss)) (void)g_ss->flush(g_ss);   /* sent, not read by the client */
    g_s2c_len = 0;
    uint64_t a0 = g_ss->stream_activity(g_ss);
    raw_window_update_on(1, 40000);                  /* the stream's window: bytes the connection's
                                                        window returns too */
    uint64_t as = g_ss->stream_activity(g_ss);
    for (int i = 0; i < 100; i++) raw_window_update(1);   /* a drip: 100 bytes of 65535 */
    uint64_t a1 = g_ss->stream_activity(g_ss);
    raw_window_update(32667);                        /* half of it is back */
    uint64_t a2 = g_ss->stream_activity(g_ss);
    raw_window_update(10000);                        /* 10000 of the 32768 left: not yet */
    uint64_t a3 = g_ss->stream_activity(g_ss);
    raw_window_update(22768);                        /* the rest */
    uint64_t a4 = g_ss->stream_activity(g_ss);
    raw_window_update(1000);                         /* beyond what was sent */
    raw_ping();
    uint64_t a5 = g_ss->stream_activity(g_ss);
    if (as != a0) return fail("4: a stream-level WINDOW_UPDATE was counted");
    if (a1 != a0) return fail("4: a drip of 1-byte credits was activity");
    if (a2 == a1) return fail("4: half the credit back was not activity");
    if (a3 != a2) return fail("4: a small share of what was left was activity");
    if (a4 == a3) return fail("4: the rest of the credit was not activity");
    if (a5 != a4) return fail("4: credit beyond the DATA sent, or a PING, was activity");
    if (g_goaway) return fail("4: the connection failed");
    printf("case 4: of WINDOW_UPDATEs crediting the 65535 bytes sent, a stream-level one and a "
           "100-update drip moved the count 0 times, half and then the rest 2 times; credit beyond "
           "them and a PING 0\n");
    pair_close();

    /* 5. A request refused for too many fields is not reported as a header block arriving. */
    pair_open(&alloc, &scb);
    exchange(4);
    static char names5[80][16];
    nghttp2_nv nva5[84];
    nghttp2_nv base5[] = { NV(":method", "GET"), NV(":path", "/"), NV(":scheme", "http"),
                           NV(":authority", "x") };
    memcpy(nva5, base5, sizeof base5);
    for (unsigned i = 0; i < 80; i++) {
        snprintf(names5[i], sizeof names5[i], "x-h%u", i);
        nva5[4 + i] = (nghttp2_nv){ (uint8_t *)names5[i], (uint8_t *)"v", strlen(names5[i]), 1,
                                    NGHTTP2_NV_FLAG_NO_INDEX };
    }
    int32_t s5 = nghttp2_submit_request(g_cs, NULL, nva5, 84, NULL, NULL);
    exchange(4);
    int i5 = ix((uint32_t)s5);
    if (g_req[i5] != 0) return fail("5: the over-limit request was delivered");
    if (g_rst[i5] != 1) return fail("5: the over-limit request was not reset");
    if (g_ss->receiving_headers(g_ss) != 0)
        return fail("5: a refused, complete header block is still reported as arriving");
    printf("case 5: an 84-field request was reset and its block is not reported as arriving\n");
    pair_close();

    printf("nghttp2 408 retires its stream OK\n");
    return 0;
}
