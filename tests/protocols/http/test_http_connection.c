#include "utest.h"
#include "../../../src/protocols/http/http_conn_internal.h"
#include <keel/clock.h>
#include <keel/http_connection.h>
#include <keel/event_ctx.h>
#include <keel/socket.h>
#include <errno.h>
#include <string.h>

static int transient_calls, transient_interrupt, transient_terminal, transient_errors;
static kl_ssize_t transient_recv(void *ctx, KlSocketHandle fd, void *buf, size_t cap) {
    (void)ctx; (void)fd; (void)buf; (void)cap;
    transient_calls++;
    if (transient_interrupt && transient_calls == 1) { errno = EINTR; return -1; }
    if (transient_terminal == 1) return 0;
    errno = transient_terminal == 2 ? ECONNRESET : EAGAIN;
    return -1;
}
static KlIoStatus transient_status(void *ctx) {
    (void)ctx;
    if (errno == EINTR) return KL_IO_INTERRUPTED;
    return errno == EAGAIN ? KL_IO_WOULD_BLOCK : KL_IO_RESET;
}
static void transient_body_error(KlHttpBodyReader *reader) { (void)reader; transient_errors++; }

UTEST(connection, readiness_transient_recv_does_not_end_headers_or_body) {
    const KlSocketOps ops = { .recv = transient_recv, .io_status = transient_status };
    const KlSocketProvider provider = { .ops = &ops, .capabilities = KL_SOCK_CAP_NATIVE_FD };
    KlEventCtx ev = { .sockets = &provider };
    KlHttpBodyReader reader = { .on_error = transient_body_error };
    char buf[256]; KlHttpRouter router = {0};
    for (int body = 0; body < 2; body++) for (int interrupt = 0; interrupt < 2; interrupt++) {
        KlHttpConn c; memset(&c, 0, sizeof(c));
        c.stream.ctx = &ev; c.stream.fd = 42;
        c.stream.read_buf = buf; c.stream.read_cap = sizeof(buf);
        c.state = body ? KL_HTTP_CONN_READING_BODY : KL_HTTP_CONN_READING;
        c.req.body_reader = body ? &reader : NULL;
        c.req.content_length = body ? 8 : 0;       /* a body is still to come */
        c.max_header_size = sizeof(buf);
        transient_calls = transient_errors = transient_terminal = 0;
        transient_interrupt = interrupt;
        KlHttpConnState state = c.state;
        ASSERT_EQ(state, kl_internal_http_conn_on_readable(&c, &router));
        ASSERT_EQ(1 + interrupt, transient_calls); /* EINTR retried, would-block re-armed */
        ASSERT_EQ(0, transient_errors);
        ASSERT_EQ((size_t)0, c.stream.read_len);
    }
}

UTEST(connection, readiness_eof_and_reset_still_end_headers_or_body) {
    const KlSocketOps ops = { .recv = transient_recv, .io_status = transient_status };
    const KlSocketProvider provider = { .ops = &ops, .capabilities = KL_SOCK_CAP_NATIVE_FD };
    KlEventCtx ev = { .sockets = &provider };
    KlHttpBodyReader reader = { .on_error = transient_body_error };
    char buf[256]; KlHttpRouter router = {0};
    for (int body = 0; body < 2; body++) for (int terminal = 1; terminal < 3; terminal++) {
        KlHttpConn c; memset(&c, 0, sizeof(c));
        c.stream.ctx = &ev; c.stream.fd = 42;
        c.stream.read_buf = buf; c.stream.read_cap = sizeof(buf);
        c.state = body ? KL_HTTP_CONN_READING_BODY : KL_HTTP_CONN_READING;
        c.req.body_reader = body ? &reader : NULL;
        c.req.content_length = body ? 8 : 0;       /* a body is still to come */
        c.max_header_size = sizeof(buf);
        transient_calls = transient_errors = transient_interrupt = 0;
        transient_terminal = terminal;
        ASSERT_EQ(KL_HTTP_CONN_CLOSED, kl_internal_http_conn_on_readable(&c, &router));
        ASSERT_EQ(1, transient_calls);
        ASSERT_EQ(body, transient_errors);
    }
}

/* A head is parsed only while one is being read. */
UTEST(connection, head_parse_only_in_reading) {
    KlAllocator a = kl_allocator_default();
    KlHttp1RequestParser *parser = kl_http1_parser_llhttp(&a);
    char buf[] = "GET / HTTP/1.1\r\nHost: x\r\n\r\n";
    ASSERT_TRUE(parser != NULL);
    for (int st = 0; st <= (int)KL_HTTP_CONN_CLOSED; st++) {
        KlHttpConn c; memset(&c, 0, sizeof c);
        const char *rest; size_t rest_len;
        c.state = (KlHttpConnState)st;
        c.parser = parser;
        c.stream.read_buf = buf; c.stream.read_cap = sizeof buf; c.stream.read_len = sizeof buf - 1;
        parser->reset(parser);
        KlHttp1ParseResult pr = kl_internal_http_conn_parse_headers(&c, &rest, &rest_len);
        EXPECT_EQ(st == (int)KL_HTTP_CONN_READING, pr != KL_HTTP1_PARSE_ERROR);
        EXPECT_EQ(st == (int)KL_HTTP_CONN_READING, c.req.path != NULL);
    }
    parser->destroy(parser);
}

UTEST(connection, pool_init_and_free) {
    KlAllocator a = kl_allocator_default();
    KlHttpConnPool pool;
    ASSERT_EQ(kl_internal_http_conn_pool_init(&pool, 8, &a), 0);
    ASSERT_EQ(pool.capacity, 8);
    kl_internal_http_conn_pool_free(&pool);
}

UTEST(connection, acquire_and_release) {
    KlAllocator a = kl_allocator_default();
    KlHttpConnPool pool;
    kl_internal_http_conn_pool_init(&pool, 4, &a);

    /* Create parsers for the pool */
    for (int i = 0; i < 4; i++) {
        pool.conns[i].parser = kl_http1_parser_llhttp(&a);
    }

    /* Acquire connections with fake fds */
    int fakefd = 100;
    KlHttpConn *c1 = kl_internal_http_conn_acquire(&pool, fakefd);
    ASSERT_TRUE(c1 != NULL);
    ASSERT_EQ(c1->stream.fd, fakefd);
    ASSERT_EQ(c1->state, KL_HTTP_CONN_READING);

    KlHttpConn *c2 = kl_internal_http_conn_acquire(&pool, fakefd + 1);
    ASSERT_TRUE(c2 != NULL);
    ASSERT_TRUE(c1 != c2);

    /* Release: set fd to -1 to avoid closing real fds */
    c1->stream.fd = -1;
    kl_internal_http_conn_release(&pool, c1);

    /* Should be able to acquire again */
    KlHttpConn *c3 = kl_internal_http_conn_acquire(&pool, fakefd + 2);
    ASSERT_TRUE(c3 != NULL);

    /* Clean up */
    c2->stream.fd = -1;
    c3->stream.fd = -1;
    kl_internal_http_conn_pool_free(&pool);
}

UTEST(connection, pool_exhaustion) {
    KlAllocator a = kl_allocator_default();
    KlHttpConnPool pool;
    kl_internal_http_conn_pool_init(&pool, 2, &a);

    for (int i = 0; i < 2; i++) {
        pool.conns[i].parser = kl_http1_parser_llhttp(&a);
    }

    KlHttpConn *c1 = kl_internal_http_conn_acquire(&pool, 100);
    KlHttpConn *c2 = kl_internal_http_conn_acquire(&pool, 101);
    ASSERT_TRUE(c1 != NULL);
    ASSERT_TRUE(c2 != NULL);

    /* Pool exhausted */
    KlHttpConn *c3 = kl_internal_http_conn_acquire(&pool, 102);
    ASSERT_TRUE(c3 == NULL);

    c1->stream.fd = -1;
    c2->stream.fd = -1;
    kl_internal_http_conn_pool_free(&pool);
}

