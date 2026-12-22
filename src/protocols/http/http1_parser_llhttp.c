#include <keel/http1_parser.h>
#include <keel/http_body_reader.h>
#include "../../allocator_validate.h"
#include "http_body_complete_internal.h"   /* the connection layer decides when on_complete runs */
#include <stdint.h>
#include <string.h>
#include "llhttp.h"

/*
 * llhttp parser backend for KEEL.
 *
 * Two-phase parsing:
 *   1. Parse headers → return KL_HTTP1_PARSE_HEADERS_OK (paused after headers)
 *   2. Resume parsing body → forward chunks to body_reader → KL_HTTP1_PARSE_OK
 */

typedef struct {
    KlHttp1RequestParser base;          /* vtable: must be first */
    KlAllocator *alloc;
    llhttp_t llhttp;
    llhttp_settings_t settings;
    KlHttpRequest *current_req; /* set during parse() */
    int headers_done;       /* on_headers_complete fired */
    int complete;           /* message_complete fired */

    /* Accumulator for current header field/value */
    const char *hdr_field;
    size_t hdr_field_len;
} LlhttpParser;

/* --- llhttp callbacks --- */

static int on_url(llhttp_t *p, const char *at, size_t len) {
    LlhttpParser *lp = p->data;
    KlHttpRequest *req = lp->current_req;

    if (!req->path) {
        req->path = at;
        req->path_len = len;
    } else {
        /* Continuation: extend */
        req->path_len = (size_t)(at + len - req->path);
    }
    return 0;
}

static int on_url_complete(llhttp_t *p) {
    LlhttpParser *lp = p->data;
    KlHttpRequest *req = lp->current_req;

    /* Split path and query at '?' */
    for (size_t i = 0; i < req->path_len; i++) {
        if (req->path[i] == '?') {
            req->query = req->path + i + 1;
            req->query_len = req->path_len - i - 1;
            req->path_len = i;
            break;
        }
    }
    return 0;
}

static int on_method(llhttp_t *p, const char *at, size_t len) {
    LlhttpParser *lp = p->data;
    KlHttpRequest *req = lp->current_req;

    if (!req->method) {
        req->method = at;
        req->method_len = len;
    } else {
        req->method_len = (size_t)(at + len - req->method);
    }
    return 0;
}

static int on_header_field(llhttp_t *p, const char *at, size_t len) {
    LlhttpParser *lp = p->data;

    if (!lp->hdr_field) {
        lp->hdr_field = at;
        lp->hdr_field_len = len;
    } else {
        lp->hdr_field_len = (size_t)(at + len - lp->hdr_field);
    }
    return 0;
}

static int on_header_value(llhttp_t *p, const char *at, size_t len) {
    LlhttpParser *lp = p->data;
    KlHttpRequest *req = lp->current_req;

    if (req->num_headers >= KL_MAX_HEADERS) return -1;  /* reject: too many headers */

    int idx = req->num_headers;
    /* An empty value is reported as a zero-length span at the first byte of the NEXT line. Recording
     * that pointer would make the server's NUL-termination blank the next header's name, so leave the
     * value unset here; on_header_value_complete places an empty value safely. */
    if (len == 0 && !req->headers[idx].value) return 0;
    if (req->headers[idx].value) {
        /* Continuation of existing value */
        req->headers[idx].value_len = (size_t)(at + len - req->headers[idx].value);
    } else {
        req->headers[idx].name = lp->hdr_field;
        req->headers[idx].name_len = lp->hdr_field_len;
        req->headers[idx].value = at;
        req->headers[idx].value_len = len;
    }
    return 0;
}

