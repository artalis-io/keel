/*
 * e2e_h2_header_limit.c: the response header field limit (KL_HTTP_RESPONSE_MAX_HEADERS) through the
 * real nghttp2 server and client adapters over a loopback socket. A handler tries 70 application
 * fields: the 65th and later are refused at kl_http_response_header(), and every accepted field
 * reaches the peer beside the lines its body derived, on a buffered answer (Content-Type) and on a
 * streamed one (SSE: Content-Type, Cache-Control). Before the limit the server sent the first 64
 * header lines only, dropping later application fields and the derived ones. And CORS after a
 * pre-body middleware that began the stream (the handler being its producer): CORS cannot complete
 * the committed response, so it fails the stream: the peer sees a reset, promptly, and the handler
 * never runs.
 * Exits non-zero on any mismatch or timeout.
 */
#include <keel/keel.h>
#include "keel_http2_nghttp2.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static void nap(int ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}
static int fail(const char *m) { fprintf(stderr, "FAIL: %s\n", m); return 1; }

static int add_70(KlHttpResponse *res) {
    int refused = 0;
    for (int i = 0; i < 70; i++) {
        char name[32];
        snprintf(name, sizeof name, "X-App-%02d", i);
        refused += kl_http_response_header(res, name, "v") < 0;
    }
    return refused;
}

static char g_body[32];
static void handle_buf(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    int n = snprintf(g_body, sizeof g_body, "refused=%d", add_70(res));
    kl_http_response_json(res, 201, g_body, (size_t)n);
}

static void handle_sse(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    static KlHttpSse sse;
    int n = snprintf(g_body, sizeof g_body, "refused=%d", add_70(res));
    if (kl_http_sse_begin(res, &sse) < 0) { kl_http_response_error(res, 500, "begin"); return; }
    (void)kl_http_sse_event(&sse, NULL, g_body, (size_t)n, NULL);
    (void)kl_http_sse_end(&sse);
}

/* CORS on a committed stream: the middleware begins it and leaves the rest to the handler. */
static KlHttpResponseWriteFn g_cc_w;
static void *g_cc_ctx;
static atomic_int g_cc_handler_ran;   /* written on the server thread */
static int cc_begin_mw(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    if (kl_http_response_begin_stream(res, 200, &g_cc_w, &g_cc_ctx) < 0) return 1;
    (void)g_cc_w(g_cc_ctx, "early;", 6);
    return 0;
}
static void cc_producer(KlHttpRequest *req, KlHttpResponse *res, void *ud) {
    (void)req; (void)ud;
    atomic_store(&g_cc_handler_ran, 1);
    (void)g_cc_w(g_cc_ctx, "late", 4);
    (void)kl_http_response_end_stream(res);
}

static KlHttpServer g_srv;
static void *srv_thread(void *a) { (void)a; kl_http_server_run(&g_srv); return NULL; }

typedef struct {
    int done, status, err, apps, apps_once, ct, cc, n, error;
    char ct_val[64];
    char body[256];
    size_t body_len;
} CliState;

