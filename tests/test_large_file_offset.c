/*
 * test_large_file_offset.c: file bytes past the 2 GiB and 4 GiB offsets come back intact.
 *
 * File offsets are uint64_t end to end in Keel (KlHttpResponse.file_offset, the sendfile seam op,
 * kl_plat_file_pread's long long), and the POSIX TUs translate them to the platform off_t only at
 * the syscall. Where off_t is 32 bits (a 32-bit glibc build without large-file support) that
 * translation would wrap an offset at 2 GiB, so a file response would read the wrong bytes or
 * fail. These cases serve the bytes either side of each boundary from a sparse file through the
 * platform pread, the sendfile seam, and the HTTP response's sendfile and pread (TLS) file paths,
 * and compare them with what was written there.
 *
 * The file is sparse: a 4 GiB + 4 KiB length with only a few written bytes, so it costs no disk.
 * A case skips when the filesystem cannot make one (an extend that fails, or one that allocated
 * the length instead of leaving a hole). POSIX only: NTFS does not leave a hole by default.
 *
 * This TU sets _FILE_OFFSET_BITS itself so that it can always create the file, whatever the
 * library was built with; it hands Keel only uint64_t / long long offsets, never an off_t.
 */
#if !defined(_WIN32) && !defined(_FILE_OFFSET_BITS)
#define _FILE_OFFSET_BITS 64
#endif

#include "utest.h"

#if !defined(_WIN32)
#include "../src/socket.h"      /* kl_sockdef_sendfile */
#include "../src/platform.h"    /* kl_plat_file_pread */
#include <keel/allocator.h>
#include <keel/http_response.h>
#include <keel/tls.h>

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define GIB2 ((uint64_t)1 << 31)
#define GIB4 ((uint64_t)1 << 32)
#define SPAN 8                                  /* bytes written on each side of a boundary */
#define FILE_LEN (GIB4 + 4096)

/* The byte at an absolute file offset: never zero, so a read from a hole (or a wrapped offset that
 * lands in one) cannot match it. */
static unsigned char pattern_at(uint64_t off) {
    return (unsigned char)(((off * 131u) + 7u) % 255u + 1u);
}

typedef struct {
    int  fd;
    char path[256];
} SparseFile;

/* Create the sparse fixture: FILE_LEN long, the SPAN bytes either side of 2 GiB and 4 GiB written
 * with pattern_at. Returns 0, or -1 when this filesystem cannot hold such a file sparsely. */
static int sparse_open(SparseFile *sf) {
    const char *dir = getenv("TMPDIR");
    if (!dir || !*dir) dir = "/tmp";
    snprintf(sf->path, sizeof(sf->path), "%s/keel_large_file_XXXXXX", dir);
    sf->fd = mkstemp(sf->path);
    if (sf->fd < 0) return -1;
    unlink(sf->path);                           /* the fd keeps it; nothing to clean up on failure */
    if (ftruncate(sf->fd, (off_t)FILE_LEN) != 0) goto fail;
    struct stat st;
    if (fstat(sf->fd, &st) != 0 || (uint64_t)st.st_size != FILE_LEN) goto fail;
    /* An extend that allocated the whole length is not sparse: do not keep 4 GiB of disk. */
    if ((uint64_t)st.st_blocks * 512u > FILE_LEN / 2) goto fail;
    const uint64_t bounds[2] = { GIB2, GIB4 };
    for (int b = 0; b < 2; b++) {
        unsigned char buf[2 * SPAN];
        uint64_t start = bounds[b] - SPAN;
        for (int i = 0; i < 2 * SPAN; i++) buf[i] = pattern_at(start + (uint64_t)i);
        if (pwrite(sf->fd, buf, sizeof(buf), (off_t)start) != (ssize_t)sizeof(buf)) goto fail;
    }
    return 0;
fail:
    close(sf->fd);
    sf->fd = -1;
    return -1;
}

static int matches(const unsigned char *got, size_t n, uint64_t start) {
    for (size_t i = 0; i < n; i++)
        if (got[i] != pattern_at(start + (uint64_t)i)) return 0;
    return 1;
}

/* Read exactly n bytes from a socket (the peer end of a sendfile). */
static int read_full(int fd, unsigned char *buf, size_t n) {
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, buf + got, n - got);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    return 0;
}

