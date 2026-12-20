/*
 * test_http_redirect.c: Tests for URL resolution and redirect following
 */

#include "utest.h"
#include "net_compat.h"
#include <keel/keel.h>

#include <stdlib.h>
#include <string.h>
#if !defined(_MSC_VER)
#if !defined(_MSC_VER)
#include <unistd.h>
#endif   /* MSVC has no <unistd.h>; the harness helpers cover it */
#endif   /* MSVC has no <unistd.h>; usleep replaced by kl_test_sleep_ms */
#include "platform_thread.h"   /* Keel PAL threads: portable to MSVC */

/* ══════════════════════════════════════════════════════════════════════
 * Part 1: URL resolution tests (pure, no server needed)
 * ══════════════════════════════════════════════════════════════════════ */

UTEST(url_resolve, absolute_http) {
    char out[KL_URL_MAX];
    ASSERT_EQ(kl_url_resolve("http://old.com/page", "http://other.com/path",
                              out, sizeof(out)), 0);
    ASSERT_STREQ(out, "http://other.com/path");
}

UTEST(url_resolve, absolute_https) {
    char out[KL_URL_MAX];
    ASSERT_EQ(kl_url_resolve("http://old.com/page", "https://other.com/path",
                              out, sizeof(out)), 0);
    ASSERT_STREQ(out, "https://other.com/path");
}

UTEST(url_resolve, protocol_relative) {
    char out[KL_URL_MAX];
    ASSERT_EQ(kl_url_resolve("https://old.com/page", "//other.com/path",
                              out, sizeof(out)), 0);
    ASSERT_STREQ(out, "https://other.com/path");
}

UTEST(url_resolve, protocol_relative_http) {
    char out[KL_URL_MAX];
    ASSERT_EQ(kl_url_resolve("http://old.com/page", "//other.com/path",
                              out, sizeof(out)), 0);
    ASSERT_STREQ(out, "http://other.com/path");
}

UTEST(url_resolve, absolute_path) {
    char out[KL_URL_MAX];
    ASSERT_EQ(kl_url_resolve("http://host:8080/old/path", "/new/path",
                              out, sizeof(out)), 0);
    ASSERT_STREQ(out, "http://host:8080/new/path");
}

UTEST(url_resolve, absolute_path_no_port) {
    char out[KL_URL_MAX];
    ASSERT_EQ(kl_url_resolve("http://host/old", "/new",
                              out, sizeof(out)), 0);
    ASSERT_STREQ(out, "http://host/new");
}

UTEST(url_resolve, strip_fragment) {
    char out[KL_URL_MAX];
    ASSERT_EQ(kl_url_resolve("http://host/old", "http://host/path#frag",
                              out, sizeof(out)), 0);
    ASSERT_STREQ(out, "http://host/path");
}

UTEST(url_resolve, strip_fragment_path) {
    char out[KL_URL_MAX];
    ASSERT_EQ(kl_url_resolve("http://host/old", "/path#frag",
                              out, sizeof(out)), 0);
    ASSERT_STREQ(out, "http://host/path");
}

UTEST(url_resolve, null_args) {
    char out[KL_URL_MAX];
    ASSERT_EQ(kl_url_resolve(NULL, "/path", out, sizeof(out)), -1);
    ASSERT_EQ(kl_url_resolve("http://h", NULL, out, sizeof(out)), -1);
    ASSERT_EQ(kl_url_resolve("http://h", "/path", NULL, sizeof(out)), -1);
    ASSERT_EQ(kl_url_resolve("http://h", "/path", out, 0), -1);
}

UTEST(url_resolve, empty_location) {
    char out[KL_URL_MAX];
    ASSERT_EQ(kl_url_resolve("http://host/old", "", out, sizeof(out)), -1);
}

UTEST(url_resolve, buffer_too_small) {
    char out[8];
    ASSERT_EQ(kl_url_resolve("http://host/old", "http://host/path",
                              out, sizeof(out)), -1);
}

UTEST(url_resolve, bare_relative) {
    char out[KL_URL_MAX];
    ASSERT_EQ(kl_url_resolve("http://host/old", "../foo", out, sizeof(out)), -1);
    ASSERT_EQ(kl_url_resolve("http://host/old", "foo", out, sizeof(out)), -1);
}

/* ══════════════════════════════════════════════════════════════════════
 * Part 2: Integration tests - redirect following with real test server
 *
 * Servers are started ONCE before all tests and stopped after.
 * This avoids per-test server lifecycle issues.
 * ══════════════════════════════════════════════════════════════════════ */

/* ── Test server globals ─────────────────────────────────────────── */

static KlHttpServer redir_srv;
static KlPlatThread redir_tid;
static int redir_port;

static KlHttpServer redir_srv2;
static KlPlatThread redir_tid2;
static int redir_port2;

static int servers_started;

static void server_thread(void *arg) {
    kl_http_server_run((KlHttpServer *)arg);
}

static void wait_for_bind(KlHttpServer *s) {
    for (int i = 0; i < 200 && kl_http_server_bound_port(s) == 0; i++) kl_test_sleep_ms(10);
}

static char url_buf[256];
static const char *test_url(const char *path) {
    snprintf(url_buf, sizeof(url_buf), "http://127.0.0.1:%d%s", redir_port, path);
    return url_buf;
}

/* ── Server handlers ─────────────────────────────────────────────── */

static void handle_dest(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    kl_http_response_status(res, 200);
    kl_http_response_header(res, "Content-Type", "text/plain");
    kl_http_response_body_borrow(res, req->method, strlen(req->method));
}

