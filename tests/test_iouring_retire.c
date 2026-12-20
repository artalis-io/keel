/*
 * test_iouring_retire.c: closing an io_uring loop retires every posted operation before any storage
 * it can reach is released.
 *
 * The probe for "the kernel used released memory" is a graveyard allocator: a freed block is filled
 * with 0xA5 and kept, never reused. A changed graveyard byte means something wrote into memory after
 * Keel released it; a 0xA5 byte arriving at a peer means the kernel sent from released memory.
 *
 * The kernel cancels poll-armed requests when the last reference to the ring goes away, so a plain
 * close hides the defect. Each case therefore forks a child that only holds the ring descriptor (no
 * exec) and sleeps: the ring outlives the parent's close, and only the backend's own cancel-and-reap
 * retires anything.
 *
 * Links a -DKEEL_IOURING_TEST_HOOKS copy of event_iouring.c (as test_iouring_sqe_fail does) for the
 * retirement perturbations (lost cancels, injected EINTR, refused submissions) and its record of what
 * the retirement did. io_uring-only: enrolled solely in IOURING_TEST_SUITES.
 */
#include "utest.h"
#include <keel/keel.h>
#include <keel/event_ctx.h>
#include <keel/event.h>
#include <keel/stream.h>
#include <keel/stream_detail.h>
#include <keel/socket.h>
#include <keel/sockaddr.h>
#include <keel/handle.h>
#include <keel/clock.h>
#include "../src/socket.h"
#include "../src/completion.h"
#include "../src/event_caps.h"
#include "../src/completion_io.h"   /* kl_internal_comp_cancel: an idle-sweep cancel */
#include "net_compat.h"
#include <keel/async.h>
#include <pthread.h>
#include <signal.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <liburing.h>                /* IORING_OP_*: what the submission queue still holds */

/* Defined in the -DKEEL_IOURING_TEST_HOOKS copy of event_iouring.c linked with this test. */
void kl_iou_test_retire_perturb(int drop_rounds, int eintr, int refuse_submits);
void kl_iou_test_retire_stats(int *retired_ops, int *retired_watches, int *normal_completions,
                              int *cancel_rounds, int *eintr_seen, int *retained,
                              uint64_t *elapsed_ms);
void kl_iou_test_retire_no_skip(void);
int kl_iou_test_retire_cancel_res(void);
void kl_iou_test_retire_fds_closed(int *count, int *last_fd);
void kl_iou_test_submit_skip_next(struct KlEventCtx *ctx, int rc);
int kl_iou_test_unconsumed(struct KlEventCtx *ctx, int opcode);
void kl_iou_test_fail_next_sqe(struct KlEventCtx *ctx, int count);

#define POISON 0xA5
#define RETIRE_BOUND_MS 1000u          /* KL_IOU_RETIRE_BOUND_MS */

/* ── graveyard allocator ─────────────────────────────────────────────── */
typedef struct Grave { struct Grave *next; size_t size; unsigned char *p; } Grave;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static Grave *g_graves;
static void bury(void *p, size_t size) {
    if (!p) return;
    memset(p, POISON, size);
    Grave *g = malloc(sizeof *g);
    if (!g) abort();
    g->p = p; g->size = size;
    pthread_mutex_lock(&g_mu);
    g->next = g_graves; g_graves = g;
    pthread_mutex_unlock(&g_mu);
}
static void *ga_malloc(void *c, size_t n) { (void)c; return malloc(n ? n : 1); }
static void *ga_realloc(void *c, void *p, size_t o, size_t n) {
    (void)c;
    void *q = malloc(n ? n : 1);
    if (!q) return NULL;
    if (p) { memcpy(q, p, o < n ? o : n); bury(p, o); }
    return q;
}
static void ga_free(void *c, void *p, size_t n) { (void)c; bury(p, n); }
static KlAllocator g_grave = { ga_malloc, ga_realloc, ga_free, NULL };

/* Number of graveyard blocks with a byte that is no longer the poison. */
static int graves_written(void) {
    int bad = 0;
    pthread_mutex_lock(&g_mu);
    for (Grave *g = g_graves; g; g = g->next)
        for (size_t i = 0; i < g->size; i++)
            if (g->p[i] != POISON) {
                fprintf(stderr, "graveyard block %p (%zu bytes) written at offset %zu\n",
                        (void *)g->p, g->size, i);
                bad++;
                break;
            }
    pthread_mutex_unlock(&g_mu);
    return bad;
}
static void graves_release(void) {
    pthread_mutex_lock(&g_mu);
    while (g_graves) { Grave *n = g_graves->next; free(g_graves->p); free(g_graves); g_graves = n; }
    pthread_mutex_unlock(&g_mu);
}

/* ── helpers ─────────────────────────────────────────────────────────── */
static int g_dispatched;
static void count_dispatch(struct KlEventCtx *ctx, const void *ev) { (void)ctx; (void)ev; g_dispatched++; }

static int make_pair(KlSocketHandle *end, KlSocketHandle *peer, int small_bufs) {
    KlSocketHandle lis = kl_sockdef_socket(AF_INET, SOCK_STREAM, 0);
    if (!kl_handle_valid(lis)) return -1;
    uint8_t lo[4] = { 127, 0, 0, 1 };
    KlSockAddr addr; kl_sockaddr_from_ipv4(&addr, lo, 0);
    KlSockAddr bound;
    KlSocketHandle cli = KL_INVALID_SOCKET, srv = KL_INVALID_SOCKET;
    if (kl_sockdef_bind(lis, &addr) < 0 || kl_sockdef_listen(lis, 1) < 0) goto fail;
    if (kl_sockdef_get_local_addr(lis, &bound) < 0) goto fail;
    cli = kl_sockdef_socket(AF_INET, SOCK_STREAM, 0);
    if (!kl_handle_valid(cli)) goto fail;
    if (small_bufs) {
        int sz = 4096;
        setsockopt((int)cli, SOL_SOCKET, SO_SNDBUF, &sz, sizeof sz);
    }
    if (kl_sockdef_connect(cli, &bound) < 0) goto fail;
    srv = kl_sockdef_accept(lis, NULL);
    if (!kl_handle_valid(srv)) goto fail;
    if (small_bufs) {
        int sz = 4096;
        setsockopt((int)srv, SOL_SOCKET, SO_RCVBUF, &sz, sizeof sz);
    }
    kl_sockdef_close(lis);
    *end = cli; *peer = srv;
    return 0;
fail:
    if (kl_handle_valid(lis)) kl_sockdef_close(lis);
    if (kl_handle_valid(cli)) kl_sockdef_close(cli);
    return -1;
}

/* A child that holds every inherited descriptor, the ring's among them, and does nothing. */
static pid_t hold_ring(void) {
    pid_t p = fork();
    if (p == 0) { sleep(10); _exit(0); }
    return p;
}
static void drop_holder(pid_t p) {
    if (p > 0) { kill(p, SIGKILL); waitpid(p, NULL, 0); }
}

static void stream_init(KlStream *st, KlEventCtx *ctx, KlSocketHandle fd) {
    memset(st, 0, sizeof(*st));
    st->fd = fd; st->ctx = ctx; st->alloc = &g_grave;
}

/* Read what `fd` delivers for `ms` milliseconds; count bytes and poison bytes among them. */
static void drain_peer(KlSocketHandle fd, int ms, size_t *total, size_t *poisoned) {
    static unsigned char buf[65536];
    uint64_t end = kl_monotonic_ms() + (uint64_t)ms;
    fcntl((int)fd, F_SETFL, fcntl((int)fd, F_GETFL) | O_NONBLOCK);
    while (kl_monotonic_ms() < end) {
        ssize_t r = recv((int)fd, buf, sizeof buf, 0);
        if (r > 0) {
            *total += (size_t)r;
            for (ssize_t i = 0; i < r; i++) if (buf[i] == POISON) (*poisoned)++;
        } else if (r == 0) {
            break;
        } else {
            usleep(1000);
        }
    }
}

/* Read until `target` bytes arrived, a poison byte arrived, or `ms` passed. */
static void drain_peer_until(KlSocketHandle fd, int ms, size_t target, size_t *total, size_t *poisoned) {
    static unsigned char buf[65536];
    uint64_t end = kl_monotonic_ms() + (uint64_t)ms;
    fcntl((int)fd, F_SETFL, fcntl((int)fd, F_GETFL) | O_NONBLOCK);
    while (kl_monotonic_ms() < end && *total < target && *poisoned == 0) {
        ssize_t r = recv((int)fd, buf, sizeof buf, 0);
        if (r > 0) {
            *total += (size_t)r;
            for (ssize_t i = 0; i < r; i++) if (buf[i] == POISON) (*poisoned)++;
        } else if (r == 0) {
            break;
        } else {
            usleep(1000);
        }
    }
}

/* A loop with a posted receive and a send blocked on a full peer. */
typedef struct {
    KlEventCtx ctx;
    KlSocketHandle rx_end, rx_peer, tx_end, tx_peer;
    KlStream rx, tx;
    char *rx_buf;
    size_t rx_cap;
    char *payload;
    size_t payload_len;
} Rig;

static int rig_open(Rig *r, int with_send) {
    memset(r, 0, sizeof(*r));
    r->rx_end = r->rx_peer = r->tx_end = r->tx_peer = KL_INVALID_SOCKET;
    if (kl_event_ctx_init(&r->ctx, &g_grave) < 0) return -1;
    if (!(kl_internal_event_caps(&r->ctx.loop) & KL_EVENT_CAP_COMPLETION)) return 1;
    r->ctx.comp_conn_dispatch = count_dispatch;
    if (make_pair(&r->rx_end, &r->rx_peer, 0) < 0) return -1;
    stream_init(&r->rx, &r->ctx, r->rx_end);
    r->rx_cap = 4096;
    r->rx_buf = kl_malloc(&g_grave, r->rx_cap);
    memset(r->rx_buf, 0, r->rx_cap);
    if (kl_internal_comp_post_recv_raw(&r->rx, r->rx_buf, r->rx_cap) < 0) return -1;
    if (with_send) {
        if (make_pair(&r->tx_end, &r->tx_peer, 1) < 0) return -1;
        stream_init(&r->tx, &r->ctx, r->tx_end);
        r->payload_len = 4u * 1024u * 1024u;
        r->payload = malloc(r->payload_len);
        memset(r->payload, 'S', r->payload_len);
        KlIoVec iov = { .base = r->payload, .len = r->payload_len };
        if (kl_internal_comp_post_send_raw(&r->tx, &iov, 1, r->payload_len) < 0) return -1;
    }
    /* Submit and let the send fill the socket buffers, so its remainder is in the kernel, blocked
     * (not a re-prepared tail still queued in the SQ). */
    for (int i = 0; i < 20; i++) (void)kl_event_ctx_run(&r->ctx, 16, 10);
    g_dispatched = 0;
    return 0;
}

/* After the close: release the receive buffer the way its owner would, then make both peers
 * active. Returns the number of violations (graveyard writes plus poison bytes sent). */
static int rig_after_close(Rig *r, size_t *sent_after) {
    kl_free(&g_grave, r->rx_buf, r->rx_cap);
    r->rx_buf = NULL;
    char junk[4096];
    memset(junk, 'R', sizeof junk);
    for (int i = 0; i < 8; i++) (void)send((int)r->rx_peer, junk, sizeof junk, MSG_NOSIGNAL);
    size_t total = 0, poisoned = 0;
    if (kl_handle_valid(r->tx_peer)) drain_peer(r->tx_peer, 300, &total, &poisoned);
    else usleep(300 * 1000);
    if (sent_after) *sent_after = total;
    if (poisoned) fprintf(stderr, "peer received %zu bytes from released memory\n", poisoned);
    return graves_written() + (poisoned ? 1 : 0);
}

static void rig_close_fds(Rig *r) {
    if (kl_handle_valid(r->rx_end)) kl_sockdef_close(r->rx_end);
    if (kl_handle_valid(r->rx_peer)) kl_sockdef_close(r->rx_peer);
    if (kl_handle_valid(r->tx_end)) kl_sockdef_close(r->tx_end);
    if (kl_handle_valid(r->tx_peer)) kl_sockdef_close(r->tx_peer);
    free(r->payload);
    graves_release();
}

static uint64_t timed_ctx_free(KlEventCtx *ctx) {
    uint64_t a = kl_monotonic_ms();
    kl_event_ctx_free(ctx);
    return kl_monotonic_ms() - a;
}

/* ── backend-level cases ─────────────────────────────────────────────── */

