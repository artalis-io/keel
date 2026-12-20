/*
 * test_http_file_tail.c: a file response's whole body reaches the peer promptly, whatever the
 * timing of the head's acknowledgement.
 *
 * On a readiness loop a file response writes its head first (the accepted socket has TCP_NODELAY),
 * then sends the body with sendfile under the provider's best-effort cork, then uncorks. Where the
 * cork does not flush on clear (Darwin's TCP_NOPUSH), a body queued after the head was acknowledged
 * could keep its last, sub-segment part in the send buffer until something else pushed it (the
 * persist timer, seconds later, or the connection's idle timeout and close).
 *
 * These cases force that ordering deterministically through the socket-provider seam: a provider
 * that wraps the built-in POSIX one (1) holds a response's first sendfile until the socket's send
 * queue is empty, so the head has been acknowledged before any body byte is queued, and (2) holds
 * the uncork after the file send until nothing sent is still unacknowledged, so whatever was not
 * held back has been acknowledged and no ACK is left to come that could push a held tail. The queue
 * is read with TCP_CONNECTION_INFO on macOS (tcpi_snd_sbbytes, tcpi_txbytes) and SIOCOUTQ /
 * SIOCOUTQNSD on Linux; elsewhere each hold is a fixed pause, so the ordering there is likely but
 * not proven. The client must then have the whole body within 1 s, with an idle timeout of 30 s, so
 * neither the persist timer nor the idle close can be what delivers it. On macOS the server's
 * transmitted byte count is also checked right after the uncork: head and body, all of it.
 *
 * Sizes: a tiny body, one just past a loopback segment, and one of many segments, each on a fresh
 * connection and on a kept-alive one that has already carried a response. POSIX readiness loops
 * only: a completion loop never corks, and Windows has no cork option.
 */
#include "utest.h"

#if !defined(_WIN32)
#include <keel/keel.h>
#include <keel/clock.h>
#include "event_caps.h"        /* internal: kl_internal_event_caps (a completion loop never corks) */
#include "platform_thread.h"   /* Keel PAL threads */
#include "net_compat.h"

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
/* SIOCOUTQ / SIOCOUTQNSD (Linux): from <linux/sockios.h> where the C library ships it (glibc does,
 * musl does not by default); otherwise the stable Linux UAPI values: SIOCOUTQ is TIOCOUTQ (from
 * <sys/ioctl.h>; its number differs per architecture) and SIOCOUTQNSD is 0x894B. */
#if defined(__linux__) && !defined(__COSMOPOLITAN__)
#  if defined(__has_include)
#    if __has_include(<linux/sockios.h>)
#      include <linux/sockios.h>
#    endif
#  endif
#  if !defined(SIOCOUTQ) && defined(TIOCOUTQ)
#    define SIOCOUTQ TIOCOUTQ
#  endif
#  if !defined(SIOCOUTQNSD)
#    define SIOCOUTQNSD 0x894B
#  endif
#endif

#define FT_READ_TIMEOUT_MS 30000    /* the idle timeout: far past the deadline below */
#define FT_DEADLINE_MS     1000     /* the whole body, from the request */
#define FT_HOLD_MAX_MS     2000     /* the longest one hold of the provider waits */

/* ── The holding provider ─────────────────────────────────────────────── */

static KlSocketOps      g_ops;
static KlSocketProvider g_prov;
static const KlSocketOps *g_real;

static volatile int      g_holds;          /* holds that saw the condition they wait for */
static volatile int      g_hold_misses;    /* ... and holds that gave up waiting */
static volatile int      g_uncorks;        /* file sends finished (their uncork returned) */
#if defined(__APPLE__)
static volatile uint64_t g_tx_expect;      /* bytes sent before the body, plus the body */
static volatile uint64_t g_tx_after;       /* bytes sent right after the uncork */
static volatile int      g_tx_checked;
#endif

