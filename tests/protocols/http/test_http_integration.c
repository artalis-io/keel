#include "utest.h"
#include "../../../src/protocols/http/http_conn_internal.h"
#include <keel/keel.h>
#include "net_compat.h"
#include "server_stats_probe.h"   /* kl_http_server_stats of a running server, from this thread */
#include "atomic_flags.h"        /* flags shared by loop callbacks and the test thread */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "platform_thread.h"   /* Keel PAL threads: portable to MSVC */
#include <signal.h>

static int test_port;  /* set by start_server / individual tests */

static void handle_hello(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_json(res, 200, "{\"msg\":\"hello\"}", 15);
}

static void handle_param(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    size_t id_len;
    const char *id = kl_http_request_param(req, "id", &id_len);
    static char body[256]; /* static: body must outlive handler for async writev */
    int n;
    if (id) {
        n = snprintf(body, sizeof(body),
                     "{\"id\":\"%.*s\",\"num_params\":%d}",
                     (int)id_len, id, req->num_params);
    } else {
        n = snprintf(body, sizeof(body), "{\"id\":null,\"num_params\":0}");
    }
    if (n < 0) n = 0;
    kl_http_response_json(res, 200, body, (size_t)n);
}

static void handle_echo(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    KlHttpBufReader *br = (KlHttpBufReader *)req->body_reader;
    kl_http_response_status(res, 200);
    kl_http_response_header(res, "Content-Type", "text/plain");
    if (br && br->len > 0) {
        kl_http_response_body_borrow(res, br->data, br->len);
    } else {
        kl_http_response_body_borrow(res, "no body", 7);
    }
}

/* Handler that drives the streaming multipart iterator and reports a
 * "parts=N name0=... len0=..." summary line. The full body has been
 * received by the time the handler fires (in the non-streaming route),
 * so kl_http_multipart_next never returns NEED_DATA here.
 *
 * All allocations go through the keel allocator, no fixed-size static
 * buffers, no magic-constant part caps. The response body is sent via
 * kl_http_response_body_copy so Keel owns the bytes after this function
 * returns; the handler's scratch allocations are freed before return. */
typedef struct {
    char  *name;
    size_t name_len;
    char  *filename;
    size_t filename_len;
    int    has_filename;
    size_t size;
} HandleUploadPart;

static void handle_upload_free_parts(KlAllocator *a, HandleUploadPart *parts,
                                      size_t count, size_t cap) {
    if (!parts) return;
    for (size_t i = 0; i < count; i++) {
        if (parts[i].name)
            kl_free(a, parts[i].name, parts[i].name_len + 1);
        if (parts[i].filename)
            kl_free(a, parts[i].filename, parts[i].filename_len + 1);
    }
    kl_free(a, parts, cap * sizeof(*parts));
}

static char *handle_upload_dup(KlAllocator *a, const char *s, size_t n) {
    char *d = kl_malloc(a, n + 1);
    if (!d) return NULL;
    if (n > 0) memcpy(d, s, n);
    d[n] = '\0';
    return d;
}

static void handle_upload(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    KlHttpBodyReader *br = req->body_reader;
    if (!br) {
        kl_http_response_error(res, 400, "No reader");
        return;
    }
    KlAllocator alloc = kl_allocator_default();

    HandleUploadPart *parts = NULL;
    size_t parts_count = 0;
    size_t parts_cap = 0;

    KlHttpMultipartPartMeta meta;
    const char *d = NULL;
    size_t      dn = 0;
    for (;;) {
        KlHttpMultipartEvent e = kl_http_multipart_next(br, &meta, &d, &dn);
        if (e == KL_HTTP_MP_EVT_PART_BEGIN) {
            if (parts_count == parts_cap) {
                size_t new_cap = parts_cap ? parts_cap * 2 : 4;
                size_t old_sz  = parts_cap * sizeof(*parts);
                size_t new_sz  = new_cap   * sizeof(*parts);
                HandleUploadPart *np = kl_realloc(&alloc, parts, old_sz, new_sz);
                if (!np) {
                    handle_upload_free_parts(&alloc, parts, parts_count, parts_cap);
                    kl_http_response_error(res, 500, "OOM");
                    return;
                }
                parts = np;
                parts_cap = new_cap;
            }
            HandleUploadPart *p = &parts[parts_count];
            memset(p, 0, sizeof(*p));
            p->name = handle_upload_dup(&alloc, meta.name, meta.name_len);
            if (!p->name) {
                /* L1 fix: don't promote a partially-initialised part
                 * (with NULL name) into the active count; later
                 * snprintf would deref it. Bail cleanly. */
                handle_upload_free_parts(&alloc, parts, parts_count, parts_cap);
                kl_http_response_error(res, 500, "OOM");
                return;
            }
            p->name_len = meta.name_len;
            if (meta.filename) {
                p->filename = handle_upload_dup(&alloc, meta.filename,
                                                meta.filename_len);
                if (!p->filename) {
                    kl_free(&alloc, p->name, p->name_len + 1);
                    handle_upload_free_parts(&alloc, parts, parts_count, parts_cap);
                    kl_http_response_error(res, 500, "OOM");
                    return;
                }
                p->filename_len = meta.filename_len;
                p->has_filename = 1;
            }
            parts_count++;
            continue;
        }
        if (e == KL_HTTP_MP_EVT_PART_DATA) {
            if (parts_count > 0) parts[parts_count - 1].size += dn;
            continue;
        }
        if (e == KL_HTTP_MP_EVT_PART_END) continue;
        if (e == KL_HTTP_MP_EVT_DONE)     break;
        handle_upload_free_parts(&alloc, parts, parts_count, parts_cap);
        kl_http_response_error(res, 400, "Parse error");
        return;
    }
    if (parts_count == 0) {
        handle_upload_free_parts(&alloc, parts, parts_count, parts_cap);
        kl_http_response_error(res, 400, "No parts");
        return;
    }

    /* Two-pass: size the response body via snprintf(NULL,0,...), then
     * allocate exactly what's needed. L2 fix: validate each snprintf
     * return individually so a single failure can't poison the running
     * total. */
    size_t body_cap = 0;
    int n = snprintf(NULL, 0, "parts=%zu", parts_count);
    if (n < 0) {
        handle_upload_free_parts(&alloc, parts, parts_count, parts_cap);
        kl_http_response_error(res, 500, "snprintf");
        return;
    }
    body_cap += (size_t)n;
    for (size_t i = 0; i < parts_count; i++) {
        n = snprintf(NULL, 0, " name%zu=%s len%zu=%zu",
                     i, parts[i].name, i, parts[i].size);
        if (n < 0) {
            handle_upload_free_parts(&alloc, parts, parts_count, parts_cap);
            kl_http_response_error(res, 500, "snprintf");
            return;
        }
        body_cap += (size_t)n;
    }
    body_cap += 1;  /* trailing NUL */
    char *body = kl_malloc(&alloc, body_cap);
    if (!body) {
        handle_upload_free_parts(&alloc, parts, parts_count, parts_cap);
        kl_http_response_error(res, 500, "OOM");
        return;
    }
    size_t off = 0;
    n = snprintf(body + off, body_cap - off, "parts=%zu", parts_count);
    if (n < 0 || (size_t)n >= body_cap - off) {
        kl_free(&alloc, body, body_cap);
        handle_upload_free_parts(&alloc, parts, parts_count, parts_cap);
        kl_http_response_error(res, 500, "snprintf");
        return;
    }
    off += (size_t)n;
    for (size_t i = 0; i < parts_count; i++) {
        n = snprintf(body + off, body_cap - off,
                     " name%zu=%s len%zu=%zu",
                     i, parts[i].name, i, parts[i].size);
        if (n < 0 || (size_t)n >= body_cap - off) {
            kl_free(&alloc, body, body_cap);
            handle_upload_free_parts(&alloc, parts, parts_count, parts_cap);
            kl_http_response_error(res, 500, "snprintf");
            return;
        }
        off += (size_t)n;
    }

    kl_http_response_status(res, 200);
    kl_http_response_header(res, "Content-Type", "text/plain");
    /* body_copy: Keel takes its own copy, we free our scratch. */
    kl_http_response_body_copy(res, body, off);

    kl_free(&alloc, body, body_cap);
    handle_upload_free_parts(&alloc, parts, parts_count, parts_cap);
}

static void handle_no_reader(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_json(res, 200, "{\"ok\":true}", 11);
}

/* ── Mid-stream early-exit on ERROR-return fixture ──────────────────
 *
 * Sibling of the streaming_mid_stream_early_exit test for the case
 * where the body reader REJECTS the body (returns -1 from on_data;
 * e.g. cap-exceeded). The handler stashes conn+res at dispatch time;
 * on_data writes the response, sets state = SENDING, then returns
 * -1 to simulate the reader rejecting the body bytes. The new branch
 * in kl_internal_http_conn_on_readable's rc<0 / pr==KL_HTTP1_PARSE_ERROR paths must see
 * the SENDING state and honor it instead of overwriting with the
 * hardcoded 413 + CLOSED. */
static int eer_err_handler_called = 0;   /* set on the loop, polled by the test: atomic */

typedef struct {
    KlHttpBodyReader  base;
    KlAllocator  *alloc;
    KlHttpConn       *conn;
    KlHttpResponse   *res;
    int           responded;
} EarlyExitErrReader;

static int  eer_err_on_data(KlHttpBodyReader *self, const char *data, size_t len) {
    EarlyExitErrReader *r = (EarlyExitErrReader *)self;
    (void)data; (void)len;
    /* First call (handler hasn't stashed conn+res yet) or already
     * responded: succeed silently so the handler gets a chance to
     * run. Mirrors eer_on_data's null-conn handling. */
    if (r->responded || !r->conn || !r->res) return 0;
    /* Handler is alive. now pretend we just hit a cap. Write a
     * structured "handler" response BEFORE returning -1. The new
     * error-path branch in http_connection.c sees state == SENDING and
     * returns it without overwriting. */
    kl_http_response_status(r->res, 413);
    kl_http_response_header(r->res, "Content-Type", "text/plain");
    /* 28 bytes */
    kl_http_response_body_borrow(r->res, "cap exceeded: handler caught", 28);
    r->conn->state = KL_HTTP_CONN_SENDING;
    r->responded = 1;
    return -1;   /* simulate body-reader rejection */
}
static void eer_err_on_complete(KlHttpBodyReader *self) { (void)self; }
static void eer_err_on_error(KlHttpBodyReader *self)    { (void)self; }
static void eer_err_destroy(KlHttpBodyReader *self) {
    EarlyExitErrReader *r = (EarlyExitErrReader *)self;
    kl_free(r->alloc, r, sizeof(*r));
}

static KlHttpBodyReader *eer_err_factory(KlAllocator *alloc, const KlHttpRequest *req,
                                       void *user_data) {
    (void)req; (void)user_data;
    EarlyExitErrReader *r = kl_malloc(alloc, sizeof(*r));
    if (!r) return NULL;
    memset(r, 0, sizeof(*r));
    r->base.on_data     = eer_err_on_data;
    r->base.on_complete = eer_err_on_complete;
    r->base.on_error    = eer_err_on_error;
    r->base.destroy     = eer_err_destroy;
    r->alloc            = alloc;
    return &r->base;
}

static void handle_early_exit_err(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    EarlyExitErrReader *r = (EarlyExitErrReader *)req->body_reader;
    if (!r) { kl_http_response_error(res, 500, "no reader"); return; }
    r->conn = kl_http_request_conn(req);
    r->res  = res;
    r->conn->state = KL_HTTP_CONN_READING_BODY;
    T_STORE(eer_err_handler_called, 1);
}