/* A posted receive and a blocked send, the ring held by a forked child: the close must cancel and
 * reap both, so the kernel neither writes the released receive buffer nor sends the released copy. */
UTEST(iouring_retire, fork_holder_recv_and_blocked_send) {
    Rig r;
    int rc = rig_open(&r, 1);
    if (rc == 1) { kl_event_ctx_free(&r.ctx); return; }
    ASSERT_EQ(rc, 0);
    kl_iou_test_retire_perturb(0, 0, 0);
    kl_iou_test_retire_no_skip();      /* every cancel posts its CQE, so retiring on one would show */
    pid_t holder = hold_ring();
    ASSERT_TRUE(holder > 0);
    uint64_t ms = timed_ctx_free(&r.ctx);
    int bad = rig_after_close(&r, NULL);
    drop_holder(holder);
    int ops, watches, normal, rounds, eintr, retained; uint64_t el;
    kl_iou_test_retire_stats(&ops, &watches, &normal, &rounds, &eintr, &retained, &el);
    rig_close_fds(&r);
    EXPECT_EQ(bad, 0);
    EXPECT_EQ(g_dispatched, 0);
    EXPECT_EQ(retained, 0);
    EXPECT_EQ(ops, 2);
    EXPECT_EQ(normal, 0);              /* each retired on its own -ECANCELED CQE, not on the cancel's */
    EXPECT_EQ(kl_iou_test_retire_cancel_res(), 0);
    EXPECT_TRUE(ms < RETIRE_BOUND_MS);
}

/* The receive completes normally before the close reaps it (its CQE already sits in the CQ, and the
 * cancel then finds nothing: -ENOENT). That CQE is the op's retirement: recorded, not dispatched. */
UTEST(iouring_retire, cancel_races_normal_completion) {
    Rig r;
    int rc = rig_open(&r, 0);
    if (rc == 1) { kl_event_ctx_free(&r.ctx); return; }
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(send((int)r.rx_peer, "hello", 5, MSG_NOSIGNAL), 5);
    usleep(50 * 1000);                               /* the recv completes into the CQ, unreaped */
    kl_iou_test_retire_perturb(0, 0, 0);
    pid_t holder = hold_ring();
    ASSERT_TRUE(holder > 0);
    uint64_t ms = timed_ctx_free(&r.ctx);
    EXPECT_EQ(memcmp(r.rx_buf, "hello", 5), 0);      /* written before the release: legitimate */
    int bad = rig_after_close(&r, NULL);
    drop_holder(holder);
    int ops, watches, normal, rounds, eintr, retained; uint64_t el;
    kl_iou_test_retire_stats(&ops, &watches, &normal, &rounds, &eintr, &retained, &el);
    rig_close_fds(&r);
    EXPECT_EQ(bad, 0);
    EXPECT_EQ(g_dispatched, 0);
    EXPECT_EQ(ops, 1);
    EXPECT_EQ(normal, 1);
    EXPECT_EQ(retained, 0);
    EXPECT_TRUE(ms < RETIRE_BOUND_MS);
}

/* Lost or failed cancels are posted again; an injected EINTR and refused submissions are retried. */
UTEST(iouring_retire, lost_cancels_eintr_and_refused_submits) {
    Rig r;
    int rc = rig_open(&r, 1);
    if (rc == 1) { kl_event_ctx_free(&r.ctx); return; }
    ASSERT_EQ(rc, 0);
    kl_iou_test_retire_perturb(2, 4, 3);
    pid_t holder = hold_ring();
    ASSERT_TRUE(holder > 0);
    uint64_t ms = timed_ctx_free(&r.ctx);
    int bad = rig_after_close(&r, NULL);
    drop_holder(holder);
    int ops, watches, normal, rounds, eintr, retained; uint64_t el;
    kl_iou_test_retire_stats(&ops, &watches, &normal, &rounds, &eintr, &retained, &el);
    rig_close_fds(&r);
    EXPECT_EQ(bad, 0);
    EXPECT_EQ(ops, 2);
    EXPECT_TRUE(rounds >= 3);
    EXPECT_EQ(kl_iou_test_retire_cancel_res(), 0);
    EXPECT_TRUE(eintr >= 4);
    EXPECT_EQ(retained, 0);
    EXPECT_TRUE(ms < RETIRE_BOUND_MS);
}

/* Real signals (no SA_RESTART) hit the close while it waits: every EINTR is absorbed. */
static volatile sig_atomic_t g_sigs;
static void on_usr1(int sig) { (void)sig; g_sigs++; }
typedef struct { pthread_t target; volatile int stop; } Pelter;
static void *pelt(void *arg) {
    Pelter *p = arg;
    while (!p->stop) { pthread_kill(p->target, SIGUSR1); usleep(500); }
    return NULL;
}
UTEST(iouring_retire, real_signals_during_retirement) {
    Rig r;
    int rc = rig_open(&r, 1);
    if (rc == 1) { kl_event_ctx_free(&r.ctx); return; }
    ASSERT_EQ(rc, 0);
    struct sigaction sa, old;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_usr1;                         /* sa_flags 0: interrupted calls fail EINTR */
    sigemptyset(&sa.sa_mask);
    ASSERT_EQ(sigaction(SIGUSR1, &sa, &old), 0);
    kl_iou_test_retire_perturb(3, 0, 0);             /* ~300 ms of waiting for the signals to hit */
    pid_t holder = hold_ring();
    ASSERT_TRUE(holder > 0);
    Pelter p = { .target = pthread_self(), .stop = 0 };
    pthread_t th;
    ASSERT_EQ(pthread_create(&th, NULL, pelt, &p), 0);
    uint64_t ms = timed_ctx_free(&r.ctx);
    p.stop = 1;
    pthread_join(th, NULL);
    sigaction(SIGUSR1, &old, NULL);
    int bad = rig_after_close(&r, NULL);
    drop_holder(holder);
    int ops, watches, normal, rounds, eintr, retained; uint64_t el;
    kl_iou_test_retire_stats(&ops, &watches, &normal, &rounds, &eintr, &retained, &el);
    rig_close_fds(&r);
    EXPECT_EQ(bad, 0);
    EXPECT_EQ(ops, 2);
    EXPECT_TRUE(eintr > 0);
    EXPECT_EQ(retained, 0);
    EXPECT_TRUE(ms < RETIRE_BOUND_MS);
}

/* No cancel ever reaches the kernel: retirement of the blocked send cannot be established. After the
 * bound the close returns and releases nothing the send can reach; the kernel keeps sending from the
 * retained copy, so the peer receives only payload, never poison. */
UTEST(iouring_retire, unestablished_retirement_retains_backend_storage) {
    Rig r;
    memset(&r, 0, sizeof(r));
    ASSERT_EQ(kl_event_ctx_init(&r.ctx, &g_grave), 0);
    if (!(kl_internal_event_caps(&r.ctx.loop) & KL_EVENT_CAP_COMPLETION)) { kl_event_ctx_free(&r.ctx); return; }
    r.rx_end = r.rx_peer = r.tx_end = r.tx_peer = KL_INVALID_SOCKET;
    ASSERT_EQ(make_pair(&r.tx_end, &r.tx_peer, 1), 0);
    stream_init(&r.tx, &r.ctx, r.tx_end);
    r.payload_len = 4u * 1024u * 1024u;
    r.payload = malloc(r.payload_len);
    memset(r.payload, 'S', r.payload_len);
    KlIoVec iov = { .base = r.payload, .len = r.payload_len };
    ASSERT_EQ(kl_internal_comp_post_send_raw(&r.tx, &iov, 1, r.payload_len), 0);
    for (int i = 0; i < 20; i++) (void)kl_event_ctx_run(&r.ctx, 16, 10);
    kl_iou_test_retire_perturb(-1, 0, 0);
    pid_t holder = hold_ring();        /* a ring closed by mistake would otherwise cancel the send */
    ASSERT_TRUE(holder > 0);
    uint64_t ms = timed_ctx_free(&r.ctx);
    /* Long enough for the kept send to move well past what the socket buffers held at the close. */
    size_t total = 0, poisoned = 0;
    drain_peer_until(r.tx_peer, 2000, 96u * 1024u, &total, &poisoned);
    int bad = graves_written();
    drop_holder(holder);
    int ops, watches, normal, rounds, eintr, retained; uint64_t el;
    kl_iou_test_retire_stats(&ops, &watches, &normal, &rounds, &eintr, &retained, &el);
    rig_close_fds(&r);
    EXPECT_EQ(retained, 1);
    EXPECT_EQ(poisoned, (size_t)0);
    EXPECT_TRUE(total > 0);                          /* the retained send kept going */
    EXPECT_EQ(bad, 0);
    EXPECT_TRUE(ms >= RETIRE_BOUND_MS);
    EXPECT_TRUE(ms < RETIRE_BOUND_MS + 500u);
}

/* A posted receive targets its owner's storage, which the backend cannot retain: its retirement is
 * waited for past the bound (here the first cancels are lost for longer than the bound). */
UTEST(iouring_retire, caller_storage_receive_is_retired_past_the_bound) {
    Rig r;
    int rc = rig_open(&r, 0);
    if (rc == 1) { kl_event_ctx_free(&r.ctx); return; }
    ASSERT_EQ(rc, 0);
    kl_iou_test_retire_perturb(13, 0, 0);            /* ~1.3 s without a cancel */
    pid_t holder = hold_ring();
    ASSERT_TRUE(holder > 0);
    uint64_t ms = timed_ctx_free(&r.ctx);
    int bad = rig_after_close(&r, NULL);
    drop_holder(holder);
    int ops, watches, normal, rounds, eintr, retained; uint64_t el;
    kl_iou_test_retire_stats(&ops, &watches, &normal, &rounds, &eintr, &retained, &el);
    rig_close_fds(&r);
    EXPECT_EQ(bad, 0);
    EXPECT_EQ(retained, 0);
    EXPECT_EQ(ops, 1);
    EXPECT_TRUE(ms >= RETIRE_BOUND_MS);
}

/* More outstanding requests than the SQ holds (1024): the cancels fill the SQ, are submitted in
 * parts, and their CQEs with the ops' own overflow the CQ; every op still retires. */
UTEST(iouring_retire, more_ops_than_the_submission_queue) {
    KlEventCtx ctx;
    ASSERT_EQ(kl_event_ctx_init(&ctx, &g_grave), 0);
    if (!(kl_internal_event_caps(&ctx.loop) & KL_EVENT_CAP_COMPLETION)) { kl_event_ctx_free(&ctx); return; }
    ctx.comp_conn_dispatch = count_dispatch;
    KlSocketHandle end, peer;
    ASSERT_EQ(make_pair(&end, &peer, 0), 0);
    KlStream st; stream_init(&st, &ctx, end);
    enum { N = 1500, CAP = 64 };
    static char *bufs[N];
    for (int i = 0; i < N; i++) {
        bufs[i] = kl_malloc(&g_grave, CAP);
        ASSERT_TRUE(bufs[i] != NULL);
        ASSERT_EQ(kl_internal_comp_post_recv_raw(&st, bufs[i], CAP), 0);
    }
    for (int i = 0; i < 3; i++) (void)kl_event_ctx_run(&ctx, 16, 10);
    g_dispatched = 0;
    kl_iou_test_retire_perturb(0, 0, 2);
    pid_t holder = hold_ring();
    ASSERT_TRUE(holder > 0);
    uint64_t ms = timed_ctx_free(&ctx);
    for (int i = 0; i < N; i++) kl_free(&g_grave, bufs[i], CAP);
    char junk[4096];
    memset(junk, 'R', sizeof junk);
    for (int i = 0; i < 32; i++) (void)send((int)peer, junk, sizeof junk, MSG_NOSIGNAL);
    usleep(200 * 1000);
    int bad = graves_written();
    drop_holder(holder);
    int ops, watches, normal, rounds, eintr, retained; uint64_t el;
    kl_iou_test_retire_stats(&ops, &watches, &normal, &rounds, &eintr, &retained, &el);
    kl_sockdef_close(end); kl_sockdef_close(peer);
    graves_release();
    EXPECT_EQ(bad, 0);
    EXPECT_EQ(g_dispatched, 0);
    EXPECT_EQ(ops, N);
    EXPECT_EQ(kl_iou_test_retire_cancel_res(), 0);
    EXPECT_EQ(retained, 0);
    EXPECT_TRUE(ms < RETIRE_BOUND_MS);
}

/* A fork()ed child that frees the loop it inherited must leave the parent's operations alone: the
 * ring, its requests and its completions are the parent's. The child's free returns at once; the
 * parent's posted receive then completes with the data. */
