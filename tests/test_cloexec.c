/*
 * test_cloexec.c: every descriptor or handle Keel creates is close-on-exec (non-inheritable).
 *
 * An embedder that spawns children (Hull does) must not hand them Keel's own descriptors: the event
 * loop's (epoll), the run-loop wakeup pipe, a thread pool's wakeup, a datagram socket. A leaked
 * descriptor keeps a pipe's write end open in a child, so the parent's reader never sees EOF, and it
 * holds kernel objects the child has no business with.
 *
 * POSIX. The deterministic check snapshots the open descriptors, creates a loop, a KlWakeup, a
 * KlThreadPool and a KlDatagram, and requires every NEW descriptor to carry FD_CLOEXEC. It is
 * generic, so a descriptor added to Keel later is covered without editing this test. Where fork/exec
 * is practical, a real exec'd child also confirms it did not inherit any of them. The child is this
 * test binary, re-exec'd in a probe mode that, as the first thing main does, asks fcntl(F_GETFD)
 * about each listed descriptor before it opens anything itself. (Not a shell: a shell opens and
 * saves descriptors of its own while it applies a redirection, so a probe like `(: <&10)` can
 * succeed on the shell's own copy of fd 10, as bash 3.2 does on macOS, and report an fd as
 * inherited that never was.) One deliberately inheritable sentinel descriptor rides along, and the
 * child must see it, so a probe that cannot see inherited descriptors fails instead of passing.
 * The child reports success with a distinctive exit code, and the binary is located by its own
 * absolute path (never by a PATH lookup of argv[0]), so an unrelated program that happens to run
 * in its place and exits 0 cannot make the check pass.
 *
 * Windows. The wakeup channel's socket handles must not be inheritable (HANDLE_FLAG_INHERIT clear).
 *
 * Both. The client transports (sync, async, WebSocket) create their socket through the provider seam
 * and must mark it through the seam too (kl_sock_set_cloexec), because a custom provider's socket op
 * need not be close-on-exec at creation. A probe provider hands out a deliberately INHERITABLE socket
 * and, at connect time, records whether the client has marked it by then.
 */
#include "utest.h"
#include "net_compat.h"   /* platform socket headers (winsock2 before windows.h) */
#include <keel/keel.h>
#include <keel/event_ctx.h>
#include <keel/wakeup.h>
#include <keel/thread_pool.h>
#include <keel/datagram.h>
#include <keel/datagram_detail.h>
#include <keel/socket.h>
#include <keel/http_client.h>
#include <keel/websocket_client.h>
#include "event_caps.h"   /* kl_internal_event_caps: the async probes need a readiness loop */
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#include <sys/wait.h>
#include <limits.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>   /* _NSGetExecutablePath */
#endif

#define MAX_FD 1024
#define CLOEXEC_CHILD_FLAG "--cloexec-exec-child"
/* The child's exit codes. Only CHILD_OK passes; anything else (an exec failure, a crash, a
 * different program exiting 0) fails the test. */
#define CHILD_OK         42   /* nothing inherited, sentinel seen */
#define CHILD_INHERITED   1   /* a Keel descriptor was inherited */
#define CHILD_EXEC_FAIL   2   /* execv itself failed */
#define CHILD_NO_SENTINEL 3   /* the sentinel was not visible: the probe would be blind */
static const char *g_self;   /* this binary's absolute path, re-exec'd as the probe; NULL if unknown */
static void snapshot(unsigned char open_fd[MAX_FD]) {
    for (int fd = 0; fd < MAX_FD; fd++) open_fd[fd] = (fcntl(fd, F_GETFD) != -1);
}

