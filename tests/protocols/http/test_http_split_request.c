/*
 * test_http_split_request.c: an HTTP/1 request whose request line and headers arrive in more than
 * one read is parsed exactly as if it had arrived in one.
 *
 * The request parser is stateful: it keeps its place between calls. The server must therefore feed
 * it only the bytes it has not seen yet. Re-feeding the accumulated buffer from byte 0 made every
 * split request fail (a parse error, a phantom header set, or an out-of-bounds path length), on both
 * event models, while loopback tests that send a request in one write never noticed.
 *
 * Each case drives a real KlHttpServer over loopback and writes the request in pieces with a pause
 * between them, so each piece is a separate read. The handler echoes what it parsed (path, query,
 * one header's value, header count), so a request that parses "successfully" but differently fails
 * too. Cases cover every single split point, a byte-at-a-time client, a header block larger than the
 * base read buffer (the buffer-growth path), and a split request on a kept-alive connection. The
 * suite runs on whichever engine the build selects, readiness or completion.
 */
#include "utest.h"
#include <keel/keel.h>
#include "net_compat.h"
#if !defined(_WIN32)
#include <netinet/tcp.h>       /* TCP_NODELAY */
#endif
#include "platform_thread.h"   /* Keel PAL threads: portable to MSVC */
#include <signal.h>
#include <stdint.h>             /* SIZE_MAX */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── Server under test ──────────────────────────────────────────────────────────────────────── */

/* Echo what the parser produced: "path|query|x-probe value length:first 8 bytes|header count". */
static void handle_echo(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    char body[256];
    size_t plen = 0;
    const char *probe = kl_http_request_header_len(req, "X-Probe", &plen);
    int n = snprintf(body, sizeof body, "%.*s|%.*s|%zu:%.*s|%d",
                     (int)req->path_len, req->path ? req->path : "",
                     (int)req->query_len, req->query ? req->query : "",
                     probe ? plen : 0, probe ? (int)(plen < 8 ? plen : 8) : 0, probe ? probe : "",
                     req->num_headers);
    kl_http_response_status(res, 200);
    kl_http_response_body_copy(res, body, (size_t)n);
}

/* Request-framing cases: how often each of these ran. Written on the server thread, read only after
 * srv_stop has joined it. */
static int g_post_runs;
static int g_second_runs;

static void handle_post(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    g_post_runs++;
    kl_http_response_status(res, 200);
    kl_http_response_body_copy(res, "post", 4);
}

static void handle_second(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    g_second_runs++;
    kl_http_response_status(res, 200);
    kl_http_response_body_copy(res, "second", 6);
}

static void server_thread_fn(void *arg) { kl_http_server_run((KlHttpServer *)arg); }

typedef struct { KlHttpServer srv; KlPlatThread t; int port; } Srv;

/* Each test's Srv is static: a failed ASSERT returns from the test without srv_stop, and a server
 * thread still running on a stack frame the next test reuses crashes the process, turning a clean
 * failure report into a segfault. */
static int srv_start_alloc(Srv *s, size_t max_header_size, KlAllocator *alloc) {
    KlHttpServerConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.port = 0;
    cfg.bind_addr = "127.0.0.1";
    cfg.max_header_size = max_header_size;
    cfg.alloc = alloc;
    if (kl_http_server_init(&s->srv, &cfg) != 0) return -1;
    kl_http_server_route(&s->srv, "GET", "/echo", handle_echo, NULL, NULL);
    kl_http_server_route(&s->srv, "POST", "/te", handle_post, NULL, NULL);
    kl_http_server_route(&s->srv, "GET", "/second", handle_second, NULL, NULL);
    if (kl_internal_plat_thread_create(&s->t, server_thread_fn, &s->srv) != 0) return -1;
    for (int i = 0; i < 300 && kl_http_server_bound_port(&s->srv) == 0; i++) kl_test_sleep_ms(10);
    s->port = kl_http_server_bound_port(&s->srv);
    return s->port > 0 ? 0 : -1;
}

