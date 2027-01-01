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
#endif

UTEST_MAIN();