static int on_header_value_complete(llhttp_t *p) {
    LlhttpParser *lp = p->data;
    KlHttpRequest *req = lp->current_req;

    if (req->num_headers >= KL_MAX_HEADERS) return -1;  /* reject: too many headers */
    int idx = req->num_headers;
    if (!req->headers[idx].value) {
        /* Empty value: point it at the name's own terminator (the ':' the server overwrites with
         * NUL), so it reads as "" and writes nothing outside this header's line. */
        req->headers[idx].name = lp->hdr_field;
        req->headers[idx].name_len = lp->hdr_field_len;
        req->headers[idx].value = lp->hdr_field + lp->hdr_field_len;
        req->headers[idx].value_len = 0;
    }
    req->num_headers++;
    lp->hdr_field = NULL;
    lp->hdr_field_len = 0;
    return 0;
}

/* Whether the request head carries a Transfer-Encoding field, whatever its value. llhttp flags
 * F_TRANSFER_ENCODING only once a coding appears, so an empty or whitespace-only field is found
 * here. */
static int has_transfer_encoding(const KlHttpRequest *req) {
    static const char name[] = "transfer-encoding";
    const size_t name_len = sizeof name - 1;
    for (int i = 0; i < req->num_headers && i < KL_MAX_HEADERS; i++) {
        if (req->headers[i].name_len != name_len || !req->headers[i].name) continue;
        size_t j = 0;
        for (; j < name_len; j++) {
            char ch = req->headers[i].name[j];
            if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
            if (ch != name[j]) break;
        }
        if (j == name_len) return 1;
    }
    return 0;
}

static int on_headers_complete(llhttp_t *p) {
    LlhttpParser *lp = p->data;
    KlHttpRequest *req = lp->current_req;

    req->version_major = (int)p->http_major;
    req->version_minor = (int)p->http_minor;
#if SIZE_MAX < UINT64_MAX
    /* Where size_t is narrower than llhttp's 64-bit count, a larger Content-Length would be
     * truncated (4294967296 reads as 0 on a 32-bit build) and the body parsed as the next
     * request. Refuse it as a parse error instead. */
    if (p->content_length > (uint64_t)SIZE_MAX)
        return -1;
#endif
    /* RFC 9112 6.3: a request whose Transfer-Encoding does not end in chunked has no determinable
     * body length and is refused. llhttp itself refuses it only after this callback, and this
     * callback pauses, so the refusal is made here: reported as body-less, the request's body
     * would be parsed as the next request on the connection. A field with no coding at all (empty,
     * or whitespace only) does not end in chunked either. */
    if (!(p->flags & F_CHUNKED) &&
        ((p->flags & F_TRANSFER_ENCODING) || has_transfer_encoding(req)))
        return -1;
    req->content_length = (size_t)p->content_length;
    req->chunked = (p->flags & F_CHUNKED) ? 1 : 0;
    req->keep_alive = llhttp_should_keep_alive(p);
    /* RFC 9112 6.1: an HTTP/1.0 request carrying Transfer-Encoding is answered and the connection
     * then closed, whatever its Connection header asks for. */
    if ((p->flags & F_TRANSFER_ENCODING) &&
        (p->http_major < 1 || (p->http_major == 1 && p->http_minor == 0)))
        req->keep_alive = 0;

    /* RFC 7230 §3.3.3: when Transfer-Encoding is present, ignore
     * Content-Length to prevent CL/TE request smuggling. */
    if (req->chunked)
        req->content_length = 0;

    lp->headers_done = 1;
    return HPE_PAUSED;  /* pause to let connection layer route + create body reader */
}

static int on_body(llhttp_t *p, const char *at, size_t len) {
    LlhttpParser *lp = p->data;
    KlHttpRequest *req = lp->current_req;

    /* Forward to body reader if present */
    if (req->body_reader) {
        if (req->body_reader->on_data(req->body_reader, at, len) < 0)
            return -1;  /* reader rejected: abort parse */
    }
    /* No body reader → discard */
    return 0;
}

static int on_message_complete(llhttp_t *p) {
    LlhttpParser *lp = p->data;
    KlHttpRequest *req = lp->current_req;

    lp->complete = 1;

    if (req->body_reader)
        kl_http_request_body_complete(req);   /* on_complete, now or once body delivery resumes */

    return HPE_PAUSED;  /* pause to return control */
}