static int g_read_ok, g_read_bytes, g_reads;
static void read_dispatch(struct KlEventCtx *ctx, const void *evp) {
    (void)ctx;
    const KlCompletionEvent *ev = evp;
    if (ev->kind != KL_COMP_READ) return;
    g_reads++;
    g_read_ok = ev->ok;
    g_read_bytes = (int)ev->bytes;
}
UTEST(iouring_retire, forked_child_free_leaves_parent_ops_live) {
    Rig r;
    int rc = rig_open(&r, 0);
    if (rc == 1) { kl_event_ctx_free(&r.ctx); return; }
    ASSERT_EQ(rc, 0);
    r.ctx.comp_conn_dispatch = read_dispatch;
    g_reads = g_read_ok = g_read_bytes = 0;
    kl_iou_test_retire_perturb(0, 0, 0);
    pid_t child = fork();
    ASSERT_TRUE(child >= 0);
    if (child == 0) {
        uint64_t a = kl_monotonic_ms();
        kl_event_ctx_free(&r.ctx);
        _exit(kl_monotonic_ms() - a < 500u ? 0 : 3);
    }
    int status = 0, reaped = 0;
    for (int i = 0; i < 300 && !reaped; i++) {       /* a child stuck in its free is a failure */
        if (waitpid(child, &status, WNOHANG) == child) reaped = 1;
        else usleep(10 * 1000);
    }
    if (!reaped) { kill(child, SIGKILL); waitpid(child, &status, 0); }
    EXPECT_TRUE(reaped);
    EXPECT_TRUE(reaped && WIFEXITED(status) && WEXITSTATUS(status) == 0);   /* the child's free was prompt */
    ASSERT_EQ(send((int)r.rx_peer, "ping", 4, MSG_NOSIGNAL), 4);
    for (int i = 0; i < 50 && g_reads == 0; i++) (void)kl_event_ctx_run(&r.ctx, 16, 20);
    EXPECT_EQ(g_reads, 1);
    EXPECT_EQ(g_read_ok, 1);
    EXPECT_EQ(g_read_bytes, 4);
    EXPECT_EQ(memcmp(r.rx_buf, "ping", 4), 0);
    if (g_reads != 1 || g_read_ok != 1) {
        /* The child consumed the parent's completions: a free here could wait forever for one of
         * them. The failure is already recorded; leave the loop behind. */
        rig_close_fds(&r);
        return;
    }
    kl_event_ctx_free(&r.ctx);
    kl_free(&g_grave, r.rx_buf, r.rx_cap);
    r.rx_buf = NULL;
    rig_close_fds(&r);
}

/* A fork()ed child that runs the server's accept teardown (the accept shutdown, then drains) on the
 * loop it inherited, then frees it, must leave the parent's posted accept alone: the parent still
 * accepts the next connection. */
