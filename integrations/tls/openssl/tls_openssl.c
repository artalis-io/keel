/*
 * tls_openssl.c: OpenSSL / BoringSSL backend for Keel's KlTls vtable
 *
 * ONE adapter TU serving both OpenSSL 3.x and BoringSSL: the API is shared, the
 * few divergences are guarded with `#if defined(OPENSSL_IS_BORINGSSL)`. Builds
 * integrations/tls/openssl/libkeel_openssl.a (OpenSSL) and, from
 * integrations/tls/boringssl/, the same source against a BoringSSL prefix.
 *
 * Implements server-side TLS (with optional mTLS) and client-side TLS. Two
 * transport modes over one custom BIO_METHOD:
 *   - readiness / socket-BIO (default): ciphertext I/O via kl_sock_send/recv on
 *     the connection fd; would-block → BIO_set_retry + WANT_READ/WANT_WRITE.
 *   - completion / memory-BIO: once feed_input() is first called, the BIO reads
 *     ciphertext from an internal in-buffer (fed by feed_input) and appends
 *     outgoing ciphertext to an out-buffer (drained by drain_output); the fd is
 *     never touched. This is how io_uring/IOCP/pollcomp/lwip-raw/UEFI drive TLS.
 *
 * The adapter lives ABOVE the socket seam: it includes only <keel/tls.h>,
 * <keel/allocator.h>, the internal src/socket.h seam, and the TLS library
 * headers; never an event-engine or platform-networking header.
 *
 * SPDX-License-Identifier: MIT
 */

#include "keel_tls_openssl.h"

/* The socket seam: BIO I/O goes through kl_sock_send/kl_sock_recv (POSIX +
 * Winsock, with EINTR-retry, SIGPIPE suppression, and error classification via
 * kl_sock_io_status), and this also supplies inet_ntop/AF_INET (SAN formatting) + KlSocketHandle.
 * Included before the OpenSSL headers so, on Windows, winsock2.h precedes any
 * windows.h an OpenSSL header might pull in. */
#include "socket.h"

#include <openssl/ssl.h>
#include <openssl/bio.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <openssl/pem.h>
#include <openssl/sha.h>
#include <openssl/asn1.h>

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/* Secure zeroing: scrub key material before free. Volatile pointer prevents
 * the store being optimized away; portable, no platform-specific API. */
static void kl_secure_zero(void *ptr, size_t len) {
    volatile unsigned char *p = (volatile unsigned char *)ptr;
    while (len--) *p++ = 0;
}

/* ── Internal context structure ──────────────────────────────────── */

/* Private terminal-cause tags retain logical EOF metadata after a fatal read. */
enum { KL_OSSL_IO_HEALTHY = 0, KL_OSSL_WRITE_FAILED = 1, KL_OSSL_READ_FAILED = 2 };

typedef struct {
    SSL_CTX               *ssl_ctx;
    BIO_METHOD            *bio_method;  /* ctx-owned custom BIO_METHOD (no global) */
    KlAllocator           *alloc;
    int                    is_server;
    /* When set, a bare transport EOF (no close_notify) counts as a clean EOF
     * (lenient). Default 0 = strict. Inherited by each session. */
    int                    allow_truncation;
    /* Optional socket provider the socket-BIO routes ciphertext through (NULL =
     * host kl_sockdef_*). Inherited by each session. */
    const KlSocketProvider *sp;
    /* ALPN wire-format list (len-prefixed protocol names), ctx-owned. Server:
     * candidate list the select callback picks from. Client: passed to
     * SSL_CTX_set_alpn_protos (which copies), kept for symmetry. */
    unsigned char          alpn_wire[256];
    size_t                 alpn_wire_len;
} KlOpensslCtx;

/* ── Per-connection TLS session ──────────────────────────────────── */

typedef struct {
    KlTls              base;       /* vtable: must be first */
    SSL               *ssl;
    KlOpensslCtx      *ctx;       /* shared context (not owned) */
    KlAllocator        *alloc;
    KlSocketHandle      fd;        /* cached for BIO callbacks (socket-BIO mode) */
    const KlSocketProvider *sp;    /* socket provider for BIO I/O (NULL = host default) */
    int                 handshake_done;
    int                 eof_seen;  /* set when read() hit a clean close_notify/EOF */
    int                 reset_failed;  /* reset() could not make a fresh SSL → refuse the next handshake */
    size_t              wpend;     /* original public length of an incomplete application write */
    int                 wwant;     /* that write's WANT_READ/WANT_WRITE, independent of later reads */
    int                 wfail;     /* terminal read/write cause (KL_OSSL_*_FAILED): read, write and
                                    * shutdown decline until reset; logical EOF classification
                                    * stays available after a fatal read */
    int                 allow_truncation;  /* inherited from ctx (strict EOF policy) */
    /* Completion (memory-BIO) mode. Active once feed_input() is first called:
     * the BIO reads ciphertext from in_buf (fed by the caller) and appends
     * outgoing ciphertext to out_buf (drained by the caller). */
    int                 comp_mode;
    unsigned char      *in_buf;   size_t in_cap, in_len, in_pos;
    unsigned char      *out_buf;  size_t out_cap, out_len;
    /* Session-owned peer-cert DER (peer_cert()); valid until this session's next
     * reset()/destroy() per the KlPeerCert contract. Not shared across sessions.
     * Filled once per handshake (der_len > 0), then never moved or rewritten until
     * reset(); der_sha256 is its digest, which a repeat call checks the peer against. */
    unsigned char      *der_buf;  size_t der_cap, der_len;
    unsigned char       der_sha256[SHA256_DIGEST_LENGTH];
    /* Session-owned NUL-terminated negotiated ALPN name (alpn_protocol()); an
     * ALPN protocol name is <= 255 bytes by the wire format. */
    char                alpn[256];
    /* The expected peer name from the last successful set_hostname(), NUL-terminated (NULL or
     * empty until one); each fresh SSL that reset() makes gets it again, as SSL_clear() kept it. */
    char               *hostname; size_t hostname_cap;
} KlOpensslTls;

/* Cap on either completion ciphertext ring (a TLS record is <= ~16 KiB; cert-
 * chain handshake flights are larger; 256 KiB is generous, overflow → error). */
#define KL_TLS_COMP_MAX (256u * 1024u)

/* Ensure *buf has capacity for `need` bytes (grow by doubling, capped). */
static int comp_ensure(unsigned char **buf, size_t *cap, size_t need,
                       KlAllocator *alloc) {
    if (need <= *cap)
        return 0;
    if (need > KL_TLS_COMP_MAX)
        return -1;
    size_t nc = *cap ? *cap : 4096;
    while (nc < need) nc = (nc > KL_TLS_COMP_MAX / 2) ? KL_TLS_COMP_MAX : nc * 2;
    unsigned char *nb = kl_realloc(alloc, *buf, *cap, nc);
    if (!nb)
        return -1;
    *buf = nb;
    *cap = nc;
    return 0;
}

/* ── Custom BIO_METHOD (non-blocking, socket-or-memory I/O) ───────── */

/*
 * OpenSSL (unlike mbedTLS's set_bio callbacks) drives ciphertext through a BIO
 * object. We register one custom BIO_METHOD whose read/write route to the
 * KlOpensslTls stored via BIO_set_data. In completion mode the callbacks use the
 * in/out rings; in readiness mode they use kl_sock_recv/kl_sock_send on t->fd,
 * mapping would-block to BIO_set_retry_read/write + return -1 (which OpenSSL
 * surfaces as SSL_ERROR_WANT_READ/WRITE), and a 0-byte recv to a clean EOF.
 */

/* Attempts a socket BIO call makes while the provider reports KL_IO_INTERRUPTED (each retried at
 * once, as the status asks) before it gives up and fails the call. Failing, not "retry later":
 * an interrupted call does not mean the socket stopped being readable or writable, and Keel's
 * readiness loops are edge-triggered (epoll EPOLLET, kqueue EV_CLEAR), so a WANT_* here could wait
 * for an edge that never comes. A provider still interrupted after this many immediate retries is
 * broken; the connection fails instead of stalling or spinning. */
#define KL_TLS_BIO_EINTR_RETRIES 16