/* ── Streaming-async early-invoke fixture (v2.2.0) ───────────────────
 *
 * Same shape as handle_early_exit_err, but registered with
 * kl_http_server_route_streaming_async so the handler runs BEFORE leftover
 * is fed via on_data. That lets us close the single-read leftover-cap
 * gap: a body that arrives in the same kernel read as the header now
 * gets rejected via the parked handler's structured response, instead
 * of the body-reader's on_data silently succeeding because the handler
 * hadn't stashed conn+res yet.
 *
 * The fixture reuses eer_err_factory (stateless) but tracks invocation
 * with its own flag so tests stay independent.
 */
static int eer_async_err_handler_called = 0;   /* set on the loop, polled by the test: atomic */

static void handle_early_exit_async_err(KlHttpRequest *req, KlHttpResponse *res,
                                          void *ctx) {
    (void)ctx;
    EarlyExitErrReader *r = (EarlyExitErrReader *)req->body_reader;
    if (!r) { kl_http_response_error(res, 500, "no reader"); return; }
    r->conn = kl_http_request_conn(req);
    r->res  = res;
    /* Public streaming-async yield: park for more body via the public API (not the internal
     * conn->state write), so this exercises kl_http_request_await_body exactly as an out-of-tree
     * consumer must. The test below asserts the parked handler catches the mid-stream cap and emits
     * the structured error response, which only happens if await_body kept the body feeding. */
    kl_http_request_await_body(req);
    T_STORE(eer_async_err_handler_called, 1);
}

/* ── Streaming-async synchronous-completion fixture (v2.2.0) ─────────
 *
 * Covers the H1 keep-alive contract: a streaming-async handler that
 * responds WITHOUT parking on the body reader (e.g. auth check that
 * fails before consuming body bytes). The dispatch path must force
 * keep-alive off; otherwise stale body bytes bleed into the next
 * request on a re-used connection.
 *
 * Body reader is a no-op: on_data succeeds silently so the dispatch
 * code path is the one under test, not the body reader. */
typedef struct {
    KlHttpBodyReader  base;
    KlAllocator  *alloc;
} NoopReader;

static int  noop_on_data(KlHttpBodyReader *self, const char *data, size_t len) {
    (void)self; (void)data; (void)len;
    return 0;
}
static void noop_on_complete(KlHttpBodyReader *self) { (void)self; }
static void noop_on_error(KlHttpBodyReader *self)    { (void)self; }
static void noop_destroy(KlHttpBodyReader *self) {
    NoopReader *r = (NoopReader *)self;
    kl_free(r->alloc, r, sizeof(*r));
}
static KlHttpBodyReader *noop_factory(KlAllocator *alloc, const KlHttpRequest *req,
                                    void *user_data) {
    (void)req; (void)user_data;
    NoopReader *r = kl_malloc(alloc, sizeof(*r));
    if (!r) return NULL;
    memset(r, 0, sizeof(*r));
    r->base.on_data     = noop_on_data;
    r->base.on_complete = noop_on_complete;
    r->base.on_error    = noop_on_error;
    r->base.destroy     = noop_destroy;
    r->alloc            = alloc;
    return &r->base;
}

/* Handler responds with 401 and returns; never touches body. */
static void handle_async_sync_reject(KlHttpRequest *req, KlHttpResponse *res,
                                        void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_status(res, 401);
    kl_http_response_header(res, "Content-Type", "text/plain");
    kl_http_response_body_borrow(res, "unauthorized", 12);
}

/* ── Mid-stream early-exit fixture ───────────────────────────────────
 *
 * Synthetic body reader + handler pair used by the
 * streaming_mid_stream_early_exit test. Together they simulate what a
 * Lua/JS coroutine-based handler would do: yield at dispatch time via
 * kl_http_request_await_body(req), then "resume" inside on_data, set up
 * the response, and signal completion via kl_http_request_send_response(req)
 * (the public send-side partner to await_body). This is the exact
 * out-of-tree pattern: neither the park nor the send touches the now-opaque
 * KlHttpConn. Without the early-exit branch in kl_internal_http_conn_on_readable's
 * READING_BODY mid-stream return, Keel would override that SENDING with
 * READING_BODY and the response would never be sent.
 */
/* Set by handle_early_exit when it runs. The test thread polls this
 * to know when the handler has run (and therefore when it's safe to
 * send the second body chunk), instead of guessing with a fixed
 * usleep. Reset to 0 at the start of each test. */
static int eer_handler_called = 0;   /* set on the loop, polled by the test: atomic */
static int eer_await_rc = -9;        /* the handler's await_body / on_data's send_response: atomic */
static int eer_send_rc = -9;

typedef struct {
    KlHttpBodyReader  base;
    KlAllocator  *alloc;
    const KlHttpRequest *req;      /* stashed by handler at dispatch time */
    KlHttpResponse   *res;         /* same */
    int           responded;   /* one-shot guard */
} EarlyExitReader;

static int  eer_on_data(KlHttpBodyReader *self, const char *data, size_t len) {
    EarlyExitReader *r = (EarlyExitReader *)self;
    (void)data; (void)len;
    if (r->responded || !r->req || !r->res) return 0;
    /* Mimic a coroutine waking on first on_data: set up the response, then
     * signal completion via the public kl_http_request_send_response(req),
     * which transitions the connection to SENDING. The mid-stream early-exit
     * branch in http_connection.c sees the terminal state and returns it
     * instead of forcing READING_BODY. */
    kl_http_response_status(r->res, 200);
    kl_http_response_header(r->res, "Content-Type", "text/plain");
    kl_http_response_body_borrow(r->res, "early exit", 10);
    T_STORE(eer_send_rc, kl_http_request_send_response(r->req));   /* accepted: READING_BODY */
    r->responded = 1;
    return 0;
}
static void eer_on_complete(KlHttpBodyReader *self) { (void)self; }
static void eer_on_error(KlHttpBodyReader *self)    { (void)self; }
static void eer_destroy(KlHttpBodyReader *self) {
    EarlyExitReader *r = (EarlyExitReader *)self;
    kl_free(r->alloc, r, sizeof(*r));
}

static KlHttpBodyReader *eer_factory(KlAllocator *alloc, const KlHttpRequest *req,
                                  void *user_data) {
    (void)req; (void)user_data;
    EarlyExitReader *r = kl_malloc(alloc, sizeof(*r));
    if (!r) return NULL;
    memset(r, 0, sizeof(*r));
    r->base.on_data     = eer_on_data;
    r->base.on_complete = eer_on_complete;
    r->base.on_error    = eer_on_error;
    r->base.destroy     = eer_destroy;
    r->alloc            = alloc;
    return &r->base;
}

static void handle_early_exit(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    /* Stash req + res on the body reader so on_data can wake "us"
     * with the response. Then yield via kl_http_request_await_body(req)
     * so conn_invoke_streaming_handler returns READING_BODY and the
     * event loop keeps pumping on_data. */
    EarlyExitReader *r = (EarlyExitReader *)req->body_reader;
    if (!r) { kl_http_response_error(res, 500, "no reader"); return; }
    r->req  = req;
    r->res  = res;
    T_STORE(eer_await_rc, kl_http_request_await_body(req));        /* accepted: PROCESSING */
    /* Signal the test thread that we've run; it polls this before
     * sending the second body chunk so the test isn't timing-fragile. */
    T_STORE(eer_handler_called, 1);
}

static KlHttpServer test_server;

static void server_thread(void *arg) {
    (void)arg;
    kl_http_server_run(&test_server);
}

static int connect_to(int port) {
    int fd = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons((uint16_t)port),
    };
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        kl_test_closesock(fd);
        return -1;
    }
    return fd;
}

/* Read full response (until EOF or read returns 0) */
static kl_ssize_t read_response(int fd, char *buf, size_t buflen) {
    kl_ssize_t total = 0;
    long n;
    while ((n = kl_test_sockread(fd, buf + total,
                     buflen - (size_t)total - 1)) > 0) {
        total += n;
    }
    buf[total] = '\0';
    return total;
}

/* ── Server lifecycle ───────────────────────────────────────────────── */

static KlPlatThread server_tid;
static int server_tid_live;   /* a start_server thread is running and not yet joined */
static void stop_server(void);

/* Wait for server to bind (max 2s) */
static void wait_for_bind(KlHttpServer *s) {
    for (int i = 0; i < 200 && kl_http_server_bound_port(s) == 0; i++) kl_test_sleep_ms(10);
}

/* Every utest ASSERT_* returns from the test on failure, so a test that fails between
 * start_server() and stop_server() never joins its server thread. The next start_server()
 * would then overwrite server_tid (leaking the old thread), re-init test_server underneath
 * it, and its stop_server() would free the pool while the orphan was still in the run loop.
 * Reclaim any such orphan here so one failing test cannot corrupt the tests after it. */
static void start_server(void) {
    if (server_tid_live)
        stop_server();

    /* The server's body limit bounds every route, readers included: 128 KiB, above the /echo
     * reader's own 64 KiB, so its large-body cases (16 KiB, 32 KiB) fit and post_413 (100000
     * bytes) is still refused by the reader mid-body; /no-reader is held to the 128 KiB. */
    KlHttpServerConfig cfg = {.port = 0, .max_body_size = 128 * 1024};
    kl_http_server_init(&test_server, &cfg);
    kl_http_server_route(&test_server, "GET", "/hello", handle_hello, NULL, NULL);
    kl_http_server_route(&test_server, "POST", "/echo", handle_echo,
                    (void *)(size_t)(64 * 1024), /* 64KB max */
                    kl_http_body_reader_buffer);
    kl_http_server_route(&test_server, "POST", "/upload", handle_upload,
                    NULL, kl_http_body_reader_multipart);
    /* Streaming variant: same handler, same body reader, but registered
     * with kl_http_server_route_streaming so the dispatch path invokes the
     * handler after body-reader setup BEFORE on_complete. The handler
     * itself doesn't yield (kl_http_multipart_next never returns NEED_DATA
     * because the body arrives in one chunk in this test), so the
     * observable behaviour is the same response shape, the dispatch
     * path is exercised. */
    kl_http_server_route_streaming(&test_server, "POST", "/upload-stream",
                               handle_upload, NULL, kl_http_body_reader_multipart);
    /* Mid-stream early-exit test route (Keel v2.1.1). */
    kl_http_server_route_streaming(&test_server, "POST", "/early-exit",
                               handle_early_exit, NULL, eer_factory);
    /* Mid-stream early-exit on body-reader-ERROR-return route (v2.1.2). */
    kl_http_server_route_streaming(&test_server, "POST", "/early-exit-err",
                               handle_early_exit_err, NULL, eer_err_factory);
    /* Streaming-async early-invoke route (v2.2.0); handler runs BEFORE
     * leftover is fed via on_data, closing the single-read leftover-
     * cap gap. */
    kl_http_server_route_streaming_async(&test_server, "POST", "/early-exit-async-err",
                                      handle_early_exit_async_err, NULL,
                                      eer_err_factory);
    /* Streaming-async synchronous-completion route (v2.2.0); handler
     * responds with 401 without parking on the body reader. Tests the
     * keep-alive force-off contract on the synchronous return path. */
    kl_http_server_route_streaming_async(&test_server, "POST", "/async-sync-reject",
                                      handle_async_sync_reject, NULL,
                                      noop_factory);
    kl_http_server_route(&test_server, "GET", "/users/:id", handle_param,
                    NULL, NULL);
    kl_http_server_route(&test_server, "POST", "/no-reader", handle_no_reader,
                    NULL, NULL);
    kl_internal_plat_thread_create(&server_tid, server_thread, NULL);
    server_tid_live = 1;
    wait_for_bind(&test_server);
    test_port = kl_http_server_bound_port(&test_server);
}

static void stop_server(void) {
    if (!server_tid_live)
        return;              /* already reclaimed; keep this idempotent */
    kl_http_server_stop(&test_server);
    kl_internal_plat_thread_join(&server_tid);
    server_tid_live = 0;
    kl_http_server_free(&test_server);
}

/* ── Tests ──────────────────────────────────────────────────────────── */