#if defined(__APPLE__) && defined(TCP_CONNECTION_INFO)
#define FT_OBSERVABLE 1
static int conn_info(int fd, struct tcp_connection_info *ti) {
    socklen_t len = sizeof *ti;
    memset(ti, 0, sizeof *ti);
    return getsockopt(fd, IPPROTO_TCP, TCP_CONNECTION_INFO, ti, &len);
}
/* Bytes transmitted, each byte once: tcpi_txbytes also counts every retransmitted byte, and loopback
 * does retransmit now and then (a single segment, whose ACK then arrives as usual). */
static uint64_t sent_once(const struct tcp_connection_info *ti) {
    return ti->tcpi_txbytes - ti->tcpi_txretransmitbytes;
}
static uint64_t tx_bytes(int fd) {
    struct tcp_connection_info ti;
    return conn_info(fd, &ti) == 0 ? sent_once(&ti) : 0;
}
#elif defined(__linux__) && defined(SIOCOUTQ) && defined(SIOCOUTQNSD)
#define FT_OBSERVABLE 1
#else
#define FT_OBSERVABLE 0
#endif

/* Bytes in the socket's send queue (unsent or unacknowledged), or -1 when not observable. */
static long send_queued(int fd) {
#if FT_OBSERVABLE && defined(__APPLE__)
    struct tcp_connection_info ti;
    if (conn_info(fd, &ti) != 0) return -1;
    return (long)ti.tcpi_snd_sbbytes;
#elif FT_OBSERVABLE
    int n = 0;
    if (ioctl(fd, SIOCOUTQ, &n) != 0) return -1;
    return (long)n;
#else
    (void)fd;
    return -1;
#endif
}

/* Bytes sent and not yet acknowledged, or -1 when not observable. On macOS, from the counters: the
 * body started from an empty queue with g_tx_expect bytes queued in all by the uncork, of which
 * g_tx_expect - tcpi_snd_sbbytes are acknowledged, so the bytes sent (each counted once, see
 * sent_once) less that are in flight. */
static long in_flight(int fd) {
#if FT_OBSERVABLE && defined(__APPLE__)
    struct tcp_connection_info ti;
    if (conn_info(fd, &ti) != 0) return -1;
    return (long)((int64_t)sent_once(&ti) + (int64_t)ti.tcpi_snd_sbbytes - (int64_t)g_tx_expect);
#elif FT_OBSERVABLE
    int all = 0, unsent = 0;
    if (ioctl(fd, SIOCOUTQ, &all) != 0 || ioctl(fd, SIOCOUTQNSD, &unsent) != 0) return -1;
    return (long)(all - unsent);
#else
    (void)fd;
    return -1;
#endif
}

/* Wait (bounded) until probe(fd) reads 0; a fixed pause where it cannot be read. */
static void hold_until_zero(long (*probe)(int), int fd) {
    uint64_t start = kl_monotonic_ms();
    long q = probe(fd);
    if (q < 0) { kl_test_sleep_ms(200); return; }
    while (q != 0 && kl_monotonic_ms() - start < FT_HOLD_MAX_MS) {
        kl_test_sleep_ms(1);
        q = probe(fd);
    }
    if (q == 0) {
        g_holds = g_holds + 1;
    } else {
        g_hold_misses = g_hold_misses + 1;
#if FT_OBSERVABLE && defined(__APPLE__)
        /* A miss explains itself: the retransmitted bytes and the send queue at the give-up. */
        struct tcp_connection_info ti;
        if (conn_info(fd, &ti) == 0)
            fprintf(stderr, "  hold missed: probe %ld, txbytes %llu, txretransmitbytes %llu, "
                            "snd_sbbytes %lu\n", q, (unsigned long long)ti.tcpi_txbytes,
                    (unsigned long long)ti.tcpi_txretransmitbytes,
                    (unsigned long)ti.tcpi_snd_sbbytes);
#endif
    }
}

static kl_ssize_t held_sendfile(void *ctx, KlSocketHandle out_fd, int in_fd, uint64_t *offset,
                                size_t count) {
    if (*offset == 0) {
        /* The head went out before this call: wait until it is acknowledged, so the body is
         * queued behind an empty send queue. */
        hold_until_zero(send_queued, (int)out_fd);
#if defined(__APPLE__)
        g_tx_expect = tx_bytes((int)out_fd) + (uint64_t)count;
        g_tx_checked = 0;
#endif
    }
    return g_real->sendfile(ctx, out_fd, in_fd, offset, count);
}