static void handle_echo(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    KlHttpBufReader *br = (KlHttpBufReader *)req->body_reader;
    kl_http_response_status(res, 200);
    kl_http_response_header(res, "Content-Type", "text/plain");
    if (br && br->len > 0)
        kl_http_response_body_borrow(res, br->data, br->len);
    else
        kl_http_response_body_borrow(res, "no body", 7);
}

static void handle_auth_check(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    const char *auth = kl_http_request_header(req, "Authorization");
    kl_http_response_status(res, 200);
    kl_http_response_header(res, "Content-Type", "text/plain");
    if (auth)
        kl_http_response_body_borrow(res, auth, strlen(auth));
    else
        kl_http_response_body_borrow(res, "none", 4);
}

/* Report which credential headers arrived: "A C P" for Authorization, Cookie, Proxy-Authorization,
 * each '1' if present and '0' if not. */
static char cred_body[2][8];
static void handle_cred_check(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    char *b = cred_body[ctx ? 1 : 0];   /* one buffer per server thread */
    snprintf(b, sizeof(cred_body[0]), "%d %d %d",
             kl_http_request_header(req, "Authorization") != NULL,
             kl_http_request_header(req, "Cookie") != NULL,
             kl_http_request_header(req, "Proxy-Authorization") != NULL);
    kl_http_response_status(res, 200);
    kl_http_response_header(res, "Content-Type", "text/plain");
    kl_http_response_body_borrow(res, b, strlen(b));
}

static void handle_cross_origin_creds(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_status(res, 302);
    char loc[128];
    snprintf(loc, sizeof(loc), "http://127.0.0.1:%d/cred_check", redir_port2);
    kl_http_response_header(res, "Location", loc);
    kl_http_response_body_borrow(res, "cross", 5);
}

static void handle_same_origin_creds(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_status(res, 302);
    kl_http_response_header(res, "Location", "/cred_check");
    kl_http_response_body_borrow(res, "same", 4);
}

static void handle_301(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_status(res, 301);
    char loc[128];
    snprintf(loc, sizeof(loc), "http://127.0.0.1:%d/dest", redir_port);
    kl_http_response_header(res, "Location", loc);
    kl_http_response_body_borrow(res, "moved", 5);
}

static void handle_302(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_status(res, 302);
    char loc[128];
    snprintf(loc, sizeof(loc), "http://127.0.0.1:%d/dest", redir_port);
    kl_http_response_header(res, "Location", loc);
    kl_http_response_body_borrow(res, "found", 5);
}

static void handle_303(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_status(res, 303);
    char loc[128];
    snprintf(loc, sizeof(loc), "http://127.0.0.1:%d/dest", redir_port);
    kl_http_response_header(res, "Location", loc);
    kl_http_response_body_borrow(res, "see other", 9);
}

static void handle_307(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_status(res, 307);
    char loc[128];
    snprintf(loc, sizeof(loc), "http://127.0.0.1:%d/echo", redir_port);
    kl_http_response_header(res, "Location", loc);
    kl_http_response_body_borrow(res, "temp", 4);
}

static void handle_308(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_status(res, 308);
    char loc[128];
    snprintf(loc, sizeof(loc), "http://127.0.0.1:%d/echo", redir_port);
    kl_http_response_header(res, "Location", loc);
    kl_http_response_body_borrow(res, "perm", 4);
}

static void handle_relative(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_status(res, 301);
    kl_http_response_header(res, "Location", "/dest");
    kl_http_response_body_borrow(res, "moved", 5);
}

static void handle_no_location(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_status(res, 301);
    kl_http_response_body_borrow(res, "no location", 11);
}

static void handle_chain(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_status(res, 301);
    char loc[128];
    snprintf(loc, sizeof(loc), "http://127.0.0.1:%d/redir302", redir_port);
    kl_http_response_header(res, "Location", loc);
    kl_http_response_body_borrow(res, "chain", 5);
}

static void handle_loop(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_status(res, 301);
    char loc[128];
    snprintf(loc, sizeof(loc), "http://127.0.0.1:%d/loop", redir_port);
    kl_http_response_header(res, "Location", loc);
    kl_http_response_body_borrow(res, "loop", 4);
}

static void handle_cross_origin(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_status(res, 301);
    char loc[128];
    snprintf(loc, sizeof(loc), "http://127.0.0.1:%d/auth_check", redir_port2);
    kl_http_response_header(res, "Location", loc);
    kl_http_response_body_borrow(res, "cross", 5);
}

/* ── Server lifecycle (once per test run) ────────────────────────── */