UTEST(cloexec, every_descriptor_keel_creates_is_close_on_exec) {
    static unsigned char before[MAX_FD], after[MAX_FD];
    snapshot(before);

    KlAllocator a = kl_allocator_default();
    KlEventCtx ev;
    ASSERT_EQ(kl_event_ctx_init(&ev, &a), 0);              /* epoll / kqueue / io_uring ring */
    KlWakeup w;
    ASSERT_EQ(kl_wakeup_open(&w), 0);                       /* the run-loop wakeup pipe */
    KlThreadPoolConfig pc; memset(&pc, 0, sizeof pc); pc.num_workers = 1;
    KlThreadPool *pool = kl_thread_pool_create(&ev, &pc);   /* its own wakeup */
    ASSERT_TRUE(pool != NULL);
    KlDatagram dg;
    KlDatagramSocketConfig dc; memset(&dc, 0, sizeof dc);
    dc.ctx = &ev; dc.alloc = &a; dc.bind_addr = "127.0.0.1";
    ASSERT_EQ(kl_datagram_socket_init(&dg, &dc), 0);       /* a socket, through the provider */

    snapshot(after);
    int fresh = 0, leaking = 0;
    int list[64]; int nlist = 0;
    for (int fd = 0; fd < MAX_FD; fd++) {
        if (!after[fd] || before[fd]) continue;
        fresh++;
        if (nlist < 64) list[nlist++] = fd;
        if (!(fcntl(fd, F_GETFD) & FD_CLOEXEC)) {
            leaking++;
            fprintf(stderr, "  fd %d created by Keel is NOT close-on-exec\n", fd);
        }
    }
    ASSERT_GE(fresh, 3);                                    /* the check really saw Keel's fds */
    ASSERT_EQ(leaking, 0);

#if !defined(__COSMOPOLITAN__)
    /* The real consequence: an exec'd child must not have inherited any of them. A sentinel that IS
     * inheritable (dup clears FD_CLOEXEC) proves the child can see an inherited descriptor at all. */
    ASSERT_TRUE(g_self != NULL);   /* the binary's own absolute path could not be determined */
    int sentinel = dup(2);
    ASSERT_GE(sentinel, 0);
    ASSERT_EQ((fcntl(sentinel, F_GETFD) & FD_CLOEXEC), 0);
    char nums[66][16];
    const char *args[70]; int na = 0;
    args[na++] = g_self;
    args[na++] = CLOEXEC_CHILD_FLAG;
    snprintf(nums[0], sizeof nums[0], "%d", sentinel);
    args[na++] = nums[0];
    for (int i = 0; i < nlist; i++) {
        snprintf(nums[i + 1], sizeof nums[i + 1], "%d", list[i]);
        args[na++] = nums[i + 1];
    }
    args[na] = NULL;
    pid_t pid = fork();
    ASSERT_GE((int)pid, 0);
    if (pid == 0) { execv(g_self, (char *const *)args); _exit(CHILD_EXEC_FAIL); }
    int status = 0;
    ASSERT_EQ((int)waitpid(pid, &status, 0), (int)pid);
    close(sentinel);
    ASSERT_TRUE(WIFEXITED(status));
    ASSERT_EQ(WEXITSTATUS(status), CHILD_OK);   /* 1 inherited, 2 exec failed, 3 no sentinel */
#endif

    kl_datagram_close_begin(&dg);
    for (int i = 0; i < 200 && kl_datagram_close_state(&dg) != KL_DGRAM_CLOSE_CLOSED; i++)
        (void)kl_event_ctx_run(&ev, 16, 10);
    ASSERT_EQ(kl_datagram_free(&dg), 0);
    kl_thread_pool_free(pool);
    kl_wakeup_close(&w);
    kl_event_ctx_free(&ev);
}

#else  /* _WIN32 */

UTEST(cloexec, wakeup_handles_are_not_inheritable) {
    KlWakeup w;
    ASSERT_EQ(kl_wakeup_open(&w), 0);
    DWORD f = 0;
    ASSERT_TRUE(GetHandleInformation((HANDLE)(uintptr_t)w.rd, &f));
    ASSERT_EQ((int)(f & HANDLE_FLAG_INHERIT), 0);
    ASSERT_TRUE(GetHandleInformation((HANDLE)(uintptr_t)w.wr, &f));
    ASSERT_EQ((int)(f & HANDLE_FLAG_INHERIT), 0);
    kl_wakeup_close(&w);
}

