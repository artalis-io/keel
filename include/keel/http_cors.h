#ifndef KEEL_HTTP_CORS_H
#define KEEL_HTTP_CORS_H

#include <keel/http_request.h>
#include <keel/http_response.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif


/** @file http_cors.h
 *  @brief Built-in CORS middleware.
 *
 *  Usage:
 *  @code
 *    KlHttpCorsConfig cors;
 *    kl_http_cors_init(&cors);
 *    kl_http_cors_add_origin(&cors, "https://app.example.com");
 *    kl_http_server_use(&s, "*", pattern, kl_http_cors_middleware, &cors);
 *  @endcode
 */

/** @brief Maximum number of allowed origins. */
#define KL_HTTP_CORS_MAX_ORIGINS 16
/** @brief Maximum origin string length. */
#define KL_HTTP_CORS_ORIGIN_SIZE 256

/*
 * Append-only config (see docs/contracts/compatibility.md): callers
 * zero-initialize and recompile per major version; every member is optional and
 * its zero/NULL value selects the built-in default. New members are appended
 * after max_age_seconds.
 */
typedef struct {
    char allowed_origins[KL_HTTP_CORS_MAX_ORIGINS][KL_HTTP_CORS_ORIGIN_SIZE];
    int origin_count;             /**< 0 = allow all (*) */
    const char *allowed_methods;  /**< default: "GET, POST, OPTIONS" */
    const char *allowed_headers;  /**< default: "Content-Type, Authorization" */
    int allow_credentials;        /**< 1 = include credentials header */
    int max_age_seconds;          /**< preflight cache time (default: 86400) */
} KlHttpCorsConfig;

/**
 * @brief Initialize CORS config with defaults.
 *        Allows all origins (*), standard methods/headers, 24h preflight cache.
 */
void kl_http_cors_init(KlHttpCorsConfig *config);

/**
 * @brief Add an allowed origin.
 *        If no origins are added, all origins are allowed (*).
 *        Once at least one origin is added, only those origins are allowed.
 * @return 1 on success, 0 if full or invalid.
 */
int  kl_http_cors_add_origin(KlHttpCorsConfig *config, const char *origin);

/**
 * @brief Parse comma-separated origins and add them.
 *        Useful for parsing from environment variables.
 * @return Number of origins added.
 */
int  kl_http_cors_parse_origins(KlHttpCorsConfig *config, const char *origins);

/**
 * @brief Check if an origin is allowed by the config.
 * @return 1 if allowed, 0 if not.
 */
int  kl_http_cors_is_allowed(const KlHttpCorsConfig *config, const char *origin,
                         size_t origin_len);

/**
 * @brief CORS middleware function.
 *        Pass a KlHttpCorsConfig* as user_data when registering.
 *
 *        For OPTIONS requests: sends 204 with preflight headers, short-circuits.
 *        For other requests: adds Access-Control-Allow-Origin and continues.
 *        When the response cannot take every field it would add (it already holds close to
 *        KL_HTTP_RESPONSE_MAX_HEADERS application fields, or an allocation fails), it answers
 *        500 and short-circuits instead: the fields are counted before any is added, so at the
 *        limit none of them is added. A field added before an allocation failure may stay on
 *        the 500.
 *        On a response already committed (an earlier middleware began a stream, or sent its
 *        answer) it cannot add a field or answer 500: when it has a field to add it fails an open
 *        stream (kl_http_response_stream_fail(): HTTP/1.x closes the connection, HTTP/2 resets the
 *        stream) and short-circuits, so the request ends in a deterministic failure rather than a
 *        response without its CORS fields or a stream nobody ends. With no field to add (no Origin
 *        header and no allowlist) it continues as before.
 *
 * @return 0 to continue, 1 to short-circuit (OPTIONS preflight, the 500, or a committed
 *         response it could not complete).
 */
int  kl_http_cors_middleware(KlHttpRequest *req, KlHttpResponse *res, void *user_data);

#ifdef __cplusplus
}
#endif

#endif