UTEST(integration, hello_world) {
    start_server();

    int fd = connect_to(test_port);
    ASSERT_TRUE(fd >= 0);

    const char *req = "GET /hello HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Connection: close\r\n"
                      "\r\n";
    (void)kl_test_sockwrite(fd, req, strlen(req));

    char buf[4096];
    read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);

    ASSERT_TRUE(strstr(buf, "HTTP/1.1 200 OK") != NULL);
    ASSERT_TRUE(strstr(buf, "{\"msg\":\"hello\"}") != NULL);

    stop_server();
}

UTEST(integration, post_large_body) {
    start_server();

    int fd = connect_to(test_port);
    ASSERT_TRUE(fd >= 0);

    /* Build a body > 8KB to exercise the READING_BODY sliding window */
    size_t body_len = 16384;
    char *body = malloc(body_len);
    ASSERT_TRUE(body != NULL);
    memset(body, 'X', body_len);

    char hdr[256];
    snprintf(hdr, sizeof(hdr),
             "POST /echo HTTP/1.1\r\n"
             "Host: localhost\r\n"
             "Content-Length: %zu\r\n"
             "Connection: close\r\n"
             "\r\n", body_len);
    (void)kl_test_sockwrite(fd, hdr, strlen(hdr));
    (void)kl_test_sockwrite(fd, body, body_len);

    char buf[32768];
    kl_ssize_t total = read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);

    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);

    /* Find body start (after \r\n\r\n) */
    char *body_start = strstr(buf, "\r\n\r\n");
    ASSERT_TRUE(body_start != NULL);
    body_start += 4;
    size_t resp_body_len = (size_t)(total - (body_start - buf));
    ASSERT_EQ(resp_body_len, body_len);
    ASSERT_TRUE(memcmp(body_start, body, body_len) == 0);

    free(body);
    stop_server();
}

UTEST(integration, post_413) {
    start_server();

    int fd = connect_to(test_port);
    ASSERT_TRUE(fd >= 0);

    /* Send POST exceeding 64KB limit */
    const char *hdr = "POST /echo HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Content-Length: 100000\r\n"
                      "Connection: close\r\n"
                      "\r\n";
    (void)kl_test_sockwrite(fd, hdr, strlen(hdr));

    /* Send the declared body, and no more. (This used to send 15 x 8 KiB = 120 KiB against a
     * Content-Length of 100000: the server drains what was declared and closes, and the bytes past
     * it could reset the connection and destroy the 413 before it was read.) */
    char chunk[8192];
    memset(chunk, 'A', sizeof(chunk));
    for (size_t sent = 0; sent < 100000; ) {
        size_t n = 100000 - sent < sizeof(chunk) ? 100000 - sent : sizeof(chunk);
        (void)kl_test_sockwrite(fd, chunk, n);
        sent += n;
    }

    char buf[4096];
    read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);

    ASSERT_TRUE(strstr(buf, "413") != NULL);

    stop_server();
}

UTEST(integration, keepalive_post) {
    start_server();

    int fd = connect_to(test_port);
    ASSERT_TRUE(fd >= 0);

    /* First POST on keep-alive connection */
    const char *req1 = "POST /echo HTTP/1.1\r\n"
                       "Host: localhost\r\n"
                       "Content-Length: 5\r\n"
                       "\r\n"
                       "first";
    (void)kl_test_sockwrite(fd, req1, strlen(req1));

    /* Read first response: need to parse Content-Length to know when done */
    char buf[8192];
    kl_ssize_t total = 0;
    kl_ssize_t n;
    /* Read until we have the full first response */
    while ((n = kl_test_sockread(fd, buf + total, sizeof(buf) - (size_t)total - 1)) > 0) {
        total += n;
        buf[total] = '\0';
        /* Check if we have a complete response */
        char *body_start = strstr(buf, "\r\n\r\n");
        if (body_start) {
            body_start += 4;
            char *cl = strstr(buf, "Content-Length:");
            if (cl) {
                size_t cl_val = (size_t)strtol(cl + 15, NULL, 10);
                size_t body_received = (size_t)(total - (body_start - buf));
                if (body_received >= cl_val) break;
            }
        }
    }

    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);
    ASSERT_TRUE(strstr(buf, "first") != NULL);

    /* Second POST on same connection */
    const char *req2 = "POST /echo HTTP/1.1\r\n"
                       "Host: localhost\r\n"
                       "Content-Length: 6\r\n"
                       "Connection: close\r\n"
                       "\r\n"
                       "second";
    (void)kl_test_sockwrite(fd, req2, strlen(req2));

    char buf2[8192];
    read_response(fd, buf2, sizeof(buf2));
    kl_test_closesock(fd);

    ASSERT_TRUE(strstr(buf2, "200 OK") != NULL);
    ASSERT_TRUE(strstr(buf2, "second") != NULL);

    stop_server();
}

UTEST(integration, empty_body) {
    start_server();

    int fd = connect_to(test_port);
    ASSERT_TRUE(fd >= 0);

    const char *req = "POST /echo HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Content-Length: 0\r\n"
                      "Connection: close\r\n"
                      "\r\n";
    (void)kl_test_sockwrite(fd, req, strlen(req));

    char buf[4096];
    read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);

    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);
    ASSERT_TRUE(strstr(buf, "no body") != NULL);

    stop_server();
}

UTEST(integration, expect_100_continue) {
    start_server();

    int fd = connect_to(test_port);
    ASSERT_TRUE(fd >= 0);

    /* Send headers with Expect: 100-continue */
    const char *hdr = "POST /echo HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Content-Length: 11\r\n"
                      "Expect: 100-continue\r\n"
                      "Connection: close\r\n"
                      "\r\n";
    (void)kl_test_sockwrite(fd, hdr, strlen(hdr));

    /* Read the 100 Continue interim response */
    char buf[4096];
    kl_ssize_t n = 0;
    /* Wait for 100 Continue */
    for (int i = 0; i < 20 && n == 0; i++) {
        kl_test_sleep_ms(50);
        kl_ssize_t r = kl_test_sockread(fd, buf + n, sizeof(buf) - (size_t)n - 1);
        if (r > 0) n += r;
    }
    buf[n] = '\0';
    ASSERT_TRUE(strstr(buf, "100 Continue") != NULL);

    /* Now send the body */
    (void)kl_test_sockwrite(fd, "hello world", 11);

    /* Read the final response */
    char buf2[4096];
    kl_ssize_t total = read_response(fd, buf2, sizeof(buf2));
    kl_test_closesock(fd);
    (void)total;

    ASSERT_TRUE(strstr(buf2, "200 OK") != NULL);
    ASSERT_TRUE(strstr(buf2, "hello world") != NULL);

    stop_server();
}

UTEST(integration, head_request) {
    start_server();

    int fd = connect_to(test_port);
    ASSERT_TRUE(fd >= 0);

    const char *req = "HEAD /hello HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Connection: close\r\n"
                      "\r\n";
    (void)kl_test_sockwrite(fd, req, strlen(req));

    char buf[4096];
    read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);

    /* Should get 200 with Content-Length but no body */
    ASSERT_TRUE(strstr(buf, "HTTP/1.1 200 OK") != NULL);
    ASSERT_TRUE(strstr(buf, "Content-Length: 15") != NULL);
    ASSERT_TRUE(strstr(buf, "application/json") != NULL);

    /* No body after headers */
    char *body_start = strstr(buf, "\r\n\r\n");
    ASSERT_TRUE(body_start != NULL);
    body_start += 4;
    ASSERT_EQ(strlen(body_start), (size_t)0);

    stop_server();
}

/* ── Access log test ────────────────────────────────────────────────── */

typedef struct {
    char method[16];
    char path[64];
    int status;
    KlHttpAccessOutcome outcome;
    size_t body_bytes;
    double duration_ms;
    int call_count;
} AccessLogCapture;

static void test_access_log_fn(const KlHttpRequest *req, int status,
                                KlHttpAccessOutcome outcome, size_t body_bytes,
                                double duration_ms, void *user_data) {
    AccessLogCapture *cap = user_data;
    size_t mlen = req->method_len < sizeof(cap->method) - 1
                  ? req->method_len : sizeof(cap->method) - 1;
    memcpy(cap->method, req->method, mlen);
    cap->method[mlen] = '\0';
    size_t plen = req->path_len < sizeof(cap->path) - 1
                  ? req->path_len : sizeof(cap->path) - 1;
    memcpy(cap->path, req->path, plen);
    cap->path[plen] = '\0';
    cap->status = status;
    cap->outcome = outcome;
    cap->body_bytes = body_bytes;
    cap->duration_ms = duration_ms;
    cap->call_count++;
}

static KlHttpServer log_server;
static AccessLogCapture log_capture;

static void log_server_thread(void *arg) {
    (void)arg;
    kl_http_server_run(&log_server);
}

UTEST(integration, access_log) {
    memset(&log_capture, 0, sizeof(log_capture));
    KlHttpServerConfig cfg = {
        .port = 0,
        .access_log = test_access_log_fn,
        .access_log_data = &log_capture,
    };
    kl_http_server_init(&log_server, &cfg);
    kl_http_server_route(&log_server, "GET", "/hello", handle_hello, NULL, NULL);

    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, log_server_thread, NULL);
    wait_for_bind(&log_server);
    int log_port = kl_http_server_bound_port(&log_server);

    int fd = connect_to(log_port);
    ASSERT_TRUE(fd >= 0);

    const char *req = "GET /hello HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Connection: close\r\n"
                      "\r\n";
    (void)kl_test_sockwrite(fd, req, strlen(req));

    char buf[4096];
    read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);

    /* Wait briefly for the log callback to fire (it fires after send completes) */
    kl_test_sleep_ms(50);

    kl_http_server_stop(&log_server);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&log_server);

    ASSERT_EQ(1, log_capture.call_count);
    ASSERT_STREQ("GET", log_capture.method);
    ASSERT_STREQ("/hello", log_capture.path);
    ASSERT_EQ(200, log_capture.status);
    ASSERT_EQ((int)KL_HTTP_ACCESS_COMPLETED, (int)log_capture.outcome);
    ASSERT_EQ((size_t)15, log_capture.body_bytes);
    ASSERT_TRUE(log_capture.duration_ms >= 0.0);
}

UTEST(integration, multipart_upload) {
    start_server();

    int fd = connect_to(test_port);
    ASSERT_TRUE(fd >= 0);

    const char *body =
        "--TESTBND\r\n"
        "Content-Disposition: form-data; name=\"field1\"\r\n"
        "\r\n"
        "value1"
        "\r\n--TESTBND\r\n"
        "Content-Disposition: form-data; name=\"file\"; filename=\"test.txt\"\r\n"
        "Content-Type: text/plain\r\n"
        "\r\n"
        "file data here"
        "\r\n--TESTBND--\r\n";
    size_t body_len = strlen(body);

    char hdr[512];
    snprintf(hdr, sizeof(hdr),
             "POST /upload HTTP/1.1\r\n"
             "Host: localhost\r\n"
             "Content-Type: multipart/form-data; boundary=TESTBND\r\n"
             "Content-Length: %zu\r\n"
             "Connection: close\r\n"
             "\r\n", body_len);
    (void)kl_test_sockwrite(fd, hdr, strlen(hdr));
    (void)kl_test_sockwrite(fd, body, body_len);

    char buf[4096];
    read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);

    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);
    ASSERT_TRUE(strstr(buf, "parts=2") != NULL);
    ASSERT_TRUE(strstr(buf, "name0=field1") != NULL);
    ASSERT_TRUE(strstr(buf, "name1=file") != NULL);
    ASSERT_TRUE(strstr(buf, "len1=14") != NULL);

    stop_server();
}