static void ensure_servers(void) {
    if (servers_started) return;
    servers_started = 1;

    KlHttpServerConfig cfg = { .port = 0, .max_connections = 16, .max_body_size = 4096 };
    kl_http_server_init(&redir_srv, &cfg);

    kl_http_server_route(&redir_srv, "*", "/dest", handle_dest, NULL, NULL);
    kl_http_server_route(&redir_srv, "*", "/echo", handle_echo, (void *)(size_t)4096,
                    kl_http_body_reader_buffer);
    kl_http_server_route(&redir_srv, "*", "/auth_check", handle_auth_check, NULL, NULL);
    kl_http_server_route(&redir_srv, "*", "/redir301", handle_301, NULL, NULL);
    kl_http_server_route(&redir_srv, "*", "/redir302", handle_302, NULL, NULL);
    kl_http_server_route(&redir_srv, "*", "/redir303", handle_303, NULL, NULL);
    kl_http_server_route(&redir_srv, "*", "/redir307", handle_307, NULL, NULL);
    kl_http_server_route(&redir_srv, "*", "/redir308", handle_308, NULL, NULL);
    kl_http_server_route(&redir_srv, "*", "/relative", handle_relative, NULL, NULL);
    kl_http_server_route(&redir_srv, "*", "/no_location", handle_no_location, NULL, NULL);
    kl_http_server_route(&redir_srv, "*", "/chain", handle_chain, NULL, NULL);
    kl_http_server_route(&redir_srv, "*", "/loop", handle_loop, NULL, NULL);
    kl_http_server_route(&redir_srv, "*", "/cross_origin", handle_cross_origin, NULL, NULL);
    kl_http_server_route(&redir_srv, "*", "/cross_origin_creds", handle_cross_origin_creds, NULL, NULL);
    kl_http_server_route(&redir_srv, "*", "/same_origin_creds", handle_same_origin_creds, NULL, NULL);
    kl_http_server_route(&redir_srv, "*", "/cred_check", handle_cred_check, NULL, NULL);

    kl_internal_plat_thread_create(&redir_tid, server_thread, &redir_srv);
    wait_for_bind(&redir_srv);
    redir_port = kl_http_server_bound_port(&redir_srv);

    KlHttpServerConfig cfg2 = { .port = 0, .max_connections = 4 };
    kl_http_server_init(&redir_srv2, &cfg2);
    kl_http_server_route(&redir_srv2, "*", "/auth_check", handle_auth_check, NULL, NULL);
    kl_http_server_route(&redir_srv2, "*", "/cred_check", handle_cred_check, (void *)1, NULL);

    kl_internal_plat_thread_create(&redir_tid2, server_thread, &redir_srv2);
    wait_for_bind(&redir_srv2);
    redir_port2 = kl_http_server_bound_port(&redir_srv2);
}

/* Called via atexit: stops servers once when process exits */
static void cleanup_servers(void) {
    if (!servers_started) return;
    kl_http_server_stop(&redir_srv);
    kl_internal_plat_thread_join(&redir_tid);
    kl_http_server_free(&redir_srv);

    kl_http_server_stop(&redir_srv2);
    kl_internal_plat_thread_join(&redir_tid2);
    kl_http_server_free(&redir_srv2);
    servers_started = 0;
}

/* ── Sync redirect tests ────────────────────────────────────────── */

#define TEST_TIMEOUT_MS 5000

UTEST(redirect, sync_301) {
    ensure_servers();

    KlAllocator a = kl_allocator_default();
    KlHttpClientConfig cfg = { .timeout_ms = TEST_TIMEOUT_MS };
    KlHttpClientResponse resp;

    ASSERT_EQ(kl_http_redirect_request(&a, &cfg, NULL, "GET", test_url("/redir301"),
                                   NULL, 0, NULL, 0, &resp), 0);
    ASSERT_EQ(resp.status, 200);
    ASSERT_TRUE(resp.body != NULL);
    ASSERT_EQ(resp.body_len, 3u);
    ASSERT_TRUE(memcmp(resp.body, "GET", 3) == 0);

    kl_http_client_response_free(&resp);
}

UTEST(redirect, sync_302_post_to_get) {
    ensure_servers();

    KlAllocator a = kl_allocator_default();
    KlHttpClientConfig cfg = { .timeout_ms = TEST_TIMEOUT_MS };
    KlHttpClientResponse resp;

    ASSERT_EQ(kl_http_redirect_request(&a, &cfg, NULL, "POST", test_url("/redir302"),
                                   NULL, 0, "data", 4, &resp), 0);
    ASSERT_EQ(resp.status, 200);
    ASSERT_TRUE(resp.body != NULL);
    ASSERT_EQ(resp.body_len, 3u);
    ASSERT_TRUE(memcmp(resp.body, "GET", 3) == 0);

    kl_http_client_response_free(&resp);
}

UTEST(redirect, sync_303) {
    ensure_servers();

    KlAllocator a = kl_allocator_default();
    KlHttpClientConfig cfg = { .timeout_ms = TEST_TIMEOUT_MS };
    KlHttpClientResponse resp;

    /* 303: PUT + body → GET (303 converts any non-GET/HEAD to GET) */
    ASSERT_EQ(kl_http_redirect_request(&a, &cfg, NULL, "PUT", test_url("/redir303"),
                                   NULL, 0, "data", 4, &resp), 0);
    ASSERT_EQ(resp.status, 200);
    ASSERT_TRUE(resp.body != NULL);
    ASSERT_EQ(resp.body_len, 3u);
    ASSERT_TRUE(memcmp(resp.body, "GET", 3) == 0);

    kl_http_client_response_free(&resp);
}

UTEST(redirect, sync_307_preserve) {
    ensure_servers();

    KlAllocator a = kl_allocator_default();
    KlHttpClientConfig cfg = { .timeout_ms = TEST_TIMEOUT_MS };
    KlHttpClientResponse resp;

    ASSERT_EQ(kl_http_redirect_request(&a, &cfg, NULL, "POST", test_url("/redir307"),
                                   NULL, 0, "hello", 5, &resp), 0);
    ASSERT_EQ(resp.status, 200);
    ASSERT_TRUE(resp.body != NULL);
    ASSERT_EQ(resp.body_len, 5u);
    ASSERT_TRUE(memcmp(resp.body, "hello", 5) == 0);

    kl_http_client_response_free(&resp);
}