static int kl_bio_write(BIO *bio, const char *buf, int len)
{
    KlOpensslTls *t = (KlOpensslTls *)BIO_get_data(bio);
    BIO_clear_retry_flags(bio);
    if (len <= 0)
        return 0;
    size_t n = (size_t)len;

    if (t->comp_mode) {   /* memory BIO: append to the outgoing-ciphertext ring */
        /* Overflow-safe cap check BEFORE the add: n > MAX - out_len ⇒ over cap. */
        if (n > KL_TLS_COMP_MAX - t->out_len) {
            /* Ring full: retryable. SSL_write reports WANT_WRITE (write() returns 0), the caller
             * moves the ring out (drain_output) and retries with the same buffer. */
            BIO_set_retry_write(bio);
            return -1;
        }
        if (comp_ensure(&t->out_buf, &t->out_cap, t->out_len + n, t->alloc) < 0)
            return -1;   /* buffer full: fatal (no retry flag) */
        memcpy(t->out_buf + t->out_len, buf, n);
        t->out_len += n;
        return len;
    }

    /* readiness: kl_sock_send routes through t->sp (or kl_sockdef_send when
     * NULL): SIGPIPE-suppressed + EINTR-retried on POSIX, Winsock errors mapped
     * on Windows. The failure is classified by the provider (kl_sock_io_status),
     * never by reading errno here: a provider without a hosted errno reports
     * through its io_status op. An interrupted call is retried at once, a bounded
     * number of times (KL_TLS_BIO_EINTR_RETRIES); one still interrupted after that
     * fails. */
    for (int attempt = 1; ; attempt++) {
        ssize_t ret = kl_sock_send(t->sp, t->fd, buf, n);
        if (ret >= 0)
            return (int)ret;
        KlIoStatus st = kl_sock_io_status(t->sp);
        if (st == KL_IO_INTERRUPTED && attempt < KL_TLS_BIO_EINTR_RETRIES)
            continue;
        if (st == KL_IO_WOULD_BLOCK)
            BIO_set_retry_write(bio);
        return -1;               /* without the retry flag: fatal */
    }
}

static int kl_bio_read(BIO *bio, char *buf, int len)
{
    KlOpensslTls *t = (KlOpensslTls *)BIO_get_data(bio);
    BIO_clear_retry_flags(bio);
    if (len <= 0)
        return 0;
    size_t cap = (size_t)len;

    if (t->comp_mode) {   /* memory BIO: consume from the fed-ciphertext ring */
        size_t avail = t->in_len - t->in_pos;
        if (avail == 0) {
            BIO_set_retry_read(bio);   /* caller must feed_input more */
            return -1;
        }
        size_t nn = cap < avail ? cap : avail;
        memcpy(buf, t->in_buf + t->in_pos, nn);
        t->in_pos += nn;
        if (t->in_pos >= t->in_len)
            t->in_pos = t->in_len = 0;
        return (int)nn;
    }

    /* Classified by the provider, as in kl_bio_write (bounded interrupted retry). */
    for (int attempt = 1; ; attempt++) {
        ssize_t ret = kl_sock_recv(t->sp, t->fd, buf, cap);
        /* ret == 0: peer closed the transport, clean EOF. A 0 return from a source
         * BIO signals EOF to OpenSSL (SSL_read → SSL_ERROR_ZERO_RETURN / -1). */
        if (ret >= 0)
            return (int)ret;
        KlIoStatus st = kl_sock_io_status(t->sp);
        if (st == KL_IO_INTERRUPTED && attempt < KL_TLS_BIO_EINTR_RETRIES)
            continue;
        if (st == KL_IO_WOULD_BLOCK)
            BIO_set_retry_read(bio);
        return -1;               /* without the retry flag: fatal */
    }
}

static long kl_bio_ctrl(BIO *bio, int cmd, long larg, void *parg)
{
    (void)bio; (void)larg; (void)parg;
    switch (cmd) {
    case BIO_CTRL_FLUSH:   /* SSL_write flushes the BIO; nothing buffered here */
        return 1;
    case BIO_CTRL_PUSH:
    case BIO_CTRL_POP:
        return 0;
    default:
        return 0;
    }
}

static int kl_bio_create(BIO *bio)
{
    BIO_set_init(bio, 1);
    BIO_set_data(bio, NULL);
    return 1;
}

static int kl_bio_destroy(BIO *bio)
{
    if (!bio)
        return 0;
    BIO_set_data(bio, NULL);
    BIO_set_init(bio, 0);
    return 1;
}

/* Build a fresh custom BIO_METHOD. The method is CONTEXT-OWNED (created in
 * ctx-create, freed in ctx-destroy) rather than a lazily-initialized process
 * global: that removes the init race entirely with NO once primitive, NO
 * libpthread, and NO OS/library #ifdef (the once APIs are not portable across the
 * OpenSSL/LibreSSL/BoringSSL family), and keeps the adapter free of mutable global
 * state. Every BIO_meth_set_*() return is checked; on any failure the partial
 * method is freed and NULL returned, so ctx-create fails cleanly. A ctx is a
 * long-lived, few-per-process object (one per server/client config), so the
 * per-ctx BIO type index from BIO_get_new_index() is not a concern. */
static BIO_METHOD *kl_bio_method_new(void)
{
    int type = BIO_get_new_index() | BIO_TYPE_SOURCE_SINK;
    BIO_METHOD *m = BIO_meth_new(type, "keel-tls-bio");
    if (!m)
        return NULL;
    if (BIO_meth_set_write(m, kl_bio_write) != 1 ||
        BIO_meth_set_read(m, kl_bio_read) != 1 ||
        BIO_meth_set_ctrl(m, kl_bio_ctrl) != 1 ||
        BIO_meth_set_create(m, kl_bio_create) != 1 ||
        BIO_meth_set_destroy(m, kl_bio_destroy) != 1) {
        BIO_meth_free(m);
        return NULL;
    }
    return m;
}

/* ── KlTls vtable implementation ─────────────────────────────────── */

static KlTlsResult tls_handshake(KlTls *self, KlSocketHandle fd)
{
    KlOpensslTls *t = (KlOpensslTls *)self;
    t->fd = fd;

    /* A failed reset() left this session in an indeterminate state; refuse to
     * handshake on it rather than risk carrying state across connections. */
    if (t->reset_failed)
        return KL_TLS_ERROR;

    /* Clear the thread-local error queue first: SSL_get_error() below only
     * classifies correctly against an empty queue, so a stale error left by
     * another session or app code on this event-loop thread cannot leak in. */
    ERR_clear_error();
    int ret = SSL_do_handshake(t->ssl);
    if (ret == 1) {
        t->handshake_done = 1;
        return KL_TLS_OK;
    }
    int err = SSL_get_error(t->ssl, ret);
    if (err == SSL_ERROR_WANT_READ)
        return KL_TLS_WANT_READ;
    if (err == SSL_ERROR_WANT_WRITE)
        return KL_TLS_WANT_WRITE;
    return KL_TLS_ERROR;
}