UTEST(iouring_retire, forked_child_accept_teardown_leaves_parent_accept) {
    KlEventCtx ctx;
    ASSERT_EQ(kl_event_ctx_init(&ctx, &g_grave), 0);
    if (!(kl_internal_event_caps(&ctx.loop) & KL_EVENT_CAP_COMPLETION)) { kl_event_ctx_free(&ctx); return; }
    KlSocketHandle lis = kl_sockdef_socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_TRUE(kl_handle_valid(lis));
    uint8_t lo[4] = { 127, 0, 0, 1 };
    KlSockAddr addr; kl_sockaddr_from_ipv4(&addr, lo, 0);
    KlSockAddr bound;
    ASSERT_EQ(kl_sockdef_bind(lis, &addr), 0);
    ASSERT_EQ(kl_sockdef_listen(lis, 8), 0);
    ASSERT_EQ(kl_sockdef_get_local_addr(lis, &bound), 0);
    ASSERT_TRUE(kl_internal_comp_prime_accepts_raw(&ctx, lis) >= 0);
    ASSERT_EQ(kl_internal_comp_post_accept_raw(&ctx), 0);
    KlCompletionEvent evs[16];
    ASSERT_TRUE(kl_internal_comp_drain(&ctx, evs, 16, 0) >= 0);       /* the accept is in the kernel */
    pid_t child = fork();
    ASSERT_TRUE(child >= 0);
    if (child == 0) {
        KlCompletionEvent cev[16];
        (void)kl_internal_comp_shutdown_accepts_raw(&ctx);
        for (int i = 0; i < 5; i++) (void)kl_internal_comp_drain(&ctx, cev, 16, 10);
        uint64_t a = kl_monotonic_ms();
        kl_event_ctx_free(&ctx);
        _exit(kl_monotonic_ms() - a < 500u ? 0 : 3);
    }
    int status = 0, reaped = 0;
    for (int i = 0; i < 300 && !reaped; i++) {
        if (waitpid(child, &status, WNOHANG) == child) reaped = 1;
        else usleep(10 * 1000);
    }
    if (!reaped) { kill(child, SIGKILL); waitpid(child, &status, 0); }
    EXPECT_TRUE(reaped && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    KlSocketHandle cli = kl_sockdef_socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_TRUE(kl_handle_valid(cli));
    ASSERT_EQ(kl_sockdef_connect(cli, &bound), 0);
    int accepted = 0, accepted_fd = -1;
    for (int i = 0; i < 50 && !accepted; i++) {
        int n = kl_internal_comp_drain(&ctx, evs, 16, 20);
        if (n < 0) break;
        for (int k = 0; k < n; k++)
            if (evs[k].kind == KL_COMP_ACCEPT && evs[k].ok) { accepted = 1; accepted_fd = (int)evs[k].accepted_fd; }
    }
    EXPECT_EQ(accepted, 1);                          /* the parent's accept survived the child */
    if (accepted_fd >= 0) close(accepted_fd);
    kl_sockdef_close(cli);
    kl_sockdef_close(lis);
    if (accepted) kl_event_ctx_free(&ctx);           /* else the child took its completions */
    graves_release();
}

/* An accept still queued (never submitted) at the close becomes a NOP whose result is 0. That result
 * is not a descriptor: the close must not "dispose" of fd 0. */
UTEST(iouring_retire, neutered_accept_does_not_close_fd_0) {
    int saved0 = dup(0);
    ASSERT_TRUE(saved0 >= 0);
    int pfd[2];
    ASSERT_EQ(pipe(pfd), 0);
    ASSERT_EQ(dup2(pfd[0], 0), 0);
    struct stat want;
    ASSERT_EQ(fstat(0, &want), 0);
    KlEventCtx ctx;
    ASSERT_EQ(kl_event_ctx_init(&ctx, &g_grave), 0);
    int completion = (kl_internal_event_caps(&ctx.loop) & KL_EVENT_CAP_COMPLETION) != 0;
    KlSocketHandle lis = KL_INVALID_SOCKET;
    if (completion) {
        KlCompletionEvent evs[16];
        (void)kl_internal_comp_drain(&ctx, evs, 16, 0);       /* anything init queued is submitted */
        lis = kl_sockdef_socket(AF_INET, SOCK_STREAM, 0);
        uint8_t lo[4] = { 127, 0, 0, 1 };
        KlSockAddr addr; kl_sockaddr_from_ipv4(&addr, lo, 0);
        EXPECT_EQ(kl_sockdef_bind(lis, &addr), 0);
        EXPECT_EQ(kl_sockdef_listen(lis, 8), 0);
        EXPECT_TRUE(kl_internal_comp_prime_accepts_raw(&ctx, lis) >= 0);
        EXPECT_EQ(kl_internal_comp_post_accept_raw(&ctx), 0);  /* queued, not submitted */
        kl_iou_test_retire_perturb(0, 0, 0);
    }
    kl_event_ctx_free(&ctx);
    struct stat got;
    int open0 = fstat(0, &got) == 0;
    int same = open0 && got.st_ino == want.st_ino && got.st_dev == want.st_dev;
    int ops = 0, watches, normal = -1, rounds, eintr, retained; uint64_t el;
    if (completion) kl_iou_test_retire_stats(&ops, &watches, &normal, &rounds, &eintr, &retained, &el);
    dup2(saved0, 0);
    close(saved0);
    close(pfd[0]);
    close(pfd[1]);
    if (kl_handle_valid(lis)) kl_sockdef_close(lis);
    graves_release();
    EXPECT_TRUE(open0);                              /* fd 0 survived the close */
    EXPECT_TRUE(same);                               /* and is still the same file */
    if (completion) { EXPECT_EQ(ops, 1); EXPECT_EQ(normal, 0); }
}

/* The other half of the same rule: an accept that really ran and took a connection during
 * retirement hands back a real descriptor, which nobody owns. The close closes it, exactly once. */
UTEST(iouring_retire, accept_completed_during_retirement_is_closed_once) {
    KlEventCtx ctx;
    ASSERT_EQ(kl_event_ctx_init(&ctx, &g_grave), 0);
    if (!(kl_internal_event_caps(&ctx.loop) & KL_EVENT_CAP_COMPLETION)) { kl_event_ctx_free(&ctx); return; }
    KlSocketHandle lis = kl_sockdef_socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_TRUE(kl_handle_valid(lis));
    uint8_t lo[4] = { 127, 0, 0, 1 };
    KlSockAddr addr; kl_sockaddr_from_ipv4(&addr, lo, 0);
    KlSockAddr bound;
    ASSERT_EQ(kl_sockdef_bind(lis, &addr), 0);
    ASSERT_EQ(kl_sockdef_listen(lis, 8), 0);
    ASSERT_EQ(kl_sockdef_get_local_addr(lis, &bound), 0);
    ASSERT_TRUE(kl_internal_comp_prime_accepts_raw(&ctx, lis) >= 0);
    ASSERT_EQ(kl_internal_comp_post_accept_raw(&ctx), 0);
    KlCompletionEvent evs[16];
    ASSERT_TRUE(kl_internal_comp_drain(&ctx, evs, 16, 0) >= 0);       /* the accept is in the kernel */
    KlSocketHandle cli = kl_sockdef_socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_EQ(kl_sockdef_connect(cli, &bound), 0);
    usleep(30 * 1000);                               /* it completes into the CQ, unreaped */
    kl_iou_test_retire_perturb(0, 0, 0);
    kl_event_ctx_free(&ctx);
    int closed = 0, last_fd = -1;
    kl_iou_test_retire_fds_closed(&closed, &last_fd);
    EXPECT_EQ(closed, 1);                            /* the accepted descriptor, closed once */
    EXPECT_TRUE(last_fd > 0);
    EXPECT_TRUE(last_fd > 0 && fcntl(last_fd, F_GETFD) == -1 && errno == EBADF);   /* not leaked */
    /* The peer sees the server side go away. A raw recv is safe from the EINTR a freed ring's
     * teardown can deliver to this thread: the free closed the accepted descriptor before it
     * returned, so the FIN is already queued and the read returns without waiting. */
    char b;
    struct timeval tv = { 1, 0 };
    setsockopt((int)cli, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    EXPECT_EQ(recv((int)cli, &b, 1, 0), (ssize_t)0);
    kl_sockdef_close(cli);
    kl_sockdef_close(lis);
    graves_release();
}

/* The server closes its listen descriptor before the accept shutdown flushes the SQ. An accept still
 * queued at that point must not run against the number, which another listener may have taken: it
 * would take that listener's client. It completes as a failed accept, and the other listener keeps
 * its client. */
UTEST(iouring_retire, queued_accept_never_runs_on_a_reused_listen_descriptor) {
    KlEventCtx ctx;
    ASSERT_EQ(kl_event_ctx_init(&ctx, &g_grave), 0);
    if (!(kl_internal_event_caps(&ctx.loop) & KL_EVENT_CAP_COMPLETION)) { kl_event_ctx_free(&ctx); return; }
    KlCompletionEvent evs[16];
    (void)kl_internal_comp_drain(&ctx, evs, 16, 0);
    uint8_t lo[4] = { 127, 0, 0, 1 };
    KlSockAddr addr; kl_sockaddr_from_ipv4(&addr, lo, 0);
    KlSocketHandle a = kl_sockdef_socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_EQ(kl_sockdef_bind(a, &addr), 0);
    ASSERT_EQ(kl_sockdef_listen(a, 8), 0);
    ASSERT_TRUE(kl_internal_comp_prime_accepts_raw(&ctx, a) >= 0);
    ASSERT_EQ(kl_internal_comp_post_accept_raw(&ctx), 0);       /* queued, not submitted */
    kl_sockdef_close(a);                               /* as kl_http_server_free does first */
    KlSocketHandle b = kl_sockdef_socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_EQ(kl_sockdef_bind(b, &addr), 0);
    ASSERT_EQ(kl_sockdef_listen(b, 8), 0);
    KlSockAddr bbound;
    ASSERT_EQ(kl_sockdef_get_local_addr(b, &bbound), 0);
    int reused = ((int)b == (int)a);
    if (!reused) {                                     /* force the reuse the test is about */
        ASSERT_EQ(dup2((int)b, (int)a), (int)a);
        kl_sockdef_close(b);
        b = a;
    }
    KlSocketHandle cli = kl_sockdef_socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_EQ(kl_sockdef_connect(cli, &bbound), 0);    /* a client of the other listener */
    EXPECT_EQ(kl_internal_comp_shutdown_accepts_raw(&ctx), 0);
    int seen = 0, ok = -1;
    for (int i = 0; i < 20 && !seen; i++) {
        int n = kl_internal_comp_drain(&ctx, evs, 16, 20);
        if (n < 0) break;
        for (int k = 0; k < n; k++)
            if (evs[k].kind == KL_COMP_ACCEPT) {
                seen = 1; ok = evs[k].ok;
                if (evs[k].ok && (int)evs[k].accepted_fd >= 0) close((int)evs[k].accepted_fd);
            }
    }
    EXPECT_EQ(seen, 1);                                /* the accept completed (so the listener retires) */
    EXPECT_EQ(ok, 0);                                  /* as a failure: it never ran */
    fcntl((int)b, F_SETFL, fcntl((int)b, F_GETFL) | O_NONBLOCK);
    usleep(20 * 1000);
    int mine = accept((int)b, NULL, NULL);
    EXPECT_TRUE(mine >= 0);                            /* the other listener still has its client */
    if (mine >= 0) close(mine);
    kl_sockdef_close(cli);
    kl_sockdef_close(b);
    kl_event_ctx_free(&ctx);
    graves_release();
}

/* A dropped CQE (-EBADR) means some posted op will never complete. Every later drain fails, whether
 * or not the kernel reports the drop again, so a teardown loop waiting for that op (the server's accept
 * quiesce) ends instead of waiting forever; the close then retires the rest. */
UTEST(iouring_retire, dropped_cqe_fails_every_later_drain) {
    KlEventCtx ctx;
    ASSERT_EQ(kl_event_ctx_init(&ctx, &g_grave), 0);
    if (!(kl_internal_event_caps(&ctx.loop) & KL_EVENT_CAP_COMPLETION)) { kl_event_ctx_free(&ctx); return; }
    KlCompletionEvent evs[16];
    EXPECT_TRUE(kl_internal_comp_drain(&ctx, evs, 16, 0) >= 0);
    kl_iou_test_submit_skip_next(&ctx, -EBADR);
    EXPECT_EQ(kl_internal_comp_drain(&ctx, evs, 16, 0), -1);
    EXPECT_EQ(kl_internal_comp_drain(&ctx, evs, 16, 0), -1);   /* latched: the kernel need not repeat it */
    EXPECT_EQ(kl_internal_comp_drain(&ctx, evs, 16, 10), -1);
    kl_iou_test_retire_perturb(0, 0, 0);
    uint64_t ms = timed_ctx_free(&ctx);
    EXPECT_TRUE(ms < RETIRE_BOUND_MS);
    graves_release();
}

/* kl_event_ctx_free deletes its watchers before the close neuters the queued SQEs. With the SQ full,
 * a delete that flushed for a slot would submit every queued SQE first, against descriptors closed
 * (and reused) since. Here 1024 receives fill the SQ, their descriptor's number then names an
 * unrelated socket with data waiting, and a watcher is deleted by the free: the data must stay put. */
static void noop_watch(KlSocketHandle fd, KlEventMask m, void *ud) { (void)fd; (void)m; (void)ud; }
UTEST(iouring_retire, full_sq_watch_delete_never_submits_stale_sqes) {
    KlEventCtx ctx;
    ASSERT_EQ(kl_event_ctx_init(&ctx, &g_grave), 0);
    if (!(kl_internal_event_caps(&ctx.loop) & KL_EVENT_CAP_COMPLETION)) { kl_event_ctx_free(&ctx); return; }
    int wp[2];
    ASSERT_EQ(pipe(wp), 0);
    ASSERT_EQ(kl_watcher_add(&ctx, (KlSocketHandle)wp[0], KL_EVENT_READ, noop_watch, NULL), 0);
    KlCompletionEvent evs[16];
    ASSERT_TRUE(kl_internal_comp_drain(&ctx, evs, 16, 0) >= 0);   /* the poll is in the kernel; SQ empty */
    KlSocketHandle end, peer, u_end, u_peer;
    ASSERT_EQ(make_pair(&end, &peer, 0), 0);
    ASSERT_EQ(make_pair(&u_end, &u_peer, 0), 0);
    KlStream st; stream_init(&st, &ctx, end);
    enum { N = 1024, CAP = 64 };                        /* exactly the SQ: no post flushes */
    static char *bufs[N];
    for (int i = 0; i < N; i++) {
        bufs[i] = kl_malloc(&g_grave, CAP);
        ASSERT_TRUE(bufs[i] != NULL);
        memset(bufs[i], 0, CAP);
        ASSERT_EQ(kl_internal_comp_post_recv_raw(&st, bufs[i], CAP), 0);
    }
    ASSERT_EQ(dup2((int)u_end, (int)end), (int)end);    /* the number now names another socket */
    ASSERT_EQ(send((int)u_peer, "unrelated", 9, MSG_NOSIGNAL), 9);
    usleep(20 * 1000);
    kl_iou_test_retire_perturb(0, 0, 0);
    kl_event_ctx_free(&ctx);                            /* deletes the watcher, then closes */
    int written = 0;
    for (int i = 0; i < N; i++) {
        if (bufs[i][0] != 0) written++;
        kl_free(&g_grave, bufs[i], CAP);
    }
    char got[32];
    fcntl((int)end, F_SETFL, fcntl((int)end, F_GETFL) | O_NONBLOCK);
    ssize_t n = recv((int)end, got, sizeof got, 0);
    EXPECT_EQ(written, 0);                              /* no stale receive ran */
    EXPECT_EQ(n, (ssize_t)9);                           /* the other socket's data is still there */
    close(wp[0]); close(wp[1]);
    KlSocketHandle all[] = { end, peer, u_end, u_peer };
    for (size_t i = 0; i < sizeof all / sizeof all[0]; i++) kl_sockdef_close(all[i]);
    graves_release();
}

/* Ops posted but never submitted, whose descriptors were then closed and their numbers taken by
 * unrelated connections: the close must not submit them. The unrelated peer receives nothing, and
 * data waiting on the unrelated socket is not stolen into the receive buffer. */
UTEST(iouring_retire, unsubmitted_sqes_never_reach_reused_descriptors) {
    KlEventCtx ctx;
    ASSERT_EQ(kl_event_ctx_init(&ctx, &g_grave), 0);
    if (!(kl_internal_event_caps(&ctx.loop) & KL_EVENT_CAP_COMPLETION)) { kl_event_ctx_free(&ctx); return; }
    ctx.comp_conn_dispatch = count_dispatch;
    (void)kl_event_ctx_run(&ctx, 16, 0);              /* anything init queued is submitted */
    KlSocketHandle tx_end, tx_peer, rx_end, rx_peer, u1_end, u1_peer, u2_end, u2_peer;
    ASSERT_EQ(make_pair(&tx_end, &tx_peer, 0), 0);
    ASSERT_EQ(make_pair(&rx_end, &rx_peer, 0), 0);
    ASSERT_EQ(make_pair(&u1_end, &u1_peer, 0), 0);
    ASSERT_EQ(make_pair(&u2_end, &u2_peer, 0), 0);
    KlStream tx, rx;
    stream_init(&tx, &ctx, tx_end);
    stream_init(&rx, &ctx, rx_end);
    char *rbuf = kl_malloc(&g_grave, 256);
    ASSERT_TRUE(rbuf != NULL);
    memset(rbuf, 0, 256);
    char msg[] = "hello world!";
    KlIoVec iov = { .base = msg, .len = 12 };
    ASSERT_EQ(kl_internal_comp_post_send_raw(&tx, &iov, 1, 12), 0);    /* queued, not submitted */
    ASSERT_EQ(kl_internal_comp_post_recv_raw(&rx, rbuf, 256), 0);      /* queued, not submitted */
    /* The descriptors go away and their numbers now name unrelated connections. */
    ASSERT_EQ(dup2((int)u1_end, (int)tx_end), (int)tx_end);
    ASSERT_EQ(dup2((int)u2_end, (int)rx_end), (int)rx_end);
    ASSERT_EQ(send((int)u2_peer, "unrelated", 9, MSG_NOSIGNAL), 9);
    usleep(20 * 1000);
    kl_iou_test_retire_perturb(0, 0, 0);
    uint64_t ms = timed_ctx_free(&ctx);
    size_t total = 0, poisoned = 0;
    drain_peer(u1_peer, 200, &total, &poisoned);
    char got[32];
    fcntl((int)rx_end, F_SETFL, fcntl((int)rx_end, F_GETFL) | O_NONBLOCK);
    ssize_t n = recv((int)rx_end, got, sizeof got, 0);
    int ops, watches, normal, rounds, eintr, retained; uint64_t el;
    kl_iou_test_retire_stats(&ops, &watches, &normal, &rounds, &eintr, &retained, &el);
    EXPECT_EQ(total, (size_t)0);                     /* nothing sent to the unrelated peer */
    EXPECT_EQ(n, (ssize_t)9);                        /* its data still waits on its socket */
    EXPECT_EQ(rbuf[0], 0);                           /* and never landed in the receive buffer */
    EXPECT_EQ(ops, 2);
    EXPECT_EQ(retained, 0);
    EXPECT_TRUE(ms < RETIRE_BOUND_MS);
    kl_free(&g_grave, rbuf, 256);
    KlSocketHandle all[] = { tx_end, tx_peer, rx_end, rx_peer, u1_end, u1_peer, u2_end, u2_peer };
    for (size_t i = 0; i < sizeof all / sizeof all[0]; i++) kl_sockdef_close(all[i]);
    graves_release();
}

/* ── server-level case ───────────────────────────────────────────────── */

#define N_IDLE 4
#define N_BIG  2
#define N_FILE 2
#define BIG_LEN  (4u * 1024u * 1024u)
#define FILE_LEN (8u * 1024u * 1024u)

static KlHttpServer g_srv;
static char *g_big;
static char g_file_path[64];

static void h_ok(KlHttpRequest *q, KlHttpResponse *r, void *u) {
    (void)q; (void)u;
    kl_http_response_json(r, 200, "{\"ok\":1}", 8);
}
static void h_big(KlHttpRequest *q, KlHttpResponse *r, void *u) {
    (void)q; (void)u;
    kl_http_response_status(r, 200);
    kl_http_response_body_borrow(r, g_big, BIG_LEN);
}
static void h_file(KlHttpRequest *q, KlHttpResponse *r, void *u) {
    (void)q; (void)u;
    int fd = open(g_file_path, O_RDONLY | O_CLOEXEC);
    kl_http_response_status(r, 200);
    kl_http_response_file(r, fd, FILE_LEN);
}
static int dial(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    int rcv = 4096;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof rcv);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0) { close(fd); return -1; }
    return fd;
}

typedef struct { int fds[N_IDLE + N_BIG + N_FILE]; int ok; } ClientRig;

/* Opens the connections, leaves each in its state (idle with a posted receive, a large send blocked
 * on a full peer, a file splice in flight), then stops the server. */
static void *client_setup(void *arg) {
    ClientRig *cr = arg;
    for (int i = 0; i < N_IDLE + N_BIG + N_FILE; i++) cr->fds[i] = -1;
    int port = 0;
    for (int i = 0; i < 500 && port <= 0; i++) { port = kl_http_server_bound_port(&g_srv); usleep(2000); }
    if (port <= 0) goto out;
    for (int i = 0; i < N_IDLE + N_BIG + N_FILE; i++) {
        cr->fds[i] = dial(port);
        if (cr->fds[i] < 0) goto out;
        const char *path = i < N_IDLE ? "/" : i < N_IDLE + N_BIG ? "/big" : "/file";
        char req[96];
        int n = snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: x\r\n\r\n", path);
        if (send(cr->fds[i], req, (size_t)n, MSG_NOSIGNAL) != (ssize_t)n) goto out;
        if (i < N_IDLE) {                            /* read the small response, then stay idle */
            char buf[1024]; size_t got = 0; buf[0] = 0;
            for (int k = 0; k < 500 && !strstr(buf, "{\"ok\":1}"); k++) {
                ssize_t r = recv(cr->fds[i], buf + got, sizeof buf - 1 - got, MSG_DONTWAIT);
                if (r > 0) { got += (size_t)r; buf[got] = 0; } else usleep(2000);
            }
            if (!strstr(buf, "{\"ok\":1}")) goto out;
        }
    }
    usleep(100 * 1000);                              /* the large sends fill the socket buffers */
    cr->ok = 1;
out:
    kl_http_server_stop(&g_srv);
    return NULL;
}