UTEST(redirect, sync_308_preserve) {
    ensure_servers();

    KlAllocator a = kl_allocator_default();
    KlHttpClientConfig cfg = { .timeout_ms = TEST_TIMEOUT_MS };
    KlHttpClientResponse resp;

    ASSERT_EQ(kl_http_redirect_request(&a, &cfg, NULL, "POST", test_url("/redir308"),
                                   NULL, 0, "world", 5, &resp), 0);
    ASSERT_EQ(resp.status, 200);
    ASSERT_TRUE(resp.body != NULL);
    ASSERT_EQ(resp.body_len, 5u);
    ASSERT_TRUE(memcmp(resp.body, "world", 5) == 0);

    kl_http_client_response_free(&resp);
}

UTEST(redirect, sync_no_redirect) {
    ensure_servers();

    KlAllocator a = kl_allocator_default();
    KlHttpClientConfig cfg = { .timeout_ms = TEST_TIMEOUT_MS };
    KlHttpClientResponse resp;

    ASSERT_EQ(kl_http_redirect_request(&a, &cfg, NULL, "GET", test_url("/dest"),
                                   NULL, 0, NULL, 0, &resp), 0);
    ASSERT_EQ(resp.status, 200);
    ASSERT_TRUE(resp.body != NULL);
    ASSERT_EQ(resp.body_len, 3u);

    kl_http_client_response_free(&resp);
}

UTEST(redirect, sync_max_exceeded) {
    ensure_servers();

    KlAllocator a = kl_allocator_default();
    KlHttpClientConfig cfg = { .timeout_ms = TEST_TIMEOUT_MS };
    KlHttpRedirectConfig redir = { .max_redirects = 2 };
    KlHttpClientResponse resp;

    ASSERT_EQ(kl_http_redirect_request(&a, &cfg, &redir, "GET", test_url("/loop"),
                                   NULL, 0, NULL, 0, &resp), -1);
    ASSERT_EQ(resp.error, KL_ERR_REDIRECT_LOOP);
}

UTEST(redirect, sync_missing_location) {
    ensure_servers();

    KlAllocator a = kl_allocator_default();
    KlHttpClientConfig cfg = { .timeout_ms = TEST_TIMEOUT_MS };
    KlHttpClientResponse resp;

    ASSERT_EQ(kl_http_redirect_request(&a, &cfg, NULL, "GET", test_url("/no_location"),
                                   NULL, 0, NULL, 0, &resp), 0);
    ASSERT_EQ(resp.status, 301);

    kl_http_client_response_free(&resp);
}

UTEST(redirect, sync_relative_path) {
    ensure_servers();

    KlAllocator a = kl_allocator_default();
    KlHttpClientConfig cfg = { .timeout_ms = TEST_TIMEOUT_MS };
    KlHttpClientResponse resp;

    ASSERT_EQ(kl_http_redirect_request(&a, &cfg, NULL, "GET", test_url("/relative"),
                                   NULL, 0, NULL, 0, &resp), 0);
    ASSERT_EQ(resp.status, 200);
    ASSERT_TRUE(resp.body != NULL);
    ASSERT_EQ(resp.body_len, 3u);

    kl_http_client_response_free(&resp);
}

UTEST(redirect, sync_cross_origin_drops_auth) {
    ensure_servers();

    KlAllocator a = kl_allocator_default();
    KlHttpClientConfig cfg = { .timeout_ms = TEST_TIMEOUT_MS };
    KlHttpClientResponse resp;
    KlHttpClientHeader headers[] = {
        { "Authorization", "Bearer secret123" }
    };

    ASSERT_EQ(kl_http_redirect_request(&a, &cfg, NULL, "GET",
                                   test_url("/cross_origin"),
                                   headers, 1, NULL, 0, &resp), 0);
    ASSERT_EQ(resp.status, 200);
    ASSERT_TRUE(resp.body != NULL);
    ASSERT_EQ(resp.body_len, 4u);
    ASSERT_TRUE(memcmp(resp.body, "none", 4) == 0);

    kl_http_client_response_free(&resp);
}

/* A cross-origin redirect strips every credential the caller meant for the original host: before the
 * fix only Authorization was dropped, and the Cookie and Proxy-Authorization went to the new host. */
static const KlHttpClientHeader cred_headers[] = {
    { "Authorization", "Bearer secret123" },
    { "Cookie", "session=secret456" },
    { "Proxy-Authorization", "Basic c2VjcmV0" },
};

UTEST(redirect, sync_cross_origin_drops_all_credentials) {
    ensure_servers();
    KlAllocator a = kl_allocator_default();
    KlHttpClientConfig cfg = { .timeout_ms = TEST_TIMEOUT_MS };
    KlHttpClientResponse resp;
    ASSERT_EQ(kl_http_redirect_request(&a, &cfg, NULL, "GET", test_url("/cross_origin_creds"),
                                       cred_headers, 3, NULL, 0, &resp), 0);
    ASSERT_EQ(resp.status, 200);
    ASSERT_EQ(resp.body_len, 5u);
    ASSERT_TRUE(memcmp(resp.body, "0 0 0", 5) == 0);
    kl_http_client_response_free(&resp);
}

/* Same origin: nothing is stripped (the filter is not simply dropping these headers always). */
UTEST(redirect, sync_same_origin_keeps_credentials) {
    ensure_servers();
    KlAllocator a = kl_allocator_default();
    KlHttpClientConfig cfg = { .timeout_ms = TEST_TIMEOUT_MS };
    KlHttpClientResponse resp;
    ASSERT_EQ(kl_http_redirect_request(&a, &cfg, NULL, "GET", test_url("/same_origin_creds"),
                                       cred_headers, 3, NULL, 0, &resp), 0);
    ASSERT_EQ(resp.status, 200);
    ASSERT_EQ(resp.body_len, 5u);
    ASSERT_TRUE(memcmp(resp.body, "1 1 1", 5) == 0);
    kl_http_client_response_free(&resp);
}