static kl_ssize_t tls_read(KlTls *self, KlSocketHandle fd, void *buf, size_t len)
{
    KlOpensslTls *t = (KlOpensslTls *)self;
    t->fd = fd;
    if (len == 0)
        return 0;

    /* at_eof() must describe THIS read, not a prior one; clear the sticky flag at
     * the start of every substantive read (it is re-set below only on a real EOF). */
    if (t->wfail) {
        if (t->wfail != KL_OSSL_READ_FAILED) t->eof_seen = 0;
        return -1;
    }
    t->eof_seen = 0;
    /* KlTls.read remains callable while a write is pending. OpenSSL forbids
     * underlying I/O other than that write's retry after WANT_WRITE; defer the
     * virtual read instead. WANT_READ permits SSL_read and can need it to consume
     * buffered application plaintext before the original write can continue. */
    if (t->wpend && t->wwant == SSL_ERROR_WANT_WRITE) return 0;

    /* Empty the error queue before the op (see tls_handshake). This also makes the
     * empty-error-queue truncation check below reliable: a stale error would
     * otherwise make ERR_peek_error() non-zero and misclassify a bare transport
     * EOF as a genuine protocol failure. */
    ERR_clear_error();
    int want = len > INT_MAX ? INT_MAX : (int)len;
    int ret = SSL_read(t->ssl, buf, want);
    if (ret > 0)
        return ret;

    int err = SSL_get_error(t->ssl, ret);
    if (err == SSL_ERROR_ZERO_RETURN) {
        t->eof_seen = 1;   /* clean close_notify: at_eof() reports it */
        return -1;
    }
    if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE)
        return 0;   /* retry */

    /* Even an opt-in truncated EOF is terminal to OpenSSL. Its virtual EOF
     * classification below does not permit another SSL_read/write/shutdown. */
    t->wfail = KL_OSSL_READ_FAILED;
    t->wpend = 0;
    t->wwant = 0;

    /* A transport EOF WITHOUT a close_notify is a truncation. How it surfaces
     * depends on the library version (and timing):
     *   - OpenSSL 1.1.x / LibreSSL / BoringSSL: SSL_ERROR_SYSCALL with an EMPTY
     *     error queue (SSL_read returns 0 or -1 depending on the code path).
     *   - OpenSSL 3.x: usually SSL_ERROR_SSL with reason
     *     SSL_R_UNEXPECTED_EOF_WHILE_READING, but a socket-BIO recv()==0 can also
     *     surface as SSL_ERROR_SYSCALL with an empty error queue.
     * STRICT (default): return -1 with eof_seen staying 0, so a truncated close-
     * delimited response is NOT accepted as complete. Only when allow_truncation
     * is opted in do we report at_eof() for a bare transport EOF. A real
     * close_notify goes through SSL_ERROR_ZERO_RETURN above and always sets eof_seen.
     * The empty-error-queue check keeps a genuine protocol error (which leaves an
     * error queued) on the -1/at_eof()==0 path. */
    if (t->allow_truncation) {
        if (err == SSL_ERROR_SYSCALL && ERR_peek_error() == 0) {
            t->eof_seen = 1;
            return -1;
        }
#if defined(SSL_R_UNEXPECTED_EOF_WHILE_READING)
        if (err == SSL_ERROR_SSL &&
            ERR_GET_REASON(ERR_peek_error()) == SSL_R_UNEXPECTED_EOF_WHILE_READING) {
            t->eof_seen = 1;
            return -1;
        }
#endif
    }
    return -1;   /* error (truncation under strict policy, or a genuine failure) */
}

/* at_eof: was the last read() -1 a clean TLS shutdown (close_notify/EOF)? */
static int tls_at_eof(KlTls *self)
{
    return ((KlOpensslTls *)self)->eof_seen;
}

static kl_ssize_t tls_write(KlTls *self, KlSocketHandle fd, const void *buf, size_t len)
{
    KlOpensslTls *t = (KlOpensslTls *)self;
    t->fd = fd;
    if (t->wfail)
        return -1;
    if (len == 0)
        return 0;

    if (t->wpend) {
        if (len < t->wpend) {
            /* Invalid retry: do not advance or forget the original operation.
             * -1 is terminal by KlTls; reset/destroy abandon its retained state. */
            t->wfail = KL_OSSL_WRITE_FAILED;
            return -1;
        }
        /* KlTls permits a moved same-prefix buffer with an appended tail;
         * OpenSSL's retry uses the original length and acknowledges only it. */
        len = t->wpend;
    }
    ERR_clear_error();   /* empty the error queue before the op (see tls_handshake) */
    int want = len > INT_MAX ? INT_MAX : (int)len;
    int ret = SSL_write(t->ssl, buf, want);
    if (ret > 0) {
        t->wpend = 0;
        t->wwant = 0;
        return ret;
    }

    int err = SSL_get_error(t->ssl, ret);
    if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
        if (!t->wpend) t->wpend = len;
        t->wwant = err;
        return 0;
    }
    /* Anything else is fatal: after SSL_ERROR_SYSCALL or SSL_ERROR_SSL the library documents that
     * no further I/O may be performed on the connection and SSL_shutdown must not be called
     * (SSL_get_error(3)). The remaining retryable codes (WANT_X509_LOOKUP, WANT_ASYNC,
     * WANT_ASYNC_JOB, WANT_CLIENT_HELLO_CB, WANT_RETRY_VERIFY; with BoringSSL also
     * PENDING_SESSION, PENDING_CERTIFICATE, WANT_PRIVATE_KEY_OPERATION, PENDING_TICKET,
     * EARLY_DATA_REJECTED, WANT_CERTIFICATE_VERIFY, HANDOFF, HANDBACK, WANT_RENEGOTIATE and
     * HANDSHAKE_HINTS_READY) need callbacks, modes or features this adapter never sets (session or
     * certificate callbacks, async private keys, ticket decryption callbacks, early data, handoff,
     * renegotiation, handshake hints), so they are unreachable with this configuration. The library does not enforce it for a transport failure: the record it was
     * sending stays pending, and with SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER (set, for KlDrain) a later
     * SSL_write with other bytes would flush that record and count it as written from the new
     * buffer. Latch it here, so every later write fails and shutdown sends nothing. */
    t->wfail = KL_OSSL_WRITE_FAILED;
    t->wpend = 0;
    t->wwant = 0;
    return -1;   /* error */
}

static KlTlsResult tls_shutdown(KlTls *self, KlSocketHandle fd)
{
    KlOpensslTls *t = (KlOpensslTls *)self;
    t->fd = fd;

    /* Terminal failure or an unfinished application write: do not replace its
     * retry with SSL_shutdown. Reset/destroy explicitly abandon it. */
    if (t->wfail || t->wpend) return KL_TLS_ERROR;

    ERR_clear_error();   /* empty the error queue before the op (see tls_handshake) */
    int ret = SSL_shutdown(t->ssl);
    if (ret >= 0)
        return KL_TLS_OK;   /* 0 = close_notify sent (peer's pending), 1 = done */
    int err = SSL_get_error(t->ssl, ret);
    if (err == SSL_ERROR_WANT_READ)
        return KL_TLS_WANT_READ;
    if (err == SSL_ERROR_WANT_WRITE)
        return KL_TLS_WANT_WRITE;
    return KL_TLS_OK;   /* best-effort: don't fail on shutdown errors */
}

static size_t tls_pending(KlTls *self)
{
    KlOpensslTls *t = (KlOpensslTls *)self;
    /* Report what the virtual read can yield now, not bytes hidden behind a
     * terminal failure or the underlying write-WANT_WRITE retry owner. */
    if (t->wfail || (t->wpend && t->wwant == SSL_ERROR_WANT_WRITE)) return 0;
    int p = SSL_pending(t->ssl);
    return p > 0 ? (size_t)p : 0;
}

/* Completion mode: feed received ciphertext to the engine's input ring. */
static int tls_feed_input(KlTls *self, const void *cipher, size_t len)
{
    KlOpensslTls *t = (KlOpensslTls *)self;
    if (!cipher && len != 0)
        return -1;   /* NULL buffer with a non-zero length is a caller bug */
    t->comp_mode = 1;
    if (t->in_pos > 0) {   /* compact the partially-consumed prefix */
        memmove(t->in_buf, t->in_buf + t->in_pos, t->in_len - t->in_pos);
        t->in_len -= t->in_pos;
        t->in_pos = 0;
    }
    if (len == 0)
        return 0;   /* no-op success (also the mode-enable call) */
    /* Overflow-safe cap check BEFORE the add: len > MAX - in_len ⇒ over cap. */
    if (len > KL_TLS_COMP_MAX - t->in_len)
        return -1;
    if (comp_ensure(&t->in_buf, &t->in_cap, t->in_len + len, t->alloc) < 0)
        return -1;
    memcpy(t->in_buf + t->in_len, cipher, len);
    t->in_len += len;
    return 0;
}

/* Completion mode: drain the engine's pending outgoing ciphertext. */
static kl_ssize_t tls_drain_output(KlTls *self, void *buf, size_t cap)
{
    KlOpensslTls *t = (KlOpensslTls *)self;
    if (!buf && cap != 0)
        return -1;   /* NULL buffer with a non-zero cap is a caller bug */
    if (cap == 0)
        return 0;    /* no-op success */
    size_t avail = t->out_len;
    size_t n = (avail < cap) ? avail : cap;
    if (n)
        memcpy(buf, t->out_buf, n);
    t->out_len = avail - n;
    if (t->out_len)
        memmove(t->out_buf, t->out_buf + n, t->out_len);
    return (ssize_t)n;
}

static int ssl_apply_hostname(SSL *ssl, const char *hostname);

/* A new SSL object for this session from its context: the connect or accept state, the session's
 * custom BIO (data = t; SSL owns it, freed by SSL_free) and the expected peer name, if one was set.
 * Everything else per connection (verify mode and store, ALPN, options, modes, protocol floor,
 * session id context) SSL_new copies from the SSL_CTX. NULL on failure, nothing leaked. */
