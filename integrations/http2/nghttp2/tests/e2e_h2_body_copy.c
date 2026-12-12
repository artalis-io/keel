/*
 * e2e_h2_body_copy.c: a handler's second kl_http_response_body_copy fails (the server allocator
 * refuses that one allocation), over a real loopback socket with the nghttp2 server and client
 * adapters. The failed copy changes nothing: the stream is answered with the first body, intact.
 * Several requests on one connection, so stream responses are created and released around it.
 * Exits non-zero on any mismatch or timeout.
 */
#include <keel/keel.h>
#include "keel_http2_nghttp2.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define FIRST_LEN 300
#define ROUNDS 4

static void nap(int ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}
static int fail(const char *m) { fprintf(stderr, "FAIL: %s\n", m); return 1; }

/* The server's allocator: refuses allocations while `fail` is set. Only the handler sets it, on
 * the server thread, around the one copy meant to fail. */
typedef struct { KlAllocator base; int fail; } SwitchAlloc;
static SwitchAlloc g_sw;
static void *sw_malloc(void *c, size_t n) {
    SwitchAlloc *s = c;
    return s->fail ? NULL : s->base.malloc(s->base.ctx, n);
}
static void *sw_realloc(void *c, void *p, size_t o, size_t n) {
    SwitchAlloc *s = c;
    return s->fail ? NULL : s->base.realloc(s->base.ctx, p, o, n);
}
static void sw_free(void *c, void *p, size_t n) {
    SwitchAlloc *s = c;
    s->base.free(s->base.ctx, p, n);
}

static void fill_first(char *b) {
    for (size_t i = 0; i < FIRST_LEN; i++) b[i] = (char)('a' + (i % 26));
}

static void handle_copy(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    char first[FIRST_LEN];
    fill_first(first);
    int ok = kl_http_response_body_copy(res, first, sizeof first) == 0;
    g_sw.fail = 1;
    int refused = kl_http_response_body_copy(res, "replacement", 11) == -1;
    g_sw.fail = 0;
    kl_http_response_status(res, ok && refused ? 200 : 500);
}

static KlHttpServer g_srv;
static void *srv_thread(void *a) { (void)a; kl_http_server_run(&g_srv); return NULL; }

typedef struct { int done, status, err; char body[512]; size_t body_len; } CliState;

static void on_response(KlHttp2ClientConn *c, int32_t sid,
                        const KlHttp2ClientResponse *resp, void *ud) {
    (void)c; (void)sid;
    CliState *st = ud;
    st->status = resp->status;
    st->body_len = resp->body_len < sizeof(st->body) ? resp->body_len : sizeof(st->body);
    if (resp->body && st->body_len) memcpy(st->body, resp->body, st->body_len);
    st->done = 1;
}
static void on_error(KlHttp2ClientConn *c, const char *msg, void *ud) {
    (void)c;
    CliState *st = ud;
    fprintf(stderr, "client error: %s\n", msg);
    st->err = 1;
    st->done = 1;
}

int main(void) {
    KlAllocator alloc = kl_allocator_default();
    g_sw.base = kl_allocator_default();
    KlAllocator sw = { .malloc = sw_malloc, .realloc = sw_realloc, .free = sw_free, .ctx = &g_sw };

    KlHttp2ServerConfig h2cfg = { .factory = kl_http2_nghttp2_server_session };
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .h2 = &h2cfg, .alloc = &sw };
    if (kl_http_server_init(&g_srv, &cfg) < 0) return fail("server init");
    kl_http_server_route(&g_srv, "GET", "/copy", handle_copy, NULL, NULL);

    pthread_t tid;
    if (pthread_create(&tid, NULL, srv_thread, NULL) != 0) return fail("server thread");
    for (int i = 0; i < 400 && kl_http_server_bound_port(&g_srv) == 0; i++) nap(5);
    if (kl_http_server_bound_port(&g_srv) <= 0) return fail("server never bound");

    char url[64];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d", kl_http_server_bound_port(&g_srv));

    KlEventCtx ev;
    if (kl_event_ctx_init(&ev, &alloc) < 0) return fail("event ctx init");
    KlHttp2ClientConfig ccfg = { .session = kl_http2_nghttp2_client_session };
    CliState st[ROUNDS];
    memset(st, 0, sizeof st);
    KlHttp2ClientConn *c = kl_http2_client_connect(&ev, &alloc, &ccfg, url, on_error, &st[0]);
    if (!c) { kl_event_ctx_free(&ev); return fail("client connect"); }

    char want[FIRST_LEN];
    fill_first(want);
    int rc = 0;
    for (int r = 0; r < ROUNDS && rc == 0; r++) {
        int32_t sid = -1;
        for (int i = 0; i < 500 && !st[r].done; i++) {
            if (sid < 0 && !st[r].err)
                sid = kl_http2_client_request(c, "GET", "/copy", NULL, 0, NULL, 0,
                                              on_response, &st[r]);
            if (kl_event_ctx_run(&ev, 16, 20) < 0) break;
        }
        if (st[0].err || st[r].err) rc = fail("client reported error");
        else if (!st[r].done) rc = fail("timed out waiting for a response");
        else if (st[r].status != 200) rc = fail("status != 200 (a copy did not behave)");
        else if (st[r].body_len != FIRST_LEN) rc = fail("body length is not the first body's");
        else if (memcmp(st[r].body, want, FIRST_LEN) != 0) rc = fail("body is not the first body");
    }

    kl_http2_client_free(c);
    kl_event_ctx_free(&ev);
    kl_http_server_stop(&g_srv);
    pthread_join(tid, NULL);
    kl_http_server_free(&g_srv);
    if (rc == 0)
        printf("nghttp2 e2e body_copy OK: %d streams answered with the previous body\n", ROUNDS);
    return rc;
}