UTEST(integration, streaming_mid_stream_early_exit) {
    /* Synthetic streaming handler that "yields" at dispatch time and
     * "wakes" inside on_data to send a 200 response BEFORE the body
     * is fully received. Without the v2.1.1 mid-stream early-exit
     * check in http_connection.c's READING_BODY, Keel would force the
     * state back to READING_BODY after on_data, ignoring the
     * handler's SENDING transition, and the response would never be
     * sent (the test would hang).
     *
     * Body is sent in TWO writes with a small sleep between so the
     * server processes them in two separate reads. The dispatcher
     * runs the handler after the leftover from write 1 has been
     * fed via on_data (NULL conn, no-op). Write 2 arrives later,
     * fires on_data with conn+res now set, triggers the response
     * mid-stream, and the early-exit branch returns SENDING. */
    start_server();

    int fd = connect_to(test_port);
    ASSERT_TRUE(fd >= 0);

    KlAllocator alloc = kl_allocator_default();

    /* Sizes scoped to the test, expressed at the call site. The
     * announced Content-Length is larger than the two chunks sum so
     * the body genuinely never completes; proves the early-exit
     * branch doesn't rely on end-of-body. */
    size_t chunk1_len       = 64;
    size_t chunk2_len       = 64;
    size_t announced_cl_len = chunk1_len + chunk2_len + 1024;
    size_t hdr_cap          = 256;
    size_t resp_cap         = 512;

    /* Reset the handler-ran flag so the poll below has clean state. */
    T_STORE(eer_handler_called, 0);
    T_STORE(eer_await_rc, -9);
    T_STORE(eer_send_rc, -9);

    char *hdr = kl_malloc(&alloc, hdr_cap);
    ASSERT_TRUE(hdr != NULL);
    int hdr_len = snprintf(hdr, hdr_cap,
        "POST /early-exit HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n"
        "\r\n", announced_cl_len);
    ASSERT_TRUE(hdr_len > 0);

    char *chunk1 = kl_malloc(&alloc, chunk1_len);
    char *chunk2 = kl_malloc(&alloc, chunk2_len);
    ASSERT_TRUE(chunk1 != NULL);
    ASSERT_TRUE(chunk2 != NULL);
    memset(chunk1, 'A', chunk1_len);
    memset(chunk2, 'B', chunk2_len);

    /* Write 1: header + chunk1. Server's first read consumes both;
     * leftover (chunk1) is fed via on_data with NULL conn → no-op.
     * Then handler runs, stashes conn+res, yields. */
    (void)kl_test_sockwrite(fd, hdr, (size_t)hdr_len);
    (void)kl_test_sockwrite(fd, chunk1, chunk1_len);

    /* Wait for the handler to have run before sending chunk2; same
     * polling pattern as wait_for_bind() above. Avoids fixed-sleep
     * flakiness on loaded CI. ~2-second cap covers slow runners; the
     * normal-case wait is much shorter (a few ms). */
    for (int i = 0; i < 200 && !T_LOAD(eer_handler_called); i++) kl_test_sleep_ms(10);
    ASSERT_TRUE(T_LOAD(eer_handler_called));

    /* Write 2: chunk2. Arrives in READING_BODY state, on_data fires
     * with conn+res NOW set → response goes out, state = SENDING.
     * The early-exit branch returns SENDING instead of forcing
     * READING_BODY. */
    (void)kl_test_sockwrite(fd, chunk2, chunk2_len);

    char *buf = kl_malloc(&alloc, resp_cap);
    ASSERT_TRUE(buf != NULL);
    read_response(fd, buf, resp_cap);
    kl_test_closesock(fd);

    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);
    ASSERT_TRUE(strstr(buf, "early exit") != NULL);
    ASSERT_EQ(T_LOAD(eer_await_rc), 0);    /* the handler's await_body was accepted */
    ASSERT_EQ(T_LOAD(eer_send_rc), 0);     /* on_data's send_response was accepted */

    kl_free(&alloc, hdr,    hdr_cap);
    kl_free(&alloc, chunk1, chunk1_len);
    kl_free(&alloc, chunk2, chunk2_len);
    kl_free(&alloc, buf,    resp_cap);

    stop_server();
}

UTEST(integration, streaming_mid_stream_early_exit_on_error) {
    /* v2.1.2: sibling of streaming_mid_stream_early_exit for the
     * body-reader-returns-(-1) path. The fixture's on_data writes a
     * structured handler response (413 + "cap exceeded: handler
     * caught"), sets state = SENDING, and returns -1 to simulate a
     * cap-exceeded rejection. The new early-exit branch in
     * kl_internal_http_conn_on_readable's rc<0 / pr==KL_HTTP1_PARSE_ERROR clauses must
     * see SENDING and return it without overwriting state with
     * KL_HTTP_CONN_CLOSED + the hardcoded kl_413_response. The test
     * asserts on the handler-supplied body, not the hardcoded one. */
    start_server();

    int fd = connect_to(test_port);
    ASSERT_TRUE(fd >= 0);

    KlAllocator alloc = kl_allocator_default();
    size_t chunk1_len       = 64;
    size_t chunk2_len       = 64;
    size_t announced_cl_len = chunk1_len + chunk2_len + 1024;
    size_t hdr_cap          = 256;
    size_t resp_cap         = 512;

    T_STORE(eer_err_handler_called, 0);

    char *hdr = kl_malloc(&alloc, hdr_cap);
    ASSERT_TRUE(hdr != NULL);
    int hdr_len = snprintf(hdr, hdr_cap,
        "POST /early-exit-err HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n"
        "\r\n", announced_cl_len);
    ASSERT_TRUE(hdr_len > 0);

    char *chunk1 = kl_malloc(&alloc, chunk1_len);
    char *chunk2 = kl_malloc(&alloc, chunk2_len);
    ASSERT_TRUE(chunk1 != NULL);
    ASSERT_TRUE(chunk2 != NULL);
    memset(chunk1, 'A', chunk1_len);
    memset(chunk2, 'B', chunk2_len);

    /* Same two-write sync pattern as the success-path test; handler
     * runs after chunk1's leftover, stashes conn+res, yields. */
    (void)kl_test_sockwrite(fd, hdr, (size_t)hdr_len);
    (void)kl_test_sockwrite(fd, chunk1, chunk1_len);

    for (int i = 0; i < 200 && !T_LOAD(eer_err_handler_called); i++) kl_test_sleep_ms(10);
    ASSERT_TRUE(T_LOAD(eer_err_handler_called));

    /* Chunk 2 arrives in READING_BODY. on_data fires with conn+res
     * set, writes the 413 response, sets state = SENDING, returns -1.
     * Without the fix Keel would write the hardcoded 413 + close;
     * with the fix the handler's "cap exceeded" body lands. */
    (void)kl_test_sockwrite(fd, chunk2, chunk2_len);

    char *buf = kl_malloc(&alloc, resp_cap);
    ASSERT_TRUE(buf != NULL);
    read_response(fd, buf, resp_cap);
    kl_test_closesock(fd);

    /* The handler's structured response landed; NOT the hardcoded
     * kl_413_response. Both share the "413 Payload Too Large" status
     * line (it's the standard reason phrase), so the discriminator is
     * the body: the hardcoded response has Content-Length: 0; ours
     * carries the "cap exceeded: handler caught" payload + custom
     * Content-Type: text/plain. */
    ASSERT_TRUE(strstr(buf, "413") != NULL);
    ASSERT_TRUE(strstr(buf, "Content-Type: text/plain") != NULL);
    ASSERT_TRUE(strstr(buf, "cap exceeded") != NULL);
    ASSERT_TRUE(strstr(buf, "Content-Length: 28") != NULL);

    kl_free(&alloc, hdr,    hdr_cap);
    kl_free(&alloc, chunk1, chunk1_len);
    kl_free(&alloc, chunk2, chunk2_len);
    kl_free(&alloc, buf,    resp_cap);

    stop_server();
}

UTEST(integration, streaming_async_single_read_leftover_cap) {
    /* v2.2.0, closes the single-read leftover-rejection gap that
     * v2.1.2's fix left behind. With the legacy
     * kl_http_server_route_streaming, a body that arrives in the SAME
     * kernel read as the header gets processed as "leftover" inside
     * conn_dispatch_request BEFORE the handler runs; so on_data fires
     * with the body reader's conn+res still unstashed, the safety
     * guard kicks in (returns 0), and the cap goes silently undetected.
     *
     * The new kl_http_server_route_streaming_async dispatches the handler
     * FIRST. The handler stashes conn+res and parks (state ==
     * READING_BODY). Leftover processing then fires on_data with the
     * fixture's conn+res set, which writes the 413 + sets state =
     * SENDING, returns -1, and the v2.1.2 state-honoring branch in
     * the leftover path returns SENDING instead of clobbering with
     * the hardcoded kl_413_response. */
    start_server();

    int fd = connect_to(test_port);
    ASSERT_TRUE(fd >= 0);

    KlAllocator alloc = kl_allocator_default();
    size_t body_len         = 64;
    size_t announced_cl_len = body_len + 1024;
    size_t total_cap        = 1024;
    size_t resp_cap         = 512;

    T_STORE(eer_async_err_handler_called, 0);

    char *packet = kl_malloc(&alloc, total_cap);
    ASSERT_TRUE(packet != NULL);
    int hdr_len = snprintf(packet, total_cap,
        "POST /early-exit-async-err HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n"
        "\r\n", announced_cl_len);
    ASSERT_TRUE(hdr_len > 0);
    ASSERT_TRUE((size_t)hdr_len + body_len < total_cap);

    /* Body bytes immediately after the header; this is the critical
     * single-write/single-read shape. Without v2.2.0's reorder, these
     * bytes get fed to on_data BEFORE the handler runs and the cap
     * goes undetected. */
    memset(packet + hdr_len, 'A', body_len);

    /* Single write; packetised together by TCP, single read on the
     * server side (in the common case; the asserts below tolerate the
     * rare split). */
    (void)kl_test_sockwrite(fd, packet, (size_t)hdr_len + body_len);

    char *buf = kl_malloc(&alloc, resp_cap);
    ASSERT_TRUE(buf != NULL);
    read_response(fd, buf, resp_cap);
    kl_test_closesock(fd);

    /* Handler must have run (proves the reorder fired) AND the
     * structured 413 response must have landed (proves the state-
     * honoring branch picked it up over the hardcoded one). */
    ASSERT_TRUE(T_LOAD(eer_async_err_handler_called));
    ASSERT_TRUE(strstr(buf, "413") != NULL);
    ASSERT_TRUE(strstr(buf, "Content-Type: text/plain") != NULL);
    ASSERT_TRUE(strstr(buf, "cap exceeded") != NULL);
    ASSERT_TRUE(strstr(buf, "Content-Length: 28") != NULL);

    kl_free(&alloc, packet, total_cap);
    kl_free(&alloc, buf,    resp_cap);

    stop_server();
}

UTEST(integration, streaming_async_sync_completion_forces_close) {
    /* v2.2.0 H1 contract, a streaming-async handler that responds
     * WITHOUT parking on the body reader (e.g. auth rejection that
     * happens before reading body) must force keep-alive off. The
     * leftover bytes (and any remaining body bytes still queued in
     * the kernel buffer) are stranded by the early return, so
     * keeping the connection alive would let those stale bytes bleed
     * into a subsequent request's headers on this same connection.
     *
     * The test sends a POST with a Content-Length-announced body
     * larger than what's actually written, so leftover IS present
     * after the handler responds. The handler emits 401 with its own
     * "Connection: keep-alive" preference (we even send "Connection:
     * keep-alive" in the request to bias toward keeping it open);
     * the dispatch layer must override that with Connection: close. */
    start_server();

    int fd = connect_to(test_port);
    ASSERT_TRUE(fd >= 0);

    /* Short recv timeout: without the H1 fix the connection stays
     * open after the response (keep-alive on, dispatcher returned
     * SENDING and skipped leftover), read_response would otherwise
     * block until the whole-suite timeout. With the fix, the conn
     * closes and read returns 0 immediately. */
    kl_test_set_rcvtimeo(fd, 1000);   /* portable SO_RCVTIMEO (ms) */

    const char *packet =
        "POST /async-sync-reject HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Content-Length: 4096\r\n"           /* claim 4KB body */
        "Connection: keep-alive\r\n"         /* request keep-alive */
        "\r\n"
        "stranded body bytes left in buffer"; /* partial body */
    (void)kl_test_sockwrite(fd, packet, strlen(packet));

    char buf[1024];
    read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);

    /* Handler's 401 response lands. */
    ASSERT_TRUE(strstr(buf, "401") != NULL);
    ASSERT_TRUE(strstr(buf, "unauthorized") != NULL);
    /* Crucial: keep-alive was forced off because the body wasn't
     * drained; stranded leftover bytes would otherwise bleed into
     * a subsequent request on this conn. Keel only emits `Connection:
     * keep-alive` when keep_alive=1, so the absence of that header
     * is the signal that the H1 fix fired. Without the fix the line
     * would be present and read_response would block until the test
     * timeout (because the socket would stay open after the
     * response). */
    ASSERT_TRUE(strstr(buf, "Connection: keep-alive") == NULL);
    ASSERT_TRUE(strstr(buf, "connection: keep-alive") == NULL);

    stop_server();
}