UTEST(redirect, sync_null_args) {
    KlHttpClientResponse resp;
    ASSERT_EQ(kl_http_redirect_request(NULL, NULL, NULL, "GET", "http://x",
                                   NULL, 0, NULL, 0, &resp), -1);
}

/* Every refusal leaves *resp zeroed with its error set, as the plain client's do, and the redirect
 * API checks the header arguments as the client does instead of truncating or skipping them. */
UTEST(redirect, sync_bad_args_set_resp_error) {
    KlAllocator a = kl_allocator_default();
    KlHttpClientResponse resp;
    static KlHttpClientHeader many[KL_HTTP_CLIENT_MAX_REQ_HEADERS + 1];
    for (int i = 0; i < KL_HTTP_CLIENT_MAX_REQ_HEADERS + 1; i++) {
        many[i].name = "X-H";
        many[i].value = "v";
    }
    static char long_url[KL_URL_MAX + 16];
    memcpy(long_url, "http://127.0.0.1:1/", 19);
    memset(long_url + 19, 'a', sizeof long_url - 20);
    long_url[sizeof long_url - 1] = '\0';

    memset(&resp, 0xAB, sizeof resp);
    ASSERT_EQ(kl_http_redirect_request(NULL, NULL, NULL, "GET", "http://127.0.0.1:1/",
                                       NULL, 0, NULL, 0, &resp), -1);
    ASSERT_EQ(resp.error, KL_ERR_INVALID_ARG);
    ASSERT_TRUE(resp.headers == NULL && resp.body == NULL);

    memset(&resp, 0xAB, sizeof resp);
    ASSERT_EQ(kl_http_redirect_request(&a, NULL, NULL, "GET", "http://127.0.0.1:1/",
                                       NULL, -1, NULL, 0, &resp), -1);
    ASSERT_EQ(resp.error, KL_ERR_INVALID_ARG);

    memset(&resp, 0xAB, sizeof resp);
    ASSERT_EQ(kl_http_redirect_request(&a, NULL, NULL, "GET", "http://127.0.0.1:1/",
                                       many, KL_HTTP_CLIENT_MAX_REQ_HEADERS + 1, NULL, 0, &resp), -1);
    ASSERT_EQ(resp.error, KL_ERR_INVALID_ARG);

    memset(&resp, 0xAB, sizeof resp);
    ASSERT_EQ(kl_http_redirect_request(&a, NULL, NULL, "GET", long_url,
                                       NULL, 0, NULL, 0, &resp), -1);
    ASSERT_EQ(resp.error, KL_ERR_URL);

    memset(&resp, 0xAB, sizeof resp);
    ASSERT_EQ(kl_http_redirect_request(&a, NULL, NULL, "AVERYLONGMETHODNAME", "http://127.0.0.1:1/",
                                       NULL, 0, NULL, 0, &resp), -1);
    ASSERT_EQ(resp.error, KL_ERR_INVALID_ARG);

    memset(&resp, 0xAB, sizeof resp);
    ASSERT_EQ(kl_http_redirect_request_pooled(NULL, &a, NULL, NULL, "GET", "http://127.0.0.1:1/",
                                              NULL, 0, NULL, 0, &resp), -1);
    ASSERT_EQ(resp.error, KL_ERR_INVALID_ARG);
}

UTEST(redirect, async_bad_header_args_refused) {
    KlAllocator a = kl_allocator_default();
    KlEventCtx ev;
    ASSERT_EQ(kl_event_ctx_init(&ev, &a), 0);
    static KlHttpClientHeader many[KL_HTTP_CLIENT_MAX_REQ_HEADERS + 1];
    for (int i = 0; i < KL_HTTP_CLIENT_MAX_REQ_HEADERS + 1; i++) {
        many[i].name = "X-H";
        many[i].value = "v";
    }
    KlHttpRedirectClient *r1 = kl_http_redirect_start(&ev, &a, NULL, NULL, "GET",
                                                      "http://127.0.0.1:1/", NULL, 1, NULL, 0,
                                                      NULL, NULL);
    KlHttpRedirectClient *r2 = kl_http_redirect_start(&ev, &a, NULL, NULL, "GET",
                                                      "http://127.0.0.1:1/", many,
                                                      KL_HTTP_CLIENT_MAX_REQ_HEADERS + 1, NULL, 0,
                                                      NULL, NULL);
    KlHttpRedirectClient *r3 = kl_http_redirect_start(&ev, &a, NULL, NULL, "GET",
                                                      "http://127.0.0.1:1/", NULL, -1, NULL, 0,
                                                      NULL, NULL);
    kl_http_redirect_free(r1);
    kl_http_redirect_free(r2);
    kl_http_redirect_free(r3);
    kl_event_ctx_free(&ev);
    ASSERT_TRUE(r1 == NULL);
    ASSERT_TRUE(r2 == NULL);
    ASSERT_TRUE(r3 == NULL);
}

