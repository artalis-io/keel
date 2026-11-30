/*
 * raw_ident_test.c: the identity of an outbound (client) connection on the lwIP-raw provider.
 *
 * Drives the glue directly (kl_lwr_*), as the provider does for the async KlHttpClient, against a
 * raw lwIP peer in this file that can reset any accepted connection (tcp_abort sends an RST). All
 * in-process over the loopback netif (NO_SYS=1, one thread). Deterministic: lwIP's memp pools are
 * LIFO, so a freed pcb's address is the next tcp_new's, and the scenarios below rely on exactly
 * that reuse.
 *
 * A client handle must name its own connection, and nothing else, for its whole life:
 *
 *   I1  rewatch + reset. The client connects with watcher tag T1 and later records another tag
 *       T2 (the async client deletes and re-adds its watcher on a pool hit and on a body
 *       pause/resume). A peer reset then still reaches the client: its watcher is relayed
 *       readable, a recv reports EOF, and its close leaves a later connection (which lwIP gave
 *       the freed pcb's address) untouched.
 *   I2  rewatch + tag reuse. As I1, and a second client is registered under T1 (the allocator
 *       reused the freed watcher's address). The reset of the first client marks the first
 *       client dead, never the second: the second still sends and is not at EOF.
 *   I3  pcb address reuse. A client dies by a peer reset; a watcher it re-adds afterwards is
 *       relayed the EOF; a new client takes the freed pcb's address. The dead client's peek,
 *       recv and send report the dead connection (EOF / failure), and its close leaves the new
 *       connection alone.
 *   I4  stale handle. A client is closed; a new client takes its slot. Every op through the
 *       closed client's handle (close, send, peek, recv, watch) is a no-op or a failure, and
 *       never reaches the new client.
 *   I5  socket lifecycle edges. After tcp_new, bind and listen the socket's handle is stale:
 *       local_port, abort and close through it are no-ops (the listener lives on), and every
 *       slot can be taken again. A socket() on a full slot table fails cleanly and leaks no
 *       pcb. A connect that fails locally leaves the slot dead (still reserved) until the
 *       caller closes it, and that close frees it. kl_lwr_tcp_local_port refuses a stale
 *       handle and a pointer that is not the listener without reading through it.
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

#define ID_PORT   7880
#define LISTEN_PORT 7881
#define CONN_CAP  16
#define MAX_PEERS 8
#define TICKS     64

static const uint8_t LO[4] = { 127, 0, 0, 1 };

static int g_fail;
#define CHECK(cond, ...)                                                                       \
    do {                                                                                       \
        if (!(cond)) { printf("FAIL "); printf(__VA_ARGS__); printf("\n"); g_fail++; }         \
        else         { printf("ok   "); printf(__VA_ARGS__); printf("\n"); }                  \
    } while (0)

/* ── the raw lwIP peer: accepts, discards what it receives, resets on demand ── */
static struct tcp_pcb *g_peer[MAX_PEERS];
static int g_npeer;

static void peer_err(void *arg, err_t err) {
    (void)err;
    intptr_t i = (intptr_t)arg;
    if (i >= 0 && i < MAX_PEERS) g_peer[i] = NULL;   /* lwIP freed it */
}
static err_t peer_recv(void *arg, struct tcp_pcb *tpcb, struct pbuf *p, err_t err) {
    (void)arg; (void)err;
    if (p) { tcp_recved(tpcb, p->tot_len); pbuf_free(p); }
    return ERR_OK;
}
static err_t peer_accept(void *arg, struct tcp_pcb *newpcb, err_t err) {
    (void)arg;
    if (err != ERR_OK || newpcb == NULL || g_npeer >= MAX_PEERS) return ERR_VAL;
    intptr_t i = g_npeer++;
    g_peer[i] = newpcb;
    tcp_arg(newpcb, (void *)i);
    tcp_recv(newpcb, peer_recv);
    tcp_err(newpcb, peer_err);
    return ERR_OK;
}
/* Reset peer i: tcp_abort frees our side now and sends an RST the client sees on a later tick. */
static void peer_reset(int i) {
    struct tcp_pcb *p = g_peer[i];
    if (!p) return;
    g_peer[i] = NULL;
    tcp_arg(p, NULL);
    tcp_recv(p, NULL);
    tcp_err(p, NULL);
    tcp_abort(p);
}
static void peers_reset_all(void) {
    for (int i = 0; i < g_npeer; i++) peer_reset(i);
    g_npeer = 0;
}