static SSL *ssl_session_new(KlOpensslTls *t)
{
    ERR_clear_error();   /* the check after the state calls reads the queue */
    SSL *ssl = SSL_new(t->ctx->ssl_ctx);
    if (!ssl)
        return NULL;
    if (t->ctx->is_server)
        SSL_set_accept_state(ssl);
    else
        SSL_set_connect_state(ssl);
    /* Both return void, and on OpenSSL 3.x they allocate (the record layer): a failure there is
     * reported only through the error queue and leaves an object that SSL_set_bio would crash on. */
    if (ERR_peek_error() != 0) {
        SSL_free(ssl);
        ERR_clear_error();
        return NULL;
    }

    /* One custom BIO for both read and write; SSL takes ownership (freed by
     * SSL_free). BIO_up_ref not needed for the single-BIO case per OpenSSL docs;
     * but SSL_set_bio with the same rbio==wbio consumes exactly one ref. */
    BIO *bio = BIO_new(t->ctx->bio_method);
    if (!bio) {
        SSL_free(ssl);
        return NULL;
    }
    BIO_set_data(bio, t);
    BIO_set_init(bio, 1);
    SSL_set_bio(ssl, bio, bio);

    if (t->hostname && t->hostname[0] && ssl_apply_hostname(ssl, t->hostname) != 0) {
        SSL_free(ssl);
        return NULL;
    }
    return ssl;
}

static void tls_reset(KlTls *self)
{
    KlOpensslTls *t = (KlOpensslTls *)self;
    /* The next connection gets a fresh SSL object, not the old one through SSL_clear. SSL_clear
     * keeps the SSL_SESSION of a connection that ended with a clean shutdown (close_notify sent),
     * and an OpenSSL 3.0 server (fixed upstream in 3.0.17, 3.2.5, 3.3.4, 3.4.2 and 3.5.1, never in
     * 3.1) then takes that kept session as resumed by the next TLS 1.3 ClientHello that offers no
     * PSK: its ServerHello carries a pre_shared_key extension the client never asked for, and the
     * client aborts the handshake. A client SSL kept the same way offers the old session to the
     * next server. SSL_clear(3) also advises against reusing an object for another peer.
     * reset() is void: when no fresh object can be made, the old one is cleared, kept, and the
     * next handshake refused (reset_failed); a later reset that succeeds lifts that. */
    SSL *fresh = ssl_session_new(t);
    if (fresh) {
        SSL_free(t->ssl);   /* frees the old BIO too */
        t->ssl = fresh;
        t->reset_failed = 0;
    } else {
        (void)SSL_clear(t->ssl);
        t->reset_failed = 1;
    }
    t->handshake_done = 0;
    t->eof_seen = 0;
    t->wfail = KL_OSSL_IO_HEALTHY;
    t->wpend = 0;
    t->wwant = 0;
    t->fd = KL_INVALID_SOCKET;
    /* Drop buffered ciphertext; keep transport mode + allocated rings. */
    t->in_len = t->in_pos = t->out_len = 0;
    /* Invalidate any previously-returned peer-cert DER (contract: valid only
     * until reset()); keep the buffer allocated for reuse. */
    t->der_len = 0;
    t->alpn[0] = '\0';
}

static void tls_destroy(KlTls *self)
{
    KlOpensslTls *t = (KlOpensslTls *)self;
    if (t->ssl)
        SSL_free(t->ssl);   /* frees the attached BIO too (SSL_set_bio ownership) */
    kl_free(t->alloc, t->in_buf, t->in_cap);
    kl_free(t->alloc, t->out_buf, t->out_cap);
    kl_free(t->alloc, t->der_buf, t->der_cap);
    kl_free(t->alloc, t->hostname, t->hostname_cap);
    kl_free(t->alloc, t, sizeof(*t));
}

static const char *tls_alpn_protocol(KlTls *self)
{
    KlOpensslTls *t = (KlOpensslTls *)self;
    if (!t->handshake_done)
        return NULL;
    const unsigned char *proto = NULL;
    unsigned int plen = 0;
    SSL_get0_alpn_selected(t->ssl, &proto, &plen);
    if (!proto || plen == 0)
        return NULL;
    /* Return a NUL-terminated copy in this SESSION's own buffer (not a shared
     * thread-local), so a second session on the same thread never clobbers it.
     * ALPN names are <= 255 bytes by the wire format. */
    unsigned int n = plen < sizeof(t->alpn) - 1 ? plen : (unsigned int)sizeof(t->alpn) - 1;
    memcpy(t->alpn, proto, n);
    t->alpn[n] = '\0';
    return t->alpn;
}

/* ── mTLS peer-certificate extraction ────────────────────────────── */

/*
 * Textual certificate identities (CN, DNS SAN) reach application authorization
 * code as C strings, so they must be canonicalized before exposure. A value like
 * "trusted-user\0attacker" would otherwise compare equal to "trusted-user" under
 * strcmp() and read that way in logs: a spoofing vector. We therefore FAIL CLOSED:
 * a field carrying an embedded NUL or a control character is omitted (left empty /
 * dropped) rather than truncated or sanitized in place. The DER certificate and its
 * SHA-256 fingerprint remain the canonical identity for exact matching.
 */

/* True if [p,p+len) is safe to surface as a textual identity: no NUL, no C0
 * control char, no DEL. Multi-byte UTF-8 (bytes >= 0x80) is allowed. */
static int identity_bytes_safe(const unsigned char *p, size_t len)
{
    for (size_t i = 0; i < len; i++)
        if (p[i] < 0x20 || p[i] == 0x7f)
            return 0;
    return 1;
}

/* True if [p,p+len) is a syntactically plausible DNS name: non-empty and made of
 * LDH characters plus '.', '_', and a '*' wildcard. This rejects embedded NUL /
 * control chars AND any byte (notably ',') that would make the comma-joined SAN
 * list ambiguous, so no escaping of the joined representation is required. */
static int dns_san_bytes_safe(const unsigned char *p, size_t len)
{
    if (len == 0)
        return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = p[i];
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') ||
                 c == '-' || c == '.' || c == '_' || c == '*';
        if (!ok)
            return 0;
    }
    return 1;
}

/* Index of the next commonName attribute after `lastpos`, or -1. OpenSSL 3.0+
 * takes the name as const. OpenSSL before 3.0 declares the parameter non-const
 * although it only reads the name, and LibreSSL/BoringSSL declarations differ
 * across releases, so those builds pass it through a read-only cast. */
static int x509_name_cn_index(const X509_NAME *name, int lastpos)
{
#if defined(OPENSSL_IS_BORINGSSL) || defined(LIBRESSL_VERSION_NUMBER) || \
    (defined(OPENSSL_VERSION_NUMBER) && OPENSSL_VERSION_NUMBER < 0x30000000L)
    return X509_NAME_get_index_by_NID((X509_NAME *)name, NID_commonName, lastpos);
#else
    return X509_NAME_get_index_by_NID(name, NID_commonName, lastpos);
#endif
}

/* Byte length of an ASN1_STRING. OpenSSL 4.1 replaces the int-returning
 * ASN1_STRING_length() with the size_t ASN1_STRING_get_length(), which reports
 * the same stored length (a negative one as 0); every other version keeps the
 * int form, mapped the same way here. Callers reject a 0 length. */
static size_t asn1_string_len(const ASN1_STRING *s)
{
#if !defined(OPENSSL_IS_BORINGSSL) && !defined(LIBRESSL_VERSION_NUMBER) && \
    defined(OPENSSL_VERSION_NUMBER) && OPENSSL_VERSION_NUMBER >= 0x40100000L
    return ASN1_STRING_get_length(s);
#else
    int n = ASN1_STRING_length(s);
    return n > 0 ? (size_t)n : 0u;
#endif
}

/* Copy the CN of an X509_NAME into a NUL-terminated buffer. Fail closed (buffer
 * left empty) when the CN could yield an ambiguous or spoofable identity; see the
 * canonicalization note above: an embedded NUL/control char, a value that would
 * not fit (truncation is itself ambiguous), or more than one CN attribute (which
 * one is authoritative is undefined). */
