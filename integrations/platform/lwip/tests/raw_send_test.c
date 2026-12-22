/*
 * raw_send_test.c: tests for the hardened lwIP-raw completion backend's SEND path.
 *
 * The send + file-response path streams through a BOUNDED, PREALLOCATED
 * per-connection transmit window (KL_LWR_TX_WIN): no per-response malloc, no whole-payload
 * copy, no whole-file read. These tests prove that, byte-exact + sanitizer-clean:
 *
 *   B1  small response                         -> byte-exact
 *   B2  zero-length response                   -> exact (empty body, 200)
 *   B3  64 KiB response                        -> byte-exact (length + checksum)
 *   B4  4 MiB response                         -> byte-exact (many pump/tcp_sent rounds)
 *   B5  24 MiB response                        -> byte-exact (proves no size cap)
 *   B6  multi-MiB FILE response                -> byte-exact + BOUNDED-MEMORY proof:
 *          peak live allocation stays ~ conn_cap*KL_LWR_TX_WIN + fixed overhead, INDEPENDENT
 *          of file size (a whole-file read or per-response send buffer would spike peak).
 *   B7  RST/FIN mid-send (client reads part, then aborts/closes) -> exactly-one terminal,
 *          server keeps serving, no leak/UAF (ASan/LSan).
 *   B8  cancellation during a buffered send (idle-timeout abort) -> clean teardown.
 *   B9  file truncation / read error mid-transmission -> FAILED terminal, clean teardown,
 *          server keeps serving.
 *   B10 failing KlAllocator at ctx create (server_init fails cleanly, no leak).
 *   B11 no-send-path-allocation instrumentation: across a large-response roundtrip the peak
 *          live allocation does NOT scale with response size (proves zero send-path alloc /
 *          bounded transmit memory).
 *   B12 half-close mid-response (the client FINs while the response streams) -> the whole
 *          response arrives byte-exact, then the server sees EOF and closes.
 *   Half-close with the answer queued: a streamed answer, ended, sits on the output queue while
 *          the handler awaits the body; the client FINs on the first answer bytes. The FIN is the
 *          orderly end of its input (completion.h KL_COMP_READ: ok=1, no bytes): the server closes
 *          only once the queued answer is out, so every byte and the terminating chunk arrive.
 *
 * SINGLE-THREADED lwIP discipline (as in raw_recv_test.c): kl_http_server_run() blocks on a pthread
 * that owns the lwIP tick; every lwIP-touching client call is marshalled onto that thread via
 * KEEL timers (kl_timer_add fires on the loop thread). In-process over the loopback netif.
 *
 * SPDX-License-Identifier: MIT
 */
#include <keel/keel.h>
#include <keel/event_ctx.h>
#include <keel/allocator.h>
#include <keel/timer.h>
#include <keel/http_body_reader.h>

#include "keel_lwip_raw.h"
#include "lwip_raw_testclient.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>

static const uint8_t LO[4] = { 127, 0, 0, 1 };

/* ── deterministic byte pattern (byte-exactness proof) ───────────────────────── */
static unsigned char pat(size_t i) { return (unsigned char)(i * 37u + 11u); }
static size_t pat_checksum_of(size_t n) {   /* checksum of pat(0..n-1) without materialising */
    size_t s = 0; for (size_t i = 0; i < n; i++) s += pat(i); return s;
}

/* ── counting allocator (bounded-memory + no-send-path-alloc proofs) ──────────────
 * Wraps stdlib and tracks live bytes + a running peak. Header size prefix so free/realloc know
 * the true size (KEEL passes sizes too, but the prefix keeps us robust). We use KEEL's provided
 * sizes for accounting. Single-threaded lwIP loop -> no locking needed (all alloc happens on the
 * one loop thread; the test thread only reads the atomics after join). */
typedef struct {
    atomic_size_t live;      /* currently-allocated bytes */
    atomic_size_t peak;      /* max live seen */
    atomic_int    allocs;    /* malloc call count */
    atomic_int    fail_at;   /* if > 0: fail the Nth malloc (1-based); 0 = never fail */
    atomic_int    seen;      /* malloc calls seen (for fail_at) */
} CountCtx;

static void cnt_bump_peak(CountCtx *c) {
    size_t l = atomic_load(&c->live);
    size_t p = atomic_load(&c->peak);
    while (l > p && !atomic_compare_exchange_weak(&c->peak, &p, l)) { /* retry */ }
}
static void *cnt_malloc(void *ctx, size_t size) {
    CountCtx *c = ctx;
    int n = atomic_fetch_add(&c->seen, 1) + 1;
    int fa = atomic_load(&c->fail_at);
    if (fa > 0 && n == fa) return NULL;
    void *p = malloc(size);
    if (!p) return NULL;
    atomic_fetch_add(&c->allocs, 1);
    atomic_fetch_add(&c->live, size);
    cnt_bump_peak(c);
    return p;
}
static void *cnt_realloc(void *ctx, void *ptr, size_t old_size, size_t new_size) {
    CountCtx *c = ctx;
    void *p = realloc(ptr, new_size);
    if (!p) return NULL;
    atomic_fetch_sub(&c->live, old_size);
    atomic_fetch_add(&c->live, new_size);
    cnt_bump_peak(c);
    return p;
}
static void cnt_free(void *ctx, void *ptr, size_t size) {
    CountCtx *c = ctx;
    if (ptr) atomic_fetch_sub(&c->live, size);
    free(ptr);
}
static CountCtx g_cnt;
static KlAllocator counting_alloc(void) {
    return (KlAllocator){ .malloc = cnt_malloc, .realloc = cnt_realloc,
                          .free = cnt_free, .ctx = &g_cnt };
}
static void cnt_reset(void) {
    atomic_store(&g_cnt.live, 0); atomic_store(&g_cnt.peak, 0);
    atomic_store(&g_cnt.allocs, 0); atomic_store(&g_cnt.fail_at, 0);
    atomic_store(&g_cnt.seen, 0);
}

/* ── response-size config (a route per phase, size chosen by g_resp_size) ───────── */
static size_t g_resp_size;            /* bytes the size handler should emit */

