#include "compress_miniz.h"
#include <string.h>

/* miniz public API: included via -I$(MINIZ_DIR) */
#include <miniz.h>

/* miniz defines 'compress' as a macro → conflicts with vtable field name */
#undef compress

/* ── Internal context struct ─────────────────────────────────────── */

typedef struct {
    int          level;  /* compression level 1-9 */
    KlAllocator *alloc;  /* allocator used to create this context */
} KlMinizCtx;

/* ── Internal session struct ─────────────────────────────────────── */

typedef struct {
    KlCompress       base;      /* vtable: must be first */
    int              level;
    KlAllocator     *alloc;
    tdefl_compressor comp;      /* ~300KB, embedded in this allocation */
    uint32_t         crc;       /* running CRC32 for gzip trailer */
    uint32_t         total_in;  /* total input bytes for ISIZE trailer */
    int              started;   /* gzip header emitted? */
    size_t           retained;  /* input fed without a flush since the last flush: its output
                                 * may still be owed (miniz_flush_bound counts it) */
} KlMinizSession;

/* ── Gzip constants ──────────────────────────────────────────────── */

/* 10-byte gzip header: ID1=0x1f, ID2=0x8b, CM=8 (deflate),
 * FLG=0, MTIME=0, XFL=0, OS=0xff (unknown) */
static const unsigned char gzip_header[10] = {
    0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff
};

/* Map compression level to tdefl flags */
static int level_to_flags(int level) {
    /* tdefl_create_comp_flags_from_zip_params maps level to internal flags.
     * We pass window_bits=-1 (raw deflate) and strategy=0 (default). */
    int flags = tdefl_create_comp_flags_from_zip_params(level, -15, 0);
    return flags;
}

/* Write a 32-bit value in little-endian */
static void write_le32(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char)(v & 0xff);
    p[1] = (unsigned char)((v >> 8) & 0xff);
    p[2] = (unsigned char)((v >> 16) & 0xff);
    p[3] = (unsigned char)((v >> 24) & 0xff);
}

/* ── Vtable: compress (one-shot) ─────────────────────────────────── */

static int miniz_compress(KlCompress *self, const char *in, size_t in_len,
                           char **out, size_t *out_len, KlAllocator *alloc) {
    KlMinizSession *s = (KlMinizSession *)self;

    /* Output: 10 (header) + compress_bound + 8 (trailer) */
    size_t bound = (size_t)mz_compressBound((mz_ulong)in_len);
    if (bound > SIZE_MAX / 2) return -1;
    size_t buf_size = 10 + bound + 8;
    char *buf = kl_malloc(alloc, buf_size);
    if (!buf) return -1;

    /* Write gzip header */
    memcpy(buf, gzip_header, 10);

    /* Init compressor and compress in one shot */
    int flags = level_to_flags(s->level);
    if (tdefl_init(&s->comp, NULL, NULL, flags) != TDEFL_STATUS_OKAY) {
        kl_free(alloc, buf, buf_size);
        return -1;
    }

    size_t in_bytes = in_len;
    size_t out_bytes = bound;
    tdefl_status status = tdefl_compress(&s->comp,
                                          in, &in_bytes,
                                          buf + 10, &out_bytes,
                                          TDEFL_FINISH);
    if (status != TDEFL_STATUS_DONE) {
        kl_free(alloc, buf, buf_size);
        return -1;
    }

    /* CRC32 and ISIZE trailer */
    uint32_t crc = (uint32_t)mz_crc32(MZ_CRC32_INIT,
                                        (const unsigned char *)in, in_len);
    size_t total = 10 + out_bytes + 8;
    write_le32((unsigned char *)buf + 10 + out_bytes, crc);
    write_le32((unsigned char *)buf + 10 + out_bytes + 4, (uint32_t)in_len);

    /* Trim to exactly total: the caller frees *out with *out_len (the server stores it as
     * body_owned_size), so the worst-case bound must not be what was allocated. If the trim
     * cannot be allocated, fail rather than hand back a block whose size the caller cannot know. */
    if (total < buf_size) {
        char *trimmed = kl_malloc(alloc, total);
        if (!trimmed) {
            kl_free(alloc, buf, buf_size);
            return -1;
        }
        memcpy(trimmed, buf, total);
        kl_free(alloc, buf, buf_size);
        buf = trimmed;
    }

    *out = buf;
    *out_len = total;
    return 0;
}

/* ── Vtable: feed (streaming) ────────────────────────────────────── */