UTEST(connection, active_count_tracking) {
    KlAllocator a = kl_allocator_default();
    KlHttpConnPool pool;
    kl_internal_http_conn_pool_init(&pool, 4, &a);
    ASSERT_EQ(pool.active_count, 0);

    for (int i = 0; i < 4; i++) {
        pool.conns[i].parser = kl_http1_parser_llhttp(&a);
    }

    KlHttpConn *c1 = kl_internal_http_conn_acquire(&pool, 100);
    ASSERT_EQ(pool.active_count, 1);

    KlHttpConn *c2 = kl_internal_http_conn_acquire(&pool, 101);
    ASSERT_EQ(pool.active_count, 2);

    KlHttpConn *c3 = kl_internal_http_conn_acquire(&pool, 102);
    ASSERT_EQ(pool.active_count, 3);

    /* Release one, count decrements, free_list non-NULL */
    c2->stream.fd = -1;
    kl_internal_http_conn_release(&pool, c2);
    ASSERT_EQ(pool.active_count, 2);
    ASSERT_TRUE(pool.free_list != NULL);

    /* Acquire again, count back to 3 */
    KlHttpConn *c4 = kl_internal_http_conn_acquire(&pool, 103);
    ASSERT_TRUE(c4 != NULL);
    ASSERT_EQ(pool.active_count, 3);

    c1->stream.fd = -1;
    c3->stream.fd = -1;
    c4->stream.fd = -1;
    kl_internal_http_conn_pool_free(&pool);
}

/* ═══════════════════════════════════════════════════════════════════
 * State machine tests
 * ═══════════════════════════════════════════════════════════════════ */

UTEST(connection, state_initial) {
    KlAllocator a = kl_allocator_default();
    KlHttpConnPool pool;
    kl_internal_http_conn_pool_init(&pool, 4, &a);
    for (int i = 0; i < 4; i++)
        pool.conns[i].parser = kl_http1_parser_llhttp(&a);

    KlHttpConn *c = kl_internal_http_conn_acquire(&pool, 100);
    ASSERT_TRUE(c != NULL);
    ASSERT_EQ(c->state, KL_HTTP_CONN_READING);

    c->stream.fd = -1;
    kl_internal_http_conn_pool_free(&pool);
}

UTEST(connection, release_resets_state) {
    KlAllocator a = kl_allocator_default();
    KlHttpConnPool pool;
    kl_internal_http_conn_pool_init(&pool, 4, &a);
    for (int i = 0; i < 4; i++)
        pool.conns[i].parser = kl_http1_parser_llhttp(&a);

    KlHttpConn *c = kl_internal_http_conn_acquire(&pool, 100);
    ASSERT_TRUE(c != NULL);

    /* Simulate some activity */
    c->state = KL_HTTP_CONN_PROCESSING;
    c->stream.read_len = 42;

    /* Release and re-acquire */
    c->stream.fd = -1;
    kl_internal_http_conn_release(&pool, c);

    KlHttpConn *c2 = kl_internal_http_conn_acquire(&pool, 101);
    ASSERT_TRUE(c2 != NULL);
    ASSERT_EQ(c2->state, KL_HTTP_CONN_READING);
    ASSERT_EQ(c2->stream.read_len, (size_t)0);

    c2->stream.fd = -1;
    kl_internal_http_conn_pool_free(&pool);
}

UTEST(connection, acquire_after_release) {
    KlAllocator a = kl_allocator_default();
    KlHttpConnPool pool;
    kl_internal_http_conn_pool_init(&pool, 2, &a);
    for (int i = 0; i < 2; i++)
        pool.conns[i].parser = kl_http1_parser_llhttp(&a);

    KlHttpConn *c1 = kl_internal_http_conn_acquire(&pool, 100);
    KlHttpConn *c2 = kl_internal_http_conn_acquire(&pool, 101);
    ASSERT_TRUE(c1 != NULL);
    ASSERT_TRUE(c2 != NULL);

    /* Pool full */
    ASSERT_TRUE(kl_internal_http_conn_acquire(&pool, 102) == NULL);

    /* Release c1 */
    c1->stream.fd = -1;
    kl_internal_http_conn_release(&pool, c1);
    ASSERT_EQ(pool.active_count, 1);

    /* Acquire again; should succeed */
    KlHttpConn *c3 = kl_internal_http_conn_acquire(&pool, 103);
    ASSERT_TRUE(c3 != NULL);
    ASSERT_EQ(c3->stream.fd, 103);
    ASSERT_EQ(pool.active_count, 2);

    c2->stream.fd = -1;
    c3->stream.fd = -1;
    kl_internal_http_conn_pool_free(&pool);
}

UTEST(connection, monotonic_ms) {
    uint64_t t1 = kl_monotonic_ms();
    uint64_t t2 = kl_monotonic_ms();
    /* Monotonic: t2 >= t1 */
    ASSERT_TRUE(t2 >= t1);
    /* Should be reasonably close (within 1 second) */
    ASSERT_TRUE(t2 - t1 < 1000);
}

UTEST(connection, pool_capacity_zero) {
    KlAllocator a = kl_allocator_default();
    KlHttpConnPool pool;
    /* Capacity 0, should handle gracefully (return error or empty pool) */
    int rc = kl_internal_http_conn_pool_init(&pool, 0, &a);
    if (rc == 0) {
        /* If it succeeds with 0 capacity, acquire should return NULL */
        KlHttpConn *c = kl_internal_http_conn_acquire(&pool, 100);
        ASSERT_TRUE(c == NULL);
        kl_internal_http_conn_pool_free(&pool);
    } else {
        /* Init returning -1 for 0 capacity is also acceptable */
        ASSERT_EQ(rc, -1);
    }
}

/* ═══════════════════════════════════════════════════════════════════
 * Growable read buffer tests
 * ═══════════════════════════════════════════════════════════════════ */

UTEST(connection, read_buf_allocated) {
    KlAllocator a = kl_allocator_default();
    KlHttpConnPool pool;
    ASSERT_EQ(kl_internal_http_conn_pool_init(&pool, 4, &a), 0);

    for (int i = 0; i < 4; i++) {
        ASSERT_TRUE(pool.conns[i].stream.read_buf != NULL);
        ASSERT_EQ(pool.conns[i].stream.read_cap, (size_t)KL_HTTP_CONN_READ_BUF_SIZE);
    }

    kl_internal_http_conn_pool_free(&pool);
}

UTEST(connection, read_buf_survives_acquire_release) {
    KlAllocator a = kl_allocator_default();
    KlHttpConnPool pool;
    kl_internal_http_conn_pool_init(&pool, 2, &a);
    for (int i = 0; i < 2; i++)
        pool.conns[i].parser = kl_http1_parser_llhttp(&a);

    KlHttpConn *c = kl_internal_http_conn_acquire(&pool, 100);
    ASSERT_TRUE(c != NULL);
    ASSERT_TRUE(c->stream.read_buf != NULL);
    ASSERT_EQ(c->stream.read_cap, (size_t)KL_HTTP_CONN_READ_BUF_SIZE);

    char *buf_ptr = c->stream.read_buf;
    c->stream.fd = -1;
    kl_internal_http_conn_release(&pool, c);

    /* Re-acquire; buffer should still be valid */
    KlHttpConn *c2 = kl_internal_http_conn_acquire(&pool, 101);
    ASSERT_TRUE(c2 != NULL);
    ASSERT_TRUE(c2->stream.read_buf != NULL);
    ASSERT_EQ(c2->stream.read_cap, (size_t)KL_HTTP_CONN_READ_BUF_SIZE);
    /* Same slot, same buffer pointer */
    ASSERT_EQ(c2->stream.read_buf, buf_ptr);

    c2->stream.fd = -1;
    kl_internal_http_conn_pool_free(&pool);
}

