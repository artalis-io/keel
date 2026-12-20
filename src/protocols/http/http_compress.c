#include <keel/http_compress.h>
#include "http_response_internal.h"   /* kl_internal_http_response_stream_admit, _committed, _drop_file */
#include <stdint.h>
#include <string.h>

/* True iff every REQUIRED KlCompress op is present. Core calls compress (single-shot),
 * feed (streaming), encoding, and destroy unconditionally; reset is optional (the
 * header documents it "may be NULL", and it is never called here). Validated once,
 * right after the factory returns the session (not in a hot path). A session missing
 * a required op is rejected; its destroy is guarded because a malformed table may
 * omit destroy, in which case the object cannot be freed generically. */
static int compress_vtable_valid(const KlCompress *c) {
    return c && c->compress && c->feed && c->encoding && c->destroy;
}

/* Compression derives Content-Encoding and the Accept-Encoding member of Vary from the body it
 * encodes. An application Content-Encoding already on the response is refused rather than
 * reinterpreted: compressing a body the application labelled would encode it twice, or under a label
 * that does not describe it. */
static int app_encoding(const KlHttpResponse *res) {
    return kl_internal_http_response_app_holds(res, KL_HDR_DRV_CE);
}

int kl_http_response_body_compress(KlHttpResponse *res, KlCompressConfig *cfg,
                               const char *data, size_t len) {
    if (!res || !cfg || !cfg->factory) return -1;
    if (len > 0 && !data) return -1;
    /* Refused before the codec is made or anything changes: a committed response (a begun stream
     * included) keeps its body, and so does one whose application set its own Content-Encoding. */
    if (kl_internal_http_response_released(res) || kl_http_response_committed(res)) return -1;
    if (app_encoding(res)) return -1;

    KlAllocator *alloc = res->alloc;

    /* Empty body: an empty buffer body, with no encoding. Replacing the body takes the previous
     * body's derived headers with it (nothing to add: cannot fail). */
    if (len == 0) {
        (void)kl_internal_http_response_derive(res, NULL);
        kl_internal_http_response_drop_file(res);
        res->body_mode = KL_HTTP_BODY_BUFFER;
        res->body = "";
        res->body_len = 0;
        return 0;
    }

    /* The fallible steps, in order, each before anything of the response changes: the session, the
     * compression, the derived headers (their room). Each failure releases what the earlier ones
     * made and returns -1 with the response as it was. */
    KlCompress *comp = cfg->factory(cfg->ctx, alloc);
    if (!comp) return -1;
    if (!compress_vtable_valid(comp)) {
        if (comp->destroy) comp->destroy(comp);   /* guard: a malformed table may omit destroy */
        return -1;
    }

    char *out = NULL;
    size_t out_len = 0;
    int rc = comp->compress(comp, data, len, &out, &out_len, alloc);
    if (rc < 0) {
        comp->destroy(comp);
        return -1;
    }

    /* Expansion check: if compressed is not smaller, the original goes as a plain body (no encoding). */
    if (out_len >= len) {
        kl_free(alloc, out, out_len);
        comp->destroy(comp);
        kl_http_response_body_borrow(res, data, len);
        return 0;
    }

    const KlHttpDerived d = { .content_encoding = comp->encoding(comp), .vary_accept_encoding = 1 };
    if (!d.content_encoding || kl_internal_http_response_derive(res, &d) < 0) {
        kl_free(alloc, out, out_len);
        comp->destroy(comp);
        return -1;
    }

    /* Infallible from here: store as the owned body. */
    if (res->body_owned) {
        kl_free(alloc, res->body_owned, res->body_owned_size);
    }
    res->body_owned = out;
    res->body_owned_size = out_len;
    kl_internal_http_response_drop_file(res);
    res->body_mode = KL_HTTP_BODY_BUFFER;
    res->body = res->body_owned;
    res->body_len = out_len;

    comp->destroy(comp);
    return 0;
}

/* ── Bounded streaming: one flush's output, staged, then admitted as one chunk ────────────── */

static void stage_release(KlHttpCompressStream *cs) {
    if (cs->stage) kl_free(cs->alloc, cs->stage, cs->stage_cap);
    cs->stage = NULL;
    cs->stage_cap = 0;
}