static int srv_start(Srv *s, size_t max_header_size) { return srv_start_alloc(s, max_header_size, NULL); }

static void srv_stop(Srv *s) {
    kl_http_server_stop(&s->srv);
    kl_internal_plat_thread_join(&s->t);
    kl_http_server_free(&s->srv);
}

/* ── Client helpers ─────────────────────────────────────────────────────────────────────────── */

static KlSocketHandle connect_to(int port) {
    KlSocketHandle fd = (KlSocketHandle)socket(AF_INET, SOCK_STREAM, 0);
    if (!kl_handle_valid(fd)) return KL_INVALID_SOCKET;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) < 0) { kl_test_closesock(fd); return KL_INVALID_SOCKET; }
    int one = 1;   /* each piece leaves as its own segment */
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
    kl_test_set_rcvtimeo(fd, 3000);
    return fd;
}

/* The socket calls below go through kl_test_sockwrite / kl_test_sockread, which retry EINTR. This
 * thread creates and frees each io_uring server, which ties it to that server's ring, and the
 * kernel's teardown of the ring later interrupts this thread with task_work: a blocking read on a
 * socket with SO_RCVTIMEO then returns EINTR instead of restarting, which a plain recv() misread as
 * the server closing the next test's connection. */
static int send_all(KlSocketHandle fd, const char *p, size_t n) {
    while (n > 0) {
        int k = (int)kl_test_sockwrite(fd, p, n);
        if (k <= 0) return -1;
        p += k; n -= (size_t)k;
    }
    return 0;
}

/* Read one response: the headers, then Content-Length body bytes. Returns the body length (into
 * `body`, NUL-terminated) with *status set, or -1 if the server closed or stalled first. */
static int read_response(KlSocketHandle fd, int *status, char *body, size_t body_cap) {
    static char buf[16384];
    size_t len = 0;
    char *eoh = NULL;
    while (!eoh) {
        if (len + 1 >= sizeof buf) return -1;
        int k = (int)kl_test_sockread(fd, buf + len, sizeof buf - 1 - len);
        if (k <= 0) return -1;
        len += (size_t)k;
        buf[len] = '\0';
        eoh = strstr(buf, "\r\n\r\n");
    }
    if (sscanf(buf, "HTTP/1.1 %d", status) != 1) return -1;
    const char *cl = strstr(buf, "Content-Length:");
    if (!cl) cl = strstr(buf, "content-length:");
    size_t want = cl ? (size_t)strtoul(cl + 15, NULL, 10) : 0;
    size_t have = len - (size_t)(eoh + 4 - buf);
    if (want >= body_cap) return -1;
    memcpy(body, eoh + 4, have < want ? have : want);
    while (have < want) {
        int k = (int)kl_test_sockread(fd, body + have, want - have);
        if (k <= 0) return -1;
        have += (size_t)k;
    }
    body[want] = '\0';
    return (int)want;
}

/* Send `req` in pieces cut at the given offsets (ascending, within the request), pausing between
 * pieces so each is a separate read, then read one response. */
static int send_in_pieces(KlSocketHandle fd, const char *req, size_t n, const size_t *cuts, int ncuts,
                          unsigned pause_ms) {
    size_t at = 0;
    for (int i = 0; i <= ncuts; i++) {
        size_t end = i < ncuts ? cuts[i] : n;
        if (end > at && send_all(fd, req + at, end - at) != 0) return -1;
        at = end;
        if (i < ncuts) kl_test_sleep_ms(pause_ms);
    }
    return 0;
}

static const char REQ[] =
    "GET /echo?k=v HTTP/1.1\r\n"
    "Host: localhost\r\n"
    "X-Probe: abcdefgh\r\n"
    "User-Agent: keel-split-test\r\n"
    "Connection: close\r\n"
    "\r\n";
static const char EXPECT[] = "/echo|k=v|8:abcdefgh|4";

/* ── Cases ──────────────────────────────────────────────────────────────────────────────────── */