static void x509_name_cn(const X509_NAME *name, char *out, size_t outlen)
{
    if (outlen == 0)
        return;
    out[0] = '\0';
    if (!name)
        return;
    int idx = x509_name_cn_index(name, -1);
    if (idx < 0)
        return;
    /* Multiple CN attributes → ambiguous; omit rather than pick the first. */
    if (x509_name_cn_index(name, idx) >= 0)
        return;
    const X509_NAME_ENTRY *e = X509_NAME_get_entry(name, idx);
    if (!e)
        return;
    const ASN1_STRING *s = X509_NAME_ENTRY_get_data(e);
    if (!s)
        return;
    unsigned char *utf8 = NULL;
    int len = ASN1_STRING_to_UTF8(&utf8, s);
    if (len < 0 || !utf8)
        return;
    /* Fail closed: omit an identity that could spoof a strcmp() authorization,
     * or one that would be truncated (two long CNs sharing a prefix must not
     * collapse to the same exposed string, and a cut UTF-8 tail is invalid). */
    if (!identity_bytes_safe(utf8, (size_t)len) || (size_t)len >= outlen) {
        OPENSSL_free(utf8);
        return;
    }
    memcpy(out, utf8, (size_t)len);
    out[len] = '\0';
    OPENSSL_free(utf8);
}

/* Render the subjectAltName GENERAL_NAMES as a comma-separated "DNS:x,IP:y". */
static void x509_extract_san(X509 *crt, char *out, size_t outlen)
{
    if (outlen == 0)
        return;
    out[0] = '\0';
    GENERAL_NAMES *sans = X509_get_ext_d2i(crt, NID_subject_alt_name, NULL, NULL);
    if (!sans)
        return;

    size_t off = 0;
    int count = sk_GENERAL_NAME_num(sans);
    for (int i = 0; i < count; i++) {
        GENERAL_NAME *gn = sk_GENERAL_NAME_value(sans, i);
        if (!gn)
            continue;
        /* Sized to hold "DNS:" + a maximum-length (253-byte) DNS name + NUL. */
        char item[sizeof("DNS:") + 253];
        item[0] = '\0';

        if (gn->type == GEN_DNS) {
            const unsigned char *dns = ASN1_STRING_get0_data(gn->d.dNSName);
            size_t dl = asn1_string_len(gn->d.dNSName);
            /* Omit (don't truncate) a malformed or over-long DNS SAN; surfacing a
             * partial/ambiguous name would defeat the canonicalization guarantee. */
            if (!dns_san_bytes_safe(dns, dl) || dl > sizeof(item) - 5)
                continue;
            memcpy(item, "DNS:", 4);
            memcpy(item + 4, dns, dl);
            item[4 + dl] = '\0';
        } else if (gn->type == GEN_IPADD) {
            const unsigned char *ip = ASN1_STRING_get0_data(gn->d.iPAddress);
            size_t iplen = asn1_string_len(gn->d.iPAddress);
            char ipstr[INET6_ADDRSTRLEN];
            if (iplen == 4 && inet_ntop(AF_INET, ip, ipstr, sizeof(ipstr)))
                snprintf(item, sizeof(item), "IP:%s", ipstr);
            else if (iplen == 16 && inet_ntop(AF_INET6, ip, ipstr, sizeof(ipstr)))
                snprintf(item, sizeof(item), "IP:%s", ipstr);
            else
                continue;
        } else {
            continue;   /* rfc822Name, URI, etc.: not surfaced */
        }

        size_t ilen = strlen(item);
        if (off + ilen + (off ? 1u : 0u) >= outlen)
            break;
        if (off)
            out[off++] = ',';
        memcpy(out + off, item, ilen);
        off += ilen;
        out[off] = '\0';
    }
    GENERAL_NAMES_free(sans);
}

/* Convert an ASN1_TIME to a Unix timestamp. BoringSSL does not provide
 * ASN1_TIME_to_tm; it offers ASN1_TIME_to_time_t (a direct Unix seconds
 * conversion) instead. OpenSSL (1.1.1+) and LibreSSL use ASN1_TIME_to_tm plus a
 * TZ-free timegm-style conversion (Howard Hinnant's days-from-civil), avoiding a
 * dependency on the non-portable timegm(). */
static int64_t asn1_time_to_unix(const ASN1_TIME *at)
{
    if (!at)
        return 0;
#if defined(OPENSSL_IS_BORINGSSL)
    time_t tt = 0;
    if (ASN1_TIME_to_time_t(at, &tt) != 1)
        return 0;
    return (int64_t)tt;
#else
    struct tm tm;
    memset(&tm, 0, sizeof(tm));
    if (ASN1_TIME_to_tm(at, &tm) != 1)
        return 0;
    int64_t y = tm.tm_year + 1900;
    int m = tm.tm_mon + 1, d = tm.tm_mday;
    y -= (m <= 2);
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = era * 146097 + doe - 719468;
    return days * 86400 + (int64_t)tm.tm_hour * 3600 +
           (int64_t)tm.tm_min * 60 + tm.tm_sec;
#endif
}

/* Lowercase hex of a SHA-256 digest into KlPeerCert.fingerprint_sha256 (65 bytes, NUL-terminated). */
static void peer_cert_fingerprint_hex(const unsigned char hash[SHA256_DIGEST_LENGTH],
                                      char hex_out[SHA256_DIGEST_LENGTH * 2 + 1])
{
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < SHA256_DIGEST_LENGTH; i++) {
        hex_out[i * 2]     = hex[hash[i] >> 4];
        hex_out[i * 2 + 1] = hex[hash[i] & 0x0F];
    }
    hex_out[SHA256_DIGEST_LENGTH * 2] = '\0';
}

static int tls_peer_cert(KlTls *self, KlPeerCert *out)
{
    KlOpensslTls *t = (KlOpensslTls *)self;
    if (!out || !t->handshake_done)
        return -1;

    /* SSL_get1_peer_certificate is the OpenSSL 3.0 rename; OpenSSL 1.1.x, BoringSSL,
     * and LibreSSL keep the historical SSL_get_peer_certificate (all return a +1 ref
     * we must X509_free). Cover the whole OpenSSL API family. */
#if defined(OPENSSL_IS_BORINGSSL) || defined(LIBRESSL_VERSION_NUMBER) || \
    (defined(OPENSSL_VERSION_NUMBER) && OPENSSL_VERSION_NUMBER < 0x30000000L)
    X509 *crt = SSL_get_peer_certificate(t->ssl);
#else
    X509 *crt = SSL_get1_peer_certificate(t->ssl);
#endif
    if (!crt)
        return -1;   /* no client certificate presented */

    /* A DER this session already handed out stays where it is, with the same bytes, until the
     * next reset()/destroy() (the KlPeerCert contract), so a repeat call reuses it and never
     * resizes or rewrites the buffer. The peer's certificate can differ from that DER only after
     * a TLS 1.2 renegotiation; such a call is refused (-1), rather than describe a certificate the
     * returned DER is not. */
    if (t->der_len > 0) {
        unsigned char md[EVP_MAX_MD_SIZE];
        unsigned int md_len = 0;
        if (X509_digest(crt, EVP_sha256(), md, &md_len) != 1 ||
            md_len != SHA256_DIGEST_LENGTH ||
            memcmp(md, t->der_sha256, SHA256_DIGEST_LENGTH) != 0) {
            X509_free(crt);
            return -1;
        }
    }

    memset(out, 0, sizeof(*out));
    /* verified == 1 must mean the chain was actually checked AND passed. With
     * SSL_VERIFY_NONE (e.g. an insecure client ctx) SSL_get_verify_result() still
     * returns X509_V_OK (it reports the stored result, not that verification ran),
     * so require SSL_VERIFY_PEER to be in effect too. Otherwise report unverified. */
    out->verified = ((SSL_get_verify_mode(t->ssl) & SSL_VERIFY_PEER) != 0 &&
                     SSL_get_verify_result(t->ssl) == X509_V_OK) ? 1 : 0;
    x509_name_cn(X509_get_subject_name(crt), out->subject_cn, sizeof(out->subject_cn));
    x509_name_cn(X509_get_issuer_name(crt), out->issuer_cn, sizeof(out->issuer_cn));
    x509_extract_san(crt, out->san, sizeof(out->san));

    /* DER + SHA-256 fingerprint. Stash the DER in THIS session's own buffer (not a
     * shared thread-local) so `der` stays valid until this session's next
     * reset()/destroy() per the KlPeerCert contract; a second session on the same
     * thread never clobbers it. Filled once per handshake: a repeat call (checked
     * above to be the same certificate) publishes the stored DER as it is. */
    int der_len = 0;
    if (t->der_len > 0) {
        peer_cert_fingerprint_hex(t->der_sha256, out->fingerprint_sha256);
        out->der = t->der_buf;
        out->der_len = t->der_len;
    } else {
        der_len = i2d_X509(crt, NULL);
    }
    if (der_len > 0) {
        if ((size_t)der_len > t->der_cap) {
            unsigned char *nb = kl_realloc(t->alloc, t->der_buf, t->der_cap,
                                           (size_t)der_len);
            if (nb) {
                t->der_buf = nb;
                t->der_cap = (size_t)der_len;
            }
        }
        if (t->der_buf && (size_t)der_len <= t->der_cap) {
            /* Serialize into our buffer. Check THIS i2d_X509 too: only publish
             * out->der / der_len / fingerprint once the DER is actually written,
             * so a failed second call never exposes a partial/stale buffer. */
            unsigned char *p = t->der_buf;
            int wrote = i2d_X509(crt, &p);
            if (wrote > 0) {
                t->der_len = (size_t)wrote;
                SHA256(t->der_buf, (size_t)wrote, t->der_sha256);
                peer_cert_fingerprint_hex(t->der_sha256, out->fingerprint_sha256);
                out->der = t->der_buf;
                out->der_len = (size_t)wrote;
            }
        }
    }

    out->not_before = asn1_time_to_unix(X509_get0_notBefore(crt));
    out->not_after  = asn1_time_to_unix(X509_get0_notAfter(crt));

    X509_free(crt);
    return 0;
}