/* kl_http_server_free with keep-alive connections (posted receives into their read buffers), large
 * responses blocked on a peer that does not read (posted sends from a released-on-free copy) and file
 * responses mid-splice, the ring held by a forked child. After the free the peers write and read:
 * nothing may land in released memory and nothing released may be sent. */
UTEST(iouring_retire, server_free_with_fork_holder) {
    signal(SIGPIPE, SIG_IGN);
    g_big = malloc(BIG_LEN);
    ASSERT_TRUE(g_big != NULL);
    memset(g_big, 'B', BIG_LEN);
    snprintf(g_file_path, sizeof g_file_path, "/tmp/keel_iouretire_%d.dat", (int)getpid());
    int wfd = open(g_file_path, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
    ASSERT_TRUE(wfd >= 0);
    char *chunk = malloc(1u << 20);
    memset(chunk, 'F', 1u << 20);
    for (unsigned i = 0; i < FILE_LEN / (1u << 20); i++) ASSERT_EQ(write(wfd, chunk, 1u << 20), (ssize_t)(1u << 20));
    free(chunk);
    close(wfd);

    KlHttpServerConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.port = 0;
    cfg.bind_addr = "127.0.0.1";
    cfg.max_connections = 32;
    cfg.drain_timeout_ms = 0;
    cfg.read_timeout_ms = 30000;
    cfg.alloc = &g_grave;
    ASSERT_EQ(kl_http_server_init(&g_srv, &cfg), 0);
    if (!(kl_internal_event_caps(&kl_http_server_event_ctx(&g_srv)->loop) & KL_EVENT_CAP_COMPLETION)) {
        kl_http_server_free(&g_srv); free(g_big); unlink(g_file_path); graves_release(); return;
    }
    kl_http_server_route(&g_srv, "GET", "/", h_ok, NULL, NULL);
    kl_http_server_route(&g_srv, "GET", "/big", h_big, NULL, NULL);
    kl_http_server_route(&g_srv, "GET", "/file", h_file, NULL, NULL);
    /* The run stays on this thread, which then frees the server: a thread that exits has its own
     * io_uring requests cancelled by the kernel, which would hide the defect. */
    ClientRig cr;
    memset(&cr, 0, sizeof cr);
    pthread_t th;
    ASSERT_EQ(pthread_create(&th, NULL, client_setup, &cr), 0);
    kl_http_server_run(&g_srv);
    pthread_join(th, NULL);
    ASSERT_EQ(cr.ok, 1);
    int *fds = cr.fds;

    kl_iou_test_retire_perturb(0, 0, 0);
    pid_t holder = hold_ring();
    ASSERT_TRUE(holder > 0);
    uint64_t a = kl_monotonic_ms();
    kl_http_server_free(&g_srv);
    uint64_t ms = kl_monotonic_ms() - a;

    /* Peers active after the free: requests on the idle connections, reads on the stuck ones. */
    static unsigned char buf[65536];
    size_t poisoned = 0;
    uint64_t end = kl_monotonic_ms() + 300;
    for (int i = 0; i < N_IDLE + N_BIG + N_FILE; i++)
        fcntl(fds[i], F_SETFL, fcntl(fds[i], F_GETFL) | O_NONBLOCK);
    while (kl_monotonic_ms() < end) {
        for (int i = 0; i < N_IDLE + N_BIG + N_FILE; i++) {
            if (i < N_IDLE) {
                (void)send(fds[i], "GET / HTTP/1.1\r\nHost: x\r\n\r\n", 27, MSG_NOSIGNAL);
                (void)recv(fds[i], buf, sizeof buf, 0);
                continue;
            }
            ssize_t r = recv(fds[i], buf, sizeof buf, 0);
            for (ssize_t k = 0; k < r; k++)
                if (buf[k] == POISON) poisoned++;
        }
        usleep(500);
    }
    int bad = graves_written();
    drop_holder(holder);
    int ops, watches, normal, rounds, eintr, retained; uint64_t el;
    kl_iou_test_retire_stats(&ops, &watches, &normal, &rounds, &eintr, &retained, &el);
    for (int i = 0; i < N_IDLE + N_BIG + N_FILE; i++) close(fds[i]);
    free(g_big);
    unlink(g_file_path);
    graves_release();
    if (poisoned) fprintf(stderr, "peers received %zu bytes from released memory\n", poisoned);
    EXPECT_EQ(bad, 0);
    EXPECT_EQ(poisoned, (size_t)0);
    EXPECT_EQ(retained, 0);
    EXPECT_TRUE(ops > 0);
    EXPECT_TRUE(ms < RETIRE_BOUND_MS);
}

/* ── a forked child's server free: callbacks it runs cannot post into the parent's ring ── */

static KlHttpServer g_srv2;
static KlAsyncOp g_op2;
static KlStream g_side;                 /* the child's on_cancel posts here */
static volatile int g_in_child;
static int g_child_post_rc = 1;
static void on_cancel2(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    if (!g_in_child) return;            /* the parent's own free: nothing to post */
    static char msg[] = "CHILD!";
    KlIoVec iov = { .base = msg, .len = 6 };
    g_child_post_rc = kl_internal_comp_post_send_raw(&g_side, &iov, 1, 6);
}
static void h_suspend(KlHttpRequest *q, KlHttpResponse *r, void *u) {
    (void)r; (void)u;
    memset(&g_op2, 0, sizeof g_op2);
    g_op2.on_cancel = on_cancel2;
    (void)kl_async_suspend(&g_srv2, kl_http_request_conn(q), &g_op2, NULL);
}
static void *client_suspend(void *arg) {
    int *ok = arg;
    int port = 0;
    for (int i = 0; i < 500 && port <= 0; i++) { port = kl_http_server_bound_port(&g_srv2); usleep(2000); }
    int fd = port > 0 ? dial(port) : -1;
    if (fd >= 0) {
        const char *rq = "GET /s HTTP/1.1\r\nHost: x\r\n\r\n";
        *ok = send(fd, rq, strlen(rq), MSG_NOSIGNAL) == (ssize_t)strlen(rq);
        usleep(100 * 1000);             /* the handler suspends the request */
    }
    kl_http_server_stop(&g_srv2);
    return (void *)(intptr_t)fd;
}

/* The parent queues a send (not submitted) after the fork; the child then frees the server, whose
 * on_cancel posts a send of its own. Without the teardown hook that post is written into the SQ slot
 * the child shares with the parent, over the parent's queued SQE, and the parent's next submit runs
 * the child's request. With it, the child's post is refused, and the parent's send goes out intact
 * to its own peer. */
UTEST(iouring_retire, forked_child_server_free_callback_cannot_post) {
    signal(SIGPIPE, SIG_IGN);
    KlHttpServerConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.port = 0;
    cfg.bind_addr = "127.0.0.1";
    cfg.max_connections = 8;
    cfg.drain_timeout_ms = 0;
    cfg.read_timeout_ms = 30000;
    /* No hang-up watch: removing one would reach a teardown entry of the loop before on_cancel and
     * hide whether the free's own teardown hook comes first. */
    cfg.suspended_hangup = KL_HTTP_SUSPEND_HANGUP_OFF;
    ASSERT_EQ(kl_http_server_init(&g_srv2, &cfg), 0);
    KlEventCtx *ctx = kl_http_server_event_ctx(&g_srv2);
    if (!(kl_internal_event_caps(&ctx->loop) & KL_EVENT_CAP_COMPLETION)) { kl_http_server_free(&g_srv2); return; }
    kl_http_server_route(&g_srv2, "GET", "/s", h_suspend, NULL, NULL);
    KlAllocator a = kl_allocator_default();
    KlSocketHandle side_end, side_peer, par_end, par_peer;
    ASSERT_EQ(make_pair(&side_end, &side_peer, 0), 0);
    ASSERT_EQ(make_pair(&par_end, &par_peer, 0), 0);
    memset(&g_side, 0, sizeof g_side);
    g_side.fd = side_end; g_side.ctx = ctx; g_side.alloc = &a;
    KlStream par; memset(&par, 0, sizeof par);
    par.fd = par_end; par.ctx = ctx; par.alloc = &a;

    int ok = 0;
    pthread_t th;
    ASSERT_EQ(pthread_create(&th, NULL, client_suspend, &ok), 0);
    kl_http_server_run(&g_srv2);
    void *ret = NULL;
    pthread_join(th, &ret);
    int cfd = (int)(intptr_t)ret;
    ASSERT_EQ(ok, 1);

    int go[2];
    ASSERT_EQ(pipe(go), 0);
    pid_t child = fork();
    ASSERT_TRUE(child >= 0);
    if (child == 0) {
        g_in_child = 1;
        char c;
        if (read(go[0], &c, 1) != 1) _exit(5);
        kl_http_server_free(&g_srv2);     /* runs on_cancel, which tries to post */
        _exit(g_child_post_rc == -1 ? 0 : 4);
    }
    /* Parent, after the fork: a send queued, not submitted. */
    static char pmsg[] = "PARENT";
    KlIoVec iov = { .base = pmsg, .len = 6 };
    ASSERT_EQ(kl_internal_comp_post_send_raw(&par, &iov, 1, 6), 0);
    ASSERT_EQ(write(go[1], "g", 1), 1);
    int status = 0, reaped = 0;
    for (int i = 0; i < 300 && !reaped; i++) {
        if (waitpid(child, &status, WNOHANG) == child) reaped = 1;
        else usleep(10 * 1000);
    }
    if (!reaped) { kill(child, SIGKILL); waitpid(child, &status, 0); }
    EXPECT_TRUE(reaped && WIFEXITED(status) && WEXITSTATUS(status) == 0);   /* the child's post was refused */

    /* The parent submits its queued send and goes on. */
    KlCompletionEvent evs[16];
    int wrote = 0;
    for (int i = 0; i < 50 && !wrote; i++) {
        int n = kl_internal_comp_drain(ctx, evs, 16, 20);
        if (n < 0) break;
        for (int k = 0; k < n; k++)
            if (evs[k].kind == KL_COMP_WRITE && evs[k].target == &par && evs[k].ok) wrote = 1;
    }
    EXPECT_EQ(wrote, 1);
    char got[32];
    size_t pg = 0, sg = 0;
    fcntl((int)par_peer, F_SETFL, O_NONBLOCK);
    fcntl((int)side_peer, F_SETFL, O_NONBLOCK);
    for (int i = 0; i < 50 && pg < 6; i++) {
        ssize_t r = recv((int)par_peer, got + pg, sizeof got - pg, 0);
        if (r > 0) pg += (size_t)r; else usleep(5000);
    }
    EXPECT_EQ(pg, (size_t)6);
    EXPECT_EQ(memcmp(got, "PARENT", 6), 0);           /* the parent's bytes, to the parent's peer */
    usleep(50 * 1000);
    ssize_t sr = recv((int)side_peer, got, sizeof got, 0);
    sg = sr > 0 ? (size_t)sr : 0;
    EXPECT_EQ(sg, (size_t)0);                          /* nothing on the child's target */

    if (wrote) kl_http_server_free(&g_srv2);           /* the owner's teardown, as before */
    if (cfd >= 0) close(cfd);
    close(go[0]); close(go[1]);
    KlSocketHandle all[] = { side_end, side_peer, par_end, par_peer };
    for (size_t i = 0; i < sizeof all / sizeof all[0]; i++) kl_sockdef_close(all[i]);
}

/* The hook in the owning process drops nothing: a request queued before it is still submitted by
 * the next drain and delivered; requests posted after it run as usual; calling it again, with NULL,
 * or after the free, is harmless. */
static int g_writes2, g_write_ok2;
static void rw_dispatch(struct KlEventCtx *ctx, const void *evp) {
    read_dispatch(ctx, evp);
    const KlCompletionEvent *ev = evp;
    if (ev->kind == KL_COMP_WRITE) { g_writes2++; g_write_ok2 = ev->ok; }
}
static size_t recv_exact(KlSocketHandle fd, char *buf, size_t want) {
    size_t got = 0;
    for (int i = 0; i < 100 && got < want; i++) {
        ssize_t n = recv((int)fd, buf + got, want - got, 0);
        if (n > 0) got += (size_t)n; else usleep(5000);
    }
    return got;
}
UTEST(iouring_retire, teardown_begin_in_the_owner) {
    kl_event_ctx_teardown_begin(NULL);
    Rig r;
    int rc = rig_open(&r, 0);
    if (rc == 1) { kl_event_ctx_free(&r.ctx); return; }
    ASSERT_EQ(rc, 0);
    r.ctx.comp_conn_dispatch = rw_dispatch;
    g_writes2 = 0; g_write_ok2 = -1;
    KlStream tx; stream_init(&tx, &r.ctx, r.rx_end);
    static char msg[] = "queued";
    KlIoVec iov = { .base = msg, .len = 6 };
    ASSERT_EQ(kl_internal_comp_post_send_raw(&tx, &iov, 1, 6), 0);      /* queued, not submitted */
    kl_event_ctx_teardown_begin(&r.ctx);
    kl_event_ctx_teardown_begin(&r.ctx);
    for (int i = 0; i < 50 && g_writes2 == 0; i++) (void)kl_event_ctx_run(&r.ctx, 16, 20);
    EXPECT_EQ(g_write_ok2, 1);                                  /* still submitted, and sent */
    char got[16];
    fcntl((int)r.rx_peer, F_SETFL, O_NONBLOCK);
    EXPECT_EQ(recv_exact(r.rx_peer, got, 6), (size_t)6);
    EXPECT_EQ(memcmp(got, "queued", 6), 0);
    /* A post after it runs as usual. */
    g_writes2 = 0; g_write_ok2 = -1;
    static char msg2[] = "after!";
    KlIoVec iov2 = { .base = msg2, .len = 6 };
    ASSERT_EQ(kl_internal_comp_post_send_raw(&tx, &iov2, 1, 6), 0);
    for (int i = 0; i < 50 && g_writes2 == 0; i++) (void)kl_event_ctx_run(&r.ctx, 16, 20);
    EXPECT_EQ(g_write_ok2, 1);
    EXPECT_EQ(recv_exact(r.rx_peer, got, 6), (size_t)6);
    EXPECT_EQ(memcmp(got, "after!", 6), 0);
    kl_event_ctx_free(&r.ctx);
    kl_event_ctx_teardown_begin(&r.ctx);                        /* after the free: does nothing */
    kl_free(&g_grave, r.rx_buf, r.rx_cap);
    r.rx_buf = NULL;
    rig_close_fds(&r);
}

/* A handler builds its response and stops the server; main frees the server as soon as the run
 * returns. The response was queued in the run's last tick: the free must still deliver it. */
static KlHttpServer g_srv3;
static void h_quit(KlHttpRequest *q, KlHttpResponse *r, void *u) {
    (void)q; (void)u;
    kl_http_response_json(r, 200, "{\"bye\":1}", 9);
    kl_http_server_stop(&g_srv3);
}
typedef struct { int got_body; } QuitClient;
static void *client_quit(void *arg) {
    QuitClient *qc = arg;
    int port = 0;
    for (int i = 0; i < 500 && port <= 0; i++) { port = kl_http_server_bound_port(&g_srv3); usleep(2000); }
    int fd = port > 0 ? dial(port) : -1;
    if (fd < 0) { kl_http_server_stop(&g_srv3); return NULL; }
    const char *rq = "GET /quit HTTP/1.1\r\nHost: x\r\n\r\n";
    if (send(fd, rq, strlen(rq), MSG_NOSIGNAL) != (ssize_t)strlen(rq)) { close(fd); return NULL; }
    struct timeval tv = { 2, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    char buf[1024]; size_t got = 0; buf[0] = 0;
    for (;;) {
        ssize_t n = recv(fd, buf + got, sizeof buf - 1 - got, 0);
        if (n <= 0) break;
        got += (size_t)n; buf[got] = 0;
        if (strstr(buf, "{\"bye\":1}")) break;
    }
    qc->got_body = strstr(buf, "{\"bye\":1}") != NULL;
    close(fd);
    return NULL;
}
UTEST(iouring_retire, final_response_survives_server_free) {
    signal(SIGPIPE, SIG_IGN);
    KlHttpServerConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.port = 0;
    cfg.bind_addr = "127.0.0.1";
    ASSERT_EQ(kl_http_server_init(&g_srv3, &cfg), 0);
    kl_http_server_route(&g_srv3, "GET", "/quit", h_quit, NULL, NULL);
    QuitClient qc = { 0 };
    pthread_t th;
    ASSERT_EQ(pthread_create(&th, NULL, client_quit, &qc), 0);
    kl_http_server_run(&g_srv3);
    kl_http_server_free(&g_srv3);                     /* at once, as the probe's main did */
    pthread_join(th, NULL);
    EXPECT_EQ(qc.got_body, 1);
}

/* A cancel queued before teardown begins is kept: it names a request, not a descriptor, and the
 * request it targets (a receive already in the kernel) still completes, as cancelled. */
UTEST(iouring_retire, teardown_begin_keeps_queued_cancels) {
    Rig r;
    int rc = rig_open(&r, 0);
    if (rc == 1) { kl_event_ctx_free(&r.ctx); return; }
    ASSERT_EQ(rc, 0);
    r.ctx.comp_conn_dispatch = read_dispatch;
    g_reads = g_read_ok = g_read_bytes = 0;
    kl_internal_comp_cancel(&r.ctx, r.rx_end);                 /* queued, not submitted */
    kl_event_ctx_teardown_begin(&r.ctx);
    for (int i = 0; i < 50 && g_reads == 0; i++) (void)kl_event_ctx_run(&r.ctx, 16, 20);
    EXPECT_EQ(g_reads, 1);                             /* the receive ended: its cancel ran */
    EXPECT_EQ(g_read_ok, 0);
    kl_event_ctx_free(&r.ctx);
    kl_free(&g_grave, r.rx_buf, r.rx_cap);
    r.rx_buf = NULL;
    rig_close_fds(&r);
}

/* ── a cancelled op's unsubmitted request never runs ─────────────────── */

/* A caller may close a descriptor as soon as kl_internal_comp_cancel returns (the async client drops a
 * connect attempt so): a request of the op still queued in the SQ, with its cancel queued behind it,
 * is submitted only afterwards, by the next drain or by a teardown flush, when the number may name
 * another socket. The cancel turns it into a NOP, so the op completes as cancelled without running. */
#define CANCEL_ITERS 200

static void unix_test_path(char *path, size_t cap, char *url, size_t ucap, const char *name) {
    snprintf(path, cap, "./keel-%ld-%s.sock", (long)getpid(), name);
    char enc[160]; size_t o = 0;
    for (const char *c = path; *c && o + 4 < sizeof enc; c++) {
        unsigned char ch = (unsigned char)*c;
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
            ch == '-' || ch == '_' || ch == '.')
            enc[o++] = (char)ch;
        else
            o += (size_t)snprintf(enc + o, sizeof enc - o, "%%%02X", ch);
    }
    enc[o] = 0;
    snprintf(url, ucap, "http+unix://%s/x", enc);
}
static int unix_listen(const char *path) {
    unlink(path);
    int l = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (l < 0) return -1;
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
    if (bind(l, (struct sockaddr *)&a, sizeof a) < 0 || listen(l, 64) < 0) { close(l); return -1; }
    fcntl(l, F_SETFL, fcntl(l, F_GETFL) | O_NONBLOCK);
    return l;
}
/* The number the next descriptor will get (the lowest free one). */
static int next_fd(void) {
    int n = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (n >= 0) close(n);
    return n;
}
static int is_unix_stream(int fd) {
    int dom = 0, ty = 0;
    socklen_t l1 = sizeof dom, l2 = sizeof ty;
    return getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &dom, &l1) == 0 && dom == AF_UNIX &&
           getsockopt(fd, SOL_SOCKET, SO_TYPE, &ty, &l2) == 0 && ty == SOCK_STREAM;
}
/* An unrelated, unconnected AF_UNIX stream socket on number `n` (closed beforehand). */
static int unrelated_at(int n) {
    if (fcntl(n, F_GETFD) != -1) return -1;            /* still open: not reused, a test error */
    int u = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (u < 0) return -1;
    if (u != n) {
        if (dup2(u, n) != n) { close(u); return -1; }
        close(u);
    }
    return n;
}
static int is_connected(int fd) {
    struct sockaddr_un a;
    socklen_t l = sizeof a;
    return getpeername(fd, (struct sockaddr *)&a, &l) == 0;
}
static int drain_accepts(int lis) {
    int n = 0, a;
    while ((a = accept(lis, NULL, NULL)) >= 0) { close(a); n++; }
    return n;
}
static void noop_done(KlHttpClient *c, void *ud) { (void)c; (void)ud; }