UTEST(http_split_request, one_write_baseline) {
    static Srv s; ASSERT_EQ(srv_start(&s, 0), 0);
    KlSocketHandle fd = connect_to(s.port);
    ASSERT_TRUE(kl_handle_valid(fd));
    ASSERT_EQ(send_all(fd, REQ, sizeof REQ - 1), 0);
    int status = 0; char body[512];
    ASSERT_GE(read_response(fd, &status, body, sizeof body), 0);
    ASSERT_EQ(status, 200);
    ASSERT_STREQ(body, EXPECT);
    kl_test_closesock(fd);
    srv_stop(&s);
}

UTEST(http_split_request, every_single_split_point) {
    static Srv s; ASSERT_EQ(srv_start(&s, 0), 0);
    const size_t n = sizeof REQ - 1;
    int wrong = 0;
    for (size_t cut = 1; cut < n; cut++) {
        KlSocketHandle fd = connect_to(s.port);
        ASSERT_TRUE(kl_handle_valid(fd));
        ASSERT_EQ(send_in_pieces(fd, REQ, n, &cut, 1, 15), 0);
        int status = 0; char body[512];
        int r = read_response(fd, &status, body, sizeof body);
        if (r < 0 || status != 200 || strcmp(body, EXPECT) != 0) {
            wrong++;
            fprintf(stderr, "  split at %zu: %s\n", cut, r < 0 ? "no response" : body);
        }
        kl_test_closesock(fd);
    }
    ASSERT_EQ(wrong, 0);
    srv_stop(&s);
}

UTEST(http_split_request, byte_at_a_time) {
    static Srv s; ASSERT_EQ(srv_start(&s, 0), 0);
    const size_t n = sizeof REQ - 1;
    size_t cuts[sizeof REQ];
    for (size_t i = 0; i + 1 < n; i++) cuts[i] = i + 1;
    KlSocketHandle fd = connect_to(s.port);
    ASSERT_TRUE(kl_handle_valid(fd));
    ASSERT_EQ(send_in_pieces(fd, REQ, n, cuts, (int)(n - 1), 3), 0);
    int status = 0; char body[512];
    ASSERT_GE(read_response(fd, &status, body, sizeof body), 0);
    ASSERT_EQ(status, 200);
    ASSERT_STREQ(body, EXPECT);
    kl_test_closesock(fd);
    srv_stop(&s);
}

/* A header block larger than the 8 KiB base read buffer, split so that the parser has already seen
 * part of it when the buffer grows (and may move): the growth path must restart the parse on the
 * moved buffer rather than keep pointers into the old one. */
UTEST(http_split_request, header_block_larger_than_the_read_buffer) {
    static Srv s; ASSERT_EQ(srv_start(&s, 64 * 1024), 0);
    static char req[24 * 1024];
    static char big[20000];
    memset(big, 'q', sizeof big - 1);
    big[sizeof big - 1] = '\0';
    int n = snprintf(req, sizeof req,
                     "GET /echo?k=v HTTP/1.1\r\nHost: localhost\r\nX-Probe: %s\r\n"
                     "User-Agent: keel-split-test\r\nConnection: close\r\n\r\n", big);
    ASSERT_GT(n, 8192);
    const size_t cutsets[][3] = { { 100, 9000, 17000 }, { 4000, 8192, 12000 }, { 8190, 8193, 16384 } };
    for (size_t k = 0; k < sizeof cutsets / sizeof cutsets[0]; k++) {
        KlSocketHandle fd = connect_to(s.port);
        ASSERT_TRUE(kl_handle_valid(fd));
        ASSERT_EQ(send_in_pieces(fd, req, (size_t)n, cutsets[k], 3, 20), 0);
        int status = 0; char body[512];
        ASSERT_GE(read_response(fd, &status, body, sizeof body), 0);
        ASSERT_EQ(status, 200);
        char want[64];
        snprintf(want, sizeof want, "/echo|k=v|%zu:qqqqqqqq|4", sizeof big - 1);
        ASSERT_STREQ(body, want);
        kl_test_closesock(fd);
    }
    srv_stop(&s);
}