/* KlTls.set_socket_provider: framework wires the connection's provider here
 * before the handshake so the socket-BIO matches the connection's stack. */
static void tls_set_socket_provider(KlTls *self, const struct KlSocketProvider *sp)
{
    ((KlOpensslTls *)self)->sp = (const KlSocketProvider *)sp;
}

/* ── Factory ─────────────────────────────────────────────────────── */

KlTls *kl_tls_openssl_create(KlTlsCtx *ctx, KlAllocator *alloc)
{
    if (!ctx || !alloc)
        return NULL;

    KlOpensslCtx *octx = (KlOpensslCtx *)ctx;

    BIO_METHOD *meth = octx->bio_method;   /* ctx-owned; created at ctx-create */
    if (!meth)
        return NULL;

    KlOpensslTls *t = kl_malloc(alloc, sizeof(*t));
    if (!t)
        return NULL;

    memset(t, 0, sizeof(*t));
    t->alloc = alloc;
    t->ctx = octx;
    t->fd = KL_INVALID_SOCKET;
    t->sp = octx->sp;   /* inherit the ctx's socket provider (NULL = host) */
    t->allow_truncation = octx->allow_truncation;   /* inherit strict-EOF policy */

    t->base.handshake     = tls_handshake;
    t->base.read          = tls_read;
    t->base.write         = tls_write;
    t->base.shutdown      = tls_shutdown;
    t->base.pending       = tls_pending;
    t->base.reset         = tls_reset;
    t->base.destroy       = tls_destroy;
    t->base.alpn_protocol = tls_alpn_protocol;
    t->base.set_hostname  = kl_tls_openssl_set_hostname;
    t->base.peer_cert     = tls_peer_cert;
    t->base.feed_input    = tls_feed_input;
    t->base.drain_output  = tls_drain_output;
    t->base.set_socket_provider = tls_set_socket_provider;
    t->base.at_eof        = tls_at_eof;

    t->comp_mode = 0;

    t->ssl = ssl_session_new(t);
    if (!t->ssl) {
        kl_free(alloc, t, sizeof(*t));
        return NULL;
    }

    return &t->base;
}

/* ── Hostname for SNI + verification (client mode) ───────────────── */

/* Is `s` a numeric IPv4 or IPv6 literal? inet_pton (via the socket seam) is the
 * authoritative test; no ambiguous digit/dot heuristics. */
static int hostname_is_ip_literal(const char *s)
{
    unsigned char v4[4];
    unsigned char v6[16];
    if (inet_pton(AF_INET, s, v4) == 1)
        return 1;
    if (inet_pton(AF_INET6, s, v6) == 1)
        return 1;
    return 0;
}

/* Set the expected peer name on one SSL object: SNI + verification (see below). */
static int ssl_apply_hostname(SSL *ssl, const char *hostname)
{
    if (hostname_is_ip_literal(hostname)) {
        /* Numeric IP literal: RFC 6066 forbids an IP in the SNI server_name, so
         * DON'T set SNI. Verify against iPAddress SANs via the IP param:
         * SSL_set1_host does DNS-name matching only and won't match IP SANs on
         * all versions. */
        X509_VERIFY_PARAM *vp = SSL_get0_param(ssl);
        if (!vp || X509_VERIFY_PARAM_set1_ip_asc(vp, hostname) != 1)
            return -1;
        return 0;
    }

    /* DNS name: SNI server_name extension. */
    if (SSL_set_tlsext_host_name(ssl, hostname) != 1)
        return -1;

    /* Enable hostname verification against the peer cert. Harmless when the ctx
     * is verify-none (no chain is checked, so the host param is simply unused).
     * Setting the expected DNS name on the session's verify param both replaces
     * any previous name and turns on the check. SSL_set1_dnsname (the OpenSSL 4
     * replacement for the deprecated SSL_set1_host) is exactly this call, and
     * SSL_set1_host makes it for a name that is not an IP literal (this branch
     * only); the param call is available on every supported library. The length
     * is explicit: OpenSSL reads 0 as "use strlen", BoringSSL as an empty name. */
    X509_VERIFY_PARAM *vp = SSL_get0_param(ssl);
    if (!vp || X509_VERIFY_PARAM_set1_host(vp, hostname, strlen(hostname)) != 1)
        return -1;

    return 0;
}

int kl_tls_openssl_set_hostname(KlTls *tls, const char *hostname)
{
    if (!tls || !hostname)
        return -1;
    KlOpensslTls *t = (KlOpensslTls *)tls;

    /* The name is kept for the fresh SSL objects reset() makes (it replaces any earlier one). Its
     * storage is grown first, so a failed allocation leaves the session's SSL unchanged; the copy
     * is written only once the name is applied. */
    size_t n = strlen(hostname);
    if (n >= SIZE_MAX / 2)
        return -1;
    n += 1;
    if (n > t->hostname_cap) {
        char *nb = kl_realloc(t->alloc, t->hostname, t->hostname_cap, n);
        if (!nb)
            return -1;
        if (!t->hostname)
            nb[0] = '\0';   /* still no name: the stored one is empty until the write below */
        t->hostname = nb;
        t->hostname_cap = n;
    }

    if (ssl_apply_hostname(t->ssl, hostname) != 0)
        return -1;
    memcpy(t->hostname, hostname, n);
    return 0;
}

/* ── ALPN ────────────────────────────────────────────────────────── */

/* Server ALPN select callback: pick the server's first candidate that the
 * client also offered (server preference). `arg` is the KlOpensslCtx. */
static int alpn_select_cb(SSL *ssl, const unsigned char **out, unsigned char *outlen,
                          const unsigned char *in, unsigned int inlen, void *arg)
{
    (void)ssl;
    KlOpensslCtx *ctx = (KlOpensslCtx *)arg;
    /* Walk our (server) candidate list; for each, scan the client's offered
     * list for a match. First server hit wins. */
    const unsigned char *srv = ctx->alpn_wire;
    size_t srv_end = ctx->alpn_wire_len;
    for (size_t i = 0; i < srv_end; ) {
        unsigned char slen = srv[i];
        const unsigned char *sname = &srv[i + 1];
        for (unsigned int j = 0; j + 1 <= inlen; ) {
            unsigned char clen = in[j];
            if (j + 1 + clen > inlen)
                break;
            const unsigned char *cname = &in[j + 1];
            if (clen == slen && memcmp(sname, cname, slen) == 0) {
                *out = sname;
                *outlen = slen;
                return SSL_TLSEXT_ERR_OK;
            }
            j += 1 + clen;
        }
        i += 1 + slen;
    }
    return SSL_TLSEXT_ERR_NOACK;   /* no overlap: proceed without ALPN */
}

