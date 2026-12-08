#include "utest.h"
#include <keel/keel.h>
#include <string.h>
#include <stdint.h>

/*
 * Buffer-reader tests only.
 *
 * Multipart streaming tests live in tests/protocols/http/test_http_multipart_stream.c.
 */

UTEST(buf, create_destroy) {
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = {0};
    KlHttpBodyReader *br = kl_http_body_reader_buffer(&a, &req, NULL);
    ASSERT_TRUE(br != NULL);
    br->destroy(br);
}

UTEST(buf, single_chunk) {
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = {0};
    KlHttpBodyReader *br = kl_http_body_reader_buffer(&a, &req, NULL);
    ASSERT_TRUE(br != NULL);

    ASSERT_EQ(br->on_data(br, "hello", 5), 0);
    br->on_complete(br);

    KlHttpBufReader *b = (KlHttpBufReader *)br;
    ASSERT_EQ(b->len, (size_t)5);
    ASSERT_TRUE(memcmp(b->data, "hello", 5) == 0);

    br->destroy(br);
}

UTEST(buf, multi_chunk) {
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = {0};
    KlHttpBodyReader *br = kl_http_body_reader_buffer(&a, &req, NULL);

    ASSERT_EQ(br->on_data(br, "abc", 3), 0);
    ASSERT_EQ(br->on_data(br, "def", 3), 0);
    ASSERT_EQ(br->on_data(br, "ghi", 3), 0);
    br->on_complete(br);

    KlHttpBufReader *b = (KlHttpBufReader *)br;
    ASSERT_EQ(b->len, (size_t)9);
    ASSERT_TRUE(memcmp(b->data, "abcdefghi", 9) == 0);

    br->destroy(br);
}

UTEST(buf, growth) {
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = {0};
    KlHttpBodyReader *br = kl_http_body_reader_buffer(&a, &req, NULL);

    /* Feed > 1024 bytes (initial cap) to trigger realloc */
    char chunk[256];
    memset(chunk, 'A', sizeof(chunk));
    for (int i = 0; i < 8; i++)
        ASSERT_EQ(br->on_data(br, chunk, sizeof(chunk)), 0);
    br->on_complete(br);

    KlHttpBufReader *b = (KlHttpBufReader *)br;
    ASSERT_EQ(b->len, (size_t)(256 * 8));
    ASSERT_TRUE(b->cap >= b->len);

    br->destroy(br);
}

UTEST(buf, max_size_reject) {
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = {0};
    KlHttpBodyReader *br = kl_http_body_reader_buffer(&a, &req, (void *)(size_t)100);

    char data[60];
    memset(data, 'X', sizeof(data));
    ASSERT_EQ(br->on_data(br, data, 60), 0);
    /* This should exceed the 100-byte limit */
    ASSERT_EQ(br->on_data(br, data, 60), -1);

    br->destroy(br);
}

UTEST(buf, exact_max_size) {
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = {0};
    KlHttpBodyReader *br = kl_http_body_reader_buffer(&a, &req, (void *)(size_t)100);

    char data[100];
    memset(data, 'Y', sizeof(data));
    ASSERT_EQ(br->on_data(br, data, 100), 0);
    br->on_complete(br);

    KlHttpBufReader *b = (KlHttpBufReader *)br;
    ASSERT_EQ(b->len, (size_t)100);

    br->destroy(br);
}

UTEST(buf, empty_body) {
    KlAllocator a = kl_allocator_default();
    KlHttpRequest req = {0};
    KlHttpBodyReader *br = kl_http_body_reader_buffer(&a, &req, NULL);

    br->on_complete(br);

    KlHttpBufReader *b = (KlHttpBufReader *)br;
    ASSERT_EQ(b->len, (size_t)0);

    br->destroy(br);
}

/* An allocator that serves malloc/free from the default one and records every realloc
 * request, refusing it, so a test can see whether (and with what size) the reader tried
 * to grow without any allocation actually happening. */
typedef struct {
    KlAllocator inner;
    int         realloc_calls;
    size_t      last_new_size;
} RecAlloc;

static void *rec_malloc(void *ctx, size_t size) {
    RecAlloc *r = ctx;
    return r->inner.malloc(r->inner.ctx, size);
}
static void *rec_realloc(void *ctx, void *ptr, size_t old_size, size_t new_size) {
    RecAlloc *r = ctx;
    (void)ptr; (void)old_size;
    r->realloc_calls++;
    r->last_new_size = new_size;
    return NULL;
}
static void rec_free(void *ctx, void *ptr, size_t size) {
    RecAlloc *r = ctx;
    r->inner.free(r->inner.ctx, ptr, size);
}

/* Unlimited mode (max_size == 0) at the size_t boundary: a chunk whose length would wrap
 * br->len + len is refused with -1 before the reader computes a growth size, and the
 * largest chunk that does not wrap still reaches the allocator with the exact sum. The
 * length and capacity are placed near SIZE_MAX through the public struct; the allocator
 * refuses every realloc, so no byte is ever written. */
UTEST(buf, unlimited_len_add_wrap_rejected) {
    RecAlloc rec = { kl_allocator_default(), 0, 0 };
    KlAllocator a = { rec_malloc, rec_realloc, rec_free, &rec };
    KlHttpRequest req = {0};
    KlHttpBodyReader *br = kl_http_body_reader_buffer(&a, &req, NULL);
    ASSERT_TRUE(br != NULL);

    KlHttpBufReader *b = (KlHttpBufReader *)br;
    ASSERT_EQ(b->max_size, (size_t)0);
    const size_t real_len = b->len, real_cap = b->cap;
    b->len = SIZE_MAX - 10;
    b->cap = SIZE_MAX - 5;
    char data[16] = {0};

    /* 11 bytes: the sum would be SIZE_MAX + 1. Refused, no growth attempted. */
    ASSERT_EQ(br->on_data(br, data, 11), -1);
    EXPECT_EQ(rec.realloc_calls, 0);
    EXPECT_EQ(b->len, (size_t)(SIZE_MAX - 10));

    /* 10 bytes: the sum is exactly SIZE_MAX. Passes the guard and asks to grow to it; the
     * allocator refuses, so the reader still answers -1 and keeps its length. */
    ASSERT_EQ(br->on_data(br, data, 10), -1);
    EXPECT_EQ(rec.realloc_calls, 1);
    EXPECT_EQ(rec.last_new_size, (size_t)SIZE_MAX);
    EXPECT_EQ(b->len, (size_t)(SIZE_MAX - 10));

    b->len = real_len;
    b->cap = real_cap;
    br->destroy(br);
}

UTEST_MAIN();