/* A moving allocator for the server: every realloc moves to a new block and releases the old one,
 * which is kept (not returned to the C library) and filled with 0xDD until the server is freed. A
 * parse that kept a pointer into the read buffer across its growth then reads poison instead of the
 * stale bytes a real realloc often leaves behind, so the growth path is exercised whether or not the
 * C library would have grown the buffer in place. The server calls it from one thread at a time
 * (init and free on this thread, everything else on the server thread). */
#define MV_HDR 64   /* keeps the payload at the inner allocator's alignment */
typedef struct MvBlk { struct MvBlk *next; size_t size; int freed; } MvBlk;
typedef struct { KlAllocator inner; MvBlk *blocks; long moves; long size_errors; } MvAlloc;

static void *mv_malloc(void *ctx, size_t n) {
    MvAlloc *m = ctx;
    if (n > SIZE_MAX - MV_HDR) return NULL;
    char *raw = kl_malloc(&m->inner, MV_HDR + n);
    if (!raw) return NULL;
    MvBlk *b = (MvBlk *)(void *)raw;
    b->size = n; b->freed = 0; b->next = m->blocks; m->blocks = b;
    return raw + MV_HDR;
}
static void mv_free(void *ctx, void *p, size_t n) {
    MvAlloc *m = ctx;
    MvBlk *b = (MvBlk *)(void *)((char *)p - MV_HDR);
    if (b->size != n || b->freed) m->size_errors++;
    memset(p, 0xDD, b->size);
    b->freed = 1;
}
static void *mv_realloc(void *ctx, void *p, size_t o, size_t n) {
    MvAlloc *m = ctx;
    void *q = mv_malloc(ctx, n);
    if (!q) return NULL;
    if (p) {
        MvBlk *b = (MvBlk *)(void *)((char *)p - MV_HDR);
        if (b->size != o) m->size_errors++;
        memcpy(q, p, b->size < n ? b->size : n);
        mv_free(ctx, p, b->size);
        m->moves++;
    }
    return q;
}
/* Released blocks whose poison was overwritten; *live = blocks never released. */
static int mv_damaged(const MvAlloc *m, int *live) {
    int d = 0; *live = 0;
    for (const MvBlk *b = m->blocks; b; b = b->next) {
        if (!b->freed) { (*live)++; continue; }
        const unsigned char *u = (const unsigned char *)b + MV_HDR;
        for (size_t k = 0; k < b->size; k++) if (u[k] != 0xDD) { d++; break; }
    }
    return d;
}
static void mv_release(MvAlloc *m) {
    while (m->blocks) {
        MvBlk *b = m->blocks;
        m->blocks = b->next;
        kl_free(&m->inner, b, MV_HDR + b->size);
    }
}

/* The same split header block as above, on a server whose allocator moves the read buffer at
 * every growth: the parse restarted on the moved buffer must see the bytes received before it. */
