#include "decompress_miniz.h"
#include <stdlib.h>
#include <string.h>

/* miniz public API: included via -I$(MINIZ_DIR) */
#include <miniz.h>

/* Hard ceiling on decompressed output: anti-decompression-bomb bound.
 * The gzip trailer ISIZE is untrusted (and only 32 bits, so it wraps), so
 * it cannot be relied on to bound output.  Both the one-shot growth loop
 * and the streaming path enforce this cap independently.  Override at build
 * time with -DKL_DECOMP_MAX_OUTPUT=<bytes>. */
#ifndef KL_DECOMP_MAX_OUTPUT
#define KL_DECOMP_MAX_OUTPUT ((size_t)256 * 1024 * 1024)   /* 256 MB */
#endif

/* ── Internal session struct ─────────────────────────────────────── */

typedef struct {
    KlDecompress        base;       /* vtable; must be first */
    KlAllocator        *alloc;
    tinfl_decompressor   decomp;    /* ~11KB */
    /* The deflate dictionary for streaming (dfeed): a 32 KiB ring that persists across calls, with
     * the running write offset. Deflate matches reach 32 KiB back, so the output buffer of a wrapping
     * tinfl_decompress must be the whole dictionary and must not restart at each call. */
    unsigned char       dict[TINFL_LZ_DICT_SIZE];
    size_t              dict_ofs;
    uint32_t            crc;
    uint32_t            total_out;
    uint64_t            out_full;   /* non-wrapping cumulative output (bomb cap) */
    int                 started;    /* gzip header parsed? */
    int                 done;       /* decompression finished? */
    int                 verified;   /* trailer (CRC32 + ISIZE) checked and matched? */
    int                 trailing;   /* bytes arrived after the 8-byte trailer */
    int                 more_out;   /* tinfl holds output not yet produced (HAS_MORE_OUTPUT) */
    unsigned char       hdr_buf[10];
    size_t              hdr_len;
    /* Optional header fields (FEXTRA, FNAME, FCOMMENT, FHCRC) parsed across feeds: the field
     * being skipped and, for the counted ones (XLEN, the extra data, the CRC16), bytes left. */
    int                 hdr_field;
    size_t              hdr_need;
    size_t              hdr_xlen;
    /* Trailer accumulation for streaming */
    unsigned char       trail_buf[8];
    size_t              trail_len;
} KlMinizDecompSession;

/* ── Gzip header helpers ─────────────────────────────────────────── */