UTEST(connection, max_header_size_default) {
    /* max_header_size defaults to KL_HTTP_CONN_READ_BUF_SIZE when 0 */
    KlAllocator a = kl_allocator_default();
    KlHttpConnPool pool;
    kl_internal_http_conn_pool_init(&pool, 2, &a);

    /* Before server init sets it, max_header_size is 0 */
    ASSERT_EQ(pool.conns[0].max_header_size, (size_t)0);

    /* Simulate what http_server.c does */
    for (int i = 0; i < 2; i++)
        pool.conns[i].max_header_size = KL_HTTP_CONN_READ_BUF_SIZE;

    ASSERT_EQ(pool.conns[0].max_header_size, (size_t)KL_HTTP_CONN_READ_BUF_SIZE);
    ASSERT_EQ(pool.conns[1].max_header_size, (size_t)KL_HTTP_CONN_READ_BUF_SIZE);

    kl_internal_http_conn_pool_free(&pool);
}

/* F2-B accessor: kl_http_conn_response[_const] return the connection's response, NULL on NULL. */
UTEST(connection, response_accessor) {
    KlAllocator a = kl_allocator_default();
    KlHttpConnPool pool;
    ASSERT_EQ(kl_internal_http_conn_pool_init(&pool, 2, &a), 0);
    for (int i = 0; i < 2; i++)
        pool.conns[i].parser = kl_http1_parser_llhttp(&a);

    KlHttpConn *c = kl_internal_http_conn_acquire(&pool, 100);
    ASSERT_TRUE(c != NULL);
    ASSERT_EQ((void *)kl_http_conn_response(c), (void *)&c->res);
    ASSERT_EQ((const void *)kl_http_conn_response_const(c), (const void *)&c->res);
    ASSERT_TRUE(kl_http_conn_response(NULL) == NULL);
    ASSERT_TRUE(kl_http_conn_response_const(NULL) == NULL);

    /* peer-address accessor: returns the connection's stored peer address and reads it back. */
    uint8_t ip[4] = { 203, 0, 113, 7 };
    kl_sockaddr_from_ipv4(&c->stream.peer_addr, ip, 4321);
    const KlSockAddr *pa = kl_http_conn_peer_addr(c);
    ASSERT_EQ((const void *)pa, (const void *)&c->stream.peer_addr);
    ASSERT_EQ((int)kl_sockaddr_family(pa), (int)KL_AF_INET);
    ASSERT_EQ(4321, (int)kl_sockaddr_port(pa));

    c->stream.fd = -1;
    kl_internal_http_conn_pool_free(&pool);
}

/* ── A posted send stays where it is until it completes ─────────────────────────────────────────
 * A completion backend may read a posted send in place until it completes (completion.h permits it;
 * the lwIP raw integration does). The output queue compacted and reallocated its buffer while such a
 * send was in flight, so the backend then sent moved or freed memory. Growing the queue must leave
 * the posted bytes exactly where they were. The allocator never really frees: it poisons a block
 * when it is released (or moved by realloc), so a posted region that was moved or freed shows. */
#ifndef KEEL_NO_COMPLETION
kl_ssize_t kl_internal_comp_queue_write(KlHttpConn *c, const void *buf, size_t len);

#define PQ_MAX_BLOCKS 16
static struct { void *p; size_t n; } pq_blocks[PQ_MAX_BLOCKS];
static int pq_nblocks;

static void *pq_malloc(void *ctx, size_t n) {
    (void)ctx;
    if (pq_nblocks == PQ_MAX_BLOCKS) return NULL;
    void *p = malloc(n);
    if (p) { pq_blocks[pq_nblocks].p = p; pq_blocks[pq_nblocks].n = n; pq_nblocks++; }
    return p;
}
static void pq_free(void *ctx, void *p, size_t n) {
    (void)ctx;
    if (p) memset(p, 0xDD, n);                             /* released: poisoned, kept until the end */
}
static void *pq_realloc(void *ctx, void *p, size_t old_n, size_t n) {
    void *q = pq_malloc(ctx, n);                           /* always moves, like a realloc may */
    if (!q) return NULL;
    if (p) { memcpy(q, p, old_n < n ? old_n : n); pq_free(ctx, p, old_n); }
    return q;
}

UTEST(conn, a_posted_send_is_not_moved_while_the_queue_grows) {
    KlAllocator pa = { pq_malloc, pq_realloc, pq_free, NULL };
    pq_nblocks = 0;
    KlHttpConn conn;
    memset(&conn, 0, sizeof conn);
    conn.stream.fd = KL_INVALID_SOCKET;
    conn.stream.alloc = &pa;
    conn.comp_driven = 1;
    conn.state = KL_HTTP_CONN_PROCESSING;
    const size_t posted = 16 * 1024;
    unsigned char *region = kl_malloc(&pa, posted);
    ASSERT_TRUE(region != NULL);
    memset(region, 'A', posted);
    conn.comp_tlsq = region;                               /* one send posted from the whole buffer */
    conn.comp_tlsq_cap = conn.comp_tlsq_len = posted;
    conn.comp_tlsq_head = 0;
    conn.comp_tlsq_inflight = 1;
    conn.comp_tlsq_inflight_len = posted;

    static unsigned char more[64 * 1024];
    memset(more, 'B', sizeof more);
    kl_ssize_t n = kl_internal_comp_queue_write(&conn, more, sizeof more);   /* must grow the queue */

    size_t intact = 0;                                     /* the posted bytes, where they were */
    while (intact < posted && region[intact] == 'A') intact++;
    int tail_ok = conn.comp_tlsq != NULL && conn.comp_tlsq_len >= sizeof more &&
                  memcmp(conn.comp_tlsq + conn.comp_tlsq_len - sizeof more, more, sizeof more) == 0;

    for (int i = 0; i < pq_nblocks; i++) free(pq_blocks[i].p);
    pq_nblocks = 0;
    ASSERT_EQ(n, (kl_ssize_t)sizeof more);
    ASSERT_TRUE(tail_ok);
    ASSERT_EQ(intact, posted);                             /* was: moved, the old block released */
}
#endif /* !KEEL_NO_COMPLETION */

/* A bounded memory BIO can fill halfway through the server flight. The peer needs the rest
 * before it will write again. Complete each send separately, with no second input event.
 * The last accepted byte of input still belongs to the engine across these retries. */
#ifndef KEEL_NO_COMPLETION
#include <keel/http_server.h>
#include "completion_http.h"
#include "completion_internal.h"
#include "http_internal.h"
#include "http_response_internal.h"
#include "http_proto_hooks.h"

typedef enum {
    FLIGHT_WRITES, FLIGHT_READ, FLIGHT_EMPTY, FLIGHT_ERROR
} FlightMode;

typedef struct {
    KlTls base;
    FlightMode mode;
    int steps, inputs, reads;
    size_t pending;
    char sent[8];
    size_t n;
} Flight;

