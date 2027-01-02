/* Terminal WS output-fence clock controls over actual TCP and the native
 * completion provider. The identity TLS double holds a Close write; one late
 * protocol fragment either consumes no application bytes or permits a partial
 * send. Neither case claims a completed Close. Verdicts follow full teardown.
 */
#include "completion.h"
#include "event_builtin.h"
#include "event_caps.h"
#include "event_ctx_internal.h"
#include "http_conn_internal.h"
#include "net_compat.h"
#include "platform_socket.h"
#include "platform_thread.h"
#include "utest.h"
#include "websocket_server_internal.h"
#include <assert.h>
#include <keel/keel.h>
#include <keel/websocket_server.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(KEEL_NO_COMPLETION)
static const char request[] =
    "GET /ws HTTP/1.1\r\nHost: test\r\nUpgrade: websocket\r\nConnection: "
    "Upgrade\r\nSec-WebSocket-Key: "
    "dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
typedef struct Probe Probe;
typedef struct {
  KlTls base;
  Probe *p;
  KlAllocator alloc;
  unsigned char input[4096], output[4096], prefix[8];
  size_t input_len, output_len, blocked_len;
  int failed;
} Engine;
typedef struct {
  int type, state, fence, recv, send, ops, credits, blocked_calls, bad_reads,
      bad_prefix, retired;
  uint64_t now, last, sent, app, wire_progress;
  size_t held;
} Message;
struct Probe {
  KlHttpServer server;
  KlWakeup wake;
  KlPlatThread thread;
  KlAllocator inner;
  KlHttpConn *conn;
  KlWsServerConn *ws;
  unsigned gen;
  int report[2], phase, command, partial, blocking, credits, blocked_calls,
      bad_reads, bad_prefix, retired, shutdowns, shutdown_pending, made,
      destroyed, live;
  size_t app_acked;
  uint64_t fence_clock, after_read_clock, send_clock, retire_clock, retire_now,
      retire_sent, retire_app;
  int late_reads, late_writes;
  KlEventOps event_ops;
  KlCompletionOps completion_ops;
  KlEventProvider provider;
  int (*base_drain)(KlEventCtx *, KlCompletionEvent *, int, int);
  void (*dispatch)(KlEventCtx *, const void *);
};
static void *pmalloc(void *ctx, size_t n) {
  Probe *p = ctx;
  void *m = kl_malloc(&p->inner, n);
  if (m)
    ++p->live;
  return m;
}
static void *prealloc(void *ctx, void *m, size_t old, size_t n) {
  Probe *p = ctx;
  void *q = kl_realloc(&p->inner, m, old, n);
  if (q && !m)
    ++p->live;
  return q;
}
static void pfree(void *ctx, void *m, size_t n) {
  Probe *p = ctx;
  if (m)
    --p->live;
  kl_free(&p->inner, m, n);
}
static Engine *actual(Probe *p) {
  if (!p->conn || p->conn->comp_gen != p->gen ||
      !kl_handle_valid(p->conn->stream.fd))
    return NULL;
  Engine *t = (Engine *)p->conn->tls;
  assert(t && t->p == p);
  return t;
}
static void message(Probe *p, int type) {
  Message m = {.type = type,
               .now = kl_monotonic_ms(),
               .credits = p->credits,
               .blocked_calls = p->blocked_calls,
               .bad_reads = p->bad_reads,
               .bad_prefix = p->bad_prefix,
               .retired = p->retired,
               .app = p->app_acked,
               .last = p->retire_clock,
               .sent = p->retire_sent};
  if (actual(p)) {
    KlHttpConn *c = p->conn;
    m.state = c->state;
    m.fence = c->comp_tlsq_then_close;
    m.recv = c->comp_recv_posted;
    m.send = c->comp_tlsq_inflight;
    m.ops = c->comp_ops;
    m.last = c->last_active_ms;
    m.sent = c->comp_tlsq_sent;
    m.wire_progress = c->stream.send_progress;
    if (c->ws && c->ws->drain_enabled)
      m.held = kl_drain_buffered(&c->ws->drain);
  }
  assert(kl_test_sockwrite(p->report[1], &m, sizeof m) == (long)sizeof m);
}
static KlTlsResult handshake(KlTls *self, KlSocketHandle fd) {
  (void)self;
  (void)fd;
  return KL_TLS_OK;
}
static kl_ssize_t read_plain(KlTls *self, KlSocketHandle fd, void *buf,
                             size_t cap) {
  (void)fd;
  Engine *t = (Engine *)self;
  if (t->failed)
    return -1;
  if (t->blocked_len) {
    ++t->p->bad_reads;
    t->failed = 1;
    return -1;
  }
  size_t n = t->input_len;
  if (n > cap)
    n = cap;
  if (!n)
    return 0;
  memcpy(buf, t->input, n);
  memmove(t->input, t->input + n, t->input_len - n);
  t->input_len -= n;
  return (kl_ssize_t)n;
}
static kl_ssize_t write_plain(KlTls *self, KlSocketHandle fd, const void *buf,
                              size_t len) {
  (void)fd;
  Engine *t = (Engine *)self;
  Probe *p = t->p;
  if (t->failed)
    return -1;
  if (p->blocking) {
    ++p->blocked_calls;
    if (t->blocked_len &&
        (len < t->blocked_len || memcmp(buf, t->prefix, t->blocked_len))) {
      ++p->bad_prefix;
      t->failed = 1;
      return -1;
    }
    if (!t->blocked_len) {
      assert(len <= sizeof t->prefix);
      memcpy(t->prefix, buf, len);
      t->blocked_len = len;
    }
    if (t->input_len) {
      assert(t->input_len == 1 && (t->input[0] == 'C' || t->input[0] == 'U'));
      unsigned char credit = t->input[0];
      t->input_len = 0;
      ++p->credits;
      if (p->partial && credit == 'U') {
        assert(len >= 1 && t->output_len < sizeof t->output);
        t->output[t->output_len++] = *(const unsigned char *)buf;
        ++p->app_acked;
        t->blocked_len = 0;
        return 1;
      }
    }
    return 0;
  }
  if (len > sizeof(t->output) - t->output_len)
    return 0;
  memcpy(t->output + t->output_len, buf, len);
  t->output_len += len;
  p->app_acked += len;
  return (kl_ssize_t)len;
}
static size_t pending(KlTls *self) {
  Engine *t = (Engine *)self;
  return t->blocked_len ? 0 : t->input_len;
}
static KlTlsResult shutdown_tls(KlTls *self, KlSocketHandle fd) {
  (void)fd;
  Engine *t = (Engine *)self;
  ++t->p->shutdowns;
  if (t->blocked_len) {
    ++t->p->shutdown_pending;
    return KL_TLS_WANT_WRITE;
  }
  return KL_TLS_OK;
}
static void reset(KlTls *self) {
  Engine *t = (Engine *)self;
  Probe *p = t->p;
  if (p->phase >= 2 && p->conn && p->conn->tls == self) {
    ++p->retired;
    p->retire_clock = p->conn->last_active_ms;
    p->retire_now = kl_monotonic_ms();
    p->retire_sent = p->conn->comp_tlsq_sent;
    p->retire_app = p->app_acked;
    message(p, 4);
  }
  t->input_len = t->output_len = t->blocked_len = 0;
  t->failed = 0;
}
static void destroy(KlTls *self) {
  Engine *t = (Engine *)self;
  ++t->p->destroyed;
  KlAllocator a = t->alloc;
  kl_free(&a, t, sizeof *t);
}
static int feed(KlTls *self, const void *buf, size_t len) {
  Engine *t = (Engine *)self;
  if ((!buf && len) || len > sizeof(t->input) - t->input_len)
    return -1;
  if (len)
    memcpy(t->input + t->input_len, buf, len);
  t->input_len += len;
  return 0;
}
static kl_ssize_t drain(KlTls *self, void *buf, size_t cap) {
  Engine *t = (Engine *)self;
  size_t n = t->output_len;
  if (n > cap)
    n = cap;
  memcpy(buf, t->output, n);
  memmove(t->output, t->output + n, t->output_len - n);
  t->output_len -= n;
  return (kl_ssize_t)n;
}
static KlTls *factory(KlTlsCtx *ctx, KlAllocator *a) {
  Probe *p = (Probe *)ctx;
  Engine *t = kl_malloc(a, sizeof *t);
  assert(t);
  memset(t, 0, sizeof *t);
  t->p = p;
  t->alloc = *a;
  t->base = (KlTls){.handshake = handshake,
                    .read = read_plain,
                    .write = write_plain,
                    .pending = pending,
                    .shutdown = shutdown_tls,
                    .reset = reset,
                    .destroy = destroy,
                    .feed_input = feed,
                    .drain_output = drain};
  assert(kl_tls_vtable_valid(&t->base));
  ++p->made;
  return &t->base;
}
static void opened(KlWsServerConn *ws, void *ctx) {
  Probe *p = ctx;
  p->ws = ws;
  p->conn = ws->conn;
  p->gen = p->conn->comp_gen;
  assert(p->conn->tls && p->conn->tls->read == read_plain && actual(p));
  assert(!kl_ws_server_enable_drain(ws, 8192));
}
static void received(KlWsServerConn *ws, const char *data, size_t len,
                     int binary, void *ctx) {
  (void)ws;
  (void)data;
  (void)len;
  (void)binary;
  (void)ctx;
  assert(!"protocol credit was incorrectly delivered as application data");
}
static void quiet_timer(void *ctx) {
  Probe *p = ctx;
  p->command = 12;
  kl_wakeup_signal(&p->wake);
}
static void original_timer(void *ctx) {
  Probe *p = ctx;
  p->command = 11;
  kl_wakeup_signal(&p->wake);
}
static void credit_timer(void *ctx) {
  Probe *p = ctx;
  p->phase = 3;
  message(p, 10);
}
static void fence_timer(void *ctx) {
  Probe *p = ctx;
  p->command = 8;
  kl_wakeup_signal(&p->wake);
}
static void close_timer(void *ctx) {
  Probe *p = ctx;
  assert(actual(p) && p->conn->comp_recv_posted);
  p->blocking = 1;
  assert(!kl_ws_server_close(p->ws, 1000, NULL, 0));
  p->phase = 2;
  message(p, 1);
  assert(kl_timer_add(&p->server.ev, 25, fence_timer, p) >= 0);
}
static void after_dispatch(KlEventCtx *ctx, const void *event) {
  const KlCompletionEvent *ev = event;
  KlHttpServer *s = (KlHttpServer *)((char *)ctx - offsetof(KlHttpServer, ev));
  Probe *p = (Probe *)((char *)s - offsetof(Probe, server));
  int late = p->conn && ev->target == &p->conn->stream &&
             ev->kind == KL_COMP_READ && p->phase == 3;
  p->dispatch(ctx, event);
  if (!p->phase && actual(p) && p->conn->state == KL_HTTP_CONN_WEBSOCKET &&
      p->conn->comp_recv_posted) {
    p->phase = 1;
    assert(kl_timer_add(&s->ev, 0, close_timer, p) >= 0);
  }
  if (late) {
    ++p->late_reads;
    p->phase = 4;
    p->after_read_clock = actual(p) ? p->conn->last_active_ms : p->retire_clock;
    message(p, 9);
  }
  if (p->phase >= 4 && !p->late_writes && p->partial && p->conn &&
      ev->target == &p->conn->stream && ev->kind == KL_COMP_WRITE) {
    ++p->late_writes;
    p->send_clock = actual(p) ? p->conn->last_active_ms : p->retire_clock;
    message(p, 13);
  }
}
static int observed_drain(KlEventCtx *ctx, KlCompletionEvent *out, int max,
                          int timeout) {
  KlHttpServer *s = (KlHttpServer *)((char *)ctx - offsetof(KlHttpServer, ev));
  Probe *p = (Probe *)((char *)s - offsetof(Probe, server));
  if (ctx->comp_conn_dispatch != after_dispatch) {
    p->dispatch = ctx->comp_conn_dispatch;
    assert(p->dispatch);
    ctx->comp_conn_dispatch = after_dispatch;
  }
  return p->base_drain(ctx, out, max, timeout);
}
static void wake(KlSocketHandle fd, KlEventMask ready, void *ctx) {
  (void)fd;
  (void)ready;
  Probe *p = ctx;
  kl_wakeup_drain(&p->wake);
  int type = p->command;
  p->command = 0;
  if (type == 8) {
    assert(actual(p) && p->conn->comp_tlsq_then_close &&
           p->conn->comp_recv_posted);
    p->fence_clock = p->conn->last_active_ms;
    uint64_t now = kl_monotonic_ms(), due = p->fence_clock + 315;
    assert(due > now);
    assert(kl_timer_add(&p->server.ev, due - now, original_timer, p) >= 0);
    assert(kl_timer_add(&p->server.ev, 60, credit_timer, p) >= 0);
  }
  if (type == 11) {
    uint64_t anchor = p->partial ? p->send_clock : p->after_read_clock,
             now = kl_monotonic_ms(), due = anchor + 315;
    assert(anchor);
    assert(kl_timer_add(&p->server.ev, due > now ? due - now : 0, quiet_timer,
                        p) >= 0);
  }
  assert(type == 8 || type == 11 || type == 12);
  message(p, type);
}
static void run(void *ctx) {
  Probe *p = ctx;
  assert(!kl_http_server_run(&p->server));
}
static Message take(Probe *p, int type) {
  Message m;
  size_t off = 0;
  uint64_t end = kl_monotonic_ms() + 2000;
  while (off < sizeof m) {
    uint64_t now = kl_monotonic_ms();
    assert(now < end && kl_test_poll1(p->report[0], 0, (int)(end - now)) > 0);
    long n = kl_test_sockread(p->report[0], (char *)&m + off, sizeof m - off);
    assert(n > 0);
    off += (size_t)n;
  }
  assert(!type || m.type == type);
  printf("CLOCK type=%d now=%llu last=%llu state=%d fence=%d recv=%d send=%d "
         "ops=%d held=%zu "
         "app=%llu sent=%llu progress=%llu credits=%d blocked=%d retired=%d\n",
         m.type, (unsigned long long)m.now, (unsigned long long)m.last, m.state,
         m.fence, m.recv, m.send, m.ops, m.held, (unsigned long long)m.app,
         (unsigned long long)m.sent, (unsigned long long)m.wire_progress,
         m.credits, m.blocked_calls, m.retired);
  return m;
}
static int exercise(int partial) {
  assert(!kl_internal_plat_socket_runtime_init());
#if !defined(_WIN32)
  signal(SIGPIPE, SIG_IGN);
#endif
  Probe p = {.inner = kl_allocator_default(), .partial = partial};
  int failed = 0;
  assert(!kl_test_socketpair(p.report));
  KlAllocator alloc = {pmalloc, prealloc, pfree, &p};
  KlSocketHandle listener = (KlSocketHandle)socket(AF_INET, SOCK_STREAM, 0);
  assert(kl_handle_valid(listener));
  struct sockaddr_in addr = {0};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(0x7f000001u);
  assert(!bind(listener, (struct sockaddr *)&addr, sizeof addr) &&
         !listen(listener, 8));
  socklen_t z = sizeof addr;
  assert(!getsockname(listener, (struct sockaddr *)&addr, &z));
  KlTlsConfig tls = {.ctx = (KlTlsCtx *)&p, .factory = factory};
  p.completion_ops = *kl_comp_ops_builtin();
  p.base_drain = p.completion_ops.drain;
  p.completion_ops.drain = observed_drain;
  p.event_ops =
      (KlEventOps){kl_event_init_builtin, kl_event_add_builtin,
                   kl_event_mod_builtin,  kl_event_del_builtin,
                   kl_event_wait_builtin, kl_event_close_builtin,
                   kl_event_caps_builtin, kl_event_native_provider_builtin,
                   &p.completion_ops};
  p.provider = (KlEventProvider){&p.event_ops, "clock-observed-native"};
  KlHttpServerConfig cfg = {.listen_fd = listener,
                            .tls = &tls,
                            .alloc = &alloc,
                            .max_connections = 2,
                            .read_timeout_ms = 300,
                            .event_provider = &p.provider};
  assert(!kl_http_server_init(&p.server, &cfg));
  assert(kl_internal_event_caps(&p.server.ev.loop) & KL_EVENT_CAP_COMPLETION);
  KlWsServerConfig ws;
  kl_ws_server_config_init(&ws);
  ws.close_timeout_ms = 10;
  ws.user_data = &p;
  ws.callbacks =
      (KlWsServerCallbacks){.on_open = opened, .on_message = received};
  assert(!kl_http_server_ws_upgrade(&p.server, "/ws", &ws));
  assert(!kl_wakeup_open(&p.wake));
  assert(!kl_watcher_add(&p.server.ev, p.wake.rd, KL_EVENT_READ, wake, &p));
  assert(!kl_internal_plat_thread_create(&p.thread, run, &p));
  KlSocketHandle peer = (KlSocketHandle)socket(AF_INET, SOCK_STREAM, 0);
  assert(kl_handle_valid(peer) &&
         !connect(peer, (struct sockaddr *)&addr, sizeof addr));
  assert(kl_test_sockwrite(peer, request, sizeof request - 1) ==
         sizeof request - 1);
  char reply[1024];
  size_t used = 0;
  do {
    assert(used + 1 < sizeof reply && kl_test_poll1(peer, 0, 1000) > 0);
    assert(kl_test_sockread(peer, reply + used, 1) == 1);
    reply[++used] = 0;
  } while (!strstr(reply, "\r\n\r\n"));
  assert(strstr(reply, "101"));
  (void)take(&p, 1);
  Message before = take(&p, 8);
  assert(before.fence && before.recv && before.ops == 1 && !before.send &&
         before.held == 4 && before.app == used && before.sent == used);
  (void)take(&p, 10);
  unsigned char credit = p.partial ? 'U' : 'C';
  assert(kl_test_sockwrite(peer, &credit, 1) == 1);
  Message after = take(&p, 9);
  assert(after.credits == 1 && after.fence && !after.recv &&
         after.bad_reads == 0 && after.bad_prefix == 0);
  if (!p.partial) {
    if (after.last != before.last || after.app != before.app ||
        after.sent != before.sent || after.send)
      failed = 1;
  } else {
    Message sent = take(&p, 13);
    unsigned char byte;
    assert(kl_test_poll1(peer, 0, 1000) > 0 &&
           kl_test_sockread(peer, &byte, 1) == 1 && byte == 0x88);
    if (sent.app != before.app + 1 || sent.sent != before.sent + 1 ||
        sent.last <= before.last)
      failed = 1;
  }
  Message observed = take(&p, 0);
  int original_retired = observed.type == 4;
  if (original_retired) {
    assert(take(&p, 11).retired == 1);
  } else {
    assert(observed.type == 11 && !observed.retired);
    Message late = take(&p, 0);
    if (late.type == 12) {
      if (!late.retired)
        failed = 1;
      late = take(&p, 4);
    } else
      assert(late.type == 4);
  }
  if (original_retired == p.partial)
    failed = 1;
  kl_test_closesock(peer);
  kl_http_server_stop(&p.server);
  kl_internal_plat_thread_join(&p.thread);
  kl_watcher_del(&p.server.ev, p.wake.rd);
  kl_wakeup_close(&p.wake);
  kl_http_server_free(&p.server);
  kl_test_closesock(p.report[0]);
  kl_test_closesock(p.report[1]);
  printf("CLOCK_RESULT partial=%d original_window_retired=%d before=%llu "
         "after=%llu "
         "retire_clock=%llu retire_now=%llu app=%zu wire_sent=%llu credits=%d "
         "reads=%d writes=%d "
         "bad_reads=%d bad_prefix=%d retire=%d TLS=%d/%d live=%d "
         "shutdown_pending=%d "
         "no_close_success_claim=1 verdict=%d\n",
         p.partial, original_retired, (unsigned long long)before.last,
         (unsigned long long)after.last, (unsigned long long)p.retire_clock,
         (unsigned long long)p.retire_now, p.app_acked,
         (unsigned long long)p.retire_sent, p.credits, p.late_reads,
         p.late_writes, p.bad_reads, p.bad_prefix, p.retired, p.made,
         p.destroyed, p.live, p.shutdown_pending, failed);
  assert(p.retired == 1 && p.late_reads == 1 && p.credits == 1 &&
         !p.bad_reads && !p.bad_prefix && p.made == p.destroyed &&
         p.made == 2 && !p.live);
  return failed ? 1 : 0;
}

