/*
 * mock_efi_test.c: HOST failure-path test harness for the EFI network provider.
 *
 * QEMU happy-path runs never exercise the EFI completion-token LIFETIME failure paths
 * (timeouts, aborts, EBS), so this harness fakes the firmware in memory and scripts
 * those paths.
 *
 * It provides a scriptable fake EFI_BOOT_SERVICES + EFI_TCP4_PROTOCOL +
 * EFI_UDP4_PROTOCOL + EFI_SERVICE_BINDING_PROTOCOL, then drives the REAL provider TUs
 * (socket_efi_tcp4.c, socket_efi_udp4.c, event_efi.c: compiled host-side against these mock
 * headers) and asserts the token-lifetime invariants hold: every token reaches exactly one
 * terminal state (complete OR cancel-and-drained), close() reconciles outstanding
 * tokens, post-EBS every entry refuses without a firmware call, and the stale-guard
 * reads stable slot storage (no UAF).
 *
 * Built + run host-side under ASan+UBSan by build_mock_efi_test.sh. The token-lifetime
 * invariant is checked structurally: the mock tracks, per token, whether it is
 * outstanding, and asserts NO token is left outstanding at teardown.
 *
 * Exit 0 = all pass; non-zero = a failure was printed.
 */

#include "socket_efi_tcp4.h"
#include "socket_efi_udp4.h"              /* the datagram provider under test */
#include "../efi_udp4.h"   /* EFI_UDP4_* types for the UDP mock */
#include "event_efi.h"
#include "civil_time.h"                   /* cert validity-time conversion */
#include "wallclock_uefi.h"               /* EFI_TIME decode + unspecified-TZ policy */
#include "clock_snapshot.h"               /* TLS-platform-lifetime snapshot clock gate */

#include <keel/sockaddr.h>
#include <keel/datagram.h>           /* public KlDatagram facade (close e2e) */
#include <keel/datagram_detail.h>    /* opt-in KlDatagram layout (stack-allocate the handle) */
#include "../../../../src/datagram_open.h" /* kl_internal_datagram_teardown: synchronous owner-destruction */
#include <keel/allocator.h>          /* KlAllocator (KlCompLife tests) */
#include "allocator_uefi.h"          /* kl_uefi_allocator */
#include "../../../../tests/allocator_contract.h" /* the shared KlAllocator contract checker */
#include <keel/event_ctx.h>          /* KlEventCtx (end-to-end KlDatagram test) */
#include "../../../../src/completion_life.h" /* KlCompLife create/retain/release/mark_dead */
#include "../../../../src/socket.h"        /* KlSocketProvider, KlSocketOps, kl_handle_valid */
#include "../../../../src/completion.h"    /* KlCompletionOps, KlCompletionEvent, KL_COMP_* */
#include "../../../../src/completion_io.h" /* kl_internal_comp_post_connect: the posted-connect delete case */
#include "../../../../src/watcher_internal.h" /* kl_internal_watcher_add_detached: the connect's watcher */
#include <keel/event.h>
#include <keel/stream_detail.h>      /* KlStream layout (stack streams for the server io ops) */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* connect_now is exported by socket_efi_tcp4.c but not in the public header. */
int kl_uefi_socket_connect_now(KlSocketHandle fd);
/* Reach the completion ops behind the opaque KlEventOps.completion (const void*). */
#define COMP(ep) ((const KlCompletionOps *)(ep)->ops->completion)

/* ── test bookkeeping ───────────────────────────────────────────────────────── */
static int g_fail = 0;
static const char *g_case = "?";
#define T_CASE(name) do { g_case = (name); printf("\n=== %s ===\n", (name)); } while (0)
#define CHECK(cond, msg) do {                                              \
    if (!(cond)) { printf("  FAIL [%s]: %s\n", g_case, (msg)); g_fail = 1;}\
    else         { printf("  ok:   %s\n", (msg)); }                        \
} while (0)

/* ── controllable EBS flag (the fail-closed guard reads this) ──────────────────
 * socket_efi_tcp4.c / socket_efi_udp4.c / event_efi.c reference kl_uefi_after_ebs(); its real
 * definition lives in platform_uefi.c (not linked here). The harness owns it so we can
 * script the post-EBS fail-closed path. */
static int g_after_ebs = 0;
int kl_uefi_after_ebs(void);
int kl_uefi_after_ebs(void) { return g_after_ebs; }

#include <stddef.h>
/* kl_plat_random + kl_monotonic_ms (src/platform.h) are provided by libkeel.a's host platform
 * TU: pulled in once clock_snapshot.c references kl_monotonic_ms. We do NOT stub them here
 * (that would duplicate the symbols); the DNS query id being host-random is fine (the DNS mock
 * tests exercise timeout/quarantine, not a successful id-matched parse). */

/* ── controllable kl_uefi_wallclock ─────────────────────────────────────────────
 * clock_snapshot.c calls the REAL kl_uefi_wallclock (platform_uefi.c, GetTime): not linked
 * here; so the harness provides a scriptable one to drive the snapshot gate: a successful
 * clock (g_wc_fail=0 → returns g_wc_val) or an untrustworthy one (g_wc_fail=1 → -1). This lets
 * the mock exercise snapshot-succeeds and snapshot-refuses end-to-end. */
static int     g_wc_fail = 0;
static int64_t g_wc_val  = 1780272000LL;   /* 2026-06-01T00:00:00Z */
int kl_uefi_wallclock(int64_t *out_unix);
int kl_uefi_wallclock(int64_t *out_unix) {
    if (g_wc_fail) return -1;
    if (out_unix) *out_unix = g_wc_val;
    return 0;
}

/* clock_snapshot.c refuses to capture unless the platform is READY (monotonic timer armed):
 * kl_uefi_platform_ready() lives in platform_uefi.c (not linked here), so the harness provides a
 * scriptable one to drive the "timer failed -> snapshot must fail" case. Default: ready. */
static int g_plat_ready = 1;
int kl_uefi_platform_ready(void);
int kl_uefi_platform_ready(void) { return g_plat_ready; }

/* ── mock event objects ─────────────────────────────────────────────────────────
 * An EFI_EVENT in the mock is a pointer to MockEvent. CheckEvent(EFI_SUCCESS) iff
 * `signaled`. The token layer sets `signaled` by scripting; Cancel() signals with
 * EFI_ABORTED as the firmware would. */
typedef struct {
    int signaled;
    int closed;       /* CloseEvent called */
    int alive;        /* CreateEvent'd, not yet closed */
} MockEvent;

#define MAX_EVENTS 64
static MockEvent g_events[MAX_EVENTS];
static int       g_event_count;

/* ── scriptable token behavior ──────────────────────────────────────────────────
 * For each protocol op (Connect/Transmit/Receive/Close for TCP; Transmit/Receive for
 * UDP) we can script whether submitting the token immediately completes (signals its
 * event with a chosen status) or HANGS (leaves the event unsignaled → the provider's
 * pump times out → pump_or_cancel must Cancel+drain). */
typedef enum { TOK_COMPLETE_OK, TOK_HANG, TOK_COMPLETE_ERR } TokMode;
/* TOK_COMPLETE_ERR (Receive only): the token completes at once with this status. */
static EFI_STATUS g_tcp_receive_err = EFI_TIMEOUT;

static TokMode  g_tcp_connect_mode  = TOK_COMPLETE_OK;
static TokMode  g_tcp_transmit_mode = TOK_COMPLETE_OK;
static TokMode  g_tcp_receive_mode  = TOK_COMPLETE_OK;
static TokMode  g_tcp_close_mode    = TOK_COMPLETE_OK;
static TokMode  g_udp_transmit_mode = TOK_COMPLETE_OK;
static TokMode  g_udp_receive_mode  = TOK_COMPLETE_OK;

/* Adversarial scripting for the release-blocker paths:
 *  - g_cancel_signals=0 models a firmware whose Cancel does NOT retire the token
 *    (the cancel-drain then FAILS → the provider must QUARANTINE, never free).
 *  - g_tcp_poll_calls counts Poll() so a test can assert close() does NOT spin on a
 *    token whose terminal signal was already consumed.
 *  - g_tcp_rx_datalen_override (>0) forces an impossible received DataLength. */
static int      g_cancel_signals = 1;
static int      g_tcp_poll_calls = 0;
static UINT32   g_tcp_rx_datalen_override = 0;

/* ── firmware-call counters + token-lifetime tracking ──────────────────────────── */
static int g_tcp_cancel_calls;       /* Cancel(This, token != NULL) */
static int g_tcp_cancel_all_calls;   /* Cancel(This, NULL) */
static int g_udp_cancel_calls;       /* Cancel(This, token != NULL) */
static int g_udp_cancel_all_calls;   /* Cancel(This, NULL): udp close cancels all at once */
static int g_destroy_child_calls;
static int g_close_proto_calls;
static int g_free_pool_calls;
static int g_configure_null_calls;   /* Configure(This, NULL): teardown reset */
static int g_recycle_signals;        /* SignalEvent on an RxData RecycleSignal */

/* Any boot-service or protocol call bumps this: the EBS tests assert it stays 0. */
static int g_firmware_calls;
#define FW() (g_firmware_calls++)

/* Per-token outstanding tracker: a token whose event was created but never reached a
 * terminal (signaled) state is "outstanding". The token-lifetime rule says NONE may be
 * outstanding once the provider returns / closes. We approximate this by tracking each
 * submitted token's event and asserting it is signaled at the assertion points. */
typedef struct {
    void *token;   /* the completion-token pointer submitted */
    MockEvent *ev; /* its event */
    int outstanding;
} TokRec;
#define MAX_TOKS 64
static TokRec g_toks[MAX_TOKS];
static int    g_tok_count;

static void tok_submit(void *token, MockEvent *ev) {
    /* update if already tracked (tokens are reused across ops) */
    for (int i = 0; i < g_tok_count; i++)
        if (g_toks[i].token == token) { g_toks[i].ev = ev; g_toks[i].outstanding = 1; return; }
    if (g_tok_count < MAX_TOKS) {
        g_toks[g_tok_count].token = token;
        g_toks[g_tok_count].ev = ev;
        g_toks[g_tok_count].outstanding = 1;
        g_tok_count++;
    }
}
static void tok_terminal(void *token) {
    for (int i = 0; i < g_tok_count; i++)
        if (g_toks[i].token == token) { g_toks[i].outstanding = 0; return; }
}
static int outstanding_count(void) {
    int n = 0;
    for (int i = 0; i < g_tok_count; i++) if (g_toks[i].outstanding) n++;
    return n;
}
static void tok_reset(void) { g_tok_count = 0; }

/* ── server accept: armed Accept (listen) tokens + inbound-connection delivery ──────
 * m_tcp_Accept ARMS a listen token (records it, leaves it pending): a connection
 * "arrives" only when a test calls mock_deliver_connection(), which signals one armed
 * token with a fresh distinct child handle (mirroring the real async accept). */
#define MAX_ACCEPT_TOKS 8
static EFI_TCP4_LISTEN_TOKEN *g_accept_toks[MAX_ACCEPT_TOKS];
static int g_accept_tok_count;
static int g_accept_child_seq;                 /* fresh child-handle generator */
static int g_accept_child_objs[MAX_ACCEPT_TOKS + 8];  /* backing storage for child EFI_HANDLEs */

static void accept_reset(void) {
    for (int i = 0; i < MAX_ACCEPT_TOKS; i++) g_accept_toks[i] = NULL;
    g_accept_tok_count = 0;
    g_accept_child_seq = 0;
}

/* Simulate one inbound connection: signal the first armed-but-undelivered Accept
 * token with a fresh child handle. Returns 1 if a connection was delivered. */
static int mock_deliver_connection(void) {
    for (int i = 0; i < g_accept_tok_count; i++) {
        EFI_TCP4_LISTEN_TOKEN *lt = g_accept_toks[i];
        if (!lt) continue;
        MockEvent *e = (MockEvent *)lt->CompletionToken.Event;
        if (!e || e->signaled) continue;   /* already delivered / not yet consumed */
        lt->NewChildHandle = (EFI_HANDLE)&g_accept_child_objs[g_accept_child_seq++];
        lt->CompletionToken.Status = EFI_SUCCESS;
        e->signaled = 1;
        tok_terminal(&lt->CompletionToken);
        return 1;
    }
    return 0;
}

/* ── EFIAPI is empty on the host (non-x86 or gated); use plain funcs ───────────── */

/* ── mock boot services ─────────────────────────────────────────────────────────
 * We need one EFI_SERVICE_BINDING_PROTOCOL per (TCP4, UDP4) and one child EFI_TCP4/
 * UDP4 protocol vtable each. LocateHandleBuffer returns a 1-handle array; HandleProtocol
 * returns the matching SB. */

static EFI_BOOT_SERVICES        g_bs;
static EFI_SERVICE_BINDING_PROTOCOL g_tcp_sb;
static EFI_SERVICE_BINDING_PROTOCOL g_udp_sb;
static EFI_TCP4_PROTOCOL         g_tcp;
static EFI_UDP4_PROTOCOL         g_udp;

/* fake handles */
static int g_tcp_sb_handle_obj;   /* address used as an EFI_HANDLE */
static int g_udp_sb_handle_obj;
static int g_tcp_child_obj;
static int g_udp_child_obj;

/* GUID compare */
static int guid_eq(EFI_GUID *a, EFI_GUID *b) {
    return memcmp(a, b, sizeof(EFI_GUID)) == 0;
}
static EFI_GUID G_TCP_SB = EFI_TCP4_SERVICE_BINDING_PROTOCOL_GUID;
static EFI_GUID G_TCP    = EFI_TCP4_PROTOCOL_GUID;
static EFI_GUID G_UDP_SB = EFI_UDP4_SERVICE_BINDING_PROTOCOL_GUID;
static EFI_GUID G_UDP    = EFI_UDP4_PROTOCOL_GUID;

/* --- boot services ops --- */
/* Pool memory as firmware hands it out: EDK2 (MdeModulePkg/Core/Dxe/Mem/Pool.c) returns the data of
 * a 24-byte POOL_HEAD, so a block is 8-byte aligned and, from a 16-aligned page or block, 8 mod 16.
 * The mock does the same, so a host run catches code that assumes more than the 8 UEFI guarantees
 * (a plain malloc would hand out 16-aligned blocks and hide it). g_pool_fail_next fails the next
 * N AllocatePool calls. */
#define MOCK_POOL_HEAD 24
static int g_pool_fail_next;
static VOID *mock_pool_alloc(UINTN sz) {
    if (g_pool_fail_next > 0) { g_pool_fail_next--; return NULL; }
    unsigned char *raw = malloc((sz ? sz : 1) + MOCK_POOL_HEAD);
    if (!raw) return NULL;
    if ((uintptr_t)raw % 16 != 0) { fprintf(stderr, "mock pool: host malloc not 16-aligned\n"); abort(); }
    return raw + MOCK_POOL_HEAD;
}
static void mock_pool_free(VOID *buf) { free((unsigned char *)buf - MOCK_POOL_HEAD); }
static EFI_STATUS EFIAPI m_AllocatePool(UINTN t, UINTN sz, VOID **buf) {
    (void)t; FW(); *buf = mock_pool_alloc(sz); return *buf ? EFI_SUCCESS : EFI_OUT_OF_RESOURCES;
}
static EFI_STATUS EFIAPI m_FreePool(VOID *buf) { FW(); g_free_pool_calls++; mock_pool_free(buf); return EFI_SUCCESS; }