/* Grow the staging buffer to `need` before the codec is touched, so a failed allocation leaves the
 * codec as it was. It only grows (to the largest bound admitted), and is freed when the stream ends. */
static int stage_reserve(KlHttpCompressStream *cs, size_t need) {
    if (need <= cs->stage_cap) return 0;
    char *nb = kl_malloc(cs->alloc, need);
    if (!nb) return -1;
    stage_release(cs);
    cs->stage = nb;
    cs->stage_cap = need;
    return 0;
}

typedef struct {
    char  *buf;
    size_t cap;   /* the bound the output was admitted against */
    size_t len;
} StageSink;

/* Collect the codec's output for one feed. More than its bound is a codec defect: refuse it, which
 * fails the feed (and the stream), rather than let the chunk outgrow what was admitted. */
static int stage_emit(void *ctx, const char *data, size_t len) {
    StageSink *k = ctx;
    if (len > k->cap - k->len) return -1;
    if (len) memcpy(k->buf + k->len, data, len);
    k->len += len;
    return 0;
}

/* A bounded write that failed once admitted: the stream and the response's stream both fail, so the
 * connection closes (HTTP/1.x) or the stream is reset (HTTP/2) rather than carry a body the client
 * cannot decode (a later write through the response itself is refused too). */
static KlHttpStreamStatus bounded_fail(KlHttpCompressStream *cs) {
    cs->error = 1;
    kl_internal_http_response_stream_error(cs->res);   /* the sink, if any, is told */
    return KL_HTTP_STREAM_ERROR;
}

/* A failure that leaves the compressed stream unable to finish while the response's stream is still
 * open (a codec that failed on a legacy write or finish, a write refused as invalid, a bounded call
 * on a codec without flush_bound): the response's stream fails with it, as for a bounded write, so
 * it can never be ended cleanly around a truncated codec member. HTTP/1.x closes the connection at
 * the handover; HTTP/2 resets the stream once, after the failing call returns
 * (kl_internal_http_response_stream_error runs nothing from inside it). A response whose stream is over
 * (ended, reset or released) is not this stream's to fail: it is left as is. */
static void stream_fail_open(KlHttpCompressStream *cs) {
    cs->error = 1;
    if (kl_internal_http_response_stream_open(cs->res)) kl_internal_http_response_stream_error(cs->res);
}

/* Admit the codec's worst case for (len, final), then feed it, flushing, into the staging buffer and
 * hand the output to the response as one chunk. Everything that can refuse runs before the feed. */
static KlHttpStreamStatus bounded_feed(KlHttpCompressStream *cs, const char *data, size_t len,
                                       int final) {
    size_t bound = cs->comp->flush_bound(cs->comp, len, final);
    KlHttpStreamStatus st = kl_internal_http_response_stream_admit(cs->res, bound);
    if (st != KL_HTTP_STREAM_ACCEPTED) {
        if (st == KL_HTTP_STREAM_ERROR) cs->error = 1;
        return st;
    }
    if (stage_reserve(cs, bound) < 0) return bounded_fail(cs);
    StageSink k = { cs->stage, bound, 0 };
    if (cs->comp->feed(cs->comp, data, len, final ? 1 : KL_COMPRESS_FLUSH_SYNC, stage_emit, &k) < 0)
        return bounded_fail(cs);             /* the codec may have advanced: nothing can resume it */
    /* At most `bound` bytes, which were admitted with nothing changed since: this is ACCEPTED (a
     * zero-length one emits nothing and disarms the edge, as an accepted write does). Anything else
     * means the output is lost while the codec has moved on. */
    st = kl_http_response_stream_try_write(cs->res, k.buf, k.len);
    if (st != KL_HTTP_STREAM_ACCEPTED) return bounded_fail(cs);
    return KL_HTTP_STREAM_ACCEPTED;
}

void kl_http_compress_stream_release(KlHttpCompressStream *cs) {
    if (!cs || !cs->comp) return;
    cs->comp->destroy(cs->comp);
    cs->comp = NULL;
    stage_release(cs);
}

int kl_http_compress_stream_bounded(const KlHttpCompressStream *cs) {
    return cs && cs->comp && cs->comp->flush_bound;
}

