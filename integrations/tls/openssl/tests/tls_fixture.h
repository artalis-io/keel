/* Shared by the adapter e2e and isolated OpenSSL profile tests. */
/* ── tiny cert factory (library API) ─────────────────────────────── */

typedef struct {
    char *cert_pem;   /* leaf cert (self-signed by `ca`, or self-signed if ca==NULL) */
    char *key_pem;    /* leaf private key */
} PemPair;

static char *bio_to_str(BIO *b) {
    char *data = NULL;
    long n = BIO_get_mem_data(b, &data);
    char *out = malloc((size_t)n + 1);
    assert(out);
    memcpy(out, data, (size_t)n);
    out[n] = '\0';
    return out;
}

/* Give `crt` a subject holding the CN `cn` (`len` bytes, or -1 for a C string).
 * The name is built on its own and copied in, since OpenSSL 4 returns a
 * certificate's subject as const. Returns X509_NAME_add_entry_by_txt's result
 * (a CN over the library's length bound is refused, leaving the subject empty).
 * The caller frees `*out`, which also serves as the issuer of a self-signed cert. */
static int set_subject_cn(X509 *crt, int type, const unsigned char *cn, int len,
                          X509_NAME **out)
{
    X509_NAME *name = X509_NAME_new();
    assert(name);
    int rc = X509_NAME_add_entry_by_txt(name, "CN", type, cn, len, -1, 0);
    assert(X509_set_subject_name(crt, name) == 1);
    *out = name;
    return rc;
}

/* Copy `len` bytes into an ASN1_STRING. OpenSSL 4.1 deprecates ASN1_STRING_set
 * for ASN1_STRING_set1_data, the same copy with a size_t length. */
static int asn1_string_set_bytes(ASN1_STRING *s, const unsigned char *data, size_t len)
{
#if !defined(OPENSSL_IS_BORINGSSL) && !defined(LIBRESSL_VERSION_NUMBER) && \
    defined(OPENSSL_VERSION_NUMBER) && OPENSSL_VERSION_NUMBER >= 0x40100000L
    return ASN1_STRING_set1_data(s, data, len);
#else
    return ASN1_STRING_set(s, data, (int)len);
#endif
}

/* Generate a disposable key and an X.509 cert for `cn`. If `issuer_key`/`issuer_crt`
 * are NULL the cert is self-signed (a CA); otherwise it is signed by them. */
static void make_pair(int ml, const char *cn, int is_ca,
                     EVP_PKEY *issuer_key, X509 *issuer_crt,
                     PemPair *out, EVP_PKEY **out_key, X509 **out_crt)
{
    EVP_PKEY *pkey = NULL;
    if (ml) {
#ifdef KL_TEST_PQ
        pkey = EVP_PKEY_Q_keygen(NULL, NULL, "ML-DSA-65");
#else
        abort();
#endif
    } else {
        /* Portable EC P-256 keygen: EVP_EC_gen() is OpenSSL 3.0-only. The EVP_PKEY_CTX
         * form works across OpenSSL 1.1/3.x, BoringSSL, and LibreSSL, so the same e2e
         * runs against every backend the shared adapter supports. */
        EVP_PKEY_CTX *kctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, NULL);
        assert(kctx);
        assert(EVP_PKEY_keygen_init(kctx) == 1);
        assert(EVP_PKEY_CTX_set_ec_paramgen_curve_nid(kctx, NID_X9_62_prime256v1) == 1);
        assert(EVP_PKEY_keygen(kctx, &pkey) == 1);
        EVP_PKEY_CTX_free(kctx);
    }
    assert(pkey);

    X509 *crt = X509_new();
    assert(crt);
    X509_set_version(crt, 2); /* v3 */
    ASN1_INTEGER_set(X509_get_serialNumber(crt), (long)(rand() | 1));
    X509_gmtime_adj(X509_getm_notBefore(crt), -3600);
    X509_gmtime_adj(X509_getm_notAfter(crt), 3600 * 24 * 365);
    X509_set_pubkey(crt, pkey);

    X509_NAME *name = NULL;
    (void)set_subject_cn(crt, MBSTRING_ASC, (const unsigned char *)cn, -1, &name);
    X509_set_issuer_name(crt, issuer_crt ? X509_get_subject_name(issuer_crt) : name);
    X509_NAME_free(name);

    /* Extensions via the programmatic X509_add1_ext_i2d, portable across OpenSSL,
     * LibreSSL, and BoringSSL (the CONF-string X509V3_EXT_conf_nid path is absent in
     * BoringSSL). CA basic constraints, or a dNSName SAN for leaves. */
    if (is_ca) {
        BASIC_CONSTRAINTS *bc = BASIC_CONSTRAINTS_new();
        assert(bc);
        bc->ca = 1;
        assert(X509_add1_ext_i2d(crt, NID_basic_constraints, bc, 1 /*critical*/, 0) == 1);
        BASIC_CONSTRAINTS_free(bc);
    } else {
        GENERAL_NAME    *gn  = GENERAL_NAME_new();
        ASN1_IA5STRING  *ia5 = ASN1_IA5STRING_new();
        assert(gn && ia5);
        assert(asn1_string_set_bytes(ia5, (const unsigned char *)cn, strlen(cn)) == 1);
        GENERAL_NAME_set0_value(gn, GEN_DNS, ia5);      /* gn takes ownership of ia5 */
        GENERAL_NAMES *gens = sk_GENERAL_NAME_new_null();
        assert(gens && sk_GENERAL_NAME_push(gens, gn) > 0);
        assert(X509_add1_ext_i2d(crt, NID_subject_alt_name, gens, 0, 0) == 1);
        GENERAL_NAMES_free(gens);                        /* frees gn + ia5 */
    }

    EVP_PKEY *signer = issuer_key ? issuer_key : pkey;
    assert(X509_sign(crt, signer, ml ? NULL : EVP_sha256()) > 0);

    /* PEM out */
    BIO *cb = BIO_new(BIO_s_mem());
    assert(PEM_write_bio_X509(cb, crt) == 1);
    out->cert_pem = bio_to_str(cb);
    BIO_free(cb);

    BIO *kb = BIO_new(BIO_s_mem());
    assert(PEM_write_bio_PrivateKey(kb, pkey, NULL, NULL, 0, NULL, NULL) == 1);
    out->key_pem = bio_to_str(kb);
    BIO_free(kb);

    if (out_key) *out_key = pkey; else EVP_PKEY_free(pkey);
    if (out_crt) *out_crt = crt; else X509_free(crt);
}