UTEST(http_split_request, header_block_growth_when_every_growth_moves_the_buffer) {
    static char req[24 * 1024];
    static char big[20000];
    for (size_t i = 0; i + 1 < sizeof big; i++) big[i] = (char)('a' + (char)(i % 26));
    big[sizeof big - 1] = '\0';
    int n = snprintf(req, sizeof req,
                     "GET /echo?k=v HTTP/1.1\r\nHost: localhost\r\nX-Probe: %s\r\n"
                     "User-Agent: keel-split-test\r\nConnection: close\r\n\r\n", big);
    ASSERT_GT(n, 8192);
    char want[64];
    snprintf(want, sizeof want, "/echo|k=v|%zu:abcdefgh|4", sizeof big - 1);
    const size_t cutsets[][3] = { { 100, 9000, 17000 }, { 4000, 8192, 12000 }, { 8190, 8193, 16384 } };
    for (size_t k = 0; k < sizeof cutsets / sizeof cutsets[0]; k++) {
        /* A fresh server per cut set: a closed connection's slot may keep its grown buffer, and
         * every request here must grow from the base size. */
        static MvAlloc mv;
        memset(&mv, 0, sizeof mv);
        mv.inner = kl_allocator_default();
        static KlAllocator a;
        a.malloc = mv_malloc; a.realloc = mv_realloc; a.free = mv_free; a.ctx = &mv;
        static Srv s; ASSERT_EQ(srv_start_alloc(&s, 64 * 1024, &a), 0);
        KlSocketHandle fd = connect_to(s.port);
        ASSERT_TRUE(kl_handle_valid(fd));
        ASSERT_EQ(send_in_pieces(fd, req, (size_t)n, cutsets[k], 3, 20), 0);
        int status = 0; char body[512];
        int r = read_response(fd, &status, body, sizeof body);
        kl_test_closesock(fd);
        srv_stop(&s);
        if (r < 0 || status != 200 || strcmp(body, want) != 0)
            fprintf(stderr, "  cutset %zu: %s\n", k, r < 0 ? "no response" : body);
        EXPECT_GE(r, 0);
        EXPECT_EQ(status, 200);
        EXPECT_STREQ(body, want);
        EXPECT_GE(mv.moves, 2);                   /* 8 KiB -> 16 KiB -> 32 KiB, each a move */
        int live = 0;
        EXPECT_EQ(mv_damaged(&mv, &live), 0);     /* nothing written into a released block */
        EXPECT_EQ(live, 0);                       /* the server released every block */
        EXPECT_EQ(mv.size_errors, 0);
        mv_release(&mv);
    }
}

/* The second request on a kept-alive connection, split: the per-request parse state must start
 * fresh after the first response. */
UTEST(http_split_request, split_request_after_keep_alive) {
    static Srv s; ASSERT_EQ(srv_start(&s, 0), 0);
    static const char KA[] =
        "GET /echo?k=v HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "X-Probe: abcdefgh\r\n"
        "User-Agent: keel-split-test\r\n"
        "Connection: keep-alive\r\n"
        "\r\n";
    const size_t n = sizeof KA - 1;
    KlSocketHandle fd = connect_to(s.port);
    ASSERT_TRUE(kl_handle_valid(fd));
    int status = 0; char body[512];
    size_t cut1 = 7;
    ASSERT_EQ(send_in_pieces(fd, KA, n, &cut1, 1, 15), 0);
    ASSERT_GE(read_response(fd, &status, body, sizeof body), 0);
    ASSERT_EQ(status, 200);
    ASSERT_STREQ(body, EXPECT);
    size_t cut2[2] = { 30, 60 };
    ASSERT_EQ(send_in_pieces(fd, KA, n, cut2, 2, 15), 0);
    ASSERT_GE(read_response(fd, &status, body, sizeof body), 0);
    ASSERT_EQ(status, 200);
    ASSERT_STREQ(body, EXPECT);
    kl_test_closesock(fd);
    srv_stop(&s);
}

/* A max_header_size below the 8 KiB base read buffer is honoured: an incomplete header block that
 * reaches it gets a 431 (it used to be enforced only once the buffer filled, so at 8 KiB), while a
 * head within it is served. */
UTEST(http_split_request, max_header_size_below_the_read_buffer) {
    static Srv s; ASSERT_EQ(srv_start(&s, 1024), 0);
    int status = 0; char body[512];

    KlSocketHandle fd = connect_to(s.port);
    ASSERT_TRUE(kl_handle_valid(fd));
    ASSERT_EQ(send_all(fd, REQ, sizeof REQ - 1), 0);          /* well under 1 KiB */
    ASSERT_GE(read_response(fd, &status, body, sizeof body), 0);
    ASSERT_EQ(status, 200);
    kl_test_closesock(fd);

    static char big[3000];
    int n = snprintf(big, sizeof big, "GET /echo HTTP/1.1\r\nHost: localhost\r\nX-Big: ");
    memset(big + n, 'q', sizeof big - (size_t)n);              /* never terminated */
    fd = connect_to(s.port);
    ASSERT_TRUE(kl_handle_valid(fd));
    size_t cuts[2] = { 600, 1500 };
    ASSERT_EQ(send_in_pieces(fd, big, 2000, cuts, 2, 20), 0);  /* 2000 bytes, past the limit */
    ASSERT_GE(read_response(fd, &status, body, sizeof body), 0);
    ASSERT_EQ(status, 431);
    kl_test_closesock(fd);
    srv_stop(&s);
}