int kl_tls_openssl_ctx_set_alpn(KlTlsCtx *c, const char **protos)
{
    KlOpensslCtx *ctx = (KlOpensslCtx *)c;
    if (!ctx || !protos)
        return -1;

    /* Build the len-prefixed wire list into ctx-owned storage. */
    size_t off = 0;
    for (int i = 0; protos[i]; i++) {
        size_t l = strlen(protos[i]);
        if (l == 0 || l > 255)
            return -1;
        if (off + 1 + l > sizeof(ctx->alpn_wire))
            return -1;
        ctx->alpn_wire[off++] = (unsigned char)l;
        memcpy(ctx->alpn_wire + off, protos[i], l);
        off += l;
    }
    ctx->alpn_wire_len = off;

    if (ctx->is_server) {
        SSL_CTX_set_alpn_select_cb(ctx->ssl_ctx, alpn_select_cb, ctx);
        return 0;
    }
    /* Client: OpenSSL copies the wire list. Returns 0 on success (note the
     * inverted convention of this one OpenSSL call). */
    return SSL_CTX_set_alpn_protos(ctx->ssl_ctx, ctx->alpn_wire,
                                   (unsigned int)ctx->alpn_wire_len) == 0 ? 0 : -1;
}

int kl_tls_openssl_ctx_set_socket_provider(KlTlsCtx *c, const struct KlSocketProvider *sp)
{
    KlOpensslCtx *ctx = (KlOpensslCtx *)c;
    if (!ctx)
        return -1;
    ctx->sp = (const KlSocketProvider *)sp;
    return 0;
}

int kl_tls_openssl_ctx_set_allow_truncation(KlTlsCtx *c, int allow)
{
    KlOpensslCtx *ctx = (KlOpensslCtx *)c;
    if (!ctx)
        return -1;
    ctx->allow_truncation = allow ? 1 : 0;
    return 0;
}

/* ── Helper: read entire file into buffer ────────────────────────── */

static unsigned char *read_file(const char *path, size_t *out_len, KlAllocator *alloc)
{
    if (!path || !out_len)
        return NULL;
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long len = ftell(f);
    if (len < 0 || len > 1024 * 1024) { fclose(f); return NULL; }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    unsigned char *buf = kl_malloc(alloc, (size_t)len + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t nread = fread(buf, 1, (size_t)len, f);
    fclose(f);
    if (nread != (size_t)len) {
        kl_free(alloc, buf, (size_t)len + 1);
        return NULL;
    }
    buf[nread] = '\0';
    *out_len = nread;
    return buf;
}

/* ── Cert/key/CA loading from PEM buffers ────────────────────────── */

/* Safe wrapper around BIO_new_mem_buf: BIO_new_mem_buf takes an `int` length, so
 * reject anything that would narrow badly BEFORE the cast: empty/NULL buffers and
 * lengths that overflow int. Returns NULL on bad args (callers then fail cleanly). */
static BIO *bio_new_mem_checked(const void *buf, size_t len)
{
    if (len == 0 || len > INT_MAX)
        return NULL;
    if (!buf)
        return NULL;
    return BIO_new_mem_buf(buf, (int)len);
}

/* Load a PEM certificate chain into ssl_ctx (leaf + intermediates). */
static int load_cert_chain_pem(SSL_CTX *sc, const unsigned char *pem, size_t len)
{
    BIO *bio = bio_new_mem_checked(pem, len);
    if (!bio)
        return -1;
    int rc = -1;
    X509 *leaf = PEM_read_bio_X509(bio, NULL, NULL, NULL);
    if (!leaf)
        goto out;
    if (SSL_CTX_use_certificate(sc, leaf) != 1) {
        X509_free(leaf);
        goto out;
    }
    X509_free(leaf);
    /* Any following certs are chain (intermediates). */
    SSL_CTX_clear_chain_certs(sc);
    X509 *ca;
    while ((ca = PEM_read_bio_X509(bio, NULL, NULL, NULL)) != NULL) {
        if (SSL_CTX_add0_chain_cert(sc, ca) != 1) {   /* takes ownership on success */
            X509_free(ca);
            goto out;
        }
    }
    ERR_clear_error();   /* the terminating PEM_read failure is expected EOF */
    rc = 0;
out:
    BIO_free(bio);
    return rc;
}

static int load_private_key_pem(SSL_CTX *sc, const unsigned char *pem, size_t len)
{
    BIO *bio = bio_new_mem_checked(pem, len);
    if (!bio)
        return -1;
    EVP_PKEY *pk = PEM_read_bio_PrivateKey(bio, NULL, NULL, NULL);
    BIO_free(bio);
    if (!pk)
        return -1;
    int rc = (SSL_CTX_use_PrivateKey(sc, pk) == 1 &&
              SSL_CTX_check_private_key(sc) == 1) ? 0 : -1;
    EVP_PKEY_free(pk);
    return rc;
}

/* Load PEM CA(s) into the ctx's trust store (for verifying the peer). */
static int load_ca_store_pem(SSL_CTX *sc, const unsigned char *pem, size_t len)
{
    X509_STORE *store = SSL_CTX_get_cert_store(sc);
    if (!store)
        return -1;
    BIO *bio = bio_new_mem_checked(pem, len);
    if (!bio)
        return -1;
    int added = 0, rc = -1;
    X509 *ca;
    while ((ca = PEM_read_bio_X509(bio, NULL, NULL, NULL)) != NULL) {
        if (X509_STORE_add_cert(store, ca) == 1)
            added++;
        X509_free(ca);
    }
    ERR_clear_error();
    BIO_free(bio);
    if (added > 0)
        rc = 0;
    return rc;
}

/* For a server doing mTLS, also advertise the acceptable client-CA names. */
static void load_client_ca_names(SSL_CTX *sc, const unsigned char *pem, size_t len)
{
    BIO *bio = bio_new_mem_checked(pem, len);
    if (!bio)
        return;
    X509 *ca;
    while ((ca = PEM_read_bio_X509(bio, NULL, NULL, NULL)) != NULL) {
        const X509_NAME *nm = X509_get_subject_name(ca);
        if (nm)
            SSL_CTX_add_client_CA(sc, ca);   /* copies the name */
        X509_free(ca);
    }
    ERR_clear_error();
    BIO_free(bio);
}

/* ── Server context creation ─────────────────────────────────────── */

static KlTlsCtx *server_ctx_from_mem(const unsigned char *cert_buf, size_t cert_len,
                                     const unsigned char *key_buf, size_t key_len,
                                     const unsigned char *ca_buf, size_t ca_len,
                                     KlMtlsMode client_auth, KlAllocator *alloc)
{
    if (!cert_buf || !key_buf || !alloc)
        return NULL;

    /* Validate the mTLS mode + CA arguments before touching OpenSSL. */
    if (client_auth != KL_MTLS_NONE &&
        client_auth != KL_MTLS_OPTIONAL &&
        client_auth != KL_MTLS_REQUIRED)
        return NULL;   /* out-of-range mode */
    /* ca_buf/ca_len must agree (both present or both absent). */
    if ((ca_buf == NULL) != (ca_len == 0))
        return NULL;
    /* OPTIONAL / REQUIRED client auth is meaningless without a CA to verify. */
    if ((client_auth == KL_MTLS_OPTIONAL || client_auth == KL_MTLS_REQUIRED) &&
        (ca_buf == NULL || ca_len == 0))
        return NULL;

    KlOpensslCtx *ctx = kl_malloc(alloc, sizeof(*ctx));
    if (!ctx)
        return NULL;
    memset(ctx, 0, sizeof(*ctx));
    ctx->alloc = alloc;
    ctx->is_server = 1;

    ctx->ssl_ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx->ssl_ctx)
        goto fail;
    /* A write that would block is retried by KlDrain from its own buffer (a moved pointer, the same
     * bytes first): allow it, or OpenSSL fails the retry with BAD_WRITE_RETRY. */
    SSL_CTX_set_mode(ctx->ssl_ctx, SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    /* Required for session resumption once peer verification is on (mTLS): without it OpenSSL
     * rejects any resumed session with a fatal SESSION_ID_CONTEXT_UNINITIALIZED. */
    if (SSL_CTX_set_session_id_context(ctx->ssl_ctx, (const unsigned char *)"keel", 4) != 1)
        goto fail;
    ctx->bio_method = kl_bio_method_new();   /* ctx-owned; freed in ctx_destroy/fail */
    if (!ctx->bio_method)
        goto fail;

    /* Enforce TLS 1.2 minimum. A security setting must not silently fail to apply. */
    if (SSL_CTX_set_min_proto_version(ctx->ssl_ctx, TLS1_2_VERSION) != 1)
        goto fail;

    if (load_cert_chain_pem(ctx->ssl_ctx, cert_buf, cert_len) != 0)
        goto fail;
    if (load_private_key_pem(ctx->ssl_ctx, key_buf, key_len) != 0)
        goto fail;

    if (ca_buf && ca_len) {
        if (load_ca_store_pem(ctx->ssl_ctx, ca_buf, ca_len) != 0)
            goto fail;
        load_client_ca_names(ctx->ssl_ctx, ca_buf, ca_len);
    }

    switch (client_auth) {
    case KL_MTLS_OPTIONAL:
        SSL_CTX_set_verify(ctx->ssl_ctx, SSL_VERIFY_PEER, NULL);
        break;
    case KL_MTLS_REQUIRED:
        SSL_CTX_set_verify(ctx->ssl_ctx,
                           SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, NULL);
        break;
    default:
        SSL_CTX_set_verify(ctx->ssl_ctx, SSL_VERIFY_NONE, NULL);
        break;
    }

    return (KlTlsCtx *)ctx;

fail:
    if (ctx->bio_method)
        BIO_meth_free(ctx->bio_method);
    if (ctx->ssl_ctx)
        SSL_CTX_free(ctx->ssl_ctx);
    kl_free(alloc, ctx, sizeof(*ctx));
    return NULL;
}

KlTlsCtx *kl_tls_openssl_ctx_create(const char *cert_path, const char *key_path,
                                    const char *ca_path, KlMtlsMode client_auth,
                                    KlAllocator *alloc)
{
    if (!cert_path || !key_path || !alloc)
        return NULL;

    size_t cert_len = 0, key_len = 0, ca_len = 0;
    unsigned char *cert_buf = read_file(cert_path, &cert_len, alloc);
    if (!cert_buf)
        return NULL;
    unsigned char *key_buf = read_file(key_path, &key_len, alloc);
    if (!key_buf) {
        kl_free(alloc, cert_buf, cert_len + 1);
        return NULL;
    }
    unsigned char *ca_buf = NULL;
    if (ca_path) {
        ca_buf = read_file(ca_path, &ca_len, alloc);
        if (!ca_buf) {
            kl_secure_zero(key_buf, key_len);
            kl_free(alloc, key_buf, key_len + 1);
            kl_free(alloc, cert_buf, cert_len + 1);
            return NULL;
        }
    }

    KlTlsCtx *ctx = server_ctx_from_mem(cert_buf, cert_len, key_buf, key_len,
                                        ca_buf, ca_len, client_auth, alloc);

    kl_free(alloc, cert_buf, cert_len + 1);
    kl_secure_zero(key_buf, key_len);
    kl_free(alloc, key_buf, key_len + 1);
    if (ca_buf)
        kl_free(alloc, ca_buf, ca_len + 1);
    return ctx;
}

KlTlsCtx *kl_tls_openssl_ctx_create_from_buf(const unsigned char *cert_buf, size_t cert_len,
                                             const unsigned char *key_buf, size_t key_len,
                                             const unsigned char *ca_buf, size_t ca_len,
                                             KlMtlsMode client_auth, KlAllocator *alloc)
{
    return server_ctx_from_mem(cert_buf, cert_len, key_buf, key_len,
                               ca_buf, ca_len, client_auth, alloc);
}

/* ── Client context creation ─────────────────────────────────────── */

/* Create a client ctx. Verification policy:
 *   insecure != 0            → SSL_VERIFY_NONE (explicit opt-out).
 *   ca_buf/ca_len provided   → load that CA bundle + SSL_VERIFY_PEER.
 *   ca_buf == NULL (secure)  → system default trust store + SSL_VERIFY_PEER. */
static KlTlsCtx *client_ctx_create_from_mem(const unsigned char *ca_buf, size_t ca_len,
                                            int insecure, KlAllocator *alloc)
{
    if (!alloc)
        return NULL;

    KlOpensslCtx *ctx = kl_malloc(alloc, sizeof(*ctx));
    if (!ctx)
        return NULL;
    memset(ctx, 0, sizeof(*ctx));
    ctx->alloc = alloc;
    ctx->is_server = 0;

    ctx->ssl_ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx->ssl_ctx)
        goto fail;
    SSL_CTX_set_mode(ctx->ssl_ctx, SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);   /* as on the server */
    ctx->bio_method = kl_bio_method_new();   /* ctx-owned; freed in ctx_destroy/fail */
    if (!ctx->bio_method)
        goto fail;

    /* Enforce TLS 1.2 minimum. A security setting must not silently fail to apply. */
    if (SSL_CTX_set_min_proto_version(ctx->ssl_ctx, TLS1_2_VERSION) != 1)
        goto fail;

    if (insecure) {
        /* WARNING: verify-none, encrypted but MITM-vulnerable. Explicit opt-in
         * via kl_tls_openssl_client_ctx_create_insecure(). */
        SSL_CTX_set_verify(ctx->ssl_ctx, SSL_VERIFY_NONE, NULL);
    } else if (ca_buf && ca_len > 0) {
        /* Verify against the caller-supplied CA bundle. */
        if (load_ca_store_pem(ctx->ssl_ctx, ca_buf, ca_len) != 0)
            goto fail;
        SSL_CTX_set_verify(ctx->ssl_ctx, SSL_VERIFY_PEER, NULL);
    } else {
        /* Secure default: verify against the system trust store. */
        if (SSL_CTX_set_default_verify_paths(ctx->ssl_ctx) != 1)
            goto fail;
        SSL_CTX_set_verify(ctx->ssl_ctx, SSL_VERIFY_PEER, NULL);
    }

    return (KlTlsCtx *)ctx;

fail:
    if (ctx->bio_method)
        BIO_meth_free(ctx->bio_method);
    if (ctx->ssl_ctx)
        SSL_CTX_free(ctx->ssl_ctx);
    kl_free(alloc, ctx, sizeof(*ctx));
    return NULL;
}