#define OPEN_OR_SKIP(sf)                                                              \
    do {                                                                              \
        if (sparse_open(&(sf)) != 0) {                                                \
            UTEST_SKIP("filesystem cannot hold a sparse 4 GiB file here");            \
        }                                                                             \
    } while (0)

/* ── Platform pread ──────────────────────────────────────────────────── */

UTEST(large_file, pread_reads_the_bytes_across_2gib_and_4gib) {
    SparseFile sf;
    OPEN_OR_SKIP(sf);
    const uint64_t bounds[2] = { GIB2, GIB4 };
    for (int b = 0; b < 2; b++) {
        unsigned char got[2 * SPAN];
        uint64_t start = bounds[b] - SPAN;
        memset(got, 0, sizeof(got));
        ASSERT_EQ((int)sizeof(got), kl_plat_file_pread(sf.fd, got, sizeof(got), (long long)start));
        ASSERT_TRUE(matches(got, sizeof(got), start));
        /* Starting exactly on the boundary too. */
        memset(got, 0, sizeof(got));
        ASSERT_EQ(SPAN, kl_plat_file_pread(sf.fd, got, SPAN, (long long)bounds[b]));
        ASSERT_TRUE(matches(got, SPAN, bounds[b]));
    }
    /* The end of the file is where the length says it is. */
    unsigned char tail[16];
    ASSERT_EQ(0, kl_plat_file_pread(sf.fd, tail, sizeof(tail), (long long)FILE_LEN));
    close(sf.fd);
}

/* ── Sendfile seam ───────────────────────────────────────────────────── */

UTEST(large_file, sendfile_sends_the_bytes_across_2gib_and_4gib) {
    SparseFile sf;
    OPEN_OR_SKIP(sf);
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    const uint64_t bounds[2] = { GIB2, GIB4 };
    for (int b = 0; b < 2; b++) {
        uint64_t start = bounds[b] - SPAN;
        uint64_t off = start;
        size_t sent = 0;
        while (sent < 2 * SPAN) {
            kl_ssize_t n = kl_sockdef_sendfile((KlSocketHandle)sv[0], sf.fd, &off, 2 * SPAN - sent);
            if (n < 0 && errno == EINTR) continue;
            ASSERT_GT(n, (kl_ssize_t)0);
            sent += (size_t)n;
        }
        ASSERT_EQ(start + 2 * SPAN, off);       /* the offset advanced past the boundary */
        unsigned char got[2 * SPAN];
        ASSERT_EQ(0, read_full(sv[1], got, sizeof(got)));
        ASSERT_TRUE(matches(got, sizeof(got), start));
    }
    close(sv[0]);
    close(sv[1]);
    close(sf.fd);
}

/* ── HTTP response file paths ────────────────────────────────────────── */

/* A KlTls whose write captures the plaintext: the response's TLS file path (pread + tls->write).
 * It takes SPAN bytes and then says WANT_WRITE on the next call, so the response yields at the
 * boundary and its next pread starts exactly on it, as a congested connection's would. */
typedef struct {
    KlTls         base;
    unsigned char buf[64];
    size_t        len;
    int           want;          /* the next write says WANT_WRITE */
} CaptureTls;

static kl_ssize_t capture_write(KlTls *self, KlSocketHandle fd, const void *data, size_t n) {
    (void)fd;
    CaptureTls *c = (CaptureTls *)self;
    if (c->want) { c->want = 0; return 0; }
    if (n > SPAN) n = SPAN;
    if (n > sizeof(c->buf) - c->len) n = sizeof(c->buf) - c->len;
    if (n == 0) return 0;
    memcpy(c->buf + c->len, data, n);
    c->len += n;
    c->want = 1;
    return (kl_ssize_t)n;
}

/* Send the 2*SPAN file bytes around @bound through a FILE-mode response whose head is already out
 * and whose offset sits SPAN bytes short of the boundary, as it does after a long body has been
 * sent up to there. With @tls the TLS (pread) path runs, else the sendfile path to @sock. */