/* A head rejected (431) while its sender is still sending: the server must not close with that input
 * in flight. Closing with unread or late input makes TCP send RST, and on Windows an RST discards the
 * 431 the client has not read yet. A head has no framing to finish, so the rejection drains on its
 * bounds (and the client's EOF) like any other early rejection. Default limit: the 8 KiB buffer-full
 * path. */
UTEST(http_split_request, head_rejected_while_the_client_still_sends_gets_its_431) {
    static Srv s; ASSERT_EQ(srv_start(&s, 0), 0);
    static char big[12000];
    int n = snprintf(big, sizeof big, "GET /echo HTTP/1.1\r\nHost: localhost\r\nX-Big: ");
    memset(big + n, 'q', sizeof big - (size_t)n);              /* never terminated */
    KlSocketHandle fd = connect_to(s.port);
    ASSERT_TRUE(kl_handle_valid(fd));
    size_t cuts[2] = { 9000, 10500 };                          /* past 8 KiB, then more, then more */
    ASSERT_EQ(send_in_pieces(fd, big, sizeof big, cuts, 2, 20), 0);
    int status = 0; char body[512];
    ASSERT_GE(read_response(fd, &status, body, sizeof body), 0);
    ASSERT_EQ(status, 431);
    kl_test_closesock(fd);
    srv_stop(&s);
}

/* Read everything the server sends until it ends the connection (end of stream or a reset) or
 * nothing arrives for `quiet_ms`. Returns the byte count (NUL-terminated in `buf`); *closed is 1
 * only if the server ended the connection. */
static size_t read_until_close(KlSocketHandle fd, char *buf, size_t cap, unsigned quiet_ms, int *closed) {
    size_t len = 0;
    *closed = 0;
    for (;;) {
        if (kl_test_poll1(fd, 0, (int)quiet_ms) <= 0) break;        /* still open, silent */
        int k = (int)kl_test_sockread(fd, buf + len, cap - 1 - len);
        if (k <= 0) { *closed = 1; break; }                        /* EOF or reset: closed */
        len += (size_t)k;
        if (len + 1 >= cap) break;
    }
    buf[len] = '\0';
    return len;
}

static int count_responses(const char *buf) {
    int n = 0;
    for (const char *p = buf; (p = strstr(p, "HTTP/1.")) != NULL; p++) n++;
    return n;
}

/* RFC 9112 6.3: a request whose Transfer-Encoding does not end in chunked cannot be framed. It is
 * refused and the connection closed. Read as a body-less request and kept alive, its body (here, a
 * second write after a pause, so a separate read) would be served as the next request. */
static void te_not_chunked_case(int *utest_result, const char *coding) {
#if !defined(_WIN32)
    signal(SIGPIPE, SIG_IGN);                        /* the second write may follow the close */
#endif
    static Srv s;
    g_post_runs = 0;
    g_second_runs = 0;
    ASSERT_EQ(srv_start(&s, 0), 0);
    KlSocketHandle fd = connect_to(s.port);
    ASSERT_TRUE(kl_handle_valid(fd));
    char head[256];
    int n = snprintf(head, sizeof head,
                     "POST /te HTTP/1.1\r\n"
                     "Host: localhost\r\n"
                     "Transfer-Encoding: %s\r\n"
                     "\r\n", coding);
    ASSERT_EQ(send_all(fd, head, (size_t)n), 0);
    kl_test_sleep_ms(100);
    static const char smuggled[] = "GET /second HTTP/1.1\r\nHost: localhost\r\n\r\n";
    (void)send_all(fd, smuggled, sizeof smuggled - 1);   /* may fail once the server has closed */
    static char resp[4096];
    int closed = 0;
    read_until_close(fd, resp, sizeof resp, 2500, &closed);
    kl_test_closesock(fd);
    srv_stop(&s);
    EXPECT_LE(count_responses(resp), 1);                     /* at most the refusal */
    if (resp[0]) EXPECT_EQ(strncmp(resp, "HTTP/1.1 4", 10), 0);   /* and an error if any */
    EXPECT_EQ(closed, 1);
    EXPECT_EQ(g_post_runs, 0);
    EXPECT_EQ(g_second_runs, 0);
}

