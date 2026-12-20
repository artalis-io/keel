#include "utest.h"
#include <keel/error.h>
#include <keel/http_server.h>
#include <keel/http_client.h>
#include <limits.h>
#include <string.h>
#include "net_compat.h"
#include "platform_socket.h"   /* kl_internal_plat_socket_runtime_init: this test calls socket() itself */

/* ── kl_strerror ─────────────────────────────────────────────────── */

UTEST(error, strerror_valid_codes) {
    for (int i = 0; i < KL_ERR__COUNT; i++) {
        const char *msg = kl_strerror((KlError)i);
        ASSERT_TRUE(msg != NULL);
        ASSERT_TRUE(strlen(msg) > 0);
    }
}

UTEST(error, strerror_none) {
    ASSERT_STREQ(kl_strerror(KL_ERR_NONE), "no error");
}

UTEST(error, strerror_specific) {
    ASSERT_STREQ(kl_strerror(KL_ERR_ALLOC), "memory allocation failed");
    ASSERT_STREQ(kl_strerror(KL_ERR_BIND), "bind failed");
    ASSERT_STREQ(kl_strerror(KL_ERR_DNS), "DNS resolution failed");
    ASSERT_STREQ(kl_strerror(KL_ERR_TLS_HANDSHAKE), "TLS handshake failed");
}

UTEST(error, strerror_out_of_range) {
    ASSERT_STREQ(kl_strerror((KlError)-1), "unknown error");
    ASSERT_STREQ(kl_strerror(KL_ERR__COUNT), "unknown error");
    ASSERT_STREQ(kl_strerror((KlError)9999), "unknown error");
}

/* ── KlHttpServer.last_error ─────────────────────────────────────────── */

UTEST(error, server_init_success) {
    KlHttpServer s;
    KlHttpServerConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.port = 0;  /* unused: we won't run */
    ASSERT_EQ(kl_http_server_init(&s, &cfg), 0);
    ASSERT_EQ(s.last_error, KL_ERR_NONE);
    kl_http_server_free(&s);
}

UTEST(error, server_init_null) {
    KlHttpServer s;
    memset(&s, 0, sizeof(s));
    ASSERT_EQ(kl_http_server_init(&s, NULL), -1);
    ASSERT_EQ(s.last_error, KL_ERR_INVALID_ARG);
}

UTEST(error, server_run_bind_in_use) {
    /* Occupy a port. The raw socket() below runs before any Keel socket call, so it states the PAL
     * socket-runtime invariant itself (Winsock is started lazily, never implicitly). */
    ASSERT_EQ(kl_internal_plat_socket_runtime_init(), 0);
    KlSocketHandle sock = (KlSocketHandle)socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_TRUE(kl_handle_valid(sock));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;  /* kernel picks a free port */
    ASSERT_EQ(bind(sock, (struct sockaddr *)&addr, sizeof(addr)), 0);
    ASSERT_EQ(listen(sock, 1), 0);

    /* Find out which port the kernel picked */
    socklen_t len = sizeof(addr);
    ASSERT_EQ(getsockname(sock, (struct sockaddr *)&addr, &len), 0);
    int port = ntohs(addr.sin_port);

    /* Try to bind keel on the same port */
    KlHttpServer s;
    KlHttpServerConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.port = port;
    cfg.bind_addr = "127.0.0.1";
    ASSERT_EQ(kl_http_server_init(&s, &cfg), 0);
    ASSERT_EQ(kl_http_server_run(&s), -1);
    ASSERT_EQ(s.last_error, KL_ERR_BIND);

    kl_http_server_free(&s);
    kl_test_closesock((int)sock);   /* harness helper takes int by convention */
}

/* ── KlHttpClientResponse.error (sync) ──────────────────────────────── */

UTEST(error, sync_client_bad_url) {
    KlAllocator alloc = kl_allocator_default();
    KlHttpClientResponse resp;
    int rc = kl_http_client_request(&alloc, NULL, "GET", "not-a-url",
                                NULL, 0, NULL, 0, &resp);
    ASSERT_EQ(rc, -1);
    ASSERT_EQ(resp.error, KL_ERR_URL);
}

UTEST(error, sync_client_https_no_tls) {
    KlAllocator alloc = kl_allocator_default();
    KlHttpClientResponse resp;
    int rc = kl_http_client_request(&alloc, NULL, "GET", "https://example.com",
                                NULL, 0, NULL, 0, &resp);
    ASSERT_EQ(rc, -1);
    ASSERT_EQ(resp.error, KL_ERR_URL);
}

UTEST(error, sync_client_dns_fail) {
    KlAllocator alloc = kl_allocator_default();
    KlHttpClientConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.timeout_ms = 1000;
    KlHttpClientResponse resp;
    int rc = kl_http_client_request(&alloc, &cfg, "GET",
                                "http://this-host-does-not-exist.invalid/",
                                NULL, 0, NULL, 0, &resp);
    ASSERT_EQ(rc, -1);
    ASSERT_EQ(resp.error, KL_ERR_DNS);
}

UTEST(error, sync_client_connect_refused) {
    KlAllocator alloc = kl_allocator_default();
    KlHttpClientConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.timeout_ms = 1000;
    KlHttpClientResponse resp;
    /* Port 1 is unlikely to have anything listening */
    int rc = kl_http_client_request(&alloc, &cfg, "GET",
                                "http://127.0.0.1:1/",
                                NULL, 0, NULL, 0, &resp);
    ASSERT_EQ(rc, -1);
    ASSERT_TRUE(resp.error == KL_ERR_CONNECT || resp.error == KL_ERR_TIMEOUT);
}

UTEST_MAIN();