static int flight_feed(KlTls *t, const void *buf, size_t n) {
    Flight *f = (Flight *)t;
    f->inputs++;
    return n == 1 && *(const char *)buf == 'C' ? 0 : -1;
}

static KlTlsResult flight_step(KlTls *t, KlSocketHandle fd) {
    Flight *f = (Flight *)t;
    (void)fd;
    if (f->pending) return KL_TLS_ERROR;
    f->steps++;
    if (f->mode == FLIGHT_EMPTY) return KL_TLS_WANT_WRITE;
    if (f->steps == 3)
        return f->inputs == (f->mode == FLIGHT_READ ? 2 : 1) ? KL_TLS_OK : KL_TLS_ERROR;
    if (f->inputs != 1) return KL_TLS_ERROR;
    if (f->steps == 2 && f->mode == FLIGHT_READ) return KL_TLS_WANT_READ;
    if (f->steps == 2 && f->mode == FLIGHT_ERROR) return KL_TLS_ERROR;
    f->pending = 4;
    return KL_TLS_WANT_WRITE;
}

static kl_ssize_t flight_drain(KlTls *t, void *p, size_t cap) {
    Flight *f = (Flight *)t;
    size_t n = f->pending < cap ? f->pending : cap;
    memset(p, f->steps == 1 ? 'A' : 'B', n);
    f->pending -= n;
    return (kl_ssize_t)n;
}

static kl_ssize_t flight_read(KlTls *t, KlSocketHandle fd, void *p, size_t n) {
    (void)fd;
    if (++((Flight *)t)->reads == 1) {
        if (n < 5) return -1;
        memcpy(p, "GET /", 5);
        return 5;
    }
    return 0;
}

static int flight_recv(KlStream *st, void *p, size_t n) {
    (void)st; (void)p; (void)n;
    return 0;
}

static int flight_send(KlStream *st, const KlIoVec *v, int count, size_t n) {
    KlHttpConn *c = (KlHttpConn *)((char *)st - offsetof(KlHttpConn, stream));
    Flight *f = (Flight *)c->tls;
    if (count != 1 || n > sizeof f->sent - f->n || v->len != n) return -1;
    memcpy(f->sent + f->n, v->base, n);
    f->n += n;
    return 0;
}

static void run_flight(int *utest_result, FlightMode mode) {
    static const KlCompletionOps ops = { .post_send = flight_send, .post_recv = flight_recv,
                                         .send_max = 3 };
    static const KlEventOps evops = { .completion = &ops };
    KlHttpServer s = {0};
    s.ev.loop.ops = &evops;
    s.accept_setup_done = 1;
    ASSERT_EQ(0, kl_internal_http_comp_accept_setup(&s));

    Flight f = { .mode = mode };
    f.base.feed_input = flight_feed;
    f.base.drain_output = flight_drain;
    f.base.handshake = flight_step;
    f.base.read = flight_read;
    KlAllocator a = kl_allocator_default();
    char cipher = 'C', buf[32];
    KlHttpConn c = {0};
    s.pool.conns = &c;
    s.pool.capacity = s.pool.active_count = 1;
    c.stream.ctx = &s.ev;
    c.stream.fd = KL_INVALID_SOCKET;
    c.stream.alloc = &a;
    c.stream.read_buf = buf;
    c.stream.read_cap = sizeof buf;
    c.max_header_size = sizeof buf;
    c.parser = kl_http1_parser_llhttp(&a);
    ASSERT_TRUE(c.parser != NULL);
    c.comp_cipher = &cipher;
    c.comp_cipher_cap = 1;
    c.comp_driven = 1;
    c.tls = &f.base;
    c.state = KL_HTTP_CONN_TLS_HANDSHAKE;
    ASSERT_EQ(0, kl_internal_comp_post_recv(&c));
    KlCompletionEvent ev = { .target = &c.stream, .kind = KL_COMP_READ, .ok = 1, .bytes = 1 };
    s.ev.comp_conn_dispatch(&s.ev, &ev);
    ev.kind = KL_COMP_WRITE;
    int sends = 0, early_recv = 0;
    while (c.comp_tlsq_inflight && sends < 4) {
        if (c.comp_recv_posted) early_recv++;
        int steps = f.steps;
        /* A backend completes its whole post (completion.h). A 3-byte cap
         * splits each 4-byte flight into a 3-byte post and a 1-byte tail. */
        ASSERT_EQ((size_t)(sends % 2 ? 1 : 3), c.comp_tlsq_inflight_len);
        ev.bytes = c.comp_tlsq_inflight_len;
        s.ev.comp_conn_dispatch(&s.ev, &ev);
        sends++;
        ASSERT_TRUE(f.steps - steps <= 1);
        if (sends % 2) ASSERT_EQ(steps, f.steps);
    }

    if (mode == FLIGHT_EMPTY || mode == FLIGHT_ERROR) {
        ASSERT_EQ(mode == FLIGHT_EMPTY ? 1 : 2, f.steps);
        ASSERT_EQ(mode == FLIGHT_EMPTY ? 0 : 2, sends);
        ASSERT_EQ(0, f.reads);
        ASSERT_EQ(KL_HTTP_CONN_CLOSED, c.state);
        ASSERT_EQ(0, c.comp_ops);
        ASSERT_EQ(0, s.pool.active_count);
        ASSERT_TRUE(s.pool.free_list == &c);
    } else {
        if (mode == FLIGHT_READ) {
            ASSERT_EQ(2, f.steps);
            ASSERT_EQ(KL_EVENT_READ, c.tls_want);
            ASSERT_EQ(0, f.reads);
            ASSERT_TRUE(c.comp_recv_posted && c.comp_ops == 1);
            ev.kind = KL_COMP_READ;
            ev.bytes = 1;
            s.ev.comp_conn_dispatch(&s.ev, &ev);
        }
        ASSERT_EQ(3, f.steps);
        ASSERT_EQ(mode == FLIGHT_READ ? 2 : 4, sends);
        ASSERT_EQ((size_t)(mode == FLIGHT_READ ? 4 : 8), f.n);
        ASSERT_EQ(0, memcmp(f.sent, "AAAABBBB", f.n));
        ASSERT_EQ(mode == FLIGHT_READ ? 2 : 1, f.inputs);
        ASSERT_EQ(2, f.reads);
        ASSERT_EQ((size_t)5, c.hdr_parsed);
        ASSERT_EQ((size_t)5, c.stream.read_len);
        ASSERT_EQ(0, memcmp(buf, "GET /", 5));
        ASSERT_EQ(KL_HTTP_CONN_READING, c.state);
        ASSERT_EQ(1, c.comp_recv_posted);
        ASSERT_EQ(1, c.comp_ops);
        /* Retire the last receive with EOF. No other completion owns the slot. */
        ev.kind = KL_COMP_READ;
        ev.bytes = 0;
        s.ev.comp_conn_dispatch(&s.ev, &ev);
        ASSERT_EQ(0, c.comp_ops);
        ASSERT_EQ(0, s.pool.active_count);
        ASSERT_TRUE(s.pool.free_list == &c);
    }
    ASSERT_EQ(0, early_recv);
    ASSERT_TRUE(c.comp_tlsq == NULL);
    c.parser->destroy(c.parser);
}