UTEST(integration, streaming_route_no_body_runs_handler) {
    /* L3 regression: CL:0 + streaming route, handler must still be
     * invoked. Its body_reader is NULL (no factory call since
     * has_body=0), so handle_upload responds 400 "No reader". The
     * test verifies the handler RAN (we got 400, not 500 or hang). */
    start_server();

    int fd = connect_to(test_port);
    ASSERT_TRUE(fd >= 0);

    const char *req =
        "POST /upload-stream HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Content-Length: 0\r\n"
        "Connection: close\r\n"
        "\r\n";
    (void)kl_test_sockwrite(fd, req, strlen(req));

    char buf[1024];
    read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);

    /* Handler ran (saw NULL body_reader) and emitted 400 "No reader". */
    ASSERT_TRUE(strstr(buf, "400 ") != NULL);
    ASSERT_TRUE(strstr(buf, "No reader") != NULL);

    stop_server();
}

UTEST(integration, multipart_upload_streaming_route) {
    /* Same payload + handler as the non-streaming multipart_upload
     * test, but routed through /upload-stream which is registered with
     * kl_http_server_route_streaming. Exercises the early-dispatch code
     * path in conn_dispatch_request and the on_complete-skip-post-
     * middleware branch.
     *
     * NOTE: handle_upload is a plain C handler with no yield mechanism.
     * If it gets KL_HTTP_MP_EVT_NEED_DATA it errors out with 400 (since
     * yielding requires a coroutine, which lives in Hull, not Keel).
     * To exercise the happy path here, send headers + body in one
     * write so the entire body sits in the leftover buffer by the
     * time the dispatcher invokes the handler; kl_http_multipart_next
     * never has to return NEED_DATA. Hull's bindings will provide
     * the yield path. */
    start_server();

    int fd = connect_to(test_port);
    ASSERT_TRUE(fd >= 0);

    const char *body =
        "--TESTBND\r\n"
        "Content-Disposition: form-data; name=\"field1\"\r\n"
        "\r\n"
        "value1"
        "\r\n--TESTBND\r\n"
        "Content-Disposition: form-data; name=\"file\"; filename=\"test.txt\"\r\n"
        "Content-Type: text/plain\r\n"
        "\r\n"
        "file data here"
        "\r\n--TESTBND--\r\n";
    size_t body_len = strlen(body);

    char hdr[512];
    int hdr_len = snprintf(hdr, sizeof(hdr),
             "POST /upload-stream HTTP/1.1\r\n"
             "Host: localhost\r\n"
             "Content-Type: multipart/form-data; boundary=TESTBND\r\n"
             "Content-Length: %zu\r\n"
             "Connection: close\r\n"
             "\r\n", body_len);
    ASSERT_TRUE(hdr_len > 0);

    /* Combined single write: headers + body in one packet so the body
     * is in the leftover buffer when the streaming dispatcher fires.
     * Allocate exactly what's needed, no magic-sized fixed buffer. */
    KlAllocator alloc = kl_allocator_default();
    size_t combined_len = (size_t)hdr_len + body_len;
    char *combined = kl_malloc(&alloc, combined_len);
    ASSERT_TRUE(combined != NULL);
    memcpy(combined, hdr, (size_t)hdr_len);
    memcpy(combined + hdr_len, body, body_len);
    (void)kl_test_sockwrite(fd, combined, combined_len);
    kl_free(&alloc, combined, combined_len);

    char buf[4096];
    read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);

    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);
    ASSERT_TRUE(strstr(buf, "parts=2") != NULL);
    ASSERT_TRUE(strstr(buf, "name0=field1") != NULL);
    ASSERT_TRUE(strstr(buf, "name1=file") != NULL);
    ASSERT_TRUE(strstr(buf, "len1=14") != NULL);

    stop_server();
}

/* ── Chunked transfer-encoding tests ────────────────────────────────── */

UTEST(integration, chunked_post) {
    start_server();

    int fd = connect_to(test_port);
    ASSERT_TRUE(fd >= 0);

    const char *req = "POST /echo HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Transfer-Encoding: chunked\r\n"
                      "Connection: close\r\n"
                      "\r\n"
                      "5\r\nhello\r\n0\r\n\r\n";
    (void)kl_test_sockwrite(fd, req, strlen(req));

    char buf[4096];
    read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);

    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);
    ASSERT_TRUE(strstr(buf, "hello") != NULL);

    stop_server();
}

UTEST(integration, chunked_multi_chunk) {
    start_server();

    int fd = connect_to(test_port);
    ASSERT_TRUE(fd >= 0);

    const char *req = "POST /echo HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Transfer-Encoding: chunked\r\n"
                      "Connection: close\r\n"
                      "\r\n"
                      "5\r\nhello\r\n"
                      "1\r\n \r\n"
                      "5\r\nworld\r\n"
                      "0\r\n\r\n";
    (void)kl_test_sockwrite(fd, req, strlen(req));

    char buf[4096];
    read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);

    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);
    ASSERT_TRUE(strstr(buf, "hello world") != NULL);

    stop_server();
}

UTEST(integration, chunked_keepalive) {
    start_server();

    int fd = connect_to(test_port);
    ASSERT_TRUE(fd >= 0);

    /* First request: chunked POST */
    const char *req1 = "POST /echo HTTP/1.1\r\n"
                       "Host: localhost\r\n"
                       "Transfer-Encoding: chunked\r\n"
                       "\r\n"
                       "5\r\nfirst\r\n0\r\n\r\n";
    (void)kl_test_sockwrite(fd, req1, strlen(req1));

    /* Read first response */
    char buf[8192];
    kl_ssize_t total = 0;
    kl_ssize_t n;
    while ((n = kl_test_sockread(fd, buf + total, sizeof(buf) - (size_t)total - 1)) > 0) {
        total += n;
        buf[total] = '\0';
        char *body_start = strstr(buf, "\r\n\r\n");
        if (body_start) {
            body_start += 4;
            char *cl = strstr(buf, "Content-Length:");
            if (cl) {
                size_t cl_val = (size_t)strtol(cl + 15, NULL, 10);
                size_t body_received = (size_t)(total - (body_start - buf));
                if (body_received >= cl_val) break;
            }
        }
    }

    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);
    ASSERT_TRUE(strstr(buf, "first") != NULL);

    /* Second request: plain GET on same connection */
    const char *req2 = "GET /hello HTTP/1.1\r\n"
                       "Host: localhost\r\n"
                       "Connection: close\r\n"
                       "\r\n";
    (void)kl_test_sockwrite(fd, req2, strlen(req2));

    char buf2[4096];
    read_response(fd, buf2, sizeof(buf2));
    kl_test_closesock(fd);

    ASSERT_TRUE(strstr(buf2, "200 OK") != NULL);
    ASSERT_TRUE(strstr(buf2, "{\"msg\":\"hello\"}") != NULL);

    stop_server();
}

UTEST(integration, chunked_100_continue) {
    start_server();

    int fd = connect_to(test_port);
    ASSERT_TRUE(fd >= 0);

    /* Send headers with Expect: 100-continue and chunked TE */
    const char *hdr = "POST /echo HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Transfer-Encoding: chunked\r\n"
                      "Expect: 100-continue\r\n"
                      "Connection: close\r\n"
                      "\r\n";
    (void)kl_test_sockwrite(fd, hdr, strlen(hdr));

    /* Wait for 100 Continue */
    char buf[4096];
    kl_ssize_t rn = 0;
    for (int i = 0; i < 20 && rn == 0; i++) {
        kl_test_sleep_ms(50);
        kl_ssize_t r = kl_test_sockread(fd, buf + rn, sizeof(buf) - (size_t)rn - 1);
        if (r > 0) rn += r;
    }
    buf[rn] = '\0';
    ASSERT_TRUE(strstr(buf, "100 Continue") != NULL);

    /* Send chunked body */
    const char *body = "b\r\nhello world\r\n0\r\n\r\n";
    (void)kl_test_sockwrite(fd, body, strlen(body));

    char buf2[4096];
    read_response(fd, buf2, sizeof(buf2));
    kl_test_closesock(fd);

    ASSERT_TRUE(strstr(buf2, "200 OK") != NULL);
    ASSERT_TRUE(strstr(buf2, "hello world") != NULL);

    stop_server();
}

UTEST(integration, chunked_empty_body) {
    start_server();

    int fd = connect_to(test_port);
    ASSERT_TRUE(fd >= 0);

    const char *req = "POST /echo HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Transfer-Encoding: chunked\r\n"
                      "Connection: close\r\n"
                      "\r\n"
                      "0\r\n\r\n";
    (void)kl_test_sockwrite(fd, req, strlen(req));

    char buf[4096];
    read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);

    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);
    ASSERT_TRUE(strstr(buf, "no body") != NULL);

    stop_server();
}

UTEST(integration, chunked_large_body) {
    start_server();

    int fd = connect_to(test_port);
    ASSERT_TRUE(fd >= 0);

    /* Send headers */
    const char *hdr = "POST /echo HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Transfer-Encoding: chunked\r\n"
                      "Connection: close\r\n"
                      "\r\n";
    (void)kl_test_sockwrite(fd, hdr, strlen(hdr));

    /* Send 16KB in 1KB chunks */
    char chunk_data[1024];
    memset(chunk_data, 'Z', sizeof(chunk_data));

    for (int i = 0; i < 16; i++) {
        char chunk_hdr[16];
        int hlen = snprintf(chunk_hdr, sizeof(chunk_hdr), "400\r\n");
        (void)kl_test_sockwrite(fd, chunk_hdr, (size_t)hlen);
        (void)kl_test_sockwrite(fd, chunk_data, sizeof(chunk_data));
        (void)kl_test_sockwrite(fd, "\r\n", 2);
    }
    (void)kl_test_sockwrite(fd, "0\r\n\r\n", 5);

    char buf[32768];
    kl_ssize_t total = read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);

    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);

    /* Find body start */
    char *body_start = strstr(buf, "\r\n\r\n");
    ASSERT_TRUE(body_start != NULL);
    body_start += 4;
    size_t resp_body_len = (size_t)(total - (body_start - buf));
    ASSERT_EQ(resp_body_len, (size_t)(16 * 1024));

    /* Verify all bytes are 'Z' */
    int all_z = 1;
    for (size_t j = 0; j < resp_body_len; j++) {
        if (body_start[j] != 'Z') { all_z = 0; break; }
    }
    ASSERT_TRUE(all_z);

    stop_server();
}

/* ── Signal handling test ───────────────────────────────────────────── */

/* POSIX-only: exercises SIGTERM-driven shutdown via kill()/getpid(), which
 * have no Winsock/net_compat mapping (Windows has no POSIX signal delivery).
 * Excluded from the Windows build; unchanged on POSIX. */
#if !defined(_WIN32)

static KlHttpServer signal_server;