static int miniz_feed(KlCompress *self, const char *data, size_t len,
                       int flush,
                       int (*emit)(void *ctx, const char *data, size_t len),
                       void *emit_ctx) {
    KlMinizSession *s = (KlMinizSession *)self;

    /* First call: emit gzip header and init compressor */
    if (!s->started) {
        if (emit(emit_ctx, (const char *)gzip_header, 10) < 0)
            return -1;
        int flags = level_to_flags(s->level);
        if (tdefl_init(&s->comp, NULL, NULL, flags) != TDEFL_STATUS_OKAY)
            return -1;
        s->crc = (uint32_t)MZ_CRC32_INIT;
        s->total_in = 0;
        s->started = 1;
    }

    /* Update CRC and total count */
    if (data && len > 0) {
        s->crc = (uint32_t)mz_crc32(s->crc,
                                      (const unsigned char *)data, len);
        s->total_in += (uint32_t)len;
    }

    /* Compress data */
    tdefl_flush flush_type = flush == KL_COMPRESS_FLUSH_SYNC ? TDEFL_SYNC_FLUSH
                           : flush ? TDEFL_FINISH : TDEFL_NO_FLUSH;
    const char *p = data;
    size_t remaining = len;

    do {
        unsigned char out_buf[4096];
        size_t in_bytes = remaining;
        size_t out_bytes = sizeof(out_buf);
        /* With output of an earlier block still to copy out, tdefl only copies: it neither
         * compresses nor flushes in that call. */
        int drain_only = s->comp.m_output_flush_remaining != 0;

        tdefl_status status = tdefl_compress(&s->comp,
                                              p, &in_bytes,
                                              out_buf, &out_bytes,
                                              flush_type);
        if (status < TDEFL_STATUS_OKAY) return -1;

        if (out_bytes > 0) {
            if (emit(emit_ctx, (const char *)out_buf, out_bytes) < 0)
                return -1;
        }

        if (p) p += in_bytes;
        remaining -= in_bytes;

        if (status == TDEFL_STATUS_DONE) break;
        /* A sync flush is complete after a call that compressed (not a copy-only one) with all the
         * input taken, nothing left in the lookahead, and its output copied out: tdefl flushes only
         * in such a call. A block closed part way (a full block of input or code buffer) leaves
         * output to copy and lookahead to compress, so that call's flush did not happen yet and the
         * loop must go on. Where the flush did overflow out_buf, or tdefl closed a block itself on
         * the last input byte and that block overflowed it, one more call after the copy adds only
         * an empty block and the sync marker (6 bytes on top of that block's own leftover bits:
         * covered by miniz_flush_bound). */
        if (flush_type == TDEFL_SYNC_FLUSH && !drain_only && remaining == 0 &&
            s->comp.m_lookahead_size == 0 && s->comp.m_output_flush_remaining == 0)
            break;
        /* Input left, or (finishing) the final block may still be inside tdefl: keep draining it
         * through out_buf until tdefl reports DONE. */
    } while (remaining > 0 || flush);

    if (flush_type == TDEFL_NO_FLUSH) {
        s->retained = len > SIZE_MAX - s->retained ? SIZE_MAX : s->retained + len;
    } else {
        s->retained = 0;
    }

    /* Emit trailer on the final flush only (a sync flush leaves the member open) */
    if (flush_type == TDEFL_FINISH) {
        unsigned char trailer[8];
        write_le32(trailer, s->crc);
        write_le32(trailer + 4, s->total_in);
        if (emit(emit_ctx, (const char *)trailer, 8) < 0)
            return -1;
    }

    return 0;
}

/* ── Vtable: flush_bound ─────────────────────────────────────────── */

/* The most deflate emits for n input bytes: B(n) = 128 + n + n/8 + 5 * (n/31744 + 1), in size_t
 * (mz_ulong is 32-bit on Windows). It is at least miniz's own mz_compressBound,
 * max(128 + n*110/100, 128 + n + 5*(n/31744 + 1)). SIZE_MAX when it does not fit.
 *
 * Why it bounds every flush (miniz 3.0.2, tdefl_flush_block and the block-closing tests in
 * tdefl_compress_normal / _fast). The input since the last flush is cut into blocks of
 * T bytes each:
 * - A block whose input is still in the 32 KiB window falls back to a stored block whenever the
 *   coded block is not smaller than T - 1: so at most T + 5 (3 header bits and the pad to a byte,
 *   which also absorbs up to 7 bits a previous block left, then LEN and NLEN) or less.
 *   For T >= 48 that fits in its own T/8 share of B; only the last block of a flush can be smaller,
 *   and the constant covers it.
 * - A block beyond the window is always coded. Blocks only get that large when tdefl does not
 *   close them at 31 KiB: the fast path closes only on a full code buffer (64 KiB of codes, so at
 *   least ~20 KB of input), and the normal path also closes at 31 KiB unless matches dominate. Its
 *   size is the dynamic header (at most 14 + 19*3 + 316*7 bits plus EOB: under 295 bytes) plus the
 *   data, and the data under the Huffman code built for the block costs no more than under any
 *   other code within the 15-bit limit, two of which bound it: the fixed code (9 bits per literal,
 *   at most 23 bits per 3-byte match: tdefl drops 3-byte matches 8 KiB away or more, so at most
 *   7.67 bits per matched byte), or a code giving 253 literals 8 bits and the rest at most 14 (just
 *   over 8.07 bits per literal byte, at most 10 per matched byte). With m matched bytes the fixed
 *   code leaves 1.33m bits of the 9T allowed, the other leaves 0.93T - 1.93m: one of them exceeds
 *   the header (2,360 bits) for any T above ~6 KB, and these blocks are past 20 KB. tdefl's
 *   fallback when a dynamic block overflows its buffer is the fixed code, inside 9T bits with no
 *   header.
 * - Output an earlier unflushed feed left owed (blocks still in tdefl, or closed, not copied out)
 *   belongs to blocks of that input, so B(retained + len) covers it with the same per-block sums.
 * miniz_flush_bound adds the sync flush's empty stored block (5), an empty fixed block and a
 * second sync marker when the flush overflowed the copy buffer (6, see miniz_feed), the gzip
 * header before the first feed (10), and for the finish its last block (at most 10 bits and a pad:
 * 5 allowed) and the trailer (8).
 * The one assumption is miniz's length limiting (tdefl_huffman_enforce_max_code_size): it only acts
 * on distributions so skewed that the block is tiny. Fuzzing (33,176 feeds, all levels, random,
 * low-entropy, run-heavy, match-heavy input, unflushed feeds mixed in) found no output nearer than
 * 133 bytes to the bound; a feed past it is caught (the bounded stream fails, nothing is sent). */