UTEST(redirect, sync_pooled) {
    ensure_servers();

    KlAllocator a = kl_allocator_default();
    KlHttpClientConfig cfg = { .timeout_ms = TEST_TIMEOUT_MS };
    KlHttpClientPool pool;
    ASSERT_EQ(kl_http_client_pool_init(&pool, NULL, &a, NULL), 0);
    KlHttpClientResponse resp;

    ASSERT_EQ(kl_http_redirect_request_pooled(&pool, &a, &cfg, NULL, "GET",
                                          test_url("/redir301"),
                                          NULL, 0, NULL, 0, &resp), 0);
    ASSERT_EQ(resp.status, 200);

    kl_http_client_response_free(&resp);
    kl_http_client_pool_free(&pool);
}

UTEST(redirect, sync_chain) {
    ensure_servers();

    KlAllocator a = kl_allocator_default();
    KlHttpClientConfig cfg = { .timeout_ms = TEST_TIMEOUT_MS };
    KlHttpClientResponse resp;

    /* /chain → 301 → /redir302 → 302 → /dest → 200 */
    ASSERT_EQ(kl_http_redirect_request(&a, &cfg, NULL, "GET", test_url("/chain"),
                                   NULL, 0, NULL, 0, &resp), 0);
    ASSERT_EQ(resp.status, 200);
    ASSERT_TRUE(resp.body != NULL);
    ASSERT_EQ(resp.body_len, 3u);

    kl_http_client_response_free(&resp);
}

/* ── Async redirect tests ───────────────────────────────────────── */

typedef struct {
    int    done;
    int    error;
    int    status;
    char   body[512];
    size_t body_len;
    KlError last_error;
} AsyncRedirCtx;

static void async_redir_done(KlHttpRedirectClient *rc, void *user_data) {
    AsyncRedirCtx *ctx = user_data;
    ctx->error = kl_http_redirect_error(rc);
    ctx->last_error = kl_http_redirect_last_error(rc);
    if (ctx->error == 0) {
        const KlHttpClientResponse *resp = kl_http_redirect_response(rc);
        if (resp) {
            ctx->status = resp->status;
            if (resp->body && resp->body_len > 0) {
                size_t n = resp->body_len < sizeof(ctx->body) - 1
                         ? resp->body_len : sizeof(ctx->body) - 1;
                memcpy(ctx->body, resp->body, n);
                ctx->body[n] = '\0';
                ctx->body_len = n;
            }
        }
    }
    ctx->done = 1;
}

static int run_until_done(KlEventCtx *ev, AsyncRedirCtx *ctx, int timeout_ms) {
    int elapsed = 0;
    while (!ctx->done && elapsed < timeout_ms) {
        int n = kl_event_ctx_run(ev, 16, 50);
        if (n < 0) return -1;
        elapsed += 50;
    }
    return ctx->done ? 0 : -1;
}

UTEST(redirect, async_301) {
    ensure_servers();

    KlAllocator a = kl_allocator_default();
    KlEventCtx ev;
    ASSERT_EQ(kl_event_ctx_init(&ev, &a), 0);
    KlHttpClientConfig cfg = { .timeout_ms = TEST_TIMEOUT_MS };

    AsyncRedirCtx ctx;
    memset(&ctx, 0, sizeof(ctx));

    KlHttpRedirectClient *rc = kl_http_redirect_start(&ev, &a, &cfg, NULL,
                                             "GET", test_url("/redir301"),
                                             NULL, 0, NULL, 0,
                                             async_redir_done, &ctx);
    ASSERT_TRUE(rc != NULL);

    ASSERT_EQ(run_until_done(&ev, &ctx, TEST_TIMEOUT_MS), 0);
    ASSERT_TRUE(ctx.done);
    ASSERT_EQ(ctx.error, 0);
    ASSERT_EQ(ctx.status, 200);
    ASSERT_EQ(ctx.body_len, 3u);
    ASSERT_TRUE(memcmp(ctx.body, "GET", 3) == 0);

    kl_http_redirect_free(rc);
    kl_event_ctx_free(&ev);
}

UTEST(redirect, async_chain_outlives_the_callers_config) {
    /* The config is the caller's argument, not an object it must keep alive:
     * hops after the first start on later loop turns, when a config kept on
     * the caller's stack is gone. Scribble over it right after the start; the
     * chain must still complete. */
    ensure_servers();

    KlAllocator a = kl_allocator_default();
    KlEventCtx ev;
    ASSERT_EQ(kl_event_ctx_init(&ev, &a), 0);
    KlHttpClientConfig *cfg = malloc(sizeof *cfg);
    ASSERT_TRUE(cfg != NULL);
    memset(cfg, 0, sizeof *cfg);
    cfg->timeout_ms = TEST_TIMEOUT_MS;

    AsyncRedirCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    KlHttpRedirectClient *rc = kl_http_redirect_start(&ev, &a, cfg, NULL,
                                                      "GET", test_url("/chain"),
                                                      NULL, 0, NULL, 0,
                                                      async_redir_done, &ctx);
    ASSERT_TRUE(rc != NULL);
    memset(cfg, 0xA5, sizeof *cfg);   /* the caller's copy is now garbage */
    free(cfg);

    ASSERT_EQ(run_until_done(&ev, &ctx, TEST_TIMEOUT_MS), 0);
    ASSERT_TRUE(ctx.done);
    ASSERT_EQ(ctx.error, 0);
    ASSERT_EQ(ctx.status, 200);

    kl_http_redirect_free(rc);
    kl_event_ctx_free(&ev);
}