static int response_send_window(int fd, uint64_t bound, KlSocketHandle sock, KlTls *tls,
                                uint64_t *end_offset) {
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);
    res.conn_fd = sock;
    res.tls = tls;
    int dupfd = dup(fd);                        /* the response owns and closes its file fd */
    if (dupfd < 0) return -1;
    kl_http_response_file(&res, dupfd, bound + SPAN);
    res.headers_sent = 1;
    res.file_offset = bound - SPAN;
    int r;
    int spins = 0;
    while ((r = kl_http_response_send(&res)) == 1 && ++spins < 100) {}
    *end_offset = res.file_offset;
    res.tls = NULL;
    kl_http_response_free(&res);
    return r;
}

UTEST(large_file, response_sendfile_path_serves_the_bytes_past_2gib_and_4gib) {
    SparseFile sf;
    OPEN_OR_SKIP(sf);
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    const uint64_t bounds[2] = { GIB2, GIB4 };
    for (int b = 0; b < 2; b++) {
        /* A file body longer than size_t can count is refused before its head (the case below),
         * so the 4 GiB window applies only where size_t is wider than 32 bits. */
        if (bounds[b] + SPAN > (uint64_t)SIZE_MAX) continue;
        uint64_t end = 0;
        ASSERT_EQ(0, response_send_window(sf.fd, bounds[b], (KlSocketHandle)sv[0], NULL, &end));
        ASSERT_EQ(bounds[b] + SPAN, end);
        unsigned char got[2 * SPAN];
        ASSERT_EQ(0, read_full(sv[1], got, sizeof(got)));
        ASSERT_TRUE(matches(got, sizeof(got), bounds[b] - SPAN));
    }
    close(sv[0]);
    close(sv[1]);
    close(sf.fd);
}

UTEST(large_file, response_tls_pread_path_serves_the_bytes_past_2gib_and_4gib) {
    SparseFile sf;
    OPEN_OR_SKIP(sf);
    const uint64_t bounds[2] = { GIB2, GIB4 };
    for (int b = 0; b < 2; b++) {
        if (bounds[b] + SPAN > (uint64_t)SIZE_MAX) continue;   /* as above */
        CaptureTls cap;
        memset(&cap, 0, sizeof(cap));
        cap.base.write = capture_write;
        uint64_t end = 0;
        ASSERT_EQ(0, response_send_window(sf.fd, bounds[b], KL_INVALID_SOCKET, &cap.base, &end));
        ASSERT_EQ(bounds[b] + SPAN, end);
        ASSERT_EQ((size_t)(2 * SPAN), cap.len);
        ASSERT_TRUE(matches(cap.buf, cap.len, bounds[b] - SPAN));
    }
    close(sf.fd);
}

/* Where size_t is 32 bits, a file body past 4 GiB cannot be counted by the send paths: the whole
 * 4 GiB + 4 KiB file, from offset 0, is refused before its head and nothing reaches the socket,
 * rather than announced and sent truncated. */
UTEST(large_file, a_file_longer_than_size_t_is_refused_before_its_head) {
    if ((uint64_t)SIZE_MAX >= FILE_LEN) UTEST_SKIP("size_t counts this file here");
    SparseFile sf;
    OPEN_OR_SKIP(sf);
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) { close(sf.fd); ASSERT_TRUE(0); }
    /* Non-blocking, so a regression that sends the head and starts on the 4 GiB body fails at once
     * (the send would block: 1, not -1) instead of hanging on a buffer nobody reads. */
    (void)fcntl(sv[0], F_SETFL, fcntl(sv[0], F_GETFL, 0) | O_NONBLOCK);
    KlAllocator a = kl_allocator_default();
    KlHttpResponse res;
    kl_http_response_init(&res, &a);
    res.conn_fd = (KlSocketHandle)sv[0];
    int dupfd = dup(sf.fd);
    kl_http_response_file(&res, dupfd, FILE_LEN);
    int r = dupfd < 0 ? 99 : kl_http_response_send(&res);
    kl_http_response_free(&res);
    int fl = fcntl(sv[1], F_GETFL, 0);
    (void)fcntl(sv[1], F_SETFL, fl | O_NONBLOCK);
    unsigned char got[64];
    ssize_t n = read(sv[1], got, sizeof(got));
    close(sv[0]);
    close(sv[1]);
    close(sf.fd);
    ASSERT_EQ(-1, r);
    ASSERT_TRUE(n <= 0);                         /* no head, no body */
}

#endif /* !_WIN32 */

UTEST_MAIN()
