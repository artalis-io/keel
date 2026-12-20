#include "utest.h"
#include <keel/keel.h>
#include "mock_tls.h"   /* shared completion-capable identity TLS mock */
#include "server_stats_probe.h"   /* loop-owned state (the listen fd), read on the loop */
#include "completion.h"      /* KlCompletionOps, kl_comp_ops_builtin: the recording provider */
#include "event_builtin.h"   /* the compiled-in backend's ops, forwarded by that provider */
#include "event_caps.h"      /* kl_internal_event_caps: whether the compiled-in backend is a completion one */
#include "completion_io.h"    /* kl_internal_comp_post_connect: the posted-connect cases */
#include "watcher_internal.h" /* kl_internal_watcher_add_detached: the connect's watcher */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <grp.h>
#include <pwd.h>

/* Peer-credential capture (set inside the handler). */
static KlPeerCred g_captured_cred;
static int        g_cred_rc = -2;
static char       g_captured_label[256];
static int        g_label_rc = -2;
static int        g_addr_rc = -2;

static void unix_handle_whoami(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    char ip[64];
    uint16_t port = 0;
    g_cred_rc = kl_http_request_peer_cred(req, &g_captured_cred);
    g_label_rc = kl_http_request_peer_label(req, g_captured_label,
                                       sizeof(g_captured_label));
    g_addr_rc = kl_http_request_peer_addr(req, ip, sizeof(ip), &port);
    kl_http_response_json(res, 200, "{\"ok\":true}", 11);
}

/* WS server-side peer-cred capture (set in on_open, post-upgrade). */
static KlPeerCred g_ws_srv_cred;
static int        g_ws_srv_cred_rc = -2;

static void ws_srv_on_open(KlWsServerConn *ws, void *ctx) {
    (void)ctx;
    g_ws_srv_cred_rc = kl_ws_server_peer_cred(ws, &g_ws_srv_cred);
}

/* Percent-encode a socket path for an http+unix:// URL (encode everything
 * that is not an RFC 3986 unreserved character). */
static void pct_encode_path(const char *src, char *dst, size_t dstsz) {
    static const char *hex = "0123456789ABCDEF";
    size_t di = 0;
    for (size_t i = 0; src[i] && di + 4 < dstsz; i++) {
        unsigned char c = (unsigned char)src[i];
        int unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                         (c >= '0' && c <= '9') ||
                         c == '-' || c == '_' || c == '.' || c == '~';
        if (unreserved) {
            dst[di++] = (char)c;
        } else {
            dst[di++] = '%';
            dst[di++] = hex[c >> 4];
            dst[di++] = hex[c & 0xF];
        }
    }
    dst[di] = '\0';
}

/* Minimal async-client harness. */
typedef struct {
    int    done;
    int    error;
    int    status;
    char   body[256];
    size_t body_len;
} UnixAsyncCtx;

static void unix_async_done(KlHttpClient *client, void *user_data) {
    UnixAsyncCtx *ctx = user_data;
    ctx->error = kl_http_client_error(client);
    if (ctx->error == 0) {
        const KlHttpClientResponse *resp = kl_http_client_response(client);
        if (resp) {
            ctx->status = resp->status;
            if (resp->body && resp->body_len > 0) {
                size_t n = resp->body_len < sizeof(ctx->body) - 1
                         ? resp->body_len : sizeof(ctx->body) - 1;
                memcpy(ctx->body, resp->body, n);
                ctx->body_len = n;
            }
        }
    }
    ctx->done = 1;
}

static int unix_run_until_done(KlEventCtx *ev, UnixAsyncCtx *ctx, int timeout_ms) {
    int elapsed = 0;
    while (!ctx->done && elapsed < timeout_ms) {
        if (kl_event_ctx_run(ev, 16, 50) < 0) return -1;
        elapsed += 50;
    }
    return ctx->done ? 0 : -1;
}

static void unix_handle_hello(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req;
    (void)ctx;
    kl_http_response_json(res, 200, "{\"ok\":true}", 11);
}

static void *unix_server_thread(void *arg) {
    kl_http_server_run((KlHttpServer *)arg);
    return NULL;
}

/* 302 → relative /hello (redirect-over-unix). */
static void unix_handle_redirect(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_status(res, 302);
    kl_http_response_header(res, "Location", "/hello");
    kl_http_response_body_borrow(res, "moved", 5);
}

/* WebSocket echo callbacks (server side). */
static void ws_srv_on_message(KlWsServerConn *ws, const char *data, size_t len,
                              int is_binary, void *ctx) {
    (void)is_binary; (void)ctx;
    kl_ws_server_send_text(ws, data, len);
}

/* WebSocket client context. */
typedef struct {
    int  open;
    int  got_msg;
    int  closed;
    char msg[128];
    size_t msg_len;
} WsCliCtx;

static void ws_cli_on_open(KlWsClientConn *ws, void *ud) {
    WsCliCtx *c = ud;
    c->open = 1;
    kl_ws_client_send_text(ws, "ping", 4);
}
static void ws_cli_on_message(KlWsClientConn *ws, const char *data, size_t len,
                              int is_binary, void *ud) {
    (void)ws; (void)is_binary;
    WsCliCtx *c = ud;
    size_t n = len < sizeof(c->msg) - 1 ? len : sizeof(c->msg) - 1;
    memcpy(c->msg, data, n);
    c->msg[n] = '\0';
    c->msg_len = n;
    c->got_msg = 1;
}
static void ws_cli_on_close(KlWsClientConn *ws, uint16_t code, const char *r,
                            size_t rlen, void *ud) {
    (void)ws; (void)code; (void)r; (void)rlen;
    ((WsCliCtx *)ud)->closed = 1;
}

/* Passthrough TLS: routes I/O through the KlTls vtable without encryption, so the full
 * https+unix code path (handshake state, SNI, TLS read/write) is exercised without a real
 * crypto backend. The mock is the shared tests/mock_tls.h (mock_tls_create), which implements
 * the completion-mode ops (feed_input/drain_output) too, so tls_over_https_unix runs over the
 * completion backend as well as readiness. */

static void test_sock_path(char *buf, size_t buflen, const char *name) {
    snprintf(buf, buflen, "./keel-%ld-%s.sock", (long)getpid(), name);
}

static socklen_t unix_addr(struct sockaddr_un *addr, const char *path) {
    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
    size_t path_len = strlen(path);
    if (path_len >= sizeof(addr->sun_path))
        return 0;
    memcpy(addr->sun_path, path, path_len + 1);
    return (socklen_t)(offsetof(struct sockaddr_un, sun_path) + path_len + 1);
}

static int create_bound_unix_socket(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;

    struct sockaddr_un addr;
    socklen_t addr_len = unix_addr(&addr, path);
    if (addr_len == 0 || bind(fd, (struct sockaddr *)&addr, addr_len) < 0) {
        close(fd);
        return -1;
    }

    return fd;
}

static int connect_unix_retry(const char *path, int attempts) {
    for (int i = 0; i < attempts; i++) {
        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0)
            return -1;

        struct sockaddr_un addr;
        socklen_t addr_len = unix_addr(&addr, path);
        if (addr_len == 0) {
            close(fd);
            return -1;
        }

        if (connect(fd, (struct sockaddr *)&addr, addr_len) == 0)
            return fd;

        close(fd);
        usleep(10000);
    }
    return -1;
}

static ssize_t read_unix_response(int fd, char *buf, size_t buflen) {
    ssize_t total = 0;
    struct pollfd pfd = { .fd = fd, .events = POLLIN };

    while (total < (ssize_t)buflen - 1) {
        int pr = poll(&pfd, 1, 2000);
        if (pr <= 0)
            break;
        ssize_t n = read(fd, buf + total, buflen - (size_t)total - 1);
        if (n <= 0)
            break;
        total += n;
    }
    buf[total] = '\0';
    return total;
}

UTEST(unix_socket, serves_http_over_unix_stream_socket) {
    char path[108];
    test_sock_path(path, sizeof(path), "serve");
    unlink(path);

    KlHttpServer srv;
    KlHttpServerConfig cfg = {
        .unix_socket_path = path,
        .unix_socket_unlink = 1,
        .max_connections = 8,
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    ASSERT_EQ(srv.config.transport, KL_HTTP_SERVER_TRANSPORT_UNIX);
    kl_http_server_route(&srv, "GET", "/hello", unix_handle_hello, NULL, NULL);

    pthread_t tid;
    ASSERT_EQ(0, pthread_create(&tid, NULL, unix_server_thread, &srv));

    int fd = connect_unix_retry(path, 200);
    ASSERT_TRUE(fd >= 0);

    const char *req =
        "GET /hello HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Connection: close\r\n"
        "\r\n";
    ASSERT_EQ((ssize_t)strlen(req), write(fd, req, strlen(req)));

    char buf[1024];
    ssize_t n = read_unix_response(fd, buf, sizeof(buf));
    ASSERT_TRUE(n > 0);
    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);
    ASSERT_TRUE(strstr(buf, "{\"ok\":true}") != NULL);
    close(fd);

    kl_http_server_stop(&srv);
    pthread_join(tid, NULL);
    kl_http_server_free(&srv);
    ASSERT_NE(0, access(path, F_OK));
}

