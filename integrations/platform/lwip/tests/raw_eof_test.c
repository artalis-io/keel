/*
 * raw_eof_test.c: how an armed receive on an accepted lwIP-raw connection ends.
 *
 * The completion contract (src/completion.h, KL_COMP_READ) tells an orderly end of the peer's input
 * (its FIN: ok=1 with no bytes) from a failure (a reset, an error, a dead connection: ok=0), and the
 * HTTP driver relies on it: after a FIN it still sends what it has queued (a streamed answer, a
 * linger's tail, a close_notify), after a failure it closes at once. The backend reads the glue's
 * answer from kl_lwr_next_readable (*closed: KL_LWR_READ_DATA / _EOF / _FAILED). Drives the glue
 * directly, against a raw lwIP client in this file, in-process over the loopback netif (NO_SYS=1,
 * one thread):
 *
 *   fin: FIN. The client shuts down its sending side: the armed receive ends as KL_LWR_READ_EOF.
 *   data-fin: data, then FIN. The bytes come first (KL_LWR_READ_DATA, taken whole), then, re-armed, the
 *       end (KL_LWR_READ_EOF).
 *   reset: reset. The client aborts (an RST): the receive fails (KL_LWR_READ_FAILED).
 *   fin-reset: FIN, then reset. The FIN is not scanned before the RST arrives: the connection is dead, so
 *       the receive fails (KL_LWR_READ_FAILED), not an orderly end.
 * Each case scans exactly one completion for the armed receive, never a second.
 *
 * Must be ASan+UBSan+LSan-clean.
 *
 * SPDX-License-Identifier: MIT
 */
#include <keel/allocator.h>

#include "lwip_raw_glue.h"

#include "lwip/tcp.h"
#include "lwip/ip_addr.h"
#include "lwip/pbuf.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define EOF_PORT 7890
#define CONN_CAP 8
#define TICKS    64

static const uint8_t LO[4] = { 127, 0, 0, 1 };

static int g_fail;
#define CHECK(cond, ...)                                                                       \
    do {                                                                                       \
        if (!(cond)) { printf("FAIL "); printf(__VA_ARGS__); printf("\n"); g_fail++; }         \
        else         { printf("ok   "); printf(__VA_ARGS__); printf("\n"); }                  \
    } while (0)

static void *g_ctx;

static void tick(int n) {
    for (int i = 0; i < n; i++) kl_lwr_lwip_tick(kl_lwr_ctx_loopif(g_ctx));
}

/* ── the raw lwIP client: connects, discards what it receives, ends on demand ── */
static struct tcp_pcb *g_cli;
static int g_cli_connected;

static void cli_err(void *arg, err_t err) {
    (void)arg; (void)err;
    g_cli = NULL;   /* lwIP freed it */
}
static err_t cli_recv(void *arg, struct tcp_pcb *tpcb, struct pbuf *p, err_t err) {
    (void)arg; (void)err;
    if (p) { tcp_recved(tpcb, p->tot_len); pbuf_free(p); }
    return ERR_OK;
}
static err_t cli_connected(void *arg, struct tcp_pcb *tpcb, err_t err) {
    (void)arg; (void)tpcb;
    g_cli_connected = (err == ERR_OK);
    return ERR_OK;
}
static int cli_start(void) {
    g_cli_connected = 0;
    g_cli = tcp_new();
    if (!g_cli) return -1;
    tcp_err(g_cli, cli_err);
    tcp_recv(g_cli, cli_recv);
    ip_addr_t dst;
    IP_ADDR4(&dst, LO[0], LO[1], LO[2], LO[3]);
    if (tcp_connect(g_cli, &dst, EOF_PORT, cli_connected) != ERR_OK) {
        tcp_abort(g_cli);   /* cli_err clears g_cli */
        g_cli = NULL;
        return -1;
    }
    return 0;
}
/* Free the client pcb without its callbacks (a leftover after the case ended). */
static void cli_drop(void) {
    if (!g_cli) return;
    struct tcp_pcb *p = g_cli;
    g_cli = NULL;
    tcp_arg(p, NULL);
    tcp_recv(p, NULL);
    tcp_err(p, NULL);
    tcp_abort(p);
}

/* Tick until the glue surfaces the client's accept; its handle, or NULL. */
static void *await_accept(void) {
    for (int t = 0; t < TICKS; t++) {
        tick(1);
        KlLwrRecord recs[16];
        int n = kl_lwr_drain(g_ctx, recs, 16);
        for (int i = 0; i < n; i++)
            if (recs[i].kind == KL_LWR_ACCEPT) return recs[i].accepted;
    }
    return NULL;
}

/* Scan every armed-and-ready connection once; the armed receive of `conn`'s outcome (a
 * KL_LWR_READ_* value) is returned, -1 if it is not ready. Counts the hits into *hits. As the
 * backend does, a hit consumes the arming. */
static int scan(void *conn, int *hits) {
    int cursor = 0, closed = -1, out = -1;
    void *owner = NULL, *h = NULL, *buf = NULL;
    size_t cap = 0;
    while (kl_lwr_next_readable(g_ctx, &cursor, &owner, &h, &buf, &cap, &closed)) {
        if (h != conn) continue;
        if (hits) (*hits)++;
        out = closed;
        kl_lwr_conn_disarm(g_ctx, h);
    }
    return out;
}