UTEST(redirect, async_chain) {
    ensure_servers();

    KlAllocator a = kl_allocator_default();
    KlEventCtx ev;
    ASSERT_EQ(kl_event_ctx_init(&ev, &a), 0);
    KlHttpClientConfig cfg = { .timeout_ms = TEST_TIMEOUT_MS };

    AsyncRedirCtx ctx;
    memset(&ctx, 0, sizeof(ctx));

    KlHttpRedirectClient *rc = kl_http_redirect_start(&ev, &a, &cfg, NULL,
                                             "GET", test_url("/chain"),
                                             NULL, 0, NULL, 0,
                                             async_redir_done, &ctx);
    ASSERT_TRUE(rc != NULL);

    ASSERT_EQ(run_until_done(&ev, &ctx, TEST_TIMEOUT_MS), 0);
    ASSERT_TRUE(ctx.done);
    ASSERT_EQ(ctx.error, 0);
    ASSERT_EQ(ctx.status, 200);

    kl_http_redirect_free(rc);
    kl_event_ctx_free(&ev);
}

UTEST(redirect, async_max_exceeded) {
    ensure_servers();

    KlAllocator a = kl_allocator_default();
    KlEventCtx ev;
    ASSERT_EQ(kl_event_ctx_init(&ev, &a), 0);
    KlHttpClientConfig cfg = { .timeout_ms = TEST_TIMEOUT_MS };
    KlHttpRedirectConfig redir = { .max_redirects = 2 };

    AsyncRedirCtx ctx;
    memset(&ctx, 0, sizeof(ctx));

    KlHttpRedirectClient *rc = kl_http_redirect_start(&ev, &a, &cfg, &redir,
                                             "GET", test_url("/loop"),
                                             NULL, 0, NULL, 0,
                                             async_redir_done, &ctx);
    ASSERT_TRUE(rc != NULL);

    ASSERT_EQ(run_until_done(&ev, &ctx, TEST_TIMEOUT_MS), 0);
    ASSERT_TRUE(ctx.done);
    ASSERT_NE(ctx.error, 0);
    ASSERT_EQ(ctx.last_error, KL_ERR_REDIRECT_LOOP);

    kl_http_redirect_free(rc);
    kl_event_ctx_free(&ev);
}

UTEST(redirect, async_pooled) {
    ensure_servers();

    KlAllocator a = kl_allocator_default();
    KlEventCtx ev;
    ASSERT_EQ(kl_event_ctx_init(&ev, &a), 0);
    KlHttpClientConfig cfg = { .timeout_ms = TEST_TIMEOUT_MS };

    KlHttpClientPool pool;
    ASSERT_EQ(kl_http_client_pool_init(&pool, NULL, &a, &ev), 0);

    AsyncRedirCtx ctx;
    memset(&ctx, 0, sizeof(ctx));

    KlHttpRedirectClient *rc = kl_http_redirect_start_pooled(&pool, &ev, &a, &cfg, NULL,
                                                    "GET", test_url("/redir301"),
                                                    NULL, 0, NULL, 0,
                                                    async_redir_done, &ctx);
    ASSERT_TRUE(rc != NULL);

    int elapsed = 0;
    while (!ctx.done && elapsed < TEST_TIMEOUT_MS) {
        kl_event_ctx_run(&ev, 16, 50);
        kl_timer_fire(&ev);
        elapsed += 50;
    }

    ASSERT_TRUE(ctx.done);
    ASSERT_EQ(ctx.error, 0);
    ASSERT_EQ(ctx.status, 200);

    kl_http_redirect_free(rc);
    kl_http_client_pool_free(&pool);
    kl_event_ctx_free(&ev);
}

UTEST(redirect, async_cancel) {
    ensure_servers();

    KlAllocator a = kl_allocator_default();
    KlEventCtx ev;
    ASSERT_EQ(kl_event_ctx_init(&ev, &a), 0);
    KlHttpClientConfig cfg = { .timeout_ms = TEST_TIMEOUT_MS };

    KlHttpRedirectClient *rc = kl_http_redirect_start(&ev, &a, &cfg, NULL,
                                             "GET", test_url("/loop"),
                                             NULL, 0, NULL, 0,
                                             async_redir_done, NULL);
    ASSERT_TRUE(rc != NULL);

    kl_http_redirect_cancel(rc);
    ASSERT_NE(kl_http_redirect_error(rc), 0);

    kl_http_redirect_free(rc);
    kl_event_ctx_free(&ev);
}

UTEST(redirect, async_null_args) {
    ASSERT_TRUE(kl_http_redirect_start(NULL, NULL, NULL, NULL,
                                   "GET", "http://x",
                                   NULL, 0, NULL, 0,
                                   NULL, NULL) == NULL);
}

/* ── on_redirect: the caller's per-hop policy ──────────────────────── */

typedef struct {
    int  calls;
    int  verdict;          /* returned to Keel: 0 follow, else refuse */
    char seen[256];        /* the last URL the hook was shown */
} HookCtx;

static int hook_check(const char *next_url, void *user_data)
{
    HookCtx *h = user_data;
    h->calls++;
    snprintf(h->seen, sizeof(h->seen), "%s", next_url);
    return h->verdict;
}

UTEST(redirect, sync_hook_sees_each_hop_and_can_allow) {
    ensure_servers();
    KlAllocator a = kl_allocator_default();
    KlHttpClientConfig cfg = { .timeout_ms = TEST_TIMEOUT_MS };
    HookCtx h = { 0 };
    KlHttpRedirectConfig redir = { .on_redirect = hook_check, .on_redirect_data = &h };
    KlHttpClientResponse resp;

    ASSERT_EQ(kl_http_redirect_request(&a, &cfg, &redir, "GET", test_url("/redir301"),
                                       NULL, 0, NULL, 0, &resp), 0);
    ASSERT_EQ(resp.status, 200);
    ASSERT_EQ(h.calls, 1);
    char want[128];
    snprintf(want, sizeof(want), "http://127.0.0.1:%d/dest", redir_port);
    ASSERT_STREQ(h.seen, want);
    kl_http_client_response_free(&resp);
}