KlHttpStreamStatus kl_http_compress_stream_try_write(KlHttpCompressStream *cs, const char *data,
                                                      size_t len) {
    if (!cs) return KL_HTTP_STREAM_ERROR;
    if (!cs->comp) return KL_HTTP_STREAM_CLOSED;
    if (cs->error) return KL_HTTP_STREAM_ERROR;
    /* Refused as invalid, as kl_http_response_stream_try_write refuses NULL data with a length:
     * sticky here, so the response's stream fails too rather than stay open with nothing able to
     * finish it. */
    if (len > 0 && !data) {
        stream_fail_open(cs);
        return KL_HTTP_STREAM_ERROR;
    }
    /* A codec that cannot bound its output: refused, never fed. The compressed stream cannot go on
     * (the error is sticky), so the response's stream fails with it, as for any bounded ERROR; a
     * producer picks the legacy writer beforehand with kl_http_compress_stream_bounded(). */
    if (!cs->comp->flush_bound) {
        stream_fail_open(cs);
        return KL_HTTP_STREAM_ERROR;
    }
    KlHttpStreamStatus st;
    /* Nothing to send (an empty write, or a HEAD response, whose body never leaves): the response's
     * own answer for it (ACCEPTED, or CLOSED / ERROR), without running or sizing the codec. */
    if (len == 0 || cs->res->head_request)
        st = kl_http_response_stream_try_write(cs->res, NULL, 0);
    else
        st = bounded_feed(cs, data, len, 0);
    /* CLOSED is final: the response's stream ended or was reset or released, and no later call on
     * this stream can write again. Release the codec and staging now, as try_end does, rather than
     * hold them (miniz: about 300 KiB) until the caller thinks to. Releasing again is safe. */
    if (st == KL_HTTP_STREAM_CLOSED) kl_http_compress_stream_release(cs);
    return st;
}

KlHttpStreamStatus kl_http_compress_stream_try_end(KlHttpCompressStream *cs) {
    if (!cs) return KL_HTTP_STREAM_ERROR;
    if (!cs->comp) return KL_HTTP_STREAM_CLOSED;
    KlHttpStreamStatus st;
    if (cs->error) {
        st = KL_HTTP_STREAM_ERROR;
    } else if (!cs->comp->flush_bound) {
        stream_fail_open(cs);                /* as kl_http_compress_stream_try_write: never fed */
        st = KL_HTTP_STREAM_ERROR;
    } else if (cs->res->head_request) {
        /* No body leaves a HEAD response: end it without sizing or running the codec (whatever
         * a legacy write left in it is never sent either). */
        st = kl_http_response_stream_try_write(cs->res, NULL, 0);
        if (st == KL_HTTP_STREAM_ACCEPTED && kl_http_response_end_stream(cs->res) < 0) {
            cs->error = 1;
            st = KL_HTTP_STREAM_ERROR;
        }
    } else {
        st = bounded_feed(cs, NULL, 0, 1);
        if (st == KL_HTTP_STREAM_WOULD_BLOCK || st == KL_HTTP_STREAM_TOO_LARGE) return st;
        /* The terminal chunk is never refused by the capacity (a reserved allowance). */
        if (st == KL_HTTP_STREAM_ACCEPTED && kl_http_response_end_stream(cs->res) < 0) {
            cs->error = 1;
            st = KL_HTTP_STREAM_ERROR;
        }
    }
    kl_http_compress_stream_release(cs);
    return st;
}

/* Emit callback for streaming: forwards compressed data to chunked stream */
static int stream_emit(void *ctx, const char *data, size_t len) {
    KlHttpCompressStream *cs = ctx;
    if (cs->error) return -1;
    if (len == 0) return 0;
    if (cs->write_fn(cs->write_ctx, data, len) < 0) {
        cs->error = 1;
        return -1;
    }
    return 0;
}