/* ── driving the glue ── */
static void *g_ctx;

static void tick(int n) {
    for (int i = 0; i < n; i++) kl_lwr_lwip_tick(kl_lwr_ctx_loopif(g_ctx));
}

/* Tick until the connect for `tag` surfaces (1 = connected, 0 = failed, -1 = never surfaced). */
static int await_connect(void *tag) {
    for (int t = 0; t < TICKS; t++) {
        tick(1);
        KlLwrRecord recs[16];
        int n = kl_lwr_drain(g_ctx, recs, 16);
        for (int i = 0; i < n; i++)
            if (recs[i].kind == KL_LWR_CONNECT && recs[i].owner == tag) return recs[i].ok;
    }
    return -1;
}

/* Is `tag` relayed with READ readiness this pass? Collects every ready tag into *others too. */
static int relayed_readable(void *tag, int *other_tags) {
    int cursor = 0, hit = 0;
    void *w = NULL;
    unsigned mask = 0;
    if (other_tags) *other_tags = 0;
    while (kl_lwr_next_client_ready(g_ctx, &cursor, &w, &mask)) {
        if (!(mask & KL_LWR_EV_READ)) continue;
        if (w == tag) hit = 1;
        else if (other_tags) (*other_tags)++;
    }
    return hit;
}

static void *client_connect(void *tag) {
    void *h = kl_lwr_tcp_new();
    if (!h) return NULL;
    if (kl_lwr_connect(g_ctx, h, LO, ID_PORT, tag) != 0) { kl_lwr_tcp_close(g_ctx, h); return NULL; }
    return h;
}

static long cli_recv(void *h, int *wb) {
    char b[64];
    return kl_lwr_client_recv(g_ctx, h, b, sizeof(b), wb);
}
static long cli_peek(void *h, int *wb) {
    char b[64];
    return kl_lwr_client_peek(g_ctx, h, b, sizeof(b), wb);
}
static long cli_send(void *h) {
    int wb = 0;
    return kl_lwr_client_send(g_ctx, h, "x", 1, &wb);
}

/* Watcher tags: stand-ins for the tagged KlWatcher udata (only compared, never dereferenced). */
static char TAG_A[1], TAG_B[1], TAG_C[1];

/* I1: the reset of a client whose watcher was re-added reaches it. */
static void case_rewatch_reset(void) {
    printf("-- I1 rewatch + reset --\n");
    void *a = client_connect(TAG_A);
    CHECK(a != NULL, "I1 client A created and connecting");
    if (!a) return;
    CHECK(await_connect(TAG_A) == 1, "I1 client A connected");
    tick(4);
    kl_lwr_client_watch(g_ctx, a, KL_LWR_EV_READ, TAG_B);   /* watcher re-added: a new tag */
    CHECK(cli_send(a) > 0, "I1 client A sends while live");
    tick(4);

    peer_reset(0);
    tick(8);

    CHECK(relayed_readable(TAG_B, NULL), "I1 reset relayed READ to A's current watcher");
    int wb = 0;
    long r = cli_recv(a, &wb);
    CHECK(r == 0, "I1 recv on A after the reset is EOF (got %ld, would_block=%d)", r, wb);
    CHECK(cli_send(a) < 0, "I1 send on A after the reset fails");

    /* A later connection takes the freed pcb's address; A's close must not reach it. */
    void *b = client_connect(TAG_C);
    CHECK(b != NULL, "I1 client B created");
    if (b) {
        CHECK(await_connect(TAG_C) == 1, "I1 client B connected");
        tick(4);
        kl_lwr_tcp_close(g_ctx, a);
        a = NULL;
        tick(4);
        CHECK(cli_send(b) > 0, "I1 client B still sends after A's close");
        wb = 0;
        r = cli_recv(b, &wb);
        CHECK(r < 0 && wb, "I1 client B is not at EOF after A's close (got %ld, would_block=%d)", r, wb);
        kl_lwr_tcp_close(g_ctx, b);
    }
    if (a) kl_lwr_tcp_close(g_ctx, a);
    peers_reset_all();
    tick(16);
}