/* Tick until the armed receive of `conn` completes; its outcome, or -1 if it never did. */
static int await_read(void *conn) {
    for (int t = 0; t < TICKS; t++) {
        tick(1);
        int hits = 0;
        int r = scan(conn, &hits);
        if (hits) return r;
    }
    return -1;
}

static int g_owner;   /* the backend's KlStream*: any non-NULL token */
static char g_rbuf[256];

/* Accept the client's connection and arm one receive on it. */
static void *open_armed(const char *tag) {
    if (cli_start() != 0) { CHECK(0, "%s client connect issued", tag); return NULL; }
    void *acc = await_accept();
    CHECK(acc != NULL, "%s accepted", tag);
    if (!acc) return NULL;
    for (int t = 0; t < TICKS && !g_cli_connected; t++) tick(1);
    CHECK(g_cli_connected, "%s client connected", tag);
    kl_lwr_set_owner(g_ctx, acc, &g_owner);
    CHECK(kl_lwr_conn_arm(g_ctx, acc, g_rbuf, sizeof g_rbuf) == 0, "%s receive armed", tag);
    return acc;
}

static void close_conn(void *acc) {
    kl_lwr_tcp_close(g_ctx, acc);
    tick(8);
    cli_drop();
    tick(8);
}

static void case_fin(void) {
    printf("-- fin: FIN: an orderly end --\n");
    void *acc = open_armed("fin");
    if (!acc) return;
    CHECK(tcp_shutdown(g_cli, 0, 1) == ERR_OK, "fin: the client half-closes (FIN)");
    int r = await_read(acc);
    CHECK(r == KL_LWR_READ_EOF, "fin: the armed receive ends as an orderly end (got %d)", r);
    int hits = 0;
    tick(4);
    (void)scan(acc, &hits);
    CHECK(hits == 0, "fin: nothing more for the consumed receive (%d)", hits);
    close_conn(acc);
}

static void case_data_then_fin(void) {
    printf("-- data-fin: data, then FIN --\n");
    void *acc = open_armed("data-fin");
    if (!acc) return;
    CHECK(tcp_write(g_cli, "hello", 5, TCP_WRITE_FLAG_COPY) == ERR_OK && tcp_output(g_cli) == ERR_OK,
          "data-fin: the client sends 5 bytes");
    CHECK(tcp_shutdown(g_cli, 0, 1) == ERR_OK, "data-fin: then half-closes (FIN)");
    int r = await_read(acc);
    CHECK(r == KL_LWR_READ_DATA, "data-fin: the bytes come first (got %d)", r);
    size_t got = kl_lwr_take_staged(g_ctx, acc, g_rbuf, sizeof g_rbuf);
    CHECK(got == 5 && memcmp(g_rbuf, "hello", 5) == 0, "data-fin: the 5 bytes, whole (%zu)", got);
    CHECK(kl_lwr_conn_arm(g_ctx, acc, g_rbuf, sizeof g_rbuf) == 0, "data-fin: receive armed again");
    r = await_read(acc);
    CHECK(r == KL_LWR_READ_EOF, "data-fin: then the orderly end (got %d)", r);
    close_conn(acc);
}

static void case_reset(void) {
    printf("-- reset: reset: a failure --\n");
    void *acc = open_armed("reset");
    if (!acc) return;
    cli_drop();   /* tcp_abort: an RST */
    int r = await_read(acc);
    CHECK(r == KL_LWR_READ_FAILED, "reset: the armed receive fails (got %d)", r);
    close_conn(acc);
}

static void case_fin_then_reset(void) {
    printf("-- fin-reset: FIN, then reset before the receive is scanned --\n");
    void *acc = open_armed("fin-reset");
    if (!acc) return;
    CHECK(tcp_shutdown(g_cli, 0, 1) == ERR_OK, "fin-reset: the client half-closes (FIN)");
    tick(8);   /* the FIN lands; the receive is not scanned */
    cli_drop();   /* then an RST */
    int r = await_read(acc);
    CHECK(r == KL_LWR_READ_FAILED, "fin-reset: the receive fails: the connection is dead (got %d)", r);
    close_conn(acc);
}

int main(void) {
    KlAllocator alloc = kl_allocator_default();
    g_ctx = kl_lwr_ctx_create(&alloc, CONN_CAP);
    if (!g_ctx) { printf("FAIL ctx create\n"); return 1; }

    void *h = kl_lwr_tcp_new();
    if (!h || kl_lwr_tcp_bind(h, LO, EOF_PORT) != 0) { printf("FAIL listener bind\n"); return 1; }
    void *lp = kl_lwr_tcp_listen(g_ctx, h);
    if (!lp) { printf("FAIL listen\n"); return 1; }

    case_fin();
    case_data_then_fin();
    case_reset();
    case_fin_then_reset();

    kl_lwr_tcp_close(g_ctx, lp);
    tick(4);
    kl_lwr_ctx_destroy(g_ctx);

    if (g_fail) { printf("raw_eof_test: %d FAILED\n", g_fail); return 1; }
    printf("raw_eof_test: ALL PASS\n");
    return 0;
}