int kl_http_compress_stream_begin(KlHttpResponse *res, KlCompressConfig *cfg,
                              int status, KlHttpCompressStream *cs) {
    if (!res || !cfg || !cfg->factory || !cs) return -1;
    /* Refused before the codec is made or a header added: the response already has a stream, or a
     * body (any body setter), which it keeps. */
    if (!kl_internal_http_response_stream_can_begin(res)) return -1;
    if (app_encoding(res)) return -1;   /* an application Content-Encoding is not reinterpreted */

    KlAllocator *alloc = res->alloc;
    memset(cs, 0, sizeof(*cs));

    /* Create compression session */
    KlCompress *comp = cfg->factory(cfg->ctx, alloc);
    if (!comp) return -1;
    if (!compress_vtable_valid(comp)) {
        if (comp->destroy) comp->destroy(comp);   /* guard: a malformed table may omit destroy */
        return -1;
    }

    /* Content-Encoding and Vary, derived (the response has no body, so nothing derived is removed:
     * they are appended, and the begin's own rollback below is exact). */
    const size_t mark = res->hdr_len;
    const int marks = res->hdr_derived;
    const KlHttpDerived d = { .content_encoding = comp->encoding(comp), .vary_accept_encoding = 1 };
    if (!d.content_encoding || kl_internal_http_response_derive(res, &d) < 0) {
        comp->destroy(comp);
        return -1;
    }

    /* Start chunked stream. A failure that left nothing of the head (the response is not
     * committed) takes Content-Encoding and Vary back too, as the begin takes its own headers: a
     * fallback body then goes out without them. One after part of the head left keeps them. */
    KlHttpResponseWriteFn write_fn;
    void *write_ctx;
    if (kl_http_response_begin_stream(res, status, &write_fn, &write_ctx) < 0) {
        if (!kl_http_response_committed(res)) {
            res->hdr_len = mark;
            res->hdr_derived = marks;
        }
        comp->destroy(comp);
        return -1;
    }

    cs->comp = comp;
    cs->write_fn = write_fn;
    cs->write_ctx = write_ctx;
    cs->res = res;
    cs->alloc = alloc;
    cs->error = 0;
    return 0;
}

int kl_http_compress_stream_write(KlHttpCompressStream *cs, const char *data,
                              size_t len) {
    if (!cs || !cs->comp) return -1;
    if (cs->error) return -1;
    /* Refused as invalid, as kl_http_compress_stream_try_write refuses it and in the same place
     * (before the HEAD skip): sticky, and the response's stream, if still open, fails with it, so
     * it cannot be ended cleanly around a body the producer meant to write. */
    if (len > 0 && !data) {
        stream_fail_open(cs);
        return -1;
    }
    /* The response's stream ended (or was reset or released): nothing may be appended to it, and
     * the codec is not fed input whose output could never be sent. */
    if (!kl_internal_http_response_stream_open(cs->res)) return -1;
    if (len == 0) return 0;
    /* No body leaves a HEAD response: the codec is not fed (its output could never be sent), as a
     * bounded write on HEAD does not run it. The response's own answer for an empty write: 0, or -1
     * for a response whose stream already failed. */
    if (cs->res->head_request) return cs->res->stream_error ? -1 : 0;

    if (cs->comp->feed(cs->comp, data, len, 0, stream_emit, cs) < 0) {
        stream_fail_open(cs);                /* the codec may have advanced: nothing can resume it */
        return -1;
    }
    return 0;
}

int kl_http_compress_stream_end(KlHttpCompressStream *cs) {
    if (!cs || !cs->comp) return -1;

    int rc = 0;

    /* Final flush: emit remaining compressed data + trailer. Not once the response's stream has
     * ended (kl_http_response_end_stream called directly) or was reset or released: the codec's
     * finish would follow the terminating chunk on the wire, where the client reads it as the start
     * of the next response. The body the client got is then a truncated member, so this fails. */
    if (!kl_internal_http_response_stream_open(cs->res)) {
        cs->error = 1;
        rc = -1;
    } else if (!cs->error) {
        /* HEAD: no codec finish (none of its output is sent), as the bounded finish on HEAD; the
         * response is still ended below. */
        if (!cs->res->head_request &&
            cs->comp->feed(cs->comp, NULL, 0, 1, stream_emit, cs) < 0) {
            stream_fail_open(cs);
            rc = -1;
        }
    } else {
        /* Failed before: it cannot finish, so the open stream fails (once: already, as a rule). */
        stream_fail_open(cs);
        rc = -1;
    }

    /* Destroy compression session */
    cs->comp->destroy(cs->comp);
    cs->comp = NULL;
    stage_release(cs);

    /* End chunked stream */
    if (rc == 0) {
        if (kl_http_response_end_stream(cs->res) < 0)
            rc = -1;
    }

    return rc;
}