/* I2: a reused watcher tag never routes one client's reset to another client. */
static void case_tag_reuse(void) {
    printf("-- I2 rewatch + tag reuse --\n");
    void *a = client_connect(TAG_A);
    CHECK(a != NULL, "I2 client A created");
    if (!a) return;
    CHECK(await_connect(TAG_A) == 1, "I2 client A connected");
    kl_lwr_client_watch(g_ctx, a, KL_LWR_EV_READ, TAG_B);   /* A's old watcher (TAG_A) freed */

    void *b = client_connect(TAG_A);                         /* ...and its address reused by B */
    CHECK(b != NULL, "I2 client B created under A's old tag");
    if (!b) { kl_lwr_tcp_close(g_ctx, a); peers_reset_all(); tick(16); return; }
    CHECK(await_connect(TAG_A) == 1, "I2 client B connected");
    kl_lwr_client_watch(g_ctx, b, KL_LWR_EV_READ, TAG_A);
    tick(4);

    peer_reset(0);                                           /* reset A only */
    tick(8);

    int others = 0;
    CHECK(relayed_readable(TAG_B, &others), "I2 reset relayed READ to A's current watcher");
    CHECK(others == 0, "I2 no other watcher relayed readable (%d)", others);
    int wb = 0;
    long r = cli_recv(a, &wb);
    CHECK(r == 0, "I2 recv on A is EOF (got %ld, would_block=%d)", r, wb);
    wb = 0;
    r = cli_recv(b, &wb);
    CHECK(r < 0 && wb, "I2 client B is not at EOF (got %ld, would_block=%d)", r, wb);
    CHECK(cli_send(b) > 0, "I2 client B still sends");

    kl_lwr_tcp_close(g_ctx, a);
    kl_lwr_tcp_close(g_ctx, b);
    peers_reset_all();
    tick(16);
}

/* I3: a dead client's handle never names the connection that took its pcb's address. */
static void case_pcb_reuse(void) {
    printf("-- I3 pcb address reuse --\n");
    void *a = client_connect(TAG_A);
    CHECK(a != NULL, "I3 client A created");
    if (!a) return;
    CHECK(await_connect(TAG_A) == 1, "I3 client A connected");
    kl_lwr_client_watch(g_ctx, a, KL_LWR_EV_READ, TAG_A);
    tick(4);

    peer_reset(0);
    tick(8);
    kl_lwr_client_watch(g_ctx, a, KL_LWR_EV_READ, TAG_C);   /* re-added after the reset */
    CHECK(relayed_readable(TAG_C, NULL), "I3 a watcher re-added after the reset is relayed EOF");
    int wb = 0;
    long r = cli_recv(a, &wb);
    CHECK(r == 0, "I3 recv on A after the reset is EOF (got %ld, would_block=%d)", r, wb);

    void *b = client_connect(TAG_B);                         /* takes A's freed pcb address */
    CHECK(b != NULL, "I3 client B created");
    if (!b) { kl_lwr_tcp_close(g_ctx, a); peers_reset_all(); tick(16); return; }
    CHECK(await_connect(TAG_B) == 1, "I3 client B connected");
    kl_lwr_client_watch(g_ctx, b, KL_LWR_EV_READ, TAG_B);
    tick(4);

    wb = 0;
    r = cli_peek(a, &wb);
    CHECK(r == 0, "I3 peek on dead A is EOF, not B's state (got %ld, would_block=%d)", r, wb);
    wb = 0;
    r = cli_recv(a, &wb);
    CHECK(r == 0, "I3 recv on dead A is EOF (got %ld, would_block=%d)", r, wb);
    CHECK(cli_send(a) < 0, "I3 send on dead A fails instead of writing to B");

    kl_lwr_tcp_close(g_ctx, a);
    tick(4);
    CHECK(cli_send(b) > 0, "I3 client B still sends after dead A's close");
    wb = 0;
    r = cli_recv(b, &wb);
    CHECK(r < 0 && wb, "I3 client B is not at EOF after dead A's close (got %ld, would_block=%d)",
          r, wb);

    kl_lwr_tcp_close(g_ctx, b);
    peers_reset_all();
    tick(16);
}

