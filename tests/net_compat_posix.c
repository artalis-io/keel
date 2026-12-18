/*
 * net_compat_posix.c: POSIX implementation of the test network helpers.
 *
 * Sibling of net_compat_win.c, selected by the Makefile (never both). Thin
 * wrappers over the POSIX socket calls, so ported tests behave identically to
 * their pre-port form on POSIX. See tests/net_compat.h.
 */
#include "net_compat.h"
#include <errno.h>
#include <time.h>      /* nanosleep, struct timespec */
#include <sys/time.h>  /* struct timeval: SO_RCVTIMEO / SO_SNDTIMEO */
#include <pthread.h>   /* pthread_self: harness thread identity only */
#include "../src/socket.h"   /* kl_socket_provider_* */

int kl_test_closesock(KlSocketHandle fd) {
    return close(fd);
}

int kl_test_set_nonblock(KlSocketHandle fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    return fl < 0 ? -1 : fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static long long test_now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static long long test_now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

/* Consecutive interruptions one call absorbs before it reports EINTR: a bound on the retry loop
 * even when the socket has no timeout. Real interruptions come in ones and twos. */
#define KL_TEST_EINTR_RETRIES 1000

/* A write when wbuf is set, else a read into rbuf. */
static long sock_io(KlSocketHandle fd, const void *wbuf, void *rbuf, size_t len) {
    return wbuf ? (long)write(fd, wbuf, len) : (long)read(fd, rbuf, len);
}

/* One read or write, retried when a signal or task_work interrupted it (EINTR). A test thread that
 * has created, driven or freed an io_uring loop can be interrupted that way after the loop is gone;
 * a blocking call on a socket with SO_RCVTIMEO / SO_SNDTIMEO then returns EINTR rather than
 * restarting, and the test misread it as the peer failing.
 *
 * The retries keep the socket's timeout as one deadline from the first attempt: a retry waits only
 * for what is left of it, and once it has passed the call fails with EAGAIN, as the timeout itself
 * would. The option is narrowed for that retry and then restored, best-effort: macOS refuses the
 * setsockopt with EINVAL on a socket already shut down both ways (as after ECONNRESET), where the
 * option no longer matters. Every other result (data, 0 at end of stream, ECONNRESET, EAGAIN, any
 * error) is returned as the call made it. */
static long sock_io_retry(KlSocketHandle fd, const void *wbuf, void *rbuf, size_t len) {
    long long start = test_now_us();
    long r = sock_io(fd, wbuf, rbuf, len);
    if (r >= 0 || errno != EINTR) return r;

    int opt = wbuf ? SO_SNDTIMEO : SO_RCVTIMEO;
    struct timeval orig;
    socklen_t olen = sizeof orig;
    long long timeo_us = 0;
    if (getsockopt(fd, SOL_SOCKET, opt, &orig, &olen) == 0)
        timeo_us = (long long)orig.tv_sec * 1000000 + orig.tv_usec;
    for (int tries = 0; tries < KL_TEST_EINTR_RETRIES; tries++) {
        if (timeo_us <= 0) {
            r = sock_io(fd, wbuf, rbuf, len);
        } else {
            long long left = start + timeo_us - test_now_us();
            if (left <= 0) { errno = EAGAIN; return -1; }   /* the timeout, as the call reports it */
            struct timeval tv;
            tv.tv_sec = (time_t)(left / 1000000);
            tv.tv_usec = (suseconds_t)(left % 1000000);
            (void)setsockopt(fd, SOL_SOCKET, opt, &tv, sizeof tv);
            r = sock_io(fd, wbuf, rbuf, len);
            int e = errno;
            (void)setsockopt(fd, SOL_SOCKET, opt, &orig, sizeof orig);
            errno = e;
        }
        if (r >= 0 || errno != EINTR) return r;
    }
    errno = EINTR;
    return -1;
}

long kl_test_sockwrite(KlSocketHandle fd, const void *buf, size_t len) {
    return sock_io_retry(fd, buf, NULL, len);
}

long kl_test_sockread(KlSocketHandle fd, void *buf, size_t len) {
    return sock_io_retry(fd, NULL, buf, len);
}

int kl_test_poll1(KlSocketHandle fd, int for_write, int timeout_ms) {
    struct pollfd p;
    p.fd = fd;
    p.events = (short)(for_write ? POLLOUT : POLLIN);
    long long end = timeout_ms >= 0 ? test_now_ms() + timeout_ms : 0;
    for (;;) {
        p.revents = 0;
        int r = poll(&p, 1, timeout_ms);
        if (r >= 0 || errno != EINTR) return r;
        if (timeout_ms >= 0) {                      /* keep the caller's deadline */
            long long left = end - test_now_ms();
            timeout_ms = left > 0 ? (int)left : 0;
        }
    }
}

int kl_test_set_rcvtimeo(KlSocketHandle fd, int ms) {
    struct timeval tv;
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    return setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}

int kl_test_socketpair(int sv[2]) {
    return socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
}

/* See net_compat.h: the platform's built-in socket provider, named per platform. */
const void *kl_test_builtin_provider(void) {
    return (const void *)kl_socket_provider_posix();
}

/* See net_compat.h: millisecond sleep. */
void kl_test_sleep_ms(unsigned ms) {
    struct timespec ts;
    ts.tv_sec  = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    nanosleep(&ts, NULL);
}

/* See net_compat.h: calling thread identity. */
KlTestThreadId kl_test_thread_id(void) {
    /* pthread_t is not required to be integral, but on every platform Keel builds for it is a
     * pointer or an integer, and this value is only ever compared with another from this run. */
    return (KlTestThreadId)(uintptr_t)pthread_self();
}