static int held_set_cork(void *ctx, KlSocketHandle fd, int on) {
    if (!on) {
        /* The uncork after the file send: first let every ACK that is coming arrive. */
        hold_until_zero(in_flight, (int)fd);
    }
    int r = g_real->set_cork(ctx, fd, on);
#if defined(__APPLE__)
    if (!on) {                     /* everything queued must be on the wire by now */
        g_tx_after = tx_bytes((int)fd);
        g_tx_checked = 1;
    }
#endif
    if (!on) g_uncorks = g_uncorks + 1;
    return r;
}

static const KlSocketProvider *holding_provider(void) {
    const KlSocketProvider *base = kl_socket_provider_posix();
    g_real = base->ops;
    g_ops = *base->ops;
    g_ops.sendfile = held_sendfile;
    g_ops.set_cork = held_set_cork;
    g_prov = *base;
    g_prov.ops = &g_ops;
    return &g_prov;
}

/* ── Server ───────────────────────────────────────────────────────────── */

#define FT_SMALL   9u
#define FT_MEDIUM  (16u * 1024u + 100u)     /* one loopback segment and a short tail */
#define FT_LARGE   (200u * 1024u)
static const size_t g_sizes[3] = { FT_SMALL, FT_MEDIUM, FT_LARGE };
static char g_paths[3][256];

static KlHttpServer  g_srv;
static KlPlatThread  g_tid;

static unsigned char byte_at(size_t i) { return (unsigned char)('a' + (i * 7u) % 26u); }

static int files_make(void) {
    const char *dir = getenv("TMPDIR");
    if (!dir || !*dir) dir = "/tmp";
    static unsigned char buf[FT_LARGE];
    for (size_t i = 0; i < sizeof buf; i++) buf[i] = byte_at(i);
    for (int k = 0; k < 3; k++) {
        snprintf(g_paths[k], sizeof g_paths[k], "%s/keel_file_tail_XXXXXX", dir);
        int fd = mkstemp(g_paths[k]);
        if (fd < 0) return -1;
        ssize_t w = write(fd, buf, g_sizes[k]);
        close(fd);
        if (w != (ssize_t)g_sizes[k]) return -1;
    }
    return 0;
}

static void files_remove(void) {
    for (int k = 0; k < 3; k++)
        if (g_paths[k][0]) unlink(g_paths[k]);
}

static void handle_file(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req;
    int k = (int)(intptr_t)ud;
    int fd = open(g_paths[k], O_RDONLY);
    if (fd < 0) { kl_http_response_error(res, 500, "open"); return; }
    kl_http_response_status(res, 200);
    kl_http_response_file(res, fd, (uint64_t)g_sizes[k]);
}

static void handle_buf(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    kl_http_response_status(res, 200);
    kl_http_response_body_borrow(res, "warm", 4);
}

static void server_thread_fn(void *arg) {
    kl_http_server_run((KlHttpServer *)arg);
}

/* 0: started; 1: this loop is a completion loop (the cases do not apply); -1: failed. */
static int srv_start(int *port) {
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4,
                               .read_timeout_ms = FT_READ_TIMEOUT_MS,
                               .sockets = holding_provider() };
    if (kl_http_server_init(&g_srv, &cfg) < 0) {
        /* A completion loop refuses a provider without overlapped I/O; check with the default. */
        KlEventCtx probe;
        KlAllocator a = kl_allocator_default();
        int completion = 0;
        if (kl_event_ctx_init(&probe, &a) == 0) {
            completion = (kl_internal_event_caps(&probe.loop) & KL_EVENT_CAP_COMPLETION) != 0;
            kl_event_ctx_free(&probe);
        }
        return completion ? 1 : -1;
    }
    if (kl_internal_event_caps(&g_srv.ev.loop) & KL_EVENT_CAP_COMPLETION) {
        kl_http_server_free(&g_srv);
        return 1;
    }
    kl_http_server_route(&g_srv, "GET", "/f0", handle_file, (void *)(intptr_t)0, NULL);
    kl_http_server_route(&g_srv, "GET", "/f1", handle_file, (void *)(intptr_t)1, NULL);
    kl_http_server_route(&g_srv, "GET", "/f2", handle_file, (void *)(intptr_t)2, NULL);
    kl_http_server_route(&g_srv, "GET", "/warm", handle_buf, NULL, NULL);
    kl_internal_plat_thread_create(&g_tid, server_thread_fn, &g_srv);
    for (int i = 0; i < 200 && kl_http_server_bound_port(&g_srv) == 0; i++) kl_test_sleep_ms(10);
    *port = kl_http_server_bound_port(&g_srv);
    if (*port <= 0) { kl_http_server_stop(&g_srv); kl_internal_plat_thread_join(&g_tid);
                      kl_http_server_free(&g_srv); return -1; }
    return 0;
}