/* --- KlHttp1Parser vtable implementation --- */

static KlHttp1ParseResult llhttp_parse(KlHttp1RequestParser *self, KlHttpRequest *req,
                                   const char *buf, size_t len,
                                   size_t *consumed) {
    LlhttpParser *lp = (LlhttpParser *)self;
    lp->current_req = req;

    llhttp_errno_t err = llhttp_execute(&lp->llhttp, buf, len);

    if (lp->complete) {
        const char *error_pos = llhttp_get_error_pos(&lp->llhttp);
        *consumed = (size_t)(error_pos - buf);
        llhttp_resume(&lp->llhttp);
        lp->complete = 0;
        return KL_HTTP1_PARSE_OK;
    }

    if (lp->headers_done && err == HPE_PAUSED) {
        /* Headers just completed: pause for routing */
        const char *error_pos = llhttp_get_error_pos(&lp->llhttp);
        *consumed = (size_t)(error_pos - buf);
        llhttp_resume(&lp->llhttp);
        lp->headers_done = 0;  /* consume flag so body resume won't re-trigger */
        return KL_HTTP1_PARSE_HEADERS_OK;
    }

    if (err == HPE_OK) {
        /* All data consumed but message not complete */
        *consumed = len;
        return KL_HTTP1_PARSE_INCOMPLETE;
    }

    if (err == HPE_PAUSED) {
        const char *error_pos = llhttp_get_error_pos(&lp->llhttp);
        *consumed = (size_t)(error_pos - buf);
        llhttp_resume(&lp->llhttp);
        return KL_HTTP1_PARSE_OK;
    }

    /* Parse error */
    *consumed = 0;
    return KL_HTTP1_PARSE_ERROR;
}

static void llhttp_reset_parser(KlHttp1RequestParser *self) {
    LlhttpParser *lp = (LlhttpParser *)self;
    llhttp_init(&lp->llhttp, HTTP_REQUEST, &lp->settings);
    lp->llhttp.data = lp;
    lp->current_req = NULL;
    lp->headers_done = 0;
    lp->complete = 0;
    lp->hdr_field = NULL;
    lp->hdr_field_len = 0;
}

static void llhttp_destroy_parser(KlHttp1RequestParser *self) {
    LlhttpParser *lp = (LlhttpParser *)self;
    kl_free(lp->alloc, lp, sizeof(LlhttpParser));
}

KlHttp1RequestParser *kl_http1_request_parser_llhttp(KlAllocator *alloc) {
    if (!kl_allocator_ops_valid(alloc)) return NULL;
    LlhttpParser *lp = kl_malloc(alloc, sizeof(LlhttpParser));
    if (!lp) return NULL;

    memset(lp, 0, sizeof(LlhttpParser));
    lp->alloc = alloc;

    /* Set up vtable */
    lp->base.parse = llhttp_parse;
    lp->base.reset = llhttp_reset_parser;
    lp->base.destroy = llhttp_destroy_parser;

    /* Set up llhttp settings */
    llhttp_settings_init(&lp->settings);
    lp->settings.on_url = on_url;
    lp->settings.on_url_complete = on_url_complete;
    lp->settings.on_method = on_method;
    lp->settings.on_header_field = on_header_field;
    lp->settings.on_header_value = on_header_value;
    lp->settings.on_header_value_complete = on_header_value_complete;
    lp->settings.on_headers_complete = on_headers_complete;
    lp->settings.on_body = on_body;
    lp->settings.on_message_complete = on_message_complete;

    /* Init llhttp */
    llhttp_init(&lp->llhttp, HTTP_REQUEST, &lp->settings);
    lp->llhttp.data = lp;

    return &lp->base;
}

/* Every object type this file places in memory obtained from a KlAllocator. Kept at the end of
 * the file, with its include, so no line above moves (line numbers reach the code via assert). */
#include "../../alloc_align_internal.h"
KL_ALLOC_ALIGN_ASSERT_(LlhttpParser);