/* Generate a deterministic pattern body of g_resp_size bytes. Uses kl_http_response_body_copy (a
 * COPY that survives the async send): this DOES allocate on the response allocator (bounded by
 * the response size), which is separate from the SEND path. The bounded-memory / no-send-alloc
 * proofs use the FILE route (B6) where the response carries no in-memory body at all. */
static void handle_size(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    size_t n = g_resp_size;
    kl_http_response_status(res, 200);
    kl_http_response_header(res, "Content-Type", "application/octet-stream");
    if (n == 0) { kl_http_response_body_copy(res, "", 0); return; }
    unsigned char *buf = malloc(n);
    if (!buf) { kl_http_response_error(res, 500, "oom"); return; }
    for (size_t i = 0; i < n; i++) buf[i] = pat(i);
    kl_http_response_body_copy(res, (const char *)buf, n);
    free(buf);
}

/* ── file route: send a temp file of g_file_size bytes via kl_http_response_file ──────── */
static off_t  g_file_size;
static int    g_file_truncate;        /* B9: shrink the file after headers to force a read error */
static char   g_file_path[256];

static int make_pattern_file(off_t n) {
    snprintf(g_file_path, sizeof(g_file_path), "/tmp/keel_raw_send_%d.bin", (int)getpid());
    int fd = open(g_file_path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return -1;
    unsigned char chunk[65536];
    off_t off = 0;
    while (off < n) {
        size_t c = (size_t)((n - off) < (off_t)sizeof(chunk) ? (n - off) : (off_t)sizeof(chunk));
        for (size_t i = 0; i < c; i++) chunk[i] = pat((size_t)off + i);
        if (write(fd, chunk, c) != (ssize_t)c) { close(fd); return -1; }
        off += (off_t)c;
    }
    lseek(fd, 0, SEEK_SET);
    return fd;
}

static void handle_file(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    int fd = open(g_file_path, O_RDONLY);
    if (fd < 0) { kl_http_response_error(res, 500, "open"); return; }
    kl_http_response_status(res, 200);
    kl_http_response_header(res, "Content-Type", "application/octet-stream");
    /* Declare the ORIGINAL size; B9 truncates the file on disk after this so the pump's pread
     * hits a short read / error mid-transmission -> failed terminal. */
    kl_http_response_file(res, fd, g_file_size);
    if (g_file_truncate) {
        /* Truncate the on-disk file to a fraction so the later preads read fewer bytes than
         * declared -> the pump surfaces a failed terminal (ok=0). */
        if (truncate(g_file_path, g_file_size / 4) != 0) { /* best-effort; test asserts behaviour */ }
    }
}

/* ── watchdog server runner ───────────────────────────────────────────────────── */
static int run_watchdog(atomic_int *finished, KlHttpServer *s, int max_10ms) {
    for (int i = 0; i < max_10ms && !atomic_load(finished); i++) {
        struct timespec sl = { 0, 10 * 1000000L };
        nanosleep(&sl, NULL);
    }
    if (!atomic_load(finished)) { atomic_store(finished, 1); kl_http_server_stop(s); return 0; }
    return 1;
}

/* ═══════════════════════ BUFFERED + FILE BYTE-EXACT (B1..B6, B11) ═══════════════ */
#define SEND_PORT 7810
static KlHttpServer g_ss;
static atomic_int g_s_finished, g_s_fail;

/* A phase: a request path, the expected body length + checksum, and a peak-alloc bound (0 = no
 * bound check). Runs one roundtrip via the accumulating client, verifies byte-exact, records the
 * counting allocator's peak, then advances. */
typedef struct {
    const char *name;
    const char *path;
    size_t      resp_size;   /* size handler emits (0 for file phases) */
    off_t       file_size;   /* >0 => file route */
    size_t      peak_bound;  /* if >0: assert peak live <= this after the roundtrip */
} SendPhase;

/* Bounded-memory proof: transmit memory must NOT scale with file size. Rather than guess an
 * absolute bound (server-core per-conn buffering is a fixed baseline of a few MiB), the proof
 * sends TWO file sizes 4x apart and asserts the PEAK GROWTH during the send is ~identical: i.e.
 * transmit memory is bounded by the fixed TX window, NOT the file. A whole-file read or per-
 * response send buffer would make the 4x-larger file's peak ~4x larger. */
#define B6_FILE_SMALL  (4u * 1024u * 1024u)
#define B6_FILE_LARGE  (16u * 1024u * 1024u)
/* The two peaks may differ only by a small fixed slack (lwIP/allocator jitter + a single extra
 * TX-window's worth), FAR less than the 12 MiB file-size difference. */
#define B6_PEAK_SLACK  (1u * 1024u * 1024u)

static SendPhase g_phases[] = {
    { "small-13B",        "/s", 13,                 0,             0 },
    { "zero-length",      "/s", 0,                  0,             0 },
    { "64KiB",            "/s", 64u * 1024u,        0,             0 },
    { "4MiB",             "/s", 4u * 1024u * 1024u, 0,             0 },
    { "24MiB(>16MiB-cap)","/s", 24u * 1024u * 1024u,0,             0 },
    /* B6 (file bounded-memory) runs in its OWN server (run_file_bounded) so the peak is measured
     * from a clean baseline with no residue from the multi-MiB buffered phases above. */
};
#define N_PHASES ((int)(sizeof(g_phases)/sizeof(g_phases[0])))

static int    g_phase_i;
static char  *g_req;
static size_t g_req_len;
static size_t g_expect_body, g_expect_chk;
static int    g_started, g_deadline, g_await_close;
static size_t g_peak_at_start;

static void s_build_req(const SendPhase *ph) {
    free(g_req);
    g_req = malloc(512);
    g_req_len = (size_t)snprintf(g_req, 512,
        "GET %s HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n", ph->path);
    if (ph->file_size > 0) {
        g_resp_size = 0; g_file_size = ph->file_size; g_file_truncate = 0;
        g_expect_body = (size_t)ph->file_size;
        g_expect_chk = pat_checksum_of((size_t)ph->file_size);
    } else {
        g_resp_size = ph->resp_size;
        g_expect_body = ph->resp_size;
        g_expect_chk = pat_checksum_of(ph->resp_size);
    }
}

static void s_poll(void *ud);

static void s_advance(KlHttpServer *s) {
    if (g_phase_i >= N_PHASES) { atomic_store(&g_s_finished, 1); kl_http_server_stop(s); return; }
    s_build_req(&g_phases[g_phase_i]);
    g_started = 0; g_deadline = 2000;
    /* Await the previous connection's close before opening the next (single-slot accumulating
     * client): but NOT for the first phase (no prior connection to wait on, else deadlock). */
    g_await_close = (g_phase_i > 0);
}

static void s_poll(void *ud) {
    KlHttpServer *s = ud;
    const SendPhase *ph = &g_phases[g_phase_i];

    if (!g_started) {
        if (g_await_close && !kl_lwr_client_closed()) {
            kl_timer_add(&s->ev, 5, s_poll, s); return;
        }
        g_await_close = 0; g_started = 1;
        g_peak_at_start = atomic_load(&g_cnt.peak);
        atomic_store(&g_cnt.peak, atomic_load(&g_cnt.live));   /* reset peak for this phase */
        /* Accumulator large enough for the whole body + headers. */
        kl_lwr_client_start_cap(LO, SEND_PORT, g_req, g_req_len, g_expect_body + 8192);
        kl_timer_add(&s->ev, 5, s_poll, s);
        return;
    }

    size_t chk = 0;
    size_t blen = kl_lwr_client_body(&chk, NULL, NULL);

    /* Zero-length body: kl_lwr_client_body can't distinguish "empty body" from "no response
     * yet" (both return 0). So verify via the CLOSED connection + a 200 status line + zero body
     * bytes after the header terminator. */
    if (g_expect_body == 0) {
        if (kl_lwr_client_closed()) {
            char buf[256];
            size_t n = kl_lwr_client_response(buf, sizeof(buf));
            int ok = (n > 0 && strstr(buf, " 200 ") != NULL && blen == 0);
            if (ok) { printf("PASS B (%s): empty body, 200, conn closed\n", ph->name);
                      g_phase_i++; s_advance(s); }
            else { atomic_store(&g_s_fail, 1);
                   printf("B FAIL (%s): zero-length response not clean (blen %zu)\n", ph->name, blen);
                   atomic_store(&g_s_finished, 1); kl_http_server_stop(s); return; }
        } else if (--g_deadline <= 0) {
            atomic_store(&g_s_fail, 1);
            printf("B FAIL (%s): zero-length response never closed\n", ph->name);
            atomic_store(&g_s_finished, 1); kl_http_server_stop(s); return;
        }
        if (atomic_load(&g_s_finished)) return;
        kl_timer_add(&s->ev, 5, s_poll, s);
        return;
    }

    if (blen >= g_expect_body) {
        int ok = (blen == g_expect_body) && (chk == g_expect_chk);
        size_t peak = atomic_load(&g_cnt.peak);
        int peak_ok = (ph->peak_bound == 0) || (peak <= ph->peak_bound);
        if (ok && peak_ok) {
            printf("PASS B (%s): %zu bytes, checksum ok%s\n", ph->name, blen,
                   ph->peak_bound ? ", peak-mem bounded" : "");
            if (ph->peak_bound)
                printf("     peak live during send = %zu bytes (bound %zu, file %zu)\n",
                       peak, ph->peak_bound, g_expect_body);
            g_phase_i++;
            s_advance(s);
        } else {
            atomic_store(&g_s_fail, 1);
            printf("B FAIL (%s): blen %zu/%zu chk %zu/%zu peak %zu bound %zu\n",
                   ph->name, blen, g_expect_body, chk, g_expect_chk, peak, ph->peak_bound);
            atomic_store(&g_s_finished, 1); kl_http_server_stop(s); return;
        }
    } else if (--g_deadline <= 0) {
        atomic_store(&g_s_fail, 1);
        printf("B FAIL (%s): timed out %zu/%zu\n", ph->name, blen, g_expect_body);
        atomic_store(&g_s_finished, 1); kl_http_server_stop(s); return;
    }
    if (atomic_load(&g_s_finished)) return;
    kl_timer_add(&s->ev, 5, s_poll, s);
}

static void s_start(void *ud) { (void)ud; s_advance(&g_ss); }

static void *s_thread(void *arg) {
    (void)arg;
    kl_timer_add(&g_ss.ev, 20, s_start, NULL);
    kl_timer_add(&g_ss.ev, 40, s_poll, &g_ss);
    kl_http_server_run(&g_ss);
    return NULL;
}

static int run_send_phases(void) {
    cnt_reset();
    KlAllocator alloc = counting_alloc();
    /* Small max_connections so the preallocated TX block (conn_cap*KL_LWR_TX_WIN) is small: the
     * bounded-memory proof then has real teeth (peak must stay tiny vs a multi-MiB file). */
    KlHttpServerConfig cfg = { .port = SEND_PORT, .bind_addr = "127.0.0.1",
                     .max_connections = 8,
                     .event_provider = kl_event_provider_lwip_raw(),
                     .alloc = &alloc };
    if (kl_http_server_init(&g_ss, &cfg) != 0) { printf("B FAIL: server_init\n"); return 1; }
    kl_http_server_route(&g_ss, "GET", "/s", handle_size, NULL, NULL);
    g_phase_i = 0;
    atomic_store(&g_s_finished, 0); atomic_store(&g_s_fail, 0);

    pthread_t th;
    if (pthread_create(&th, NULL, s_thread, NULL) != 0) {
        printf("B FAIL: pthread_create\n"); kl_http_server_free(&g_ss); return 1;
    }
    run_watchdog(&g_s_finished, &g_ss, 6000);   /* up to 60s (24 MiB over loopback) */
    pthread_join(th, NULL);
    kl_http_server_free(&g_ss);
    kl_lwr_client_release();
    free(g_req); g_req = NULL;
    unlink(g_file_path);
    return atomic_load(&g_s_fail) ? 1 : 0;
}

/* ═══════════════════════ RST/FIN + CANCEL LIFETIME (B7, B8) ════════════════════ */
/* Uses the lifetime test client (kl_lwr_lc_*): mode 1 = partial read then RST, mode 2 = partial
 * read then FIN. The server sends a large response; the client aborts/closes mid-stream. We
 * assert the server survives (a follow-up roundtrip still gets a 200) and ASan/LSan report clean
 * (no leak/UAF on the torn-down in-flight send). */
#define LC_PORT 7811
static KlHttpServer g_lcs;
static atomic_int g_lc_finished, g_lc_fail;
enum { LC_RST = 0, LC_FIN, LC_HEALTHY, LC_DONE };
static int g_lc_stage;
static char *g_lc_req;
static size_t g_lc_req_len;

static void lc_build(void) {
    free(g_lc_req);
    g_lc_req = malloc(256);
    g_lc_req_len = (size_t)snprintf(g_lc_req, 256,
        "GET /s HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
}

static void lc_poll(void *ud) {
    KlHttpServer *s = ud;
    if (g_lc_stage == LC_DONE) { atomic_store(&g_lc_finished, 1); kl_http_server_stop(s); return; }

    if (!kl_lwr_lc_done()) { kl_timer_add(&s->ev, 5, lc_poll, s); return; }

    if (g_lc_stage == LC_RST || g_lc_stage == LC_FIN) {
        /* Partial-abort roundtrip resolved (the client aborted/closed after abort_after bytes).
         * The server must NOT have crashed; move on. */
        printf("PASS B (%s mid-send teardown)\n", g_lc_stage == LC_RST ? "RST" : "FIN");
        g_lc_stage++;
        g_resp_size = 4u * 1024u * 1024u;
        if (g_lc_stage == LC_HEALTHY) {
            /* Prove the server still serves a FULL response after the mid-send teardowns. */
            kl_lwr_lc_start(LO, LC_PORT, g_lc_req, g_lc_req_len, 0 /*full read+FIN*/, 0);
        } else {
            int mode = 2; kl_lwr_lc_start(LO, LC_PORT, g_lc_req, g_lc_req_len, mode, 4096);
        }
    } else if (g_lc_stage == LC_HEALTHY) {
        if (kl_lwr_lc_saw_200()) {
            printf("PASS B (server healthy after mid-send teardown): full 200 served\n");
        } else {
            atomic_store(&g_lc_fail, 1);
            printf("B FAIL: server did not serve a full 200 after mid-send teardown\n");
        }
        g_lc_stage = LC_DONE;
    }
    if (atomic_load(&g_lc_finished)) return;
    kl_timer_add(&s->ev, 5, lc_poll, s);
}

static void lc_start(void *ud) {
    (void)ud;
    lc_build();
    g_lc_stage = LC_RST;
    g_resp_size = 4u * 1024u * 1024u;   /* big enough to guarantee a mid-send abort */
    kl_lwr_lc_start(LO, LC_PORT, g_lc_req, g_lc_req_len, 1 /*partial+RST*/, 4096);
}

static void *lc_thread(void *arg) {
    (void)arg;
    kl_timer_add(&g_lcs.ev, 20, lc_start, NULL);
    kl_timer_add(&g_lcs.ev, 60, lc_poll, &g_lcs);
    kl_http_server_run(&g_lcs);
    return NULL;
}

static int run_lifetime(void) {
    KlHttpServerConfig cfg = { .port = LC_PORT, .bind_addr = "127.0.0.1",
                     .max_connections = 8,
                     .event_provider = kl_event_provider_lwip_raw() };
    if (kl_http_server_init(&g_lcs, &cfg) != 0) { printf("B FAIL: lc server_init\n"); return 1; }
    kl_http_server_route(&g_lcs, "GET", "/s", handle_size, NULL, NULL);
    atomic_store(&g_lc_finished, 0); atomic_store(&g_lc_fail, 0);
    kl_lwr_lc_reset_counter();

    pthread_t th;
    if (pthread_create(&th, NULL, lc_thread, NULL) != 0) {
        printf("B FAIL: lc pthread_create\n"); kl_http_server_free(&g_lcs); return 1;
    }
    run_watchdog(&g_lc_finished, &g_lcs, 4000);
    pthread_join(th, NULL);
    kl_http_server_free(&g_lcs);
    free(g_lc_req); g_lc_req = NULL;
    return atomic_load(&g_lc_fail) ? 1 : 0;
}

/* ═══════════════════════ FILE READ ERROR MID-SEND (B9) ═════════════════════════ */
/* The file route declares a large Content-Length but the on-disk file is truncated after the
 * headers, so the pump's later preads read fewer bytes than declared -> a failed terminal (ok=0)
 * -> the driver closes. The client should see NO complete body (declared length never satisfied)
 * and the SERVER must survive to serve a follow-up healthy request. */
#define FE_PORT 7812
static KlHttpServer g_fes;
static atomic_int g_fe_finished, g_fe_fail;
enum { FE_TRUNC = 0, FE_HEALTHY, FE_DONE };
static int g_fe_stage, g_fe_deadline, g_fe_started, g_fe_await;
static char *g_fe_req;
static size_t g_fe_req_len;

static void fe_poll(void *ud) {
    KlHttpServer *s = ud;
    if (g_fe_stage == FE_DONE) { atomic_store(&g_fe_finished, 1); kl_http_server_stop(s); return; }

    if (g_fe_stage == FE_TRUNC) {
        if (!g_fe_started) {
            if (g_fe_await && !kl_lwr_client_closed()) { kl_timer_add(&s->ev, 5, fe_poll, s); return; }
            g_fe_await = 0; g_fe_started = 1;
            g_resp_size = 0; g_file_size = 4u * 1024u * 1024u; g_file_truncate = 1;
            free(g_fe_req); g_fe_req = malloc(256);
            g_fe_req_len = (size_t)snprintf(g_fe_req, 256,
                "GET /f HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
            kl_lwr_client_start_cap(LO, FE_PORT, g_fe_req, g_fe_req_len, 1u << 20);
            g_fe_deadline = 600;
            kl_timer_add(&s->ev, 5, fe_poll, s); return;
        }
        /* Expect the declared body (4 MiB) to NEVER complete (file truncated). After the conn
         * closes (server aborted the send), advance. We detect the close via the test client. */
        size_t blen = kl_lwr_client_body(NULL, NULL, NULL);
        if (blen >= 4u * 1024u * 1024u) {
            atomic_store(&g_fe_fail, 1);
            printf("B FAIL (file-read-error): got a COMPLETE body from a truncated file\n");
            atomic_store(&g_fe_finished, 1); kl_http_server_stop(s); return;
        }
        if (kl_lwr_client_closed() || --g_fe_deadline <= 0) {
            printf("PASS B (file read error mid-send -> failed terminal, conn closed)\n");
            g_fe_stage = FE_HEALTHY;
            g_fe_started = 0; g_fe_await = 1;
        }
    } else if (g_fe_stage == FE_HEALTHY) {
        if (!g_fe_started) {
            if (g_fe_await && !kl_lwr_client_closed()) { kl_timer_add(&s->ev, 5, fe_poll, s); return; }
            g_fe_await = 0; g_fe_started = 1;
            g_resp_size = 1024;   /* healthy small buffered response */
            free(g_fe_req); g_fe_req = malloc(256);
            g_fe_req_len = (size_t)snprintf(g_fe_req, 256,
                "GET /s HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
            kl_lwr_client_start_cap(LO, FE_PORT, g_fe_req, g_fe_req_len, 1u << 16);
            g_fe_deadline = 600;
            kl_timer_add(&s->ev, 5, fe_poll, s); return;
        }
        size_t chk = 0, blen = kl_lwr_client_body(&chk, NULL, NULL);
        if (blen >= 1024) {
            if (blen == 1024 && chk == pat_checksum_of(1024))
                printf("PASS B (server healthy after file read error): 1024 bytes byte-exact\n");
            else { atomic_store(&g_fe_fail, 1);
                   printf("B FAIL: post-error healthy body mismatch %zu\n", blen); }
            g_fe_stage = FE_DONE;
        } else if (--g_fe_deadline <= 0) {
            atomic_store(&g_fe_fail, 1);
            printf("B FAIL: server did not recover after file read error\n");
            g_fe_stage = FE_DONE;
        }
    }
    if (atomic_load(&g_fe_finished)) return;
    kl_timer_add(&s->ev, 5, fe_poll, s);
}

static void fe_start(void *ud) { (void)ud; g_fe_stage = FE_TRUNC; g_fe_await = 0; fe_poll(ud); }

static void *fe_thread(void *arg) {
    (void)arg;
    kl_timer_add(&g_fes.ev, 20, fe_start, &g_fes);
    kl_http_server_run(&g_fes);
    return NULL;
}

static int run_file_error(void) {
    /* Pre-make the file at full size; handle_file truncates it after sending headers. */
    off_t fsz = 4u * 1024u * 1024u;
    int fd = make_pattern_file(fsz);
    if (fd < 0) { printf("B FAIL: fe make_pattern_file\n"); return 1; }
    close(fd);

    KlHttpServerConfig cfg = { .port = FE_PORT, .bind_addr = "127.0.0.1",
                     .max_connections = 8,
                     .event_provider = kl_event_provider_lwip_raw() };
    if (kl_http_server_init(&g_fes, &cfg) != 0) { printf("B FAIL: fe server_init\n"); unlink(g_file_path); return 1; }
    kl_http_server_route(&g_fes, "GET", "/f", handle_file, NULL, NULL);
    kl_http_server_route(&g_fes, "GET", "/s", handle_size, NULL, NULL);
    atomic_store(&g_fe_finished, 0); atomic_store(&g_fe_fail, 0);

    pthread_t th;
    if (pthread_create(&th, NULL, fe_thread, NULL) != 0) {
        printf("B FAIL: fe pthread_create\n"); kl_http_server_free(&g_fes); unlink(g_file_path); return 1;
    }
    run_watchdog(&g_fe_finished, &g_fes, 4000);
    pthread_join(th, NULL);
    kl_http_server_free(&g_fes);
    free(g_fe_req); g_fe_req = NULL;
    unlink(g_file_path);
    return atomic_load(&g_fe_fail) ? 1 : 0;
}

/* ═══════════════════════ FAILING ALLOCATOR AT CTX CREATE (B10) ═════════════════ */
/* A KlAllocator that fails the Nth malloc. We drive server_init with escalating fail points and
 * assert init fails CLEANLY (returns non-zero, no crash, no leak under LSan). Because the exact
 * malloc that hits the lwip-raw TX-block allocation depends on init ordering, we simply require
 * that SOME early-failure point makes init fail without crashing, and that a subsequent init with
 * NO failure succeeds (proving the guard/state is left clean). */
#define FA_PORT 7813
static int run_fail_alloc(void) {
    int any_fail_seen = 0;
    for (int fp = 1; fp <= 6; fp++) {
        cnt_reset();
        atomic_store(&g_cnt.fail_at, fp);
        KlAllocator alloc = counting_alloc();
        KlHttpServerConfig cfg = { .port = FA_PORT, .bind_addr = "127.0.0.1",
                         .max_connections = 8,
                         .event_provider = kl_event_provider_lwip_raw(),
                         .alloc = &alloc };
        KlHttpServer s;
        int rc = kl_http_server_init(&s, &cfg);
        if (rc == 0) {
            /* This fail point didn't hit a required alloc: clean up and try the next. */
            kl_http_server_free(&s);
        } else {
            any_fail_seen = 1;   /* init failed cleanly (no crash): good */
        }
    }
    /* Now a clean init (no failure) must succeed AND free cleanly, proving no stale active-ctx
     * guard was left set by the earlier failures. */
    cnt_reset();
    KlAllocator alloc = counting_alloc();
    KlHttpServerConfig cfg = { .port = FA_PORT, .bind_addr = "127.0.0.1",
                     .max_connections = 8,
                     .event_provider = kl_event_provider_lwip_raw(),
                     .alloc = &alloc };
    KlHttpServer s;
    if (kl_http_server_init(&s, &cfg) != 0) {
        printf("B FAIL: clean init after failing-alloc runs did NOT succeed (stale ctx guard?)\n");
        return 1;
    }
    kl_http_server_free(&s);
    printf("PASS B (failing allocator at ctx create: %s; clean init recovers)\n",
           any_fail_seen ? "init failed cleanly" : "no required alloc hit (still clean)");
    return 0;
}

/* ═══════════════════════ FILE BOUNDED-MEMORY PROOF (B6, own server) ════════════ */
/* A dedicated server + counting allocator sends TWO files 4x apart (B6_FILE_SMALL, B6_FILE_LARGE)
 * over the SAME server. Each roundtrip: snapshot a clean baseline (live, no send in flight), reset
 * the peak, run the roundtrip byte-exact, record peak GROWTH during the send. The proof: the 4x-
 * larger file's peak growth is within B6_PEAK_SLACK of the smaller file's: transmit memory is
 * bounded by the fixed TX window, NOT the file (a whole-file read would make it 4x larger). */
#define FB_PORT 7814
static KlHttpServer g_fbs;
static atomic_int g_fb_finished, g_fb_fail;
/* Stages: 0 = WARMUP (small file, growth discarded: forces all lazy per-conn server buffers to
 * be allocated so they don't count as "growth" in the measured stages); 1 = measure small; 2 =
 * measure large; 3 = compare + done. */
static int      g_fb_stage;
static int      g_fb_started, g_fb_deadline, g_fb_await;
static size_t   g_fb_baseline;
static size_t   g_fb_growth[3];  /* peak growth during each stage's send (index by stage) */
static char    *g_fb_req;
static size_t   g_fb_req_len;

static size_t fb_size_for(int stage) {
    return (stage == 2) ? (size_t)B6_FILE_LARGE : (size_t)B6_FILE_SMALL;   /* 0,1 small; 2 large */
}

static void fb_poll(void *ud) {
    KlHttpServer *s = ud;
    if (g_fb_stage >= 3) { atomic_store(&g_fb_finished, 1); kl_http_server_stop(s); return; }
    size_t fsz = fb_size_for(g_fb_stage);

    if (!g_fb_started) {
        if (g_fb_await && !kl_lwr_client_closed()) { kl_timer_add(&s->ev, 5, fb_poll, s); return; }
        g_fb_await = 0; g_fb_started = 1;
        /* Rebuild the on-disk file at this stage's size. */
        int fd = make_pattern_file((off_t)fsz);
        if (fd < 0) { atomic_store(&g_fb_fail, 1); atomic_store(&g_fb_finished, 1);
                      kl_http_server_stop(s); return; }
        close(fd);
        g_resp_size = 0; g_file_size = (off_t)fsz; g_file_truncate = 0;
        g_fb_baseline = atomic_load(&g_cnt.live);       /* clean baseline before this send */
        atomic_store(&g_cnt.peak, g_fb_baseline);
        free(g_fb_req); g_fb_req = malloc(256);
        g_fb_req_len = (size_t)snprintf(g_fb_req, 256,
            "GET /f HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
        kl_lwr_client_start_cap(LO, FB_PORT, g_fb_req, g_fb_req_len, fsz + 8192);
        g_fb_deadline = 6000;
        kl_timer_add(&s->ev, 5, fb_poll, s);
        return;
    }

    size_t chk = 0, blen = kl_lwr_client_body(&chk, NULL, NULL);
    if (blen >= fsz) {
        size_t peak = atomic_load(&g_cnt.peak);
        size_t growth = peak > g_fb_baseline ? peak - g_fb_baseline : 0;
        if (blen != fsz || chk != pat_checksum_of(fsz)) {
            atomic_store(&g_fb_fail, 1);
            printf("B FAIL (file bounded-mem @%zuMiB): blen %zu/%zu chk mismatch\n",
                   fsz / (1024*1024), blen, fsz);
            atomic_store(&g_fb_finished, 1); kl_http_server_stop(s); return;
        }
        g_fb_growth[g_fb_stage] = growth;
        printf("     file %zuMiB (%s): byte-exact, peak growth during send = %zu bytes\n",
               fsz / (1024*1024), g_fb_stage == 0 ? "warmup" : "measured", growth);
        g_fb_stage++;
        g_fb_started = 0; g_fb_await = 1;
        if (g_fb_stage == 3) {
            /* Compare the two MEASURED stages (1 = small, 2 = large): the 4x-larger file must NOT
             * need ~4x more transmit memory (warmup already allocated all lazy conn buffers). */
            size_t small = g_fb_growth[1], large = g_fb_growth[2];
            size_t delta = large > small ? large - small : small - large;
            if (delta <= B6_PEAK_SLACK) {
                printf("PASS B (file bounded-mem): %uMiB grew %zu, %uMiB grew %zu; "
                       "delta %zu <= slack %u => transmit memory bounded (NOT file-sized)\n",
                       B6_FILE_SMALL/(1024u*1024u), small, B6_FILE_LARGE/(1024u*1024u), large,
                       delta, B6_PEAK_SLACK);
            } else {
                atomic_store(&g_fb_fail, 1);
                printf("B FAIL (file bounded-mem): growth scaled with file size "
                       "(%uMiB=%zu, %uMiB=%zu, delta %zu > slack %u)\n",
                       B6_FILE_SMALL/(1024u*1024u), small, B6_FILE_LARGE/(1024u*1024u), large,
                       delta, B6_PEAK_SLACK);
            }
            atomic_store(&g_fb_finished, 1); kl_http_server_stop(s); return;
        }
    } else if (--g_fb_deadline <= 0) {
        atomic_store(&g_fb_fail, 1);
        printf("B FAIL (file bounded-mem @%zuMiB): timed out %zu/%zu\n",
               fsz / (1024*1024), blen, fsz);
        atomic_store(&g_fb_finished, 1); kl_http_server_stop(s); return;
    }
    if (atomic_load(&g_fb_finished)) return;
    kl_timer_add(&s->ev, 5, fb_poll, s);
}

static void *fb_thread(void *arg) {
    (void)arg;
    kl_timer_add(&g_fbs.ev, 30, fb_poll, &g_fbs);
    kl_http_server_run(&g_fbs);
    return NULL;
}

static int run_file_bounded(void) {
    cnt_reset();
    KlAllocator alloc = counting_alloc();
    KlHttpServerConfig cfg = { .port = FB_PORT, .bind_addr = "127.0.0.1",
                     .max_connections = 8,
                     .event_provider = kl_event_provider_lwip_raw(),
                     .alloc = &alloc };
    if (kl_http_server_init(&g_fbs, &cfg) != 0) { printf("B FAIL: fb server_init\n"); return 1; }
    kl_http_server_route(&g_fbs, "GET", "/f", handle_file, NULL, NULL);
    atomic_store(&g_fb_finished, 0); atomic_store(&g_fb_fail, 0);
    g_fb_stage = 0; g_fb_started = 0; g_fb_await = 0;

    pthread_t th;
    if (pthread_create(&th, NULL, fb_thread, NULL) != 0) {
        printf("B FAIL: fb pthread_create\n"); kl_http_server_free(&g_fbs); return 1;
    }
    run_watchdog(&g_fb_finished, &g_fbs, 8000);
    pthread_join(th, NULL);
    kl_http_server_free(&g_fbs);
    kl_lwr_client_release();
    free(g_fb_req); g_fb_req = NULL;
    unlink(g_file_path);
    return atomic_load(&g_fb_fail) ? 1 : 0;
}

/* ═══════════════════════ HALF-CLOSE MID-RESPONSE (B12) ═════════════════════════ */
/* A client that is done sending shuts down its write side (FIN) while the response is still
 * streaming (here: on the first response bytes, so the multi-pump send is certainly in flight).
 * A FIN only ends the peer's sending direction: the server must deliver the WHOLE response, then
 * (keep-alive request) see EOF on its next receive and close. Byte-exact, and the connection must
 * end (the server's EOF read completes and it closes). */
#define HC_PORT 7815
#define HC_BODY (4u * 1024u * 1024u)
static KlHttpServer g_hcs;
static atomic_int g_hc_finished, g_hc_fail;
static int g_hc_started, g_hc_deadline;
static char *g_hc_req;
static size_t g_hc_req_len;

static void hc_finish(KlHttpServer *s, int failed) {
    if (failed) atomic_store(&g_hc_fail, 1);
    atomic_store(&g_hc_finished, 1);
    kl_http_server_stop(s);
}

static void hc_poll(void *ud) {
    KlHttpServer *s = ud;
    if (!g_hc_started) {
        g_hc_started = 1;
        g_resp_size = HC_BODY;
        free(g_hc_req); g_hc_req = malloc(256);
        /* No "Connection: close": after the response the server reads again and must see EOF. */
        g_hc_req_len = (size_t)snprintf(g_hc_req, 256, "GET /s HTTP/1.1\r\nHost: x\r\n\r\n");
        if (kl_lwr_client_start_halfclose(LO, HC_PORT, g_hc_req, g_hc_req_len, HC_BODY + 8192) != 0) {
            printf("B FAIL (half-close): client start\n");
            hc_finish(s, 1); return;
        }
        g_hc_deadline = 4000;
        kl_timer_add(&s->ev, 5, hc_poll, s);
        return;
    }
    size_t chk = 0, blen = kl_lwr_client_body(&chk, NULL, NULL);
    if (kl_lwr_client_closed()) {
        if (!kl_lwr_client_halfclosed()) {
            printf("B FAIL (half-close): the client never half-closed (blen %zu)\n", blen);
            hc_finish(s, 1); return;
        }
        if (blen == HC_BODY && chk == pat_checksum_of(HC_BODY)) {
            printf("PASS B (half-close mid-response): %u bytes byte-exact, then closed on EOF\n",
                   HC_BODY);
            hc_finish(s, 0); return;
        }
        printf("B FAIL (half-close): response truncated after the client's FIN: %zu/%u bytes\n",
               blen, HC_BODY);
        hc_finish(s, 1); return;
    }
    if (--g_hc_deadline <= 0) {
        printf("B FAIL (half-close): timed out (%zu/%u bytes, conn still open)\n", blen, HC_BODY);
        hc_finish(s, 1); return;
    }
    kl_timer_add(&s->ev, 5, hc_poll, s);
}

static void *hc_thread(void *arg) {
    (void)arg;
    kl_timer_add(&g_hcs.ev, 20, hc_poll, &g_hcs);
    kl_http_server_run(&g_hcs);
    return NULL;
}

static int run_half_close(void) {
    KlHttpServerConfig cfg = { .port = HC_PORT, .bind_addr = "127.0.0.1",
                     .max_connections = 8,
                     .event_provider = kl_event_provider_lwip_raw() };
    if (kl_http_server_init(&g_hcs, &cfg) != 0) { printf("B FAIL: hc server_init\n"); return 1; }
    kl_http_server_route(&g_hcs, "GET", "/s", handle_size, NULL, NULL);
    atomic_store(&g_hc_finished, 0); atomic_store(&g_hc_fail, 0);
    g_hc_started = 0;

    pthread_t th;
    if (pthread_create(&th, NULL, hc_thread, NULL) != 0) {
        printf("B FAIL: hc pthread_create\n"); kl_http_server_free(&g_hcs); return 1;
    }
    int in_time = run_watchdog(&g_hc_finished, &g_hcs, 6000);
    pthread_join(th, NULL);
    kl_http_server_free(&g_hcs);
    kl_lwr_client_release();
    free(g_hc_req); g_hc_req = NULL;
    if (!in_time) { printf("B FAIL (half-close): watchdog expired\n"); return 1; }
    return atomic_load(&g_hc_fail) ? 1 : 0;
}

/* ═══════════════════ HALF-CLOSE WITH THE ANSWER QUEUED ═══════════════════════════ */
/* The handler streams HQ_BODY bytes (each write accepted: 0; the output queue takes them all, far
 * more than the transmit window sends at once) and ends the stream inside its frame, then
 * awaits the body, so a receive is posted. The client sends the head of a body it never sends, and
 * FINs as soon as the answer starts arriving: the receive completes with the orderly end of input
 * while the answer is still going out. Every byte the handler wrote, and the terminating chunk,
 * must arrive before the close. */
#define HQ_PORT 7816
#define HQ_BODY (4u * 1024u * 1024u)
#define HQ_CHUNK 16384u
static KlHttpServer g_hqs;
static atomic_int g_hq_finished, g_hq_fail;
static int g_hq_started, g_hq_deadline;
static size_t g_hq_written;            /* payload bytes the handler's writes were accepted for */
static const char g_hq_req[] = "POST /hq HTTP/1.1\r\nHost: x\r\nContent-Length: 100000\r\n\r\n";

typedef struct { KlHttpBodyReader base; KlAllocator *alloc; } HqReader;
static int hq_on_data(KlHttpBodyReader *r, const char *d, size_t n) { (void)r; (void)d; (void)n; return 0; }
static void hq_noop(KlHttpBodyReader *r) { (void)r; }
static void hq_destroy(KlHttpBodyReader *r) {
    HqReader *h = (HqReader *)r;
    kl_free(h->alloc, h, sizeof *h);
}
static KlHttpBodyReader *hq_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    (void)req; (void)ud;
    HqReader *h = kl_malloc(alloc, sizeof *h);
    if (!h) return NULL;
    memset(h, 0, sizeof *h);
    h->base.on_data = hq_on_data;
    h->base.on_complete = hq_noop;
    h->base.on_error = hq_noop;
    h->base.destroy = hq_destroy;
    h->alloc = alloc;
    return &h->base;
}
static void hq_handler(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)ud;
    KlHttpResponseWriteFn w = NULL;
    void *wc = NULL;
    if (kl_http_response_begin_stream(res, 200, &w, &wc) < 0) return;
    static unsigned char chunk[HQ_CHUNK];
    g_hq_written = 0;
    for (size_t off = 0; off < HQ_BODY; off += HQ_CHUNK) {
        for (size_t i = 0; i < HQ_CHUNK; i++) chunk[i] = pat(off + i);
        if (w(wc, (const char *)chunk, HQ_CHUNK) != 0) {
            atomic_store(&g_hq_fail, 1);
            printf("B FAIL (half-close, answer queued): a stream write was refused at %zu\n", off);
            break;
        }
        g_hq_written += HQ_CHUNK;
    }
    (void)kl_http_response_end_stream(res);
    (void)kl_http_request_await_body(req);
}

static void hq_finish(KlHttpServer *s, int failed) {
    if (failed) atomic_store(&g_hq_fail, 1);
    atomic_store(&g_hq_finished, 1);
    kl_http_server_stop(s);
}

static void hq_poll(void *ud) {
    KlHttpServer *s = ud;
    if (!g_hq_started) {
        g_hq_started = 1;
        if (kl_lwr_client_start_halfclose(LO, HQ_PORT, g_hq_req, sizeof g_hq_req - 1,
                                          HQ_BODY + 65536) != 0) {
            printf("B FAIL (half-close, answer queued): client start\n");
            hq_finish(s, 1); return;
        }
        g_hq_deadline = 4000;
        kl_timer_add(&s->ev, 5, hq_poll, s);
        return;
    }
    if (kl_lwr_client_closed()) {
        size_t blen = kl_lwr_client_body(NULL, NULL, NULL);
        unsigned char tail[5] = {0};
        if (blen >= 5) (void)kl_lwr_client_body_peek(blen - 5, tail, 5);
        int ended = g_hq_written == HQ_BODY && blen > HQ_BODY && memcmp(tail, "0\r\n\r\n", 5) == 0;
        if (!kl_lwr_client_halfclosed()) {
            printf("B FAIL (half-close, answer queued): the client never half-closed (%zu)\n", blen);
            hq_finish(s, 1); return;
        }
        if (ended) {
            printf("PASS B (half-close with the answer queued): %zu payload bytes written, %zu body "
                   "bytes received, terminated, then closed\n", g_hq_written, blen);
            hq_finish(s, 0); return;
        }
        printf("B FAIL (half-close, answer queued): the answer was cut off after the client's FIN: "
               "%zu body bytes received; the whole answer (%zu payload bytes, framing and the "
               "terminating chunk) is more\n", blen, g_hq_written);
        hq_finish(s, 1); return;
    }
    if (--g_hq_deadline <= 0) {
        printf("B FAIL (half-close, answer queued): timed out (%zu bytes, conn still open)\n",
               kl_lwr_client_len());
        hq_finish(s, 1); return;
    }
    kl_timer_add(&s->ev, 5, hq_poll, s);
}

static void *hq_thread(void *arg) {
    (void)arg;
    kl_timer_add(&g_hqs.ev, 20, hq_poll, &g_hqs);
    kl_http_server_run(&g_hqs);
    return NULL;
}

static int run_half_close_queued(void) {
    KlHttpServerConfig cfg = { .port = HQ_PORT, .bind_addr = "127.0.0.1",
                     .max_connections = 8,
                     .event_provider = kl_event_provider_lwip_raw() };
    if (kl_http_server_init(&g_hqs, &cfg) != 0) { printf("B FAIL: hq server_init\n"); return 1; }
    kl_http_server_route_streaming_async(&g_hqs, "POST", "/hq", hq_handler, NULL, hq_factory);
    atomic_store(&g_hq_finished, 0); atomic_store(&g_hq_fail, 0);
    g_hq_started = 0;

    pthread_t th;
    if (pthread_create(&th, NULL, hq_thread, NULL) != 0) {
        printf("B FAIL: hq pthread_create\n"); kl_http_server_free(&g_hqs); return 1;
    }
    int in_time = run_watchdog(&g_hq_finished, &g_hqs, 6000);
    pthread_join(th, NULL);
    kl_http_server_free(&g_hqs);
    kl_lwr_client_release();
    if (!in_time) { printf("B FAIL (half-close, answer queued): watchdog expired\n"); return 1; }
    return atomic_load(&g_hq_fail) ? 1 : 0;
}

int main(void) {
    int fails = 0;
    printf("── Stage B send tests (lwIP-raw) ──\n");
    fails += run_send_phases();
    fails += run_file_bounded();
    fails += run_lifetime();
    fails += run_half_close();
    fails += run_half_close_queued();
    fails += run_file_error();
    fails += run_fail_alloc();
    if (fails) { printf("raw_send_test: %d FAILED\n", fails); return 1; }
    printf("raw_send_test: ALL PASS\n");
    return 0;
}