UTEST(connection, completion_retries_a_handshake_after_output_without_new_input) {
    run_flight(utest_result, FLIGHT_WRITES);
}
UTEST(connection, completion_rearms_read_after_a_handshake_flight) {
    run_flight(utest_result, FLIGHT_READ);
}
UTEST(connection, completion_closes_a_handshake_with_no_write_to_wait_for) {
    run_flight(utest_result, FLIGHT_EMPTY);
}
UTEST(connection, completion_closes_on_handshake_error_after_a_flight) {
    run_flight(utest_result, FLIGHT_ERROR);
}
static kl_ssize_t control_read(KlTls *t, KlSocketHandle fd, void *p, size_t n) {
    (void)fd; (void)p; (void)n;
    Flight *f = (Flight *)t;
    f->reads++;
    f->pending = f->steps ? (size_t)f->steps : 1;   /* control output, no plaintext */
    return 0;
}

UTEST(connection, completion_flushes_control_output_from_zero_reads) {
    for (int phase = 0; phase < 4; phase++) for (int success = 0; success < 2; success++) {
        static const KlCompletionOps ops = { .post_send = flight_send, .post_recv = flight_recv,
                                             .send_max = 2 };
        static const KlEventOps evops = { .completion = &ops };
        KlHttpServer s = {0};
        s.ev.loop.ops = &evops;
        s.accept_setup_done = 1;
        ASSERT_EQ(0, kl_internal_http_comp_accept_setup(&s));
        KlAllocator a = kl_allocator_default();
        Flight f = { .steps = success ? 4 : 0 };
        f.base.feed_input = flight_feed;
        f.base.drain_output = flight_drain;
        f.base.read = control_read;
        char cipher = 'C', buf[32] = "GET /";
        KlHttpConn c = {0};
        c.stream.ctx = &s.ev;
        c.stream.fd = KL_INVALID_SOCKET;
        c.stream.alloc = &a;
        c.stream.read_buf = buf;
        c.stream.read_cap = sizeof buf;
        c.comp_cipher = &cipher;
        c.comp_cipher_cap = 1;
        c.comp_driven = 1;
        c.tls = &f.base;
        c.state = phase == 0 ? KL_HTTP_CONN_READING :
                  phase == 1 ? KL_HTTP_CONN_READING_BODY :
                  phase == 2 ? KL_HTTP_CONN_SENDING : KL_HTTP_CONN_DRAINING;
        c.req.content_length = phase ? 8 : 0;
        c.reject_discard = phase == 2;
        c.drain_deadline_ms = UINT64_MAX;
        c.stream.read_len = c.hdr_parsed = 5;
        c.res.status = 207;
        KlHttpConnState state = c.state;
        s.pool.conns = &c;
        s.pool.capacity = s.pool.active_count = 1;
        ASSERT_EQ(0, kl_internal_comp_post_recv(&c));
        KlCompletionEvent ev = { .kind = KL_COMP_READ, .target = &c.stream,
                                 .ok = 1, .bytes = 1 };
        s.ev.comp_conn_dispatch(&s.ev, &ev);
        size_t saved_len = c.stream.read_len;
        if (phase < 2) ASSERT_EQ((size_t)5, saved_len);
        int flushed = f.pending == 0 && c.comp_tlsq_inflight && f.n == (size_t)(success ? 2 : 1);
        if (success && flushed) {
            if (phase == 2) {
                /* A final response lies behind both control sends. The control
                 * completions must not finish it before this tail completes. */
                ASSERT_EQ((kl_ssize_t)2, kl_internal_comp_queue_write(&c, "ZZ", 2));
                c.comp_tlsq_resp_pending = 1;
                c.comp_tlsq_resp_mark = c.comp_tlsq_appended;
            }
            for (int part = 0; part < 2; part++) {
                ASSERT_EQ((size_t)2, c.comp_tlsq_inflight_len);
                ev.kind = KL_COMP_WRITE;
                ev.bytes = 2;
                s.ev.comp_conn_dispatch(&s.ev, &ev);
                ASSERT_EQ(state, c.state);
                ASSERT_EQ(207, c.res.status);
                ASSERT_EQ(saved_len, c.stream.read_len);
                ASSERT_EQ((size_t)5, c.hdr_parsed);
                ASSERT_EQ(0, memcmp(buf, "GET /", 5));
                ASSERT_EQ(1, c.comp_recv_posted);
                ASSERT_EQ(1, s.pool.active_count);
                ASSERT_EQ(phase == 2, c.comp_tlsq_resp_pending);
                ASSERT_EQ((uint64_t)(2 * (part + 1)), c.comp_tlsq_sent);
            }
            ASSERT_EQ((size_t)(phase == 2 ? 6 : 4), f.n);
            ASSERT_EQ(0, memcmp(f.sent, phase == 2 ? "BBBBZZ" : "BBBB", f.n));
            ASSERT_EQ(phase == 2, c.comp_tlsq_inflight);
            ASSERT_EQ(phase == 2 ? 2 : 1, c.comp_ops);
        }
        int ops_count = c.comp_ops;
        ASSERT_EQ(1, f.reads);
        ASSERT_EQ(1, c.comp_recv_posted);
        /* Retire all accepted operations even when the regression fails. */
        ev.kind = KL_COMP_READ;
        ev.ok = 0;
        ev.bytes = 0;
        s.ev.comp_conn_dispatch(&s.ev, &ev);
        if (ops_count == 2) {
            ev.kind = KL_COMP_WRITE;
            s.ev.comp_conn_dispatch(&s.ev, &ev);
        }
        ASSERT_EQ(0, c.comp_ops);
        ASSERT_EQ(0, s.pool.active_count);
        ASSERT_TRUE(flushed);
    }
}
typedef struct {
    KlTls base;
    size_t pending, application, posted, completed, generated, piece;
    size_t post_len;
    const unsigned char *post_ptr;
    int feeds, reads, recvs, sends, busy, bad, drains, shutdowns, resets, closes, destroys;
} ControlCapacity;
static KlTlsResult capacity_shutdown_count(KlTls *t, KlSocketHandle fd) {
    ControlCapacity *f = (ControlCapacity *)t;
    if (fd != (KlSocketHandle)42) { f->bad = 1; return KL_TLS_ERROR; }
    f->shutdowns++;
    return KL_TLS_OK;
}
static void capacity_reset_count(KlTls *t) { ((ControlCapacity *)t)->resets++; }
static void capacity_destroy_count(KlTls *t) { ((ControlCapacity *)t)->destroys++; }
static int capacity_close_count(void *ctx, KlSocketHandle fd) {
    ControlCapacity *f = ctx;
    if (fd != (KlSocketHandle)42) f->bad = 1;
    f->closes++;
    return 0;
}
static int capacity_feed(KlTls *t, const void *buf, size_t n) {
    ControlCapacity *f = (ControlCapacity *)t;
    if (n != 1 || *(const char *)buf != 'C') return -1;
    f->feeds++;
    return 0;
}
static kl_ssize_t capacity_read(KlTls *t, KlSocketHandle fd, void *p, size_t n) {
    (void)fd; (void)p; (void)n;
    ControlCapacity *f = (ControlCapacity *)t;
    f->reads++;
    if (f->generated < (size_t)f->feeds) {
        f->pending = 16384;
        f->generated++;
    }
    return 0;
}
static kl_ssize_t capacity_drain(KlTls *t, void *p, size_t cap) {
    ControlCapacity *f = (ControlCapacity *)t;
    f->drains++;
    size_t n = f->pending < cap ? f->pending : cap;
    if (f->piece && n > f->piece) n = f->piece;
    memset(p, 'K', n);
    f->pending -= n;
    return (kl_ssize_t)n;
}
static int capacity_recv(KlStream *st, void *p, size_t n) {
    (void)p; (void)n;
    KlHttpConn *c = (KlHttpConn *)((char *)st - offsetof(KlHttpConn, stream));
    ControlCapacity *f = (ControlCapacity *)c->tls;
    f->recvs++;
    if (c->comp_recv_posted) { f->bad = 1; return -1; }
    return 0;
}
static int capacity_send(KlStream *st, const KlIoVec *v, int count, size_t n) {
    KlHttpConn *c = (KlHttpConn *)((char *)st - offsetof(KlHttpConn, stream));
    ControlCapacity *f = (ControlCapacity *)c->tls;
    if (count != 1 || v->len != n || f->busy) { f->bad = 1; return -1; }
    const unsigned char *p = v->base;
    for (size_t i = 0; i < n; i++)
        if (p[i] != (f->posted + i < f->application ? 'A' : 'K')) { f->bad = 1; return -1; }
    f->post_ptr = p;
    f->post_len = n;
    f->posted += n;
    f->sends++;
    f->busy = 1;
    return 0;
}
static void capacity_abandon(KlHttpServer *s, KlHttpConn *c) {
    int read = c->comp_recv_posted, write = c->comp_tlsq_inflight;
    kl_internal_comp_close(s, c);
    KlCompletionEvent ev = { .target = &c->stream, .kind = KL_COMP_READ };
    if (read) s->ev.comp_conn_dispatch(&s->ev, &ev);
    ev.kind = KL_COMP_WRITE;
    if (write) s->ev.comp_conn_dispatch(&s->ev, &ev);
}
static void run_control_capacity(int *utest_result, int phase, int application) {
    int timeout_at_cap = phase >= 12;
    int tiny = phase >= 8 && phase < 12;
    int cancel_at_cap = phase >= 4 && phase < 8;
    phase %= 4;
    const size_t limit = 1u << 20;
    static const KlCompletionOps ops = { .post_send = capacity_send, .post_recv = capacity_recv,
                                         .send_max = 32768 };
    static const KlEventOps evops = { .completion = &ops };
    KlHttpServer s = {0};
    s.ev.loop.ops = &evops;
    s.accept_setup_done = 1;
    ASSERT_EQ(0, kl_internal_http_comp_accept_setup(&s));
    KlAllocator a = kl_allocator_default();
    ControlCapacity f = { .piece = tiny ? 7 : 0 };
    const KlSocketOps csops = { .close = capacity_close_count };
    const KlSocketProvider csp = { .ops = &csops, .context = &f };
    if (timeout_at_cap) s.ev.sockets = &csp;
    f.base.feed_input = capacity_feed;
    f.base.drain_output = capacity_drain;
    f.base.read = capacity_read;
    f.base.shutdown = capacity_shutdown_count;
    f.base.reset = capacity_reset_count;
    char cipher = 'C', buf[32] = "GET /";
    KlHttpConn c = {0};
    c.stream.ctx = &s.ev;
    c.stream.fd = timeout_at_cap ? (KlSocketHandle)42 : KL_INVALID_SOCKET;
    c.stream.alloc = &a;
    c.stream.read_buf = buf;
    c.stream.read_cap = sizeof buf;
    c.stream.read_len = c.hdr_parsed = 5;
    c.comp_cipher = &cipher;
    c.comp_cipher_cap = 1;
    c.comp_driven = 1;
    c.tls = &f.base;
    c.state = phase == 0 ? KL_HTTP_CONN_READING : phase == 1 ? KL_HTTP_CONN_READING_BODY :
              phase == 2 ? KL_HTTP_CONN_SENDING : KL_HTTP_CONN_DRAINING;
    KlHttpConnState state = c.state;
    c.req.content_length = phase ? 8 : 0;
    c.reject_discard = phase == 2;
    c.drain_deadline_ms = UINT64_MAX;
    c.res.status = 207;
    s.pool.conns = &c;
    s.pool.capacity = s.pool.active_count = 1;
    if (application) {
        f.application = application == 1 ? limit + 65536 : 1024;
        char *payload = kl_malloc(&a, f.application);
        ASSERT_TRUE(payload != NULL);
        memset(payload, 'A', f.application);
        ASSERT_EQ((kl_ssize_t)f.application, kl_internal_comp_queue_write(&c, payload, f.application));
        kl_free(&a, payload, f.application);
        c.comp_tlsq_resp_pending = 1;
        c.comp_tlsq_resp_mark = c.comp_tlsq_appended;
    }
    ASSERT_EQ(0, kl_internal_comp_post_recv(&c));
    KlCompletionEvent ev = { .kind = KL_COMP_READ, .target = &c.stream, .ok = 1, .bytes = 1 };
    int pauses = 0, cap_seen = 0;
    int target = application == 1 || tiny ? 1 : application == 2 ? 64 : 80;
    for (int step = 0; step < 4096; step++) {
        int before_drains = f.drains;
        if (c.comp_recv_posted && f.feeds < target) {
            ev.kind = KL_COMP_READ;
            ev.bytes = 1;
            s.ev.comp_conn_dispatch(&s.ev, &ev);
        } else if (c.comp_tlsq_inflight) {
            size_t n = f.post_len;
            for (size_t j = 0; j < n; j++)
                ASSERT_EQ(f.completed + j < f.application ? 'A' : 'K', f.post_ptr[j]);
            f.busy = 0;
            f.completed += n;
            ev.kind = KL_COMP_WRITE;
            ev.bytes = n;
            s.ev.comp_conn_dispatch(&s.ev, &ev);
        } else break;
        ASSERT_EQ(state, c.state);
        ASSERT_EQ(207, c.res.status);
        ASSERT_EQ(0, f.bad);
        ASSERT_TRUE(c.comp_ops <= 2);
        ASSERT_TRUE(f.pending <= (size_t)16384);
        uint64_t queued = c.comp_tlsq_appended - c.comp_tlsq_sent;
        /* At most one resumed drain and one zero-read drain per callback. */
        int bounded = application || queued <= limit;
        int bounded_calls = f.drains - before_drains <= 2 * (256 * 1024 / 16384);
        if (!bounded || !bounded_calls) {
            capacity_abandon(&s, &c);
            ASSERT_TRUE(bounded);
            ASSERT_TRUE(bounded_calls);
            return;
        }
        if (queued >= limit) cap_seen = 1;
        if (c.comp_tls_control_pending) {
            pauses++;
            size_t pending = f.pending;
            ASSERT_EQ((kl_ssize_t)0, conn_write(&c, "x", 1));
            ASSERT_EQ(1, kl_internal_http_conn_out_would_block(&c, 1));
            c.res.stream_inflight = 1;
            c.comp_stream_flushing = 1;
            ASSERT_EQ(1, kl_internal_http_comp_stream_tls_full(&c.res));
            c.comp_stream_flushing = c.res.stream_inflight = 0;
            ASSERT_EQ(0, kl_internal_comp_tls_flush(&c));
            ASSERT_EQ(pending, f.pending);
            ASSERT_TRUE(c.comp_tls_control_pending);
            ASSERT_EQ(0, c.comp_recv_posted);
            ASSERT_TRUE(c.comp_tlsq_inflight);
            if (cancel_at_cap || timeout_at_cap) break;
        }
        if (application) {
            ASSERT_EQ(1, c.comp_tlsq_resp_pending);
            if (application == 1 && f.completed == 0) {
                size_t pending = f.pending;
                uint64_t appended = c.comp_tlsq_appended;
                if (pending != 16384 || appended != f.application) {
                    capacity_abandon(&s, &c);
                    ASSERT_EQ((size_t)16384, pending);
                    ASSERT_EQ((uint64_t)f.application, appended);
                    return;
                }
            }
            if (f.completed >= (application == 1 ? (size_t)98304 : f.application)) break;
        } else if (f.feeds == target && !c.comp_tlsq_inflight) break;
    }
    ASSERT_GT(pauses, 0);
    ASSERT_EQ(!tiny, cap_seen);
    ASSERT_EQ(cancel_at_cap || timeout_at_cap ? 64 : target, f.feeds);
    ASSERT_EQ(0, f.bad);
    if (timeout_at_cap) {
        ASSERT_TRUE(c.comp_tls_control_pending);
        int reads = f.reads, recvs = f.recvs, sends = f.sends;
        c.last_active_ms = c.hdr_start_ms = 10;
        s.config.read_timeout_ms = 10;
        s.config.header_timeout_ms = 10;
        if (phase == 3) c.drain_deadline_ms = 20;
        kl_internal_http_server_sweep_conn_timeouts(&s, 30, 1);
        ev.kind = KL_COMP_WRITE;
        ev.bytes = f.post_len;
        f.busy = 0;
        s.ev.comp_conn_dispatch(&s.ev, &ev);
        /* Clean up a defective implementation too, before reporting its late drive. */
        if (s.pool.active_count) capacity_abandon(&s, &c);
        ASSERT_EQ(reads, f.reads);
        ASSERT_EQ(recvs, f.recvs);
        ASSERT_EQ(sends, f.sends);
        ASSERT_EQ(0, c.comp_ops);
        ASSERT_EQ(0, s.pool.active_count);
        ASSERT_EQ(0, c.comp_tls_control_pending);
        ASSERT_EQ(1, f.resets);
        ASSERT_EQ(1, f.closes);
        ASSERT_EQ(0, f.shutdowns); /* terminal provider ownership is abandoned without TLS IO */
        return;
    }
    if (cancel_at_cap) {
        ASSERT_TRUE(c.comp_tls_control_pending);
        int reads = f.reads, recvs = f.recvs, sends = f.sends;
        kl_internal_comp_close(&s, &c);
        ASSERT_TRUE(c.comp_closing);
        ASSERT_EQ(1, c.comp_ops);
        ev.kind = KL_COMP_WRITE;
        ev.bytes = f.post_len; /* a successful packet already crossed cancellation */
        s.ev.comp_conn_dispatch(&s.ev, &ev);
        ASSERT_EQ(reads, f.reads);
        ASSERT_EQ(recvs, f.recvs);
        ASSERT_EQ(sends, f.sends);
        ASSERT_EQ(0, c.comp_ops);
        ASSERT_EQ(0, s.pool.active_count);
        ASSERT_EQ(0, c.comp_tls_control_pending);
        ASSERT_EQ((size_t)0, c.comp_tls_control_input);
        ASSERT_TRUE(c.comp_tlsq == NULL && c.comp_tlsq_old == NULL);
        return;
    }
    if (application == 2) {
        ASSERT_EQ(f.application, f.completed);
        ASSERT_EQ((uint64_t)f.application, c.comp_tlsq_resp_mark);
        ASSERT_EQ(1, c.comp_tlsq_resp_pending);
        ASSERT_TRUE(c.comp_tls_control_pending);
        ASSERT_EQ(0, c.comp_recv_posted);
        ASSERT_EQ((uint64_t)limit, c.comp_tlsq_appended - c.comp_tlsq_sent);
        capacity_abandon(&s, &c);
        ASSERT_EQ(0, c.comp_ops);
        ASSERT_EQ(0, s.pool.active_count);
        return;
    }
    if (!application) {
        ASSERT_EQ((size_t)target * 16384, f.completed);
        ASSERT_EQ(f.completed, f.posted);
        ASSERT_EQ(1, c.comp_recv_posted);
        ASSERT_EQ(1, c.comp_ops);
        ASSERT_EQ((uint64_t)0, c.comp_tlsq_appended - c.comp_tlsq_sent);
    } else {
        ASSERT_EQ(0, c.comp_tls_control_pending);
        ASSERT_EQ(1, c.comp_recv_posted);
        ASSERT_EQ((size_t)0, f.pending);
    }
    ASSERT_EQ((size_t)5, c.hdr_parsed);
    ASSERT_EQ(0, memcmp(buf, "GET /", 5));
    /* Release while a receive and possibly a send are live. */
    int count = c.comp_ops;
    ev.ok = 0; ev.bytes = 0;
    ev.kind = c.comp_recv_posted ? KL_COMP_READ : KL_COMP_WRITE;
    s.ev.comp_conn_dispatch(&s.ev, &ev);
    if (count == 2) { ev.kind = KL_COMP_WRITE; s.ev.comp_conn_dispatch(&s.ev, &ev); }
    ASSERT_EQ(0, c.comp_ops);
    ASSERT_EQ(0, s.pool.active_count);
    ASSERT_TRUE(c.comp_tlsq == NULL && c.comp_tlsq_old == NULL);
}
static KlHttpConnState control_h2_sent(KlHttpConn *c) { return c->state; }
typedef struct { ControlCapacity core; size_t flight; } ProtocolControl;
static kl_ssize_t protocol_control_read(KlTls *t, KlSocketHandle fd, void *p, size_t n) {
    (void)fd; (void)p; (void)n;
    ProtocolControl *f = (ProtocolControl *)t;
    f->core.reads++;
    if (!f->core.generated) { f->core.pending = f->flight; f->core.generated = 1; }
    return 0;
}
UTEST(connection, completion_upgraded_zero_read_control_is_bounded_and_resumed) {
    for (int h2 = 0; h2 < 2; h2++) for (int tiny = 0; tiny < 6; tiny++)
    for (int cancel = 0; cancel < 2; cancel++) {
        static const KlCompletionOps ops = { .post_send = capacity_send, .post_recv = capacity_recv,
                                             .send_max = 32768 };
        static const KlEventOps evops = { .completion = &ops };
        static const KlWsCompHooks ws = { .drive = kl_internal_comp_ws_drive };
        static const KlHttp2CompHooks http2 = { .drive = kl_internal_comp_http2_drive,
                                               .sent = control_h2_sent };
        /* Use real completion protocol drives. The h2 sent hook isolates TLS transport
         * continuation without an optional HTTP/2 session implementation. */
        kl_internal_ws_comp_hooks_set(&ws); kl_internal_http2_comp_hooks_set(&http2);
        KlHttpServer s = {0}; s.ev.loop.ops = &evops; s.accept_setup_done = 1;
        ASSERT_EQ(0, kl_internal_http_comp_accept_setup(&s));
        KlAllocator a = kl_allocator_default();
        ProtocolControl f = { .core = { .piece = tiny == 1 ? 7 : 0 },
                              .flight = tiny >= 2 ? (size_t)tiny - 1 : tiny == 1 ? 4096 : 2u * 1024 * 1024 };
        f.core.base.feed_input = capacity_feed; f.core.base.read = protocol_control_read;
        f.core.base.drain_output = capacity_drain;
        KlHttpConn c = {0}; char cipher = 'C', buf[32];
        c.tls = &f.core.base; c.comp_driven = 1;
        c.state = h2 ? KL_HTTP_CONN_HTTP2 : KL_HTTP_CONN_WEBSOCKET;
        c.stream.alloc = &a; c.stream.ctx = &s.ev; c.stream.fd = KL_INVALID_SOCKET;
        c.stream.read_buf = buf; c.stream.read_cap = sizeof buf;
        c.comp_cipher = &cipher; c.comp_cipher_cap = 1;
        s.pool.conns = &c; s.pool.capacity = s.pool.active_count = 1;
        ASSERT_EQ(0, kl_internal_comp_post_recv(&c));
        KlCompletionEvent ev = { .kind = KL_COMP_READ, .target = &c.stream, .ok = 1, .bytes = 1 };
        s.ev.comp_conn_dispatch(&s.ev, &ev);
        int bounded = c.comp_tlsq_appended - c.comp_tlsq_sent <= 1024u * 1024;
        int parked = c.comp_tlsq_inflight &&
                     (tiny >= 2 ? !c.comp_tls_control_pending && c.comp_recv_posted == h2 :
                      c.comp_tls_control_pending && !c.comp_recv_posted);
        if (!bounded || !parked) {
            fprintf(stderr, "protocol=%s flight=%zu queued=%llu provider=%zu send=%d recv=%d control=%d\n",
                    h2 ? "h2" : "ws", f.flight,
                    (unsigned long long)(c.comp_tlsq_appended - c.comp_tlsq_sent),
                    f.core.pending, c.comp_tlsq_inflight, c.comp_recv_posted, c.comp_tls_control_pending);
            capacity_abandon(&s, &c);
            kl_internal_ws_comp_hooks_set(NULL); kl_internal_http2_comp_hooks_set(NULL);
            ASSERT_TRUE(bounded); ASSERT_TRUE(parked); return;
        }
        if (cancel) {
            int reads = f.core.reads, drains = f.core.drains, sends = f.core.sends;
            kl_internal_comp_close(&s, &c);
            int recv = c.comp_recv_posted;
            ev.kind = KL_COMP_WRITE; ev.bytes = f.core.post_len;
            s.ev.comp_conn_dispatch(&s.ev, &ev);
            if (recv) {ev.kind = KL_COMP_READ; ev.ok = 0; ev.bytes = 0;
                s.ev.comp_conn_dispatch(&s.ev, &ev);}
            ASSERT_EQ(reads, f.core.reads); ASSERT_EQ(drains, f.core.drains);
            ASSERT_EQ(sends, f.core.sends); ASSERT_EQ(0, c.comp_ops);
            ASSERT_EQ(0, s.pool.active_count);
        } else {
            int turns = 0;
            while (c.comp_tlsq_inflight && turns++ < 4096) {
                size_t n = f.core.post_len;
                for (size_t j = 0; j < n; j++) ASSERT_EQ('K', f.core.post_ptr[j]);
                f.core.busy = 0; f.core.completed += n;
                int drains = f.core.drains;
                ev.kind = KL_COMP_WRITE; ev.bytes = n;
                s.ev.comp_conn_dispatch(&s.ev, &ev);
                ASSERT_TRUE(c.comp_tlsq_appended - c.comp_tlsq_sent <= 1024u * 1024);
                ASSERT_TRUE(f.core.drains - drains <= 32);
                ASSERT_TRUE(c.comp_ops <= 2); ASSERT_EQ(0, f.core.bad);
                if (c.comp_tls_control_pending) ASSERT_EQ(0, c.comp_recv_posted);
            }
            ASSERT_EQ(f.flight, f.core.completed); ASSERT_EQ(f.flight, f.core.posted);
            ASSERT_EQ((size_t)0, f.core.pending); ASSERT_EQ(1, c.comp_recv_posted);
            ASSERT_EQ(1, f.core.feeds); ASSERT_EQ(0, c.comp_tls_control_pending);
            ASSERT_EQ(h2 ? KL_HTTP_CONN_HTTP2 : KL_HTTP_CONN_WEBSOCKET, c.state);
            capacity_abandon(&s, &c); ASSERT_EQ(0, s.pool.active_count); ASSERT_EQ(0, c.comp_ops);
        }
        kl_internal_ws_comp_hooks_set(NULL); kl_internal_http2_comp_hooks_set(NULL);
    }
}
UTEST(connection, completion_control_output_pauses_at_queue_capacity) {
    for (int phase = 0; phase < 4; phase++) run_control_capacity(utest_result, phase, 0);
}
UTEST(connection, completion_control_output_yields_for_tiny_provider_fragments) {
    for (int phase = 8; phase < 12; phase++) run_control_capacity(utest_result, phase, 0);
}
UTEST(connection, completion_control_output_cancellation_retires_a_blocked_flight) {
    for (int phase = 4; phase < 8; phase++) run_control_capacity(utest_result, phase, 0);
}
UTEST(connection, completion_control_timeout_retires_a_crossed_success) {
    for (int phase = 12; phase < 16; phase++) run_control_capacity(utest_result, phase, 0);
}
UTEST(connection, completion_control_terminal_release_skips_shutdown) {
    KlAllocator a = kl_allocator_default();
    ControlCapacity f = {0};
    f.base.shutdown = capacity_shutdown_count;
    f.base.reset = capacity_reset_count;
    const KlSocketOps ops = { .close = capacity_close_count };
    const KlSocketProvider sp = { .ops = &ops, .context = &f };
    KlEventCtx ev = { .sockets = &sp };
    KlHttpConn c = {0};
    c.stream.ctx = &ev;
    c.stream.alloc = &a;
    c.stream.fd = (KlSocketHandle)42;
    c.tls = &f.base;
    c.comp_driven = 1;
    c.comp_tls_control_pending = 1;
    /* The final operation has retired. The logical control pause still owns TLS
     * until terminal reset; a close_notify must not replace its required retry. */
    KlHttpConnPool pool = { .conns = &c, .capacity = 1, .active_count = 1, .alloc = &a };
    kl_internal_http_conn_release(&pool, &c);
    ASSERT_EQ(0, f.shutdowns);
    ASSERT_EQ(1, f.resets);
    ASSERT_EQ(1, f.closes);
    ASSERT_EQ(0, f.bad);
    ASSERT_EQ(0, c.comp_ops);
    ASSERT_EQ(0, c.comp_tls_control_pending);
    ASSERT_FALSE(kl_handle_valid(c.stream.fd));
    ASSERT_EQ(0, pool.active_count);
    ASSERT_TRUE(pool.free_list == &c);
}
UTEST(connection, completion_control_pool_free_skips_shutdown) {
    KlAllocator a = kl_allocator_default();
    ControlCapacity f = {0};
    f.base.shutdown = capacity_shutdown_count;
    f.base.destroy = capacity_destroy_count;
    const KlSocketOps ops = { .close = capacity_close_count };
    const KlSocketProvider sp = { .ops = &ops, .context = &f };
    KlEventCtx ev = { .sockets = &sp };
    KlHttpConn *c = kl_malloc(&a, sizeof(*c));
    ASSERT_TRUE(c != NULL);
    memset(c, 0, sizeof(*c));
    c->stream.ctx = &ev;
    c->stream.alloc = &a;
    c->stream.fd = (KlSocketHandle)42;
    c->tls = &f.base;
    c->comp_driven = 1;
    c->comp_tls_control_pending = 1;
    KlHttpConnPool pool = { .conns = c, .capacity = 1, .active_count = 1, .alloc = &a };
    kl_internal_http_conn_pool_free(&pool);
    kl_internal_http_conn_pool_free(&pool); /* idempotent after ownership has retired */
    ASSERT_EQ(0, f.shutdowns);
    ASSERT_EQ(0, f.resets);
    ASSERT_EQ(1, f.destroys);
    ASSERT_EQ(1, f.closes);
    ASSERT_EQ(0, f.bad);
    ASSERT_TRUE(pool.conns == NULL);
}
UTEST(connection, completion_control_output_defers_a_crossed_response_fence) {
    run_control_capacity(utest_result, 2, 2);
}
UTEST(connection, completion_control_output_preserves_a_large_queued_response) {
    run_control_capacity(utest_result, 2, 1);
}
#endif

UTEST_MAIN();