static size_t deflate_bound(size_t n) {
    if (n > SIZE_MAX / 4) return SIZE_MAX;
    return 128 + n + n / 8 + 5 * (n / 31744 + 1);
}

/* Header not yet sent (10), the deflate of this input plus whatever an earlier unflushed feed
 * retained, the sync flush's empty stored block (5) and possibly a second empty block with its sync
 * marker (6: see miniz_feed), and when final the last block's end (5) and the trailer (8). Reads the
 * session, never writes it. */
static size_t miniz_flush_bound(KlCompress *self, size_t len, int final) {
    const KlMinizSession *s = (const KlMinizSession *)self;
    if (s->retained > SIZE_MAX / 4 || len > SIZE_MAX / 4 - s->retained) return SIZE_MAX;
    size_t b = deflate_bound(s->retained + len);
    if (b == SIZE_MAX) return SIZE_MAX;
    b += 5 + 6;   /* the sync block, and an empty block + sync marker if the flush overflowed out_buf */
    if (!s->started) b += sizeof(gzip_header);
    if (final) b += 5 + 8;
    return b;
}

/* ── Vtable: encoding ────────────────────────────────────────────── */

static const char *miniz_encoding(KlCompress *self) {
    (void)self;
    return "gzip";
}

/* ── Vtable: reset ───────────────────────────────────────────────── */

static void miniz_reset(KlCompress *self) {
    KlMinizSession *s = (KlMinizSession *)self;
    s->crc = 0;
    s->total_in = 0;
    s->started = 0;
    s->retained = 0;
}

/* ── Vtable: destroy ─────────────────────────────────────────────── */

static void miniz_destroy(KlCompress *self) {
    KlMinizSession *s = (KlMinizSession *)self;
    KlAllocator *alloc = s->alloc;
    kl_free(alloc, s, sizeof(*s));
}

/* ── Public API ──────────────────────────────────────────────────── */

KlCompressCtx *kl_compress_miniz_ctx_create(int level, KlAllocator *alloc) {
    if (!alloc) return NULL;
    if (level < 1) level = 1;
    if (level > 9) level = 9;
    KlMinizCtx *ctx = kl_malloc(alloc, sizeof(*ctx));
    if (!ctx) return NULL;
    ctx->level = level;
    ctx->alloc = alloc;
    return (KlCompressCtx *)ctx;
}

void kl_compress_miniz_ctx_destroy(KlCompressCtx *ctx) {
    if (!ctx) return;
    KlMinizCtx *mctx = (KlMinizCtx *)ctx;
    kl_free(mctx->alloc, mctx, sizeof(*mctx));
}

/* cppcheck-suppress constParameterPointer ; signature must match KlCompressFactory typedef */
KlCompress *kl_compress_miniz_create(KlCompressCtx *ctx, KlAllocator *alloc) {
    if (!ctx || !alloc) return NULL;
    const KlMinizCtx *mctx = (const KlMinizCtx *)ctx;

    KlMinizSession *s = kl_malloc(alloc, sizeof(*s));
    if (!s) return NULL;
    memset(s, 0, sizeof(*s));

    s->base.compress = miniz_compress;
    s->base.feed = miniz_feed;
    s->base.encoding = miniz_encoding;
    s->base.reset = miniz_reset;
    s->base.destroy = miniz_destroy;
    s->base.flush_bound = miniz_flush_bound;
    s->level = mctx->level;
    s->alloc = alloc;

    return &s->base;
}

/* Every object type this file places in memory obtained from a KlAllocator. */
KL_STATIC_ASSERT_ALLOC_ALIGN(KlMinizCtx);
KL_STATIC_ASSERT_ALLOC_ALIGN(KlMinizSession);