KlTlsCtx *kl_tls_openssl_client_ctx_create(const char *ca_path, KlAllocator *alloc)
{
    if (!alloc)
        return NULL;
    if (!ca_path)   /* system default trust store, still verifying */
        return client_ctx_create_from_mem(NULL, 0, 0, alloc);

    size_t ca_len = 0;
    unsigned char *ca_buf = read_file(ca_path, &ca_len, alloc);
    if (!ca_buf)
        return NULL;
    KlTlsCtx *ctx = client_ctx_create_from_mem(ca_buf, ca_len, 0, alloc);
    kl_free(alloc, ca_buf, ca_len + 1);
    return ctx;
}

KlTlsCtx *kl_tls_openssl_client_ctx_create_from_buf(const unsigned char *ca_buf,
                                                    size_t ca_len, KlAllocator *alloc)
{
    if (!alloc)
        return NULL;
    if (ca_buf == NULL)   /* system default trust store, still verifying */
        return client_ctx_create_from_mem(NULL, 0, 0, alloc);
    if (ca_len == 0)
        return NULL;      /* non-NULL buffer must be non-empty */
    return client_ctx_create_from_mem(ca_buf, ca_len, 0, alloc);
}

KlTlsCtx *kl_tls_openssl_client_ctx_create_insecure(KlAllocator *alloc)
{
    return client_ctx_create_from_mem(NULL, 0, 1, alloc);
}

int kl_tls_openssl_client_ctx_set_cert(KlTlsCtx *c,
                                       const unsigned char *cert_buf, size_t cert_len,
                                       const unsigned char *key_buf, size_t key_len)
{
    KlOpensslCtx *ctx = (KlOpensslCtx *)c;
    if (!ctx || ctx->is_server || !cert_buf || !key_buf)
        return -1;
    if (load_cert_chain_pem(ctx->ssl_ctx, cert_buf, cert_len) != 0)
        return -1;
    if (load_private_key_pem(ctx->ssl_ctx, key_buf, key_len) != 0)
        return -1;
    return 0;
}

/* ── Context destruction ─────────────────────────────────────────── */

void kl_tls_openssl_ctx_destroy(KlTlsCtx *raw_ctx)
{
    if (!raw_ctx)
        return;
    KlOpensslCtx *ctx = (KlOpensslCtx *)raw_ctx;
    if (ctx->ssl_ctx)
        SSL_CTX_free(ctx->ssl_ctx);
    if (ctx->bio_method)
        BIO_meth_free(ctx->bio_method);   /* ctx-owned custom BIO_METHOD */
    kl_free(ctx->alloc, ctx, sizeof(*ctx));
}

/* Every object type this file places in memory obtained from a KlAllocator. */
KL_STATIC_ASSERT_ALLOC_ALIGN(KlOpensslTls);
KL_STATIC_ASSERT_ALLOC_ALIGN(KlOpensslCtx);