/* The async client posts its connect and is freed in the same tick (cancel, then close); the number
 * then names an unrelated socket, and the loop runs on. */
UTEST(iouring_retire, cancelled_connect_never_runs_on_a_reused_descriptor) {
    signal(SIGPIPE, SIG_IGN);
    KlAllocator a = kl_allocator_default();
    KlEventCtx ctx;
    ASSERT_EQ(kl_event_ctx_init(&ctx, &a), 0);
    if (!(kl_internal_event_caps(&ctx.loop) & KL_EVENT_CAP_COMPLETION)) { kl_event_ctx_free(&ctx); return; }
    char path[96], url[256];
    unix_test_path(path, sizeof path, url, sizeof url, "iouc");
    int lis = unix_listen(path);
    ASSERT_TRUE(lis >= 0);
    int stale_connects = 0, stale_accepts = 0, setup_bad = 0;
    for (int it = 0; it < CANCEL_ITERS; it++) {
        (void)kl_event_ctx_run(&ctx, 16, 0);           /* the SQ starts empty */
        int n = next_fd();
        KlHttpClient *c = kl_http_client_start(&ctx, &a, NULL, "GET", url, NULL, 0, NULL, 0,
                                               noop_done, NULL);
        if (!c || !is_unix_stream(n)) { setup_bad++; if (c) kl_http_client_free(c); continue; }
        kl_http_client_free(c);                         /* kl_internal_comp_cancel, then the close */
        int u = unrelated_at(n);
        if (u < 0) { setup_bad++; continue; }
        for (int k = 0; k < 4; k++) (void)kl_event_ctx_run(&ctx, 16, 2);
        if (is_connected(u)) stale_connects++;
        stale_accepts += drain_accepts(lis);
        close(u);
    }
    if (stale_connects || stale_accepts)
        fprintf(stderr, "stale connects %d, stale accepts %d of %d\n",
                stale_connects, stale_accepts, CANCEL_ITERS);
    EXPECT_EQ(setup_bad, 0);
    EXPECT_EQ(stale_connects, 0);                       /* the unrelated socket was never connected */
    EXPECT_EQ(stale_accepts, 0);                        /* and nothing reached the listener */
    kl_event_ctx_free(&ctx);
    close(lis);
    unlink(path);
}

/* The datagram cancel: a send and a receive posted on a UDP socket, both cancelled in the same tick,
 * the socket closed and its number taken by an unrelated bound socket with a datagram waiting. */