static void signal_server_thread(void *arg) {
    (void)arg;
    kl_http_server_run(&signal_server);
}

UTEST(integration, signal_stop) {
    KlHttpServerConfig cfg = {
        .port = 0,
        .install_signal_handlers = 1,
    };
    kl_http_server_init(&signal_server, &cfg);
    kl_http_server_route(&signal_server, "GET", "/hello", handle_hello, NULL, NULL);

    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, signal_server_thread, NULL);
    wait_for_bind(&signal_server);
    int sig_port = kl_http_server_bound_port(&signal_server);

    /* Verify server is up */
    int fd = connect_to(sig_port);
    ASSERT_TRUE(fd >= 0);
    const char *req = "GET /hello HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Connection: close\r\n"
                      "\r\n";
    (void)kl_test_sockwrite(fd, req, strlen(req));
    char buf[4096];
    read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);
    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);

    /* Send SIGTERM to ourselves; handler should stop the server */
    kill(getpid(), SIGTERM);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&signal_server);

    /* If we get here, the server exited cleanly */
    ASSERT_TRUE(1);
}

#endif /* !_WIN32 */

/* ── Middleware integration tests ────────────────────────────────────── */

static int cors_middleware(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_header(res, "Access-Control-Allow-Origin", "*");
    return 0;
}

static int auth_middleware(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    const char *secret = ctx;
    size_t tok_len;
    const char *tok = kl_http_request_header_len(req, "Authorization", &tok_len);
    size_t secret_len = strlen(secret);
    if (!tok || tok_len != secret_len || memcmp(tok, secret, secret_len) != 0) {
        kl_http_response_error(res, 401, "Unauthorized");
        return 1;
    }
    return 0;
}

static void handle_mw_hello(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_json(res, 200, "{\"ok\":true}", 11);
}

static void handle_mw_echo(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    KlHttpBufReader *br = (KlHttpBufReader *)req->body_reader;
    kl_http_response_status(res, 200);
    kl_http_response_header(res, "Content-Type", "text/plain");
    if (br && br->len > 0)
        kl_http_response_body_borrow(res, br->data, br->len);
    else
        kl_http_response_body_borrow(res, "no body", 7);
}

static KlHttpServer mw_server;

static void mw_server_thread(void *arg) {
    (void)arg;
    kl_http_server_run(&mw_server);
}

static KlPlatThread mw_server_tid;
static int mw_port;

static void start_mw_server(void) {
    KlHttpServerConfig cfg = {.port = 0};
    kl_http_server_init(&mw_server, &cfg);

    /* Register middleware */
    kl_http_server_use(&mw_server, "*", "/*", cors_middleware, NULL);
    kl_http_server_use(&mw_server, "GET", "/api/*", auth_middleware, (void *)"secret123");

    /* Register routes */
    kl_http_server_route(&mw_server, "GET", "/hello", handle_mw_hello, NULL, NULL);
    kl_http_server_route(&mw_server, "GET", "/api/data", handle_mw_hello, NULL, NULL);
    kl_http_server_route(&mw_server, "POST", "/api/echo", handle_mw_echo,
                    (void *)(size_t)(64 * 1024), kl_http_body_reader_buffer);

    kl_internal_plat_thread_create(&mw_server_tid, mw_server_thread, NULL);
    wait_for_bind(&mw_server);
    mw_port = kl_http_server_bound_port(&mw_server);
}

static void stop_mw_server(void) {
    kl_http_server_stop(&mw_server);
    kl_internal_plat_thread_join(&mw_server_tid);
    kl_http_server_free(&mw_server);
}

UTEST(integration, middleware_cors) {
    start_mw_server();

    int fd = connect_to(mw_port);
    ASSERT_TRUE(fd >= 0);

    const char *req = "GET /hello HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Connection: close\r\n"
                      "\r\n";
    (void)kl_test_sockwrite(fd, req, strlen(req));

    char buf[4096];
    read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);

    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);
    ASSERT_TRUE(strstr(buf, "Access-Control-Allow-Origin: *") != NULL);
    ASSERT_TRUE(strstr(buf, "{\"ok\":true}") != NULL);

    stop_mw_server();
}

UTEST(integration, middleware_auth_reject) {
    start_mw_server();

    int fd = connect_to(mw_port);
    ASSERT_TRUE(fd >= 0);

    /* No Authorization header → should get 401 */
    const char *req = "GET /api/data HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Connection: close\r\n"
                      "\r\n";
    (void)kl_test_sockwrite(fd, req, strlen(req));

    char buf[4096];
    read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);

    ASSERT_TRUE(strstr(buf, "401") != NULL);
    /* CORS header should still be present (runs before auth) */
    ASSERT_TRUE(strstr(buf, "Access-Control-Allow-Origin: *") != NULL);

    stop_mw_server();
}

UTEST(integration, middleware_auth_pass) {
    start_mw_server();

    int fd = connect_to(mw_port);
    ASSERT_TRUE(fd >= 0);

    const char *req = "GET /api/data HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Authorization: secret123\r\n"
                      "Connection: close\r\n"
                      "\r\n";
    (void)kl_test_sockwrite(fd, req, strlen(req));

    char buf[4096];
    read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);

    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);
    ASSERT_TRUE(strstr(buf, "Access-Control-Allow-Origin: *") != NULL);
    ASSERT_TRUE(strstr(buf, "{\"ok\":true}") != NULL);

    stop_mw_server();
}

static int mw_add_x_first(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_header(res, "X-First", "1");
    return 0;
}

static int mw_add_x_second(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_header(res, "X-Second", "2");
    return 0;
}

static KlHttpServer chain_server;

static void chain_server_thread(void *arg) {
    (void)arg;
    kl_http_server_run(&chain_server);
}

UTEST(integration, middleware_chain_order) {
    KlHttpServerConfig cfg = {.port = 0};
    kl_http_server_init(&chain_server, &cfg);
    kl_http_server_use(&chain_server, "*", "/*", mw_add_x_first, NULL);
    kl_http_server_use(&chain_server, "*", "/*", mw_add_x_second, NULL);
    kl_http_server_route(&chain_server, "GET", "/hello", handle_mw_hello, NULL, NULL);

    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, chain_server_thread, NULL);
    wait_for_bind(&chain_server);

    int fd = connect_to(kl_http_server_bound_port(&chain_server));
    ASSERT_TRUE(fd >= 0);

    const char *req = "GET /hello HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Connection: close\r\n"
                      "\r\n";
    (void)kl_test_sockwrite(fd, req, strlen(req));

    char buf[4096];
    read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);

    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);
    ASSERT_TRUE(strstr(buf, "X-First: 1") != NULL);
    ASSERT_TRUE(strstr(buf, "X-Second: 2") != NULL);

    /* Verify order: X-First appears before X-Second in response */
    char *p1 = strstr(buf, "X-First");
    char *p2 = strstr(buf, "X-Second");
    ASSERT_TRUE(p1 != NULL);
    ASSERT_TRUE(p2 != NULL);
    ASSERT_TRUE(p1 < p2);

    kl_http_server_stop(&chain_server);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&chain_server);
}

static KlHttpServer sc_body_server;

static void sc_body_server_thread(void *arg) {
    (void)arg;
    kl_http_server_run(&sc_body_server);
}

static int mw_reject_all(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_error(res, 403, "Forbidden");
    return 1;
}

UTEST(integration, middleware_short_circuit_body) {
    KlHttpServerConfig cfg = {.port = 0};
    kl_http_server_init(&sc_body_server, &cfg);
    kl_http_server_use(&sc_body_server, "*", "/*", mw_reject_all, NULL);
    kl_http_server_route(&sc_body_server, "POST", "/echo", handle_mw_echo,
                    (void *)(size_t)(64 * 1024), kl_http_body_reader_buffer);

    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, sc_body_server_thread, NULL);
    wait_for_bind(&sc_body_server);

    int fd = connect_to(kl_http_server_bound_port(&sc_body_server));
    ASSERT_TRUE(fd >= 0);

    /* POST with body; middleware should reject before body is read */
    const char *req = "POST /echo HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Content-Length: 5\r\n"
                      "Connection: close\r\n"
                      "\r\n"
                      "hello";
    (void)kl_test_sockwrite(fd, req, strlen(req));

    char buf[4096];
    read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);

    ASSERT_TRUE(strstr(buf, "403") != NULL);

    kl_http_server_stop(&sc_body_server);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&sc_body_server);
}

UTEST(integration, route_params) {
    start_server();

    int fd = connect_to(test_port);
    ASSERT_TRUE(fd >= 0);

    const char *req = "GET /users/42 HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Connection: close\r\n"
                      "\r\n";
    (void)kl_test_sockwrite(fd, req, strlen(req));

    char buf[4096];
    read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);

    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);
    ASSERT_TRUE(strstr(buf, "\"id\":\"42\"") != NULL);
    ASSERT_TRUE(strstr(buf, "\"num_params\":1") != NULL);

    stop_server();
}

/* ── Empty header values ─────────────────────────────────────────────── */

/* llhttp reports an empty header value at the first byte of the NEXT line. Recorded as is, the
 * server's NUL-termination of that value blanked the next header's name, so the header after an
 * empty one vanished from lookups. Both must be visible: the empty one as "", the next intact. */
static void handle_empty_hdr(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    const char *empty = kl_http_request_header(req, "X-Empty");
    const char *after = kl_http_request_header(req, "X-After");
    char body[96];
    int n = snprintf(body, sizeof(body), "empty=%s after=%s",
                     empty ? (empty[0] ? "nonempty" : "blank") : "missing",
                     after ? after : "missing");
    kl_http_response_status(res, 200);
    (void)kl_http_response_body_copy(res, body, (size_t)n);
}

static KlHttpServer empty_hdr_server;

static void empty_hdr_server_thread(void *arg) {
    (void)arg;
    kl_http_server_run(&empty_hdr_server);
}

UTEST(integration, empty_header_value_keeps_the_next_header) {
    KlHttpServerConfig cfg = {.port = 0};
    kl_http_server_init(&empty_hdr_server, &cfg);
    kl_http_server_route(&empty_hdr_server, "GET", "/h", handle_empty_hdr, NULL, NULL);

    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, empty_hdr_server_thread, NULL);
    wait_for_bind(&empty_hdr_server);

    static char buf[2][4096];
    const char *reqs[2] = {
        "GET /h HTTP/1.1\r\nHost: x\r\nX-Empty:\r\nX-After: yes\r\nConnection: close\r\n\r\n",
        "GET /h HTTP/1.1\r\nHost: x\r\nX-Empty:   \r\nX-After: yes\r\nConnection: close\r\n\r\n",
    };
    for (int i = 0; i < 2; i++) {
        buf[i][0] = '\0';
        int fd = connect_to(kl_http_server_bound_port(&empty_hdr_server));
        if (fd < 0) continue;
        (void)kl_test_sockwrite(fd, reqs[i], strlen(reqs[i]));
        read_response(fd, buf[i], sizeof(buf[i]));
        kl_test_closesock(fd);
    }

    kl_http_server_stop(&empty_hdr_server);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&empty_hdr_server);

    ASSERT_TRUE(strstr(buf[0], "empty=blank after=yes") != NULL);   /* no whitespace */
    ASSERT_TRUE(strstr(buf[1], "empty=blank after=yes") != NULL);   /* whitespace only */
}

/* ── A paused body whose client goes away ─────────────────────────────── */

/* A route whose body reader pauses the body on its first bytes and never resumes it. Its client
 * then disconnects. The connection must be reclaimed at the body deadline (on a completion loop
 * nothing is posted while paused, so there is no op to cancel), and the next connection given the
 * same pool slot must not inherit the pause. */
typedef struct { KlHttpBodyReader base; KlAllocator *alloc; const KlHttpRequest *req; } PauseReader;