static EFI_STATUS EFIAPI m_CreateEvent(UINT32 type, UINTN tpl, VOID *nf, VOID *nc, EFI_EVENT *ev) {
    (void)type; (void)tpl; (void)nf; (void)nc; FW();
    if (g_event_count >= MAX_EVENTS) return EFI_OUT_OF_RESOURCES;
    MockEvent *e = &g_events[g_event_count++];
    e->signaled = 0; e->closed = 0; e->alive = 1;
    *ev = (EFI_EVENT)e;
    return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI m_CloseEvent(EFI_EVENT ev) {
    FW();
    MockEvent *e = (MockEvent *)ev;
    if (e) { e->closed = 1; e->alive = 0; }
    return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI m_CheckEvent(EFI_EVENT ev) {
    FW();
    MockEvent *e = (MockEvent *)ev;
    /* Real EFI CheckEvent CONSUMES a signaled event (returns SUCCESS once, then
     * de-signals). Modelling this faithfully is what lets the harness catch a caller
     * that CheckEvents a token whose terminal signal was ALREADY consumed (close
     * draining a connect token that a prior CheckEvent already retired). */
    if (e && e->signaled) { e->signaled = 0; return EFI_SUCCESS; }
    return EFI_NOT_READY;
}
static EFI_STATUS EFIAPI m_SignalEvent(EFI_EVENT ev) {
    FW();
    MockEvent *e = (MockEvent *)ev;
    if (e) { e->signaled = 1; g_recycle_signals++; }   /* only RxData recycle uses this */
    return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI m_Stall(UINTN us) { (void)us; FW(); return EFI_SUCCESS; }

static EFI_STATUS EFIAPI m_HandleProtocol(EFI_HANDLE h, EFI_GUID *g, VOID **iface) {
    (void)h; FW();
    if (guid_eq(g, &G_TCP_SB)) { *iface = &g_tcp_sb; return EFI_SUCCESS; }
    if (guid_eq(g, &G_UDP_SB)) { *iface = &g_udp_sb; return EFI_SUCCESS; }
    return EFI_UNSUPPORTED;
}
static EFI_STATUS EFIAPI m_LocateHandleBuffer(EFI_LOCATE_SEARCH_TYPE t, EFI_GUID *g,
                                              VOID *key, UINTN *n, EFI_HANDLE **buf) {
    (void)t; (void)key; FW();
    EFI_HANDLE *arr = mock_pool_alloc(sizeof(EFI_HANDLE));   /* the caller frees it with FreePool */
    if (!arr) { *n = 0; return EFI_OUT_OF_RESOURCES; }
    if (guid_eq(g, &G_TCP_SB))      arr[0] = (EFI_HANDLE)&g_tcp_sb_handle_obj;
    else if (guid_eq(g, &G_UDP_SB)) arr[0] = (EFI_HANDLE)&g_udp_sb_handle_obj;
    else { mock_pool_free(arr); *n = 0; return EFI_NOT_FOUND; }
    *n = 1; *buf = arr;
    return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI m_OpenProtocol(EFI_HANDLE h, EFI_GUID *g, VOID **iface,
                                        EFI_HANDLE a, EFI_HANDLE c, UINT32 attr) {
    (void)h; (void)a; (void)c; (void)attr; FW();
    if (guid_eq(g, &G_TCP)) { *iface = &g_tcp; return EFI_SUCCESS; }
    if (guid_eq(g, &G_UDP)) { *iface = &g_udp; return EFI_SUCCESS; }
    return EFI_UNSUPPORTED;
}
static EFI_STATUS EFIAPI m_CloseProtocol(EFI_HANDLE h, EFI_GUID *g, EFI_HANDLE a, EFI_HANDLE c) {
    (void)h; (void)g; (void)a; (void)c; FW(); g_close_proto_calls++; return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI m_LocateProtocol(EFI_GUID *g, VOID *reg, VOID **iface) {
    (void)g; (void)reg; FW(); *iface = NULL; return EFI_NOT_FOUND;
}

/* --- service binding --- */
static EFI_STATUS EFIAPI m_tcp_CreateChild(EFI_SERVICE_BINDING_PROTOCOL *This, EFI_HANDLE *ch) {
    (void)This; FW(); *ch = (EFI_HANDLE)&g_tcp_child_obj; return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI m_tcp_DestroyChild(EFI_SERVICE_BINDING_PROTOCOL *This, EFI_HANDLE ch) {
    (void)This; (void)ch; FW(); g_destroy_child_calls++; return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI m_udp_CreateChild(EFI_SERVICE_BINDING_PROTOCOL *This, EFI_HANDLE *ch) {
    (void)This; FW(); *ch = (EFI_HANDLE)&g_udp_child_obj; return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI m_udp_DestroyChild(EFI_SERVICE_BINDING_PROTOCOL *This, EFI_HANDLE ch) {
    (void)This; (void)ch; FW(); g_destroy_child_calls++; return EFI_SUCCESS;
}

/* --- TCP4 protocol --- */
static EFI_STATUS EFIAPI m_tcp_GetModeData(EFI_TCP4_PROTOCOL *This, VOID *s, EFI_TCP4_CONFIG_DATA *cd,
                                           VOID *ip, VOID *mnp, VOID *snp) {
    (void)This; (void)s; (void)ip; (void)mnp; (void)snp; FW();
    if (cd) {
        memset(cd, 0, sizeof(*cd));
        /* Fake accepted-peer so accept()'s GetModeData peer extraction yields a real
         * neutral KlSockAddr (10.0.0.9:5555). */
        cd->AccessPoint.RemoteAddress.Addr[0] = 10;
        cd->AccessPoint.RemoteAddress.Addr[3] = 9;
        cd->AccessPoint.RemotePort = 5555;
    }
    return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI m_tcp_Configure(EFI_TCP4_PROTOCOL *This, EFI_TCP4_CONFIG_DATA *cd) {
    (void)This; FW();
    if (cd == NULL) g_configure_null_calls++;
    return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI m_tcp_Routes(EFI_TCP4_PROTOCOL *This, BOOLEAN d, EFI_IPv4_ADDRESS *a,
                                      EFI_IPv4_ADDRESS *b, EFI_IPv4_ADDRESS *c) {
    (void)This; (void)d; (void)a; (void)b; (void)c; FW(); return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI m_tcp_Connect(EFI_TCP4_PROTOCOL *This, EFI_TCP4_CONNECTION_TOKEN *t) {
    (void)This; FW();
    MockEvent *e = (MockEvent *)t->CompletionToken.Event;
    tok_submit(&t->CompletionToken, e);
    if (g_tcp_connect_mode == TOK_COMPLETE_OK) {
        t->CompletionToken.Status = EFI_SUCCESS; e->signaled = 1; tok_terminal(&t->CompletionToken);
    }
    return EFI_SUCCESS;   /* submitted */
}
static EFI_STATUS EFIAPI m_tcp_Accept(EFI_TCP4_PROTOCOL *This, VOID *t) {
    (void)This; FW();
    EFI_TCP4_LISTEN_TOKEN *lt = (EFI_TCP4_LISTEN_TOKEN *)t;
    MockEvent *e = (MockEvent *)lt->CompletionToken.Event;
    lt->NewChildHandle = NULL;
    tok_submit(&lt->CompletionToken, e);   /* armed, pending: delivery is explicit */
    for (int i = 0; i < g_accept_tok_count; i++)
        if (g_accept_toks[i] == lt) return EFI_SUCCESS;   /* dedup re-arms of the same token */
    if (g_accept_tok_count < MAX_ACCEPT_TOKS) g_accept_toks[g_accept_tok_count++] = lt;
    return EFI_SUCCESS;
}
/* The last Transmit token left pending (TOK_HANG), so a test can complete it later
 * (mock_complete_hung_tcp_tx), and the bytes every accepted Transmit carried. */
static EFI_TCP4_IO_TOKEN *g_tcp_hung_tx;
static size_t             g_tcp_tx_bytes;
static EFI_STATUS EFIAPI m_tcp_Transmit(EFI_TCP4_PROTOCOL *This, EFI_TCP4_IO_TOKEN *t) {
    (void)This; FW();
    MockEvent *e = (MockEvent *)t->CompletionToken.Event;
    tok_submit(&t->CompletionToken, e);
    if (t->Packet.TxData) g_tcp_tx_bytes += t->Packet.TxData->DataLength;
    if (g_tcp_transmit_mode == TOK_COMPLETE_OK) {
        t->CompletionToken.Status = EFI_SUCCESS; e->signaled = 1; tok_terminal(&t->CompletionToken);
    } else {
        g_tcp_hung_tx = t;
    }
    return EFI_SUCCESS;
}
/* The firmware finishes the pending Transmit: the peer opened its window again. */
static int mock_complete_hung_tcp_tx(void) {
    EFI_TCP4_IO_TOKEN *t = g_tcp_hung_tx;
    if (!t) return 0;
    g_tcp_hung_tx = NULL;
    t->CompletionToken.Status = EFI_SUCCESS;
    ((MockEvent *)t->CompletionToken.Event)->signaled = 1;
    tok_terminal(&t->CompletionToken);
    return 1;
}
static EFI_STATUS EFIAPI m_tcp_Receive(EFI_TCP4_PROTOCOL *This, EFI_TCP4_IO_TOKEN *t) {
    (void)This; FW();
    MockEvent *e = (MockEvent *)t->CompletionToken.Event;
    tok_submit(&t->CompletionToken, e);
    if (g_tcp_receive_mode == TOK_COMPLETE_OK) {
        /* deliver 4 bytes into the posted RxData buffer */
        EFI_TCP4_RECEIVE_DATA *rx = t->Packet.RxData;
        if (rx && rx->FragmentTable[0].FragmentBuffer) {
            unsigned char *b = rx->FragmentTable[0].FragmentBuffer;
            b[0]='O'; b[1]='K'; b[2]='!'; b[3]='\n';
            /* an impossible (over-capacity) DataLength must be rejected, not
             * trusted into rx_len (which would let rx_consume read past rx_buf). */
            rx->DataLength = g_tcp_rx_datalen_override ? g_tcp_rx_datalen_override : 4;
        }
        t->CompletionToken.Status = EFI_SUCCESS; e->signaled = 1; tok_terminal(&t->CompletionToken);
    } else if (g_tcp_receive_mode == TOK_COMPLETE_ERR) {
        t->CompletionToken.Status = g_tcp_receive_err; e->signaled = 1; tok_terminal(&t->CompletionToken);
    }
    return EFI_SUCCESS;
}
/* A graceful Close against a peer with a zero window cannot finish (the FIN waits behind the
 * unsent data), while an abortive one (AbortOnClose: RST) completes at once, as in EDK2 TcpDxe.
 * g_tcp_graceful_close_hangs models that; g_tcp_close_aborts counts abortive Close calls. */
static int g_tcp_graceful_close_hangs;
static int g_tcp_close_aborts;
/* Firmware whose Cancel does not retire a pending Transmit (an older Tcp4Dxe, for one, does not
 * support Cancel at all; EDK2 TcpDxe does retire it). On such firmware only an abortive Close,
 * which flushes the connection, completes the Transmit, with EFI_ABORTED. g_tcp_tx_processing
 * models that for the pending (g_tcp_hung_tx) Transmit. */
static int g_tcp_tx_processing;
static int tx_is_processing(const void *t) {
    return g_tcp_tx_processing && g_tcp_hung_tx && t == (const void *)&g_tcp_hung_tx->CompletionToken;
}
static EFI_STATUS EFIAPI m_tcp_Close(EFI_TCP4_PROTOCOL *This, EFI_TCP4_CLOSE_TOKEN *t) {
    (void)This; FW();
    MockEvent *e = (MockEvent *)t->CompletionToken.Event;
    tok_submit(&t->CompletionToken, e);
    if (t->AbortOnClose) g_tcp_close_aborts++;
    if (t->AbortOnClose && g_tcp_tx_processing && g_tcp_hung_tx) {   /* the abort flushes it */
        EFI_TCP4_IO_TOKEN *tx = g_tcp_hung_tx;
        g_tcp_hung_tx = NULL;
        tx->CompletionToken.Status = EFI_ABORTED;
        ((MockEvent *)tx->CompletionToken.Event)->signaled = 1;
        tok_terminal(&tx->CompletionToken);
    }
    if (g_tcp_close_mode == TOK_COMPLETE_OK && (t->AbortOnClose || !g_tcp_graceful_close_hangs)) {
        t->CompletionToken.Status = EFI_SUCCESS; e->signaled = 1; tok_terminal(&t->CompletionToken);
    }
    return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI m_tcp_Cancel(EFI_TCP4_PROTOCOL *This, EFI_TCP4_COMPLETION_TOKEN *t) {
    (void)This; FW();
    if (t == NULL) {
        g_tcp_cancel_all_calls++;
        if (!g_cancel_signals) return EFI_SUCCESS;   /* firmware can't cancel: leaves tokens live */
        for (int i = 0; i < g_tok_count; i++)
            if (g_toks[i].outstanding && g_toks[i].ev) {
                if (tx_is_processing(g_toks[i].token)) continue;   /* not on a list Cancel walks */
                g_toks[i].ev->signaled = 1;          /* firmware signals the event */
                g_toks[i].outstanding = 0;
            }
        return EFI_SUCCESS;
    }
    g_tcp_cancel_calls++;
    if (!g_cancel_signals) return EFI_NOT_FOUND;     /* token not retired → drain will fail */
    if (tx_is_processing(t)) return EFI_NOT_FOUND;   /* processing Transmit: Cancel cannot see it */
    MockEvent *e = (MockEvent *)t->Event;
    if (e) e->signaled = 1;
    t->Status = EFI_ABORTED;
    tok_terminal(t);
    return EFI_SUCCESS;
}
/* g_tcp_poll_acks: the peer's ACK for the pending Transmit has arrived but the stack only
 * processes it (completing the Transmit) on the next Poll. */
static int g_tcp_poll_acks;
static EFI_STATUS EFIAPI m_tcp_Poll(EFI_TCP4_PROTOCOL *This) {
    (void)This; FW(); g_tcp_poll_calls++;
    if (g_tcp_poll_acks && g_tcp_hung_tx) { g_tcp_poll_acks = 0; (void)mock_complete_hung_tcp_tx(); }
    return EFI_SUCCESS;
}

/* --- UDP4 protocol (scriptable session + config for the socket_efi_udp4 tests) --- */
/* Scriptable Configure status (non-NULL cd), a non-NULL Configure counter (single-Configure
 * proof), and captured Rx-session + Tx-session so the provider tests can assert src/dest. */
static EFI_STATUS g_udp_configure_status = EFI_SUCCESS;
static int        g_udp_configure_calls  = 0;   /* non-NULL Configure (station/ephemeral) */
static uint8_t    g_udp_rx_src[4] = { 10, 0, 2, 3 };
static UINT16     g_udp_rx_src_port = 53;
static uint8_t    g_udp_rx_dst[4] = { 10, 0, 2, 15 };
static UINT16     g_udp_rx_dst_port = 49152;
static int        g_udp_tx_calls = 0;
static uint8_t    g_udp_tx_dst[4]; static UINT16 g_udp_tx_dport;
static uint8_t    g_udp_tx_src[4]; static UINT16 g_udp_tx_sport;
static UINT32     g_udp_tx_len;
static EFI_STATUS g_udp_transmit_ret    = EFI_SUCCESS;   /* the Transmit() CALL result (post accept/reject) */
static EFI_STATUS g_udp_transmit_status = EFI_SUCCESS;   /* the Tx token's terminal completion Status */

static EFI_STATUS EFIAPI m_udp_GetModeData(EFI_UDP4_PROTOCOL *This, EFI_UDP4_CONFIG_DATA *cd,
                                           VOID *ip, VOID *mnp, VOID *snp) {
    (void)This; (void)ip; (void)mnp; (void)snp; FW();
    if (cd) {   /* fake a resolved ephemeral station so get_local_addr yields a real addr */
        memset(cd, 0, sizeof(*cd));
        cd->StationAddress.Addr[0] = 10; cd->StationAddress.Addr[2] = 2; cd->StationAddress.Addr[3] = 15;
        cd->StationPort = 49152;
    }
    return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI m_udp_Configure(EFI_UDP4_PROTOCOL *This, EFI_UDP4_CONFIG_DATA *cd) {
    (void)This; FW();
    if (cd == NULL) { g_configure_null_calls++; return EFI_SUCCESS; }
    g_udp_configure_calls++;
    return g_udp_configure_status;   /* scriptable: force a Configure failure to test fail-close */
}
static EFI_STATUS EFIAPI m_udp_Groups(EFI_UDP4_PROTOCOL *This, BOOLEAN j, EFI_IPv4_ADDRESS *m) {
    (void)This; (void)j; (void)m; FW(); return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI m_udp_Routes(EFI_UDP4_PROTOCOL *This, BOOLEAN d, EFI_IPv4_ADDRESS *a,
                                      EFI_IPv4_ADDRESS *b, EFI_IPv4_ADDRESS *c) {
    (void)This; (void)d; (void)a; (void)b; (void)c; FW(); return EFI_SUCCESS;
}
/* firmware-owned RxData for the receive-OK path */
static unsigned char g_udp_resp[512];
static EFI_UDP4_RECEIVE_DATA g_udp_rxdata;
static MockEvent g_udp_recycle_ev;
/* The last UDP token the firmware ACCEPTED but did not complete (a TOK_HANG). The test uses
 * it to model a DELAYED firmware write into the token AFTER a datagram op is posted: the exact
 * condition that catches a stack-local token (write into a returned frame = ASan stack-use-after-
 * return) vs the socket_efi_udp4 stable per-slot storage (safe). */
static EFI_UDP4_COMPLETION_TOKEN *g_udp_hung_tok;
static EFI_STATUS EFIAPI m_udp_Transmit(EFI_UDP4_PROTOCOL *This, EFI_UDP4_COMPLETION_TOKEN *t) {
    (void)This; FW();
    g_udp_tx_calls++;
    /* Capture the session the provider built (must be fully built BEFORE this call: the
     * source-pin test asserts the SourceAddress landed here, proving no post-submit mutation). */
    EFI_UDP4_TRANSMIT_DATA *tx = t->Packet.TxData;
    if (tx) {
        g_udp_tx_len = tx->DataLength;
        if (tx->UdpSessionData) {
            for (int i = 0; i < 4; i++) g_udp_tx_dst[i] = tx->UdpSessionData->DestinationAddress.Addr[i];
            g_udp_tx_dport = tx->UdpSessionData->DestinationPort;
            for (int i = 0; i < 4; i++) g_udp_tx_src[i] = tx->UdpSessionData->SourceAddress.Addr[i];
            g_udp_tx_sport = tx->UdpSessionData->SourcePort;
        }
    }
    if (EFI_ERROR(g_udp_transmit_ret))
        return g_udp_transmit_ret;   /* firmware REJECTED the submit: no token accepted (post fails) */
    MockEvent *e = (MockEvent *)t->Event;
    tok_submit(t, e);
    if (g_udp_transmit_mode == TOK_COMPLETE_OK) {
        t->Status = g_udp_transmit_status; if (e) e->signaled = 1; tok_terminal(t);   /* scriptable terminal status */
    } else {
        g_udp_hung_tok = t;   /* firmware keeps this token address (will "write late") */
    }
    return EFI_SUCCESS;
}
static size_t g_udp_resp_len;    /* built by the caller before Receive */
static EFI_STATUS EFIAPI m_udp_Receive(EFI_UDP4_PROTOCOL *This, EFI_UDP4_COMPLETION_TOKEN *t) {
    (void)This; FW();
    MockEvent *e = (MockEvent *)t->Event;
    tok_submit(t, e);
    if (g_udp_receive_mode == TOK_COMPLETE_OK) {
        memset(&g_udp_rxdata, 0, sizeof(g_udp_rxdata));
        g_udp_rxdata.RecycleSignal = (EFI_EVENT)&g_udp_recycle_ev;
        g_udp_recycle_ev.signaled = 0;
        /* Per-datagram source + local (dest): the provider marshals these into the completion
         * event's peer/local. The source is the resolver's anti-spoof discriminator. */
        for (int i = 0; i < 4; i++) g_udp_rxdata.UdpSession.SourceAddress.Addr[i] = g_udp_rx_src[i];
        g_udp_rxdata.UdpSession.SourcePort = g_udp_rx_src_port;
        for (int i = 0; i < 4; i++) g_udp_rxdata.UdpSession.DestinationAddress.Addr[i] = g_udp_rx_dst[i];
        g_udp_rxdata.UdpSession.DestinationPort = g_udp_rx_dst_port;
        g_udp_rxdata.DataLength = (UINT32)g_udp_resp_len;
        g_udp_rxdata.FragmentCount = 1;
        g_udp_rxdata.FragmentTable[0].FragmentLength = (UINT32)g_udp_resp_len;
        g_udp_rxdata.FragmentTable[0].FragmentBuffer = g_udp_resp;
        t->Packet.RxData = &g_udp_rxdata;
        t->Status = EFI_SUCCESS; if (e) e->signaled = 1; tok_terminal(t);
    } else {
        g_udp_hung_tok = t;   /* firmware keeps this token address (will "write late") */
    }
    return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI m_udp_Cancel(EFI_UDP4_PROTOCOL *This, EFI_UDP4_COMPLETION_TOKEN *t) {
    (void)This; FW();
    if (t == NULL) {                               /* Cancel(NULL): cancel all (udp close) */
        g_udp_cancel_all_calls++;
        if (!g_cancel_signals) return EFI_SUCCESS;   /* firmware can't cancel → tokens stay live */
        for (int i = 0; i < g_tok_count; i++)
            if (g_toks[i].outstanding && g_toks[i].ev) {
                g_toks[i].ev->signaled = 1;
                g_toks[i].outstanding = 0;
            }
        return EFI_SUCCESS;
    }
    g_udp_cancel_calls++;
    if (!g_cancel_signals) return EFI_NOT_FOUND;   /* token not retired → drain fails */
    MockEvent *e = (MockEvent *)t->Event;
    if (e) e->signaled = 1;
    t->Status = EFI_ABORTED;
    tok_terminal(t);
    return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI m_udp_Poll(EFI_UDP4_PROTOCOL *This) { (void)This; FW(); return EFI_SUCCESS; }

/* ── wire up the vtables ────────────────────────────────────────────────────────── */
static void mock_init(void) {
    memset(&g_bs, 0, sizeof(g_bs));
    g_bs.AllocatePool = m_AllocatePool;
    g_bs.FreePool = m_FreePool;
    g_bs.CreateEvent = (EFI_STATUS (EFIAPI *)(UINT32, UINTN, VOID *, VOID *, EFI_EVENT *))m_CreateEvent;
    g_bs.CloseEvent = m_CloseEvent;
    g_bs.CheckEvent = m_CheckEvent;
    g_bs.SignalEvent = m_SignalEvent;
    g_bs.Stall = m_Stall;
    g_bs.HandleProtocol = m_HandleProtocol;
    g_bs.LocateHandleBuffer = m_LocateHandleBuffer;
    g_bs.OpenProtocol = m_OpenProtocol;
    g_bs.CloseProtocol = m_CloseProtocol;
    g_bs.LocateProtocol = m_LocateProtocol;

    g_tcp_sb.CreateChild = m_tcp_CreateChild;
    g_tcp_sb.DestroyChild = m_tcp_DestroyChild;
    g_udp_sb.CreateChild = m_udp_CreateChild;
    g_udp_sb.DestroyChild = m_udp_DestroyChild;

    g_tcp.GetModeData = m_tcp_GetModeData;
    g_tcp.Configure = m_tcp_Configure;
    g_tcp.Routes = m_tcp_Routes;
    g_tcp.Connect = m_tcp_Connect;
    g_tcp.Accept = m_tcp_Accept;
    g_tcp.Transmit = m_tcp_Transmit;
    g_tcp.Receive = m_tcp_Receive;
    g_tcp.Close = m_tcp_Close;
    g_tcp.Cancel = m_tcp_Cancel;
    g_tcp.Poll = m_tcp_Poll;

    g_udp.GetModeData = m_udp_GetModeData;
    g_udp.Configure = m_udp_Configure;
    g_udp.Groups = m_udp_Groups;
    g_udp.Routes = m_udp_Routes;
    g_udp.Transmit = m_udp_Transmit;
    g_udp.Receive = m_udp_Receive;
    g_udp.Cancel = m_udp_Cancel;
    g_udp.Poll = m_udp_Poll;
}

static void reset_counters(void) {
    g_tcp_cancel_calls = g_tcp_cancel_all_calls = g_udp_cancel_calls = g_udp_cancel_all_calls = 0;
    g_destroy_child_calls = g_close_proto_calls = g_free_pool_calls = 0;
    g_configure_null_calls = g_recycle_signals = g_firmware_calls = 0;
    g_cancel_signals = 1; g_tcp_poll_calls = 0; g_tcp_rx_datalen_override = 0;
    g_udp_transmit_mode = g_udp_receive_mode = TOK_COMPLETE_OK;
    g_udp_configure_status = EFI_SUCCESS; g_udp_configure_calls = 0;
    g_udp_transmit_ret = EFI_SUCCESS; g_udp_transmit_status = EFI_SUCCESS;
    g_udp_tx_calls = 0; g_udp_tx_len = 0; g_udp_hung_tok = NULL;
    g_tcp_hung_tx = NULL; g_tcp_tx_bytes = 0;
    g_tcp_graceful_close_hangs = 0; g_tcp_close_aborts = 0; g_tcp_tx_processing = 0; g_tcp_poll_acks = 0;
    tok_reset();
    accept_reset();
    g_event_count = 0;
    for (int i = 0; i < MAX_EVENTS; i++) memset(&g_events[i], 0, sizeof(g_events[i]));
}

/* ── tracking allocator + on_final counter for the KlCompLife tests ────────────────────
 * A KlAllocator over malloc that RECORDS live blocks, so a QUARANTINE test, which intentionally
 * leaks a KlCompLife forever (on_final must NEVER run), can reclaim that heap block at test end
 * WITHOUT running on_final (talloc_free_all frees it directly), keeping LSan clean while still
 * proving retention. Delivered/stale tests release normally (on_final frees the life via t_free). */
#define TALLOC_MAX 32
static struct { void *p[TALLOC_MAX]; int n; } g_talloc;
static void *t_malloc(void *c, size_t n) {
    (void)c; void *p = malloc(n ? n : 1);
    if (p && g_talloc.n < TALLOC_MAX) g_talloc.p[g_talloc.n++] = p;
    return p;
}
static int g_talloc_fail_realloc;   /* nonzero: the next realloc fails as the host's would */
static void *t_realloc(void *c, void *p, size_t o, size_t n) {
    (void)c; (void)o;
    void *q = g_talloc_fail_realloc ? NULL : realloc(p, n ? n : 1);
    g_talloc_fail_realloc = 0;
    if (!q) return NULL;                /* failed: p stays allocated, and tracked */
    for (int i = 0; i < g_talloc.n; i++) if (g_talloc.p[i] == p) { g_talloc.p[i] = q; return q; }
    if (q && g_talloc.n < TALLOC_MAX) g_talloc.p[g_talloc.n++] = q;
    return q;
}
static void t_free(void *c, void *p, size_t n) {
    (void)c; (void)n; if (!p) return;
    for (int i = 0; i < g_talloc.n; i++) if (g_talloc.p[i] == p) { g_talloc.p[i] = g_talloc.p[--g_talloc.n]; break; }
    free(p);
}
static KlAllocator g_ta = { .malloc = t_malloc, .realloc = t_realloc, .free = t_free, .ctx = NULL };
static void talloc_reset(void) { g_talloc.n = 0; }
static void talloc_free_all(void) { for (int i = 0; i < g_talloc.n; i++) free(g_talloc.p[i]); g_talloc.n = 0; }

/* The tracking double itself: a failed realloc leaves the old block live and tracked (so
 * talloc_free_all still reclaims it); a successful one replaces it; a free removes it. */
static void t_talloc_failed_realloc_keeps_block(void) {
    T_CASE("test allocator: a failed realloc keeps the old block tracked");
    talloc_reset();
    void *p = kl_malloc(&g_ta, 16);
    CHECK(p != NULL && g_talloc.n == 1 && g_talloc.p[0] == p, "malloc tracked");
    g_talloc_fail_realloc = 1;
    void *f = kl_realloc(&g_ta, p, 16, 32);
    CHECK(f == NULL, "injected realloc failure returns NULL");
    CHECK(g_talloc.n == 1 && g_talloc.p[0] == p, "old block still tracked (was overwritten with NULL)");
    void *q = kl_realloc(&g_ta, p, 16, 32);
    CHECK(q != NULL && g_talloc.n == 1 && g_talloc.p[0] == q, "successful realloc tracks the new block");
    kl_free(&g_ta, q, 32);
    CHECK(g_talloc.n == 0, "free untracks it");
    talloc_free_all();
}

static int g_on_final_ran;
static void mock_on_final(void *ctx) { (void)ctx; g_on_final_ran++; }
static int g_udp_e2e_drain_fired;
static void udp_e2e_on_drain(void *ud) { (void)ud; g_udp_e2e_drain_fired++; }

/* Fresh UDP datagram provider each test (re-inits the file-scope ctx over the fake bs). The
 * static slot pool is reclaimed as tests close their sockets; a quarantine test leaks one slot
 * by design, so the udp cases run before the pool is stressed. */
static void fresh_udp(void) {
    kl_uefi_udp_provider_reset();
    kl_uefi_udp_test_reset_pool();   /* reclaim by-design quarantine leaks so the fixed pool never exhausts */
    kl_uefi_udp_provider_init(&g_bs, (EFI_HANDLE)0x1);
}

/* Fresh provider each test (clears the slot pool + ctx). */
static const KlSocketProvider *fresh_provider(void) {
    kl_uefi_socket_provider_reset();
    return kl_uefi_socket_provider(&g_bs, (EFI_HANDLE)0x1);
}

/* Build a numeric-literal KlSockAddr (10.0.2.2:80). */
static void mk_addr(KlSockAddr *a) {
    uint8_t ip[4] = { 10, 0, 2, 2 };
    kl_sockaddr_from_ipv4(a, ip, 80);
}

/* ─────────────────────────────────────────────────────────────────────────────
 * connect timeout → close: Connect hangs → the connect helper Cancels+drains
 * → then close() completes with no outstanding tokens.
 * ───────────────────────────────────────────────────────────────────────────── */
static void t_connect_timeout_close(void) {
    T_CASE("connect timeout -> close (F1 connect cancel+drain, F2 close)");
    reset_counters();
    g_tcp_connect_mode  = TOK_HANG;   /* Connect will not complete */
    g_tcp_close_mode    = TOK_COMPLETE_OK;
    const KlSocketProvider *p = fresh_provider();
    CHECK(p != NULL, "provider created");
    KlSocketHandle fd = p->ops->socket(p->context, 2 /*AF_INET*/, 1 /*STREAM*/, 0);
    CHECK(kl_handle_valid(fd), "socket() claimed a slot");

    KlSockAddr a; mk_addr(&a);
    int r = kl_uefi_socket_configure(fd, &a);
    CHECK(r == 0, "configure ok");
    /* connect_now issues Connect + pumps; it should Cancel+drain on the hang. */
    r = kl_uefi_socket_connect_now(fd);
    CHECK(r == -1, "connect_now returns -1 on hang (timed out)");
    CHECK(g_tcp_cancel_calls >= 1, "F1: Cancel(token) called on the connect timeout");
    CHECK(outstanding_count() == 0, "F1: no token outstanding after connect cancel+drain");

    /* close() reconciles + tears down. */
    p->ops->close(p->context, fd);
    CHECK(outstanding_count() == 0, "F2: no token outstanding after close");
    CHECK(g_destroy_child_calls == 1, "close: DestroyChild called");
    CHECK(g_configure_null_calls == 1, "close: Configure(NULL) reset called");
}

/* ─────────────────────────────────────────────────────────────────────────────
 * TEST 2, transmit timeout: Transmit hangs → efi_sock_send returns -1 AND the mock
 * saw a Cancel + drained the tx token (no token left referencing the caller buffer).
 * ───────────────────────────────────────────────────────────────────────────── */
static void t_transmit_timeout(void) {
    T_CASE("transmit timeout (F1 tx cancel+drain)");
    reset_counters();
    g_tcp_connect_mode  = TOK_COMPLETE_OK;
    g_tcp_transmit_mode = TOK_HANG;
    g_tcp_close_mode    = TOK_COMPLETE_OK;
    const KlSocketProvider *p = fresh_provider();
    KlSocketHandle fd = p->ops->socket(p->context, 2, 1, 0);
    KlSockAddr a; mk_addr(&a);
    kl_uefi_socket_configure(fd, &a);
    int r = kl_uefi_socket_connect_now(fd);
    CHECK(r == 0, "connect_now ok (connect completes)");

    char buf[16] = "hello world";
    kl_ssize_t n = p->ops->send(p->context, fd, buf, 11);
    CHECK(n == -1, "send returns -1 on transmit hang");
    CHECK(g_tcp_cancel_calls >= 1, "F1: Cancel(token) called on the transmit timeout");
    CHECK(outstanding_count() == 0, "F1: no token outstanding after tx cancel+drain");

    /* conn was marked dead by the un-confirmable path? Here cancel-drain confirms, so
     * dead should be false: but the send still failed. close() must still be clean. */
    p->ops->close(p->context, fd);
    CHECK(outstanding_count() == 0, "no token outstanding after close");
}

/* ─────────────────────────────────────────────────────────────────────────────
 * TEST 3, receive pending during close: post a Receive (rx_posted), leave it hanging
 * → close() Cancels+drains it before DestroyChild/free.
 * ───────────────────────────────────────────────────────────────────────────── */
static void t_receive_pending_close(void) {
    T_CASE("receive pending during close (F2 rx cancel+drain)");
    reset_counters();
    g_tcp_connect_mode = TOK_COMPLETE_OK;
    g_tcp_receive_mode = TOK_HANG;      /* Receive posts but never completes */
    g_tcp_close_mode   = TOK_COMPLETE_OK;
    const KlSocketProvider *p = fresh_provider();
    KlSocketHandle fd = p->ops->socket(p->context, 2, 1, 0);
    KlSockAddr a; mk_addr(&a);
    kl_uefi_socket_configure(fd, &a);
    kl_uefi_socket_connect_now(fd);

    /* recv_ready posts a Receive that hangs → rx_posted stays 1. */
    int ready = kl_uefi_socket_recv_ready(fd);
    CHECK(ready == 0, "recv_ready: 0 (Receive posted, still pending)");
    CHECK(outstanding_count() == 1, "one Receive token outstanding pre-close");

    p->ops->close(p->context, fd);
    CHECK(g_tcp_cancel_all_calls == 1, "F2: Cancel(NULL) called in close");
    CHECK(outstanding_count() == 0, "F2: Receive token drained before DestroyChild/free");
    CHECK(g_destroy_child_calls == 1, "close: DestroyChild called after drain");
}

/* ─────────────────────────────────────────────────────────────────────────────
 * TEST 6, close-token timeout: graceful Close hangs → close() still tears down
 * (Cancel+drain the close token, DestroyChild): no hang, no leak.
 * ───────────────────────────────────────────────────────────────────────────── */
static void t_close_token_timeout(void) {
    T_CASE("close-token timeout (F2 pump_or_cancel on close token)");
    reset_counters();
    g_tcp_connect_mode = TOK_COMPLETE_OK;
    g_tcp_close_mode   = TOK_HANG;      /* the graceful Close token never completes */
    const KlSocketProvider *p = fresh_provider();
    KlSocketHandle fd = p->ops->socket(p->context, 2, 1, 0);
    KlSockAddr a; mk_addr(&a);
    kl_uefi_socket_configure(fd, &a);
    kl_uefi_socket_connect_now(fd);

    p->ops->close(p->context, fd);
    CHECK(g_tcp_cancel_calls >= 1, "F2: Cancel(token) on the hung close token");
    CHECK(outstanding_count() == 0, "F2: close token drained (no outstanding)");
    CHECK(g_destroy_child_calls == 1, "close still tears down: DestroyChild");
    CHECK(g_configure_null_calls == 1, "close still resets: Configure(NULL)");
}

/* ─────────────────────────────────────────────────────────────────────────────
 * TEST 7, calls after simulated EBS: send/recv/recv_ready/connect/drain/dns all refuse
 * WITHOUT any firmware call; close() frees without touching firmware.
 * ───────────────────────────────────────────────────────────────────────────── */
static void t_after_ebs_refuses(void) {
    T_CASE("calls after simulated EBS (F3 fail-closed, zero firmware calls)");
    reset_counters();
    g_tcp_connect_mode = TOK_COMPLETE_OK;
    const KlSocketProvider *p = fresh_provider();
    KlSocketHandle fd = p->ops->socket(p->context, 2, 1, 0);
    KlSockAddr a; mk_addr(&a);
    kl_uefi_socket_configure(fd, &a);
    kl_uefi_socket_connect_now(fd);

    /* Now firmware "leaves boot services". */
    g_after_ebs = 1;
    int fw_before = g_firmware_calls;

    char buf[8] = "x";
    CHECK(p->ops->send(p->context, fd, buf, 1) == -1, "send refuses post-EBS");
    CHECK(p->ops->recv(p->context, fd, buf, 1) == -1, "recv refuses post-EBS");
    CHECK(kl_uefi_socket_recv_ready(fd) == 0, "recv_ready 0 post-EBS");
    CHECK(p->ops->connect(p->context, fd, &a) == -1, "connect refuses post-EBS");
    CHECK(kl_uefi_socket_connect_poll(fd, NULL) == -1, "connect_poll refuses post-EBS");
    CHECK(kl_uefi_socket_connect_now(fd) == -1, "connect_now refuses post-EBS");

    /* event loop drain must not call firmware post-EBS. */
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    CHECK(ep != NULL, "event provider created");
    KlCompletionEvent evs[4];
    int dn = COMP(ep)->drain(NULL, evs, 4, 0);
    CHECK(dn == 0, "el_drain returns 0 post-EBS");

    CHECK(g_firmware_calls == fw_before, "F3: ZERO firmware calls across all post-EBS entries");

    /* close() post-EBS: frees the slot without touching firmware. */
    int fw_before_close = g_firmware_calls;
    p->ops->close(p->context, fd);
    CHECK(g_firmware_calls == fw_before_close, "F3: close() touches no firmware post-EBS");
    CHECK(g_destroy_child_calls == 0, "F3: no DestroyChild post-EBS");

    g_after_ebs = 0;   /* restore for subsequent tests */
    kl_uefi_event_provider_reset();
}

/* ─────────────────────────────────────────────────────────────────────────────
 * entropy fail-closed. Links the REAL mbedtls_hardware_poll from the
 * mbedTLS-free entropy_uefi.c (a separate TU so this runs without the mbedTLS
 * adapter's libc-clashing residuals). No MOCK_WITH_MBEDTLS gate: always runs.
 * ───────────────────────────────────────────────────────────────────────────── */
int mbedtls_hardware_poll(void *data, unsigned char *output, size_t len, size_t *olen);
/* entropy_uefi.c references kl_uefi_have_entropy; stub it to report NO entropy so we
 * exercise the fail-closed (default) / insecure-fallback (macro) branch. */
int kl_uefi_have_entropy(void);
int kl_uefi_have_entropy(void) { return 0; }
static void t_entropy_fail_closed(void) {
    T_CASE("entropy unavailable in the reusable adapter (F4)");
    unsigned char buf[16];
    size_t olen = 123;
    int r = mbedtls_hardware_poll(NULL, buf, sizeof(buf), &olen);
#ifdef KL_UEFI_INSECURE_TEST_ENTROPY
    CHECK(r == 0 && olen == sizeof(buf), "with macro: fills weak bytes (r=0, olen=len)");
#else
    CHECK(r != 0 && olen == 0, "without macro: FAILS CLOSED (r!=0, olen=0)");
#endif
}

/* ─────────────────────────────────────────────────────────────────────────────
 * cert validity-time conversion + fail-closed clock policy. The
 * error-prone civil-date math + the fail-closed floor back mbedTLS's notBefore/
 * notAfter enforcement; the QEMU RTC is always valid, so the bad-clock rejection
 * is only ever exercised here.
 * ───────────────────────────────────────────────────────────────────────────── */
static void t_civil_time(void) {
    T_CASE("cert validity-time: civil<->unix + fail-closed clock (U-8)");
    /* known UTC vectors */
    KlCivil a = {2026, 8, 6, 12, 0, 0};
    CHECK(kl_civil_to_unix(&a) == 1786017600LL, "civil->unix 2026-08-06T12:00:00Z");
    KlCivil e = {1970, 1, 1, 0, 0, 0};
    CHECK(kl_civil_to_unix(&e) == 0, "civil->unix epoch");
    /* round-trip over a wide range (leap years, pre-epoch) */
    int rt_ok = 1;
    for (int64_t t = -2000000000LL; t < 4000000000LL; t += 1500007) {
        KlCivil c; kl_unix_to_civil(t, &c);
        if (kl_civil_to_unix(&c) != t) { rt_ok = 0; break; }
    }
    CHECK(rt_ok, "unix->civil->unix round-trips exactly");

    /* fail-closed policy: year below the floor is rejected (untrustworthy RTC). */
    int64_t out = 12345;
    KlCivil stuck = {2000, 1, 1, 0, 0, 0};   /* an unset RTC */
    CHECK(kl_wallclock_from_fields(&stuck, 0, 0, 2025, &out) == -1 && out == 12345,
          "U-8: year < floor -> FAIL CLOSED (out untouched)");
    KlCivil good = {2026, 6, 1, 0, 0, 0};
    CHECK(kl_wallclock_from_fields(&good, 0, 0, 2025, &out) == 0 && out == 1780272000LL,
          "U-8: valid year -> UTC seconds");
    /* timezone normalisation: UEFI §8.3 UTC = LocalTime + TimeZone. PST = +480. */
    int64_t utc_pst = 0;
    KlCivil local = {2026, 6, 1, 0, 0, 0};
    kl_wallclock_from_fields(&local, 480, 1, 2025, &utc_pst);     /* PST tz=+480 */
    CHECK(utc_pst == 1780272000LL + 480 * 60,
          "U-8: PST (+480) normalises UTC = local + TimeZone");
    int64_t utc_east = 0;
    kl_wallclock_from_fields(&local, -120, 1, 2025, &utc_east);   /* UTC+2 zone tz=-120 */
    CHECK(utc_east == 1780272000LL - 120 * 60,
          "U-8: -120 normalises UTC = local + TimeZone");

    /* EFI_TIME field validation (malformed firmware must be REJECTED, not normalised). */
    KlCivil v = {2026, 6, 15, 12, 30, 30};
    CHECK(kl_civil_valid(&v, 0, 0, 0, 0) == 0, "U-8: well-formed EFI_TIME accepted");
    KlCivil m0  = {2026, 0, 1, 0, 0, 0};   CHECK(kl_civil_valid(&m0,  0,0,0,0) == -1, "U-8: month 0 rejected");
    KlCivil m13 = {2026,13, 1, 0, 0, 0};   CHECK(kl_civil_valid(&m13, 0,0,0,0) == -1, "U-8: month 13 rejected");
    KlCivil f30 = {2026, 2,30, 0, 0, 0};   CHECK(kl_civil_valid(&f30, 0,0,0,0) == -1, "U-8: Feb 30 rejected");
    KlCivil f29n= {2023, 2,29, 0, 0, 0};   CHECK(kl_civil_valid(&f29n,0,0,0,0) == -1, "U-8: Feb 29 (non-leap) rejected");
    KlCivil f29l= {2024, 2,29, 0, 0, 0};   CHECK(kl_civil_valid(&f29l,0,0,0,0) ==  0, "U-8: Feb 29 (leap) accepted");
    KlCivil h25 = {2026, 6, 1,25, 0, 0};   CHECK(kl_civil_valid(&h25, 0,0,0,0) == -1, "U-8: hour 25 rejected");
    KlCivil s60 = {2026, 6, 1, 0, 0,60};   CHECK(kl_civil_valid(&s60, 0,0,0,0) == -1, "U-8: second 60 rejected");
    CHECK(kl_civil_valid(&v, 1000000000u, 0, 0, 0) == -1, "U-8: nanosecond > 1e9 rejected");
    CHECK(kl_civil_valid(&v, 0, 1441, 1, 0) == -1, "U-8: TimeZone > 1440 rejected");
    CHECK(kl_civil_valid(&v, 0, -1441, 1, 0) == -1, "U-8: TimeZone < -1440 rejected");
    CHECK(kl_civil_valid(&v, 0, 0, 0, 0x04) == -1, "U-8: reserved Daylight bit rejected");
    CHECK(kl_civil_valid(&v, 0, 0, 0, 0x03) == 0,  "U-8: Daylight ADJUST|IN accepted");
}

/* Build an EFI_TIME for the decode tests. */
static EFI_TIME mk_efi_time(UINT16 y, UINT8 mo, UINT8 d, UINT8 h, UINT8 mi, UINT8 s,
                            INT16 tz, UINT8 dl) {
    EFI_TIME t; memset(&t, 0, sizeof(t));
    t.Year = y; t.Month = mo; t.Day = d; t.Hour = h; t.Minute = mi; t.Second = s;
    t.TimeZone = tz; t.Daylight = dl;
    return t;
}

/* ─────────────────────────────────────────────────────────────────────────────
 * EFI_TIME decode + the unspecified-timezone POLICY. The mock is
 * built WITHOUT KL_UEFI_ASSUME_UNSPECIFIED_UTC, i.e. the production default: an unspecified
 * zone (local time, unknown offset) must be REJECTED unless the app declares an offset.
 * ───────────────────────────────────────────────────────────────────────────── */
static void t_wallclock_decode(void) {
    T_CASE("EFI_TIME decode + unspecified-TZ policy (U-8)");
    int64_t out = 0;
    /* GetTime failed -> fail-closed regardless of the (garbage) EFI_TIME. */
    EFI_TIME any = mk_efi_time(2026, 6, 1, 0, 0, 0, 0, 0);
    CHECK(kl_uefi_wallclock_from_efi(0, &any, &out) == -1, "U-8: GetTime failure -> -1");
    /* Explicit UTC zone (TimeZone=0, specified) -> convert. */
    EFI_TIME utc = mk_efi_time(2026, 6, 1, 0, 0, 0, 0, 0);
    CHECK(kl_uefi_wallclock_from_efi(1, &utc, &out) == 0 && out == 1780272000LL,
          "U-8: explicit UTC zone converts");
    /* Unspecified zone, no configured offset -> REJECT (production default). */
    EFI_TIME unspec = mk_efi_time(2026, 6, 1, 0, 0, 0, (INT16)EFI_UNSPECIFIED_TIMEZONE, 0);
    CHECK(kl_uefi_wallclock_from_efi(1, &unspec, &out) == -1,
          "U-8: unspecified TZ REJECTED by default (local time, unknown offset)");
    /* App declares the local offset (PST +480) -> unspecified now resolves: UTC = local + 480. */
    kl_uefi_set_unspecified_tz(480);
    CHECK(kl_uefi_wallclock_from_efi(1, &unspec, &out) == 0 && out == 1780272000LL + 480 * 60,
          "U-8: configured unspecified-TZ offset applied");
    kl_uefi_clear_unspecified_tz();
    CHECK(kl_uefi_wallclock_from_efi(1, &unspec, &out) == -1, "U-8: cleared -> rejects again");
    /* Malformed fields via the decode path are rejected. */
    EFI_TIME bad = mk_efi_time(2026, 13, 1, 0, 0, 0, 0, 0);
    CHECK(kl_uefi_wallclock_from_efi(1, &bad, &out) == -1, "U-8: malformed EFI_TIME -> -1");
    /* Defensive NULL guards (reusable API): NULL t or NULL out -> -1, never a deref/false OK. */
    CHECK(kl_uefi_wallclock_from_efi(1, NULL, &out) == -1, "U-8: NULL EFI_TIME -> -1");
    CHECK(kl_uefi_wallclock_from_efi(1, &utc, NULL) == -1, "U-8: NULL out_unix -> -1");
}

/* ─────────────────────────────────────────────────────────────────────────────
 * the TLS-lifetime snapshot clock. mbedtls_time reads ONE SNAPSHOT
 * (captured once inside platform init, advanced by the monotonic clock), never GetTime: so a
 * GetTime that fails AFTER capture cannot reopen the epoch-0 loophole, and concurrent sessions
 * share one forward-moving basis. Driven via the scriptable kl_uefi_wallclock stub above.
 * ───────────────────────────────────────────────────────────────────────────── */
/* The platform-readiness gate on the cert snapshot: a not-ready platform (frozen monotonic
 * timer) must make the snapshot REFUSE even with a good wall clock: else cert time freezes and
 * accepts expired certs. Its own scenario so the count reflects it. */
static void t_platform_ready_gate(void) {
    T_CASE("platform-readiness gate on the cert snapshot (U-8)");
    kl_uefi_clock_snapshot_reset();
    g_wc_fail = 0;         /* wall clock is fine ... */
    g_plat_ready = 0;      /* ... but the platform (monotonic timer) is NOT ready */
    CHECK(kl_uefi_clock_snapshot() == -1, "U-8: platform-not-ready (frozen timer) -> snapshot REFUSED");
    CHECK(kl_uefi_mbedtls_time(NULL) == 0, "U-8: no snapshot after refusal -> epoch 0");
    g_plat_ready = 1;      /* restore for later tests */
}

static void t_clock_snapshot(void) {
    T_CASE("TLS-lifetime snapshot clock gate (U-8)");
    g_plat_ready = 1;
    kl_uefi_clock_snapshot_reset();
    /* No snapshot yet -> fail-closed epoch. */
    CHECK(kl_uefi_mbedtls_time(NULL) == 0, "U-8: no snapshot -> mbedtls_time == epoch 0");
    /* Trustworthy clock -> snapshot succeeds; mbedtls_time ~ snapshot (advanced by monotonic). */
    g_wc_fail = 0; g_wc_val = 1780272000LL;
    CHECK(kl_uefi_clock_snapshot() == 0, "U-8: snapshot succeeds with a trustworthy clock");
    long long now = kl_uefi_mbedtls_time(NULL);
    CHECK(now >= 1780272000LL && now <= 1780272000LL + 5,
          "U-8: mbedtls_time reads the snapshot (monotonic-advanced), not GetTime");
    /* A later GetTime FAILURE is irrelevant: the callback still uses the snapshot, never GetTime. */
    g_wc_fail = 1;
    CHECK(kl_uefi_mbedtls_time(NULL) >= 1780272000LL,
          "U-8: post-snapshot GetTime failure does NOT reopen the epoch-0 loophole");
    /* A REFRESH that fails invalidates the snapshot -> session must refuse (fail-closed). */
    CHECK(kl_uefi_clock_snapshot() == -1, "U-8: snapshot refresh refuses when clock untrustworthy");
    CHECK(kl_uefi_mbedtls_time(NULL) == 0, "U-8: failed refresh invalidates snapshot -> epoch 0");
    g_wc_fail = 0;   /* restore */
    kl_uefi_clock_snapshot_reset();
}

/* ─────────────────────────────────────────────────────────────────────────────
 * stale-guard no-UAF: create a conn, queue a connect op in event_efi with its
 * (handle, gen), close() the conn (slot freed + gen bumped), then el_drain: assert the
 * stale op is dropped and NOTHING dereferences freed memory (stable slot pool).
 * ───────────────────────────────────────────────────────────────────────────── */
static void t_stale_guard_no_uaf(void) {
    T_CASE("stale-guard no-UAF (F6 stable slot pool)");
    reset_counters();
    g_tcp_connect_mode = TOK_HANG;   /* keep the connect pending so the op stays queued */
    g_tcp_close_mode   = TOK_COMPLETE_OK;
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    const KlSocketProvider *p = fresh_provider();
    KlSocketHandle fd = p->ops->socket(p->context, 2, 1, 0);
    CHECK(kl_handle_valid(fd), "socket claimed");
    unsigned long long gen = kl_uefi_conn_generation_h(fd);
    CHECK((gen & 1) == 1, "live conn generation is odd");

    KlSockAddr a; mk_addr(&a);
    /* Queue a connect op (post_connect issues Configure + Connect-post; Connect hangs). */
    int watcher_tag = 0;
    void *tagged = (void *)((uintptr_t)&watcher_tag | 1);
    int r = COMP(ep)->post_connect(NULL, fd, &a, tagged);
    CHECK(r == 0, "post_connect queued the op");

    /* Now close the conn: slot freed, generation bumped even. The queued op holds the
     * OLD (handle, gen). The slot storage is stable, so the validity check is safe. */
    p->ops->close(p->context, fd);
    unsigned long long gen2 = kl_uefi_conn_generation_h(fd);   /* fd now dead → 0 */
    CHECK(gen2 == 0, "closed conn: generation_h reports 0 (slot dead)");
    CHECK(!kl_uefi_conn_valid_h(fd, gen), "stale (handle, old gen) rejected: no UAF");

    /* Drain: the stale connect op must be dropped, not delivered / dereferenced. */
    KlCompletionEvent evs[4];
    int dn = COMP(ep)->drain(NULL, evs, 4, 0);
    /* The op was for a now-closed conn → dropped → no KL_COMP_CONNECT emitted. */
    int emitted_connect = 0;
    for (int i = 0; i < dn; i++) if (evs[i].kind == KL_COMP_CONNECT) emitted_connect = 1;
    CHECK(emitted_connect == 0, "F6: stale connect op dropped (no completion emitted)");

    kl_uefi_event_provider_reset();
}

/* ─────────────────────────────────────────────────────────────────────────────
 * A connect posted on a watcher that is then deleted (no cancel by the caller): kl_watcher_del
 * cancels it (el_cancel drops the queued op), so it reports to no watcher, not even one that takes
 * the freed node's address. The context runs the EFI provider behind a forwarding provider that
 * counts the cancels of the connecting handle and the drained KL_COMP_CONNECTs; watcher nodes come
 * from a LIFO free list, so the next watcher takes the deleted one's node. The second case is the
 * control: the same connect, its watcher kept, is reported exactly once.
 * ───────────────────────────────────────────────────────────────────────────── */
/* The watcher node's size is learned from the first watcher (kl_internal_watcher_add_detached allocates
 * nothing else), so the opaque layout is never needed. */
static struct { void *lifo[16]; int n; void *last; size_t wsz; int learn; } g_dwfa;
#define DW_WSZ (g_dwfa.wsz)
static void *dwfa_malloc(void *c, size_t n) {
    (void)c;
    if (g_dwfa.learn) { g_dwfa.wsz = n; g_dwfa.learn = 0; }
    void *p = (DW_WSZ && n == DW_WSZ && g_dwfa.n > 0) ? g_dwfa.lifo[--g_dwfa.n] : malloc(n ? n : 1);
    if (DW_WSZ && n == DW_WSZ) g_dwfa.last = p;
    return p;
}
static void *dwfa_realloc(void *c, void *p, size_t o, size_t n) { (void)c; (void)o; return realloc(p, n ? n : 1); }
static void dwfa_free(void *c, void *p, size_t n) {
    (void)c;
    if (!p) return;
    if (DW_WSZ && n == DW_WSZ && g_dwfa.n < 16) { g_dwfa.lifo[g_dwfa.n++] = p; return; }
    free(p);
}
static KlAllocator g_dw_alloc = { .malloc = dwfa_malloc, .realloc = dwfa_realloc, .free = dwfa_free, .ctx = NULL };
static void dwfa_drain(void) { while (g_dwfa.n > 0) free(g_dwfa.lifo[--g_dwfa.n]); g_dwfa.last = NULL; }

static KlEventOps      g_dw_ops;
static KlCompletionOps g_dw_comp;
static const KlCompletionOps *g_dw_efi;
static KlSocketHandle g_dw_fd;
static int g_dw_cancels, g_dw_drained, g_dw_old_calls, g_dw_new_calls;
static void dw_cancel(struct KlEventCtx *ctx, KlSocketHandle fd) {
    if (fd == g_dw_fd) g_dw_cancels++;
    g_dw_efi->cancel(ctx, fd);
}
static int dw_drain(struct KlEventCtx *ctx, KlCompletionEvent *out, int max, int timeout_ms) {
    int n = g_dw_efi->drain(ctx, out, max, timeout_ms);
    for (int i = 0; i < n; i++) if (out[i].kind == KL_COMP_CONNECT) g_dw_drained++;
    return n;
}
/* The connect's watcher. Its report re-arms it (a WRITE watch the provider then relays), so it drops
 * its interest at once: a later call can only be another connect report. */
static KlEventCtx *g_dw_ev;
static void dw_old_cb(KlSocketHandle fd, KlEventMask r, void *ud) {
    (void)r; (void)ud;
    g_dw_old_calls++;
    (void)kl_watcher_mod(g_dw_ev, fd, 0);
}
static void dw_new_cb(KlSocketHandle fd, KlEventMask r, void *ud) { (void)fd; (void)r; (void)ud; g_dw_new_calls++; }

static int dw_ctx_init(KlEventCtx *ev) {
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    g_dw_efi = COMP(ep);
    g_dw_ops = *ep->ops;
    g_dw_comp = *g_dw_efi;
    g_dw_comp.cancel = dw_cancel;
    g_dw_comp.drain = dw_drain;
    g_dw_ops.completion = &g_dw_comp;
    static KlEventProvider fwd;
    fwd.ops = &g_dw_ops;
    fwd.name = "efi-counted";
    g_dw_cancels = g_dw_drained = g_dw_old_calls = g_dw_new_calls = 0;
    g_dw_fd = KL_INVALID_SOCKET;
    if (kl_event_ctx_init_ex(ev, &g_dw_alloc, &fwd) != 0) return -1;
    ev->sockets = kl_uefi_socket_provider(&g_bs, (EFI_HANDLE)0x1);
    return 0;
}

static void t_connect_posted_on_deleted_watcher(int delete_it) {
    T_CASE(delete_it ? "connect posted on a deleted watcher: the delete cancels it"
                     : "connect posted, its watcher kept: reported exactly once (control)");
    reset_counters();
    g_tcp_connect_mode = TOK_COMPLETE_OK;   /* uncancelled, the connect completes on the first drain */
    g_tcp_close_mode   = TOK_COMPLETE_OK;
    kl_uefi_event_provider_reset();
    kl_uefi_socket_provider_reset();
    KlEventCtx ev;
    g_dw_ev = &ev;
    CHECK(dw_ctx_init(&ev) == 0, "event ctx init (EFI completion, counted)");
    const KlSocketProvider *p = ev.sockets;
    KlSocketHandle fd = p->ops->socket(p->context, 2, 1, 0);
    CHECK(kl_handle_valid(fd), "socket claimed");
    g_dw_fd = fd;
    g_dwfa.learn = (DW_WSZ == 0);   /* the first watcher teaches the node size */
    void *tag = kl_internal_watcher_add_detached(&ev, fd, dw_old_cb, NULL);
    g_dwfa.learn = 0;
    void *node = (void *)((uintptr_t)tag & ~(uintptr_t)1);
    KlSockAddr a; mk_addr(&a);
    CHECK(tag != NULL && kl_internal_comp_post_connect(&ev, fd, &a, tag) == 0, "connect posted");

    KlSocketHandle fd2 = KL_INVALID_SOCKET;
    if (delete_it) {
        kl_watcher_del(&ev, fd);   /* no kl_internal_comp_cancel, no drain before it */
        CHECK(g_dw_cancels == 1, "kl_watcher_del cancelled the posted connect once");
        fd2 = p->ops->socket(p->context, 2, 1, 0);
        CHECK(kl_handle_valid(fd2), "second socket claimed");
        /* No interest: only a misdelivered connect report could call it. */
        CHECK(kl_watcher_add(&ev, fd2, 0, dw_new_cb, NULL) == 0, "a watcher added on the second socket");
        CHECK(g_dwfa.last == node, "the new watcher took the freed node");
    }
    for (int i = 0; i < 8; i++) (void)kl_event_ctx_run(&ev, 8, 0);

    if (delete_it) {
        CHECK(g_dw_old_calls == 0, "no CONNECT callback");
        CHECK(g_dw_new_calls == 0, "no report to the watcher at the freed node");
        CHECK(g_dw_drained == 0, "the provider surfaced no KL_COMP_CONNECT: it holds no connect op");
        kl_watcher_del(&ev, fd2);
        p->ops->close(p->context, fd2);
    } else {
        CHECK(g_dw_old_calls == 1, "the connect reported once");
        CHECK(g_dw_drained == 1, "one KL_COMP_CONNECT drained");
        kl_watcher_del(&ev, fd);
        CHECK(g_dw_cancels == 0, "a delete after the report cancels nothing");
    }
    p->ops->close(p->context, fd);
    for (int i = 0; i < 2; i++) (void)kl_event_ctx_run(&ev, 8, 0);
    kl_event_ctx_free(&ev);
    dwfa_drain();
    kl_uefi_event_provider_reset();
}

/* ─────────────────────────────────────────────────────────────────────────────
 * CANCEL FAILS: a Transmit hangs AND the firmware's
 * Cancel does not retire the token. The provider must QUARANTINE the slot: never
 * CloseEvent/DestroyChild (the firmware still owns the token + slot tx_buf), never
 * reclaim the slot for a new socket. ASan proves no freed storage is referenced.
 * ───────────────────────────────────────────────────────────────────────────── */
static void t_cancel_fails_quarantine(void) {
    T_CASE("cancel-drain FAILS -> quarantine, never free/reuse (F1)");
    reset_counters();
    g_tcp_connect_mode  = TOK_COMPLETE_OK;
    g_tcp_transmit_mode = TOK_HANG;
    g_cancel_signals    = 0;             /* Cancel is a no-op: the token stays live */
    const KlSocketProvider *p = fresh_provider();
    KlSocketHandle fd = p->ops->socket(p->context, 2, 1, 0);
    KlSockAddr a; mk_addr(&a);
    kl_uefi_socket_configure(fd, &a);
    kl_uefi_socket_connect_now(fd);

    char buf[16] = "data";
    kl_ssize_t n = p->ops->send(p->context, fd, buf, 4);
    CHECK(n == -1, "send fails on transmit hang + failed cancel");
    CHECK(g_tcp_cancel_calls >= 1, "Cancel(token) was attempted");

    /* close() must NOT DestroyChild / CloseEvent a quarantined conn (firmware owns it). */
    p->ops->close(p->context, fd);
    CHECK(g_destroy_child_calls == 0, "F1: quarantined conn NOT destroyed (child leaked, safe)");

    /* The quarantined slot must NOT be reclaimed: a new socket gets a DIFFERENT slot. */
    KlSocketHandle fd2 = p->ops->socket(p->context, 2, 1, 0);
    CHECK(kl_handle_valid(fd2), "a fresh slot is still available");
    CHECK(fd2 != fd, "F1: quarantined slot is NOT reused for the new socket");
    g_cancel_signals = 1;   /* restore */
}

/* ─────────────────────────────────────────────────────────────────────────────
 * A Receive that completes with an error ends the stream: recv reports it (-1, errno EIO) and
 * io_status must say fatal even when the firmware's code would read as transient (EFI_TIMEOUT maps
 * to would-block). A get_local_addr refused for a bad argument publishes its own failure too.
 * ───────────────────────────────────────────────────────────────────────────── */
static void t_io_status_after_a_receive_error(void) {
    T_CASE("io_status: a Receive completed with EFI_TIMEOUT is fatal; a refused get_local_addr too");
    char buf[8];
    reset_counters();
    g_tcp_connect_mode = TOK_COMPLETE_OK;
    g_tcp_receive_mode = TOK_HANG;
    g_tcp_close_mode   = TOK_COMPLETE_OK;
    const KlSocketProvider *p = fresh_provider();
    KlSocketHandle fd = p->ops->socket(p->context, 2, 1, 0);
    KlSockAddr a; mk_addr(&a);
    kl_uefi_socket_configure(fd, &a);
    CHECK(kl_uefi_socket_connect_now(fd) == 0, "connect_now ok");
    CHECK(p->ops->recv(p->context, fd, buf, 1) == -1, "recv with nothing received: -1");
    CHECK(p->ops->io_status(p->context) == KL_IO_WOULD_BLOCK, "... classified would-block");
    CHECK(p->ops->get_local_addr(p->context, fd, NULL) == -1, "get_local_addr(NULL): -1");
    CHECK(p->ops->io_status(p->context) == KL_IO_FATAL, "... io_status fatal, not the would-block");
    p->ops->close(p->context, fd);

    reset_counters();
    g_tcp_connect_mode = TOK_COMPLETE_OK;
    g_tcp_receive_mode = TOK_COMPLETE_ERR;
    g_tcp_receive_err  = EFI_TIMEOUT;
    p = fresh_provider();
    fd = p->ops->socket(p->context, 2, 1, 0);
    kl_uefi_socket_configure(fd, &a);
    CHECK(kl_uefi_socket_connect_now(fd) == 0, "connect_now ok");
    CHECK(p->ops->recv(p->context, fd, buf, sizeof buf) == -1, "recv on a Receive that failed: -1");
    CHECK(p->ops->io_status(p->context) == KL_IO_FATAL, "... io_status fatal (not would-block)");
    p->ops->close(p->context, fd);
    g_tcp_receive_mode = TOK_COMPLETE_OK;
}

/* ─────────────────────────────────────────────────────────────────────────────
 * io_status after a failure on a conn that is gone: the provider-global status io_status reads
 * must describe THAT failure. A send after ExitBootServices, a send whose pump timeout quarantined
 * the slot, and a send on the dead slot afterwards all report fatal, never the would-block an
 * earlier recv left behind (a TLS BIO classifying by io_status would otherwise re-arm a dead
 * connection until a deadline instead of failing it).
 * ───────────────────────────────────────────────────────────────────────────── */
static void t_io_status_after_failure_on_a_gone_conn(void) {
    T_CASE("io_status: a failure on a gone conn is fatal, not the previous op's would-block");
    char buf[8] = "x";

    /* After ExitBootServices. */
    reset_counters();
    g_tcp_connect_mode = TOK_COMPLETE_OK;
    g_tcp_receive_mode = TOK_HANG;
    g_tcp_close_mode   = TOK_COMPLETE_OK;
    const KlSocketProvider *p = fresh_provider();
    KlSocketHandle fd = p->ops->socket(p->context, 2, 1, 0);
    KlSockAddr a; mk_addr(&a);
    kl_uefi_socket_configure(fd, &a);
    CHECK(kl_uefi_socket_connect_now(fd) == 0, "connect_now ok");
    CHECK(p->ops->recv(p->context, fd, buf, 1) == -1, "recv with nothing received: -1");
    CHECK(p->ops->io_status(p->context) == KL_IO_WOULD_BLOCK, "... classified would-block");
    g_after_ebs = 1;
    CHECK(p->ops->send(p->context, fd, buf, 1) == -1, "send after EBS: -1");
    CHECK(p->ops->io_status(p->context) == KL_IO_FATAL, "send after EBS: io_status fatal");
    CHECK(p->ops->recv(p->context, fd, buf, 1) == -1, "recv after EBS: -1");
    CHECK(p->ops->io_status(p->context) == KL_IO_FATAL, "recv after EBS: io_status fatal");
    g_after_ebs = 0;
    p->ops->close(p->context, fd);

    /* A send whose Transmit hangs and whose cancel cannot be confirmed quarantines the slot. */
    reset_counters();
    g_tcp_connect_mode  = TOK_COMPLETE_OK;
    g_tcp_receive_mode  = TOK_HANG;
    g_tcp_transmit_mode = TOK_HANG;
    g_cancel_signals    = 0;
    p = fresh_provider();
    fd = p->ops->socket(p->context, 2, 1, 0);
    kl_uefi_socket_configure(fd, &a);
    CHECK(kl_uefi_socket_connect_now(fd) == 0, "connect_now ok");
    CHECK(p->ops->recv(p->context, fd, buf, 1) == -1, "recv with nothing received: -1");
    CHECK(p->ops->io_status(p->context) == KL_IO_WOULD_BLOCK, "... classified would-block");
    CHECK(p->ops->send(p->context, fd, buf, 1) == -1, "send on a hung Transmit: -1 (quarantined)");
    CHECK(p->ops->io_status(p->context) == KL_IO_FATAL, "quarantining send: io_status fatal");
    CHECK(p->ops->recv(p->context, fd, buf, 1) == -1, "recv on the dead slot: -1");
    CHECK(p->ops->io_status(p->context) == KL_IO_FATAL, "recv on the dead slot: io_status fatal");
    CHECK(p->ops->send(p->context, fd, buf, 1) == -1, "send on the dead slot: -1");
    CHECK(p->ops->io_status(p->context) == KL_IO_FATAL, "send on the dead slot: io_status fatal");
    p->ops->close(p->context, fd);
    g_cancel_signals    = 1;   /* restore */
    g_tcp_transmit_mode = TOK_COMPLETE_OK;
    g_tcp_receive_mode  = TOK_COMPLETE_OK;
}

/* ─────────────────────────────────────────────────────────────────────────────
 * close must NOT spin on an ALREADY-CONSUMED connect
 * token. A completed connect retired its token (event consumed by CheckEvent); close()
 * must skip it (conn_posted cleared) rather than pump ~forever on an event that will
 * never fire again.
 * ───────────────────────────────────────────────────────────────────────────── */
static void t_close_no_spin_on_consumed_connect(void) {
    T_CASE("close does NOT spin on a consumed connect token (F2 token-state)");
    reset_counters();
    g_tcp_connect_mode = TOK_COMPLETE_OK;   /* connect completes → token consumed */
    g_tcp_close_mode   = TOK_COMPLETE_OK;
    const KlSocketProvider *p = fresh_provider();
    KlSocketHandle fd = p->ops->socket(p->context, 2, 1, 0);
    KlSockAddr a; mk_addr(&a);
    kl_uefi_socket_configure(fd, &a);
    int r = kl_uefi_socket_connect_now(fd);
    CHECK(r == 0, "connect completed");

    g_tcp_poll_calls = 0;                   /* measure Poll() during close only */
    p->ops->close(p->context, fd);
    /* With a proxy (configured && !connected) close would pump the consumed connect
     * token to the spin cap (thousands of Poll). With token-state it drains nothing
     * stale. Allow a small budget for the graceful-close token drain. */
    CHECK(g_tcp_poll_calls < 50, "F2: close did not spin on the consumed connect token");
    CHECK(g_destroy_child_calls == 1, "close tore down cleanly");
}

/* ─────────────────────────────────────────────────────────────────────────────
 * an impossible firmware-reported receive DataLength
 * must be rejected, not trusted into rx_len (which would read past rx_buf).
 * ───────────────────────────────────────────────────────────────────────────── */
static void t_bad_rx_length(void) {
    T_CASE("impossible received DataLength rejected (F4)");
    reset_counters();
    g_tcp_connect_mode = TOK_COMPLETE_OK;
    g_tcp_receive_mode = TOK_COMPLETE_OK;
    g_tcp_rx_datalen_override = 8192u + 4096u;   /* > KL_EFI_RXBUF */
    const KlSocketProvider *p = fresh_provider();
    KlSocketHandle fd = p->ops->socket(p->context, 2, 1, 0);
    KlSockAddr a; mk_addr(&a);
    kl_uefi_socket_configure(fd, &a);
    kl_uefi_socket_connect_now(fd);

    int ready = kl_uefi_socket_recv_ready(fd);
    CHECK(ready == 1, "recv_ready 1 (latched a result, an error, not bogus data)");
    char rx[64];
    kl_ssize_t n = p->ops->recv(p->context, fd, rx, sizeof(rx));
    CHECK(n == -1, "F4: recv returns -1 (fatal) on impossible DataLength, no OOB read");
    g_tcp_rx_datalen_override = 0;
    p->ops->close(p->context, fd);
}

/* ═════════════════════════════════════════════════════════════════════════════
 * server accept-lifetime scenarios (the runtime verification of the bind/listen/accept
 * + post_accept paths).
 * ═══════════════════════════════════════════════════════════════════════════ */

/* Basic passive open: bind + listen arm the Accept pool; accept is would-block until
 * a connection is delivered, then returns a child conn with the neutral peer; the
 * child is an ordinary conn (recv works); listener close drains the pool cleanly. */
static void t_accept_basic(void) {
    T_CASE("accept: bind/listen/accept -> child conn + neutral peer (S-2/S-3)");
    reset_counters();
    g_tcp_receive_mode = TOK_COMPLETE_OK; g_tcp_close_mode = TOK_COMPLETE_OK;
    const KlSocketProvider *p = fresh_provider();
    KlSockAddr ba; mk_addr(&ba);
    KlSocketHandle lfd = p->ops->socket(p->context, 2, 1, 0);
    CHECK(kl_handle_valid(lfd), "listener socket claimed a slot");
    CHECK(p->ops->bind(p->context, lfd, &ba) == 0, "bind ok");
    CHECK(p->ops->listen(p->context, lfd, 2) == 0, "listen ok (creates Accept-token pool)");
    CHECK(kl_uefi_socket_accept_arm(lfd, 2) == 2, "accept_arm(2) arms 2 tokens (capacity-gated)");
    CHECK(g_accept_tok_count >= 1, "Accept-token pool armed");

    KlSockAddr peer;
    KlSocketHandle a = p->ops->accept(p->context, lfd, &peer);
    CHECK(!kl_handle_valid(a), "accept would-block before a connection arrives");

    CHECK(mock_deliver_connection() == 1, "one inbound connection delivered");
    a = p->ops->accept(p->context, lfd, &peer);
    CHECK(kl_handle_valid(a), "accept returns the child conn");
    CHECK(kl_sockaddr_family(&peer) == KL_AF_INET, "peer is a neutral IPv4 KlSockAddr");

    char buf[8];
    kl_ssize_t n = p->ops->recv(p->context, a, buf, sizeof buf);
    CHECK(n >= 0, "recv on the accepted child does not error (it is a real conn)");

    p->ops->close(p->context, a);
    p->ops->close(p->context, lfd);
    CHECK(outstanding_count() == 0, "no token outstanding after child + listener close");
}

/* Closing a listener with N outstanding Accept tokens drains them all (Cancel signals
 * them): no leak, events closed, listener child destroyed. */
static void t_accept_listener_close_drains(void) {
    T_CASE("accept: close listener with N outstanding Accept tokens -> all drained");
    reset_counters();
    g_cancel_signals = 1;   /* firmware Cancel retires the tokens */
    const KlSocketProvider *p = fresh_provider();
    KlSockAddr ba; mk_addr(&ba);
    KlSocketHandle lfd = p->ops->socket(p->context, 2, 1, 0);
    CHECK(p->ops->listen(p->context, lfd, 4) == 0, "listen ok (Accept-token pool created)");
    CHECK(kl_uefi_socket_accept_arm(lfd, 4) == 4, "accept_arm(4) arms 4 Accept tokens");
    CHECK(outstanding_count() >= 4, "4 Accept tokens outstanding");
    p->ops->close(p->context, lfd);
    CHECK(outstanding_count() == 0, "all Accept tokens drained on listener close");
    CHECK(g_destroy_child_calls == 1, "listener child destroyed (clean teardown)");
}

/* THE load-bearing test: an Accept-token cancel FAILS -> the listener is quarantined,
 * NEVER DestroyChild'd (the firmware may still write those tokens via its tcp). */
static void t_accept_cancel_fail_quarantine(void) {
    T_CASE("accept: Accept-token cancel FAILS -> quarantine listener (F1)");
    reset_counters();
    g_cancel_signals = 0;   /* firmware cannot retire the Accept tokens */
    const KlSocketProvider *p = fresh_provider();
    KlSockAddr ba; mk_addr(&ba);
    KlSocketHandle lfd = p->ops->socket(p->context, 2, 1, 0);
    CHECK(p->ops->listen(p->context, lfd, 4) == 0, "listen ok (Accept-token pool created)");
    CHECK(kl_uefi_socket_accept_arm(lfd, 4) == 4, "accept_arm(4) arms Accept tokens");
    int before = g_destroy_child_calls;
    p->ops->close(p->context, lfd);   /* cancel fails -> can't drain -> quarantine */
    CHECK(g_tcp_cancel_all_calls >= 1, "F1: Cancel(NULL) attempted on the Accept pool");
    CHECK(g_destroy_child_calls == before,
          "F1: listener child NOT destroyed while Accept tokens may be live (quarantined)");
    CHECK(outstanding_count() > 0, "F1: the un-retired Accept tokens are leaked, not freed");
    /* fail-closed: a new socket must still work (the quarantined slot is not reused). */
    KlSocketHandle s2 = p->ops->socket(p->context, 2, 1, 0);
    CHECK(kl_handle_valid(s2), "a fresh socket still available after quarantine");
    p->ops->close(p->context, s2);   /* the quarantined listener stays leaked (intentional) */
}

/* An accepted child with a receive outstanding closes cleanly (cancel+drain): the
 * child reuses efi_sock_close's per-conn token discipline verbatim. */
static void t_accepted_child_close_recv(void) {
    T_CASE("accept: accepted-child close-while-recv-outstanding (cancel+drain)");
    reset_counters();
    g_tcp_receive_mode = TOK_HANG;   /* the child's Receive will not complete */
    g_tcp_close_mode = TOK_COMPLETE_OK;
    const KlSocketProvider *p = fresh_provider();
    KlSockAddr ba; mk_addr(&ba);
    KlSocketHandle lfd = p->ops->socket(p->context, 2, 1, 0);
    p->ops->listen(p->context, lfd, 2);
    kl_uefi_socket_accept_arm(lfd, 2);   /* listen no longer auto-arms: arm explicitly */
    mock_deliver_connection();
    KlSockAddr peer;
    KlSocketHandle a = p->ops->accept(p->context, lfd, &peer);
    CHECK(kl_handle_valid(a), "accepted a child");
    char buf[8];
    (void)p->ops->recv(p->context, a, buf, sizeof buf);   /* posts a Receive that hangs */
    p->ops->close(p->context, a);
    CHECK(outstanding_count() == 0, "child recv token cancel+drained on close");
    CHECK(g_destroy_child_calls >= 1, "accepted child destroyed on close");
    p->ops->close(p->context, lfd);
}

/* Post-ExitBootServices: bind/listen/accept all refuse, touching no boot service. */
static void t_accept_post_ebs_refuse(void) {
    T_CASE("accept: post-EBS bind/listen/accept refuse (fail-closed)");
    reset_counters();
    const KlSocketProvider *p = fresh_provider();
    KlSockAddr ba; mk_addr(&ba);
    KlSocketHandle lfd = p->ops->socket(p->context, 2, 1, 0);
    CHECK(kl_handle_valid(lfd), "socket before EBS");
    g_after_ebs = 1;
    CHECK(p->ops->bind(p->context, lfd, &ba) == -1, "bind refuses post-EBS");
    CHECK(p->ops->listen(p->context, lfd, 2) == -1, "listen refuses post-EBS");
    KlSockAddr peer;
    CHECK(!kl_handle_valid(p->ops->accept(p->context, lfd, &peer)), "accept refuses post-EBS");
    g_after_ebs = 0;
    p->ops->close(p->context, lfd);   /* reclaim the slot now that EBS is cleared */
}

/* Pool-full: with every conn slot occupied, an accepted child cannot be adopted:
 * accept returns would-block and the orphan child is destroyed (no accept-into-leak). */
static void t_accept_pool_full(void) {
    T_CASE("accept: conn-pool full -> child not orphaned (backpressure floor)");
    reset_counters();
    const KlSocketProvider *p = fresh_provider();
    KlSockAddr ba; mk_addr(&ba);
    KlSocketHandle fds[64]; int nf = 0;
    KlSocketHandle lfd = p->ops->socket(p->context, 2, 1, 0);
    fds[nf++] = lfd;
    p->ops->listen(p->context, lfd, 2);
    kl_uefi_socket_accept_arm(lfd, 2);   /* arm 2 tokens (backpressure floor: adoption still fails when full) */
    /* Occupy every remaining slot with plain sockets. */
    for (int i = 0; i < 64; i++) {
        KlSocketHandle s = p->ops->socket(p->context, 2, 1, 0);
        if (!kl_handle_valid(s)) break;   /* pool exhausted */
        fds[nf++] = s;
    }
    mock_deliver_connection();
    int before = g_destroy_child_calls;
    KlSockAddr peer;
    KlSocketHandle a = p->ops->accept(p->context, lfd, &peer);
    CHECK(!kl_handle_valid(a), "accept fails when the conn pool is full");
    CHECK(g_destroy_child_calls > before, "the un-adoptable child was destroyed, not orphaned");
    for (int i = 0; i < nf; i++) p->ops->close(p->context, fds[i]);   /* reclaim the pool */
}

/* THE backpressure test: listen arms NO Accept tokens; kl_uefi_socket_accept_arm
 * bounds the armed-token count to the free-capacity `want` the event layer passes. With only
 * `want` tokens armed, only `want` connections can be accepted into firmware children: the
 * rest wait in the TCP backlog (never orphaned in a child Keel can't service). This is real
 * backpressure, not just the "unadoptable child destroyed" cleanup floor. */
static void t_accept_backpressure(void) {
    T_CASE("accept: capacity-gated arming bounds armed tokens (Goal 8 backpressure)");
    reset_counters();
    g_tcp_receive_mode = TOK_COMPLETE_OK; g_tcp_close_mode = TOK_COMPLETE_OK;
    const KlSocketProvider *p = fresh_provider();
    KlSockAddr ba; mk_addr(&ba);
    KlSocketHandle lfd = p->ops->socket(p->context, 2, 1, 0);
    p->ops->bind(p->context, lfd, &ba);
    CHECK(p->ops->listen(p->context, lfd, 4) == 0, "listen ok (backlog 4)");
    CHECK(g_accept_tok_count == 0, "listen arms ZERO tokens (capacity-gated, the fix)");
    CHECK(outstanding_count() == 0, "no Accept tokens outstanding after listen");

    /* Free capacity = 2 -> exactly 2 tokens armed, never the full backlog of 4. */
    CHECK(kl_uefi_socket_accept_arm(lfd, 2) == 2, "accept_arm(2) arms exactly 2");
    CHECK(kl_uefi_socket_accept_arm(lfd, 2) == 2, "accept_arm(2) is idempotent (still 2)");
    CHECK(outstanding_count() == 2, "only 2 Accept tokens outstanding (not 4): bounded by capacity");

    /* Three connections arrive; only the 2 armed tokens can take one each. */
    CHECK(mock_deliver_connection() == 1, "conn 1 taken (armed token)");
    CHECK(mock_deliver_connection() == 1, "conn 2 taken (armed token)");
    CHECK(mock_deliver_connection() == 0, "conn 3 NOT taken: no armed token (backpressure holds)");

    KlSockAddr peer;
    KlSocketHandle a1 = p->ops->accept(p->context, lfd, &peer);
    KlSocketHandle a2 = p->ops->accept(p->context, lfd, &peer);
    CHECK(kl_handle_valid(a1) && kl_handle_valid(a2), "both armed connections accepted");
    CHECK(!kl_handle_valid(p->ops->accept(p->context, lfd, &peer)),
          "no 3rd child: the excess connection was never accepted into firmware");

    p->ops->close(p->context, a1);
    p->ops->close(p->context, a2);
    p->ops->close(p->context, lfd);
}

/* Stale generation: a closed accepted-child slot bumps its generation, so a captured
 * {handle,gen} is rejected: no stale completion can touch a reused slot. */
static void t_accept_stale_generation(void) {
    T_CASE("accept: stale generation on a reused accepted-child slot");
    reset_counters();
    g_tcp_close_mode = TOK_COMPLETE_OK;
    const KlSocketProvider *p = fresh_provider();
    KlSockAddr ba; mk_addr(&ba);
    KlSocketHandle lfd = p->ops->socket(p->context, 2, 1, 0);
    p->ops->listen(p->context, lfd, 2);
    kl_uefi_socket_accept_arm(lfd, 2);   /* listen no longer auto-arms: arm explicitly */
    mock_deliver_connection();
    KlSockAddr peer;
    KlSocketHandle a = p->ops->accept(p->context, lfd, &peer);
    CHECK(kl_handle_valid(a), "accepted a child");
    unsigned long long gen = kl_uefi_conn_generation_h(a);
    CHECK(kl_uefi_conn_valid_h(a, gen) == 1, "child valid at its live generation");
    p->ops->close(p->context, a);
    CHECK(kl_uefi_conn_valid_h(a, gen) == 0, "stale {handle,gen} rejected after close");
    p->ops->close(p->context, lfd);
}

/* ══════════════════════════════════════════════════════════════════════════════════
 * Server I/O op cancel: the KlCompletionOps contract says every posted op yields exactly one
 * terminal completion, and a cancel yields a failed one. The HTTP server counts posted ops per
 * connection (comp_ops) and, on release with ops posted, cancels and waits for the last failed
 * completion to release the slot; a cancel that swallows the op leaks the connection.
 * ══════════════════════════════════════════════════════════════════════════════════ */

/* Count the events of @kind aimed at @target, and how many of those failed (ok == 0). */
static int io_events(const KlCompletionEvent *evs, int n, KlCompKind kind,
                     const void *target, int *failed) {
    int hits = 0;
    if (failed) *failed = 0;
    for (int i = 0; i < n; i++) {
        if (evs[i].kind != kind || evs[i].target != target) continue;
        hits++;
        if (failed && !evs[i].ok && evs[i].bytes == 0) (*failed)++;
    }
    return hits;
}

/* A posted recv, then cancel: the next drain yields exactly one failed KL_COMP_READ for it, and
 * no drain after that yields another. */
static void t_io_cancel_recv_completes(void) {
    T_CASE("server io: cancel of a posted recv yields exactly one failed READ");
    reset_counters();
    g_tcp_receive_mode = TOK_HANG; g_tcp_close_mode = TOK_COMPLETE_OK;
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    const KlSocketProvider *p = fresh_provider();
    KlSocketHandle fd = p->ops->socket(p->context, 2, 1, 0);
    CHECK(kl_handle_valid(fd), "socket claimed");

    KlStream st; memset(&st, 0, sizeof st); st.fd = fd;
    char rbuf[64];
    CHECK(COMP(ep)->post_recv(&st, rbuf, sizeof rbuf) == 0, "post_recv queued");
    COMP(ep)->cancel(NULL, fd);

    KlCompletionEvent evs[8];
    int failed = 0;
    int dn = COMP(ep)->drain(NULL, evs, 8, 0);
    CHECK(io_events(evs, dn, KL_COMP_READ, &st, &failed) == 1,
          "the drain after cancel yields exactly one READ for the stream");
    CHECK(failed == 1, "that READ is failed (ok=0, bytes=0)");
    dn = COMP(ep)->drain(NULL, evs, 8, 0);
    CHECK(io_events(evs, dn, KL_COMP_READ, &st, NULL) == 0, "no second READ on a later drain");

    p->ops->close(p->context, fd);
    kl_uefi_event_provider_reset();
}

/* The same for a posted send (KL_COMP_WRITE), plus a recv and a send posted together (a TLS
 * connection can have both): one failed terminal each, never a repeat. */
static void t_io_cancel_send_completes(void) {
    T_CASE("server io: cancel of a posted send yields exactly one failed WRITE");
    reset_counters();
    g_tcp_receive_mode = TOK_HANG; g_tcp_close_mode = TOK_COMPLETE_OK;
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    const KlSocketProvider *p = fresh_provider();
    KlSocketHandle fd = p->ops->socket(p->context, 2, 1, 0);
    CHECK(kl_handle_valid(fd), "socket claimed");

    KlStream st; memset(&st, 0, sizeof st); st.fd = fd;
    char payload[] = "HTTP/1.1 200 OK\r\n\r\n";
    KlIoVec iov = { payload, sizeof payload - 1 };
    CHECK(COMP(ep)->post_send(&st, &iov, 1, iov.len) == 0, "post_send queued");
    COMP(ep)->cancel(NULL, fd);

    KlCompletionEvent evs[8];
    int failed = 0;
    int dn = COMP(ep)->drain(NULL, evs, 8, 0);
    CHECK(io_events(evs, dn, KL_COMP_WRITE, &st, &failed) == 1,
          "the drain after cancel yields exactly one WRITE for the stream");
    CHECK(failed == 1, "that WRITE is failed (ok=0, bytes=0)");
    dn = COMP(ep)->drain(NULL, evs, 8, 0);
    CHECK(io_events(evs, dn, KL_COMP_WRITE, &st, NULL) == 0, "no second WRITE on a later drain");

    /* Both directions posted on one connection, cancelled once (twice: idempotent). */
    char rbuf[64];
    CHECK(COMP(ep)->post_recv(&st, rbuf, sizeof rbuf) == 0, "post_recv queued");
    CHECK(COMP(ep)->post_send(&st, &iov, 1, iov.len) == 0, "post_send queued");
    COMP(ep)->cancel(NULL, fd);
    COMP(ep)->cancel(NULL, fd);
    int rfail = 0, wfail = 0;
    dn = COMP(ep)->drain(NULL, evs, 8, 0);
    CHECK(io_events(evs, dn, KL_COMP_READ, &st, &rfail) == 1 && rfail == 1,
          "recv + send cancelled: exactly one failed READ");
    CHECK(io_events(evs, dn, KL_COMP_WRITE, &st, &wfail) == 1 && wfail == 1,
          "recv + send cancelled: exactly one failed WRITE");
    dn = COMP(ep)->drain(NULL, evs, 8, 0);
    CHECK(dn == 0, "nothing more after both terminals");

    p->ops->close(p->context, fd);
    kl_uefi_event_provider_reset();
}

/* Stale generation: an op left posted on a connection that was closed WITHOUT a cancel, whose slot
 * (and handle) a new connection then reuses, belongs to the dead connection. It must never be
 * delivered, neither on its own nor when the new connection is cancelled; the new connection's own
 * cancelled op still yields its one failed completion. */
static void t_io_cancel_stale_generation(void) {
    T_CASE("server io: a stale-generation op is never delivered, even via the reused handle's cancel");
    reset_counters();
    g_tcp_receive_mode = TOK_HANG; g_tcp_close_mode = TOK_COMPLETE_OK;
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    const KlSocketProvider *p = fresh_provider();
    KlSocketHandle fd = p->ops->socket(p->context, 2, 1, 0);
    CHECK(kl_handle_valid(fd), "socket claimed");

    KlStream old_st; memset(&old_st, 0, sizeof old_st); old_st.fd = fd;
    char rbuf[64];
    CHECK(COMP(ep)->post_recv(&old_st, rbuf, sizeof rbuf) == 0, "post_recv on the first conn");
    p->ops->close(p->context, fd);   /* closed with the op posted, no cancel */

    KlSocketHandle fd2 = p->ops->socket(p->context, 2, 1, 0);
    CHECK(kl_handle_valid(fd2), "second socket claimed");
    CHECK(fd2 == fd, "the freed slot is reused under the same handle");

    KlStream new_st; memset(&new_st, 0, sizeof new_st); new_st.fd = fd2;
    char rbuf2[64];
    CHECK(COMP(ep)->post_recv(&new_st, rbuf2, sizeof rbuf2) == 0, "post_recv on the reused slot");
    COMP(ep)->cancel(NULL, fd2);

    KlCompletionEvent evs[8];
    int failed = 0;
    int dn = COMP(ep)->drain(NULL, evs, 8, 0);
    CHECK(io_events(evs, dn, KL_COMP_READ, &old_st, NULL) == 0,
          "the dead connection's op is not delivered");
    CHECK(io_events(evs, dn, KL_COMP_READ, &new_st, &failed) == 1 && failed == 1,
          "the live connection's cancelled recv yields exactly one failed READ");
    dn = COMP(ep)->drain(NULL, evs, 8, 0);
    CHECK(dn == 0, "nothing more on a later drain");

    p->ops->close(p->context, fd2);
    kl_uefi_event_provider_reset();
}

/* A server send whose Transmit the firmware holds pending (a peer that stopped reading: zero
 * window, the stack queues the token) must not stall the loop. The drain returns at once with the
 * send still pending, another connection's recv completes in the same drain, a synchronous send on
 * the busy connection is refused as would-block (the token still references the slot's tx buffer),
 * and once the firmware completes the Transmit a later drain finishes the whole send. */
static void t_io_send_pending_nonblocking(void) {
    T_CASE("server io: a pending Transmit never blocks the drain; the send completes once signaled");
    reset_counters();
    g_tcp_connect_mode = TOK_COMPLETE_OK; g_tcp_receive_mode = TOK_COMPLETE_OK;
    g_tcp_transmit_mode = TOK_HANG; g_tcp_close_mode = TOK_COMPLETE_OK;
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    const KlSocketProvider *p = fresh_provider();
    KlEventCtx ev; memset(&ev, 0, sizeof ev); ev.sockets = p;
    KlSockAddr a; mk_addr(&a);

    KlSocketHandle fa = p->ops->socket(p->context, 2, 1, 0);
    KlSocketHandle fb = p->ops->socket(p->context, 2, 1, 0);
    CHECK(kl_handle_valid(fa) && kl_handle_valid(fb), "two sockets claimed");
    kl_uefi_socket_configure(fa, &a);
    kl_uefi_socket_configure(fb, &a);
    CHECK(kl_uefi_socket_connect_now(fa) == 0 && kl_uefi_socket_connect_now(fb) == 0, "both connected");

    static unsigned char payload[10000];   /* more than one Transmit fragment */
    for (size_t i = 0; i < sizeof payload; i++) payload[i] = (unsigned char)(i * 7u);
    KlStream sa; memset(&sa, 0, sizeof sa); sa.fd = fa;
    KlStream sb; memset(&sb, 0, sizeof sb); sb.fd = fb;
    KlIoVec iov = { payload, sizeof payload };
    char rbuf[64];
    CHECK(COMP(ep)->post_send(&sa, &iov, 1, sizeof payload) == 0, "post_send queued on conn A");
    CHECK(COMP(ep)->post_recv(&sb, rbuf, sizeof rbuf) == 0, "post_recv queued on conn B");

    KlCompletionEvent evs[8];
    int failed = 0;
    g_tcp_poll_calls = 0;
    int dn = COMP(ep)->drain(&ev, evs, 8, 0);
    CHECK(g_tcp_poll_calls < 100, "the drain polled the pending Transmit instead of pumping it");
    CHECK(g_tcp_cancel_calls == 0, "the pending Transmit was not cancelled");
    CHECK(io_events(evs, dn, KL_COMP_WRITE, &sa, NULL) == 0, "no WRITE for A while its Transmit is pending");
    CHECK(io_events(evs, dn, KL_COMP_READ, &sb, &failed) == 1 && failed == 0,
          "conn B's recv completes in the same drain");

    kl_ssize_t n = p->ops->send(p->context, fa, "x", 1);
    CHECK(n == -1 && p->ops->io_status(p->context) == KL_IO_WOULD_BLOCK,
          "a synchronous send on A is would-block while its Transmit is pending");

    g_tcp_poll_calls = 0;
    dn = COMP(ep)->drain(&ev, evs, 8, 0);
    CHECK(g_tcp_poll_calls < 100, "a second drain does not pump either");
    CHECK(io_events(evs, dn, KL_COMP_WRITE, &sa, NULL) == 0, "still no WRITE for A");

    CHECK(mock_complete_hung_tcp_tx() == 1, "the firmware completes the pending Transmit");
    g_tcp_transmit_mode = TOK_COMPLETE_OK;   /* the rest goes out at once */
    dn = COMP(ep)->drain(&ev, evs, 8, 0);
    int wr = 0;
    size_t wbytes = 0;
    for (int i = 0; i < dn; i++)
        if (evs[i].kind == KL_COMP_WRITE && evs[i].target == &sa) {
            wr++;
            wbytes = evs[i].ok ? evs[i].bytes : 0;
        }
    CHECK(wr == 1 && wbytes == sizeof payload, "A's send completes once, with every byte");
    CHECK(g_tcp_tx_bytes == sizeof payload, "the firmware was handed each byte exactly once");
    dn = COMP(ep)->drain(&ev, evs, 8, 0);
    CHECK(io_events(evs, dn, KL_COMP_WRITE, &sa, NULL) == 0, "no second WRITE");

    p->ops->close(p->context, fa);
    p->ops->close(p->context, fb);
    CHECK(outstanding_count() == 0, "no token outstanding after close");
    kl_uefi_event_provider_reset();
}

/* A connection closed while its server send's Transmit is still pending: the cancel yields one
 * failed WRITE, and close() cancels and drains the Transmit token before the slot is released. */
static void t_io_send_pending_cancel_close(void) {
    T_CASE("server io: cancel + close with a pending Transmit drains the token");
    reset_counters();
    g_tcp_connect_mode = TOK_COMPLETE_OK; g_tcp_transmit_mode = TOK_HANG;
    g_tcp_close_mode = TOK_COMPLETE_OK;
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    const KlSocketProvider *p = fresh_provider();
    KlEventCtx ev; memset(&ev, 0, sizeof ev); ev.sockets = p;
    KlSockAddr a; mk_addr(&a);
    KlSocketHandle fd = p->ops->socket(p->context, 2, 1, 0);
    kl_uefi_socket_configure(fd, &a);
    CHECK(kl_uefi_socket_connect_now(fd) == 0, "connected");

    KlStream st; memset(&st, 0, sizeof st); st.fd = fd;
    char payload[] = "HTTP/1.1 200 OK\r\n\r\n";
    KlIoVec iov = { payload, sizeof payload - 1 };
    CHECK(COMP(ep)->post_send(&st, &iov, 1, iov.len) == 0, "post_send queued");
    KlCompletionEvent evs[8];
    int dn = COMP(ep)->drain(&ev, evs, 8, 0);
    CHECK(io_events(evs, dn, KL_COMP_WRITE, &st, NULL) == 0, "the send is pending");
    CHECK(outstanding_count() == 1, "its Transmit token is outstanding");

    COMP(ep)->cancel(&ev, fd);
    int failed = 0;
    dn = COMP(ep)->drain(&ev, evs, 8, 0);
    CHECK(io_events(evs, dn, KL_COMP_WRITE, &st, &failed) == 1 && failed == 1,
          "the cancel yields exactly one failed WRITE");
    int before = g_destroy_child_calls;
    p->ops->close(p->context, fd);
    CHECK(g_tcp_cancel_all_calls >= 1, "close cancelled the pending Transmit");
    CHECK(outstanding_count() == 0, "the Transmit token was drained by close");
    CHECK(g_destroy_child_calls == before + 1, "the child was torn down (not quarantined)");
    kl_uefi_event_provider_reset();
}

/* The idle sweep reaps a connection whose peer stopped reading (zero window): its send's Transmit is
 * still queued. A graceful Close cannot finish against that window (the FIN waits behind the unsent
 * data), so close must not wait on one: it closes abortively, which completes at once, and the slot
 * is torn down (not quarantined) after a small number of Polls. */
static void t_io_reap_pending_send_closes_fast(void) {
    T_CASE("server io: closing a conn with a queued Transmit is abortive and does not pump");
    reset_counters();
    g_tcp_connect_mode = TOK_COMPLETE_OK; g_tcp_transmit_mode = TOK_HANG;
    g_tcp_close_mode = TOK_COMPLETE_OK; g_tcp_graceful_close_hangs = 1;
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    const KlSocketProvider *p = fresh_provider();
    KlEventCtx ev; memset(&ev, 0, sizeof ev); ev.sockets = p;
    KlSockAddr a; mk_addr(&a);
    KlSocketHandle fd = p->ops->socket(p->context, 2, 1, 0);
    kl_uefi_socket_configure(fd, &a);
    CHECK(kl_uefi_socket_connect_now(fd) == 0, "connected");

    KlStream st; memset(&st, 0, sizeof st); st.fd = fd;
    char payload[] = "HTTP/1.1 200 OK\r\n\r\n";
    KlIoVec iov = { payload, sizeof payload - 1 };
    CHECK(COMP(ep)->post_send(&st, &iov, 1, iov.len) == 0, "post_send queued");
    KlCompletionEvent evs[8];
    int dn = COMP(ep)->drain(&ev, evs, 8, 0);
    CHECK(io_events(evs, dn, KL_COMP_WRITE, &st, NULL) == 0, "the send is pending (zero window)");
    COMP(ep)->cancel(&ev, fd);
    dn = COMP(ep)->drain(&ev, evs, 8, 0);
    CHECK(io_events(evs, dn, KL_COMP_WRITE, &st, NULL) == 1, "the reap's cancel completes the send");

    int before = g_destroy_child_calls;
    g_tcp_poll_calls = 0;
    p->ops->close(p->context, fd);
    CHECK(g_tcp_poll_calls < 50, "close did not pump a graceful Close against the zero window");
    CHECK(g_tcp_close_aborts == 1, "the Close was abortive (AbortOnClose)");
    CHECK(outstanding_count() == 0, "no token outstanding after close");
    CHECK(g_destroy_child_calls == before + 1, "the child was torn down (not quarantined)");
    kl_uefi_event_provider_reset();
}

/* As above, on firmware whose Cancel(NULL) does not retire the queued Transmit: only the abortive
 * Close's connection flush retires it (with EFI_ABORTED). close must post that abortive Close before
 * it waits for the Transmit; waiting first pumps the full per-op bound and then quarantines a slot
 * whose tokens the abort did retire. */
static void t_io_reap_processing_send_aborts_before_drain(void) {
    T_CASE("server io: a queued Transmit Cancel cannot retire is flushed by an abortive Close, promptly");
    reset_counters();
    g_tcp_connect_mode = TOK_COMPLETE_OK; g_tcp_transmit_mode = TOK_HANG;
    g_tcp_close_mode = TOK_COMPLETE_OK; g_tcp_graceful_close_hangs = 1; g_tcp_tx_processing = 1;
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    const KlSocketProvider *p = fresh_provider();
    KlEventCtx ev; memset(&ev, 0, sizeof ev); ev.sockets = p;
    KlSockAddr a; mk_addr(&a);
    KlSocketHandle fd = p->ops->socket(p->context, 2, 1, 0);
    kl_uefi_socket_configure(fd, &a);
    CHECK(kl_uefi_socket_connect_now(fd) == 0, "connected");

    KlStream st; memset(&st, 0, sizeof st); st.fd = fd;
    char payload[] = "HTTP/1.1 200 OK\r\n\r\n";
    KlIoVec iov = { payload, sizeof payload - 1 };
    CHECK(COMP(ep)->post_send(&st, &iov, 1, iov.len) == 0, "post_send queued");
    KlCompletionEvent evs[8];
    int dn = COMP(ep)->drain(&ev, evs, 8, 0);
    CHECK(io_events(evs, dn, KL_COMP_WRITE, &st, NULL) == 0, "the send is pending (zero window)");
    COMP(ep)->cancel(&ev, fd);
    dn = COMP(ep)->drain(&ev, evs, 8, 0);
    CHECK(io_events(evs, dn, KL_COMP_WRITE, &st, NULL) == 1, "the reap's cancel completes the send op");

    int before = g_destroy_child_calls;
    g_tcp_poll_calls = 0;
    p->ops->close(p->context, fd);
    CHECK(g_tcp_poll_calls < 50, "close did not pump the Transmit that Cancel cannot retire");
    CHECK(g_tcp_close_aborts == 1, "the Close was abortive (AbortOnClose)");
    CHECK(outstanding_count() == 0, "no token outstanding after close");
    CHECK(g_destroy_child_calls == before + 1, "the child was torn down (not quarantined)");
    kl_uefi_event_provider_reset();
}

/* A Transmit that already completed (its event is signaled) but whose completion no drain has
 * observed yet is not queued data: nothing is lost by a FIN, so close stays graceful (no RST).
 * ack_on_poll: the peer's ACK has arrived but the stack completes the Transmit only on its next
 * Poll; close polls once before it decides, so that close is graceful too. */
static void t_io_close_completed_send_is_graceful_case(int ack_on_poll) {
    T_CASE(ack_on_poll ? "server io: closing a conn whose Transmit is ACKed but unprocessed is graceful"
                       : "server io: closing a conn whose Transmit already completed is graceful, not abortive");
    reset_counters();
    g_tcp_connect_mode = TOK_COMPLETE_OK; g_tcp_transmit_mode = TOK_HANG;
    g_tcp_close_mode = TOK_COMPLETE_OK;
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    const KlSocketProvider *p = fresh_provider();
    KlEventCtx ev; memset(&ev, 0, sizeof ev); ev.sockets = p;
    KlSockAddr a; mk_addr(&a);
    KlSocketHandle fd = p->ops->socket(p->context, 2, 1, 0);
    kl_uefi_socket_configure(fd, &a);
    CHECK(kl_uefi_socket_connect_now(fd) == 0, "connected");

    KlStream st; memset(&st, 0, sizeof st); st.fd = fd;
    char payload[] = "HTTP/1.1 200 OK\r\n\r\n";
    KlIoVec iov = { payload, sizeof payload - 1 };
    CHECK(COMP(ep)->post_send(&st, &iov, 1, iov.len) == 0, "post_send queued");
    KlCompletionEvent evs[8];
    int dn = COMP(ep)->drain(&ev, evs, 8, 0);
    CHECK(io_events(evs, dn, KL_COMP_WRITE, &st, NULL) == 0, "the send is pending (zero window)");
    COMP(ep)->cancel(&ev, fd);
    dn = COMP(ep)->drain(&ev, evs, 8, 0);
    CHECK(io_events(evs, dn, KL_COMP_WRITE, &st, NULL) == 1, "the reap's cancel completes the send op");
    if (ack_on_poll) g_tcp_poll_acks = 1;
    else CHECK(mock_complete_hung_tcp_tx() == 1, "the firmware completes the Transmit before close");

    int before = g_destroy_child_calls;
    g_tcp_poll_calls = 0;
    p->ops->close(p->context, fd);
    CHECK(g_tcp_close_aborts == 0, "the Close was graceful (no AbortOnClose)");
    CHECK(g_tcp_poll_calls < 50, "close did not pump");
    CHECK(outstanding_count() == 0, "no token outstanding after close");
    CHECK(g_destroy_child_calls == before + 1, "the child was torn down (not quarantined)");
    kl_uefi_event_provider_reset();
}
static void t_io_close_completed_send_is_graceful(void) {
    t_io_close_completed_send_is_graceful_case(0);
    t_io_close_completed_send_is_graceful_case(1);
}

/* A long send whose Transmits keep completing must show progress on its stream while it is still
 * pending, so the idle sweep does not reap a slow but moving reader mid-response. */
static void t_io_send_progress_advances(void) {
    T_CASE("server io: a pending multi-fragment send advances stream send_progress");
    reset_counters();
    g_tcp_connect_mode = TOK_COMPLETE_OK; g_tcp_transmit_mode = TOK_HANG;
    g_tcp_close_mode = TOK_COMPLETE_OK;
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    const KlSocketProvider *p = fresh_provider();
    KlEventCtx ev; memset(&ev, 0, sizeof ev); ev.sockets = p;
    KlSockAddr a; mk_addr(&a);
    KlSocketHandle fd = p->ops->socket(p->context, 2, 1, 0);
    kl_uefi_socket_configure(fd, &a);
    CHECK(kl_uefi_socket_connect_now(fd) == 0, "connected");

    static unsigned char payload[10000];   /* two Transmit fragments: 8192 + 1808 */
    memset(payload, 'x', sizeof payload);
    KlStream st; memset(&st, 0, sizeof st); st.fd = fd;
    KlIoVec iov = { payload, sizeof payload };
    CHECK(COMP(ep)->post_send(&st, &iov, 1, sizeof payload) == 0, "post_send queued");
    KlCompletionEvent evs[8];
    int dn = COMP(ep)->drain(&ev, evs, 8, 0);
    CHECK(io_events(evs, dn, KL_COMP_WRITE, &st, NULL) == 0, "first fragment pending");
    CHECK(st.send_progress == 0, "no progress before any Transmit completes");

    CHECK(mock_complete_hung_tcp_tx() == 1, "the first fragment's Transmit completes");
    dn = COMP(ep)->drain(&ev, evs, 8, 0);   /* the second fragment is submitted and hangs */
    CHECK(io_events(evs, dn, KL_COMP_WRITE, &st, NULL) == 0, "second fragment pending");
    CHECK(st.send_progress == 8192, "send_progress counts the completed fragment");

    CHECK(mock_complete_hung_tcp_tx() == 1, "the second fragment's Transmit completes");
    dn = COMP(ep)->drain(&ev, evs, 8, 0);
    CHECK(io_events(evs, dn, KL_COMP_WRITE, &st, NULL) == 1, "the send completes");
    CHECK(st.send_progress == sizeof payload, "send_progress counts every byte");

    p->ops->close(p->context, fd);
    CHECK(outstanding_count() == 0, "no token outstanding after close");
    kl_uefi_event_provider_reset();
}

/* A connection marked dead by a quarantine (a token its cancel could not retire) keeps its live
 * generation. Its posted server ops are still this connection's: each must complete, as a failed
 * completion, whether the drain finds it on its own or after a cancel. Dropping them as stale (or
 * freeing them on cancel) leaves the server waiting forever for its last op. Leaks the quarantined
 * slot by design. */
static void t_io_dead_conn_ops_complete(void) {
    T_CASE("server io: ops of a quarantined (dead, live-generation) conn complete as failures");
    reset_counters();
    g_tcp_connect_mode = TOK_COMPLETE_OK; g_tcp_receive_mode = TOK_HANG;
    g_tcp_transmit_mode = TOK_HANG; g_tcp_close_mode = TOK_COMPLETE_OK;
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    const KlSocketProvider *p = fresh_provider();
    KlEventCtx ev; memset(&ev, 0, sizeof ev); ev.sockets = p;
    KlSockAddr a; mk_addr(&a);
    KlSocketHandle fd = p->ops->socket(p->context, 2, 1, 0);
    kl_uefi_socket_configure(fd, &a);
    CHECK(kl_uefi_socket_connect_now(fd) == 0, "connected");
    unsigned long long gen = kl_uefi_conn_generation_h(fd);

    KlStream st; memset(&st, 0, sizeof st); st.fd = fd;
    char rbuf[64];
    CHECK(COMP(ep)->post_recv(&st, rbuf, sizeof rbuf) == 0, "post_recv queued");

    g_cancel_signals = 0;   /* the Transmit hangs and its cancel cannot retire it */
    kl_ssize_t n = p->ops->send(p->context, fd, "data", 4);
    g_cancel_signals = 1;
    CHECK(n == -1, "the synchronous send failed and quarantined the conn");
    CHECK(!kl_uefi_conn_valid_h(fd, gen), "the conn is dead");

    KlCompletionEvent evs[8];
    int failed = 0;
    int dn = COMP(ep)->drain(&ev, evs, 8, 0);
    CHECK(io_events(evs, dn, KL_COMP_READ, &st, &failed) == 1 && failed == 1,
          "the drain completes the dead conn's recv as one failed READ");
    dn = COMP(ep)->drain(&ev, evs, 8, 0);
    CHECK(io_events(evs, dn, KL_COMP_READ, &st, NULL) == 0, "no second READ");

    CHECK(COMP(ep)->post_recv(&st, rbuf, sizeof rbuf) == 0, "another recv posted on the dead conn");
    COMP(ep)->cancel(&ev, fd);
    dn = COMP(ep)->drain(&ev, evs, 8, 0);
    CHECK(io_events(evs, dn, KL_COMP_READ, &st, &failed) == 1 && failed == 1,
          "a cancel on the dead conn still yields its one failed READ");
    dn = COMP(ep)->drain(&ev, evs, 8, 0);
    CHECK(dn == 0, "nothing more on a later drain");

    p->ops->close(p->context, fd);   /* a no-op on the quarantined conn (its slot stays leaked) */
    kl_uefi_event_provider_reset();
}

/* A posted recv completes per the KL_COMP_READ contract (completion.h): a Receive that completes
 * EFI_CONNECTION_FIN (the peer's FIN) is an orderly end, ok=1 with no bytes; one that completes
 * EFI_CONNECTION_RESET (or any other error) is a failure, ok=0. The driver keeps sending queued output
 * after the first and closes at once on the second. */
static void io_recv_end_case(EFI_STATUS status, int want_ok, const char *what) {
    reset_counters();
    g_tcp_connect_mode = TOK_COMPLETE_OK; g_tcp_receive_mode = TOK_COMPLETE_ERR;
    g_tcp_receive_err = status; g_tcp_close_mode = TOK_COMPLETE_OK;
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    const KlSocketProvider *p = fresh_provider();
    KlEventCtx ev; memset(&ev, 0, sizeof ev); ev.sockets = p;
    KlSockAddr a; mk_addr(&a);
    KlSocketHandle fd = p->ops->socket(p->context, 2, 1, 0);
    kl_uefi_socket_configure(fd, &a);
    CHECK(kl_uefi_socket_connect_now(fd) == 0, "connected");

    KlStream st; memset(&st, 0, sizeof st); st.fd = fd;
    char rbuf[64];
    CHECK(COMP(ep)->post_recv(&st, rbuf, sizeof rbuf) == 0, "post_recv queued");
    KlCompletionEvent evs[8];
    int dn = COMP(ep)->drain(&ev, evs, 8, 0);
    int hits = 0, ok = -1;
    size_t bytes = 1;
    for (int i = 0; i < dn; i++) {
        if (evs[i].kind != KL_COMP_READ || evs[i].target != &st) continue;
        hits++; ok = evs[i].ok; bytes = evs[i].bytes;
    }
    CHECK(hits == 1, "the Receive's end yields exactly one READ");
    CHECK(bytes == 0, "with no bytes");
    CHECK(ok == want_ok, what);
    dn = COMP(ep)->drain(&ev, evs, 8, 0);
    CHECK(io_events(evs, dn, KL_COMP_READ, &st, NULL) == 0, "no second READ");

    p->ops->close(p->context, fd);
    kl_uefi_event_provider_reset();
    g_tcp_receive_mode = TOK_COMPLETE_OK;
}
static void t_io_recv_fin_is_an_orderly_end(void) {
    T_CASE("server io: a Receive ended by the peer's FIN is an orderly end (ok=1, no bytes)");
    io_recv_end_case(EFI_CONNECTION_FIN, 1, "the FIN is ok=1 (an orderly end), not a failure");
}
static void t_io_recv_reset_is_a_failure(void) {
    T_CASE("server io: a Receive ended by a reset is a failure (ok=0)");
    io_recv_end_case(EFI_CONNECTION_RESET, 0, "the reset is ok=0 (a failure)");
}

/* ══════════════════════════════════════════════════════════════════════════════════
 * EFI_UDP4 datagram provider (socket_efi_udp4.c) state-machine tests
 * ══════════════════════════════════════════════════════════════════════════════════ */
static void mk_ipv4(KlSockAddr *a, uint8_t b0, uint8_t b1, uint8_t b2, uint8_t b3, uint16_t port) {
    uint8_t ip[4] = { b0, b1, b2, b3 };
    kl_sockaddr_from_ipv4(a, ip, port);
}
/* Extract IPv4 bytes+port from a neutral KlSockAddr (via the exported EFI marshaller). */
static int addr_is(const KlSockAddr *a, uint8_t b0, uint8_t b3, uint16_t port) {
    EFI_IPv4_ADDRESS ip; UINT16 p = 0;
    return kl_efi_sockaddr_to_ipv4(a, &ip, &p) == 0 &&
           ip.Addr[0] == b0 && ip.Addr[3] == b3 && p == port;
}
#define AF_INET_ 2
#define SOCK_STREAM_ 1
#define SOCK_DGRAM_  2

/* Normal receive: post one Receive, poll → payload + source + local + RecycleSignal, then
 * RE-ARM (serial receive) and receive a second datagram. */
static void t_udp_recv_normal(void) {
    T_CASE("udp: normal receive (payload + src + local + recycle + serial re-arm)");
    reset_counters(); fresh_udp();
    KlSocketHandle fd = kl_uefi_udp_socket(AF_INET_, SOCK_DGRAM_, 0);
    CHECK(kl_handle_valid(fd), "udp socket created");
    CHECK(kl_efi_is_udp_handle(fd), "handle is UDP-tagged");
    const KlDatagramOps *ops = kl_uefi_udp_dgram_ops();
    KlDatagramSocketConfig cfg; memset(&cfg, 0, sizeof(cfg));
    (void)ops->configure(NULL, fd, AF_INET_, &cfg);   /* unbound DHCP-ephemeral configure */
    CHECK(g_udp_configure_calls == 1, "unbound configure() Configured once");
    unsigned long long gen = kl_uefi_udp_generation_h(fd);   /* the op identity captured at post */

    memcpy(g_udp_resp, "hello", 5); g_udp_resp_len = 5; g_udp_receive_mode = TOK_COMPLETE_OK;
    CHECK(kl_uefi_udp_post_recv(fd) == 0, "post_recv posts a Receive token");
    CHECK(kl_uefi_udp_recv_posted(fd, gen), "a receive is outstanding");
    unsigned char buf[64]; KlSockAddr src, local; int trunc = 9; size_t nb = 0; int ok = 0;
    int rc = kl_uefi_udp_poll_recv(fd, gen, buf, sizeof(buf), &src, &local, &trunc, &nb, &ok);
    CHECK(rc == KL_UEFI_UDP_OP_DELIVERED, "poll_recv reports DELIVERED");
    CHECK(ok == 1 && nb == 5 && memcmp(buf, "hello", 5) == 0, "payload copied out");
    CHECK(trunc == 0, "not truncated");
    CHECK(addr_is(&src, 10, 3, 53), "source == 10.0.2.3:53 (anti-spoof discriminator)");
    CHECK(addr_is(&local, 10, 15, 49152), "local (dest) == 10.0.2.15:49152");
    CHECK(g_recycle_signals == 1, "RxData RecycleSignal fired exactly once");
    CHECK(!kl_uefi_udp_recv_posted(fd, gen), "no receive outstanding after delivery");

    memcpy(g_udp_resp, "two", 3); g_udp_resp_len = 3;
    CHECK(kl_uefi_udp_post_recv(fd) == 0, "serial re-arm: post_recv again");
    ok = 0; nb = 0;
    rc = kl_uefi_udp_poll_recv(fd, gen, buf, sizeof(buf), &src, &local, &trunc, &nb, &ok);
    CHECK(rc == KL_UEFI_UDP_OP_DELIVERED && ok == 1 && nb == 3 && memcmp(buf, "two", 3) == 0,
          "second datagram delivered");
    CHECK(g_recycle_signals == 2, "second RecycleSignal");
    kl_uefi_udp_close(fd);
    CHECK(kl_uefi_udp_provider_live_count() == 0, "no live udp slots after close");
}

/* Receive truncation: a datagram larger than the caller buffer delivers the prefix + TRUNCATED. */
static void t_udp_recv_truncate(void) {
    T_CASE("udp: over-capacity datagram truncates to the caller buffer");
    reset_counters(); fresh_udp();
    KlSocketHandle fd = kl_uefi_udp_socket(AF_INET_, SOCK_DGRAM_, 0);
    const KlDatagramOps *ops = kl_uefi_udp_dgram_ops(); KlDatagramSocketConfig cfg; memset(&cfg, 0, sizeof(cfg));
    (void)ops->configure(NULL, fd, AF_INET_, &cfg);
    unsigned long long gen = kl_uefi_udp_generation_h(fd);
    memset(g_udp_resp, 'A', 20); g_udp_resp_len = 20; g_udp_receive_mode = TOK_COMPLETE_OK;
    CHECK(kl_uefi_udp_post_recv(fd) == 0, "post_recv");
    unsigned char buf[8]; KlSockAddr src, local; int trunc = 0; size_t nb = 0; int ok = 0;
    int rc = kl_uefi_udp_poll_recv(fd, gen, buf, sizeof(buf), &src, &local, &trunc, &nb, &ok);
    CHECK(rc == KL_UEFI_UDP_OP_DELIVERED && ok == 1, "delivered");
    CHECK(nb == 8 && trunc == 1, "prefix filled the 8-byte buffer + TRUNCATED flag set");
    kl_uefi_udp_close(fd);
}

/* Normal transmit: post one Transmit, poll → ok + bytes; the dest landed in the session. */
static void t_udp_send_normal(void) {
    T_CASE("udp: normal transmit (dest in session, completes ok)");
    reset_counters(); fresh_udp();
    KlSocketHandle fd = kl_uefi_udp_socket(AF_INET_, SOCK_DGRAM_, 0);
    const KlDatagramOps *ops = kl_uefi_udp_dgram_ops(); KlDatagramSocketConfig cfg; memset(&cfg, 0, sizeof(cfg));
    (void)ops->configure(NULL, fd, AF_INET_, &cfg);
    unsigned long long gen = kl_uefi_udp_generation_h(fd);
    g_udp_transmit_mode = TOK_COMPLETE_OK;
    KlSockAddr dest; mk_ipv4(&dest, 10, 0, 2, 3, 53);
    CHECK(kl_uefi_udp_post_send(fd, "q", 1, &dest) == 0, "post_send posts a Transmit");
    size_t nb = 0; int ok = 0;
    int rc = kl_uefi_udp_poll_send(fd, gen, &nb, &ok);
    CHECK(rc == KL_UEFI_UDP_OP_DELIVERED && ok == 1 && nb == 1, "poll_send DELIVERED, 1 byte");
    CHECK(g_udp_tx_calls == 1 && g_udp_tx_dst[0] == 10 && g_udp_tx_dst[3] == 3 && g_udp_tx_dport == 53,
          "destination captured in the Tx session");
    kl_uefi_udp_close(fd);
}

/* Confirmed cancellation: a hung Receive is Cancel+drained (firmware CAN cancel) → retired,
 * then close tears the child down cleanly (not quarantined). */
static void t_udp_cancel_confirmed(void) {
    T_CASE("udp: confirmed cancel retires the token → clean close");
    reset_counters(); fresh_udp();
    KlSocketHandle fd = kl_uefi_udp_socket(AF_INET_, SOCK_DGRAM_, 0);
    const KlDatagramOps *ops = kl_uefi_udp_dgram_ops(); KlDatagramSocketConfig cfg; memset(&cfg, 0, sizeof(cfg));
    (void)ops->configure(NULL, fd, AF_INET_, &cfg);
    unsigned long long gen = kl_uefi_udp_generation_h(fd);
    g_udp_receive_mode = TOK_HANG;
    CHECK(kl_uefi_udp_post_recv(fd) == 0, "post_recv (hangs, no completion)");
    g_cancel_signals = 1;
    CHECK(kl_uefi_udp_cancel_recv(fd, gen) == KL_UEFI_UDP_OP_RETIRED, "cancel_recv confirms retirement");
    CHECK(g_udp_cancel_calls >= 1, "Cancel(token) was called");
    CHECK(!kl_uefi_udp_recv_posted(fd, gen), "no receive outstanding after confirmed cancel");
    kl_uefi_udp_close(fd);
    CHECK(g_destroy_child_calls >= 1, "clean teardown (DestroyChild) after confirmed cancel");
    CHECK(kl_uefi_udp_provider_quarantined_count() == 0, "not quarantined");
}

/* Unconfirmed quarantine: a hung Receive whose Cancel canNOT be confirmed at close →
 * QUARANTINE (child NOT destroyed, leaked to EBS), and a fresh socket is still available. */
/* RECEIVE quarantine: an unconfirmed cancel at close leaks the slot AND (critically) a later
 * op query for the quarantined op reports QUARANTINED (not STALE_RETIRED), so the event layer will
 * RETAIN the life ref rather than release it. */
static void t_udp_quarantine_unconfirmed(void) {
    T_CASE("udp: unconfirmed Rx cancel at close → quarantine (leak) + QUARANTINED op result");
    reset_counters(); fresh_udp();
    KlSocketHandle fd = kl_uefi_udp_socket(AF_INET_, SOCK_DGRAM_, 0);
    const KlDatagramOps *ops = kl_uefi_udp_dgram_ops(); KlDatagramSocketConfig cfg; memset(&cfg, 0, sizeof(cfg));
    (void)ops->configure(NULL, fd, AF_INET_, &cfg);
    unsigned long long gen = kl_uefi_udp_generation_h(fd);
    g_udp_receive_mode = TOK_HANG;
    CHECK(kl_uefi_udp_post_recv(fd) == 0, "post_recv (hangs)");
    g_cancel_signals = 0;   /* firmware CANNOT cancel → drain fails → quarantine */
    kl_uefi_udp_close(fd);
    CHECK(g_udp_cancel_all_calls >= 1, "close attempted Cancel(NULL)");
    CHECK(g_destroy_child_calls == 0, "quarantine: child NOT destroyed (leaked to EBS)");
    CHECK(kl_uefi_udp_provider_quarantined_count() == 1, "one quarantined slot");
    CHECK(kl_uefi_udp_provider_live_count() == 0, "quarantined slot is not live");
    /* The op-result distinction: the quarantined op must NOT look like a clean
     * retirement: poll/cancel/state all report QUARANTINED so the event layer retains life. */
    unsigned char buf[16]; KlSockAddr s, l; int tr = 0; size_t nb = 0; int ok = 0;
    CHECK(kl_uefi_udp_op_state(fd, gen) == KL_UEFI_UDP_OP_QUARANTINED, "op_state == QUARANTINED (retain life)");
    CHECK(kl_uefi_udp_poll_recv(fd, gen, buf, sizeof(buf), &s, &l, &tr, &nb, &ok) == KL_UEFI_UDP_OP_QUARANTINED,
          "poll_recv on the quarantined op == QUARANTINED (not STALE_RETIRED)");
    CHECK(kl_uefi_udp_cancel_recv(fd, gen) == KL_UEFI_UDP_OP_QUARANTINED,
          "cancel_recv on the quarantined op == QUARANTINED (not RETIRED)");
    KlSocketHandle fd2 = kl_uefi_udp_socket(AF_INET_, SOCK_DGRAM_, 0);
    CHECK(kl_handle_valid(fd2), "a fresh udp socket still available after quarantine");
    kl_uefi_udp_close(fd2);
}

/* TRANSMIT quarantine: same distinction for the Tx op: an unconfirmed Tx cancel at close reports
 * QUARANTINED (never RETIRED), so the event layer retains the send op's life ref. */
static void t_udp_quarantine_tx(void) {
    T_CASE("udp: unconfirmed Tx cancel at close → quarantine + QUARANTINED op result");
    reset_counters(); fresh_udp();
    KlSocketHandle fd = kl_uefi_udp_socket(AF_INET_, SOCK_DGRAM_, 0);
    const KlDatagramOps *ops = kl_uefi_udp_dgram_ops(); KlDatagramSocketConfig cfg; memset(&cfg, 0, sizeof(cfg));
    (void)ops->configure(NULL, fd, AF_INET_, &cfg);
    unsigned long long gen = kl_uefi_udp_generation_h(fd);
    int q_before = kl_uefi_udp_provider_quarantined_count();   /* prior udp tests may have leaked slots */
    g_udp_transmit_mode = TOK_HANG;
    KlSockAddr dest; mk_ipv4(&dest, 10, 0, 2, 3, 53);
    CHECK(kl_uefi_udp_post_send(fd, "q", 1, &dest) == 0, "post_send (hangs)");
    g_cancel_signals = 0;
    kl_uefi_udp_close(fd);
    CHECK(g_destroy_child_calls == 0, "quarantine: child NOT destroyed");
    CHECK(kl_uefi_udp_provider_quarantined_count() == q_before + 1, "this Tx op quarantined one more slot");
    size_t nb = 0; int ok = 0;
    CHECK(kl_uefi_udp_op_state(fd, gen) == KL_UEFI_UDP_OP_QUARANTINED, "op_state == QUARANTINED");
    CHECK(kl_uefi_udp_poll_send(fd, gen, &nb, &ok) == KL_UEFI_UDP_OP_QUARANTINED,
          "poll_send on the quarantined Tx op == QUARANTINED");
    CHECK(kl_uefi_udp_cancel_send(fd, gen) == KL_UEFI_UDP_OP_QUARANTINED,
          "cancel_send on the quarantined Tx op == QUARANTINED (not RETIRED)");
    KlSocketHandle fd2 = kl_uefi_udp_socket(AF_INET_, SOCK_DGRAM_, 0);
    CHECK(kl_handle_valid(fd2), "a fresh udp socket still available after Tx quarantine");
    kl_uefi_udp_close(fd2);
}

/* SYNCHRONOUS dgram->send quarantine: a sync send whose Transmit times out AND whose
 * cancel is unconfirmed must go through the SAME centralized quarantine transition as close: bumping
 * the generation exactly once so {fd, captured_gen} classifies as QUARANTINED (not STALE_RETIRED),
 * retaining the child/events/token (no DestroyChild/CloseEvent), and never reusing the slot. */
static void t_udp_sync_send_quarantine(void) {
    T_CASE("udp: sync dgram->send timeout + unconfirmed cancel → centralized quarantine (gen bumped once)");
    reset_counters(); fresh_udp();
    KlSocketHandle fd = kl_uefi_udp_socket(AF_INET_, SOCK_DGRAM_, 0);
    const KlDatagramOps *ops = kl_uefi_udp_dgram_ops(); KlDatagramSocketConfig cfg; memset(&cfg, 0, sizeof(cfg));
    (void)ops->configure(NULL, fd, AF_INET_, &cfg);
    unsigned long long gen = kl_uefi_udp_generation_h(fd);
    int q_before = kl_uefi_udp_provider_quarantined_count();
    g_udp_transmit_mode = TOK_HANG;   /* Transmit posts but never completes */
    g_cancel_signals    = 0;          /* and the cancel-drain cannot confirm → quarantine */
    KlSockAddr dest; mk_ipv4(&dest, 10, 0, 2, 3, 53);
    CHECK(ops->send(NULL, fd, "x", 1, &dest, NULL, -1) < 0, "sync send fails on transmit timeout");
    CHECK(g_destroy_child_calls == 0, "quarantine: no DestroyChild (child retained)");
    CHECK(g_close_proto_calls == 0, "quarantine: no CloseProtocol (child retained)");
    CHECK(kl_uefi_udp_provider_quarantined_count() == q_before + 1, "this sync send quarantined one slot");
    CHECK(kl_uefi_udp_provider_live_count() == 0, "quarantined slot is not live (never reusable)");
    /* The load-bearing invariant: {fd, captured_gen} → QUARANTINED (generation bumped exactly once). */
    CHECK(kl_uefi_udp_op_state(fd, gen) == KL_UEFI_UDP_OP_QUARANTINED,
          "op {fd, captured_gen} == QUARANTINED (NOT STALE_RETIRED, generation bumped once)");
    KlSocketHandle fd2 = kl_uefi_udp_socket(AF_INET_, SOCK_DGRAM_, 0);
    CHECK(kl_handle_valid(fd2) && fd2 != fd, "a fresh socket uses a DIFFERENT slot (quarantined one leaked)");
    kl_uefi_udp_close(fd2);
}

/* ── event_efi datagram completion wiring: KlCompLife lifetime ───────────────────────────
 * These drive event_efi's post_dgram_recv/_send + drain against a REAL KlCompLife over a REAL
 * EFI_UDP4 socket (fake firmware), proving the frozen op-result → life contract:
 *   DELIVERED     → the event carries the transferred ref; after dispatch releases it AND the owner
 *                   ref is dropped, on_final runs (release on delivery + confirmed retirement);
 *   STALE_RETIRED → drain releases the op ref → on_final runs;
 *   QUARANTINED   → drain RETAINS the ref forever → on_final NEVER runs (Rx and Tx). */
static KlSocketHandle dgl_socket(void) {
    fresh_udp();
    KlSocketHandle fd = kl_uefi_udp_socket(AF_INET_, SOCK_DGRAM_, 0);
    const KlDatagramOps *ops = kl_uefi_udp_dgram_ops();
    KlDatagramSocketConfig cfg; memset(&cfg, 0, sizeof(cfg));
    (void)ops->configure(NULL, fd, AF_INET_, &cfg);
    return fd;
}

/* Complete the currently-outstanding (TOK_HANG) Transmit token with success: lets a test retire a
 * posted send step-by-step (sends are serialized, so g_udp_hung_tok is the one holding the Tx token). */
static void mock_complete_hung_tx(void) {
    if (!g_udp_hung_tok) return;
    MockEvent *e = (MockEvent *)g_udp_hung_tok->Event;
    if (e) e->signaled = 1;
    g_udp_hung_tok->Status = EFI_SUCCESS;
    tok_terminal(g_udp_hung_tok);
    g_udp_hung_tok = NULL;
}

/* Test-local transport holder: just the fields the mock post helpers read to build the neutral
 * by-value KlDgramSendOp/RecvOp. The real post seam is descriptor-based and never takes a transport
 * object, so a small local struct is all the mock needs. */
typedef struct {
    KlSocketHandle fd;
    unsigned char *recv_buf;
    size_t         recv_buf_size;
    void          *rx_life;
} MockDgramXport;

/* The datagram post seam is descriptor-based + caller-owned: the caller retains one KlCompLife
 * ref and TRANSFERS it into the op on a SUCCESSFUL post, releasing it on failure. These wrappers drive
 * the vtable exactly as the datagram core does (the EFI backend ignores the ctx arg: it reaches its
 * substrate via file-scope g_efi: so NULL is fine here). */
static int mock_post_dgram_send(const KlEventProvider *ep, MockDgramXport *dg,
                                const void *data, size_t len, const KlSockAddr *dest) {
    KlDgramSendOp op = { .fd = dg->fd, .data = data, .len = len, .dest = dest,
                         .src = NULL, .tos = -1, .life = (KlCompLife *)dg->rx_life };
    kl_internal_comp_life_retain(op.life);
    int rc = COMP(ep)->post_dgram_send(NULL, &op);
    if (rc != 0) kl_internal_comp_life_release(op.life);  /* failure or drop → caller releases; backend took nothing */
    return rc;
}
static int mock_post_dgram_recv(const KlEventProvider *ep, MockDgramXport *dg) {
    KlDgramRecvOp op = { .fd = dg->fd, .buf = dg->recv_buf, .cap = dg->recv_buf_size,
                         .capture = 0, .life = (KlCompLife *)dg->rx_life };
    kl_internal_comp_life_retain(op.life);
    int rc = COMP(ep)->post_dgram_recv(NULL, &op);
    if (rc < 0) kl_internal_comp_life_release(op.life);
    return rc;
}

/* Pending-send FIFO across freed-slot reuse: A/B/C accepted; A retires and B posts;
 * D is accepted into A's freed array slot but has a LATER acceptance sequence; when B retires, the pump
 * must post C (older) before D: proving order is by acceptance sequence, not array-slot index. */
static void t_dgram_send_fifo_hole_reuse(void) {
    T_CASE("dgram: pending-send queue is FIFO across freed-slot reuse (no reorder)");
    reset_counters(); talloc_reset(); g_on_final_ran = 0;
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    KlSocketHandle fd = dgl_socket();
    int owner = 0;
    KlCompLife *life = kl_internal_comp_life_create(&g_ta, &owner, mock_on_final, NULL, (KlCompLifeDispatchFn)0);
    MockDgramXport dg; memset(&dg, 0, sizeof(dg)); dg.fd = fd; dg.rx_life = life;
    g_udp_transmit_mode = TOK_HANG;   /* sends post but do NOT auto-complete: step them manually */
    KlSockAddr dA, dB, dC, dD;
    mk_ipv4(&dA, 10, 0, 2, 3, 1); mk_ipv4(&dB, 10, 0, 2, 4, 1);
    mk_ipv4(&dC, 10, 0, 2, 5, 1); mk_ipv4(&dD, 10, 0, 2, 6, 1);
    CHECK(mock_post_dgram_send(ep, &dg, "A", 1, &dA) == 0, "A accepted (posts first)");
    CHECK(mock_post_dgram_send(ep, &dg, "B", 1, &dB) == 0, "B accepted (queued)");
    CHECK(mock_post_dgram_send(ep, &dg, "C", 1, &dC) == 0, "C accepted (queued)");
    CHECK(g_udp_tx_calls == 1 && g_udp_tx_dst[3] == 3, "A posted first (10.0.2.3)");
    KlCompletionEvent evs[8];
    int released = 0;
    /* A retires → B posts */
    mock_complete_hung_tx();
    int dn = COMP(ep)->drain(NULL, evs, 8, 0);
    for (int i = 0; i < dn; i++) if (evs[i].kind == KL_COMP_DGRAM_SEND) { kl_internal_comp_life_release(evs[i].life); released++; }
    CHECK(g_udp_tx_calls == 2 && g_udp_tx_dst[3] == 4, "after A retired, B posted (10.0.2.4)");
    /* D accepted: reuses A's freed array slot but has a later sequence than C */
    CHECK(mock_post_dgram_send(ep, &dg, "D", 1, &dD) == 0, "D accepted (reuses A's freed slot)");
    CHECK(g_udp_tx_calls == 2, "D queued (B still in flight)");
    /* B retires → FIFO must pump C (older), NOT D */
    mock_complete_hung_tx();
    dn = COMP(ep)->drain(NULL, evs, 8, 0);
    for (int i = 0; i < dn; i++) if (evs[i].kind == KL_COMP_DGRAM_SEND) { kl_internal_comp_life_release(evs[i].life); released++; }
    CHECK(g_udp_tx_dst[3] == 5, "FIFO: C posted next (10.0.2.5), NOT D, no reorder on slot reuse");
    /* drain C then D so nothing leaks */
    mock_complete_hung_tx();
    dn = COMP(ep)->drain(NULL, evs, 8, 0);
    for (int i = 0; i < dn; i++) if (evs[i].kind == KL_COMP_DGRAM_SEND) { kl_internal_comp_life_release(evs[i].life); released++; }
    CHECK(g_udp_tx_dst[3] == 6, "D posted last (10.0.2.6)");
    mock_complete_hung_tx();
    dn = COMP(ep)->drain(NULL, evs, 8, 0);
    for (int i = 0; i < dn; i++) if (evs[i].kind == KL_COMP_DGRAM_SEND) { kl_internal_comp_life_release(evs[i].life); released++; }
    CHECK(released == 4, "all four sends retired (A,B,C,D)");
    kl_internal_comp_life_mark_dead(life); kl_internal_comp_life_release(life);
    CHECK(g_on_final_ran == 1, "owner drop after all sends released → on_final once");
    kl_uefi_udp_close(fd); kl_uefi_event_provider_reset(); talloc_free_all();
}

static void t_dgram_life_delivered_recv(void) {
    T_CASE("dgram life: DELIVERED transfers the ref → dispatch+owner release run on_final");
    reset_counters(); talloc_reset(); g_on_final_ran = 0;
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    KlSocketHandle fd = dgl_socket();
    int owner = 0;
    KlCompLife *life = kl_internal_comp_life_create(&g_ta, &owner, mock_on_final, NULL, (KlCompLifeDispatchFn)0);   /* refcount 1 (owner) */
    CHECK(life != NULL, "KlCompLife created (owner ref)");
    unsigned char rbuf[64];
    MockDgramXport dg; memset(&dg, 0, sizeof(dg));
    dg.fd = fd; dg.recv_buf = rbuf; dg.recv_buf_size = sizeof(rbuf); dg.rx_life = life;
    memcpy(g_udp_resp, "abc", 3); g_udp_resp_len = 3; g_udp_receive_mode = TOK_COMPLETE_OK;
    CHECK(mock_post_dgram_recv(ep, &dg) == 0, "post_dgram_recv (op ref retained → 2)");
    int terr = 9;   /* a posted-but-undrained op is live → retire says PENDING, not RETIRED */
    CHECK(COMP(ep)->retire_dgram(NULL, life, KL_DGRAM_OP_RECV, &terr) == KL_DGRAM_RETIRE_PENDING,
          "7B-2 retire_dgram: live posted recv → PENDING");
    KlCompletionEvent evs[4];
    int dn = COMP(ep)->drain(NULL, evs, 4, 0);
    int idx = -1; for (int i = 0; i < dn; i++) if (evs[i].kind == KL_COMP_DGRAM_RECV) idx = i;
    CHECK(idx >= 0, "drain emitted KL_COMP_DGRAM_RECV");
    CHECK(idx >= 0 && evs[idx].life == life, "event carries the TRANSFERRED life ref");
    CHECK(idx >= 0 && evs[idx].ok == 1 && evs[idx].bytes == 3, "delivered payload (3 bytes)");
    CHECK(g_on_final_ran == 0, "on_final NOT run yet (event + owner refs outstanding)");
    if (idx >= 0) kl_internal_comp_life_release(evs[idx].life);   /* dispatch releases after delivery */
    CHECK(g_on_final_ran == 0, "still not run (owner ref remains)");
    CHECK(COMP(ep)->retire_dgram(NULL, life, KL_DGRAM_OP_RECV, &terr) == KL_DGRAM_RETIRE_RETIRED,
          "7B-2 retire_dgram: delivered+drained recv → RETIRED (op physically gone)");
    CHECK(terr == 0, "7B-2 retire_dgram: no transport error on a clean retirement");
    kl_internal_comp_life_mark_dead(life); kl_internal_comp_life_release(life);   /* owner drop (kl_datagram_free) */
    CHECK(g_on_final_ran == 1, "on_final RAN once event + owner refs released (confirmed retirement)");
    kl_uefi_udp_close(fd); kl_uefi_event_provider_reset(); talloc_free_all();
}

/* Two back-to-back completion sends before any drain: EFI has ONE Tx token per socket,
 * so event_efi QUEUES the second and serializes: both must be ACCEPTED (the second must NOT fail),
 * post distinct destinations, and retire independently (each transfers/releases its own life ref). */
static void t_dgram_two_concurrent_sends(void) {
    T_CASE("dgram: two back-to-back sends before drain (queued + serialized over one EFI Tx token)");
    reset_counters(); talloc_reset(); g_on_final_ran = 0;
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    KlSocketHandle fd = dgl_socket();
    int owner = 0;
    KlCompLife *life = kl_internal_comp_life_create(&g_ta, &owner, mock_on_final, NULL, (KlCompLifeDispatchFn)0);   /* owner ref */
    MockDgramXport dg; memset(&dg, 0, sizeof(dg)); dg.fd = fd; dg.rx_life = life;
    g_udp_transmit_mode = TOK_COMPLETE_OK;
    KlSockAddr d1, d2; mk_ipv4(&d1, 10, 0, 2, 3, 53); mk_ipv4(&d2, 10, 0, 2, 4, 5353);
    CHECK(mock_post_dgram_send(ep, &dg, "AAAA", 4, &d1) == 0, "send#1 accepted");
    CHECK(mock_post_dgram_send(ep, &dg, "BB", 2, &d2) == 0, "send#2 ACCEPTED before any drain (not -1)");
    CHECK(g_udp_tx_calls == 1, "only ONE EFI Transmit posted (send#2 queued)");
    CHECK(g_udp_tx_dst[3] == 3 && g_udp_tx_dport == 53, "send#1 posted first (10.0.2.3:53)");
    /* Drain until both sends retire (each completes when it reaches the head of the per-fd queue;
     * a fast fake may retire both within one drain: count totals, not per-drain). */
    KlCompletionEvent evs[4];
    int total = 0;
    for (int d = 0; d < 3 && total < 2; d++) {
        int dn = COMP(ep)->drain(NULL, evs, 4, 0);
        for (int i = 0; i < dn; i++)
            if (evs[i].kind == KL_COMP_DGRAM_SEND) { total++; kl_internal_comp_life_release(evs[i].life); }
    }
    CHECK(total == 2, "both sends completed (2 DGRAM_SEND completions, independent retirement)");
    CHECK(g_udp_tx_calls == 2, "send#2 was pumped onto the freed Tx token (2 Transmits total)");
    CHECK(g_udp_tx_dst[3] == 4 && g_udp_tx_dport == 5353, "send#2's distinct dest was posted (10.0.2.4:5353)");
    kl_internal_comp_life_mark_dead(life); kl_internal_comp_life_release(life);   /* owner drop */
    CHECK(g_on_final_ran == 1, "both sends' refs released + owner drop → on_final once");
    kl_uefi_udp_close(fd); kl_uefi_event_provider_reset(); talloc_free_all();
}

/* End-to-end KlDatagram: a per-packet-TOS send over EFI_UDP4: which the EFI
 * datagram provider cannot honour per packet: must be REJECTED (a non-ACCEPTED status, no Transmit),
 * NOT silently queued, even when the shared provider io_status held a stale WOULD_BLOCK. Preserves the
 * EFI unsupported-send coverage over the public API. */
static void t_udp_e2e_unsupported_send_not_queued(void) {
    T_CASE("dgram e2e: KlDatagram TOS send REJECTED (not queued) over EFI_UDP4 despite stale io_status");
    reset_counters();
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    KlEventCtx ev;
    CHECK(kl_event_ctx_init_ex(&ev, &g_ta, ep) == 0, "event ctx init (EFI completion)");
    ev.sockets = kl_uefi_socket_provider(&g_bs, (EFI_HANDLE)0x1);   /* unified provider (DATAGRAM) */
    KlDatagram udp;
    KlDatagramSocketConfig uc; memset(&uc, 0, sizeof(uc)); uc.ctx = &ev; uc.family = AF_INET_; uc.alloc = &g_ta;
    CHECK(kl_datagram_socket_init(&udp, &uc) == 0, "kl_datagram_socket_init over EFI_UDP4 (completion)");
    /* Poison the provider-global io_status with a stale WOULD_BLOCK (as a prior stream would-block would). */
    kl_uefi_provider_set_last_status(EFI_NOT_READY);
    KlSockAddr dest; mk_ipv4(&dest, 10, 0, 2, 3, 53);
    KlDatagramSendStatus r = kl_datagram_send(   /* tos>=0 → unsupported per-packet TOS over EFI → reject */
        &udp, &(KlDatagramMessage){ .data = "x", .len = 1, .peer = &dest, .tos = 5 });
    CHECK(r != KL_DATAGRAM_ACCEPTED, "TOS send REJECTED: NOT queued (an accepted send is KL_DATAGRAM_ACCEPTED)");
    CHECK(g_udp_tx_calls == 0, "no EFI Transmit for a rejected send");
    /* Public close lifecycle: abortive close → pump until CLOSED → free. */
    (void)kl_datagram_close_cancel(&udp);
    for (int i = 0; i < 16 && kl_datagram_close_state(&udp) != KL_DGRAM_CLOSE_CLOSED; i++) kl_event_ctx_run(&ev, 8, 0);
    CHECK(kl_datagram_close_state(&udp) == KL_DGRAM_CLOSE_CLOSED, "e2e close reached CLOSED");
    kl_datagram_free(&udp);
    kl_event_ctx_free(&ev);
    kl_uefi_event_provider_reset();
}

/* The EFI datagram op pool is a small static array. A send that finds it full is a passing
 * shortage of that one datagram: the post refuses it as a per-datagram drop (nothing taken, the
 * caller keeps its life ref), the public send counts the drop, and once ops free up the next send
 * is accepted and goes out. A plain post failure would latch the send side instead. */
static void t_udp_e2e_op_pool_full_drops_one_send(void) {
    T_CASE("dgram e2e: a send that finds the op pool full is dropped and counted, not latched");
    reset_counters();
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    KlEventCtx ev;
    CHECK(kl_event_ctx_init_ex(&ev, &g_ta, ep) == 0, "event ctx init (EFI completion)");
    ev.sockets = kl_uefi_socket_provider(&g_bs, (EFI_HANDLE)0x1);
    KlDatagram udp;
    KlDatagramSocketConfig uc; memset(&uc, 0, sizeof(uc)); uc.ctx = &ev; uc.family = AF_INET_; uc.alloc = &g_ta;
    CHECK(kl_datagram_socket_init(&udp, &uc) == 0, "kl_datagram_socket_init over EFI_UDP4 (completion)");
    KlSockAddr dest; mk_ipv4(&dest, 10, 0, 2, 3, 53);

    /* Fill every op slot with sends of another owner on the same socket: the first holds the one
     * Tx token (hung), the rest queue behind it. */
    int owner = 0; g_on_final_ran = 0;
    KlCompLife *filler = kl_internal_comp_life_create(&g_ta, &owner, mock_on_final, NULL, (KlCompLifeDispatchFn)0);
    MockDgramXport fx; memset(&fx, 0, sizeof(fx)); fx.fd = kl_datagram_fd(&udp); fx.rx_life = filler;
    g_udp_transmit_mode = TOK_HANG;
    int filled = 0;
    for (int i = 0; i < 64 && mock_post_dgram_send(ep, &fx, "f", 1, &dest) == 0; i++) filled++;
    CHECK(filled > 0, "the op pool accepted some filler sends");
    CHECK(mock_post_dgram_send(ep, &fx, "f", 1, &dest) == KL_COMP_POST_DROPPED,
          "a post into a full op pool is a per-datagram drop");
    int tx_before = g_udp_tx_calls;

    KlDatagramSendStatus r1 = kl_datagram_send(
        &udp, &(KlDatagramMessage){ .data = "lost", .len = 4, .peer = &dest, .tos = -1 });
    CHECK(r1 == KL_DATAGRAM_ACCEPTED, "the send is accepted (then dropped at the post)");
    CHECK(kl_datagram_dropped(&udp) == 1, "the dropped datagram is counted");
    CHECK(kl_datagram_send_queued(&udp) == 0, "nothing stays queued");

    /* Free the pool: the hung Transmit completes and the queued filler sends then go out. */
    mock_complete_hung_tx();
    g_udp_transmit_mode = TOK_COMPLETE_OK;
    int retired = 0;
    for (int round = 0; round < 64 && retired < filled; round++) {
        KlCompletionEvent evs[8];
        int dn = COMP(ep)->drain(NULL, evs, 8, 0);
        for (int i = 0; i < dn; i++)
            if (evs[i].kind == KL_COMP_DGRAM_SEND && evs[i].life == filler) {
                retired++;
                kl_internal_comp_life_release(evs[i].life);
            }
    }
    CHECK(retired == filled, "every filler send retired (op pool free again)");

    KlDatagramSendStatus r2 = kl_datagram_send(
        &udp, &(KlDatagramMessage){ .data = "after", .len = 5, .peer = &dest, .tos = -1 });
    CHECK(r2 == KL_DATAGRAM_ACCEPTED, "a later send is accepted (the send side did not latch)");
    for (int i = 0; i < 4 && kl_datagram_send_queued(&udp) > 0; i++) kl_event_ctx_run(&ev, 8, 0);
    CHECK(g_udp_tx_calls > tx_before + filled - 1, "the later send reached the firmware");
    CHECK(g_udp_tx_len == 5, "the last Transmit carried the later datagram");
    CHECK(kl_datagram_dropped(&udp) == 1, "no further drop");

    kl_internal_comp_life_mark_dead(filler); kl_internal_comp_life_release(filler);
    CHECK(g_on_final_ran == 1, "the filler owner's life was released exactly (no ref leaked by the drop)");
    (void)kl_datagram_close_cancel(&udp);
    for (int i = 0; i < 16 && kl_datagram_close_state(&udp) != KL_DGRAM_CLOSE_CLOSED; i++) kl_event_ctx_run(&ev, 8, 0);
    CHECK(kl_datagram_close_state(&udp) == KL_DGRAM_CLOSE_CLOSED, "e2e close reached CLOSED");
    kl_datagram_free(&udp);
    kl_event_ctx_free(&ev);
    kl_uefi_event_provider_reset();
}

/* End-to-end: a FAILED completion send must still release its full q_bytes reservation
 * -- the datagram send machine reserves snd_len at post and releases ev->bytes on completion, so the
 * drain must emit snd_len even on failure, else the send queue stays inflated and on_drain never fires
 * (false backpressure). */
static void t_udp_e2e_failed_send_releases_queue(void) {
    T_CASE("dgram e2e: a FAILED completion send releases its q_bytes reservation → queue→0 + on_drain fires");
    reset_counters();
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    KlEventCtx ev;
    CHECK(kl_event_ctx_init_ex(&ev, &g_ta, ep) == 0, "event ctx init (EFI completion)");
    ev.sockets = kl_uefi_socket_provider(&g_bs, (EFI_HANDLE)0x1);
    KlDatagram udp;
    KlDatagramSocketConfig uc; memset(&uc, 0, sizeof(uc)); uc.ctx = &ev; uc.family = AF_INET_; uc.alloc = &g_ta;
    CHECK(kl_datagram_socket_init(&udp, &uc) == 0, "kl_datagram_socket_init over EFI_UDP4 (completion)");
    g_udp_e2e_drain_fired = 0;
    kl_datagram_on_drain(&udp, udp_e2e_on_drain, NULL);
    KlSockAddr dest; mk_ipv4(&dest, 10, 0, 2, 3, 53);
    g_udp_transmit_mode   = TOK_COMPLETE_OK;
    g_udp_transmit_status = EFI_INVALID_PARAMETER;   /* the Transmit token completes with a FAILURE status */
    KlDatagramSendStatus r = kl_datagram_send(   /* completion post → reserves 5 bytes */
        &udp, &(KlDatagramMessage){ .data = "hello", .len = 5, .peer = &dest, .tos = -1 });
    CHECK(r == KL_DATAGRAM_ACCEPTED, "completion send accepted (posted + reserved)");
    CHECK(kl_datagram_send_queued_bytes(&udp) == 5, "5 bytes reserved in the send queue");
    for (int i = 0; i < 4 && kl_datagram_send_queued_bytes(&udp) > 0; i++) kl_event_ctx_run(&ev, 8, 0);
    CHECK(kl_datagram_send_queued_bytes(&udp) == 0, "FAILED send RELEASED its full reservation → queue back to 0");
    CHECK(g_udp_e2e_drain_fired >= 1, "on_drain fired (non-empty → empty) after the failed send retired");
    /* Public close lifecycle: abortive close → pump until CLOSED → free. */
    (void)kl_datagram_close_cancel(&udp);
    for (int i = 0; i < 16 && kl_datagram_close_state(&udp) != KL_DGRAM_CLOSE_CLOSED; i++) kl_event_ctx_run(&ev, 8, 0);
    CHECK(kl_datagram_close_state(&udp) == KL_DGRAM_CLOSE_CLOSED, "e2e close reached CLOSED");
    kl_datagram_free(&udp);
    kl_event_ctx_free(&ev);
    kl_uefi_event_provider_reset();
}

/* The deferred-post-failure emit site: when a queued send's substrate post fails (the
 * Transmit CALL is rejected), its ok=0 completion must still carry bytes == snd_len so the reservation
 * is released. Post send#1 (completes), queue send#2, then fail send#2's pump-post; assert send#2's
 * failed completion carries bytes == its own snd_len. */
static void t_dgram_deferred_post_failure_releases(void) {
    T_CASE("dgram: a deferred-post-failure send emits ok=0 with bytes==snd_len (releases reservation)");
    reset_counters(); talloc_reset(); g_on_final_ran = 0;
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    KlSocketHandle fd = dgl_socket();
    int owner = 0;
    KlCompLife *life = kl_internal_comp_life_create(&g_ta, &owner, mock_on_final, NULL, (KlCompLifeDispatchFn)0);
    MockDgramXport dg; memset(&dg, 0, sizeof(dg)); dg.fd = fd; dg.rx_life = life;
    g_udp_transmit_mode = TOK_COMPLETE_OK;
    KlSockAddr d1, d2; mk_ipv4(&d1, 10, 0, 2, 3, 53); mk_ipv4(&d2, 10, 0, 2, 4, 5353);
    CHECK(mock_post_dgram_send(ep, &dg, "AAAA", 4, &d1) == 0, "send#1 posted+completes");
    CHECK(mock_post_dgram_send(ep, &dg, "BBBBB", 5, &d2) == 0, "send#2 queued (snd_len 5)");
    g_udp_transmit_ret = EFI_INVALID_PARAMETER;   /* send#2's pump-post (Transmit call) will be REJECTED */
    KlCompletionEvent evs[8];
    int fail_bytes = -1, ok_bytes = -1;
    for (int d = 0; d < 3; d++) {
        int dn = COMP(ep)->drain(NULL, evs, 8, 0);
        for (int i = 0; i < dn; i++) if (evs[i].kind == KL_COMP_DGRAM_SEND) {
            if (evs[i].ok) ok_bytes = (int)evs[i].bytes; else fail_bytes = (int)evs[i].bytes;
            kl_internal_comp_life_release(evs[i].life);
        }
    }
    CHECK(ok_bytes == 4, "send#1 (success) carried bytes==snd_len(4)");
    CHECK(fail_bytes == 5, "send#2 (deferred-post-failure) carried bytes==snd_len(5), releasing its reservation");
    kl_internal_comp_life_mark_dead(life); kl_internal_comp_life_release(life);
    CHECK(g_on_final_ran == 1, "both sends retired + owner drop → on_final once");
    kl_uefi_udp_close(fd); kl_uefi_event_provider_reset(); talloc_free_all();
}

/* UEFI network status codes a Transmit can end with (UEFI 2.10 Appendix D), for the per-datagram
 * send-failure tests below. */
#ifndef EFI_ICMP_ERROR
#define EFI_ICMP_ERROR          EFIERR(22)
#endif
#ifndef EFI_NETWORK_UNREACHABLE
#define EFI_NETWORK_UNREACHABLE EFIERR(100)
#endif
#ifndef EFI_HOST_UNREACHABLE
#define EFI_HOST_UNREACHABLE    EFIERR(101)
#endif
#ifndef EFI_PORT_UNREACHABLE
#define EFI_PORT_UNREACHABLE    EFIERR(103)
#endif
#ifndef EFI_BAD_BUFFER_SIZE
#define EFI_BAD_BUFFER_SIZE     EFIERR(4)
#endif

/* A Transmit that ends with an unreachable / ICMP status (or whose Transmit CALL is refused with one)
 * failed for that datagram only: the send completion is marked dropped. Any other failure status
 * (EFI_INVALID_PARAMETER here) is not. */
static int dgram_send_dropped_flag(const KlEventProvider *ep, MockDgramXport *dg, EFI_STATUS tok_status,
                                   EFI_STATUS call_ret, int *out_ok) {
    g_udp_transmit_mode = TOK_COMPLETE_OK;
    g_udp_transmit_status = tok_status;
    g_udp_transmit_ret = call_ret;
    KlSockAddr d; mk_ipv4(&d, 10, 0, 2, 3, 53);
    int dropped = -1;
    *out_ok = -1;
    if (mock_post_dgram_send(ep, dg, "AAAA", 4, &d) != 0) return -2;
    KlCompletionEvent evs[8];
    for (int k = 0; k < 3 && dropped < 0; k++) {
        int dn = COMP(ep)->drain(NULL, evs, 8, 0);
        for (int i = 0; i < dn; i++) if (evs[i].kind == KL_COMP_DGRAM_SEND) {
            dropped = evs[i].dropped; *out_ok = evs[i].ok;
            kl_internal_comp_life_release(evs[i].life);
        }
    }
    g_udp_transmit_status = EFI_SUCCESS; g_udp_transmit_ret = EFI_SUCCESS;
    return dropped;
}
static void t_dgram_send_unreachable_is_dropped(void) {
    T_CASE("dgram: a send that fails unreachable / ICMP is a per-datagram drop (ev.dropped), others are not");
    reset_counters(); talloc_reset(); g_on_final_ran = 0;
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    KlSocketHandle fd = dgl_socket();
    int owner = 0;
    KlCompLife *life = kl_internal_comp_life_create(&g_ta, &owner, mock_on_final, NULL, (KlCompLifeDispatchFn)0);
    MockDgramXport dg; memset(&dg, 0, sizeof(dg)); dg.fd = fd; dg.rx_life = life;
    int ok = -1;
    CHECK(dgram_send_dropped_flag(ep, &dg, EFI_HOST_UNREACHABLE, EFI_SUCCESS, &ok) == 1 && ok == 0,
          "Tx token EFI_HOST_UNREACHABLE → ok=0, dropped=1");
    CHECK(dgram_send_dropped_flag(ep, &dg, EFI_NETWORK_UNREACHABLE, EFI_SUCCESS, &ok) == 1 && ok == 0,
          "Tx token EFI_NETWORK_UNREACHABLE → dropped=1");
    CHECK(dgram_send_dropped_flag(ep, &dg, EFI_PORT_UNREACHABLE, EFI_SUCCESS, &ok) == 1 && ok == 0,
          "Tx token EFI_PORT_UNREACHABLE → dropped=1");
    CHECK(dgram_send_dropped_flag(ep, &dg, EFI_ICMP_ERROR, EFI_SUCCESS, &ok) == 1 && ok == 0,
          "Tx token EFI_ICMP_ERROR → dropped=1");
    CHECK(dgram_send_dropped_flag(ep, &dg, EFI_SUCCESS, EFI_NETWORK_UNREACHABLE, &ok) == 1 && ok == 0,
          "Transmit CALL refused EFI_NETWORK_UNREACHABLE (post_failed) → dropped=1");
    CHECK(dgram_send_dropped_flag(ep, &dg, EFIERR(102), EFI_SUCCESS, &ok) == 1 && ok == 0,
          "Tx token spec 102 (EFI_PROTOCOL_UNREACHABLE) → dropped=1");
    CHECK(dgram_send_dropped_flag(ep, &dg, EFI_SUCCESS, EFI_NOT_FOUND, &ok) == 1 && ok == 0,
          "Transmit CALL refused EFI_NOT_FOUND (the EDK2 no-route result) → dropped=1");
    CHECK(dgram_send_dropped_flag(ep, &dg, EFI_SUCCESS, EFI_BAD_BUFFER_SIZE, &ok) == 1 && ok == 0,
          "Transmit CALL refused EFI_BAD_BUFFER_SIZE (larger than the path takes) → dropped=1");
    CHECK(dgram_send_dropped_flag(ep, &dg, EFI_INVALID_PARAMETER, EFI_SUCCESS, &ok) == 0 && ok == 0,
          "Tx token EFI_INVALID_PARAMETER → dropped=0 (not per-datagram)");
    {   /* an IPv6 peer on the IPv4-only EFI_UDP4 provider: a peer this socket cannot use, for this
         * datagram only (the hosted providers report EAFNOSUPPORT, per-datagram) */
        KlSockAddr d6;
        CHECK(kl_sockaddr_parse(&d6, "::1", 53) == 0, "parse an IPv6 peer");
        int tx_before = g_udp_tx_calls, dropped = -1;
        CHECK(mock_post_dgram_send(ep, &dg, "AAAA", 4, &d6) == 0, "IPv6-peer send accepted (queued)");
        KlCompletionEvent evs[8];
        for (int k = 0; k < 3 && dropped < 0; k++) {
            int dn = COMP(ep)->drain(NULL, evs, 8, 0);
            for (int i = 0; i < dn; i++) if (evs[i].kind == KL_COMP_DGRAM_SEND) {
                dropped = evs[i].dropped;
                kl_internal_comp_life_release(evs[i].life);
            }
        }
        CHECK(dropped == 1, "IPv6 peer on EFI_UDP4 → dropped=1 (not the sticky send error)");
        CHECK(g_udp_tx_calls == tx_before, "no Transmit for the IPv6 peer");
    }
    CHECK(dgram_send_dropped_flag(ep, &dg, EFI_SUCCESS, EFI_SUCCESS, &ok) == 0 && ok == 1,
          "a successful send → ok=1, dropped=0");
    kl_internal_comp_life_mark_dead(life); kl_internal_comp_life_release(life);
    CHECK(g_on_final_ran == 1, "every send retired + owner drop → on_final once");
    kl_uefi_udp_close(fd); kl_uefi_event_provider_reset(); talloc_free_all();
}

/* End to end over the public KlDatagram: a send whose Transmit ends EFI_HOST_UNREACHABLE is dropped
 * and counted, and the next send is still accepted and transmitted (not the sticky send error). */
static void t_udp_e2e_unreachable_send_keeps_sending(void) {
    T_CASE("dgram e2e: an unreachable send is dropped, the next send still goes out");
    reset_counters();
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    KlEventCtx ev;
    CHECK(kl_event_ctx_init_ex(&ev, &g_ta, ep) == 0, "event ctx init (EFI completion)");
    ev.sockets = kl_uefi_socket_provider(&g_bs, (EFI_HANDLE)0x1);
    KlDatagram udp;
    KlDatagramSocketConfig uc; memset(&uc, 0, sizeof(uc)); uc.ctx = &ev; uc.family = AF_INET_; uc.alloc = &g_ta;
    CHECK(kl_datagram_socket_init(&udp, &uc) == 0, "kl_datagram_socket_init over EFI_UDP4 (completion)");
    KlSockAddr dest; mk_ipv4(&dest, 10, 0, 2, 3, 53);
    g_udp_transmit_mode   = TOK_COMPLETE_OK;
    g_udp_transmit_status = EFI_HOST_UNREACHABLE;
    KlDatagramSendStatus r = kl_datagram_send(
        &udp, &(KlDatagramMessage){ .data = "hello", .len = 5, .peer = &dest, .tos = -1 });
    CHECK(r == KL_DATAGRAM_ACCEPTED, "send#1 accepted (posted)");
    for (int i = 0; i < 4 && kl_datagram_send_queued(&udp) > 0; i++) kl_event_ctx_run(&ev, 8, 0);
    CHECK(kl_datagram_dropped(&udp) == 1, "send#1 counted as dropped");
    g_udp_transmit_status = EFI_SUCCESS;
    int tx_before = g_udp_tx_calls;
    r = kl_datagram_send(&udp, &(KlDatagramMessage){ .data = "again", .len = 5, .peer = &dest, .tos = -1 });
    CHECK(r == KL_DATAGRAM_ACCEPTED, "send#2 accepted (was ERROR: the failure latched)");
    for (int i = 0; i < 4 && kl_datagram_send_queued(&udp) > 0; i++) kl_event_ctx_run(&ev, 8, 0);
    CHECK(g_udp_tx_calls == tx_before + 1, "send#2 reached the firmware (one more Transmit)");
    (void)kl_datagram_close_cancel(&udp);
    for (int i = 0; i < 16 && kl_datagram_close_state(&udp) != KL_DGRAM_CLOSE_CLOSED; i++) kl_event_ctx_run(&ev, 8, 0);
    CHECK(kl_datagram_close_state(&udp) == KL_DGRAM_CLOSE_CLOSED, "e2e close reached CLOSED");
    kl_datagram_free(&udp);
    kl_event_ctx_free(&ev);
    kl_uefi_event_provider_reset();
}

static void t_dgram_life_stale_release_recv(void) {
    T_CASE("dgram life: STALE_RETIRED (clean close) EMITS a terminal + TRANSFERS the op ref (router releases → on_final)");
    reset_counters(); talloc_reset(); g_on_final_ran = 0;
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    KlSocketHandle fd = dgl_socket();
    int owner = 0;
    KlCompLife *life = kl_internal_comp_life_create(&g_ta, &owner, mock_on_final, NULL, (KlCompLifeDispatchFn)0);
    unsigned char rbuf[64];
    MockDgramXport dg; memset(&dg, 0, sizeof(dg));
    dg.fd = fd; dg.recv_buf = rbuf; dg.recv_buf_size = sizeof(rbuf); dg.rx_life = life;
    g_udp_receive_mode = TOK_HANG;   /* posted, never completes: reaped cleanly at close */
    CHECK(mock_post_dgram_recv(ep, &dg) == 0, "post_dgram_recv (→ 2)");
    g_cancel_signals = 1;
    kl_uefi_udp_close(fd);   /* clean close reaps the token, bumps the generation */
    kl_internal_comp_life_mark_dead(life); kl_internal_comp_life_release(life);   /* owner drop → refcount 1 (op) */
    CHECK(g_on_final_ran == 0, "on_final not run yet (op ref remains after owner drop)");
    KlCompletionEvent evs[4];
    int dn = COMP(ep)->drain(NULL, evs, 4, 0);
    /* STALE_RETIRED EMITS a KL_COMP_DGRAM_RECV terminal (ok=0, no delivery) so the recv
     * MACHINE retires (recv_inflight → 0: required by the confirmed-detachment close). The op ref is
     * TRANSFERRED into the event, NOT released by the drain; the router/dispatch releases it. */
    int idx = -1; for (int i = 0; i < dn; i++) if (evs[i].kind == KL_COMP_DGRAM_RECV) idx = i;
    CHECK(idx >= 0, "STALE_RETIRED emits a terminal (retires recv_inflight)");
    CHECK(idx >= 0 && evs[idx].ok == 0, "the terminal carries ok=0 (no delivery)");
    CHECK(idx >= 0 && evs[idx].retain_life == 0, "the terminal TRANSFERS the ref (retain_life=0)");
    CHECK(g_on_final_ran == 0, "drain did NOT release: the ref is transferred to the event");
    /* Router (no-handler token → kl_internal_comp_run fallback) releases the transferred ref iff !retain_life. */
    if (idx >= 0 && evs[idx].life && !evs[idx].retain_life) kl_internal_comp_life_release(evs[idx].life);
    CHECK(g_on_final_ran == 1, "router released the transferred ref → on_final RAN");
    kl_uefi_event_provider_reset(); talloc_free_all();
}

/* Clean teardown releases: a cleanly-closed socket's op is STALE_RETIRED, so el_close
 * (ctx teardown, WITHOUT another drain) must RELEASE its life ref: on_final runs, no receive-storage
 * leak on ordinary teardown. (Contrast the QUARANTINE tests, where el_close/drain must RETAIN.) */
static void t_dgram_teardown_clean_release(void) {
    T_CASE("dgram teardown: clean close + el_close (no drain) → on_final runs (STALE_RETIRED released)");
    reset_counters(); talloc_reset(); g_on_final_ran = 0;
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    KlSocketHandle fd = dgl_socket();
    int owner = 0;
    KlCompLife *life = kl_internal_comp_life_create(&g_ta, &owner, mock_on_final, NULL, (KlCompLifeDispatchFn)0);
    unsigned char rbuf[64];
    MockDgramXport dg; memset(&dg, 0, sizeof(dg));
    dg.fd = fd; dg.recv_buf = rbuf; dg.recv_buf_size = sizeof(rbuf); dg.rx_life = life;
    g_udp_receive_mode = TOK_HANG;
    CHECK(mock_post_dgram_recv(ep, &dg) == 0, "post_dgram_recv (→ 2)");
    g_cancel_signals = 1;
    kl_uefi_udp_close(fd);   /* CLEAN close reaps the token */
    kl_internal_comp_life_mark_dead(life); kl_internal_comp_life_release(life);   /* owner drop → refcount 1 (op) */
    CHECK(g_on_final_ran == 0, "on_final not run yet (op ref remains; NO drain happens)");
    ep->ops->close(NULL);   /* el_close: an ordinary ctx teardown, no further drain */
    CHECK(g_on_final_ran == 1, "el_close RELEASED the STALE_RETIRED op ref → on_final RAN (no leak)");
    kl_uefi_event_provider_reset();
}

static void t_dgram_life_quarantine_recv(void) {
    T_CASE("dgram life: QUARANTINED Rx RETAINS the ref forever → on_final NEVER runs");
    reset_counters(); talloc_reset(); g_on_final_ran = 0;
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    KlSocketHandle fd = dgl_socket();
    int owner = 0;
    KlCompLife *life = kl_internal_comp_life_create(&g_ta, &owner, mock_on_final, NULL, (KlCompLifeDispatchFn)0);
    unsigned char rbuf[64];
    MockDgramXport dg; memset(&dg, 0, sizeof(dg));
    dg.fd = fd; dg.recv_buf = rbuf; dg.recv_buf_size = sizeof(rbuf); dg.rx_life = life;
    g_udp_receive_mode = TOK_HANG;
    CHECK(mock_post_dgram_recv(ep, &dg) == 0, "post_dgram_recv (→ 2)");
    g_cancel_signals = 0;
    kl_uefi_udp_close(fd);   /* unconfirmed → quarantine */
    int terr = 7;
    CHECK(COMP(ep)->retire_dgram(NULL, life, KL_DGRAM_OP_RECV, &terr) == KL_DGRAM_RETIRE_QUARANTINED,
          "7B-2 retire_dgram: unconfirmed Rx → QUARANTINED (the EFI override)");
    CHECK(terr == 0, "7B-2 retire_dgram: no transport error flagged under quarantine");
    kl_internal_comp_life_mark_dead(life); kl_internal_comp_life_release(life);   /* owner drop → refcount 1 (op) */
    KlCompletionEvent evs[4];
    (void)COMP(ep)->drain(NULL, evs, 4, 0);   /* QUARANTINED → RETAIN (no release) */
    CHECK(g_on_final_ran == 0, "QUARANTINED Rx: op ref RETAINED → on_final NEVER runs");
    talloc_free_all();   /* reclaim the intentionally-leaked life WITHOUT release (LSan-clean) */
    CHECK(g_on_final_ran == 0, "on_final still never ran (retention proven)");
    kl_uefi_event_provider_reset();
}

static void t_dgram_life_quarantine_send(void) {
    T_CASE("dgram life: QUARANTINED Tx RETAINS the ref forever → on_final NEVER runs");
    reset_counters(); talloc_reset(); g_on_final_ran = 0;
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    KlSocketHandle fd = dgl_socket();
    int owner = 0;
    KlCompLife *life = kl_internal_comp_life_create(&g_ta, &owner, mock_on_final, NULL, (KlCompLifeDispatchFn)0);
    MockDgramXport dg; memset(&dg, 0, sizeof(dg));
    dg.fd = fd; dg.rx_life = life;
    g_udp_transmit_mode = TOK_HANG;
    KlSockAddr dest; mk_ipv4(&dest, 10, 0, 2, 3, 53);
    CHECK(mock_post_dgram_send(ep, &dg, "x", 1, &dest) == 0, "post_dgram_send (→ 2)");
    g_cancel_signals = 0;
    kl_uefi_udp_close(fd);   /* unconfirmed → quarantine (Tx) */
    int terr = 7;
    CHECK(COMP(ep)->retire_dgram(NULL, life, KL_DGRAM_OP_SEND, &terr) == KL_DGRAM_RETIRE_QUARANTINED,
          "7B-2 retire_dgram: unconfirmed Tx → QUARANTINED (the EFI override)");
    kl_internal_comp_life_mark_dead(life); kl_internal_comp_life_release(life);   /* owner drop → refcount 1 (op) */
    KlCompletionEvent evs[4];
    (void)COMP(ep)->drain(NULL, evs, 4, 0);
    CHECK(g_on_final_ran == 0, "QUARANTINED Tx: op ref RETAINED → on_final NEVER runs");
    talloc_free_all();
    CHECK(g_on_final_ran == 0, "on_final still never ran (retention proven)");
    kl_uefi_event_provider_reset();
}

/* Completion cancel seam: cancel_dgram requests the firmware Cancel on the posted op, is
 * idempotent, and RELEASES NOTHING itself: the op ref is released by the drain/close op_state
 * classifier (never by cancel), so exactly one release runs (no leak, no double-release). */
static void t_dgram_cancel_idempotent(void) {
    T_CASE("dgram 7B-2: cancel_dgram returns 0, idempotent, releases no ref itself (drain/close does)");
    reset_counters(); talloc_reset(); g_on_final_ran = 0;
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    KlSocketHandle fd = dgl_socket();
    int owner = 0;
    KlCompLife *life = kl_internal_comp_life_create(&g_ta, &owner, mock_on_final, NULL, (KlCompLifeDispatchFn)0);
    unsigned char rbuf[64];
    MockDgramXport dg; memset(&dg, 0, sizeof(dg));
    dg.fd = fd; dg.recv_buf = rbuf; dg.recv_buf_size = sizeof(rbuf); dg.rx_life = life;
    g_udp_receive_mode = TOK_HANG;   /* posted, never self-completes: cancel drives its retirement */
    CHECK(mock_post_dgram_recv(ep, &dg) == 0, "post_dgram_recv (→ 2)");
    g_cancel_signals = 1;            /* a confirmed cancel */
    CHECK(COMP(ep)->cancel_dgram(NULL, life, KL_DGRAM_OP_RECV) == 0, "cancel_dgram returns 0");
    CHECK(g_on_final_ran == 0, "cancel_dgram released NOTHING (owner + op refs intact)");
    CHECK(COMP(ep)->cancel_dgram(NULL, life, KL_DGRAM_OP_RECV) == 0, "cancel_dgram idempotent (2nd call)");
    CHECK(g_on_final_ran == 0, "still nothing released after the idempotent 2nd cancel");
    /* Retire the op the ordinary way; clean close then drain: STALE_RETIRED emits a terminal that
     * TRANSFERS the (single) op ref; the router releases it → on_final runs exactly once. */
    kl_uefi_udp_close(fd);
    kl_internal_comp_life_mark_dead(life); kl_internal_comp_life_release(life);   /* owner drop → refcount 1 (op) */
    KlCompletionEvent evs[4];
    int dn = COMP(ep)->drain(NULL, evs, 4, 0);
    CHECK(g_on_final_ran == 0, "drain TRANSFERS the ref to the event (7B-9), not released yet");
    int idx = -1; for (int i = 0; i < dn; i++) if (evs[i].kind == KL_COMP_DGRAM_RECV) idx = i;
    if (idx >= 0 && evs[idx].life && !evs[idx].retain_life) kl_internal_comp_life_release(evs[idx].life);
    CHECK(g_on_final_ran == 1, "router released the transferred ref → on_final RAN once (no leak/double-release)");
    kl_uefi_event_provider_reset(); talloc_free_all();
}

/* ── public KlDatagram close over EFI_UDP4 (§11) ──────────────────────────────────────────────────
 * The confirmed-detachment close coordinator needs a KL_COMP_DGRAM_RECV terminal for an EMPTY armed
 * recv (recv_inflight must reach 0 for EVERY outcome). Over EFI the terminal is produced by el_drain
 * AFTER backend_close bumps the child generation: STALE_RETIRED (clean cancel-drain) → DETACHED, or
 * QUARANTINED (unconfirmed drain) → a BORROWED terminal that retires the machine WITHOUT releasing the
 * abandoned life ref. These e2e cases drive the public API through kl_event_ctx_run (→ kl_internal_comp_run). */
static int                   g_dg_recv_count;
static int                   g_dg_close_fired;
static KlDatagramCloseResult g_dg_close_result;
static void dg_pub_on_recv(void *ud, const void *data, size_t len,
                           const KlSockAddr *peer, const KlSockAddr *local, unsigned flags) {
    (void)ud; (void)data; (void)len; (void)peer; (void)local; (void)flags; g_dg_recv_count++;
}
static void dg_pub_on_close(void *ud, KlDatagramCloseResult r) {
    (void)ud; g_dg_close_result = r; g_dg_close_fired++;
}

/* §11.1/4/5: empty armed recv + confirmed cancel → DETACHED, no delivery, exactly one terminal,
 * ALL storage reclaimed (on_final ran). */
static void t_dgram_public_close_detached(void) {
    T_CASE("dgram public 7B-9: empty armed recv + close → DETACHED (no delivery, storage reclaimed)");
    reset_counters(); talloc_reset();
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    KlEventCtx ev;
    CHECK(kl_event_ctx_init_ex(&ev, &g_ta, ep) == 0, "event ctx init (EFI completion)");
    ev.sockets = kl_uefi_socket_provider(&g_bs, (EFI_HANDLE)0x1);
    KlSocketHandle fd = dgl_socket();
    int base = g_talloc.n;   /* baseline BEFORE the datagram lifecycle (ctx/socket excluded) */
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig cfg; memset(&cfg, 0, sizeof(cfg));
    cfg.ctx = &ev; cfg.alloc = &g_ta; cfg.sockets = ev.sockets; cfg.fd = fd;
    cfg.send_slots = 2; cfg.send_slot_cap = 64; cfg.recv_cap = 64;
    CHECK(kl_datagram_init(&dg, &cfg) == 0, "kl_datagram_init over EFI_UDP4 (completion)");
    g_dg_recv_count = 0; g_dg_close_fired = 0; g_dg_close_result = KL_DGRAM_CLOSE_NONE;
    kl_datagram_on_close(&dg, dg_pub_on_close, NULL);
    g_udp_receive_mode = TOK_HANG;    /* armed, never self-completes: an EMPTY armed recv */
    CHECK(kl_datagram_recv_start(&dg, dg_pub_on_recv, NULL) == 0, "recv_start posts an empty armed recv");
    g_cancel_signals = 1;             /* cancel-drain CONFIRMS → clean close → STALE_RETIRED terminal */
    CHECK(kl_datagram_close_begin(&dg) == 0, "close_begin");
    for (int i = 0; i < 8 && kl_datagram_close_state(&dg) != KL_DGRAM_CLOSE_CLOSED; i++)
        kl_event_ctx_run(&ev, 8, 0);
    CHECK(kl_datagram_close_state(&dg) == KL_DGRAM_CLOSE_CLOSED, "close reached CLOSED");
    CHECK(kl_datagram_close_result(&dg) == KL_DGRAM_DETACHED, "empty armed recv confirmed-retired → DETACHED");
    CHECK(g_dg_close_fired == 1, "on_close fired exactly once");
    CHECK(g_dg_close_result == KL_DGRAM_DETACHED, "on_close carried DETACHED");
    CHECK(g_dg_recv_count == 0, "no datagram was ever delivered (empty recv → ok=0 terminal)");
    /* §11.5 no double terminal: extra pumps after CLOSED change nothing. */
    for (int i = 0; i < 3; i++) kl_event_ctx_run(&ev, 8, 0);
    CHECK(g_dg_close_fired == 1 && g_dg_recv_count == 0, "no second terminal / delivery after CLOSED");
    CHECK(kl_datagram_free(&dg) == 0, "free after CLOSED");
    CHECK(g_talloc.n == base, "DETACHED reclaimed ALL datagram storage (on_final ran): no leak");
    kl_event_ctx_free(&ev);
    kl_uefi_event_provider_reset(); talloc_free_all();
}

/* §11.2/3/4: empty armed recv + UNCONFIRMED cancel → QUARANTINED terminal; the borrowed life ref is
 * RETAINED (on_final never runs → storage pinned), no delivery. Leaks one udp slot + one life BY
 * DESIGN (reclaimed via the arena, LSan-clean). */
static void t_dgram_public_close_quarantine(void) {
    T_CASE("dgram public 7B-9: empty armed recv + unconfirmed cancel → QUARANTINED (ref retained, no delivery)");
    reset_counters(); talloc_reset();
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    KlEventCtx ev;
    CHECK(kl_event_ctx_init_ex(&ev, &g_ta, ep) == 0, "event ctx init (EFI completion)");
    ev.sockets = kl_uefi_socket_provider(&g_bs, (EFI_HANDLE)0x1);
    KlSocketHandle fd = dgl_socket();
    int base = g_talloc.n;
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig cfg; memset(&cfg, 0, sizeof(cfg));
    cfg.ctx = &ev; cfg.alloc = &g_ta; cfg.sockets = ev.sockets; cfg.fd = fd;
    cfg.send_slots = 2; cfg.send_slot_cap = 64; cfg.recv_cap = 64;
    CHECK(kl_datagram_init(&dg, &cfg) == 0, "kl_datagram_init over EFI_UDP4 (completion)");
    g_dg_recv_count = 0; g_dg_close_fired = 0; g_dg_close_result = KL_DGRAM_CLOSE_NONE;
    kl_datagram_on_close(&dg, dg_pub_on_close, NULL);
    g_udp_receive_mode = TOK_HANG;
    CHECK(kl_datagram_recv_start(&dg, dg_pub_on_recv, NULL) == 0, "recv_start posts an empty armed recv");
    g_cancel_signals = 0;             /* cancel-drain FAILS → quarantine → QUARANTINED terminal */
    CHECK(kl_datagram_close_begin(&dg) == 0, "close_begin");
    for (int i = 0; i < 8 && kl_datagram_close_state(&dg) != KL_DGRAM_CLOSE_CLOSED; i++)
        kl_event_ctx_run(&ev, 8, 0);
    CHECK(kl_datagram_close_state(&dg) == KL_DGRAM_CLOSE_CLOSED, "close reached CLOSED (wrapper-safe)");
    CHECK(kl_datagram_close_result(&dg) == KL_DGRAM_QUARANTINED, "unconfirmed retirement → QUARANTINED");
    CHECK(g_dg_close_fired == 1, "on_close fired exactly once");
    CHECK(g_dg_close_result == KL_DGRAM_QUARANTINED, "on_close carried QUARANTINED");
    CHECK(g_dg_recv_count == 0, "the QUARANTINE terminal delivered NOTHING to on_recv");
    for (int i = 0; i < 3; i++) kl_event_ctx_run(&ev, 8, 0);
    CHECK(g_dg_close_fired == 1 && g_dg_recv_count == 0, "no second terminal / delivery after CLOSED");
    CHECK(kl_datagram_free(&dg) == 0, "free after CLOSED");
    CHECK(g_talloc.n > base, "QUARANTINE RETAINED storage (on_final did NOT run): pinned by the abandoned ref");
    kl_event_ctx_free(&ev);
    talloc_free_all();   /* reclaim the intentionally-retained life+holder WITHOUT release (LSan-clean) */
    kl_uefi_event_provider_reset();
}

/* ── Option A synchronous owner-destruction (kl_internal_datagram_teardown) over EFI_UDP4 ───────────────────
 * The abandon path (docs/archive/designs/datagram_sync_teardown_design.md) reclaims the object SYNCHRONOUSLY without
 * running the confirmed-detachment terminal: it is SILENT (no on_close, §4a) and frees the object-owned
 * send storage regardless of an in-flight op (safe: EFI copies the send payload, §1/§2.5.1). The shared
 * life token (and its rx holder) is reclaimed iff no op is quarantined; an EFI-quarantined recv OR send
 * intentionally pins it (fail-closed). These mirror the confirmed-close cases above with teardown. */

static void t_dgram_public_abandon_detached(void) {
    T_CASE("dgram abandon (A): confirmed cancel → synchronous teardown reclaims ALL storage, SILENT");
    reset_counters(); talloc_reset();
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    KlEventCtx ev;
    CHECK(kl_event_ctx_init_ex(&ev, &g_ta, ep) == 0, "event ctx init (EFI completion)");
    ev.sockets = kl_uefi_socket_provider(&g_bs, (EFI_HANDLE)0x1);
    KlSocketHandle fd = dgl_socket();
    int base = g_talloc.n;
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig cfg; memset(&cfg, 0, sizeof(cfg));
    cfg.ctx = &ev; cfg.alloc = &g_ta; cfg.sockets = ev.sockets; cfg.fd = fd;
    cfg.send_slots = 2; cfg.send_slot_cap = 64; cfg.recv_cap = 64;
    CHECK(kl_datagram_init(&dg, &cfg) == 0, "kl_datagram_init over EFI_UDP4 (completion)");
    g_dg_close_fired = 0;
    kl_datagram_on_close(&dg, dg_pub_on_close, NULL);   /* a callback the abandon must NOT invoke */
    g_udp_receive_mode = TOK_HANG;
    CHECK(kl_datagram_recv_start(&dg, dg_pub_on_recv, NULL) == 0, "recv_start posts an empty armed recv");
    g_cancel_signals = 1;   /* cancel-drain CONFIRMS → clean retirement */
    CHECK(kl_internal_datagram_teardown(&dg, NULL, NULL) == 0, "synchronous teardown (no pump)");
    CHECK(g_dg_close_fired == 0, "SILENT: user on_close NOT fired during abandon (§4a)");
    /* The recv op's STALE_RETIRED terminal is produced by el_drain after backend_close; pump to reap it,
     * then the (already owner-released) token final-releases → rx holder freed. */
    for (int i = 0; i < 4; i++) kl_event_ctx_run(&ev, 8, 0);
    CHECK(g_dg_close_fired == 0, "still SILENT after draining the late terminal");
    CHECK(g_talloc.n == base, "confirmed retirement → ALL datagram storage reclaimed (no leak)");
    kl_event_ctx_free(&ev);
    kl_uefi_event_provider_reset(); talloc_free_all();
}

static void t_dgram_public_abandon_recv_quarantine(void) {
    T_CASE("dgram abandon (A): unconfirmed RECV cancel → teardown pins token+rx (fail-closed), SILENT");
    reset_counters(); talloc_reset();
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    KlEventCtx ev;
    CHECK(kl_event_ctx_init_ex(&ev, &g_ta, ep) == 0, "event ctx init (EFI completion)");
    ev.sockets = kl_uefi_socket_provider(&g_bs, (EFI_HANDLE)0x1);
    KlSocketHandle fd = dgl_socket();
    int base = g_talloc.n;
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig cfg; memset(&cfg, 0, sizeof(cfg));
    cfg.ctx = &ev; cfg.alloc = &g_ta; cfg.sockets = ev.sockets; cfg.fd = fd;
    cfg.send_slots = 2; cfg.send_slot_cap = 64; cfg.recv_cap = 64;
    CHECK(kl_datagram_init(&dg, &cfg) == 0, "kl_datagram_init over EFI_UDP4 (completion)");
    g_dg_close_fired = 0;
    kl_datagram_on_close(&dg, dg_pub_on_close, NULL);
    g_udp_receive_mode = TOK_HANG;
    CHECK(kl_datagram_recv_start(&dg, dg_pub_on_recv, NULL) == 0, "recv_start posts an empty armed recv");
    g_cancel_signals = 0;   /* cancel-drain FAILS → QUARANTINE (recv op retains its life ref) */
    CHECK(kl_internal_datagram_teardown(&dg, NULL, NULL) == 0, "synchronous teardown");
    CHECK(g_dg_close_fired == 0, "SILENT: no on_close (§4a)");
    for (int i = 0; i < 4; i++) kl_event_ctx_run(&ev, 8, 0);
    CHECK(g_dg_close_fired == 0, "still SILENT");
    CHECK(g_talloc.n > base, "RECV quarantine → token+rx holder PINNED (fail-closed), send slots freed");
    kl_event_ctx_free(&ev);
    talloc_free_all();   /* reclaim the intentionally-pinned life+holder (LSan-clean) */
    kl_uefi_event_provider_reset();
}

static void t_dgram_public_abandon_send_quarantine(void) {
    T_CASE("dgram abandon (A): unconfirmed SEND cancel → teardown pins token+rx (fail-closed), SILENT");
    reset_counters(); talloc_reset();
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    KlEventCtx ev;
    CHECK(kl_event_ctx_init_ex(&ev, &g_ta, ep) == 0, "event ctx init (EFI completion)");
    ev.sockets = kl_uefi_socket_provider(&g_bs, (EFI_HANDLE)0x1);
    KlSocketHandle fd = dgl_socket();
    int base = g_talloc.n;
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig cfg; memset(&cfg, 0, sizeof(cfg));
    cfg.ctx = &ev; cfg.alloc = &g_ta; cfg.sockets = ev.sockets; cfg.fd = fd;
    cfg.send_slots = 2; cfg.send_slot_cap = 64; cfg.recv_cap = 64;
    CHECK(kl_datagram_init(&dg, &cfg) == 0, "kl_datagram_init over EFI_UDP4 (completion)");
    g_dg_close_fired = 0;
    kl_datagram_on_close(&dg, dg_pub_on_close, NULL);
    g_udp_transmit_mode = TOK_HANG;   /* the Transmit token is ACCEPTED but never self-completes */
    KlSockAddr dest; mk_ipv4(&dest, 10, 0, 2, 3, 53);
    KlDatagramMessage m = { .data = "q", .len = 1, .peer = &dest, .local = NULL, .tos = -1, .flags = 0 };
    CHECK((int)kl_datagram_send(&dg, &m) == (int)KL_DATAGRAM_ACCEPTED, "send accepted (in-flight, hangs)");
    g_cancel_signals = 0;   /* the SEND cancel-drain FAILS → SEND op QUARANTINED (retains its life ref) */
    CHECK(kl_internal_datagram_teardown(&dg, NULL, NULL) == 0, "synchronous teardown with an in-flight, un-cancellable send");
    CHECK(g_dg_close_fired == 0, "SILENT: no on_close (§4a)");
    for (int i = 0; i < 4; i++) kl_event_ctx_run(&ev, 8, 0);
    CHECK(g_dg_close_fired == 0, "still SILENT");
    /* The object-owned send ring/slots were freed by send_abandon (EFI copied the payload); the shared
     * token is pinned by the QUARANTINED SEND op, so the rx holder is intentionally retained. */
    CHECK(g_talloc.n > base, "SEND quarantine → token+rx holder PINNED by the quarantined Tx op (fail-closed)");
    kl_event_ctx_free(&ev);
    talloc_free_all();
    kl_uefi_event_provider_reset();
}

/* §11.5a: the NO-DISPATCH-HANDLER router site. Drive a QUARANTINE terminal (retain_life=1) whose token
 * has dispatch == NULL straight through kl_internal_comp_run (via kl_event_ctx_run): the router's no-handler
 * FALLBACK must NOT release the borrowed ref (proving completion_core.c honours retain_life, not only
 * the owner handlers). A retain_life=0 no-handler event still releases: proven by the STALE_RETIRED
 * case above. Leaks one udp slot + one life BY DESIGN. */
static void t_dgram_router_retain_life_no_handler(void) {
    T_CASE("dgram 7B-9: router (no-dispatch-handler) honours retain_life, borrowed quarantine ref NOT released");
    reset_counters(); talloc_reset(); g_on_final_ran = 0;
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    KlEventCtx ev;
    CHECK(kl_event_ctx_init_ex(&ev, &g_ta, ep) == 0, "event ctx init (EFI completion)");
    ev.sockets = kl_uefi_socket_provider(&g_bs, (EFI_HANDLE)0x1);
    KlSocketHandle fd = dgl_socket();
    int owner = 0;
    /* NO dispatch handler → kl_internal_comp_run routes the terminal via its no-handler fallback, not an owner. */
    KlCompLife *life = kl_internal_comp_life_create(&g_ta, &owner, mock_on_final, NULL, (KlCompLifeDispatchFn)0);
    unsigned char rbuf[64];
    MockDgramXport dg; memset(&dg, 0, sizeof(dg));
    dg.fd = fd; dg.recv_buf = rbuf; dg.recv_buf_size = sizeof(rbuf); dg.rx_life = life;
    g_udp_receive_mode = TOK_HANG;
    CHECK(mock_post_dgram_recv(ep, &dg) == 0, "post_dgram_recv (→ 2)");
    g_cancel_signals = 0;                                        /* unconfirmed → quarantine */
    kl_uefi_udp_close(fd);
    kl_internal_comp_life_mark_dead(life); kl_internal_comp_life_release(life);   /* owner drop → refcount 1 (op) */
    kl_event_ctx_run(&ev, 4, 0);   /* el_drain emits retain_life=1 (dispatch==NULL) → router fallback */
    CHECK(g_on_final_ran == 0, "router honoured retain_life=1: borrowed ref NOT released (on_final never ran)");
    kl_event_ctx_free(&ev);
    talloc_free_all();   /* reclaim the intentionally-retained life (LSan-clean) */
    kl_uefi_event_provider_reset();
}

/* Abortive close with an IN-FLIGHT SEND. The send machine gates backend_close
 * (close_send_drained), and after el_cancel_dgram's synchronous Cancel poll_send reports PENDING forever
 * -- so el_drain MUST surface the send terminal from the RECORDED cancel result, else the send machine
 * never retires and the abortive close never reaches backend_close (deadlock). Confirmed cancel → the
 * send retires (RETIRED) + a clean close → DETACHED; unconfirmed cancel → a borrowed send terminal (ref
 * retained) + the slot quarantines → QUARANTINED. */
static void t_dgram_public_abortive_send_detached(void) {
    T_CASE("dgram public 7B-9: abortive close with in-flight send + confirmed cancel → DETACHED");
    reset_counters(); talloc_reset();
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    KlEventCtx ev;
    CHECK(kl_event_ctx_init_ex(&ev, &g_ta, ep) == 0, "event ctx init (EFI completion)");
    ev.sockets = kl_uefi_socket_provider(&g_bs, (EFI_HANDLE)0x1);
    KlSocketHandle fd = dgl_socket();
    int base = g_talloc.n;
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig cfg; memset(&cfg, 0, sizeof(cfg));
    cfg.ctx = &ev; cfg.alloc = &g_ta; cfg.sockets = ev.sockets; cfg.fd = fd;
    cfg.send_slots = 2; cfg.send_slot_cap = 64; cfg.recv_cap = 64;
    CHECK(kl_datagram_init(&dg, &cfg) == 0, "kl_datagram_init over EFI_UDP4 (completion)");
    g_dg_recv_count = 0; g_dg_close_fired = 0; g_dg_close_result = KL_DGRAM_CLOSE_NONE;
    kl_datagram_on_close(&dg, dg_pub_on_close, NULL);
    g_udp_transmit_mode = TOK_HANG;   /* the send posts but never self-completes: stays IN-FLIGHT */
    KlSockAddr dest; mk_ipv4(&dest, 10, 0, 2, 3, 53);
    KlDatagramMessage m; memset(&m, 0, sizeof(m)); m.data = "hi"; m.len = 2; m.peer = &dest; m.tos = -1;
    CHECK(kl_datagram_send(&dg, &m) == KL_DATAGRAM_ACCEPTED, "send accepted (posted, in-flight)");
    CHECK(kl_datagram_send_inflight(&dg) == 1, "one send in flight");
    g_cancel_signals = 1;   /* cancel_send drain CONFIRMS → RETIRED */
    CHECK(kl_datagram_close_cancel(&dg) == 0, "abortive close_cancel");
    for (int i = 0; i < 8 && kl_datagram_close_state(&dg) != KL_DGRAM_CLOSE_CLOSED; i++)
        kl_event_ctx_run(&ev, 8, 0);
    CHECK(kl_datagram_close_state(&dg) == KL_DGRAM_CLOSE_CLOSED, "close reached CLOSED (not deadlocked)");
    CHECK(kl_datagram_close_result(&dg) == KL_DGRAM_DETACHED, "confirmed send cancel → DETACHED");
    CHECK(g_dg_close_fired == 1 && g_dg_close_result == KL_DGRAM_DETACHED, "on_close fired once with DETACHED");
    CHECK(kl_datagram_send_inflight(&dg) == 0, "the in-flight send retired (send_inflight → 0)");
    CHECK(kl_datagram_free(&dg) == 0, "free after CLOSED");
    CHECK(g_talloc.n == base, "DETACHED reclaimed ALL storage (on_final ran): no leak");
    kl_event_ctx_free(&ev);
    kl_uefi_event_provider_reset(); talloc_free_all();
}

static void t_dgram_public_abortive_send_quarantine(void) {
    T_CASE("dgram public 7B-9: abortive close with in-flight send + unconfirmed cancel → QUARANTINED");
    reset_counters(); talloc_reset();
    kl_uefi_event_provider_reset();
    const KlEventProvider *ep = kl_uefi_event_provider(&g_bs, (EFI_HANDLE)0x1);
    KlEventCtx ev;
    CHECK(kl_event_ctx_init_ex(&ev, &g_ta, ep) == 0, "event ctx init (EFI completion)");
    ev.sockets = kl_uefi_socket_provider(&g_bs, (EFI_HANDLE)0x1);
    KlSocketHandle fd = dgl_socket();
    int base = g_talloc.n;
    KlDatagram dg; memset(&dg, 0, sizeof(dg));
    KlDatagramConfig cfg; memset(&cfg, 0, sizeof(cfg));
    cfg.ctx = &ev; cfg.alloc = &g_ta; cfg.sockets = ev.sockets; cfg.fd = fd;
    cfg.send_slots = 2; cfg.send_slot_cap = 64; cfg.recv_cap = 64;
    CHECK(kl_datagram_init(&dg, &cfg) == 0, "kl_datagram_init over EFI_UDP4 (completion)");
    g_dg_recv_count = 0; g_dg_close_fired = 0; g_dg_close_result = KL_DGRAM_CLOSE_NONE;
    kl_datagram_on_close(&dg, dg_pub_on_close, NULL);
    g_udp_transmit_mode = TOK_HANG;
    KlSockAddr dest; mk_ipv4(&dest, 10, 0, 2, 3, 53);
    KlDatagramMessage m; memset(&m, 0, sizeof(m)); m.data = "hi"; m.len = 2; m.peer = &dest; m.tos = -1;
    CHECK(kl_datagram_send(&dg, &m) == KL_DATAGRAM_ACCEPTED, "send accepted (posted, in-flight)");
    CHECK(kl_datagram_send_inflight(&dg) == 1, "one send in flight");
    g_cancel_signals = 0;   /* cancel_send drain FAILS → QUARANTINED; backend_close then quarantines slot */
    CHECK(kl_datagram_close_cancel(&dg) == 0, "abortive close_cancel");
    for (int i = 0; i < 8 && kl_datagram_close_state(&dg) != KL_DGRAM_CLOSE_CLOSED; i++)
        kl_event_ctx_run(&ev, 8, 0);
    CHECK(kl_datagram_close_state(&dg) == KL_DGRAM_CLOSE_CLOSED, "close reached CLOSED (wrapper-safe, not deadlocked)");
    CHECK(kl_datagram_close_result(&dg) == KL_DGRAM_QUARANTINED, "unconfirmed send cancel → QUARANTINED");
    CHECK(g_dg_close_fired == 1 && g_dg_close_result == KL_DGRAM_QUARANTINED, "on_close fired once with QUARANTINED");
    CHECK(kl_datagram_send_inflight(&dg) == 0, "the send MACHINE retired (send_inflight → 0) despite the retained ref");
    CHECK(kl_datagram_free(&dg) == 0, "free after CLOSED");
    CHECK(g_talloc.n > base, "QUARANTINE RETAINED storage (on_final did NOT run): pinned by the abandoned send ref");
    kl_event_ctx_free(&ev);
    talloc_free_all();   /* reclaim the intentionally-retained life+holder (LSan-clean) */
    kl_uefi_event_provider_reset();
}

/* poll_recv no-copy mode: a LIVE signalled receive polled with copy_into==NULL recycles the
 * firmware RxData without copying (a drain-without-deliver). (This is NOT the stale path: the
 * op is live; stale is exercised by t_udp_stale_generation_drop below.) */
static void t_udp_poll_recv_null_copy(void) {
    T_CASE("udp: poll_recv NULL-copy mode recycles a live signalled token without copying");
    reset_counters(); fresh_udp();
    KlSocketHandle fd = kl_uefi_udp_socket(AF_INET_, SOCK_DGRAM_, 0);
    const KlDatagramOps *ops = kl_uefi_udp_dgram_ops(); KlDatagramSocketConfig cfg; memset(&cfg, 0, sizeof(cfg));
    (void)ops->configure(NULL, fd, AF_INET_, &cfg);
    unsigned long long gen = kl_uefi_udp_generation_h(fd);
    memcpy(g_udp_resp, "data", 4); g_udp_resp_len = 4; g_udp_receive_mode = TOK_COMPLETE_OK;
    CHECK(kl_uefi_udp_post_recv(fd) == 0, "post_recv");
    int trunc = 9; size_t nb = 7; int ok = 1;
    int rc = kl_uefi_udp_poll_recv(fd, gen, NULL, 0, NULL, NULL, &trunc, &nb, &ok);
    CHECK(rc == KL_UEFI_UDP_OP_DELIVERED, "poll_recv reports DELIVERED (live op)");
    CHECK(ok == 0 && nb == 0, "no delivery (copy_into==NULL)");
    CHECK(g_recycle_signals == 1, "firmware RxData still recycled (no leak)");
    kl_uefi_udp_close(fd);
}

/* REAL stale-generation drop: post a receive, close the slot (reaping the
 * token), then REUSE the same slot with a NEW socket (same handle value, new generation) that posts
 * its OWN receive. Polling the OLD op {fd, old-gen} must be a terminal-DROP that does NOT touch/
 * consume the reused slot's token: proving the completion op is selected by captured generation
 * over stable storage, never by udp_of(fd). The new op then delivers its own datagram correctly. */
static void t_udp_stale_generation_drop(void) {
    T_CASE("udp: stale-generation poll drops without touching the reused slot's token");
    reset_counters(); fresh_udp();
    KlSocketHandle fd = kl_uefi_udp_socket(AF_INET_, SOCK_DGRAM_, 0);
    const KlDatagramOps *ops = kl_uefi_udp_dgram_ops(); KlDatagramSocketConfig cfg; memset(&cfg, 0, sizeof(cfg));
    (void)ops->configure(NULL, fd, AF_INET_, &cfg);
    unsigned long long oldgen = kl_uefi_udp_generation_h(fd);
    memcpy(g_udp_resp, "old", 3); g_udp_resp_len = 3; g_udp_receive_mode = TOK_COMPLETE_OK;
    CHECK(kl_uefi_udp_post_recv(fd) == 0, "post_recv on the original op");
    kl_uefi_udp_close(fd);   /* reaps + recycles the original token (Cancel+drain) before reuse */
    CHECK(g_recycle_signals == 1, "close reaped+recycled the original signalled token");

    KlSocketHandle fd2 = kl_uefi_udp_socket(AF_INET_, SOCK_DGRAM_, 0);
    CHECK(fd2 == fd, "the slot was REUSED (same handle value)");
    unsigned long long newgen = kl_uefi_udp_generation_h(fd2);
    CHECK(newgen != oldgen, "the reused slot has a DIFFERENT generation");
    (void)ops->configure(NULL, fd2, AF_INET_, &cfg);
    memcpy(g_udp_resp, "new", 3); g_udp_resp_len = 3;
    CHECK(kl_uefi_udp_post_recv(fd2) == 0, "post_recv on the reused slot (new op)");

    int recyc_before = g_recycle_signals;
    unsigned char buf[16]; KlSockAddr s, l; int tr = 0; size_t nb = 9; int ok = 1;
    int rc = kl_uefi_udp_poll_recv(fd, oldgen, buf, sizeof(buf), &s, &l, &tr, &nb, &ok);
    CHECK(rc == KL_UEFI_UDP_OP_STALE_RETIRED, "stale (cleanly-retired) poll → STALE_RETIRED (release life)");
    CHECK(ok == 0 && nb == 0, "no delivery on the stale op");
    CHECK(g_recycle_signals == recyc_before, "did NOT touch/recycle the reused slot's token");
    CHECK(kl_uefi_udp_op_state(fd, oldgen) == KL_UEFI_UDP_OP_STALE_RETIRED, "op_state == STALE_RETIRED");
    CHECK(kl_uefi_udp_recv_posted(fd2, newgen), "the NEW op is still outstanding (untouched)");

    ok = 0; nb = 0;
    rc = kl_uefi_udp_poll_recv(fd2, newgen, buf, sizeof(buf), &s, &l, &tr, &nb, &ok);
    CHECK(rc == KL_UEFI_UDP_OP_DELIVERED && ok == 1 && nb == 3 && memcmp(buf, "new", 3) == 0,
          "new op delivers its own datagram");
    kl_uefi_udp_close(fd2);
}

/* Handle discrimination: a TCP handle is not a UDP slot and vice-versa; a cross-provider
 * close is a no-op (never tears down the other transport's child). */
static void t_udp_cross_transport_reject(void) {
    T_CASE("udp: cross-transport handle rejection (two independent tagged pools)");
    reset_counters();
    const KlSocketProvider *tcp = fresh_provider();
    fresh_udp();
    KlSocketHandle tcpfd = tcp->ops->socket(tcp->context, AF_INET_, SOCK_STREAM_, 0);
    KlSocketHandle udpfd = kl_uefi_udp_socket(AF_INET_, SOCK_DGRAM_, 0);
    CHECK(kl_handle_valid(tcpfd) && kl_handle_valid(udpfd), "both sockets created");
    CHECK(!kl_efi_is_udp_handle(tcpfd), "TCP handle is NOT UDP-tagged");
    CHECK(kl_efi_is_udp_handle(udpfd), "UDP handle IS UDP-tagged");
    CHECK(kl_uefi_udp_generation_h(tcpfd) == 0, "udp_generation of a TCP handle = 0 (rejected)");
    CHECK(!kl_uefi_udp_valid_h(tcpfd, 1), "udp_valid_h rejects a TCP handle");
    CHECK(kl_uefi_conn_generation_h(udpfd) == 0, "tcp_generation of a UDP handle = 0 (rejected)");
    CHECK(!kl_uefi_conn_valid_h(udpfd, 1), "tcp conn_valid_h rejects a UDP handle");
    int destroy_before = g_destroy_child_calls;
    kl_uefi_udp_close(tcpfd);   /* udp close of a TCP handle → no-op */
    CHECK(g_destroy_child_calls == destroy_before, "udp close of a TCP handle tears down nothing");
    tcp->ops->close(tcp->context, tcpfd);
    kl_uefi_udp_close(udpfd);
}

/* Unified provider: ONE KlSocketProvider serves SOCK_STREAM (EFI_TCP4) AND SOCK_DGRAM
 * (EFI_UDP4). socket() routes by type; the datagram data-plane is on .dgram; close routes by tag. */
static void t_udp_unified_provider(void) {
    T_CASE("udp: unified provider routes SOCK_DGRAM → EFI_UDP4 (.dgram + tag-routed close)");
    reset_counters();
    const KlSocketProvider *p = fresh_provider();   /* now also inits the datagram side */
    CHECK(p != NULL, "provider created");
    CHECK((p->capabilities & KL_SOCK_CAP_DATAGRAM) != 0, "provider advertises KL_SOCK_CAP_DATAGRAM");
    CHECK(p->dgram != NULL && p->dgram->configure != NULL, "provider exposes the .dgram data-plane");

    KlSocketHandle ufd = p->ops->socket(p->context, AF_INET_, SOCK_DGRAM_, 0);
    KlSocketHandle tfd = p->ops->socket(p->context, AF_INET_, SOCK_STREAM_, 0);
    CHECK(kl_handle_valid(ufd) && kl_efi_is_udp_handle(ufd), "SOCK_DGRAM → a UDP-tagged handle");
    CHECK(kl_handle_valid(tfd) && !kl_efi_is_udp_handle(tfd), "SOCK_STREAM → a stream handle (untagged)");

    /* A datagram round-trips through the unified provider's .dgram + completion primitives. */
    KlDatagramSocketConfig cfg; memset(&cfg, 0, sizeof(cfg));
    (void)p->dgram->configure(p->context, ufd, AF_INET_, &cfg);
    unsigned long long gen = kl_uefi_udp_generation_h(ufd);
    memcpy(g_udp_resp, "ok", 2); g_udp_resp_len = 2; g_udp_receive_mode = TOK_COMPLETE_OK;
    CHECK(kl_uefi_udp_post_recv(ufd) == 0, "post_recv on the unified-provider datagram socket");
    unsigned char buf[8]; KlSockAddr s, l; int tr = 0; size_t nb = 0; int ok = 0;
    CHECK(kl_uefi_udp_poll_recv(ufd, gen, buf, sizeof(buf), &s, &l, &tr, &nb, &ok) == KL_UEFI_UDP_OP_DELIVERED
          && nb == 2, "datagram delivered via the unified provider");

    /* Provider close on the UDP handle routes to the datagram teardown (DestroyChild). */
    int destroy_before = g_destroy_child_calls;
    CHECK(p->ops->close(p->context, ufd) == 0, "provider close on a UDP handle");
    CHECK(g_destroy_child_calls == destroy_before + 1, "datagram close tore down the EFI_UDP4 child");
    p->ops->close(p->context, tfd);
}

/* Configuration: an explicit bind_addr is configured EXACTLY ONCE (configure() defers, bind()
 * does the single Configure): no EFI_ALREADY_STARTED double-Configure. */
static void t_udp_bind_single_configure(void) {
    T_CASE("udp: explicit bind Configures exactly once (deferred from configure)");
    reset_counters(); fresh_udp();
    KlSocketHandle fd = kl_uefi_udp_socket(AF_INET_, SOCK_DGRAM_, 0);
    const KlDatagramOps *ops = kl_uefi_udp_dgram_ops();
    KlDatagramSocketConfig cfg; memset(&cfg, 0, sizeof(cfg)); cfg.bind_addr = "10.0.2.15"; cfg.bind_port = 5300;
    (void)ops->configure(NULL, fd, AF_INET_, &cfg);
    CHECK(g_udp_configure_calls == 0, "configure() DEFERS the bind_addr case (no Configure yet)");
    KlSockAddr b; mk_ipv4(&b, 10, 0, 2, 15, 5300);
    CHECK(kl_uefi_udp_bind(fd, &b) == 0, "bind configures the station");
    CHECK(g_udp_configure_calls == 1, "exactly ONE Configure for a bound socket (no double)");
    KlSockAddr la;
    CHECK(kl_uefi_udp_get_local_addr(fd, &la) == 0 && addr_is(&la, 10, 15, 49152),
          "get_local_addr yields the station via GetModeData");
    kl_uefi_udp_close(fd);
}

/* Configuration failure: a failing EFI_UDP4.Configure fail-closes the slot (full teardown) so
 * every subsequent op fails: no "init succeeds with an unusable socket". */
static void t_udp_configure_failclose(void) {
    T_CASE("udp: Configure failure fail-closes the slot (next op fails)");
    reset_counters(); fresh_udp();
    KlSocketHandle fd = kl_uefi_udp_socket(AF_INET_, SOCK_DGRAM_, 0);
    const KlDatagramOps *ops = kl_uefi_udp_dgram_ops();
    g_udp_configure_status = EFI_INVALID_PARAMETER;   /* force Configure to fail */
    KlDatagramSocketConfig cfg; memset(&cfg, 0, sizeof(cfg));     /* unbound → configures here */
    (void)ops->configure(NULL, fd, AF_INET_, &cfg);
    CHECK(g_destroy_child_calls >= 1, "fail-close tore down the child (DestroyChild)");
    CHECK(kl_uefi_udp_post_recv(fd) == -1, "a subsequent op fails on the fail-closed slot");
    CHECK(kl_uefi_udp_provider_live_count() == 0, "slot not live after fail-close");
}

/* dgram->send provide-or-reject: an explicit per-datagram TOS is rejected (send nothing); a
 * valid source pin lands in the session BEFORE submit; an invalid source is rejected. */
static void t_udp_send_tos_and_srcpin(void) {
    T_CASE("udp: dgram->send TOS-reject + source-pin (valid lands pre-submit, invalid rejected)");
    reset_counters(); fresh_udp();
    KlSocketHandle fd = kl_uefi_udp_socket(AF_INET_, SOCK_DGRAM_, 0);
    const KlDatagramOps *ops = kl_uefi_udp_dgram_ops(); KlDatagramSocketConfig cfg; memset(&cfg, 0, sizeof(cfg));
    (void)ops->configure(NULL, fd, AF_INET_, &cfg);
    g_udp_transmit_mode = TOK_COMPLETE_OK;
    KlSockAddr dest; mk_ipv4(&dest, 10, 0, 2, 3, 53);
    CHECK(ops->send(NULL, fd, "x", 1, &dest, NULL, 0) < 0, "explicit per-datagram TOS rejected");
    CHECK(g_udp_tx_calls == 0, "no Transmit on TOS reject (send nothing)");
    KlSockAddr src; mk_ipv4(&src, 10, 0, 2, 99, 1234);
    CHECK(ops->send(NULL, fd, "x", 1, &dest, &src, -1) == 1, "source-pinned send accepted");
    CHECK(g_udp_tx_calls == 1 && g_udp_tx_src[0] == 10 && g_udp_tx_src[3] == 99 && g_udp_tx_sport == 1234,
          "SourceAddress landed in the session BEFORE submit (no post-submit mutation)");
    KlSockAddr bad; memset(&bad, 0, sizeof(bad));   /* UNSPEC family: not IPv4 */
    CHECK(ops->send(NULL, fd, "x", 1, &dest, &bad, -1) < 0, "invalid (non-IPv4) source rejected");
    CHECK(g_udp_tx_calls == 1, "no additional Transmit on invalid-source reject");
    kl_uefi_udp_close(fd);
}

/* Post-EBS fail-closed: after ExitBootServices, every datagram op refuses + touches no firmware. */
static void t_udp_after_ebs_refuses(void) {
    T_CASE("udp: post-ExitBootServices ops are fail-closed (no firmware calls)");
    reset_counters(); fresh_udp();
    KlSocketHandle fd = kl_uefi_udp_socket(AF_INET_, SOCK_DGRAM_, 0);
    const KlDatagramOps *ops = kl_uefi_udp_dgram_ops(); KlDatagramSocketConfig cfg; memset(&cfg, 0, sizeof(cfg));
    (void)ops->configure(NULL, fd, AF_INET_, &cfg);
    g_after_ebs = 1;
    int fw_before = g_firmware_calls;
    CHECK(kl_uefi_udp_socket(AF_INET_, SOCK_DGRAM_, 0) == KL_INVALID_SOCKET, "socket refused post-EBS");
    CHECK(kl_uefi_udp_post_recv(fd) == -1, "post_recv refused post-EBS");
    CHECK(g_firmware_calls == fw_before, "no firmware call after EBS");
    g_after_ebs = 0;
    kl_uefi_udp_close(fd);
}

/* kl_uefi_allocator over pool memory that is 8-aligned and 8 mod 16, as EDK2 hands it out: every
 * block meets KL_ALLOC_ALIGNMENT (8 in a UEFI build), a resize keeps it and the contents, and a
 * failed positive-size realloc leaves the original block intact. */
static void t_uefi_allocator_alignment(void) {
    T_CASE("uefi allocator: KL_ALLOC_ALIGNMENT over 8-mod-16 pool memory");
    KlAllocator a = kl_uefi_allocator(&g_bs);
    int misaligned = 0, mod16 = 0;
    for (size_t n = 1; n <= 4096; n = n * 2 + 1) {
        unsigned char *p = kl_malloc(&a, n);
        if (!p) { misaligned++; continue; }
        if ((uintptr_t)p % KL_ALLOC_ALIGNMENT) misaligned++;
        if ((uintptr_t)p % 16 == 8) mod16++;
        memset(p, 0x5a, n);
        unsigned char *q = kl_realloc(&a, p, n, n * 3);
        if (!q || (uintptr_t)q % KL_ALLOC_ALIGNMENT || q[n - 1] != 0x5a) misaligned++;
        unsigned char *r = q ? kl_realloc(&a, q, n * 3, n) : NULL;
        if (!r || (uintptr_t)r % KL_ALLOC_ALIGNMENT || r[0] != 0x5a) misaligned++;
        kl_free(&a, r ? r : q, r ? n : n * 3);
    }
    CHECK(misaligned == 0, "every malloc/realloc result is KL_ALLOC_ALIGNMENT-aligned, contents kept");
    CHECK(mod16 > 0, "the mock pool really hands out 8-mod-16 blocks");
    unsigned char *o = kl_malloc(&a, 64);
    CHECK(o != NULL, "allocate 64");
    if (o) {
        memset(o, 0xa5, 64);
        g_pool_fail_next = 1;
        void *f = kl_realloc(&a, o, 64, 128);
        int kept = 1;
        for (int i = 0; i < 64; i++) if (o[i] != 0xa5) kept = 0;
        CHECK(f == NULL && kept, "failed realloc returns NULL and leaves the original intact");
        kl_free(&a, o, 64);
    }
}

/* kl_uefi_allocator against the shared KlAllocator contract checker (tests/allocator_contract.h):
 * every byte of min(old_size, new_size) kept on growth and shrink, realloc(NULL, 0, n) as a new
 * block, a block resized and released through a by-value copy of the descriptor, and an injected
 * AllocatePool failure leaving the original whole and still releasable with old_size. Two
 * descriptors from separate kl_uefi_allocator calls (same ops, same boot services) are the same
 * allocator too. */
static void uefi_inject_pool_failure(void *arg, int armed) { (void)arg; g_pool_fail_next = armed ? 1 : 0; }
static void t_uefi_allocator_contract(void) {
    T_CASE("uefi allocator: the KlAllocator realloc contract (shared checker)");
    KlAllocator a = kl_uefi_allocator(&g_bs);
    KlAllocContractRun run;
    memset(&run, 0, sizeof run);
    run.a = &a;
    run.inject_failure = uefi_inject_pool_failure;
    int fails = kl_alloc_contract_check(&run);
    if (fails) printf("  first failure: %s\n", run.first);
    CHECK(fails == 0 && run.checks > 1000, "every contract check holds over 8-mod-16 pool memory");
    KlAllocator b = kl_uefi_allocator(&g_bs);
    unsigned char *p = kl_malloc(&a, 100);
    if (p) memset(p, 0x6b, 100);
    unsigned char *q = p ? kl_realloc(&b, p, 100, 300) : NULL;
    if (p && !q) kl_free(&a, p, 100);
    int kept = q != NULL;
    for (int i = 0; q && i < 100; i++) if (q[i] != 0x6b) kept = 0;
    CHECK(kept, "a block from one kl_uefi_allocator descriptor resizes through another, contents kept");
    if (q) kl_free(&a, q, 300);
    CHECK(g_pool_fail_next == 0, "no injected pool failure left armed");
}

int main(void) {
    printf("=== mock-EFI failure-path harness (F7b) ===\n");
    mock_init();
    t_uefi_allocator_alignment();
    t_uefi_allocator_contract();
    t_talloc_failed_realloc_keeps_block();

    /* EFI_UDP4 datagram provider: before the pool-leaking quarantine cases below. */
    t_udp_recv_normal();
    t_udp_recv_truncate();
    t_udp_send_normal();
    t_udp_cancel_confirmed();
    t_udp_poll_recv_null_copy();
    t_udp_stale_generation_drop();
    t_udp_cross_transport_reject();
    t_udp_unified_provider();
    t_udp_bind_single_configure();
    t_udp_configure_failclose();
    t_udp_send_tos_and_srcpin();
    t_udp_after_ebs_refuses();
    t_dgram_life_delivered_recv();    /* event_efi wiring: clean (no slot leak) */
    t_dgram_two_concurrent_sends();
    t_udp_e2e_unsupported_send_not_queued();
    t_udp_e2e_failed_send_releases_queue();
    t_udp_e2e_op_pool_full_drops_one_send();
    t_dgram_deferred_post_failure_releases();
    t_dgram_send_unreachable_is_dropped();
    t_udp_e2e_unreachable_send_keeps_sending();
    t_dgram_send_fifo_hole_reuse();
    t_dgram_life_stale_release_recv();
    t_dgram_teardown_clean_release();
    t_dgram_cancel_idempotent();      /* cancel_dgram: clean (retires via close+drain) */
    t_dgram_public_close_detached();  /* public KlDatagram: clean (DETACHED, no slot leak) */
    t_dgram_public_abortive_send_detached();  /* abortive close, in-flight send, confirmed → DETACHED */
    t_dgram_public_abandon_detached();  /* synchronous teardown: clean (all reclaimed, SILENT) */
    t_udp_quarantine_unconfirmed();   /* leaks one udp slot by design: runs last of the udp set */
    t_udp_quarantine_tx();            /* leaks one udp slot by design */
    t_udp_sync_send_quarantine();     /* leaks one udp slot by design */
    t_dgram_life_quarantine_recv();   /* leaks one udp slot + retains a life by design */
    t_dgram_life_quarantine_send();   /* leaks one udp slot + retains a life by design */
    t_dgram_public_close_quarantine();       /* public KlDatagram: QUARANTINED (leaks by design) */
    t_dgram_public_abortive_send_quarantine(); /* abortive close, in-flight send, unconfirmed → QUARANTINED (leaks) */
    t_dgram_public_abandon_recv_quarantine();  /* teardown: RECV quarantine pins token+rx (leaks by design) */
    t_dgram_public_abandon_send_quarantine();  /* teardown: SEND quarantine pins token+rx (leaks by design) */
    t_dgram_router_retain_life_no_handler(); /* router no-handler retain_life (leaks by design) */

    t_connect_timeout_close();
    t_transmit_timeout();
    t_receive_pending_close();
    t_close_token_timeout();
    t_after_ebs_refuses();
    t_entropy_fail_closed();           /* links entropy_uefi.c (mbedTLS-free) */
    t_civil_time();                    /* cert validity-time conversion + fail-closed */
    t_wallclock_decode();              /* EFI_TIME decode + unspecified-TZ policy */
    t_platform_ready_gate();           /* frozen-monotonic-timer gate on the snapshot */
    t_clock_snapshot();                /* TLS-platform-lifetime snapshot clock gate */
    t_stale_guard_no_uaf();
    t_connect_posted_on_deleted_watcher(1);
    t_connect_posted_on_deleted_watcher(0);
    t_cancel_fails_quarantine();
    t_io_status_after_failure_on_a_gone_conn();
    t_io_status_after_a_receive_error();
    t_close_no_spin_on_consumed_connect();
    t_bad_rx_length();
    /* Server accept-lifetime (verifies bind/listen/accept + post_accept).
     * The cancel-fail quarantine case permanently leaks its listener slot (by design),
     * so it runs after the pool-sensitive cases (each of which reclaims its slots). */
    t_accept_basic();
    t_accept_listener_close_drains();
    t_accepted_child_close_recv();
    t_accept_post_ebs_refuse();
    t_accept_pool_full();
    t_accept_backpressure();
    t_accept_stale_generation();
    t_io_cancel_recv_completes();
    t_io_cancel_send_completes();
    t_io_cancel_stale_generation();
    t_io_send_pending_nonblocking();
    t_io_send_pending_cancel_close();
    t_io_reap_pending_send_closes_fast();
    t_io_reap_processing_send_aborts_before_drain();
    t_io_close_completed_send_is_graceful();
    t_io_send_progress_advances();
    t_accept_cancel_fail_quarantine();   /* intentional permanent slot leak */
    t_io_recv_fin_is_an_orderly_end();
    t_io_recv_reset_is_a_failure();
    t_io_dead_conn_ops_complete();       /* intentional permanent slot leak */

    printf(g_fail ? "\nmock-EFI harness: FAIL\n" : "\nmock-EFI harness: PASS\n");
    return g_fail;
}