/* Read a 32-bit value in little-endian */
static uint32_t read_le32(const unsigned char *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* gzip FLG bits */
#define FHCRC    0x02
#define FEXTRA   0x04
#define FNAME    0x08
#define FCOMMENT 0x10

/**
 * Parse and skip gzip header. Returns offset past header, or 0 on error.
 * Expects at least 10 bytes. May need more if optional fields present.
 */
static size_t skip_gzip_header(const unsigned char *data, size_t len) {
    if (len < 10)
        return 0;

    /* Validate: ID1=0x1f, ID2=0x8b, CM=8 (deflate) */
    if (data[0] != 0x1f || data[1] != 0x8b || data[2] != 0x08)
        return 0;

    unsigned char flg = data[3];
    size_t off = 10;

    /* FEXTRA: 2-byte length + data */
    if (flg & FEXTRA) {
        if (off + 2 > len) return 0;
        size_t xlen = (size_t)data[off] | ((size_t)data[off + 1] << 8);
        off += 2 + xlen;
        if (off > len) return 0;
    }

    /* FNAME: null-terminated string */
    if (flg & FNAME) {
        while (off < len && data[off] != 0) off++;
        if (off >= len) return 0;
        off++;  /* skip null terminator */
    }

    /* FCOMMENT: null-terminated string */
    if (flg & FCOMMENT) {
        while (off < len && data[off] != 0) off++;
        if (off >= len) return 0;
        off++;
    }

    /* FHCRC: 2-byte CRC16 */
    if (flg & FHCRC) {
        off += 2;
        if (off > len) return 0;
    }

    return off;
}

/* ── Vtable: decompress (one-shot) ───────────────────────────────── */

static int miniz_decompress_fn(KlDecompress *self,
                                const char *in, size_t in_len,
                                char **out, size_t *out_len,
                                KlAllocator *alloc) {
    (void)self;

    if (in_len < 18)  /* 10 header + 8 trailer minimum */
        return -1;

    /* Parse gzip header */
    size_t hdr_end = skip_gzip_header((const unsigned char *)in, in_len);
    if (hdr_end == 0)
        return -1;

    /* Extract trailer (last 8 bytes) */
    if (in_len < hdr_end + 8)
        return -1;
    const unsigned char *trailer = (const unsigned char *)in + in_len - 8;
    uint32_t expected_crc = read_le32(trailer);
    uint32_t expected_isize = read_le32(trailer + 4);

    /* Reject up front if the (untrusted) declared output size already
     * exceeds the anti-bomb ceiling.  The growth loop below enforces the
     * same cap against the actual output, so a forged-small ISIZE cannot
     * bypass it. */
    if (expected_isize > KL_DECOMP_MAX_OUTPUT)
        return -1;

    /* Compressed data region */
    const unsigned char *comp_data = (const unsigned char *)in + hdr_end;
    size_t comp_len = in_len - hdr_end - 8;

    /* Allocate output buffer using ISIZE hint (mod 2^32).
     * Cap initial alloc to 16 MB; untrusted ISIZE could be huge.
     * Growth loop below handles larger outputs. */
    #define KL_DECOMP_INIT_MAX (16 * 1024 * 1024)
    size_t buf_size = expected_isize;
    if (buf_size == 0)
        buf_size = comp_len * 4;  /* guess */
    if (buf_size < 64)
        buf_size = 64;
    if (buf_size > KL_DECOMP_INIT_MAX)
        buf_size = KL_DECOMP_INIT_MAX;
    if (buf_size > SIZE_MAX / 2)
        return -1;

    char *buf = kl_malloc(alloc, buf_size);
    if (!buf)
        return -1;

    /* Decompress */
    tinfl_decompressor decomp;
    tinfl_init(&decomp);

    size_t in_pos = 0;
    size_t out_pos = 0;

    for (;;) {
        size_t in_bytes = comp_len - in_pos;
        size_t out_bytes = buf_size - out_pos;

        int flags = TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF;
        if (in_pos + in_bytes < comp_len)
            flags |= TINFL_FLAG_HAS_MORE_INPUT;

        tinfl_status status = tinfl_decompress(&decomp,
                                                comp_data + in_pos, &in_bytes,
                                                (unsigned char *)buf, (unsigned char *)buf + out_pos, &out_bytes,
                                                flags);

        in_pos += in_bytes;
        out_pos += out_bytes;

        if (status == TINFL_STATUS_DONE)
            break;

        if (status == TINFL_STATUS_HAS_MORE_OUTPUT) {
            /* Need bigger buffer */
            if (buf_size >= KL_DECOMP_MAX_OUTPUT) {
                /* Already at the anti-bomb ceiling and still more output. */
                kl_free(alloc, buf, buf_size);
                return -1;
            }
            if (buf_size > SIZE_MAX / 2) {
                kl_free(alloc, buf, buf_size);
                return -1;
            }
            size_t new_size = buf_size * 2;
            if (new_size > KL_DECOMP_MAX_OUTPUT)
                new_size = KL_DECOMP_MAX_OUTPUT;
            char *new_buf = kl_malloc(alloc, new_size);
            if (!new_buf) {
                kl_free(alloc, buf, buf_size);
                return -1;
            }
            memcpy(new_buf, buf, out_pos);
            kl_free(alloc, buf, buf_size);
            buf = new_buf;
            buf_size = new_size;
            continue;
        }

        if (status < TINFL_STATUS_DONE) {
            kl_free(alloc, buf, buf_size);
            return -1;
        }

        /* NEEDS_MORE_INPUT with data remaining: continue */
        if (in_pos >= comp_len && status != TINFL_STATUS_DONE) {
            kl_free(alloc, buf, buf_size);
            return -1;
        }
    }

    /* Verify CRC32 */
    uint32_t actual_crc = (uint32_t)mz_crc32(MZ_CRC32_INIT,
                                               (const unsigned char *)buf,
                                               out_pos);
    if (actual_crc != expected_crc) {
        kl_free(alloc, buf, buf_size);
        return -1;
    }

    /* Verify ISIZE (lower 32 bits of original size) */
    if ((uint32_t)out_pos != expected_isize) {
        kl_free(alloc, buf, buf_size);
        return -1;
    }

    /* Trim to exactly out_pos: the caller frees *out with *out_len (KlDecompress contract), so an
     * untrimmed buffer would be freed with the wrong size. If the trim cannot be allocated, fail
     * rather than hand back a block whose size the caller cannot know. */
    if (out_pos == 0) {                          /* empty output: no block to hand back */
        kl_free(alloc, buf, buf_size);
        buf = NULL;
    } else if (out_pos < buf_size) {
        char *trimmed = kl_malloc(alloc, out_pos);
        if (!trimmed) {
            kl_free(alloc, buf, buf_size);
            return -1;
        }
        memcpy(trimmed, buf, out_pos);
        kl_free(alloc, buf, buf_size);
        buf = trimmed;
    }

    *out = buf;
    *out_len = out_pos;
    return 0;
}

/* ── Vtable: dfeed (streaming) ───────────────────────────────────── */

/* Streaming gzip header fields after the fixed 10 bytes, in their RFC 1952 order. */
enum { HF_XLEN, HF_EXTRA, HF_NAME, HF_COMMENT, HF_HCRC, HF_DONE };

/* Advance from field `f` to the next one the FLG byte says is present (HF_DONE when none). */
static void gz_hdr_next(KlMinizDecompSession *s, int f) {
    unsigned char flg = s->hdr_buf[3];
    for (;; f++) {
        if (f == HF_XLEN    && (flg & FEXTRA))   { s->hdr_need = 2; s->hdr_xlen = 0; break; }
        if (f == HF_NAME    && (flg & FNAME))    break;
        if (f == HF_COMMENT && (flg & FCOMMENT)) break;
        if (f == HF_HCRC    && (flg & FHCRC))    { s->hdr_need = 2; break; }
        if (f >= HF_DONE) { f = HF_DONE; break; }
    }
    s->hdr_field = f;
}

/* Consume optional header bytes from (*p, *remaining), carrying the position across feeds. The
 * zero-terminated FNAME / FCOMMENT are skipped whatever their length, FEXTRA by its XLEN, the
 * header CRC16 as two bytes (not checked). Returns 1 once the header is complete, 0 if it needs
 * more input. */
static int gz_hdr_skip(KlMinizDecompSession *s, const unsigned char **p, size_t *remaining) {
    while (s->hdr_field != HF_DONE) {
        if (*remaining == 0)
            return 0;
        switch (s->hdr_field) {
        case HF_XLEN:                           /* 2-byte little-endian length */
            s->hdr_xlen |= (size_t)**p << (8 * (2 - s->hdr_need));
            (*p)++; (*remaining)--;
            if (--s->hdr_need == 0) {
                s->hdr_need = s->hdr_xlen;
                s->hdr_field = HF_EXTRA;
                if (s->hdr_need == 0) gz_hdr_next(s, HF_NAME);
            }
            break;
        case HF_EXTRA:
        case HF_HCRC: {                         /* counted bytes */
            size_t take = *remaining < s->hdr_need ? *remaining : s->hdr_need;
            *p += take; *remaining -= take;
            s->hdr_need -= take;
            if (s->hdr_need == 0)
                gz_hdr_next(s, s->hdr_field == HF_EXTRA ? HF_NAME : HF_DONE);
            break;
        }
        default: {                              /* HF_NAME / HF_COMMENT: up to and with the NUL */
            const unsigned char *nul = memchr(*p, 0, *remaining);
            size_t take = nul ? (size_t)(nul - *p) + 1 : *remaining;
            *p += take; *remaining -= take;
            if (nul)
                gz_hdr_next(s, s->hdr_field + 1);
            break;
        }
        }
    }
    return 1;
}

/* The streaming decoder behind dfeed and dfeed_stoppable. With `stoppable`, an emit returning 1
 * stops it right after that emit (return 1, *consumed = input taken); every piece of state it needs
 * to continue (tinfl, the dictionary ring and its offset, more_out) lives in the session, and output
 * it has not produced yet stays inside tinfl. Without it, emit's positive returns are ignored, as
 * dfeed always did. Every other return leaves *consumed = len (0) or is an error (-1). */
static int miniz_feed(KlMinizDecompSession *s, const char *data, size_t len, int flush,
                      size_t *consumed,
                      int (*emit)(void *ctx, const char *data, size_t len),
                      void *emit_ctx, int stoppable) {
    /* A drain call (resuming a stopped feed, or the final flush) passes data == NULL with len 0.
     * Start from an empty, non-null buffer so every `p + n` below, and the input pointer handed to
     * tinfl, is arithmetic on a real object (pointer arithmetic on NULL is undefined, even + 0). */
    const unsigned char *p = data ? (const unsigned char *)data : (const unsigned char *)"";
    size_t remaining = len;
    *consumed = len;

    if (s->done) {
        /* The deflate stream already finished; only the 8-byte trailer (CRC32 + ISIZE)
         * remains. Accumulate any trailer bytes from this call (a trailer split across
         * feeds is still captured), verify once the full 8 bytes are present -- independent
         * of `flush`, so a stream that completes without a trailing flush is still checked --
         * and on end-of-input (flush) require a verified trailer. */
        if (remaining > 0) {
            size_t need = s->trail_len < 8 ? 8 - s->trail_len : 0;
            size_t take = remaining < need ? remaining : need;
            if (take > 0) {
                memcpy(s->trail_buf + s->trail_len, p, take);
                s->trail_len += take;
            }
            if (remaining > take) s->trailing = 1;   /* past the trailer: garbage, or a 2nd member */
        }
        if (s->trail_len >= 8 && !s->verified) {
            uint32_t expected_crc   = read_le32(s->trail_buf);
            uint32_t expected_isize = read_le32(s->trail_buf + 4);
            if (s->crc != expected_crc || s->total_out != expected_isize)
                return -1;
            s->verified = 1;
        }
        /* End of input: a missing or short trailer is a truncated stream, and bytes after it are
         * not part of this body (a second gzip member is not read): either way, fail closed. */
        if (flush && (!s->verified || s->trailing))
            return -1;
        return 0;
    }

    /* Parse gzip header on first call */
    if (!s->started) {
        /* Accumulate the fixed 10 header bytes */
        size_t had = s->hdr_len;
        while (s->hdr_len < 10 && remaining > 0) {
            s->hdr_buf[s->hdr_len++] = *p++;
            remaining--;
        }
        /* Need more data. At end of input a header cut short is truncated, but a stream that got no
         * byte at all is an empty body (a HEAD, a 204/304, Content-Length: 0): that ends cleanly. */
        if (s->hdr_len < 10)
            return (flush && s->hdr_len > 0) ? -1 : 0;

        if (had < 10) {
            /* Validate header */
            if (s->hdr_buf[0] != 0x1f || s->hdr_buf[1] != 0x8b ||
                s->hdr_buf[2] != 0x08)
                return -1;
            gz_hdr_next(s, HF_XLEN);            /* the first optional field present, if any */
        }

        /* Skip the optional fields, which may arrive split over any number of feeds (FNAME is
         * gzip's default). At end of input a header still inside them is truncated. */
        if (!gz_hdr_skip(s, &p, &remaining))
            return flush ? -1 : 0;

        tinfl_init(&s->decomp);
        s->dict_ofs = 0;
        s->crc = (uint32_t)MZ_CRC32_INIT;
        s->total_out = 0;
        s->out_full = 0;
        s->verified = 0;
        s->trailing = 0;
        s->more_out = 0;
        s->started = 1;
    }

    /* Decompress data into the dictionary ring at the running offset (as miniz's own
     * tinfl_decompress_mem_to_callback does): the bytes just produced are emitted from there. */
    /* Also continue with no input left while tinfl still holds output (HAS_MORE_OUTPUT: the ring
     * segment up to the wrap point was full), or that output would be stranded inside it. */
    /* more_out persists, so a call with no input still drains output a stopped call left in tinfl. */
    int stop = 0;
    while (!s->done && (remaining > 0 || s->more_out)) {
        size_t in_bytes = remaining;
        size_t out_bytes = TINFL_LZ_DICT_SIZE - s->dict_ofs;
        unsigned char *out_buf = s->dict + s->dict_ofs;

        int flags = TINFL_FLAG_HAS_MORE_INPUT;

        tinfl_status status = tinfl_decompress(&s->decomp, p, &in_bytes,
                                               s->dict, out_buf, &out_bytes, flags);
        s->dict_ofs = (s->dict_ofs + out_bytes) & (TINFL_LZ_DICT_SIZE - 1);
        s->more_out = status == TINFL_STATUS_HAS_MORE_OUTPUT;

        p += in_bytes;
        remaining -= in_bytes;

        if (out_bytes > 0) {
            /* Enforce the anti-bomb ceiling before emitting.  s->total_out
             * is only 32 bits and wraps at 4 GB, so it cannot bound output;
             * s->out_full is a non-wrapping cumulative counter. */
            s->out_full += out_bytes;
            if (s->out_full > KL_DECOMP_MAX_OUTPUT)
                return -1;
            s->crc = (uint32_t)mz_crc32(s->crc, out_buf, out_bytes);
            s->total_out += (uint32_t)out_bytes;
            int er = emit(emit_ctx, (const char *)out_buf, out_bytes);
            if (er < 0)
                return -1;
            if (stoppable && er > 0)
                stop = 1;
        }

        if (status == TINFL_STATUS_DONE) {
            s->done = 1;
            s->more_out = 0;
            /* Remaining bytes should be the 8-byte trailer */
            if (remaining <= 8) {
                if (remaining > 0)
                    memcpy(s->trail_buf + s->trail_len, p, remaining);
                s->trail_len += remaining;
                remaining = 0;
            }
            break;
        }

        if (status < TINFL_STATUS_DONE)
            return -1;
        if (stop) {   /* the consumer took that output and asked to stop: continue here next call */
            *consumed = len - remaining;
            return 1;
        }
    }

    /* Accumulate trailer bytes from remaining data (trailer may span feeds). */
    if (s->done && remaining > 0) {
        size_t need = s->trail_len < 8 ? 8 - s->trail_len : 0;
        size_t take = remaining < need ? remaining : need;
        if (take > 0) {
            memcpy(s->trail_buf + s->trail_len, p, take);
            s->trail_len += take;
        }
        if (remaining > take) s->trailing = 1;   /* past the trailer */
    }

    /* Verify the trailer (CRC32 + ISIZE) as soon as the full 8 bytes are present, whether
     * or not this is the final (flush) call, so a stream that completes without a trailing
     * flush is still integrity-checked. */
    if (s->done && s->trail_len >= 8 && !s->verified) {
        uint32_t expected_crc   = read_le32(s->trail_buf);
        uint32_t expected_isize = read_le32(s->trail_buf + 4);
        if (s->crc != expected_crc || s->total_out != expected_isize)
            return -1;
        s->verified = 1;
    }

    /* End-of-input: a stream that did not complete with a full, matching trailer is
     * truncated or corrupt -- fail closed rather than accept unverified output. */
    if (flush && (!s->verified || s->trailing))
        return -1;

    /* A stop on the output that ended the deflate stream lands here (nothing more is emitted after
     * it): report the stop; the next call has nothing left to do and returns 0. */
    return stop;
}

static int miniz_dfeed_fn(KlDecompress *self, const char *data, size_t len, int flush,
                          int (*emit)(void *ctx, const char *data, size_t len),
                          void *emit_ctx) {
    size_t consumed;
    return miniz_feed((KlMinizDecompSession *)self, data, len, flush, &consumed, emit, emit_ctx,
                      0) < 0 ? -1 : 0;
}

static int miniz_dfeed_stoppable_fn(KlDecompress *self, const char *data, size_t len, int flush,
                                    size_t *consumed,
                                    int (*emit)(void *ctx, const char *data, size_t len),
                                    void *emit_ctx) {
    return miniz_feed((KlMinizDecompSession *)self, data, len, flush, consumed, emit, emit_ctx, 1);
}

/* ── Vtable: encoding ────────────────────────────────────────────── */

static const char *miniz_decomp_encoding(KlDecompress *self) {
    (void)self;
    return "gzip";
}

/* ── Vtable: reset ───────────────────────────────────────────────── */

static void miniz_decomp_reset(KlDecompress *self) {
    KlMinizDecompSession *s = (KlMinizDecompSession *)self;
    s->crc = 0;
    s->total_out = 0;
    s->out_full = 0;
    s->started = 0;
    s->done = 0;
    s->verified = 0;
    s->hdr_len = 0;
    s->hdr_field = HF_DONE;
    s->hdr_need = 0;
    s->hdr_xlen = 0;
    s->trail_len = 0;
    s->more_out = 0;
}

/* ── Vtable: destroy ─────────────────────────────────────────────── */

static void miniz_decomp_destroy(KlDecompress *self) {
    KlMinizDecompSession *s = (KlMinizDecompSession *)self;
    KlAllocator *alloc = s->alloc;
    kl_free(alloc, s, sizeof(*s));
}

/* ── Public API ──────────────────────────────────────────────────── */

KlDecompress *kl_decompress_miniz_create(KlCompressCtx *ctx,
                                          KlAllocator *alloc) {
    if (!ctx || !alloc) return NULL;
    (void)ctx;  /* context holds compression level, not used for decompression */

    KlMinizDecompSession *s = kl_malloc(alloc, sizeof(*s));
    if (!s) return NULL;
    memset(s, 0, sizeof(*s));

    s->base.decompress = miniz_decompress_fn;
    s->base.dfeed = miniz_dfeed_fn;
    s->base.encoding = miniz_decomp_encoding;
    s->base.reset = miniz_decomp_reset;
    s->base.destroy = miniz_decomp_destroy;
    s->base.dfeed_stoppable = miniz_dfeed_stoppable_fn;
    s->alloc = alloc;

    return &s->base;
}

/* Every object type this file places in memory obtained from a KlAllocator. */
KL_STATIC_ASSERT_ALLOC_ALIGN(KlMinizDecompSession);