static int  pause_on_data(KlHttpBodyReader *self, const char *data, size_t len) {
    (void)data; (void)len;
    kl_http_request_pause_body(((PauseReader *)self)->req);
    return 0;
}
static void pause_on_complete(KlHttpBodyReader *self) { (void)self; }
static void pause_on_error(KlHttpBodyReader *self)    { (void)self; }
static void pause_destroy(KlHttpBodyReader *self) {
    PauseReader *r = (PauseReader *)self;
    kl_free(r->alloc, r, sizeof(*r));
}
static KlHttpBodyReader *pause_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    (void)ud;
    PauseReader *r = kl_malloc(alloc, sizeof(*r));
    if (!r) return NULL;
    memset(r, 0, sizeof(*r));
    r->base.on_data = pause_on_data;
    r->base.on_complete = pause_on_complete;
    r->base.on_error = pause_on_error;
    r->base.destroy = pause_destroy;
    r->alloc = alloc;
    r->req = req;
    return &r->base;
}
static void handle_pause(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)req; (void)ctx;
    kl_http_response_status(res, 200);
    kl_http_response_body_borrow(res, "unreachable", 11);
}

static void set_recv_timeout(int fd, int ms) {
#ifdef _WIN32
    DWORD tv = (DWORD)ms;
#else
    struct timeval tv = { ms / 1000, (ms % 1000) * 1000 };
#endif
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof tv);
}

static void handle_post_mw_echo(KlHttpRequest *req, KlHttpResponse *res, void *ctx);
static KlHttpServer pause_slot_server;

static void pause_slot_server_thread(void *arg) {
    (void)arg;
    kl_http_server_run(&pause_slot_server);
}

UTEST(integration, paused_body_client_gone_frees_a_clean_slot) {
    KlHttpServerConfig cfg = {.port = 0, .max_connections = 1,
                              .read_timeout_ms = 300, .body_timeout_ms = 300};
    kl_http_server_init(&pause_slot_server, &cfg);
    kl_http_server_route(&pause_slot_server, "POST", "/pause", handle_pause, NULL, pause_factory);
    kl_http_server_route(&pause_slot_server, "POST", "/echo", handle_post_mw_echo,
                    (void *)(size_t)(64 * 1024), kl_http_body_reader_buffer);

    static KlTestStatsProbe probe;
    ASSERT_EQ(0, kl_test_stats_probe_init(&probe, &pause_slot_server));
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, pause_slot_server_thread, NULL);
    wait_for_bind(&pause_slot_server);
    int port = kl_http_server_bound_port(&pause_slot_server);

    /* 1: start a body, get it paused, go away. */
    int fd = connect_to(port);
    const char *h1 = "POST /pause HTTP/1.1\r\nHost: x\r\nContent-Length: 100\r\n\r\n";
    if (fd >= 0) {
        (void)kl_test_sockwrite(fd, h1, strlen(h1));
        kl_test_sleep_ms(100);
        (void)kl_test_sockwrite(fd, "0123456789", 10);
        kl_test_sleep_ms(100);
        kl_test_closesock(fd);
    }

    /* The body deadline must reclaim that slot. */
    int active = -1, probe_failed = 0;
    for (int i = 0; i < 40; i++) {
        KlHttpServerStats st;
        if (kl_test_stats_probe_get(&probe, &st) != 0) { probe_failed = 1; break; }
        active = st.active_connections;
        if (active == 0) break;
        kl_test_sleep_ms(100);
    }

    /* 2: an ordinary upload on the same (only) slot, its body in a later read. */
    static char buf[4096];
    buf[0] = '\0';
    fd = connect_to(port);
    const char *h2 = "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nConnection: close\r\n\r\n";
    if (fd >= 0) {
        set_recv_timeout(fd, 3000);
        (void)kl_test_sockwrite(fd, h2, strlen(h2));
        kl_test_sleep_ms(100);
        (void)kl_test_sockwrite(fd, "hello", 5);
        read_response(fd, buf, sizeof(buf));
        kl_test_closesock(fd);
    }

    kl_http_server_stop(&pause_slot_server);
    kl_internal_plat_thread_join(&tid);
    kl_test_stats_probe_free(&probe);
    kl_http_server_free(&pause_slot_server);
    ASSERT_EQ(probe_failed, 0);                    /* the loop answered every probe */

    ASSERT_EQ(active, 0);
    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);
    ASSERT_TRUE(strstr(buf, "hello") != NULL);
}

/* ── An active upload is not idle ──────────────────────────────────────── */

/* On a completion loop the idle clock was refreshed only at accept and keep-alive reset, never by a
 * completed receive, so a body still arriving read_timeout_ms after the request began was cut off
 * mid-upload. A readiness loop refreshes it on every readable. A slow but steady upload, each byte
 * well within read_timeout_ms of the last, must complete. */
static KlHttpServer slow_up_server;
static void slow_up_thread(void *arg) { (void)arg; kl_http_server_run(&slow_up_server); }

UTEST(integration, a_slow_but_steady_upload_is_not_timed_out) {
    KlHttpServerConfig cfg = {.port = 0, .read_timeout_ms = 500, .body_timeout_ms = 10000};
    kl_http_server_init(&slow_up_server, &cfg);
    kl_http_server_route(&slow_up_server, "POST", "/echo", handle_post_mw_echo,
                    (void *)(size_t)(64 * 1024), kl_http_body_reader_buffer);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, slow_up_thread, NULL);
    wait_for_bind(&slow_up_server);

    static char buf[4096];
    buf[0] = '\0';
    int fd = connect_to(kl_http_server_bound_port(&slow_up_server));
    const char *body = "abcdefghijklmnopqrst";              /* 20 bytes, one every 150 ms: 3 s */
    if (fd >= 0) {
        set_recv_timeout(fd, 3000);
        const char *h = "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 20\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(fd, h, strlen(h));
        for (int i = 0; i < 20; i++) {
            kl_test_sleep_ms(150);
            (void)kl_test_sockwrite(fd, body + i, 1);
        }
        read_response(fd, buf, sizeof(buf));
        kl_test_closesock(fd);
    }

    kl_http_server_stop(&slow_up_server);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&slow_up_server);

    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);            /* was (completion): closed at 500 ms */
    ASSERT_TRUE(strstr(buf, body) != NULL);
}

/* ── Pause and resume in the same callback ───────────────────────────── */

/* A body reader that pauses and at once resumes from on_data (a back-pressure check that finds
 * room again). On a completion loop the resume posted a receive while the body phase posted
 * another, so two receives wrote into read_buf at once: the body arrived corrupted or misaccounted.
 * The reader keeps every byte; the handler echoes them, and they must match what was sent. */
typedef struct { KlHttpBodyReader base; KlAllocator *alloc; const KlHttpRequest *req;
                 char data[4096]; size_t len; } BounceReader;
static int bounce_on_data(KlHttpBodyReader *self, const char *data, size_t len) {
    BounceReader *r = (BounceReader *)self;
    if (len > sizeof(r->data) - r->len) return -1;
    memcpy(r->data + r->len, data, len);
    r->len += len;
    kl_http_request_pause_body(r->req);
    kl_http_request_resume_body(r->req);
    return 0;
}
static void bounce_noop(KlHttpBodyReader *self) { (void)self; }
static void bounce_destroy(KlHttpBodyReader *self) {
    BounceReader *r = (BounceReader *)self;
    kl_free(r->alloc, r, sizeof(*r));
}
static KlHttpBodyReader *bounce_factory(KlAllocator *alloc, const KlHttpRequest *req, void *ud) {
    (void)ud;
    BounceReader *r = kl_malloc(alloc, sizeof(*r));
    if (!r) return NULL;
    memset(r, 0, sizeof(*r));
    r->base.on_data = bounce_on_data;
    r->base.on_complete = bounce_noop;
    r->base.on_error = bounce_noop;
    r->base.destroy = bounce_destroy;
    r->alloc = alloc;
    r->req = req;
    return &r->base;
}
static void handle_bounce(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    BounceReader *r = (BounceReader *)req->body_reader;
    kl_http_response_status(res, 200);
    kl_http_response_body_borrow(res, r ? r->data : "", r ? r->len : 0);
}
static KlHttpServer bounce_server;
static void bounce_thread(void *arg) { (void)arg; kl_http_server_run(&bounce_server); }

UTEST(integration, pause_and_resume_in_on_data_keeps_the_body_intact) {
    KlHttpServerConfig cfg = {.port = 0};
    kl_http_server_init(&bounce_server, &cfg);
    kl_http_server_route(&bounce_server, "POST", "/bounce", handle_bounce, NULL, bounce_factory);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, bounce_thread, NULL);
    wait_for_bind(&bounce_server);

    static char sent[3000];
    for (size_t i = 0; i < sizeof sent; i++) sent[i] = (char)('A' + (i % 26));
    static char buf[8192];
    buf[0] = '\0';
    kl_ssize_t got = 0;
    int fd = connect_to(kl_http_server_bound_port(&bounce_server));
    if (fd >= 0) {
        set_recv_timeout(fd, 3000);
        const char *h = "POST /bounce HTTP/1.1\r\nHost: x\r\nContent-Length: 3000\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(fd, h, strlen(h));
        for (int i = 0; i < 3; i++) {                       /* three reads' worth */
            kl_test_sleep_ms(100);
            (void)kl_test_sockwrite(fd, sent + i * 1000, 1000);
        }
        got = read_response(fd, buf, sizeof(buf));
        kl_test_closesock(fd);
    }

    kl_http_server_stop(&bounce_server);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&bounce_server);

    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);
    const char *b = strstr(buf, "\r\n\r\n");
    ASSERT_TRUE(b != NULL);
    b += 4;
    ASSERT_EQ((kl_ssize_t)(buf + got - b), (kl_ssize_t)sizeof sent);
    ASSERT_EQ(memcmp(b, sent, sizeof sent), 0);             /* was (completion): overlapped reads */
}

/* ── Post-body middleware integration tests ──────────────────────────── */

static int post_mw_check_body(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    KlHttpBufReader *br = (KlHttpBufReader *)req->body_reader;
    if (br && br->len >= 6 && memcmp(br->data, "secret", 6) == 0) {
        return 0;  /* continue to handler */
    }
    kl_http_response_error(res, 403, "Forbidden");
    return 1;
}

static void handle_post_mw_echo(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)ctx;
    KlHttpBufReader *br = (KlHttpBufReader *)req->body_reader;
    kl_http_response_status(res, 200);
    kl_http_response_header(res, "Content-Type", "text/plain");
    if (br && br->len > 0)
        kl_http_response_body_borrow(res, br->data, br->len);
    else
        kl_http_response_body_borrow(res, "no body", 7);
}

static KlHttpServer post_mw_server;

static void post_mw_server_thread(void *arg) {
    (void)arg;
    kl_http_server_run(&post_mw_server);
}

UTEST(integration, post_middleware_body_access) {
    KlHttpServerConfig cfg = {.port = 0};
    kl_http_server_init(&post_mw_server, &cfg);
    kl_http_server_use_post(&post_mw_server, "POST", "/*", post_mw_check_body, NULL);
    kl_http_server_route(&post_mw_server, "POST", "/submit", handle_post_mw_echo,
                    (void *)(size_t)(64 * 1024), kl_http_body_reader_buffer);
    kl_http_server_route(&post_mw_server, "GET", "/hello", handle_hello, NULL, NULL);

    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, post_mw_server_thread, NULL);
    wait_for_bind(&post_mw_server);
    int pmw_port = kl_http_server_bound_port(&post_mw_server);

    /* POST with valid body; should pass post-middleware */
    int fd = connect_to(pmw_port);
    ASSERT_TRUE(fd >= 0);
    const char *req1 = "POST /submit HTTP/1.1\r\n"
                       "Host: localhost\r\n"
                       "Content-Length: 11\r\n"
                       "Connection: close\r\n"
                       "\r\n"
                       "secret data";
    (void)kl_test_sockwrite(fd, req1, strlen(req1));
    char buf[4096];
    read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);
    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);
    ASSERT_TRUE(strstr(buf, "secret data") != NULL);

    /* POST with invalid body; should be rejected by post-middleware */
    fd = connect_to(pmw_port);
    ASSERT_TRUE(fd >= 0);
    const char *req2 = "POST /submit HTTP/1.1\r\n"
                       "Host: localhost\r\n"
                       "Content-Length: 5\r\n"
                       "Connection: close\r\n"
                       "\r\n"
                       "wrong";
    (void)kl_test_sockwrite(fd, req2, strlen(req2));
    read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);
    ASSERT_TRUE(strstr(buf, "403") != NULL);

    /* GET skips POST-only post-middleware; should succeed */
    fd = connect_to(pmw_port);
    ASSERT_TRUE(fd >= 0);
    const char *req3 = "GET /hello HTTP/1.1\r\n"
                       "Host: localhost\r\n"
                       "Connection: close\r\n"
                       "\r\n";
    (void)kl_test_sockwrite(fd, req3, strlen(req3));
    read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);
    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);

    kl_http_server_stop(&post_mw_server);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&post_mw_server);
}