UTEST(redirect, sync_hook_refusal_ends_the_request) {
    /* An allowed first host must not be able to send the client anywhere:
     * a refused hop is never requested, and no 3xx comes back as if final. */
    ensure_servers();
    KlAllocator a = kl_allocator_default();
    KlHttpClientConfig cfg = { .timeout_ms = TEST_TIMEOUT_MS };
    HookCtx h = { .verdict = 1 };
    KlHttpRedirectConfig redir = { .on_redirect = hook_check, .on_redirect_data = &h };
    KlHttpClientResponse resp;

    ASSERT_EQ(kl_http_redirect_request(&a, &cfg, &redir, "GET", test_url("/redir302"),
                                       NULL, 0, NULL, 0, &resp), -1);
    ASSERT_EQ(resp.error, KL_ERR_REDIRECT_REFUSED);
    ASSERT_EQ(resp.status, 0);
    ASSERT_TRUE(resp.body == NULL);
    ASSERT_EQ(h.calls, 1);
    ASSERT_STREQ(kl_strerror(KL_ERR_REDIRECT_REFUSED), "redirect refused");
}

UTEST(redirect, sync_pooled_hook_refusal) {
    ensure_servers();
    KlAllocator a = kl_allocator_default();
    KlHttpClientConfig cfg = { .timeout_ms = TEST_TIMEOUT_MS };
    KlHttpClientPool pool;
    ASSERT_EQ(kl_http_client_pool_init(&pool, NULL, &a, NULL), 0);
    HookCtx h = { .verdict = 1 };
    KlHttpRedirectConfig redir = { .on_redirect = hook_check, .on_redirect_data = &h };
    KlHttpClientResponse resp;

    ASSERT_EQ(kl_http_redirect_request_pooled(&pool, &a, &cfg, &redir, "GET",
                                              test_url("/chain"), NULL, 0, NULL, 0,
                                              &resp), -1);
    ASSERT_EQ(resp.error, KL_ERR_REDIRECT_REFUSED);
    ASSERT_EQ(h.calls, 1);   /* stopped at the FIRST hop of the chain */
    kl_http_client_pool_free(&pool);
}

UTEST(redirect, async_hook_refusal_ends_the_request) {
    ensure_servers();
    KlAllocator a = kl_allocator_default();
    KlEventCtx ev;
    ASSERT_EQ(kl_event_ctx_init(&ev, &a), 0);
    KlHttpClientConfig cfg = { .timeout_ms = TEST_TIMEOUT_MS };
    HookCtx h = { .verdict = 1 };
    KlHttpRedirectConfig redir = { .on_redirect = hook_check, .on_redirect_data = &h };

    AsyncRedirCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    KlHttpRedirectClient *rc = kl_http_redirect_start(&ev, &a, &cfg, &redir,
                                                      "GET", test_url("/redir301"),
                                                      NULL, 0, NULL, 0,
                                                      async_redir_done, &ctx);
    ASSERT_TRUE(rc != NULL);
    ASSERT_EQ(run_until_done(&ev, &ctx, TEST_TIMEOUT_MS), 0);
    ASSERT_TRUE(ctx.done);
    ASSERT_NE(ctx.error, 0);
    ASSERT_EQ(ctx.last_error, KL_ERR_REDIRECT_REFUSED);
    ASSERT_TRUE(kl_http_redirect_response(rc) == NULL);
    ASSERT_EQ(h.calls, 1);

    kl_http_redirect_free(rc);
    kl_event_ctx_free(&ev);
}

UTEST(redirect, async_hook_allows_a_chain) {
    ensure_servers();
    KlAllocator a = kl_allocator_default();
    KlEventCtx ev;
    ASSERT_EQ(kl_event_ctx_init(&ev, &a), 0);
    KlHttpClientConfig cfg = { .timeout_ms = TEST_TIMEOUT_MS };
    HookCtx h = { 0 };
    KlHttpRedirectConfig redir = { .on_redirect = hook_check, .on_redirect_data = &h };

    AsyncRedirCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    KlHttpRedirectClient *rc = kl_http_redirect_start(&ev, &a, &cfg, &redir,
                                                      "GET", test_url("/chain"),
                                                      NULL, 0, NULL, 0,
                                                      async_redir_done, &ctx);
    ASSERT_TRUE(rc != NULL);
    ASSERT_EQ(run_until_done(&ev, &ctx, TEST_TIMEOUT_MS), 0);
    ASSERT_EQ(ctx.error, 0);
    ASSERT_EQ(ctx.status, 200);
    ASSERT_GE(h.calls, 2);   /* every hop of the chain was shown */

    kl_http_redirect_free(rc);
    kl_event_ctx_free(&ev);
}

UTEST(redirect, free_null) {
    kl_http_redirect_free(NULL);
    ASSERT_TRUE(1);
}

UTEST(redirect, cancel_null) {
    kl_http_redirect_cancel(NULL);
    ASSERT_TRUE(1);
}

/* ── Main with atexit cleanup ────────────────────────────────────── */

UTEST_STATE();

int main(int argc, const char *const argv[]) {
    atexit(cleanup_servers);
    return utest_main(argc, argv);
}