/* I4: a closed client's handle never names the client that took its slot. */
static void case_stale_handle(void) {
    printf("-- I4 stale handle --\n");
    void *a = client_connect(TAG_A);
    CHECK(a != NULL, "I4 client A created");
    if (!a) return;
    CHECK(await_connect(TAG_A) == 1, "I4 client A connected");
    kl_lwr_tcp_close(g_ctx, a);                              /* A is closed; `a` is stale now */
    peers_reset_all();
    tick(16);

    void *b = client_connect(TAG_B);
    CHECK(b != NULL, "I4 client B created");
    if (!b) return;
    CHECK(await_connect(TAG_B) == 1, "I4 client B connected");
    kl_lwr_client_watch(g_ctx, b, KL_LWR_EV_READ, TAG_B);
    tick(4);

    int wb = 0;
    CHECK(kl_lwr_client_send(g_ctx, a, "x", 1, &wb) < 0, "I4 send on stale A fails");
    wb = 0;
    long r = cli_peek(a, &wb);
    CHECK(r < 0 && !wb, "I4 peek on stale A fails (got %ld, would_block=%d)", r, wb);
    kl_lwr_client_watch(g_ctx, a, KL_LWR_EV_READ, TAG_C);   /* must not retag B */
    kl_lwr_tcp_abort(g_ctx, a);                              /* must not abort B */
    kl_lwr_tcp_close(g_ctx, a);                              /* must not close B */
    tick(4);
    CHECK(cli_send(b) > 0, "I4 client B still sends after stale A's abort and close");
    wb = 0;
    r = cli_recv(b, &wb);
    CHECK(r < 0 && wb, "I4 client B is not at EOF (got %ld, would_block=%d)", r, wb);
    int others = 0;
    CHECK(!relayed_readable(TAG_C, &others), "I4 stale A's watch did not retag B");

    kl_lwr_tcp_close(g_ctx, b);
    peers_reset_all();
    tick(16);
}

/* Take every free slot (up to CONN_CAP + 1 tries); the handles go to `hs`. Returns the count. */
static int fill_slots(void **hs) {
    int n = 0;
    for (int i = 0; i < CONN_CAP + 1; i++) {
        void *h = kl_lwr_tcp_new();
        if (!h) break;
        hs[n++] = h;
    }
    return n;
}
static void close_all(void **hs, int n) {
    for (int i = 0; i < n; i++) kl_lwr_tcp_close(g_ctx, hs[i]);
}
/* Free lwIP pcbs right now: take raw pcbs until the pool refuses, then give them back. */
static int pcb_pool_free(void) {
    struct tcp_pcb *ps[64];
    int n = 0;
    while (n < 64 && (ps[n] = tcp_new()) != NULL) n++;
    for (int i = 0; i < n; i++) tcp_abort(ps[i]);
    return n;
}