static void pem_pair_free(PemPair *p) { free(p->cert_pem); free(p->key_pem); }

static int nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    return fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

/* These fixtures send no application bytes until both peers are ready.
 * A finished peer must still consume control records (e.g. TLS 1.3 tickets)
 * while the other endpoint is blocked writing its final flight. Fail on
 * unexpected plaintext instead of silently consuming it. */
static int drive_handshake(KlTls *cli, int cfd, KlTls *srv, int sfd) {
    KlTls *peer[] = {cli, srv};
    const int fd[] = {cfd, sfd};
    KlTlsResult state[] = {KL_TLS_WANT_WRITE, KL_TLS_WANT_READ};
    for (int iter = 0; iter < 200; iter++) {
        for (int i = 0; i < 2; i++) {
            if (state[i] == KL_TLS_OK) continue;
            state[i] = peer[i]->handshake(peer[i], fd[i]);
            if (state[i] == KL_TLS_ERROR) return -1;
        }
        if (state[0] == KL_TLS_OK && state[1] == KL_TLS_OK) return 0;
        for (int i = 0; i < 2; i++) {
            if (state[i] == KL_TLS_OK && state[1 - i] == KL_TLS_WANT_WRITE) {
                unsigned char byte;
                if (peer[i]->read(peer[i], fd[i], &byte, 1) != 0) return -1;
            }
        }
    }
    fprintf(stderr, "handshake exhausted 200 turns: client=%d server=%d\n",
            (int)state[0], (int)state[1]);
    return -1;
}

/* Model a final flight larger than the socket queue deterministically,
 * independent of OS buffer minima, provider defaults and ticket sizes. */
typedef struct {
    KlTls base;
    int *pending;
    int calls, writer;
} Flight;

static KlTlsResult flight_step(KlTls *self, KlSocketHandle fd) {
    Flight *f = (Flight *)self;
    (void)fd;
    f->calls++;
    return f->writer && *f->pending ? KL_TLS_WANT_WRITE : KL_TLS_OK;
}

static kl_ssize_t flight_read(KlTls *self, KlSocketHandle fd, void *buf, size_t len) {
    Flight *f = (Flight *)self;
    (void)fd;
    (void)buf;
    (void)len;
    assert(!f->writer && *f->pending > 0);
    (*f->pending)--;
    return 0;
}

static void test_final_flight(void) {
    for (int reverse = 0; reverse < 2; reverse++) {
        int pending = 3;
        Flight pair[2] = {0};
        for (int i = 0; i < 2; i++) {
            pair[i].base.handshake = flight_step;
            pair[i].base.read = flight_read;
            pair[i].pending = &pending;
            pair[i].writer = i;
        }
        assert(drive_handshake(&pair[reverse].base, -1, &pair[1 - reverse].base, -1) == 0);
        assert(pair[0].calls == 1 && pair[1].calls == 4 && pending == 0);
    }
}