#endif

/* ── The client transports mark their socket through the provider seam ── */

static int g_created, g_connects, g_inheritable_at_connect;

static int handle_inheritable(KlSocketHandle fd) {
#if defined(_WIN32)
    DWORD f = 0;
    if (!GetHandleInformation((HANDLE)(uintptr_t)fd, &f)) return -1;
    return (f & HANDLE_FLAG_INHERIT) ? 1 : 0;
#else
    int f = fcntl((int)fd, F_GETFD);
    if (f < 0) return -1;
    return (f & FD_CLOEXEC) ? 0 : 1;
#endif
}

/* A plain socket, forced INHERITABLE: what a custom provider may legitimately hand back. */
static KlSocketHandle probe_socket(void *ctx, int domain, int type, int protocol) {
    (void)ctx;
#if defined(_WIN32)
    SOCKET s = socket(domain, type, protocol);
    if (s == INVALID_SOCKET) return KL_INVALID_SOCKET;
    (void)SetHandleInformation((HANDLE)s, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
#else
    int s = socket(domain, type, protocol);
    if (s < 0) return KL_INVALID_SOCKET;
    int f = fcntl(s, F_GETFD);
    if (f >= 0) (void)fcntl(s, F_SETFD, f & ~FD_CLOEXEC);
#endif
    KlSocketHandle fd = (KlSocketHandle)s;
    if (handle_inheritable(fd) == 1) g_created++;   /* the probe really starts out inheritable */
    return fd;
}

/* Record the socket's state when the client connects, then refuse (nothing listens). */
static int probe_connect(void *ctx, KlSocketHandle fd, const KlSockAddr *addr) {
    (void)ctx; (void)addr;
    g_connects++;
    if (handle_inheritable(fd) != 0) g_inheritable_at_connect++;
#if defined(_WIN32)
    WSASetLastError(WSAECONNREFUSED);
#endif
    errno = ECONNREFUSED;
    return -1;
}

static const KlSocketOps g_probe_ops = { .name = "cloexec-probe", .socket = probe_socket,
                                         .connect = probe_connect };
static const KlSocketProvider g_probe = { &g_probe_ops, NULL, KL_SOCK_CAP_NATIVE_FD, NULL };

static void probe_reset(void) { g_created = 0; g_connects = 0; g_inheritable_at_connect = 0; }

UTEST(cloexec, sync_client_marks_its_socket) {
    probe_reset();
    KlAllocator a = kl_allocator_default();
    KlHttpClientConfig cfg; memset(&cfg, 0, sizeof cfg);
    cfg.sockets = &g_probe; cfg.timeout_ms = 2000;
    KlHttpClientResponse resp;
    int rc = kl_http_client_request(&a, &cfg, "GET", "http://127.0.0.1:9/", NULL, 0, NULL, 0, &resp);
    if (rc == 0) kl_http_client_response_free(&resp);
    ASSERT_GE(g_created, 1);
    ASSERT_GE(g_connects, 1);
    ASSERT_EQ(g_inheritable_at_connect, 0);   /* marked before connect: never handed to a child */
}

static int g_async_done;
static void async_done(KlHttpClient *c, void *ud) { (void)c; (void)ud; g_async_done = 1; }

UTEST(cloexec, async_client_marks_its_socket) {
    probe_reset();
    KlAllocator a = kl_allocator_default();
    KlEventCtx ev;
    ASSERT_EQ(kl_event_ctx_init(&ev, &a), 0);
    if (!(kl_internal_event_caps(kl_event_ctx_loop(&ev)) & KL_EVENT_CAP_READINESS)) {
        kl_event_ctx_free(&ev);   /* a native-fd probe cannot drive a completion loop */
        return;
    }
    ev.sockets = &g_probe;
    g_async_done = 0;
    KlHttpClient *c = kl_http_client_start(&ev, &a, NULL, "GET", "http://127.0.0.1:9/",
                                           NULL, 0, NULL, 0, async_done, NULL);
    for (int i = 0; i < 200 && c && !g_async_done; i++) (void)kl_event_ctx_run(&ev, 16, 10);
    if (c) kl_http_client_free(c);
    kl_event_ctx_free(&ev);
    ASSERT_GE(g_created, 1);
    ASSERT_GE(g_connects, 1);
    ASSERT_EQ(g_inheritable_at_connect, 0);
}

static int g_ws_done;
static void ws_on_error(KlWsClientConn *ws, const char *msg, void *ud) {
    (void)ws; (void)msg; (void)ud; g_ws_done = 1;
}

UTEST(cloexec, websocket_client_marks_its_socket) {
    probe_reset();
    KlAllocator a = kl_allocator_default();
    KlEventCtx ev;
    ASSERT_EQ(kl_event_ctx_init(&ev, &a), 0);
    if (!(kl_internal_event_caps(kl_event_ctx_loop(&ev)) & KL_EVENT_CAP_READINESS)) {
        kl_event_ctx_free(&ev);
        return;
    }
    ev.sockets = &g_probe;
    g_ws_done = 0;
    KlWsClientCallbacks cbs; memset(&cbs, 0, sizeof cbs);
    cbs.on_error = ws_on_error;
    KlWsClientConn *ws = kl_ws_client_connect(&ev, &a, NULL, "ws://127.0.0.1:9/", &cbs, NULL);
    for (int i = 0; i < 200 && ws && !g_ws_done; i++) (void)kl_event_ctx_run(&ev, 16, 10);
    if (ws) kl_ws_client_free(ws);
    kl_event_ctx_free(&ev);
    ASSERT_GE(g_created, 1);
    ASSERT_GE(g_connects, 1);
    ASSERT_EQ(g_inheritable_at_connect, 0);
}

#if !defined(_WIN32)
/* The exec'd child of every_descriptor_keel_creates_is_close_on_exec. argv: the sentinel, then the
 * descriptors Keel created. Runs before anything else in the process opens a descriptor, so an open
 * one can only have been inherited. Exit codes: the CHILD_* values above. */
static int cloexec_child(int n, const char *const fds[]) {
    int bad = 0;
    if (n < 1 || fcntl(atoi(fds[0]), F_GETFD) == -1) bad = CHILD_NO_SENTINEL;
    for (int i = 1; i < n; i++) {
        int fd = atoi(fds[i]);
        if (fcntl(fd, F_GETFD) != -1) {
            if (!bad) bad = CHILD_INHERITED;
            fprintf(stderr, "  fd %d created by Keel was inherited across exec\n", fd);
        }
    }
    if (bad == CHILD_NO_SENTINEL) fprintf(stderr, "  the inheritable sentinel fd was not visible in the child\n");
    return bad ? bad : CHILD_OK;
}

/* This binary's absolute path, without a PATH search: argv[0] may name another program. */
static const char *self_path(const char *argv0) {
#if defined(__linux__)
    (void)argv0;
    return "/proc/self/exe";   /* the exact binary, whatever argv[0] says */
#else
    static char resolved[PATH_MAX];
#if defined(__APPLE__)
    char exe[PATH_MAX];
    uint32_t size = sizeof exe;
    if (_NSGetExecutablePath(exe, &size) == 0 && realpath(exe, resolved)) return resolved;
#endif
    if (argv0 && strchr(argv0, '/') && realpath(argv0, resolved)) return resolved;
    return NULL;   /* found by a PATH lookup: refuse rather than guess (the test fails) */
#endif
}

UTEST_STATE();
int main(int argc, const char *const argv[]) {
    if (argc >= 2 && strcmp(argv[1], CLOEXEC_CHILD_FLAG) == 0) return cloexec_child(argc - 2, argv + 2);
    g_self = self_path(argv[0]);
    return utest_main(argc, argv);
}
#else
UTEST_MAIN();
#endif