static void case_lifecycle_edges(void) {
    printf("-- I5 socket lifecycle edges --\n");
    void *hs[CONN_CAP + 1];

    /* listen releases the socket's slot: its handle is stale, the listener is a pcb */
    void *h = kl_lwr_tcp_new();
    CHECK(h != NULL, "I5 listener socket created");
    if (!h) return;
    CHECK(kl_lwr_tcp_bind(h, LO, LISTEN_PORT) == 0, "I5 bind");
    CHECK(kl_lwr_tcp_local_port(h) == LISTEN_PORT, "I5 local_port through the bound socket");
    void *lp = kl_lwr_tcp_listen(g_ctx, h);
    CHECK(lp != NULL && lp != h, "I5 listen returns the relocated listen pcb, not the handle");
    if (!lp) return;
    uint16_t sp = kl_lwr_tcp_local_port(h);
    CHECK(sp == 0, "I5 local_port through the listened socket's stale handle is 0 (got %u)", sp);
    CHECK(kl_lwr_tcp_local_port(lp) == LISTEN_PORT, "I5 local_port of the listen pcb");
    int n = fill_slots(hs);
    CHECK(n == CONN_CAP, "I5 every slot is free again after listen (%d of %d)", n, CONN_CAP);
    close_all(hs, n);
    if (sp == 0) {   /* a live slot holding the freed pcb would make these touch freed memory */
        kl_lwr_tcp_abort(g_ctx, h);
        kl_lwr_tcp_close(g_ctx, h);
        CHECK(kl_lwr_listen_pcb(g_ctx) == lp, "I5 abort and close through the stale handle "
                                              "leave the listener alone");
        CHECK(kl_lwr_tcp_local_port(lp) == LISTEN_PORT, "I5 the listener still has its port");
    }
    kl_lwr_tcp_close(g_ctx, lp);
    CHECK(kl_lwr_listen_pcb(g_ctx) == NULL, "I5 listener closed");

    /* a full slot table: socket() fails cleanly, without leaking the pcb it took */
    n = fill_slots(hs);
    CHECK(n == CONN_CAP, "I5 the table fills to its capacity (%d)", n);
    int before = pcb_pool_free();
    int refused = 0;
    for (int i = 0; i < 50; i++) if (kl_lwr_tcp_new() == NULL) refused++;
    int after = pcb_pool_free();
    CHECK(refused == 50, "I5 socket() on a full table fails (%d of 50)", refused);
    CHECK(after >= before, "I5 the refused sockets leaked no pcb (free %d before, %d after)",
          before, after);
    close_all(hs, n);

    /* a local connect failure: the slot stays reserved (dead) until the caller's close */
    void *a = client_connect(TAG_A);
    CHECK(a != NULL, "I5 client A connecting");
    if (!a) return;
    int rc = kl_lwr_connect(g_ctx, a, LO, ID_PORT, TAG_A);   /* not CLOSED: tcp_connect refuses */
    CHECK(rc != 0, "I5 a second connect on A fails locally");
    int wb = 0;
    long r = cli_recv(a, &wb);
    CHECK(r == 0, "I5 A is dead after the failed connect: recv is EOF (got %ld)", r);
    CHECK(cli_send(a) < 0, "I5 A is dead: send fails");
    n = fill_slots(hs);
    CHECK(n == CONN_CAP - 1, "I5 A's dead slot stays reserved until its close (%d free)", n);
    close_all(hs, n);
    kl_lwr_tcp_close(g_ctx, a);
    n = fill_slots(hs);
    CHECK(n == CONN_CAP, "I5 A's close frees its slot (%d free)", n);
    close_all(hs, n);
    wb = 0;
    CHECK(cli_recv(a, &wb) < 0, "I5 A's handle is stale after its close");

    /* local_port refuses a stale handle and any pointer that is not the listener */
    static uint8_t not_a_pcb[512];
    memset(not_a_pcb, 0xff, sizeof(not_a_pcb));
    void *b = kl_lwr_tcp_new();                    /* takes A's slot, a newer generation */
    CHECK(b != NULL && kl_lwr_tcp_bind(b, LO, LISTEN_PORT + 1) == 0, "I5 socket B bound");
    CHECK(kl_lwr_tcp_local_port(a) == 0, "I5 local_port of a stale handle is 0, not B's port");
    if (b) kl_lwr_tcp_close(g_ctx, b);
    CHECK(kl_lwr_tcp_local_port(not_a_pcb) == 0, "I5 local_port of a non-handle pointer is 0");
    CHECK(kl_lwr_tcp_local_port(NULL) == 0, "I5 local_port of NULL is 0");
    kl_lwr_tcp_close(g_ctx, not_a_pcb);       /* not ours: no-ops */
    kl_lwr_tcp_abort(g_ctx, not_a_pcb);

    peers_reset_all();
    tick(16);
}

int main(void) {
    KlAllocator alloc = kl_allocator_default();
    g_ctx = kl_lwr_ctx_create(&alloc, CONN_CAP);
    if (!g_ctx) { printf("FAIL ctx create\n"); return 1; }

    struct tcp_pcb *lp = tcp_new();
    ip_addr_t any;
    IP_ADDR4(&any, 127, 0, 0, 1);
    if (!lp || tcp_bind(lp, &any, ID_PORT) != ERR_OK) { printf("FAIL peer bind\n"); return 1; }
    lp = tcp_listen(lp);
    if (!lp) { printf("FAIL peer listen\n"); return 1; }
    tcp_accept(lp, peer_accept);

    case_rewatch_reset();
    case_tag_reuse();
    case_pcb_reuse();
    case_stale_handle();
    case_lifecycle_edges();

    tcp_accept(lp, NULL);
    tcp_close(lp);
    tick(4);
    kl_lwr_ctx_destroy(g_ctx);

    if (g_fail) { printf("raw_ident_test: %d FAILED\n", g_fail); return 1; }
    printf("raw_ident_test: ALL PASS\n");
    return 0;
}