UTEST(http_split_request, te_gzip_is_refused_and_its_body_never_served) {
    te_not_chunked_case(utest_result, "gzip");
}

UTEST(http_split_request, te_identity_is_refused_and_its_body_never_served) {
    te_not_chunked_case(utest_result, "identity");
}

UTEST(http_split_request, te_xchunked_is_refused_and_its_body_never_served) {
    te_not_chunked_case(utest_result, "xchunked");
}

UTEST(http_split_request, te_chunked_with_a_parameter_is_refused_and_its_body_never_served) {
    te_not_chunked_case(utest_result, "chunked;foo");
}

/* A Transfer-Encoding field with no coding at all does not end in chunked either. */
UTEST(http_split_request, te_empty_is_refused_and_its_body_never_served) {
    te_not_chunked_case(utest_result, "");
}

UTEST(http_split_request, te_chunked_then_gzip_is_refused_and_its_body_never_served) {
    te_not_chunked_case(utest_result, "chunked, gzip");
}

/* RFC 9112 6.1: an HTTP/1.0 request with Transfer-Encoding is answered, then the connection is
 * closed even though it asked for keep-alive. */
UTEST(http_split_request, http10_chunked_request_closes_after_its_answer) {
    static Srv s;
    g_post_runs = 0;
    g_second_runs = 0;
    ASSERT_EQ(srv_start(&s, 0), 0);
    KlSocketHandle fd = connect_to(s.port);
    ASSERT_TRUE(kl_handle_valid(fd));
    static const char req[] =
        "POST /te HTTP/1.0\r\n"
        "Host: localhost\r\n"
        "Connection: keep-alive\r\n"
        "Transfer-Encoding: chunked\r\n"
        "\r\n"
        "5\r\nhello\r\n0\r\n\r\n";
    ASSERT_EQ(send_all(fd, req, sizeof req - 1), 0);
    static char resp[4096];
    int closed = 0;
    read_until_close(fd, resp, sizeof resp, 2500, &closed);
    kl_test_closesock(fd);
    srv_stop(&s);
    EXPECT_EQ(count_responses(resp), 1);
    EXPECT_EQ(strncmp(resp, "HTTP/1.1 200 ", 13), 0);
    EXPECT_EQ(closed, 1);
    EXPECT_EQ(g_post_runs, 1);
}

/* A coding list that ends in chunked is framed by chunked: the request is served and the
 * connection kept for the next one. */
UTEST(http_split_request, te_gzip_then_chunked_is_served_and_kept_alive) {
    static Srv s;
    g_post_runs = 0;
    g_second_runs = 0;
    ASSERT_EQ(srv_start(&s, 0), 0);
    KlSocketHandle fd = connect_to(s.port);
    ASSERT_TRUE(kl_handle_valid(fd));
    static const char req[] =
        "POST /te HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Transfer-Encoding: gzip, chunked\r\n"
        "\r\n"
        "5\r\nhello\r\n0\r\n\r\n";
    ASSERT_EQ(send_all(fd, req, sizeof req - 1), 0);
    int status = 0; char body[512];
    ASSERT_GE(read_response(fd, &status, body, sizeof body), 0);
    ASSERT_EQ(status, 200);
    ASSERT_STREQ(body, "post");
    static const char second[] = "GET /second HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    ASSERT_EQ(send_all(fd, second, sizeof second - 1), 0);
    ASSERT_GE(read_response(fd, &status, body, sizeof body), 0);
    ASSERT_EQ(status, 200);
    ASSERT_STREQ(body, "second");
    kl_test_closesock(fd);
    srv_stop(&s);
    EXPECT_EQ(g_post_runs, 1);
    EXPECT_EQ(g_second_runs, 1);
}

UTEST_MAIN();