static int udp_bound(KlSockAddr *bound, struct sockaddr_in *native) {
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t l = sizeof a;
    if (bind(s, (struct sockaddr *)&a, sizeof a) < 0 || getsockname(s, (struct sockaddr *)&a, &l) < 0) {
        close(s); return -1;
    }
    fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK);
    if (native) *native = a;
    if (bound) {
        uint8_t lo[4] = { 127, 0, 0, 1 };
        kl_sockaddr_from_ipv4(bound, lo, ntohs(a.sin_port));
    }
    return s;
}
UTEST(iouring_retire, cancelled_datagram_ops_never_run_on_a_reused_descriptor) {
    KlAllocator a = kl_allocator_default();
    KlEventCtx ctx;
    ASSERT_EQ(kl_event_ctx_init(&ctx, &a), 0);
    if (!(kl_internal_event_caps(&ctx.loop) & KL_EVENT_CAP_COMPLETION)) { kl_event_ctx_free(&ctx); return; }
    if (!kl_internal_comp_dgram_available(&ctx)) { kl_event_ctx_free(&ctx); return; }
    KlSockAddr raddr;
    struct sockaddr_in unat;
    int recvr = udp_bound(&raddr, NULL);                     /* the stale send's destination */
    ASSERT_TRUE(recvr >= 0);
    int sent_stale = 0, stolen = 0, buf_written = 0, unfinished = 0, setup_bad = 0, completed_ok = 0;
    static char rbuf[256];
    for (int it = 0; it < CANCEL_ITERS; it++) {
        KlCompletionEvent evs[16];
        (void)kl_internal_comp_drain(&ctx, evs, 16, 0);
        int s = udp_bound(NULL, NULL);
        int u = udp_bound(NULL, &unat);
        if (s < 0 || u < 0) { setup_bad++; if (s >= 0) close(s); if (u >= 0) close(u); continue; }
        KlCompLife *life = kl_internal_comp_life_create(&a, &ctx, NULL, NULL, NULL);
        if (!life) { setup_bad++; close(s); close(u); continue; }
        memset(rbuf, 0, sizeof rbuf);
        kl_internal_comp_life_retain(life);
        KlDgramRecvOp rop = { .fd = (KlSocketHandle)s, .buf = rbuf, .cap = sizeof rbuf,
                              .capture = 0, .life = life };
        if (kl_internal_comp_post_dgram_recv(&ctx, &rop) != 0) { kl_internal_comp_life_release(life); setup_bad++; }
        kl_internal_comp_life_retain(life);
        KlDgramSendOp sop = { .fd = (KlSocketHandle)s, .data = "STALE", .len = 5, .dest = &raddr,
                              .src = NULL, .tos = -1, .life = life };
        if (kl_internal_comp_post_dgram_send(&ctx, &sop) != 0) { kl_internal_comp_life_release(life); setup_bad++; }
        (void)kl_internal_comp_cancel_dgram(&ctx, life, KL_DGRAM_OP_SEND);
        (void)kl_internal_comp_cancel_dgram(&ctx, life, KL_DGRAM_OP_RECV);
        close(s);
        if (dup2(u, s) != s) setup_bad++;              /* the number now names the unrelated socket */
        close(u);
        int snd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (sendto(snd, "UNRELATED", 9, 0, (struct sockaddr *)&unat, sizeof unat) != 9) setup_bad++;
        close(snd);
        usleep(1000);
        int seen = 0;
        for (int k = 0; k < 50 && seen < 2; k++) {
            int n = kl_internal_comp_drain(&ctx, evs, 16, 5);
            if (n < 0) break;
            for (int e = 0; e < n; e++)
                if (evs[e].kind == KL_COMP_DGRAM_SEND || evs[e].kind == KL_COMP_DGRAM_RECV) {
                    seen++;
                    completed_ok += evs[e].ok;
                    if (evs[e].life && !evs[e].retain_life) kl_internal_comp_life_release(evs[e].life);
                }
        }
        if (seen < 2) unfinished++;
        if (rbuf[0] != 0) buf_written++;
        char got[32];
        if (recv(recvr, got, sizeof got, MSG_DONTWAIT) > 0) sent_stale++;
        while (recv(recvr, got, sizeof got, MSG_DONTWAIT) > 0) { }
        if (recv(s, got, sizeof got, MSG_DONTWAIT) != 9) stolen++;   /* its datagram still waits */
        close(s);
        kl_internal_comp_life_release(life);                     /* the owner reference */
    }
    if (sent_stale || stolen || buf_written)
        fprintf(stderr, "stale sends %d, stolen %d, buffer written %d of %d\n",
                sent_stale, stolen, buf_written, CANCEL_ITERS);
    EXPECT_EQ(setup_bad, 0);
    EXPECT_EQ(unfinished, 0);                           /* both ops completed (as cancelled) */
    EXPECT_EQ(completed_ok, 0);                         /* neither reported success */
    EXPECT_EQ(sent_stale, 0);
    EXPECT_EQ(stolen, 0);
    EXPECT_EQ(buf_written, 0);
    close(recvr);
    kl_event_ctx_free(&ctx);
}

/* The teardown variant: the client is started and freed inside an on_cancel that kl_http_server_free
 * runs; the accept shutdown that follows submits the queue. */
static KlHttpServer g_srv4;
static KlAsyncOp g_op4;
static volatile int g_susp4;
static char g_url4[256];
static int g_n4 = -1, g_u4 = -1, g_bad4;
static void on_cancel4(KlAsyncOp *op, void *ud) {
    (void)op; (void)ud;
    KlAllocator a = kl_allocator_default();
    g_n4 = next_fd();
    KlHttpClient *c = kl_http_client_start(kl_http_server_event_ctx(&g_srv4), &a, NULL, "GET",
                                           g_url4, NULL, 0, NULL, 0, noop_done, NULL);
    if (!c || !is_unix_stream(g_n4)) { g_bad4++; if (c) kl_http_client_free(c); return; }
    kl_http_client_free(c);                             /* kl_internal_comp_cancel, then the close */
    g_u4 = unrelated_at(g_n4);
    if (g_u4 < 0) g_bad4++;
}
static void h_suspend4(KlHttpRequest *q, KlHttpResponse *r, void *u) {
    (void)r; (void)u;
    memset(&g_op4, 0, sizeof g_op4);
    g_op4.on_cancel = on_cancel4;
    if (kl_async_suspend(&g_srv4, kl_http_request_conn(q), &g_op4, NULL) == 0) g_susp4 = 1;
}
static void *client_suspend4(void *arg) {
    int *fdp = arg;
    int port = 0;
    for (int i = 0; i < 500 && port <= 0; i++) { port = kl_http_server_bound_port(&g_srv4); usleep(1000); }
    int fd = port > 0 ? dial(port) : -1;
    if (fd >= 0) {
        const char *rq = "GET /s HTTP/1.1\r\nHost: x\r\n\r\n";
        if (send(fd, rq, strlen(rq), MSG_NOSIGNAL) == (ssize_t)strlen(rq))
            for (int i = 0; i < 2000 && !g_susp4; i++) usleep(1000);
    }
    *fdp = fd;
    kl_http_server_stop(&g_srv4);
    return NULL;
}
UTEST(iouring_retire, cancelled_connect_in_server_free_on_cancel_never_runs) {
    signal(SIGPIPE, SIG_IGN);
    char path[96];
    unix_test_path(path, sizeof path, g_url4, sizeof g_url4, "iouf");
    int lis = unix_listen(path);
    ASSERT_TRUE(lis >= 0);
    int stale_connects = 0, stale_accepts = 0, setup_bad = 0, ran = 0;
    for (int it = 0; it < CANCEL_ITERS; it++) {
        KlHttpServerConfig cfg;
        memset(&cfg, 0, sizeof cfg);
        cfg.port = 0;
        cfg.bind_addr = "127.0.0.1";
        cfg.max_connections = 8;
        cfg.drain_timeout_ms = 0;
        cfg.read_timeout_ms = 30000;
        cfg.suspended_hangup = KL_HTTP_SUSPEND_HANGUP_OFF;
        if (kl_http_server_init(&g_srv4, &cfg) != 0) { setup_bad++; break; }
        if (!(kl_internal_event_caps(&kl_http_server_event_ctx(&g_srv4)->loop) & KL_EVENT_CAP_COMPLETION)) {
            kl_http_server_free(&g_srv4);
            break;
        }
        kl_http_server_route(&g_srv4, "GET", "/s", h_suspend4, NULL, NULL);
        g_susp4 = 0; g_n4 = g_u4 = -1; g_bad4 = 0;
        int cfd = -1;
        pthread_t th;
        if (pthread_create(&th, NULL, client_suspend4, &cfd) != 0) {
            kl_http_server_free(&g_srv4); setup_bad++; break;
        }
        kl_http_server_run(&g_srv4);
        pthread_join(th, NULL);
        if (!g_susp4) setup_bad++;
        kl_http_server_free(&g_srv4);                   /* on_cancel4, then the accept shutdown */
        ran++;
        setup_bad += g_bad4;
        if (g_u4 >= 0) {
            usleep(1000);
            if (is_connected(g_u4)) stale_connects++;
            close(g_u4);
        } else if (g_susp4) {
            setup_bad++;
        }
        stale_accepts += drain_accepts(lis);
        if (cfd >= 0) close(cfd);
    }
    if (stale_connects || stale_accepts)
        fprintf(stderr, "stale connects %d, stale accepts %d of %d\n", stale_connects, stale_accepts, ran);
    EXPECT_EQ(setup_bad, 0);
    EXPECT_EQ(stale_connects, 0);
    EXPECT_EQ(stale_accepts, 0);
    close(lis);
    unlink(path);
}

/* A cancel that finds its op's request still in the submission queue: that request is never
 * submitted. It becomes a NOP that keeps the op's user_data, so the op still completes, as cancelled,
 * and nothing it names (a descriptor, an address, a buffer) is used. Checked at the backend for a
 * connect, a receive and a send, each cancelled in the tick it was posted. */
static int g_ub_reads, g_ub_writes, g_ub_ok;
static void ub_dispatch(struct KlEventCtx *ctx, const void *evp) {
    (void)ctx;
    const KlCompletionEvent *ev = evp;
    if (ev->kind == KL_COMP_READ) g_ub_reads++;
    else if (ev->kind == KL_COMP_WRITE) g_ub_writes++;
    else return;
    g_ub_ok += ev->ok;
}
UTEST(iouring_retire, cancel_never_submits_the_ops_queued_request) {
    signal(SIGPIPE, SIG_IGN);
    KlAllocator a = kl_allocator_default();
    KlEventCtx ctx;
    ASSERT_EQ(kl_event_ctx_init(&ctx, &a), 0);
    if (!(kl_internal_event_caps(&ctx.loop) & KL_EVENT_CAP_COMPLETION)) { kl_event_ctx_free(&ctx); return; }
    ctx.comp_conn_dispatch = ub_dispatch;
    g_ub_reads = g_ub_writes = g_ub_ok = 0;
    (void)kl_event_ctx_run(&ctx, 16, 0);
    ASSERT_EQ(kl_iou_test_unconsumed(&ctx, -1), 0);

    /* A connect to a listening socket. */
    KlSocketHandle lis = kl_sockdef_socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_TRUE(kl_handle_valid(lis));
    uint8_t lo[4] = { 127, 0, 0, 1 };
    KlSockAddr addr, bound;
    kl_sockaddr_from_ipv4(&addr, lo, 0);
    ASSERT_EQ(kl_sockdef_bind(lis, &addr), 0);
    ASSERT_EQ(kl_sockdef_listen(lis, 8), 0);
    ASSERT_EQ(kl_sockdef_get_local_addr(lis, &bound), 0);
    KlSocketHandle cs = kl_sockdef_socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_TRUE(kl_handle_valid(cs));
    ASSERT_EQ(kl_internal_comp_post_connect(&ctx, cs, &bound, NULL), 0);
    EXPECT_EQ(kl_iou_test_unconsumed(&ctx, IORING_OP_CONNECT), 1);
    kl_internal_comp_cancel(&ctx, cs);
    EXPECT_EQ(kl_iou_test_unconsumed(&ctx, IORING_OP_CONNECT), 0);
    EXPECT_EQ(kl_iou_test_unconsumed(&ctx, -1), 0);

    /* A receive on a socket nothing is sent to, and a send of a payload. */
    KlSocketHandle re, rp, se, sp;
    ASSERT_EQ(make_pair(&re, &rp, 0), 0);
    ASSERT_EQ(make_pair(&se, &sp, 0), 0);
    KlStream rs, ss;
    memset(&rs, 0, sizeof rs); rs.fd = re; rs.ctx = &ctx; rs.alloc = &a;
    memset(&ss, 0, sizeof ss); ss.fd = se; ss.ctx = &ctx; ss.alloc = &a;
    static char rbuf[64];
    memset(rbuf, 0, sizeof rbuf);
    ASSERT_EQ(kl_internal_comp_post_recv_raw(&rs, rbuf, sizeof rbuf), 0);
    static char data[] = "QUEUED";
    KlIoVec iov = { .base = data, .len = sizeof data - 1 };
    ASSERT_EQ(kl_internal_comp_post_send_raw(&ss, &iov, 1, iov.len), 0);
    EXPECT_EQ(kl_iou_test_unconsumed(&ctx, -1), 2);
    kl_internal_comp_cancel(&ctx, re);
    kl_internal_comp_cancel(&ctx, se);
    EXPECT_EQ(kl_iou_test_unconsumed(&ctx, -1), 0);   /* only NOPs and the cancels are left */

    uint64_t end = kl_monotonic_ms() + 500;
    while ((g_ub_reads < 1 || g_ub_writes < 1) && kl_monotonic_ms() < end)
        (void)kl_event_ctx_run(&ctx, 16, 5);
    for (int i = 0; i < 4; i++) (void)kl_event_ctx_run(&ctx, 16, 2);
    EXPECT_EQ(g_ub_reads, 1);                          /* each op completed */
    EXPECT_EQ(g_ub_writes, 1);
    EXPECT_EQ(g_ub_ok, 0);                             /* as cancelled */

    /* Nothing reached the kernel: no connection was made, nothing was sent, nothing was received. */
    struct sockaddr_storage pa;
    socklen_t pl = sizeof pa;
    EXPECT_NE(getpeername((int)cs, (struct sockaddr *)&pa, &pl), 0);
    fcntl((int)lis, F_SETFL, fcntl((int)lis, F_GETFL) | O_NONBLOCK);
    int acc = accept((int)lis, NULL, NULL);
    EXPECT_LT(acc, 0);
    if (acc >= 0) close(acc);
    char got[16];
    EXPECT_LT(recv((int)sp, got, sizeof got, MSG_DONTWAIT), 1);
    ASSERT_EQ(send((int)rp, "LATE", 4, MSG_NOSIGNAL), 4);
    usleep(20000);
    for (int i = 0; i < 4; i++) (void)kl_event_ctx_run(&ctx, 16, 2);
    EXPECT_EQ(rbuf[0], 0);                             /* the receive buffer was never written */
    EXPECT_EQ(recv((int)re, got, sizeof got, MSG_DONTWAIT), 4);   /* the data still waits */

    kl_event_ctx_free(&ctx);
    kl_sockdef_close(cs); kl_sockdef_close(lis);
    kl_sockdef_close(re); kl_sockdef_close(rp); kl_sockdef_close(se); kl_sockdef_close(sp);
}