static int completion_backend(void) {
  KlAllocator a = kl_allocator_default();
  KlEventLoop loop = {0};
  loop.alloc = &a;
  if (kl_event_init(&loop) < 0)
    return -1;
  int caps = (int)kl_internal_event_caps(&loop);
  kl_event_close(&loop);
  return caps;
}
#define RUN_CLOCK(partial)                                                     \
  do {                                                                         \
    ASSERT_EQ(0, kl_internal_plat_socket_runtime_init());                      \
    int caps = completion_backend();                                           \
    ASSERT_GE(caps, 0);                                                        \
    if (!(caps & KL_EVENT_CAP_COMPLETION)) {                                   \
      printf("{\"test\":\"ws_terminal_clock\",\"status\":\"skip\",\"reason\":" \
             "\"completion_backend_required\",\"event_caps\":%d}\n",           \
             caps);                                                            \
      UTEST_SKIP("requires a completion event backend");                       \
    }                                                                          \
    ASSERT_EQ(0, exercise(partial));                                           \
  } while (0)
#else
#define RUN_CLOCK(partial) \
    do { \
        printf("{\"test\":\"ws_terminal_clock\",\"status\":\"skip\",\"reason\":" \
               "\"completion_axis_compiled_out\"}\n"); \
        UTEST_SKIP("completion axis compiled out"); \
    } while (0)
#endif
UTEST(ws_terminal_clock,
      inbound_only_protocol_credit_preserves_original_output_deadline) {
  RUN_CLOCK(0);
}
UTEST(ws_terminal_clock, actual_partial_send_renews_output_deadline) {
  RUN_CLOCK(1);
}
UTEST_MAIN();