UTEST(unix_socket, existing_path_fails_without_unlink) {
    char path[108];
    test_sock_path(path, sizeof(path), "stale");
    unlink(path);

    FILE *f = fopen(path, "w");
    ASSERT_TRUE(f != NULL);
    fclose(f);

    KlHttpServer srv;
    KlHttpServerConfig cfg = {
        .transport = KL_HTTP_SERVER_TRANSPORT_UNIX,
        .unix_socket_path = path,
        .unix_socket_unlink = 0,
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    ASSERT_EQ(-1, kl_http_server_run(&srv));
    ASSERT_EQ(srv.last_error, KL_ERR_BIND);
    kl_http_server_free(&srv);

    unlink(path);
}

UTEST(unix_socket, unlink_option_rejects_non_socket_path) {
    char path[108];
    test_sock_path(path, sizeof(path), "regular");
    unlink(path);

    FILE *f = fopen(path, "w");
    ASSERT_TRUE(f != NULL);
    fclose(f);

    KlHttpServer srv;
    KlHttpServerConfig cfg = {
        .transport = KL_HTTP_SERVER_TRANSPORT_UNIX,
        .unix_socket_path = path,
        .unix_socket_unlink = 1,
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    ASSERT_EQ(-1, kl_http_server_run(&srv));
    ASSERT_EQ(srv.last_error, KL_ERR_BIND);
    kl_http_server_free(&srv);
    ASSERT_EQ(0, access(path, F_OK));
    unlink(path);
}

UTEST(unix_socket, unlink_option_replaces_stale_socket_path) {
    char path[108];
    test_sock_path(path, sizeof(path), "replace");
    unlink(path);

    int stale_fd = create_bound_unix_socket(path);
    ASSERT_TRUE(stale_fd >= 0);
    close(stale_fd);

    KlHttpServer srv;
    KlHttpServerConfig cfg = {
        .transport = KL_HTTP_SERVER_TRANSPORT_UNIX,
        .unix_socket_path = path,
        .unix_socket_unlink = 1,
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/hello", unix_handle_hello, NULL, NULL);

    pthread_t tid;
    ASSERT_EQ(0, pthread_create(&tid, NULL, unix_server_thread, &srv));

    int fd = connect_unix_retry(path, 200);
    ASSERT_TRUE(fd >= 0);
    close(fd);

    kl_http_server_stop(&srv);
    pthread_join(tid, NULL);
    kl_http_server_free(&srv);
    ASSERT_NE(0, access(path, F_OK));
}

UTEST(unix_socket, too_long_path_is_invalid) {
    char path[200];
    memset(path, 'a', sizeof(path));
    path[0] = '/';
    path[sizeof(path) - 1] = '\0';

    KlHttpServer srv;
    KlHttpServerConfig cfg = {
        .transport = KL_HTTP_SERVER_TRANSPORT_UNIX,
        .unix_socket_path = path,
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    ASSERT_EQ(-1, kl_http_server_run(&srv));
    ASSERT_EQ(srv.last_error, KL_ERR_INVALID_ARG);
    kl_http_server_free(&srv);
}

UTEST(unix_socket, socket_mode_is_applied) {
    char path[108];
    test_sock_path(path, sizeof(path), "mode");
    unlink(path);

    KlHttpServer srv;
    KlHttpServerConfig cfg = {
        .unix_socket_path = path,
        .unix_socket_unlink = 1,
        .unix_socket_mode = 0660,
        .max_connections = 4,
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));

    pthread_t tid;
    ASSERT_EQ(0, pthread_create(&tid, NULL, unix_server_thread, &srv));

    int fd = connect_unix_retry(path, 200);
    ASSERT_TRUE(fd >= 0);
    close(fd);

    struct stat st;
    ASSERT_EQ(0, stat(path, &st));
    ASSERT_EQ((mode_t)0660, (mode_t)(st.st_mode & 0777));

    kl_http_server_stop(&srv);
    pthread_join(tid, NULL);
    kl_http_server_free(&srv);
}

UTEST(unix_socket, peer_credentials_available) {
    char path[108];
    test_sock_path(path, sizeof(path), "cred");
    unlink(path);
    g_cred_rc = -2;

    KlHttpServer srv;
    KlHttpServerConfig cfg = {
        .unix_socket_path = path,
        .unix_socket_unlink = 1,
        .max_connections = 4,
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/whoami", unix_handle_whoami, NULL, NULL);

    pthread_t tid;
    ASSERT_EQ(0, pthread_create(&tid, NULL, unix_server_thread, &srv));

    int fd = connect_unix_retry(path, 200);
    ASSERT_TRUE(fd >= 0);
    const char *req =
        "GET /whoami HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    ASSERT_EQ((ssize_t)strlen(req), write(fd, req, strlen(req)));
    char buf[1024];
    ASSERT_TRUE(read_unix_response(fd, buf, sizeof(buf)) > 0);
    close(fd);

    kl_http_server_stop(&srv);
    pthread_join(tid, NULL);
    kl_http_server_free(&srv);

    ASSERT_EQ(0, g_cred_rc);
    ASSERT_EQ((long)getuid(), g_captured_cred.uid);
    ASSERT_EQ((long)getgid(), g_captured_cred.gid);
    /* A UNIX socket has no IP address: peer_addr reports unavailable. */
    ASSERT_EQ(-1, g_addr_rc);
    /* Peer is this same test process; when a pid is available (Linux
     * SO_PEERCRED, macOS LOCAL_PEERPID) it must be ours. */
    if (g_captured_cred.has_pid)
        ASSERT_EQ((long)getpid(), g_captured_cred.pid);
    /* Peer label is Linux/SELinux-only; smoke-check it doesn't misbehave. */
    ASSERT_TRUE(g_label_rc == 0 || g_label_rc == -1);
}

/* Only an AF_UNIX socket has peer credentials. On a TCP or UDP socket the OS query does not fail
 * reliably (macOS getpeereid on TCP gives uid 0 / gid 0; Linux SO_PEERCRED gives "no credentials"
 * values), so kl_peer_cred_fd must refuse by family and leave `out` untouched. */
static void cred_sentinel(KlPeerCred *c) { c->uid = 12345; c->gid = 23456; c->pid = 34567; c->has_pid = 7; }
static int cred_is_sentinel(const KlPeerCred *c) {
    return c->uid == 12345 && c->gid == 23456 && c->pid == 34567 && c->has_pid == 7;
}

UTEST(unix_socket, peer_credentials_refused_on_tcp_and_udp) {
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_TRUE(lfd >= 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(0, bind(lfd, (struct sockaddr *)&a, sizeof(a)));
    ASSERT_EQ(0, listen(lfd, 1));
    socklen_t al = sizeof(a);
    ASSERT_EQ(0, getsockname(lfd, (struct sockaddr *)&a, &al));
    int cfd = socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_TRUE(cfd >= 0);
    ASSERT_EQ(0, connect(cfd, (struct sockaddr *)&a, sizeof(a)));
    int sfd = accept(lfd, NULL, NULL);
    ASSERT_TRUE(sfd >= 0);

    KlPeerCred c;
    cred_sentinel(&c);
    EXPECT_EQ(-1, kl_peer_cred_fd((KlSocketHandle)sfd, &c));   /* the accepted end */
    EXPECT_TRUE(cred_is_sentinel(&c));
    EXPECT_EQ(-1, kl_peer_cred_fd((KlSocketHandle)cfd, &c));   /* the connecting end */
    EXPECT_TRUE(cred_is_sentinel(&c));

    int ufd = socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT_TRUE(ufd >= 0);
    EXPECT_EQ(-1, kl_peer_cred_fd((KlSocketHandle)ufd, &c));
    EXPECT_TRUE(cred_is_sentinel(&c));

    /* The positive control: an AF_UNIX pair still reports this process. */
    int sp[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sp));
    EXPECT_EQ(0, kl_peer_cred_fd((KlSocketHandle)sp[0], &c));
    EXPECT_EQ((long)getuid(), c.uid);
    EXPECT_EQ((long)getgid(), c.gid);
    if (c.has_pid) EXPECT_EQ((long)getpid(), c.pid);

    close(sp[0]); close(sp[1]);
    close(ufd); close(sfd); close(cfd); close(lfd);
}

/* End to end: an HTTP request over TCP gets no peer credentials. */
UTEST(unix_socket, http_request_over_tcp_has_no_peer_credentials) {
    g_cred_rc = -2;
    cred_sentinel(&g_captured_cred);
    KlHttpServer srv;
    KlHttpServerConfig cfg = { .bind_addr = "127.0.0.1", .port = 0, .max_connections = 4 };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/whoami", unix_handle_whoami, NULL, NULL);
    pthread_t tid;
    ASSERT_EQ(0, pthread_create(&tid, NULL, unix_server_thread, &srv));
    for (int i = 0; i < 300 && kl_http_server_bound_port(&srv) == 0; i++) usleep(10000);
    ASSERT_TRUE(kl_http_server_bound_port(&srv) != 0);

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_TRUE(fd >= 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)kl_http_server_bound_port(&srv));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(0, connect(fd, (struct sockaddr *)&a, sizeof(a)));
    const char *req = "GET /whoami HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    ASSERT_EQ((ssize_t)strlen(req), write(fd, req, strlen(req)));
    char buf[1024];
    ASSERT_TRUE(read_unix_response(fd, buf, sizeof(buf)) > 0);
    close(fd);

    kl_http_server_stop(&srv);
    pthread_join(tid, NULL);
    kl_http_server_free(&srv);

    EXPECT_EQ(-1, g_cred_rc);
    EXPECT_TRUE(cred_is_sentinel(&g_captured_cred));
}

/* A socket provider other than the built-in one: its own ops table (a copy of the backend's, so the
 * descriptors stay real host sockets and the server works), as an lwIP, injected or decorating
 * transport has. The server cannot know such a handle names a host descriptor (lwIP's advertises
 * KL_SOCK_CAP_NATIVE_FD for lwIP-numbered sockets), so peer credentials must fail closed, even on an
 * AF_UNIX connection whose credentials the OS would report. Built from the provider this backend
 * auto-wires (NULL = the built-in POSIX one), so the server accepts it on every engine. */
static KlSocketOps      g_deco_ops;
static KlSocketProvider g_deco_provider;
static const KlSocketProvider *decorating_provider(void) {
    KlHttpServer probe;
    KlHttpServerConfig pc = { .bind_addr = "127.0.0.1", .port = 0, .max_connections = 1 };
    if (kl_http_server_init(&probe, &pc) != 0) return NULL;
    const KlSocketProvider *base = probe.ev.sockets ? probe.ev.sockets : kl_socket_provider_posix();
    g_deco_ops = *base->ops;
    g_deco_provider = *base;
    g_deco_provider.ops = &g_deco_ops;
    kl_http_server_free(&probe);
    return &g_deco_provider;
}

UTEST(unix_socket, peer_credentials_fail_closed_off_the_builtin_provider) {
    const KlSocketProvider *deco = decorating_provider();
    ASSERT_TRUE(deco != NULL);
    char path[108];
    test_sock_path(path, sizeof(path), "credprov");
    unlink(path);
    g_cred_rc = -2;
    g_label_rc = -2;
    cred_sentinel(&g_captured_cred);

    KlHttpServer srv;
    KlHttpServerConfig cfg = {
        .unix_socket_path = path,
        .unix_socket_unlink = 1,
        .max_connections = 4,
        .sockets = deco,
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/whoami", unix_handle_whoami, NULL, NULL);
    pthread_t tid;
    ASSERT_EQ(0, pthread_create(&tid, NULL, unix_server_thread, &srv));

    int fd = connect_unix_retry(path, 200);
    ASSERT_TRUE(fd >= 0);
    const char *req =
        "GET /whoami HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    ASSERT_EQ((ssize_t)strlen(req), write(fd, req, strlen(req)));
    char buf[1024];
    buf[0] = '\0';
    ssize_t n = read_unix_response(fd, buf, sizeof(buf));
    close(fd);

    kl_http_server_stop(&srv);
    pthread_join(tid, NULL);
    kl_http_server_free(&srv);

    ASSERT_TRUE(n > 0);
    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);      /* served through the provider */
    EXPECT_EQ(-1, g_cred_rc);
    EXPECT_TRUE(cred_is_sentinel(&g_captured_cred)); /* out untouched */
    EXPECT_EQ(-1, g_label_rc);
}

/* The post-upgrade WebSocket query fails closed the same way. */
UTEST(unix_socket, ws_peer_credentials_fail_closed_off_the_builtin_provider) {
    const KlSocketProvider *deco = decorating_provider();
    ASSERT_TRUE(deco != NULL);
    char path[108];
    test_sock_path(path, sizeof(path), "wscredprov");
    unlink(path);

    KlHttpServer srv;
    KlHttpServerConfig cfg = {
        .unix_socket_path = path,
        .unix_socket_unlink = 1,
        .max_connections = 4,
        .sockets = deco,
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    g_ws_srv_cred_rc = -2;
    cred_sentinel(&g_ws_srv_cred);
    KlWsServerConfig ws_cfg;
    kl_ws_server_config_init(&ws_cfg);
    ws_cfg.callbacks.on_open = ws_srv_on_open;
    ws_cfg.callbacks.on_message = ws_srv_on_message;
    ASSERT_EQ(0, kl_http_server_ws_upgrade(&srv, "/ws", &ws_cfg));

    pthread_t tid;
    ASSERT_EQ(0, pthread_create(&tid, NULL, unix_server_thread, &srv));
    int probe = connect_unix_retry(path, 200);
    ASSERT_TRUE(probe >= 0);
    close(probe);

    char enc[220];
    pct_encode_path(path, enc, sizeof(enc));
    char url[300];
    snprintf(url, sizeof(url), "ws+unix://%s/ws", enc);
    KlAllocator a = kl_allocator_default();
    KlEventCtx ev;
    ASSERT_EQ(0, kl_event_ctx_init(&ev, &a));
    WsCliCtx wc;
    memset(&wc, 0, sizeof(wc));
    KlWsClientCallbacks cbs = {
        .on_open = ws_cli_on_open,
        .on_message = ws_cli_on_message,
        .on_close = ws_cli_on_close,
    };
    KlWsClientConn *ws = kl_ws_client_connect(&ev, &a, NULL, url, &cbs, &wc);
    ASSERT_TRUE(ws != NULL);
    for (int elapsed = 0; !wc.got_msg && elapsed < 3000; elapsed += 50)
        if (kl_event_ctx_run(&ev, 16, 50) < 0) break;

    kl_ws_client_free(ws);
    kl_event_ctx_free(&ev);
    kl_http_server_stop(&srv);
    pthread_join(tid, NULL);
    kl_http_server_free(&srv);

    ASSERT_TRUE(wc.got_msg);                          /* the upgrade ran through the provider */
    EXPECT_EQ(-1, g_ws_srv_cred_rc);
    EXPECT_TRUE(cred_is_sentinel(&g_ws_srv_cred));
}

UTEST(unix_socket, adopts_inherited_listen_fd) {
    char path[108];
    test_sock_path(path, sizeof(path), "adopt");
    unlink(path);

    /* Simulate socket activation: pre-bind + listen, then hand the fd off. */
    int lfd = create_bound_unix_socket(path);
    ASSERT_TRUE(lfd >= 0);
    ASSERT_EQ(0, listen(lfd, 16));

    KlHttpServer srv;
    KlHttpServerConfig cfg = {
        .listen_fd = lfd,
        .max_connections = 4,
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/hello", unix_handle_hello, NULL, NULL);

    pthread_t tid;
    ASSERT_EQ(0, pthread_create(&tid, NULL, unix_server_thread, &srv));

    int fd = connect_unix_retry(path, 200);
    ASSERT_TRUE(fd >= 0);
    const char *req =
        "GET /hello HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    ASSERT_EQ((ssize_t)strlen(req), write(fd, req, strlen(req)));
    char buf[1024];
    ssize_t n = read_unix_response(fd, buf, sizeof(buf));
    ASSERT_TRUE(n > 0);
    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);
    close(fd);

    /* A completed round-trip means kl_http_server_run finished adopting the fd,
     * so reading the (now-stable) transport here is race-free. */
    ASSERT_EQ(KL_HTTP_SERVER_TRANSPORT_UNIX, srv.config.transport);

    kl_http_server_stop(&srv);
    pthread_join(tid, NULL);
    kl_http_server_free(&srv);
    /* Adopted socket path is not unlinked by KEEL (supervisor owns it). */
    unlink(path);
}

/* Run once per init. A drain closes an adopted listen_fd; that number may then name an unrelated
 * socket, which a second run would adopt, listen on, register and close at its own drain. The second
 * run must return -1 (KL_ERR_INVALID_ARG) without touching it. Run on a thread with a stop fallback
 * so an unenforced contract fails the expectations instead of hanging the suite. */
typedef struct { KlHttpServer *srv; int rc; _Atomic int done; } UnixRerunArg;
static void *unix_rerun_thread(void *arg) {
    UnixRerunArg *r = arg;
    r->rc = kl_http_server_run(r->srv);
    atomic_store(&r->done, 1);
    return NULL;
}

UTEST(unix_socket, second_run_after_drain_leaves_a_reused_listen_fd_alone) {
    char path[108];
    test_sock_path(path, sizeof(path), "rerun");
    unlink(path);
    int lfd = create_bound_unix_socket(path);
    ASSERT_TRUE(lfd >= 0);
    ASSERT_EQ(0, listen(lfd, 16));

    KlHttpServer srv;
    KlHttpServerConfig cfg = { .listen_fd = lfd, .max_connections = 4, .drain_timeout_ms = 1000 };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/hello", unix_handle_hello, NULL, NULL);
    pthread_t tid;
    ASSERT_EQ(0, pthread_create(&tid, NULL, unix_server_thread, &srv));
    /* A served request, not just a connect (the adopted fd already listens before run starts):
     * the run loop is up, so the stop below is not overwritten by run's entry. */
    int fd = connect_unix_retry(path, 200);
    ASSERT_TRUE(fd >= 0);
    const char *req = "GET /hello HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    ASSERT_EQ((ssize_t)strlen(req), write(fd, req, strlen(req)));
    char buf[1024];
    buf[0] = '\0';
    ASSERT_TRUE(read_unix_response(fd, buf, sizeof(buf)) > 0);
    close(fd);
    kl_http_server_stop(&srv);                       /* drain: closes the adopted descriptor */
    pthread_join(tid, NULL);
    unlink(path);

    /* An unrelated listening TCP socket takes the freed number (open until it does). */
    int other = -1, spare[64], nspare = 0;
    while (nspare < 64) {
        int t = socket(AF_INET, SOCK_STREAM, 0);
        if (t < 0) break;
        if (t == lfd) { other = t; break; }
        spare[nspare++] = t;
    }
    for (int i = 0; i < nspare; i++) close(spare[i]);
    if (other < 0) {
        kl_http_server_free(&srv);
        UTEST_SKIP("the drained listen_fd number was not reused");
    }
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(0, bind(other, (struct sockaddr *)&a, sizeof(a)));
    ASSERT_EQ(0, listen(other, 4));

    UnixRerunArg r = { &srv, -2, 0 };
    ASSERT_EQ(0, pthread_create(&tid, NULL, unix_rerun_thread, &r));
    for (int i = 0; i < 100 && !atomic_load(&r.done); i++) usleep(10000);
    int returned = atomic_load(&r.done);
    if (!returned) kl_http_server_stop(&srv);        /* unenforced: it adopted `other` */
    pthread_join(tid, NULL);

    EXPECT_TRUE(returned);
    EXPECT_EQ(-1, r.rc);
    EXPECT_EQ(KL_ERR_INVALID_ARG, srv.last_error);
    kl_http_server_free(&srv);
    /* `other` is untouched: still open and still the caller's listening socket. */
    EXPECT_NE(-1, fcntl(other, F_GETFD));
    socklen_t al = sizeof(a);
    EXPECT_EQ(0, getsockname(other, (struct sockaddr *)&a, &al));
    EXPECT_EQ(AF_INET, (int)a.sin_family);
    close(other);
}

UTEST(unix_socket, systemd_listen_fd_protocol) {
    char pidbuf[32];
    snprintf(pidbuf, sizeof(pidbuf), "%ld", (long)getpid());

    /* Correct handshake → first fd (SD_LISTEN_FDS_START == 3), count reported. */
    setenv("LISTEN_PID", pidbuf, 1);
    setenv("LISTEN_FDS", "3", 1);
    int n = -1;
    ASSERT_EQ(3, kl_systemd_listen_fds(&n));
    ASSERT_EQ(3, n);

    /* Env is cleared after the call, so a second call reports "no activation". */
    ASSERT_TRUE(getenv("LISTEN_PID") == NULL);
    n = -1;
    ASSERT_EQ(-1, kl_systemd_listen_fds(&n));
    ASSERT_EQ(0, n);

    /* The single-fd convenience wrapper still works. */
    setenv("LISTEN_PID", pidbuf, 1);
    setenv("LISTEN_FDS", "1", 1);
    ASSERT_EQ(3, kl_systemd_listen_fd());

    /* Wrong PID → not for us. */
    setenv("LISTEN_PID", "1", 1);
    setenv("LISTEN_FDS", "1", 1);
    ASSERT_EQ(-1, kl_systemd_listen_fd());
}

UTEST(unix_socket, systemd_listen_fd_by_name) {
    char pidbuf[32];
    snprintf(pidbuf, sizeof(pidbuf), "%ld", (long)getpid());

    /* Three passed sockets named http:https:admin → fds 3,4,5. */
    setenv("LISTEN_PID", pidbuf, 1);
    setenv("LISTEN_FDS", "3", 1);
    setenv("LISTEN_FDNAMES", "http:https:admin", 1);
    ASSERT_EQ(4, kl_systemd_listen_fd_by_name("https"));

    /* Env is consumed, so a repeat reports nothing. */
    ASSERT_EQ(-1, kl_systemd_listen_fd_by_name("http"));

    /* Unknown name → -1. */
    setenv("LISTEN_PID", pidbuf, 1);
    setenv("LISTEN_FDS", "3", 1);
    setenv("LISTEN_FDNAMES", "http:https:admin", 1);
    ASSERT_EQ(-1, kl_systemd_listen_fd_by_name("nope"));
}

UTEST(unix_socket, client_connects_over_http_unix) {
    char path[108];
    test_sock_path(path, sizeof(path), "clientunix");
    unlink(path);

    KlHttpServer srv;
    KlHttpServerConfig cfg = {
        .unix_socket_path = path,
        .unix_socket_unlink = 1,
        .max_connections = 4,
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/hello", unix_handle_hello, NULL, NULL);

    pthread_t tid;
    ASSERT_EQ(0, pthread_create(&tid, NULL, unix_server_thread, &srv));

    int probe = connect_unix_retry(path, 200);
    ASSERT_TRUE(probe >= 0);
    close(probe);

    char enc[220];
    pct_encode_path(path, enc, sizeof(enc));
    char url[300];
    snprintf(url, sizeof(url), "http+unix://%s/hello", enc);

    KlAllocator a = kl_allocator_default();
    KlHttpClientResponse resp;
    int rc = kl_http_client_request(&a, NULL, "GET", url,
                               NULL, 0, NULL, 0, &resp);
    ASSERT_EQ(0, rc);
    ASSERT_EQ(200, resp.status);
    ASSERT_TRUE(resp.body != NULL &&
                strstr(resp.body, "\"ok\":true") != NULL);
    kl_http_client_response_free(&resp);

    /* Pooled path bypasses the pool for UNIX and still serves the request. */
    KlHttpClientResponse resp2;
    KlHttpClientPool pool;
    ASSERT_EQ(0, kl_http_client_pool_init(&pool, NULL, &a, NULL));
    ASSERT_EQ(0, kl_http_client_request_pooled(&pool, &a, NULL, "GET", url,
                                          NULL, 0, NULL, 0, &resp2));
    ASSERT_EQ(200, resp2.status);
    ASSERT_TRUE(resp2.body != NULL && strstr(resp2.body, "\"ok\":true") != NULL);
    kl_http_client_response_free(&resp2);
    kl_http_client_pool_free(&pool);

    kl_http_server_stop(&srv);
    pthread_join(tid, NULL);
    kl_http_server_free(&srv);
}

/* An AF_UNIX request names no TCP port, so its Host is just "localhost" (url.h: callers use
 * localhost). The authority builder compared the URL's port, 0 for a socket path, with the scheme's
 * default and appended ":0", sending "Host: localhost:0", which a Host-validating server rejects. */
static char g_unix_host[64];
static void unix_handle_host(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    const char *h = kl_http_request_header(req, "Host");
    snprintf(g_unix_host, sizeof g_unix_host, "%s", h ? h : "(none)");
    kl_http_response_json(res, 200, "{\"ok\":true}", 11);
}

UTEST(unix_socket, host_header_is_localhost_without_a_port) {
    char path[108];
    test_sock_path(path, sizeof(path), "hosthdr");
    unlink(path);
    KlHttpServer srv;
    KlHttpServerConfig cfg = { .unix_socket_path = path, .unix_socket_unlink = 1, .max_connections = 4 };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/host", unix_handle_host, NULL, NULL);
    pthread_t tid;
    ASSERT_EQ(0, pthread_create(&tid, NULL, unix_server_thread, &srv));
    int probe = connect_unix_retry(path, 200);
    ASSERT_TRUE(probe >= 0);
    close(probe);

    char enc[220];
    pct_encode_path(path, enc, sizeof(enc));
    char url[300];
    snprintf(url, sizeof(url), "http+unix://%s/host", enc);
    g_unix_host[0] = '\0';
    KlAllocator a = kl_allocator_default();
    KlHttpClientResponse resp;
    int rc = kl_http_client_request(&a, NULL, "GET", url, NULL, 0, NULL, 0, &resp);
    if (rc == 0) kl_http_client_response_free(&resp);

    kl_http_server_stop(&srv);
    pthread_join(tid, NULL);
    kl_http_server_free(&srv);
    ASSERT_EQ(0, rc);
    ASSERT_STREQ("localhost", g_unix_host);       /* was "localhost:0" */
}

UTEST(unix_socket, async_client_connects_over_http_unix) {
    char path[108];
    test_sock_path(path, sizeof(path), "asyncunix");
    unlink(path);

    KlHttpServer srv;
    KlHttpServerConfig cfg = {
        .unix_socket_path = path,
        .unix_socket_unlink = 1,
        .max_connections = 4,
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/hello", unix_handle_hello, NULL, NULL);

    pthread_t tid;
    ASSERT_EQ(0, pthread_create(&tid, NULL, unix_server_thread, &srv));
    int probe = connect_unix_retry(path, 200);
    ASSERT_TRUE(probe >= 0);
    close(probe);

    char enc[220];
    pct_encode_path(path, enc, sizeof(enc));
    char url[300];
    snprintf(url, sizeof(url), "http+unix://%s/hello", enc);

    KlAllocator a = kl_allocator_default();
    KlEventCtx ev;
    ASSERT_EQ(0, kl_event_ctx_init(&ev, &a));

    /* Async, non-pooled. */
    UnixAsyncCtx actx;
    memset(&actx, 0, sizeof(actx));
    KlHttpClient *c = kl_http_client_start(&ev, &a, NULL, "GET", url,
                                  NULL, 0, NULL, 0, unix_async_done, &actx);
    ASSERT_TRUE(c != NULL);
    ASSERT_EQ(0, unix_run_until_done(&ev, &actx, 3000));
    ASSERT_EQ(0, actx.error);
    ASSERT_EQ(200, actx.status);
    ASSERT_TRUE(strstr(actx.body, "\"ok\":true") != NULL);
    kl_http_client_free(c);

    /* Async pooled path bypasses the pool for UNIX too. */
    KlHttpClientPool pool;
    ASSERT_EQ(0, kl_http_client_pool_init(&pool, NULL, &a, &ev));
    UnixAsyncCtx pctx;
    memset(&pctx, 0, sizeof(pctx));
    KlHttpClient *pc = kl_http_client_start_pooled(&pool, &ev, &a, NULL, "GET", url,
                                          NULL, 0, NULL, 0, unix_async_done, &pctx);
    ASSERT_TRUE(pc != NULL);
    ASSERT_EQ(0, unix_run_until_done(&ev, &pctx, 3000));
    ASSERT_EQ(200, pctx.status);
    kl_http_client_free(pc);
    kl_http_client_pool_free(&pool);

    kl_event_ctx_free(&ev);
    kl_http_server_stop(&srv);
    pthread_join(tid, NULL);
    kl_http_server_free(&srv);
}

/* A request that fails while connecting releases everything it holds, its pending connect included,
 * before its on_done runs. A request started from that on_done may be given the same descriptor
 * number; it must reach its own server and get that server's response. Request A is started from a
 * watcher callback whose dispatch outlasts A's deadline, so A fails by timeout in the same loop
 * iteration that started it. The two servers are plain nonblocking listeners served from this
 * thread between iterations, so the order of events is fixed. */
typedef struct {
    int    lfd;
    const char *tag;            /* the 2-byte body this server answers with */
    int    conns[8];
    size_t len[8];
    char   buf[8][512];
    int    nconn;
    int    requests;
    char   first_line[8][64];
} RelSrv;

static int rel_listen(const char *path) {
    unlink(path);
    int fd = create_bound_unix_socket(path);
    if (fd < 0)
        return -1;
    if (listen(fd, 8) != 0 || fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void rel_serve(RelSrv *s) {
    for (;;) {
        int c = accept(s->lfd, NULL, NULL);
        if (c < 0)
            break;
        if (s->nconn >= 8 || fcntl(c, F_SETFL, fcntl(c, F_GETFL) | O_NONBLOCK) != 0) {
            close(c);
            continue;
        }
        s->conns[s->nconn] = c;
        s->len[s->nconn] = 0;
        s->nconn++;
    }
    for (int i = 0; i < s->nconn; i++) {
        if (s->conns[i] < 0)
            continue;
        ssize_t n = read(s->conns[i], s->buf[i] + s->len[i], sizeof(s->buf[i]) - 1 - s->len[i]);
        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
            close(s->conns[i]);
            s->conns[i] = -1;
            continue;
        }
        if (n < 0)
            continue;
        s->len[i] += (size_t)n;
        s->buf[i][s->len[i]] = '\0';
        if (!strstr(s->buf[i], "\r\n\r\n"))
            continue;
        const char *eol = strstr(s->buf[i], "\r\n");
        size_t l = (size_t)(eol - s->buf[i]);
        if (l > 63)
            l = 63;
        if (s->requests < 8) {
            memcpy(s->first_line[s->requests], s->buf[i], l);
            s->first_line[s->requests][l] = '\0';
        }
        s->requests++;
        char resp[128];
        int rl = snprintf(resp, sizeof(resp),
                          "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\n%s",
                          s->tag);
        (void)!write(s->conns[i], resp, (size_t)rl);
        close(s->conns[i]);
        s->conns[i] = -1;
    }
}

static void rel_close(RelSrv *s) {
    for (int i = 0; i < s->nconn; i++)
        if (s->conns[i] >= 0)
            close(s->conns[i]);
    if (s->lfd >= 0)
        close(s->lfd);
}

static struct {
    KlEventCtx   *ev;
    KlAllocator  *a;
    KlWakeup      wk;
    char          url_a[300];
    char          url_b[300];
    KlHttpClient *b;
    int           a_started, a_done, a_err;
    int           b_done, b_err, b_status;
    char          b_body[16];
    int           fd_a, fd_b;
} g_rel;

/* The descriptor number the next socket will be given. */
static int rel_next_fd(void) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd >= 0)
        close(fd);
    return fd;
}

static void rel_done_b(KlHttpClient *c, void *ud) {
    (void)ud;
    g_rel.b_done++;
    g_rel.b_err = (int)kl_http_client_last_error(c);
    const KlHttpClientResponse *r = kl_http_client_response(c);
    if (r) {
        g_rel.b_status = r->status;
        size_t n = r->body_len < sizeof(g_rel.b_body) - 1 ? r->body_len : sizeof(g_rel.b_body) - 1;
        if (r->body)
            memcpy(g_rel.b_body, r->body, n);
        g_rel.b_body[n] = '\0';
    }
}

static void rel_done_a(KlHttpClient *c, void *ud) {
    (void)ud;
    g_rel.a_done++;
    g_rel.a_err = (int)kl_http_client_last_error(c);
    /* A follow-up request from the completion callback, as a retry would be. */
    g_rel.fd_b = rel_next_fd();
    KlHttpClientConfig cfg = { .timeout_ms = 3000 };
    g_rel.b = kl_http_client_start(g_rel.ev, g_rel.a, &cfg, "GET", g_rel.url_b,
                                   NULL, 0, NULL, 0, rel_done_b, NULL);
    kl_http_client_free(c);
}

static uint64_t rel_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void rel_start_a(KlSocketHandle fd, KlEventMask m, void *ud) {
    (void)fd; (void)m; (void)ud;
    kl_wakeup_drain(&g_rel.wk);
    kl_watcher_del(g_rel.ev, g_rel.wk.rd);
    g_rel.fd_a = rel_next_fd();
    KlHttpClientConfig cfg = { .timeout_ms = 1 };
    KlHttpClient *c = kl_http_client_start(g_rel.ev, g_rel.a, &cfg, "GET", g_rel.url_a,
                                           NULL, 0, NULL, 0, rel_done_a, NULL);
    g_rel.a_started = (c != NULL);
    /* The rest of this dispatch outlasts A's deadline. */
    uint64_t t0 = rel_now_ms();
    while (rel_now_ms() - t0 < 20) { }
}

UTEST(unix_socket, request_failing_while_connecting_leaves_next_request_its_own_server) {
    char pa[108], pb[108], enc[220];
    test_sock_path(pa, sizeof(pa), "relA");
    test_sock_path(pb, sizeof(pb), "relB");
    RelSrv sa = { .lfd = rel_listen(pa), .tag = "PA" };
    RelSrv sb = { .lfd = rel_listen(pb), .tag = "PB" };
    ASSERT_TRUE(sa.lfd >= 0);
    ASSERT_TRUE(sb.lfd >= 0);

    memset(&g_rel, 0, sizeof(g_rel));
    g_rel.fd_a = g_rel.fd_b = -1;
    pct_encode_path(pa, enc, sizeof(enc));
    snprintf(g_rel.url_a, sizeof(g_rel.url_a), "http+unix://%s/a", enc);
    pct_encode_path(pb, enc, sizeof(enc));
    snprintf(g_rel.url_b, sizeof(g_rel.url_b), "http+unix://%s/b", enc);

    KlAllocator a = kl_allocator_default();
    KlEventCtx ev;
    ASSERT_EQ(0, kl_event_ctx_init(&ev, &a));
    g_rel.ev = &ev;
    g_rel.a = &a;
    ASSERT_EQ(0, kl_wakeup_open(&g_rel.wk));
    ASSERT_EQ(0, kl_watcher_add(&ev, g_rel.wk.rd, KL_EVENT_READ, rel_start_a, NULL));
    kl_wakeup_signal(&g_rel.wk);

    uint64_t t0 = rel_now_ms();
    while (!g_rel.b_done && rel_now_ms() - t0 < 3000) {
        kl_event_ctx_run(&ev, 16, 5);
        rel_serve(&sa);
        rel_serve(&sb);
    }
    /* A few more iterations: anything left over from A would land now. */
    for (int i = 0; i < 5; i++) {
        kl_event_ctx_run(&ev, 16, 5);
        rel_serve(&sa);
        rel_serve(&sb);
    }

    kl_http_client_free(g_rel.b);
    kl_wakeup_close(&g_rel.wk);
    kl_event_ctx_free(&ev);
    rel_close(&sa);
    rel_close(&sb);
    unlink(pa);
    unlink(pb);

    ASSERT_EQ(1, g_rel.a_started);
    ASSERT_EQ(1, g_rel.a_done);
    ASSERT_EQ((int)KL_ERR_TIMEOUT, g_rel.a_err);   /* A failed while connecting */
    ASSERT_TRUE(g_rel.fd_a >= 0);
    ASSERT_EQ(g_rel.fd_a, g_rel.fd_b);               /* B was given A's descriptor number */
    ASSERT_EQ(1, g_rel.b_done);
    ASSERT_EQ(0, g_rel.b_err);
    ASSERT_EQ(200, g_rel.b_status);
    ASSERT_STREQ("PB", g_rel.b_body);                /* B's response came from B's server */
    ASSERT_EQ(0, sa.requests);                       /* nothing was sent to A's server */
    ASSERT_EQ(1, sb.requests);
    ASSERT_STREQ("GET /b HTTP/1.1", sb.first_line[0]);
}

#ifndef KEEL_NO_COMPLETION   /* kl_comp_ops_builtin exists only with the completion axis */
/* The order of a connecting request's release: the connect still posted on the request's
 * descriptor is cancelled BEFORE that descriptor is closed (no connect operation may outlive the
 * descriptor it names). client_release_transport does not cancel it itself: it deletes the
 * watcher first, and kl_watcher_del cancels a connect posted on the descriptor that has not
 * reported, once, before it unlinks the watcher. The opposite order is not known to be observable on
 * any shipped provider today (on io_uring the cancel neuters the queued SQE before the next submit
 * either way); this pins the contract. The loop here is the compiled-in
 * completion backend behind a forwarding event provider whose completion table records, at each
 * cancel of the connect's descriptor, whether that descriptor still names the socket the connect
 * was posted on. Readiness backends post no connect and skip; a KEEL_NO_COMPLETION build, which has
 * no completion table to wrap, compiles them out. */
static struct {
    int   connects;      /* connects posted */
    int   fd;            /* the descriptor of the last one */
    dev_t dev;
    ino_t ino;
    int   cancels;       /* cancels of that descriptor */
    int   cancel_live;   /* ... while it still named the connect's socket */
    int   cancel_gone;   /* ... after it was closed (or named another file) */
} g_ord;

static KlEventOps      g_ord_ops;
static KlCompletionOps g_ord_comp;

static int ord_post_connect(struct KlEventCtx *ctx, KlSocketHandle fd, const KlSockAddr *addr,
                            void *watcher_udata) {
    struct stat st;
    g_ord.connects++;
    g_ord.fd = (int)fd;
    g_ord.dev = 0;
    g_ord.ino = 0;
    if (fstat((int)fd, &st) == 0) {
        g_ord.dev = st.st_dev;
        g_ord.ino = st.st_ino;
    }
    return kl_comp_ops_builtin()->post_connect(ctx, fd, addr, watcher_udata);
}

static void ord_cancel(struct KlEventCtx *ctx, KlSocketHandle fd) {
    if (g_ord.connects > 0 && (int)fd == g_ord.fd) {
        struct stat st;
        g_ord.cancels++;
        if (fstat((int)fd, &st) == 0 && st.st_dev == g_ord.dev && st.st_ino == g_ord.ino)
            g_ord.cancel_live++;
        else
            g_ord.cancel_gone++;
    }
    kl_comp_ops_builtin()->cancel(ctx, fd);
}

/* Initialise `ev` on the compiled-in backend behind the recording provider. Returns 1 when that
 * backend is a completion one, 0 (nothing left initialised) when it is a readiness one, -1 on error. */
static int ord_ctx_init(KlEventCtx *ev, KlAllocator *a) {
    KlEventCtx probe;
    if (kl_event_ctx_init(&probe, a) != 0)
        return -1;
    int completion = (kl_internal_event_caps(&probe.loop) & KL_EVENT_CAP_COMPLETION) != 0;
    kl_event_ctx_free(&probe);
    if (!completion)
        return 0;

    memset(&g_ord, 0, sizeof(g_ord));
    g_ord.fd = -1;
    g_ord_comp = *kl_comp_ops_builtin();
    g_ord_comp.post_connect = ord_post_connect;
    g_ord_comp.cancel = ord_cancel;
    memset(&g_ord_ops, 0, sizeof(g_ord_ops));
    g_ord_ops.init = kl_event_init_builtin;
    g_ord_ops.add = kl_event_add_builtin;
    g_ord_ops.mod = kl_event_mod_builtin;
    g_ord_ops.del = kl_event_del_builtin;
    g_ord_ops.wait = kl_event_wait_builtin;
    g_ord_ops.close = kl_event_close_builtin;
    g_ord_ops.caps = kl_event_caps_builtin;
    g_ord_ops.native_provider = kl_event_native_provider_builtin;
    g_ord_ops.completion = &g_ord_comp;
    static KlEventProvider prov;
    prov.ops = &g_ord_ops;
    prov.name = "ordering-recorder";
    return kl_event_ctx_init_ex(ev, a, &prov) == 0 ? 1 : -1;
}

/* kl_http_client_cancel while the request connects. */
UTEST(unix_socket, cancelled_connecting_request_cancels_its_connect_before_closing_the_descriptor) {
    char pa[108], enc[220], url[300];
    test_sock_path(pa, sizeof(pa), "ordC");
    int lfd = rel_listen(pa);
    ASSERT_TRUE(lfd >= 0);
    pct_encode_path(pa, enc, sizeof(enc));
    snprintf(url, sizeof(url), "http+unix://%s/c", enc);

    KlAllocator a = kl_allocator_default();
    KlEventCtx ev;
    int r = ord_ctx_init(&ev, &a);
    if (r != 1) {
        close(lfd);
        unlink(pa);
        ASSERT_EQ(0, r);
        UTEST_SKIP("a readiness backend posts no connect");
    }

    KlHttpClientConfig cfg = { .timeout_ms = 3000 };
    KlHttpClient *c = kl_http_client_start(&ev, &a, &cfg, "GET", url, NULL, 0, NULL, 0, NULL, NULL);
    int started = (c != NULL);
    int posted = g_ord.connects;
    kl_http_client_cancel(c);
    int cancels = g_ord.cancels, live = g_ord.cancel_live, gone = g_ord.cancel_gone;
    kl_http_client_free(c);
    for (int i = 0; i < 3; i++)
        kl_event_ctx_run(&ev, 16, 5);
    kl_event_ctx_free(&ev);
    close(lfd);
    unlink(pa);

    ASSERT_EQ(1, started);
    ASSERT_EQ(1, posted);    /* the connect was posted and had not completed */
    ASSERT_EQ(1, cancels);   /* the release cancelled it once */
    ASSERT_EQ(1, live);      /* on the open descriptor */
    ASSERT_EQ(0, gone);      /* never on a closed one */
}

static struct {
    KlEventCtx  *ev;
    KlAllocator *a;
    KlWakeup     wk;
    char         url[300];
    int          started, done, err;
    int          posted;     /* connects posted when the deadline passed */
} g_ordd;

static void ordd_done(KlHttpClient *c, void *ud) {
    (void)ud;
    g_ordd.done++;
    g_ordd.err = (int)kl_http_client_last_error(c);
    kl_http_client_free(c);
}

static void ordd_start(KlSocketHandle fd, KlEventMask m, void *ud) {
    (void)fd; (void)m; (void)ud;
    kl_wakeup_drain(&g_ordd.wk);
    kl_watcher_del(g_ordd.ev, g_ordd.wk.rd);
    KlHttpClientConfig cfg = { .timeout_ms = 1 };
    KlHttpClient *c = kl_http_client_start(g_ordd.ev, g_ordd.a, &cfg, "GET", g_ordd.url,
                                           NULL, 0, NULL, 0, ordd_done, NULL);
    g_ordd.started = (c != NULL);
    g_ordd.posted = g_ord.connects;
    /* The rest of this dispatch outlasts the deadline, so it passes while the request connects. */
    uint64_t t0 = rel_now_ms();
    while (rel_now_ms() - t0 < 20) { }
}

/* The request's deadline passes while it connects (the error path). */
UTEST(unix_socket, request_failing_while_connecting_cancels_its_connect_before_closing_the_descriptor) {
    char pa[108], enc[220];
    test_sock_path(pa, sizeof(pa), "ordD");
    int lfd = rel_listen(pa);
    ASSERT_TRUE(lfd >= 0);
    memset(&g_ordd, 0, sizeof(g_ordd));
    pct_encode_path(pa, enc, sizeof(enc));
    snprintf(g_ordd.url, sizeof(g_ordd.url), "http+unix://%s/d", enc);

    KlAllocator a = kl_allocator_default();
    KlEventCtx ev;
    int r = ord_ctx_init(&ev, &a);
    if (r != 1) {
        close(lfd);
        unlink(pa);
        ASSERT_EQ(0, r);
        UTEST_SKIP("a readiness backend posts no connect");
    }
    g_ordd.ev = &ev;
    g_ordd.a = &a;
    ASSERT_EQ(0, kl_wakeup_open(&g_ordd.wk));
    ASSERT_EQ(0, kl_watcher_add(&ev, g_ordd.wk.rd, KL_EVENT_READ, ordd_start, NULL));
    kl_wakeup_signal(&g_ordd.wk);

    uint64_t t0 = rel_now_ms();
    while (!g_ordd.done && rel_now_ms() - t0 < 3000)
        kl_event_ctx_run(&ev, 16, 5);
    for (int i = 0; i < 3; i++)
        kl_event_ctx_run(&ev, 16, 5);
    kl_wakeup_close(&g_ordd.wk);
    kl_event_ctx_free(&ev);
    close(lfd);
    unlink(pa);

    ASSERT_EQ(1, g_ordd.started);
    ASSERT_EQ(1, g_ordd.posted);
    ASSERT_EQ(1, g_ordd.done);
    ASSERT_EQ((int)KL_ERR_TIMEOUT, g_ordd.err);
    ASSERT_EQ(1, g_ord.cancels);
    ASSERT_EQ(1, g_ord.cancel_live);
    ASSERT_EQ(0, g_ord.cancel_gone);
}

/* Which deletes cancel a posted connect. kl_internal_comp_post_connect marks the connect's watcher; the
 * connect's report clears the mark before the watcher's callback runs, and only a delete that finds
 * the mark cancels (once). So a delete after the report cancels nothing: from outside, from inside
 * the report's own callback, after kl_watcher_mod armed the connected socket's readiness watch, and
 * when a pooled request ends and offers its connection back to the pool; a delete while the connect
 * is posted cancels exactly once, on the open descriptor. The recording provider above counts. */
static struct {
    KlEventCtx *ev;
    int         reports;
    KlEventMask mask;
    int         del_in_cb;   /* the report's callback deletes its own watcher */
} g_fl;

static void fl_cb(KlSocketHandle fd, KlEventMask ready, void *ud) {
    (void)ud;
    g_fl.reports++;
    g_fl.mask = ready;
    if (g_fl.del_in_cb)
        kl_watcher_del(g_fl.ev, fd);
}

/* A nonblocking AF_UNIX socket with its connect to `path` posted under a detached watcher. */
static int fl_post(KlEventCtx *ev, const char *path) {
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    if (s < 0)
        return -1;
    fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK);
    fcntl(s, F_SETFD, FD_CLOEXEC);
    KlSockAddr to;
    void *tag = kl_internal_watcher_add_detached(ev, s, fl_cb, NULL);
    if (!tag || kl_sockaddr_from_unix(&to, path) != 0 || kl_internal_comp_post_connect(ev, s, &to, tag) != 0) {
        if (tag)
            kl_watcher_del(ev, s);
        close(s);
        return -1;
    }
    return s;
}

static void fl_reset_counts(void) {
    g_ord.cancels = g_ord.cancel_live = g_ord.cancel_gone = 0;
    g_fl.reports = 0;
    g_fl.mask = 0;
    g_fl.del_in_cb = 0;
}

static void fl_run_until_reported(KlEventCtx *ev) {
    uint64_t t0 = rel_now_ms();
    while (g_fl.reports == 0 && rel_now_ms() - t0 < 3000)
        kl_event_ctx_run(ev, 16, 5);
}

UTEST(unix_socket, posted_connect_is_cancelled_only_by_a_delete_before_its_report) {
    char pa[108];
    test_sock_path(pa, sizeof(pa), "flag");
    int lfd = rel_listen(pa);
    ASSERT_TRUE(lfd >= 0);

    KlAllocator a = kl_allocator_default();
    KlEventCtx ev;
    int r = ord_ctx_init(&ev, &a);
    if (r != 1) {
        close(lfd);
        unlink(pa);
        ASSERT_EQ(0, r);
        UTEST_SKIP("a readiness backend posts no connect");
    }
    memset(&g_fl, 0, sizeof(g_fl));
    g_fl.ev = &ev;

    /* 1. Deleted after its report, from outside. */
    fl_reset_counts();
    int s1 = fl_post(&ev, pa);
    fl_run_until_reported(&ev);
    int rep1 = g_fl.reports;
    KlEventMask mask1 = g_fl.mask;
    kl_watcher_del(&ev, s1);
    int can1 = g_ord.cancels;
    close(s1);

    /* 2. Deleted inside the report's own callback. */
    fl_reset_counts();
    g_fl.del_in_cb = 1;
    int s2 = fl_post(&ev, pa);
    fl_run_until_reported(&ev);
    int rep2 = g_fl.reports;
    int can2 = g_ord.cancels;
    close(s2);

    /* 3. Re-armed with kl_watcher_mod after the report (as the client does once connected), then
     *    deleted. */
    fl_reset_counts();
    int s3 = fl_post(&ev, pa);
    fl_run_until_reported(&ev);
    int rep3 = g_fl.reports;
    int mod3 = kl_watcher_mod(&ev, s3, KL_EVENT_READ);
    for (int i = 0; i < 3; i++)
        kl_event_ctx_run(&ev, 16, 5);
    kl_watcher_del(&ev, s3);
    int can3 = g_ord.cancels;
    close(s3);

    /* 4. Deleted while the connect is posted: cancelled once, on the open descriptor, and the
     *    connect never reports. */
    fl_reset_counts();
    int s4 = fl_post(&ev, pa);
    kl_watcher_del(&ev, s4);
    int can4 = g_ord.cancels, live4 = g_ord.cancel_live, gone4 = g_ord.cancel_gone;
    close(s4);
    for (int i = 0; i < 20; i++)
        kl_event_ctx_run(&ev, 16, 5);
    int rep4 = g_fl.reports;

    kl_event_ctx_free(&ev);
    close(lfd);
    unlink(pa);

    ASSERT_TRUE(s1 >= 0 && s2 >= 0 && s3 >= 0 && s4 >= 0);
    ASSERT_EQ(4, g_ord.connects);
    ASSERT_EQ(1, rep1);
    ASSERT_EQ((int)KL_EVENT_WRITE, (int)mask1);   /* connected */
    ASSERT_EQ(0, can1);
    ASSERT_EQ(1, rep2);
    ASSERT_EQ(0, can2);
    ASSERT_EQ(1, rep3);
    ASSERT_EQ(0, mod3);
    ASSERT_EQ(0, can3);
    ASSERT_EQ(1, can4);
    ASSERT_EQ(1, live4);
    ASSERT_EQ(0, gone4);
    ASSERT_EQ(0, rep4);
}

/* 5. A pooled request over TCP that completes: its connect reported, its connection goes back to
 *    the pool (client_release_transport with reuse) and then out of it at the pool's free; no
 *    delete on the way cancels anything. */
UTEST(unix_socket, pooled_request_released_to_its_pool_cancels_no_connect) {
    KlHttpServer srv;
    KlHttpServerConfig scfg = { .port = 0, .bind_addr = "127.0.0.1", .max_connections = 4 };
    ASSERT_EQ(0, kl_http_server_init(&srv, &scfg));
    kl_http_server_route(&srv, "GET", "/hello", unix_handle_hello, NULL, NULL);
    pthread_t tid;
    ASSERT_EQ(0, pthread_create(&tid, NULL, unix_server_thread, &srv));
    int port = 0;
    for (int i = 0; i < 200 && (port = kl_http_server_bound_port(&srv)) <= 0; i++)
        usleep(5000);

    KlAllocator a = kl_allocator_default();
    KlEventCtx ev;
    int r = ord_ctx_init(&ev, &a);
    if (r != 1) {
        kl_http_server_stop(&srv);
        pthread_join(tid, NULL);
        kl_http_server_free(&srv);
        ASSERT_EQ(0, r);
        UTEST_SKIP("a readiness backend posts no connect");
    }
    char url[64];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/hello", port);

    KlHttpClientPool pool;
    int pool_ok = kl_http_client_pool_init(&pool, NULL, &a, &ev) == 0;
    UnixAsyncCtx pctx;
    memset(&pctx, 0, sizeof(pctx));
    KlHttpClient *pc = pool_ok ? kl_http_client_start_pooled(&pool, &ev, &a, NULL, "GET", url,
                                                             NULL, 0, NULL, 0, unix_async_done, &pctx)
                               : NULL;
    int done = pc ? unix_run_until_done(&ev, &pctx, 3000) : -1;
    int cancels_at_release = g_ord.cancels;
    if (pc)
        kl_http_client_free(pc);
    if (pool_ok)
        kl_http_client_pool_free(&pool);
    for (int i = 0; i < 3; i++)
        kl_event_ctx_run(&ev, 16, 5);
    int cancels_after_pool = g_ord.cancels;
    kl_event_ctx_free(&ev);
    kl_http_server_stop(&srv);
    pthread_join(tid, NULL);
    kl_http_server_free(&srv);

    ASSERT_TRUE(port > 0);
    ASSERT_TRUE(pool_ok);
    ASSERT_TRUE(pc != NULL);
    ASSERT_EQ(0, done);
    ASSERT_EQ(0, pctx.error);
    ASSERT_EQ(200, pctx.status);
    ASSERT_EQ(1, g_ord.connects);
    ASSERT_EQ(0, cancels_at_release);
    ASSERT_EQ(0, cancels_after_pool);
}

#endif /* !KEEL_NO_COMPLETION */

UTEST(unix_socket, redirect_follows_over_http_unix) {
    char path[108];
    test_sock_path(path, sizeof(path), "redir");
    unlink(path);

    KlHttpServer srv;
    KlHttpServerConfig cfg = {
        .unix_socket_path = path,
        .unix_socket_unlink = 1,
        .max_connections = 4,
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/hello", unix_handle_hello, NULL, NULL);
    kl_http_server_route(&srv, "GET", "/go", unix_handle_redirect, NULL, NULL);

    pthread_t tid;
    ASSERT_EQ(0, pthread_create(&tid, NULL, unix_server_thread, &srv));
    int probe = connect_unix_retry(path, 200);
    ASSERT_TRUE(probe >= 0);
    close(probe);

    char enc[220];
    pct_encode_path(path, enc, sizeof(enc));
    char url[300];
    snprintf(url, sizeof(url), "http+unix://%s/go", enc);

    KlAllocator a = kl_allocator_default();
    KlHttpClientResponse resp;
    /* /go → 302 → relative /hello → 200; redirect resolution keeps the
     * http+unix authority. */
    int rc = kl_http_redirect_request(&a, NULL, NULL, "GET", url,
                                 NULL, 0, NULL, 0, &resp);
    ASSERT_EQ(0, rc);
    ASSERT_EQ(200, resp.status);
    ASSERT_TRUE(resp.body != NULL && strstr(resp.body, "\"ok\":true") != NULL);
    kl_http_client_response_free(&resp);

    kl_http_server_stop(&srv);
    pthread_join(tid, NULL);
    kl_http_server_free(&srv);
}

/* A redirect from one AF_UNIX socket to ANOTHER is cross-origin: they are different servers. Both
 * URLs have no host and no port, which the origin check used to compare as equal, so the caller's
 * Authorization followed a protocol-relative redirect to the second socket. That redirect is now
 * refused outright: a protocol-relative Location names a network host, and against a "+unix" base
 * it would be reinterpreted as a socket path, so kl_url_resolve rejects it (an absolute http+unix
 * Location is not followed either). With the hop refused, the credential stripping that applies to
 * a cross-origin hop is moot: the second socket never receives the request at all. */
static char g_x10_location[300];
static int  g_x10_saw_auth = -1;
static void x10_handle_go(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_status(res, 302);
    kl_http_response_header(res, "Location", g_x10_location);
    kl_http_response_body_borrow(res, "moved", 5);
}
static void x10_handle_creds(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    g_x10_saw_auth = kl_http_request_header(req, "Authorization") != NULL;
    kl_http_response_json(res, 200, "{\"ok\":true}", 11);
}

UTEST(unix_socket, redirect_to_another_socket_is_refused) {
    char pa[108], pb[108];
    test_sock_path(pa, sizeof(pa), "x10a");
    test_sock_path(pb, sizeof(pb), "x10b");
    unlink(pa); unlink(pb);

    KlHttpServer sa, sb;
    KlHttpServerConfig ca = { .unix_socket_path = pa, .unix_socket_unlink = 1, .max_connections = 4 };
    KlHttpServerConfig cb = { .unix_socket_path = pb, .unix_socket_unlink = 1, .max_connections = 4 };
    ASSERT_EQ(0, kl_http_server_init(&sa, &ca));
    ASSERT_EQ(0, kl_http_server_init(&sb, &cb));
    kl_http_server_route(&sa, "GET", "/go", x10_handle_go, NULL, NULL);
    kl_http_server_route(&sb, "GET", "/creds", x10_handle_creds, NULL, NULL);

    char ea[220], eb[220];
    pct_encode_path(pa, ea, sizeof(ea));
    pct_encode_path(pb, eb, sizeof(eb));
    /* Protocol-relative, naming the other socket's path where a host would go. */
    snprintf(g_x10_location, sizeof(g_x10_location), "//%s/creds", eb);
    g_x10_saw_auth = -1;

    pthread_t ta, tb;
    ASSERT_EQ(0, pthread_create(&ta, NULL, unix_server_thread, &sa));
    ASSERT_EQ(0, pthread_create(&tb, NULL, unix_server_thread, &sb));
    int probe = connect_unix_retry(pa, 200); ASSERT_TRUE(probe >= 0); close(probe);
    probe = connect_unix_retry(pb, 200);     ASSERT_TRUE(probe >= 0); close(probe);

    char url[300];
    snprintf(url, sizeof(url), "http+unix://%s/go", ea);
    KlHttpClientHeader hdrs[] = { { "Authorization", "Bearer secret" } };
    KlAllocator a = kl_allocator_default();
    KlHttpClientResponse resp;
    memset(&resp, 0, sizeof resp);
    int rc = kl_http_redirect_request(&a, NULL, NULL, "GET", url, hdrs, 1, NULL, 0, &resp);
    KlError err = resp.error;
    if (rc == 0) kl_http_client_response_free(&resp);

    kl_http_server_stop(&sa); kl_http_server_stop(&sb);
    pthread_join(ta, NULL); pthread_join(tb, NULL);
    kl_http_server_free(&sa); kl_http_server_free(&sb);
    ASSERT_NE(0, rc);                              /* the protocol-relative hop is refused */
    ASSERT_EQ((int)KL_ERR_URL, (int)err);          /* as a Location that cannot be resolved */
    ASSERT_EQ(-1, g_x10_saw_auth);                 /* the second socket never got the request */
}

UTEST(unix_socket, websocket_connects_over_ws_unix) {
    char path[108];
    test_sock_path(path, sizeof(path), "wsunix");
    unlink(path);

    KlHttpServer srv;
    KlHttpServerConfig cfg = {
        .unix_socket_path = path,
        .unix_socket_unlink = 1,
        .max_connections = 4,
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));

    g_ws_srv_cred_rc = -2;
    KlWsServerConfig ws_cfg;
    kl_ws_server_config_init(&ws_cfg);
    ws_cfg.callbacks.on_open = ws_srv_on_open;
    ws_cfg.callbacks.on_message = ws_srv_on_message;
    ASSERT_EQ(0, kl_http_server_ws_upgrade(&srv, "/ws", &ws_cfg));

    pthread_t tid;
    ASSERT_EQ(0, pthread_create(&tid, NULL, unix_server_thread, &srv));
    int probe = connect_unix_retry(path, 200);
    ASSERT_TRUE(probe >= 0);
    close(probe);

    char enc[220];
    pct_encode_path(path, enc, sizeof(enc));
    char url[300];
    snprintf(url, sizeof(url), "ws+unix://%s/ws", enc);

    KlAllocator a = kl_allocator_default();
    KlEventCtx ev;
    ASSERT_EQ(0, kl_event_ctx_init(&ev, &a));

    WsCliCtx wc;
    memset(&wc, 0, sizeof(wc));
    KlWsClientCallbacks cbs = {
        .on_open = ws_cli_on_open,
        .on_message = ws_cli_on_message,
        .on_close = ws_cli_on_close,
    };
    KlWsClientConn *ws = kl_ws_client_connect(&ev, &a, NULL, url, &cbs, &wc);
    ASSERT_TRUE(ws != NULL);

    int elapsed = 0;
    while (!wc.got_msg && elapsed < 3000) {
        if (kl_event_ctx_run(&ev, 16, 50) < 0) break;
        elapsed += 50;
    }
    ASSERT_TRUE(wc.open);
    ASSERT_TRUE(wc.got_msg);
    ASSERT_STREQ(wc.msg, "ping");   /* echoed back */
    /* Server read the peer's creds on the live (post-upgrade) WS connection. */
    ASSERT_EQ(0, g_ws_srv_cred_rc);
    ASSERT_EQ((long)getuid(), g_ws_srv_cred.uid);

    kl_ws_client_free(ws);
    kl_event_ctx_free(&ev);
    kl_http_server_stop(&srv);
    pthread_join(tid, NULL);
    kl_http_server_free(&srv);
}

UTEST(unix_socket, tls_over_https_unix) {
    char path[108];
    test_sock_path(path, sizeof(path), "tlsunix");
    unlink(path);

    KlTlsConfig srv_tls = { .factory = mock_tls_create };
    KlHttpServer srv;
    KlHttpServerConfig cfg = {
        .unix_socket_path = path,
        .unix_socket_unlink = 1,
        .max_connections = 4,
        .tls = &srv_tls,
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/hello", unix_handle_hello, NULL, NULL);

    pthread_t tid;
    ASSERT_EQ(0, pthread_create(&tid, NULL, unix_server_thread, &srv));
    int probe = connect_unix_retry(path, 200);
    ASSERT_TRUE(probe >= 0);
    close(probe);

    char enc[220];
    pct_encode_path(path, enc, sizeof(enc));
    char url[300];
    snprintf(url, sizeof(url), "https+unix://%s/hello", enc);

    /* Client speaks TLS (passthrough) over the UNIX socket; SNI defaults to
     * "localhost". Exercises the https+unix connect + handshake path. */
    KlTlsConfig cli_tls = { .factory = mock_tls_create };
    KlHttpClientConfig ccfg;
    memset(&ccfg, 0, sizeof(ccfg));
    ccfg.tls = &cli_tls;

    KlAllocator a = kl_allocator_default();
    KlHttpClientResponse resp;
    int rc = kl_http_client_request(&a, &ccfg, "GET", url, NULL, 0, NULL, 0, &resp);
    ASSERT_EQ(0, rc);
    ASSERT_EQ(200, resp.status);
    ASSERT_TRUE(resp.body != NULL && strstr(resp.body, "\"ok\":true") != NULL);
    kl_http_client_response_free(&resp);

    kl_http_server_stop(&srv);
    pthread_join(tid, NULL);
    kl_http_server_free(&srv);
}

/* An AF_UNIX connect usually completes at once. The async clients used to treat that as "connected,
 * go send", skipping the post-connect path, so an https+unix / wss+unix request went out in
 * PLAINTEXT with no TLS session at all. The mock TLS is a passthrough, so the server's reply looks the
 * same either way; the proof is whether the client created a TLS session. */
static int g_cli_tls_sessions;
static KlTls *counting_tls_create(KlTlsCtx *ctx, KlAllocator *alloc) {
    g_cli_tls_sessions++;
    return mock_tls_create(ctx, alloc);
}

UTEST(unix_socket, async_https_unix_engages_tls) {
    char path[108];
    test_sock_path(path, sizeof(path), "atlsunix");
    unlink(path);

    KlTlsConfig srv_tls = { .factory = mock_tls_create };
    static KlHttpServer srv;   /* outlives an ASSERT early return: the server thread uses it */
    KlHttpServerConfig cfg = {
        .unix_socket_path = path,
        .unix_socket_unlink = 1,
        .max_connections = 4,
        .tls = &srv_tls,
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    kl_http_server_route(&srv, "GET", "/hello", unix_handle_hello, NULL, NULL);
    pthread_t tid;
    ASSERT_EQ(0, pthread_create(&tid, NULL, unix_server_thread, &srv));
    int probe = connect_unix_retry(path, 200);
    ASSERT_TRUE(probe >= 0);
    close(probe);

    char enc[220];
    pct_encode_path(path, enc, sizeof(enc));
    char url[300];
    snprintf(url, sizeof(url), "https+unix://%s/hello", enc);

    KlTlsConfig cli_tls = { .factory = counting_tls_create };
    KlHttpClientConfig ccfg;
    memset(&ccfg, 0, sizeof(ccfg));
    ccfg.tls = &cli_tls;
    KlAllocator a = kl_allocator_default();
    KlEventCtx ev;
    ASSERT_EQ(0, kl_event_ctx_init(&ev, &a));

    g_cli_tls_sessions = 0;
    UnixAsyncCtx actx;
    memset(&actx, 0, sizeof(actx));
    KlHttpClient *c = kl_http_client_start(&ev, &a, &ccfg, "GET", url,
                                  NULL, 0, NULL, 0, unix_async_done, &actx);
    ASSERT_TRUE(c != NULL);
    ASSERT_EQ(0, unix_run_until_done(&ev, &actx, 3000));
    ASSERT_EQ(0, actx.error);
    ASSERT_EQ(200, actx.status);
    ASSERT_EQ(1, g_cli_tls_sessions);          /* the request went through a TLS session */
    kl_http_client_free(c);

    kl_event_ctx_free(&ev);
    kl_http_server_stop(&srv);
    pthread_join(tid, NULL);
    kl_http_server_free(&srv);
}

UTEST(unix_socket, wss_unix_engages_tls) {
    char path[108];
    test_sock_path(path, sizeof(path), "wssunix");
    unlink(path);

    KlTlsConfig srv_tls = { .factory = mock_tls_create };
    static KlHttpServer srv;   /* outlives an ASSERT early return: the server thread uses it */
    KlHttpServerConfig cfg = {
        .unix_socket_path = path,
        .unix_socket_unlink = 1,
        .max_connections = 4,
        .tls = &srv_tls,
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    KlWsServerConfig ws_cfg;
    kl_ws_server_config_init(&ws_cfg);
    ws_cfg.callbacks.on_open = ws_srv_on_open;
    ws_cfg.callbacks.on_message = ws_srv_on_message;
    ASSERT_EQ(0, kl_http_server_ws_upgrade(&srv, "/ws", &ws_cfg));
    pthread_t tid;
    ASSERT_EQ(0, pthread_create(&tid, NULL, unix_server_thread, &srv));
    int probe = connect_unix_retry(path, 200);
    ASSERT_TRUE(probe >= 0);
    close(probe);

    char enc[220];
    pct_encode_path(path, enc, sizeof(enc));
    char url[300];
    snprintf(url, sizeof(url), "wss+unix://%s/ws", enc);

    KlAllocator a = kl_allocator_default();
    KlEventCtx ev;
    ASSERT_EQ(0, kl_event_ctx_init(&ev, &a));
    KlTlsConfig cli_tls = { .factory = counting_tls_create };
    KlWsClientConfig wcfg;
    memset(&wcfg, 0, sizeof(wcfg));
    wcfg.tls = &cli_tls;

    g_cli_tls_sessions = 0;
    WsCliCtx wc;
    memset(&wc, 0, sizeof(wc));
    KlWsClientCallbacks cbs = {
        .on_open = ws_cli_on_open,
        .on_message = ws_cli_on_message,
        .on_close = ws_cli_on_close,
    };
    KlWsClientConn *ws = kl_ws_client_connect(&ev, &a, &wcfg, url, &cbs, &wc);
    ASSERT_TRUE(ws != NULL);
    int elapsed = 0;
    while (!wc.got_msg && elapsed < 3000) {
        if (kl_event_ctx_run(&ev, 16, 50) < 0) break;
        elapsed += 50;
    }
    ASSERT_TRUE(wc.open);
    ASSERT_TRUE(wc.got_msg);
    ASSERT_STREQ(wc.msg, "ping");
    ASSERT_EQ(1, g_cli_tls_sessions);          /* the upgrade and frames went through TLS */

    kl_ws_client_free(ws);
    kl_event_ctx_free(&ev);
    kl_http_server_stop(&srv);
    pthread_join(tid, NULL);
    kl_http_server_free(&srv);
}

UTEST(unix_socket, socket_group_is_applied) {
    struct group *g = getgrgid(getgid());
    if (!g || !g->gr_name)
        UTEST_SKIP("no group name for current gid");
    char grpname[128];
    snprintf(grpname, sizeof(grpname), "%s", g->gr_name);

    char path[108];
    test_sock_path(path, sizeof(path), "grp");
    unlink(path);

    KlHttpServer srv;
    KlHttpServerConfig cfg = {
        .unix_socket_path = path,
        .unix_socket_unlink = 1,
        .unix_socket_group = grpname,   /* our own group: allowed unprivileged */
        .unix_socket_mode = 0660,
        .max_connections = 4,
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));

    pthread_t tid;
    ASSERT_EQ(0, pthread_create(&tid, NULL, unix_server_thread, &srv));
    int probe = connect_unix_retry(path, 200);
    ASSERT_TRUE(probe >= 0);
    close(probe);

    struct stat st;
    ASSERT_EQ(0, stat(path, &st));
    ASSERT_EQ(getgid(), st.st_gid);
    ASSERT_EQ((mode_t)0660, (mode_t)(st.st_mode & 0777));

    kl_http_server_stop(&srv);
    pthread_join(tid, NULL);
    kl_http_server_free(&srv);
}

UTEST(unix_socket, unknown_owner_rejected) {
    char path[108];
    test_sock_path(path, sizeof(path), "badowner");
    unlink(path);

    KlHttpServer srv;
    KlHttpServerConfig cfg = {
        .unix_socket_path = path,
        .unix_socket_unlink = 1,
        .unix_socket_owner = "keel_no_such_user_zzz9",
        .max_connections = 4,
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    ASSERT_EQ(-1, kl_http_server_run(&srv));
    ASSERT_EQ(srv.last_error, KL_ERR_INVALID_ARG);
    kl_http_server_free(&srv);
    ASSERT_NE(0, access(path, F_OK));   /* socket unlinked on failure */
    unlink(path);
}

UTEST(unix_socket, unknown_group_rejected) {
    char path[108];
    test_sock_path(path, sizeof(path), "badgroup");
    unlink(path);

    KlHttpServer srv;
    KlHttpServerConfig cfg = {
        .unix_socket_path = path,
        .unix_socket_unlink = 1,
        .unix_socket_group = "keel_no_such_group_zzz9",
        .max_connections = 4,
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    ASSERT_EQ(-1, kl_http_server_run(&srv));
    ASSERT_EQ(srv.last_error, KL_ERR_INVALID_ARG);
    kl_http_server_free(&srv);
    unlink(path);
}

static int g_listen_fd;
static void sample_listen_fd(KlHttpServer *s, void *ud) {
    (void)ud;
    kl_atomic_store_int(&g_listen_fd, (int)s->listen_fd);
}

UTEST(unix_socket, listen_fd_is_cloexec) {
    char path[108];
    test_sock_path(path, sizeof(path), "cloexec");
    unlink(path);

    KlHttpServer srv;
    KlHttpServerConfig cfg = {
        .unix_socket_path = path,
        .unix_socket_unlink = 1,
        .max_connections = 4,
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    KlTestStatsProbe lp;                       /* the listen fd is the loop's: sample it there */
    ASSERT_EQ(0, kl_test_stats_probe_init(&lp, &srv));
    lp.on_loop = sample_listen_fd;
    kl_atomic_store_int(&g_listen_fd, -1);

    pthread_t tid;
    ASSERT_EQ(0, pthread_create(&tid, NULL, unix_server_thread, &srv));
    int probe = connect_unix_retry(path, 200);
    ASSERT_TRUE(probe >= 0);
    close(probe);

    KlHttpServerStats st;
    ASSERT_EQ(0, kl_test_stats_probe_get(&lp, &st));
    int fdflags = fcntl(kl_atomic_load_int(&g_listen_fd), F_GETFD);
    ASSERT_TRUE(fdflags >= 0);
    ASSERT_TRUE((fdflags & FD_CLOEXEC) != 0);

    kl_http_server_stop(&srv);
    pthread_join(tid, NULL);
    kl_test_stats_probe_free(&lp);
    kl_http_server_free(&srv);
}

/* ── Hardened AF_UNIX node-cleanup (docs/archive/designs/unix_socket_cleanup_security_design.md) ──────────
 *
 * These verify the trust-boundary guarantee the implementation can actually provide: unsafe
 * parents are rejected before any mutation, a pre-validation replacement is refused, and a
 * dev/ino mismatch at teardown is refused. They do NOT attempt to prove act-iff-inode atomicity
 * (which does not exist); a same-trust-domain swap after validation is an accepted residual. */

static void test_dir_path(char *buf, size_t buflen, const char *name) {
    snprintf(buf, buflen, "./keel-%ld-%sdir", (long)getpid(), name);
}

/* A usable different-uid for Tier-B / chown tests, or 0 if none (skip). */
static int test_foreign_uid(uid_t *out) {
    struct passwd *pw = getpwnam("nobody");
    if (!pw || pw->pw_uid == geteuid())
        return 0;
    *out = pw->pw_uid;
    return 1;
}

/* Tier A: a group/other-writable, non-sticky parent dir must fail closed when cleanup is enabled. */
UTEST(unix_socket, hardened_group_writable_parent_fails_closed) {
    char dir[80], path[160];
    test_dir_path(dir, sizeof(dir), "gw");
    rmdir(dir);
    ASSERT_EQ(0, mkdir(dir, 0700));
    ASSERT_EQ(0, chmod(dir, 0777));                 /* world-writable, NO sticky bit */
    snprintf(path, sizeof(path), "%s/x.sock", dir);

    KlHttpServer srv;
    KlHttpServerConfig cfg = {
        .transport = KL_HTTP_SERVER_TRANSPORT_UNIX,
        .unix_socket_path = path,
        .unix_socket_unlink = 1,
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    ASSERT_EQ(-1, kl_http_server_run(&srv));        /* fail closed: no mutation attempted */
    ASSERT_EQ(srv.last_error, KL_ERR_BIND);
    kl_http_server_free(&srv);

    ASSERT_NE(0, access(path, F_OK));               /* nothing was created */
    rmdir(dir);
}

/* The bind() syscall itself denied (EACCES: a parent we own and trust, but cannot write), not a trust
 * refusal. kl_http_server_run fails closed with KL_ERR_BIND, creates nothing, leaves the server not
 * running, and the server tears down cleanly afterwards, through the stop + free a caller issues
 * after a server thread returns. A sandbox that denies AF_UNIX bind takes this path. */
UTEST(unix_socket, denied_bind_fails_closed_and_frees_cleanly) {
    if (geteuid() == 0)
        UTEST_SKIP("root ignores the directory permission that denies the bind");
    for (int unlink_stale = 0; unlink_stale <= 1; unlink_stale++) {
        char dir[80], path[160];
        test_dir_path(dir, sizeof(dir), unlink_stale ? "denyu" : "deny");
        rmdir(dir);
        ASSERT_EQ(0, mkdir(dir, 0700));
        ASSERT_EQ(0, chmod(dir, 0500));             /* trusted, but bind() cannot create the node */
        snprintf(path, sizeof(path), "%s/x.sock", dir);

        KlHttpServer srv;
        KlHttpServerConfig cfg = {
            .transport = KL_HTTP_SERVER_TRANSPORT_UNIX,
            .unix_socket_path = path,
            .unix_socket_unlink = unlink_stale,
            .unix_socket_mode = 0600,               /* a post-bind mutation that must not be reached */
            .max_connections = 4,
        };
        ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
        EXPECT_EQ(-1, kl_http_server_run(&srv));
        EXPECT_EQ(srv.last_error, KL_ERR_BIND);
        EXPECT_EQ(0, kl_http_server_draining(&srv));
        EXPECT_EQ(-1, kl_http_server_run(&srv));    /* run once per init, even after a failed run */
        kl_http_server_stop(&srv);                  /* what a caller does once its thread returns */
        kl_http_server_free(&srv);

        EXPECT_NE(0, access(path, F_OK));           /* nothing was created */
        chmod(dir, 0700);
        rmdir(dir);
    }
}

/* Tier B: transferring ownership to a foreign uid rejects a sticky shared parent (which Tier A
 * would accept), because the foreign owner could then race entry substitution. */
UTEST(unix_socket, hardened_tier_b_rejects_sticky_shared_parent) {
    uid_t foreign;
    if (!test_foreign_uid(&foreign)) {
        UTEST_SKIP("no usable foreign uid (nobody) for the Tier-B check");
        return;
    }
    char dir[80], path[160];
    test_dir_path(dir, sizeof(dir), "sticky");
    rmdir(dir);
    ASSERT_EQ(0, mkdir(dir, 0700));
    ASSERT_EQ(0, chmod(dir, 01777));                /* sticky + world-writable (a /tmp-like dir) */
    snprintf(path, sizeof(path), "%s/x.sock", dir);

    KlHttpServer srv;
    KlHttpServerConfig cfg = {
        .transport = KL_HTTP_SERVER_TRANSPORT_UNIX,
        .unix_socket_path = path,
        .unix_socket_unlink = 1,
        .unix_socket_owner = "nobody",              /* ownership transfer -> Tier B */
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    ASSERT_EQ(-1, kl_http_server_run(&srv));        /* Tier B rejects the sticky shared dir */
    ASSERT_EQ(srv.last_error, KL_ERR_BIND);
    kl_http_server_free(&srv);

    ASSERT_NE(0, access(path, F_OK));
    rmdir(dir);
}

/* Path validation: trailing slash and "."/".." leaves are rejected before any filesystem action. */
UTEST(unix_socket, hardened_path_edge_cases_invalid) {
    const char *bad[] = { "./keel-slash.sock/", ".", ".." };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        KlHttpServer srv;
        KlHttpServerConfig cfg = {
            .transport = KL_HTTP_SERVER_TRANSPORT_UNIX,
            .unix_socket_path = bad[i],
            .unix_socket_unlink = 1,                /* force the hardened path */
        };
        ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
        ASSERT_EQ(-1, kl_http_server_run(&srv));
        ASSERT_EQ(srv.last_error, KL_ERR_INVALID_ARG);
        kl_http_server_free(&srv);
    }
}

/* Pre-validation replacement: a symlink at the path is refused (fstatat NOFOLLOW sees a non-socket)
 * and neither the link nor its target is removed. */
UTEST(unix_socket, hardened_symlink_at_path_refused) {
    char path[108], target[108];
    test_sock_path(path, sizeof(path), "symlink");
    snprintf(target, sizeof(target), "./keel-%ld-symtarget", (long)getpid());
    unlink(path); unlink(target);

    FILE *f = fopen(target, "w");                   /* a real file the symlink points at */
    ASSERT_TRUE(f != NULL);
    fclose(f);
    ASSERT_EQ(0, symlink(target, path));

    KlHttpServer srv;
    KlHttpServerConfig cfg = {
        .transport = KL_HTTP_SERVER_TRANSPORT_UNIX,
        .unix_socket_path = path,
        .unix_socket_unlink = 1,
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    ASSERT_EQ(-1, kl_http_server_run(&srv));        /* non-socket leaf: fail closed */
    ASSERT_EQ(srv.last_error, KL_ERR_BIND);
    kl_http_server_free(&srv);

    struct stat st;
    ASSERT_EQ(0, lstat(path, &st));                 /* the symlink survives */
    ASSERT_TRUE(S_ISLNK(st.st_mode));
    ASSERT_EQ(0, access(target, F_OK));             /* the target was never followed/removed */
    unlink(path); unlink(target);
}

/* Teardown identity: if the node is replaced (same uid) after bind, teardown refuses to remove the
 * replacement because its dev/ino no longer match the bound node. */
UTEST(unix_socket, hardened_teardown_keeps_replaced_node) {
    char path[108];
    test_sock_path(path, sizeof(path), "devino");
    unlink(path);

    KlHttpServer srv;
    KlHttpServerConfig cfg = {
        .transport = KL_HTTP_SERVER_TRANSPORT_UNIX,
        .unix_socket_path = path,
        .unix_socket_unlink = 1,
        .max_connections = 4,
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    pthread_t tid;
    ASSERT_EQ(0, pthread_create(&tid, NULL, unix_server_thread, &srv));
    int fd = connect_unix_retry(path, 200);
    ASSERT_TRUE(fd >= 0);
    close(fd);

    /* Replace the directory entry with a DIFFERENT socket inode (same uid, trusted cwd). */
    ASSERT_EQ(0, unlink(path));
    int replacement = create_bound_unix_socket(path);
    ASSERT_TRUE(replacement >= 0);
    struct stat before;
    ASSERT_EQ(0, stat(path, &before));

    kl_http_server_stop(&srv);
    pthread_join(tid, NULL);
    kl_http_server_free(&srv);                      /* teardown must refuse: dev/ino mismatch */

    struct stat after;
    ASSERT_EQ(0, stat(path, &after));               /* the replacement survives */
    ASSERT_EQ(before.st_ino, after.st_ino);
    close(replacement);
    unlink(path);
}

/* Failure-path cleanup: when a post-bind mutation fails (chown to a foreign uid without
 * privilege), the failure path removes ONLY the node we bound (validated), leaving no stray node. */
UTEST(unix_socket, hardened_failure_path_removes_only_owned_node) {
    uid_t foreign;
    if (geteuid() == 0 || !test_foreign_uid(&foreign)) {
        UTEST_SKIP("needs an unprivileged process and a foreign uid to force a chown failure");
        return;
    }
    /* Private 0700 dir (owned by us, no group/other write) so Tier B passes and we reach chown. */
    char dir[80], path[160];
    test_dir_path(dir, sizeof(dir), "p4");
    rmdir(dir);
    ASSERT_EQ(0, mkdir(dir, 0700));
    snprintf(path, sizeof(path), "%s/x.sock", dir);

    KlHttpServer srv;
    KlHttpServerConfig cfg = {
        .transport = KL_HTTP_SERVER_TRANSPORT_UNIX,
        .unix_socket_path = path,
        .unix_socket_owner = "nobody",              /* chown to a foreign uid -> EPERM unprivileged */
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    ASSERT_EQ(-1, kl_http_server_run(&srv));        /* chown fails -> failure-path cleanup */
    ASSERT_EQ(srv.last_error, KL_ERR_BIND);
    kl_http_server_free(&srv);

    ASSERT_NE(0, access(path, F_OK));               /* our bound node was removed, nothing stray left */
    rmdir(dir);
}

/* Every path component is trust-validated, not only the final parent: an untrusted INTERMEDIATE
 * directory fails closed even when the immediate parent is private. (POSIX has no bindat(), so the
 * whole chain the textual bind() re-resolves must be anchored.) */
UTEST(unix_socket, hardened_untrusted_intermediate_component_fails_closed) {
    char mid[96], sub[160], path[220];
    snprintf(mid, sizeof(mid), "./keel-%ld-imid", (long)getpid());
    snprintf(sub, sizeof(sub), "%s/sub", mid);
    rmdir(sub); rmdir(mid);
    ASSERT_EQ(0, mkdir(mid, 0700));
    ASSERT_EQ(0, chmod(mid, 0777));                 /* untrusted intermediate (world-writable, no sticky) */
    ASSERT_EQ(0, mkdir(sub, 0700));                 /* private immediate parent */
    snprintf(path, sizeof(path), "%s/x.sock", sub);

    KlHttpServer srv;
    KlHttpServerConfig cfg = {
        .transport = KL_HTTP_SERVER_TRANSPORT_UNIX,
        .unix_socket_path = path,
        .unix_socket_unlink = 1,
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    ASSERT_EQ(-1, kl_http_server_run(&srv));        /* walk rejects the intermediate: fail closed */
    ASSERT_EQ(srv.last_error, KL_ERR_BIND);
    kl_http_server_free(&srv);

    ASSERT_NE(0, access(path, F_OK));
    rmdir(sub); rmdir(mid);
}

/* Relative-path behavior: the path is anchored to the current working directory (opened during the
 * walk); bind resolves the relative sun_path against the process cwd. Safe under the documented
 * precondition that the process does not chdir() concurrently (KEEL's single-threaded server model).
 * Here a relative path with a mode mutation binds and the node is created under cwd. */
UTEST(unix_socket, hardened_relative_path_binds_under_cwd) {
    char path[108];
    test_sock_path(path, sizeof(path), "rel");      /* "./keel-...sock": relative, under cwd */
    unlink(path);

    KlHttpServer srv;
    KlHttpServerConfig cfg = {
        .unix_socket_path = path,
        .unix_socket_unlink = 1,
        .unix_socket_mode = 0660,                   /* forces the hardened, cwd-anchored path */
        .max_connections = 4,
    };
    ASSERT_EQ(0, kl_http_server_init(&srv, &cfg));
    pthread_t tid;
    ASSERT_EQ(0, pthread_create(&tid, NULL, unix_server_thread, &srv));
    int fd = connect_unix_retry(path, 200);
    ASSERT_TRUE(fd >= 0);                            /* the node was created at the cwd-relative path */
    close(fd);
    struct stat stt;
    ASSERT_EQ(0, stat(path, &stt));
    ASSERT_TRUE(S_ISSOCK(stt.st_mode));

    kl_http_server_stop(&srv);
    pthread_join(tid, NULL);
    kl_http_server_free(&srv);
    ASSERT_NE(0, access(path, F_OK));               /* owned-node teardown removed it */
}

/* Recursively remove a test-owned directory tree (best-effort; operates only on our mkdtemp dir). */
static void rm_rf(const char *path) {
    DIR *d = opendir(path);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
                continue;
            char child[4096];
            snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
            struct stat st;
            if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode))
                rm_rf(child);
            else
                unlink(child);
        }
        closedir(d);
    }
    rmdir(path);
}

/*
 * The hardened AF_UNIX bind validates the trust of EVERY component of the socket path (see
 * docs/archive/designs/unix_socket_cleanup_security_design.md section 5.3). The relative-path tests below
 * bind "./keel-*.sock" under the process cwd, so they require a cwd whose whole ancestor chain is
 * trusted (owned by us, not group/other writable). An environment-default cwd is NOT guaranteed to
 * be trusted -- e.g. a CI container owns the workspace as a foreign uid, which the hardened walk
 * correctly refuses. So the suite runs from a private, verified 0700 directory we own, and restores
 * the original cwd on the single exit path.
 */
UTEST_STATE();

int main(int argc, char *argv[]) {
    char orig_cwd[4096];
    if (!getcwd(orig_cwd, sizeof(orig_cwd))) { perror("getcwd"); return 99; }

    const char *tmp = getenv("TMPDIR");
    if (!tmp || !*tmp) tmp = "/tmp";
    char tmpl[4096];
    snprintf(tmpl, sizeof(tmpl), "%s/keel-unixtest-XXXXXX", tmp);
    char *dir = mkdtemp(tmpl);
    if (!dir) { perror("mkdtemp"); return 99; }

    /* Assert the private dir is ours and restrictive BEFORE binding anything under it. */
    struct stat st;
    if (stat(dir, &st) != 0) { perror("stat"); rmdir(dir); return 99; }
    if (st.st_uid != geteuid()) {
        fprintf(stderr, "test dir %s owner uid=%u != euid=%u\n",
                dir, (unsigned)st.st_uid, (unsigned)geteuid());
        rmdir(dir); return 99;
    }
    if ((st.st_mode & 0777) != 0700) {
        fprintf(stderr, "test dir %s mode 0%o is not 0700\n", dir, (unsigned)(st.st_mode & 0777));
        rmdir(dir); return 99;
    }
    if (chdir(dir) != 0) { perror("chdir"); rmdir(dir); return 99; }

    int rc = utest_main(argc, (const char *const *)argv);

    if (chdir(orig_cwd) != 0) perror("chdir restore");   /* restore cwd, then remove the tree */
    rm_rf(dir);
    return rc;
}
