#include <keel/http_cors.h>
#include "http_response_internal.h"   /* kl_internal_http_response_app_fields, _stream_open */
#include <string.h>
#include <stdio.h>

/* ── Defaults ───────────────────────────────────────────────────────── */

static const char *kl_http_cors_default_methods = "GET, POST, OPTIONS";
static const char *kl_http_cors_default_headers = "Content-Type, Authorization";

/* ── Public API ─────────────────────────────────────────────────────── */

void kl_http_cors_init(KlHttpCorsConfig *config) {
    memset(config, 0, sizeof(*config));
    config->allowed_methods = kl_http_cors_default_methods;
    config->allowed_headers = kl_http_cors_default_headers;
    config->max_age_seconds = 86400;
}

int kl_http_cors_add_origin(KlHttpCorsConfig *config, const char *origin) {
    if (!origin || origin[0] == '\0') return 0;
    if (config->origin_count >= KL_HTTP_CORS_MAX_ORIGINS) return 0;

    size_t len = strlen(origin);
    if (len >= KL_HTTP_CORS_ORIGIN_SIZE) len = KL_HTTP_CORS_ORIGIN_SIZE - 1;

    memcpy(config->allowed_origins[config->origin_count], origin, len);
    config->allowed_origins[config->origin_count][len] = '\0';
    config->origin_count++;
    return 1;
}

int kl_http_cors_parse_origins(KlHttpCorsConfig *config, const char *origins) {
    if (!origins) return 0;

    int added = 0;
    const char *p = origins;

    while (*p) {
        /* Skip whitespace */
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;

        /* Find end of origin (comma or end of string) */
        const char *start = p;
        while (*p && *p != ',') p++;

        /* Trim trailing whitespace */
        const char *end = p;
        while (end > start && (end[-1] == ' ' || end[-1] == '\t')) end--;

        if (end > start) {
            size_t len = (size_t)(end - start);
            if (len >= KL_HTTP_CORS_ORIGIN_SIZE) len = KL_HTTP_CORS_ORIGIN_SIZE - 1;
            char buf[KL_HTTP_CORS_ORIGIN_SIZE];
            memcpy(buf, start, len);
            buf[len] = '\0';
            if (kl_http_cors_add_origin(config, buf)) added++;
        }

        if (*p == ',') p++;
    }

    return added;
}

int kl_http_cors_is_allowed(const KlHttpCorsConfig *config, const char *origin,
                        size_t origin_len) {
    if (!origin || origin_len == 0) return 0;
    if (config->origin_count == 0) return 1;  /* allow all */

    for (int i = 0; i < config->origin_count; i++) {
        size_t olen = strlen(config->allowed_origins[i]);
        if (olen == origin_len &&
            memcmp(config->allowed_origins[i], origin, olen) == 0)
            return 1;
    }
    return 0;
}

/* ── Middleware function ────────────────────────────────────────────── */

/* The CORS fields could not all be added (the response's application field limit,
 * KL_HTTP_RESPONSE_MAX_HEADERS, or an allocation failure): answer 500 and short-circuit, rather than
 * let the request through with a partial CORS set. The 500's derived Content-Type is in the reserve
 * beside the limit. */
static int cors_fail(KlHttpResponse *res) {
    if (kl_http_response_error(res, 500, "Internal Server Error") < 0) {
        /* No room for the error text's Content-Type either (an allocation failure): an empty 500,
         * which needs no header line. A committed response refuses both and keeps its answer. */
        if (kl_http_response_status(res, 500) == 0) kl_http_response_body_borrow(res, "", 0);
    }
    return 1;
}

// cppcheck-suppress constParameterPointer
int kl_http_cors_middleware(KlHttpRequest *req, KlHttpResponse *res, void *user_data) {
    if (!user_data) return 0;
    const KlHttpCorsConfig *config = user_data;

    /* Extract Origin header */
    size_t origin_len;
    const char *origin = kl_http_request_header_len(req, "Origin", &origin_len);

    /* With an origin allowlist every response depends on the request's Origin (whether it is
     * missing, refused or echoed): say so on all of them, or a shared cache may serve one origin's
     * answer to another. A wildcard ("*") answer is the same for every origin. */
    int vary = config->origin_count > 0;
    int allowed = origin && kl_http_cors_is_allowed(config, origin, origin_len);
    int is_options = (req->method_len == 7 &&
                      memcmp(req->method, "OPTIONS", 7) == 0);
    int creds = allowed && config->allow_credentials && config->origin_count > 0;
    int pre = allowed && is_options;
    int pre_methods = pre && config->allowed_methods;
    int pre_headers = pre && config->allowed_headers;
    int pre_age = pre && config->max_age_seconds > 0;

    /* Every field this call adds, counted first: a response without room for all of them gets none
     * (the 500 below), never a partial set. */
    int need = vary + allowed + creds + pre_methods + pre_headers + pre_age;

    /* A committed response (an earlier middleware began a stream, or sent its answer) can take none
     * of them, and cannot be replaced by a 500. Continuing would hand the handler a response
     * missing its CORS fields; short-circuiting alone would strand a stream whose producer is the
     * handler. So the stream is failed (HTTP/1.x: the connection closes; HTTP/2: the stream is
     * reset) and the chain stops: a deterministic terminal failure. With nothing to add, the
     * response is left alone. */
    if (need > 0 && kl_http_response_committed(res)) {
        if (kl_internal_http_response_stream_open(res)) (void)kl_http_response_stream_fail(res);
        return 1;
    }
    if (need > 0 && kl_internal_http_response_app_fields(res) > KL_HTTP_RESPONSE_MAX_HEADERS - need)
        return cors_fail(res);

    if (vary && kl_http_response_header(res, "Vary", "Origin") < 0)
        return cors_fail(res);

    /* No Origin header (not a cross-origin request), or one not allowed: continue */
    if (!allowed) return 0;

    /* Determine the Allow-Origin value */
    char origin_buf[KL_HTTP_CORS_ORIGIN_SIZE];
    const char *allow_origin;
    if (config->origin_count == 0) {
        allow_origin = "*";
    } else {
        /* Echo back the specific origin */
        size_t len = origin_len < KL_HTTP_CORS_ORIGIN_SIZE - 1
                     ? origin_len : KL_HTTP_CORS_ORIGIN_SIZE - 1;
        memcpy(origin_buf, origin, len);
        origin_buf[len] = '\0';
        allow_origin = origin_buf;
    }

    /* Add CORS headers */
    if (kl_http_response_header(res, "Access-Control-Allow-Origin", allow_origin) < 0)
        return cors_fail(res);

    if (creds && kl_http_response_header(res, "Access-Control-Allow-Credentials", "true") < 0)
        return cors_fail(res);

    /* Handle OPTIONS preflight */
    if (is_options) {
        if (pre_methods &&
            kl_http_response_header(res, "Access-Control-Allow-Methods", config->allowed_methods) < 0)
            return cors_fail(res);
        if (pre_headers &&
            kl_http_response_header(res, "Access-Control-Allow-Headers", config->allowed_headers) < 0)
            return cors_fail(res);
        if (pre_age) {
            char age[16];
            snprintf(age, sizeof(age), "%d", config->max_age_seconds);
            if (kl_http_response_header(res, "Access-Control-Max-Age", age) < 0)
                return cors_fail(res);
        }

        kl_http_response_status(res, 204);
        kl_http_response_body_borrow(res, "", 0);
        return 1;  /* short-circuit: preflight handled */
    }

    return 0;  /* continue to handler */
}