/* The same, in each order a cancel can meet its op's queued request: the cancel finds an SQE for
 * itself; the cancel finds none (it is recorded and posted by the next drain); and the cancel finds
 * the submission queue full, so taking its SQE submits the queue first. In each, the request is never
 * submitted, nothing reaches the peer, and the loop goes on. */
static int ord_listener(KlSocketHandle *lis, KlSockAddr *bound) {
    *lis = kl_sockdef_socket(AF_INET, SOCK_STREAM, 0);
    if (!kl_handle_valid(*lis)) return -1;
    uint8_t lo[4] = { 127, 0, 0, 1 };
    KlSockAddr addr;
    kl_sockaddr_from_ipv4(&addr, lo, 0);
    if (kl_sockdef_bind(*lis, &addr) < 0 || kl_sockdef_listen(*lis, 64) < 0 ||
        kl_sockdef_get_local_addr(*lis, bound) < 0)
        return -1;
    fcntl((int)*lis, F_SETFL, fcntl((int)*lis, F_GETFL) | O_NONBLOCK);
    return 0;
}
static int ord_reached(KlSocketHandle lis, KlSocketHandle cs) {
    struct sockaddr_storage pa;
    socklen_t pl = sizeof pa;
    int n = getpeername((int)cs, (struct sockaddr *)&pa, &pl) == 0;
    int acc;
    while ((acc = accept((int)lis, NULL, NULL)) >= 0) { n++; close(acc); }
    return n;
}
UTEST(iouring_retire, queued_request_stays_unsubmitted_in_every_cancel_ordering) {
    signal(SIGPIPE, SIG_IGN);
    KlAllocator a = kl_allocator_default();
    KlEventCtx ctx;
    ASSERT_EQ(kl_event_ctx_init(&ctx, &a), 0);
    if (!(kl_internal_event_caps(&ctx.loop) & KL_EVENT_CAP_COMPLETION)) { kl_event_ctx_free(&ctx); return; }
    ctx.comp_conn_dispatch = ub_dispatch;
    KlSocketHandle lis1, lis2, lis3;                 /* one listener per ordering */
    KlSockAddr b1, b2, b3;
    ASSERT_EQ(ord_listener(&lis1, &b1), 0);
    ASSERT_EQ(ord_listener(&lis2, &b2), 0);
    ASSERT_EQ(ord_listener(&lis3, &b3), 0);

    /* 1. The cancel finds an SQE: it is queued in the same batch the request would have gone in. */
    (void)kl_event_ctx_run(&ctx, 16, 0);
    KlSocketHandle c1 = kl_sockdef_socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_EQ(kl_internal_comp_post_connect(&ctx, c1, &b1, NULL), 0);
    kl_internal_comp_cancel(&ctx, c1);
    EXPECT_EQ(kl_iou_test_unconsumed(&ctx, IORING_OP_CONNECT), 0);
    EXPECT_EQ(kl_iou_test_unconsumed(&ctx, IORING_OP_ASYNC_CANCEL), 1);

    /* 2. The cancel finds no SQE: nothing is queued for it now, and the request is still never
     * submitted, neither by the drain that posts the cancel nor later. */
    (void)kl_event_ctx_run(&ctx, 16, 0);
    KlSocketHandle c2 = kl_sockdef_socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_EQ(kl_internal_comp_post_connect(&ctx, c2, &b2, NULL), 0);
    kl_iou_test_fail_next_sqe(&ctx, 1);
    kl_internal_comp_cancel(&ctx, c2);
    EXPECT_EQ(kl_iou_test_unconsumed(&ctx, IORING_OP_CONNECT), 0);
    EXPECT_EQ(kl_iou_test_unconsumed(&ctx, IORING_OP_ASYNC_CANCEL), 0);

    /* 3. The cancel finds the queue full: taking its SQE submits what is queued first. */
    (void)kl_event_ctx_run(&ctx, 16, 0);
    KlSocketHandle re, rp;
    ASSERT_EQ(make_pair(&re, &rp, 0), 0);
    KlStream rs;
    memset(&rs, 0, sizeof rs); rs.fd = re; rs.ctx = &ctx; rs.alloc = &a;
    KlSocketHandle c3 = kl_sockdef_socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_EQ(kl_internal_comp_post_connect(&ctx, c3, &b3, NULL), 0);
    static char fill[2048][8];
    int filled = 0;
    while (filled < 2048 && kl_iou_test_unconsumed(&ctx, -1) < 1024) {
        ASSERT_EQ(kl_internal_comp_post_recv_raw(&rs, fill[filled], sizeof fill[filled]), 0);
        filled++;
    }
    EXPECT_EQ(kl_iou_test_unconsumed(&ctx, -1), 1024);   /* the queue is full */
    kl_internal_comp_cancel(&ctx, c3);
    EXPECT_EQ(kl_iou_test_unconsumed(&ctx, IORING_OP_CONNECT), 0);
    EXPECT_LT(kl_iou_test_unconsumed(&ctx, -1), 1024);  /* the queue was submitted to make room */

    for (int i = 0; i < 20; i++) (void)kl_event_ctx_run(&ctx, 64, 2);
    EXPECT_EQ(kl_iou_test_unconsumed(&ctx, IORING_OP_CONNECT), 0);
    EXPECT_EQ(ord_reached(lis1, c1), 0);
    EXPECT_EQ(ord_reached(lis2, c2), 0);
    EXPECT_EQ(ord_reached(lis3, c3), 0);

    kl_internal_comp_cancel(&ctx, re);
    for (int i = 0; i < 20; i++) (void)kl_event_ctx_run(&ctx, 64, 2);
    kl_event_ctx_free(&ctx);
    kl_sockdef_close(c1); kl_sockdef_close(c2); kl_sockdef_close(c3);
    kl_sockdef_close(re); kl_sockdef_close(rp);
    kl_sockdef_close(lis1); kl_sockdef_close(lis2); kl_sockdef_close(lis3);
}

/* A cancelled op whose request never ran completes as failed, whatever the request that replaced it
 * would otherwise report: an accept hands out no descriptor, and a datagram receive and send report
 * no success. */
static int cf_udp(KlSockAddr *bound) {
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0) return -1;
    struct sockaddr_in in;
    memset(&in, 0, sizeof in);
    in.sin_family = AF_INET;
    in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t l = sizeof in;
    if (bind(s, (struct sockaddr *)&in, sizeof in) < 0 ||
        getsockname(s, (struct sockaddr *)&in, &l) < 0) { close(s); return -1; }
    fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK);
    uint8_t lo[4] = { 127, 0, 0, 1 };
    kl_sockaddr_from_ipv4(bound, lo, ntohs(in.sin_port));
    return s;
}
UTEST(iouring_retire, cancelled_unsubmitted_ops_complete_as_failed) {
    KlAllocator a = kl_allocator_default();
    KlEventCtx ctx;
    ASSERT_EQ(kl_event_ctx_init(&ctx, &a), 0);
    if (!(kl_internal_event_caps(&ctx.loop) & KL_EVENT_CAP_COMPLETION)) { kl_event_ctx_free(&ctx); return; }
    KlCompletionEvent evs[16];
    (void)kl_internal_comp_drain(&ctx, evs, 16, 0);

    /* An accept on a listening socket. */
    KlSocketHandle lis = kl_sockdef_socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_TRUE(kl_handle_valid(lis));
    uint8_t lo[4] = { 127, 0, 0, 1 };
    KlSockAddr addr;
    kl_sockaddr_from_ipv4(&addr, lo, 0);
    ASSERT_EQ(kl_sockdef_bind(lis, &addr), 0);
    ASSERT_EQ(kl_sockdef_listen(lis, 8), 0);
    ASSERT_TRUE(kl_internal_comp_prime_accepts_raw(&ctx, lis) >= 0);
    ASSERT_EQ(kl_internal_comp_post_accept_raw(&ctx), 0);
    EXPECT_EQ(kl_iou_test_unconsumed(&ctx, IORING_OP_ACCEPT), 1);
    kl_internal_comp_cancel(&ctx, lis);
    EXPECT_EQ(kl_iou_test_unconsumed(&ctx, IORING_OP_ACCEPT), 0);
    int accepts = 0, accept_ok = 0;
    for (int k = 0; k < 20 && !accepts; k++) {
        int n = kl_internal_comp_drain(&ctx, evs, 16, 5);
        for (int e = 0; e < n; e++)
            if (evs[e].kind == KL_COMP_ACCEPT) { accepts++; accept_ok += evs[e].ok; }
    }
    EXPECT_EQ(accepts, 1);                             /* it completed */
    EXPECT_EQ(accept_ok, 0);                           /* as failed: no descriptor handed out */

    /* A datagram receive and send on one socket. */
    if (kl_internal_comp_dgram_available(&ctx)) {
        KlSockAddr self;
        int s = cf_udp(&self);
        ASSERT_TRUE(s >= 0);
        KlCompLife *life = kl_internal_comp_life_create(&a, &ctx, NULL, NULL, NULL);
        ASSERT_TRUE(life != NULL);
        static char rbuf[64];
        memset(rbuf, 0, sizeof rbuf);
        kl_internal_comp_life_retain(life);
        KlDgramRecvOp rop = { .fd = (KlSocketHandle)s, .buf = rbuf, .cap = sizeof rbuf,
                              .capture = 0, .life = life };
        ASSERT_EQ(kl_internal_comp_post_dgram_recv(&ctx, &rop), 0);
        kl_internal_comp_life_retain(life);
        KlDgramSendOp sop = { .fd = (KlSocketHandle)s, .data = "SELF", .len = 4, .dest = &self,
                              .src = NULL, .tos = -1, .life = life };
        ASSERT_EQ(kl_internal_comp_post_dgram_send(&ctx, &sop), 0);
        (void)kl_internal_comp_cancel_dgram(&ctx, life, KL_DGRAM_OP_SEND);
        (void)kl_internal_comp_cancel_dgram(&ctx, life, KL_DGRAM_OP_RECV);
        EXPECT_EQ(kl_iou_test_unconsumed(&ctx, -1), 0);
        int seen = 0, seen_ok = 0;
        for (int k = 0; k < 20 && seen < 2; k++) {
            int n = kl_internal_comp_drain(&ctx, evs, 16, 5);
            for (int e = 0; e < n; e++)
                if (evs[e].kind == KL_COMP_DGRAM_SEND || evs[e].kind == KL_COMP_DGRAM_RECV) {
                    seen++;
                    seen_ok += evs[e].ok;
                    if (evs[e].life && !evs[e].retain_life) kl_internal_comp_life_release(evs[e].life);
                }
        }
        EXPECT_EQ(seen, 2);                            /* both completed */
        EXPECT_EQ(seen_ok, 0);                         /* as failed */
        EXPECT_EQ(rbuf[0], 0);
        char got[16];
        EXPECT_LT(recv(s, got, sizeof got, MSG_DONTWAIT), 1);   /* nothing was sent */
        close(s);
        kl_internal_comp_life_release(life);
    }
    kl_event_ctx_free(&ctx);
    kl_sockdef_close(lis);
}

UTEST_MAIN();