/* The body arrives in a later read than the headers. Body reads reuse read_buf from offset 0,
 * where the request line was, so post-body middleware must be matched while the request line is
 * still intact: matching after the body would compare "wrong" against "POST" and skip the check
 * (the handler would then echo the body with 200). */
static KlHttpServer post_mw_split_server;

static void post_mw_split_server_thread(void *arg) {
    (void)arg;
    kl_http_server_run(&post_mw_split_server);
}

UTEST(integration, post_middleware_runs_when_body_arrives_later) {
    KlHttpServerConfig cfg = {.port = 0};
    kl_http_server_init(&post_mw_split_server, &cfg);
    kl_http_server_use_post(&post_mw_split_server, "POST", "/*", post_mw_check_body, NULL);
    kl_http_server_route(&post_mw_split_server, "POST", "/submit", handle_post_mw_echo,
                    (void *)(size_t)(64 * 1024), kl_http_body_reader_buffer);

    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, post_mw_split_server_thread, NULL);
    wait_for_bind(&post_mw_split_server);

    int fd = connect_to(kl_http_server_bound_port(&post_mw_split_server));
    ASSERT_TRUE(fd >= 0);
    const char *hdrs = "POST /submit HTTP/1.1\r\n"
                       "Host: localhost\r\n"
                       "Content-Length: 5\r\n"
                       "Connection: close\r\n"
                       "\r\n";
    (void)kl_test_sockwrite(fd, hdrs, strlen(hdrs));
    kl_test_sleep_ms(150);                     /* let the server read the headers on their own */
    (void)kl_test_sockwrite(fd, "wrong", 5);
    char buf[4096];
    read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);

    kl_http_server_stop(&post_mw_split_server);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&post_mw_split_server);

    ASSERT_TRUE(strstr(buf, "403") != NULL);
}

/* Post-body middleware reads the request's headers, path and method (a CSRF check reads Cookie or a
 * token header). When the body arrives in a later read it is read into read_buf from offset 0, where
 * the request line and headers were, so those pointers then pointed at body bytes. The headers must
 * still be the request's own once the body is in. */
static char g_seen_token[64], g_seen_path[64], g_seen_method[16];
static int post_mw_read_headers(KlHttpRequest *req, KlHttpResponse *res, void *ctx) {
    (void)res; (void)ctx;
    const char *t = kl_http_request_header(req, "X-Token");
    snprintf(g_seen_token, sizeof g_seen_token, "%s", t ? t : "(none)");
    snprintf(g_seen_path, sizeof g_seen_path, "%.*s", (int)req->path_len, req->path);
    snprintf(g_seen_method, sizeof g_seen_method, "%.*s", (int)req->method_len, req->method);
    return 0;
}
static KlHttpServer post_mw_hdr_server;
static void post_mw_hdr_server_thread(void *arg) { (void)arg; kl_http_server_run(&post_mw_hdr_server); }

UTEST(integration, post_middleware_sees_the_request_headers_after_a_later_body) {
    KlHttpServerConfig cfg = {.port = 0};
    kl_http_server_init(&post_mw_hdr_server, &cfg);
    kl_http_server_use_post(&post_mw_hdr_server, "POST", "/*", post_mw_read_headers, NULL);
    kl_http_server_route(&post_mw_hdr_server, "POST", "/submit", handle_post_mw_echo,
                    (void *)(size_t)(64 * 1024), kl_http_body_reader_buffer);
    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, post_mw_hdr_server_thread, NULL);
    wait_for_bind(&post_mw_hdr_server);

    g_seen_token[0] = g_seen_path[0] = g_seen_method[0] = '\0';
    char buf[4096];
    buf[0] = '\0';
    int fd = connect_to(kl_http_server_bound_port(&post_mw_hdr_server));
    if (fd >= 0) {
        const char *hdrs = "POST /submit HTTP/1.1\r\nHost: localhost\r\nX-Token: abc123\r\n"
                           "Content-Length: 40\r\nConnection: close\r\n\r\n";
        (void)kl_test_sockwrite(fd, hdrs, strlen(hdrs));
        kl_test_sleep_ms(150);                 /* the body comes in a later read */
        (void)kl_test_sockwrite(fd, "ZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZ", 40);
        read_response(fd, buf, sizeof(buf));
        kl_test_closesock(fd);
    }
    kl_http_server_stop(&post_mw_hdr_server);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&post_mw_hdr_server);

    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);
    ASSERT_STREQ(g_seen_token, "abc123");      /* was: body bytes, or no header at all */
    ASSERT_STREQ(g_seen_path, "/submit");
    ASSERT_STREQ(g_seen_method, "POST");
}

static KlHttpServer post_mw_ka_server;

static void post_mw_ka_server_thread(void *arg) {
    (void)arg;
    kl_http_server_run(&post_mw_ka_server);
}

UTEST(integration, post_middleware_keepalive_preserved) {
    KlHttpServerConfig cfg = {.port = 0};
    kl_http_server_init(&post_mw_ka_server, &cfg);
    kl_http_server_use_post(&post_mw_ka_server, "POST", "/*", post_mw_check_body, NULL);
    kl_http_server_route(&post_mw_ka_server, "POST", "/submit", handle_post_mw_echo,
                    (void *)(size_t)(64 * 1024), kl_http_body_reader_buffer);
    kl_http_server_route(&post_mw_ka_server, "GET", "/hello", handle_hello, NULL, NULL);

    KlPlatThread tid;
    kl_internal_plat_thread_create(&tid, post_mw_ka_server_thread, NULL);
    wait_for_bind(&post_mw_ka_server);

    /* Post-middleware rejection should preserve keep-alive */
    int fd = connect_to(kl_http_server_bound_port(&post_mw_ka_server));
    ASSERT_TRUE(fd >= 0);

    /* First: POST rejected by post-middleware (body consumed → keep-alive OK) */
    const char *req1 = "POST /submit HTTP/1.1\r\n"
                       "Host: localhost\r\n"
                       "Content-Length: 5\r\n"
                       "\r\n"
                       "wrong";
    (void)kl_test_sockwrite(fd, req1, strlen(req1));

    /* Read first response */
    char buf[8192];
    kl_ssize_t total = 0;
    kl_ssize_t n;
    while ((n = kl_test_sockread(fd, buf + total, sizeof(buf) - (size_t)total - 1)) > 0) {
        total += n;
        buf[total] = '\0';
        char *body_start = strstr(buf, "\r\n\r\n");
        if (body_start) {
            body_start += 4;
            char *cl = strstr(buf, "Content-Length:");
            if (cl) {
                size_t cl_val = (size_t)strtol(cl + 15, NULL, 10);
                size_t body_received = (size_t)(total - (body_start - buf));
                if (body_received >= cl_val) break;
            }
        }
    }
    ASSERT_TRUE(strstr(buf, "403") != NULL);

    /* Second: GET on same connection; should work if keep-alive preserved */
    const char *req2 = "GET /hello HTTP/1.1\r\n"
                       "Host: localhost\r\n"
                       "Connection: close\r\n"
                       "\r\n";
    (void)kl_test_sockwrite(fd, req2, strlen(req2));

    char buf2[4096];
    read_response(fd, buf2, sizeof(buf2));
    kl_test_closesock(fd);
    ASSERT_TRUE(strstr(buf2, "200 OK") != NULL);
    ASSERT_TRUE(strstr(buf2, "{\"msg\":\"hello\"}") != NULL);

    kl_http_server_stop(&post_mw_ka_server);
    kl_internal_plat_thread_join(&tid);
    kl_http_server_free(&post_mw_ka_server);
}

/* ── Global body size limit tests ─────────────────────────────────── */

UTEST(integration, global_body_limit_413) {
    start_server();

    int fd = connect_to(test_port);
    ASSERT_TRUE(fd >= 0);

    /* POST to route with no body reader, Content-Length exceeds the 128KB limit */
    const char *req = "POST /no-reader HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Content-Length: 200000\r\n"
                      "Connection: close\r\n"
                      "\r\n";
    (void)kl_test_sockwrite(fd, req, strlen(req));

    char buf[4096];
    read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);

    ASSERT_TRUE(strstr(buf, "413") != NULL);

    stop_server();
}

UTEST(integration, global_body_limit_ok) {
    start_server();

    int fd = connect_to(test_port);
    ASSERT_TRUE(fd >= 0);

    /* POST to route with no body reader, body within the 128KB limit */
    char body[100];
    memset(body, 'X', sizeof(body));

    char hdr[256];
    snprintf(hdr, sizeof(hdr),
             "POST /no-reader HTTP/1.1\r\n"
             "Host: localhost\r\n"
             "Content-Length: %zu\r\n"
             "Connection: close\r\n"
             "\r\n", sizeof(body));
    (void)kl_test_sockwrite(fd, hdr, strlen(hdr));
    (void)kl_test_sockwrite(fd, body, sizeof(body));

    char buf[4096];
    read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);

    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);

    stop_server();
}

UTEST(integration, reader_route_within_server_limit) {
    start_server();

    int fd = connect_to(test_port);
    ASSERT_TRUE(fd >= 0);

    /* POST to /echo with a 32KB body: within both the 64KB reader and the 128KB server limit */
    size_t body_len = 32768;
    char *body = malloc(body_len);
    ASSERT_TRUE(body != NULL);
    memset(body, 'Y', body_len);

    char hdr[256];
    snprintf(hdr, sizeof(hdr),
             "POST /echo HTTP/1.1\r\n"
             "Host: localhost\r\n"
             "Content-Length: %zu\r\n"
             "Connection: close\r\n"
             "\r\n", body_len);
    (void)kl_test_sockwrite(fd, hdr, strlen(hdr));
    (void)kl_test_sockwrite(fd, body, body_len);

    char buf[65536];
    kl_ssize_t total = read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);

    ASSERT_TRUE(strstr(buf, "200 OK") != NULL);

    /* Verify echoed body length */
    char *body_start = strstr(buf, "\r\n\r\n");
    ASSERT_TRUE(body_start != NULL);
    body_start += 4;
    size_t resp_body_len = (size_t)(total - (body_start - buf));
    ASSERT_EQ(resp_body_len, body_len);

    free(body);
    stop_server();
}

/* The server limit applies to a route WITH a body reader too (it used to bind only the discard
 * path): a Content-Length over it is answered 413 before the reader is made. */
UTEST(integration, server_limit_applies_to_reader_route) {
    start_server();

    int fd = connect_to(test_port);
    ASSERT_TRUE(fd >= 0);

    const char *req = "POST /echo HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Content-Length: 200000\r\n"
                      "Connection: close\r\n"
                      "\r\n";
    (void)kl_test_sockwrite(fd, req, strlen(req));

    char buf[4096];
    read_response(fd, buf, sizeof(buf));
    kl_test_closesock(fd);

    ASSERT_TRUE(strstr(buf, "413") != NULL);

    stop_server();
}

UTEST_MAIN();