static void on_response(KlHttp2ClientConn *c, int32_t sid,
                        const KlHttp2ClientResponse *resp, void *ud) {
    (void)c; (void)sid;
    CliState *st = ud;
    st->status = resp->status;
    st->error = resp->error;
    st->n = resp->num_headers;
    int seen[70] = { 0 };
    for (int i = 0; i < resp->num_headers; i++) {
        const char *nm = resp->headers[i].name;
        int k;
        if (sscanf(nm, "x-app-%d", &k) == 1 && k >= 0 && k < 70) { seen[k]++; st->apps++; }
        if (strcmp(nm, "content-type") == 0) {
            st->ct++;
            snprintf(st->ct_val, sizeof st->ct_val, "%s", resp->headers[i].value);
        }
        if (strcmp(nm, "cache-control") == 0) st->cc++;
    }
    st->apps_once = 1;
    for (int k = 0; k < 70; k++)
        if (seen[k] != (k < 64 ? 1 : 0)) st->apps_once = 0;
    st->body_len = resp->body_len < sizeof(st->body) - 1 ? resp->body_len : sizeof(st->body) - 1;
    if (resp->body && st->body_len) memcpy(st->body, resp->body, st->body_len);
    st->body[st->body_len] = '\0';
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
    KlHttp2ServerConfig h2cfg = { .factory = kl_http2_nghttp2_server_session };
    KlHttpServerConfig cfg = { .port = 0, .bind_addr = "127.0.0.1", .h2 = &h2cfg };
    if (kl_http_server_init(&g_srv, &cfg) < 0) return fail("server init");
    kl_http_server_route(&g_srv, "GET", "/buf", handle_buf, NULL, NULL);
    kl_http_server_route(&g_srv, "GET", "/sse", handle_sse, NULL, NULL);
    static KlHttpCorsConfig cors;
    kl_http_cors_init(&cors);
    kl_http_server_route(&g_srv, "GET", "/cors", cc_producer, NULL, NULL);
    kl_http_server_use(&g_srv, "*", "/cors", cc_begin_mw, NULL);
    kl_http_server_use(&g_srv, "*", "/cors", kl_http_cors_middleware, &cors);

    pthread_t tid;
    if (pthread_create(&tid, NULL, srv_thread, NULL) != 0) return fail("server thread");
    for (int i = 0; i < 400 && kl_http_server_bound_port(&g_srv) == 0; i++) nap(5);
    if (kl_http_server_bound_port(&g_srv) <= 0) return fail("server never bound");

    char url[64];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d", kl_http_server_bound_port(&g_srv));

    KlEventCtx ev;
    if (kl_event_ctx_init(&ev, &alloc) < 0) return fail("event ctx init");
    KlHttp2ClientConfig ccfg = { .session = kl_http2_nghttp2_client_session };
    CliState st[3];
    memset(st, 0, sizeof st);
    KlHttp2ClientConn *c = kl_http2_client_connect(&ev, &alloc, &ccfg, url, on_error, &st[0]);
    if (!c) { kl_event_ctx_free(&ev); return fail("client connect"); }

    static const char *const paths[2] = { "/buf", "/sse" };
    int rc = 0;
    for (int r = 0; r < 2 && rc == 0; r++) {
        int32_t sid = -1;
        for (int i = 0; i < 500 && !st[r].done; i++) {
            if (sid < 0 && !st[r].err)
                sid = kl_http2_client_request(c, "GET", paths[r], NULL, 0, NULL, 0,
                                              on_response, &st[r]);
            if (kl_event_ctx_run(&ev, 16, 20) < 0) break;
        }
        printf("%s: status %d, %d fields (%d x-app, content-type %d \"%s\", cache-control %d), body \"%s\"\n",
               paths[r], st[r].status, st[r].n, st[r].apps, st[r].ct, st[r].ct_val, st[r].cc,
               st[r].body);
        if (st[0].err || st[r].err) rc = fail("client reported error");
        else if (!st[r].done) rc = fail("timed out waiting for a response");
        else if (st[r].status != (r == 0 ? 201 : 200)) rc = fail("unexpected status");
        else if (st[r].apps != 64 || !st[r].apps_once) rc = fail("not exactly x-app-00..63 once each");
        else if (st[r].ct != 1) rc = fail("derived content-type missing");
        else if (r == 0 && strcmp(st[r].ct_val, "application/json") != 0) rc = fail("content-type value");
        else if (r == 1 && st[r].cc != 1) rc = fail("derived cache-control missing");
        else if (!strstr(st[r].body, "refused=6")) rc = fail("the handler did not see 6 refusals");
    }

    /* CORS on the committed stream: a reset within the bound (10 s), never a stream left open */
    KlHttp2ClientHeader origin[1] = { { "origin", "https://a.example" } };
    int32_t sid = -1;
    for (int i = 0; rc == 0 && i < 500 && !st[2].done; i++) {
        if (sid < 0 && !st[2].err)
            sid = kl_http2_client_request(c, "GET", "/cors", origin, 1, NULL, 0, on_response, &st[2]);
        if (kl_event_ctx_run(&ev, 16, 20) < 0) break;
    }
    if (rc == 0) {
        printf("/cors: done %d, error %d, status %d, handler ran %d, body \"%s\"\n", st[2].done,
               st[2].error, st[2].status, atomic_load(&g_cc_handler_ran), st[2].body);
        if (!st[2].done) rc = fail("/cors: the stream was left open (no reset within 10 s)");
        else if (st[2].error == 0) rc = fail("/cors: the stream completed instead of failing");
        else if (atomic_load(&g_cc_handler_ran)) rc = fail("/cors: the handler ran after CORS short-circuited");
        else if (strstr(st[2].body, "late")) rc = fail("/cors: the handler's output reached the peer");
    }

    kl_http2_client_free(c);
    kl_event_ctx_free(&ev);
    kl_http_server_stop(&g_srv);
    pthread_join(tid, NULL);
    kl_http_server_free(&g_srv);
    if (rc == 0)
        printf("nghttp2 e2e header_limit OK: 64 application fields and the derived ones reached the peer; CORS on a committed stream reset it\n");
    return rc;
}