static void srv_stop(void) {
    kl_http_server_stop(&g_srv);
    kl_internal_plat_thread_join(&g_tid);
    kl_http_server_free(&g_srv);
}

/* ── Client ───────────────────────────────────────────────────────────── */

static int cl_connect(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0) { close(fd); return -1; }
    return fd;
}

typedef struct {
    size_t   head_len;      /* the response head, through its blank line */
    size_t   body_got;      /* body bytes received */
    int      body_ok;       /* every body byte is the file's */
    int      status;
    uint64_t elapsed_ms;    /* from the request to the last body byte (or to the deadline) */
} Got;

/* One request on fd; reads one response of body length `want`, until FT_DEADLINE_MS plus a margin
 * (a held tail takes seconds, so the margin only spares a slow host a false failure on the bound
 * itself, which is asserted separately). */
static void exchange(int fd, const char *path, size_t want, Got *g) {
    static char buf[FT_LARGE + 4096];
    char rq[128];
    memset(g, 0, sizeof *g);
    int n = snprintf(rq, sizeof rq, "GET %s HTTP/1.1\r\nHost: x\r\n\r\n", path);
    uint64_t t0 = kl_monotonic_ms();
    if (send(fd, rq, (size_t)n, 0) != n) return;
    size_t len = 0;
    for (;;) {
        uint64_t now = kl_monotonic_ms();
        if (now - t0 > FT_DEADLINE_MS + 1000u) break;
        struct pollfd p = { .fd = fd, .events = POLLIN };
        if (poll(&p, 1, 20) <= 0) continue;
        ssize_t r = recv(fd, buf + len, sizeof buf - len, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        len += (size_t)r;
        if (!g->head_len) {
            for (size_t i = 3; i < len; i++)
                if (memcmp(buf + i - 3, "\r\n\r\n", 4) == 0) { g->head_len = i + 1; break; }
        }
        if (g->head_len && len - g->head_len >= want) break;
    }
    g->elapsed_ms = kl_monotonic_ms() - t0;
    if (len >= 12 && memcmp(buf, "HTTP/1.1 ", 9) == 0) g->status = atoi(buf + 9);
    if (g->head_len) {
        g->body_got = len - g->head_len;
        g->body_ok = g->body_got == want;
        for (size_t i = 0; g->body_ok && i < want; i++)
            if ((unsigned char)buf[g->head_len + i] != byte_at(i)) g->body_ok = 0;
    }
}

/* The checks every held file response must pass. */
#define CHECK_FILE(g, k)                                                                     \
    do {                                                                                     \
        printf("  %zu B: status %d, body %zu/%zu, %llu ms\n", g_sizes[k], (g).status,        \
               (g).body_got, g_sizes[k], (unsigned long long)(g).elapsed_ms);               \
        ASSERT_EQ(200, (g).status);                                                          \
        ASSERT_TRUE((g).body_ok);                                                            \
        ASSERT_LT((g).elapsed_ms, (uint64_t)FT_DEADLINE_MS);                                 \
    } while (0)

#if defined(__APPLE__)
/* The transmitted count when the file send returned: head and body, nothing held back. */
#define CHECK_TX()                                                                           \
    do {                                                                                     \
        ASSERT_TRUE(g_tx_checked);                                                           \
        printf("  tx at uncork %llu, expected %llu\n", (unsigned long long)g_tx_after,      \
               (unsigned long long)g_tx_expect);                                            \
        ASSERT_EQ(g_tx_expect, g_tx_after);                                                  \
    } while (0)
#else
#define CHECK_TX() do { } while (0)
#endif

/* The provider forced the ordering: both holds of every file response saw what they wait for
 * (where the queue is observable; elsewhere they paused instead). */
#define CHECK_HELD(files)                                                                   \
    do {                                                                                     \
        printf("  holds %d, missed %d\n", g_holds, g_hold_misses);                          \
        ASSERT_EQ(0, g_hold_misses);                                                         \
        HELD_COUNT_OK(files);                                                               \
    } while (0)
#if FT_OBSERVABLE
#define HELD_COUNT_OK(files) ASSERT_EQ(2 * (files), g_holds)
#else
#define HELD_COUNT_OK(files) do { (void)(files); } while (0)
#endif

static void fresh_case(int *utest_result, int k) {
    ASSERT_EQ(0, files_make());
    int port = 0;
    int st = srv_start(&port);
    if (st == 1) { files_remove(); UTEST_SKIP("a completion loop never corks"); }
    ASSERT_EQ(0, st);
    g_holds = g_hold_misses = g_uncorks = 0;
    int fd = cl_connect(port);
    ASSERT_TRUE(fd >= 0);
    char path[8];
    snprintf(path, sizeof path, "/f%d", k);
    Got g;
    exchange(fd, path, g_sizes[k], &g);
    close(fd);
    srv_stop();
    files_remove();
    CHECK_HELD(1);           /* a missed hold first: the ordering was not forced */
    CHECK_FILE(g, k);
    CHECK_TX();
}

/* A connection that has already carried a response, then two file responses on it. */
static void reused_case(int *utest_result, int k) {
    ASSERT_EQ(0, files_make());
    int port = 0;
    int st = srv_start(&port);
    if (st == 1) { files_remove(); UTEST_SKIP("a completion loop never corks"); }
    ASSERT_EQ(0, st);
    g_holds = g_hold_misses = g_uncorks = 0;
    int fd = cl_connect(port);
    ASSERT_TRUE(fd >= 0);
    Got w, g1, g2;
    exchange(fd, "/warm", 4, &w);
    char path[8];
    snprintf(path, sizeof path, "/f%d", k);
    exchange(fd, path, g_sizes[k], &g1);
    /* The client can have the body before the server's uncork returns: wait for the server. */
    for (int i = 0; i < 300 && g_uncorks < 1; i++) kl_test_sleep_ms(10);
#if defined(__APPLE__)
    int tx1_checked = g_tx_checked;
    uint64_t tx1_after = g_tx_after, tx1_expect = g_tx_expect;
#endif
    exchange(fd, path, g_sizes[k], &g2);
    close(fd);
    srv_stop();
    files_remove();
    ASSERT_EQ(200, w.status);
    CHECK_HELD(2);           /* a missed hold first: the ordering was not forced */
    CHECK_FILE(g1, k);
    CHECK_FILE(g2, k);
#if defined(__APPLE__)
    ASSERT_TRUE(tx1_checked);
    ASSERT_EQ(tx1_expect, tx1_after);
#endif
    CHECK_TX();
}

UTEST(file_tail, small_body_on_a_fresh_connection)   { fresh_case(utest_result, 0); }
UTEST(file_tail, medium_body_on_a_fresh_connection)  { fresh_case(utest_result, 1); }
UTEST(file_tail, large_body_on_a_fresh_connection)   { fresh_case(utest_result, 2); }
UTEST(file_tail, small_body_on_a_reused_connection)  { reused_case(utest_result, 0); }
UTEST(file_tail, medium_body_on_a_reused_connection) { reused_case(utest_result, 1); }
UTEST(file_tail, large_body_on_a_reused_connection)  { reused_case(utest_result, 2); }

#endif /* !_WIN32 */

UTEST_MAIN()
