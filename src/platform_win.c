/*
 * platform_win.c: Windows platform services (implements platform.h).
 *
 * One-platform-per-TU (Makefile PLATFORM_SRC), compiled only on Windows. See
 * docs/archive/phases/phase6_winsock_design.md §B.3.
 */

#include "platform.h"
#include "platform_socket.h"   /* kl_internal_plat_socket_runtime_init: the PAL socket-runtime invariant */

#include "sockcompat.h"   /* winsock2.h before windows.h (avoids winsock.h v1 clash) */
#include <windows.h>
#include <bcrypt.h>
#include <io.h>        /* _read / _lseeki64 / _open (CRT file descriptors) */
#include <fcntl.h>     /* _O_RDONLY / _O_NOINHERIT: kl_internal_plat_open_read */
#include <limits.h>
#include <string.h>

uint64_t kl_monotonic_ms(void) {
    LARGE_INTEGER freq, ctr;
    if (!QueryPerformanceFrequency(&freq) || !QueryPerformanceCounter(&ctr) ||
        freq.QuadPart == 0)
        return (uint64_t)GetTickCount64();   /* fallback: also monotonic ms */
    /* Overflow-safe QPC-ticks -> ms (avoid ctr*1000 overflowing after ~decades). */
    uint64_t q    = (uint64_t)freq.QuadPart;
    uint64_t sec  = (uint64_t)ctr.QuadPart / q;
    uint64_t rem  = (uint64_t)ctr.QuadPart % q;
    return sec * 1000 + (rem * 1000) / q;
}

int kl_internal_plat_open_read(const char *path) {
    return _open(path, _O_RDONLY | _O_NOINHERIT);
}

int kl_plat_random(void *buf, size_t len) {
    if (len == 0) return 0;
    /* BCRYPT_USE_SYSTEM_PREFERRED_RNG: no algorithm handle needed. */
    if (len <= (size_t)ULONG_MAX &&
        BCryptGenRandom(NULL, (PUCHAR)buf, (ULONG)len,
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0)   /* STATUS_SUCCESS */
        return 0;
    /* No OS entropy: fail rather than fill the buffer with something guessable. */
    memset(buf, 0, len);
    return -1;
}

/* kl_plat_wakeup_* live in platform_wakeup_win.c: an overridable seam mirroring
 * platform_wakeup_posix.c. */

int kl_internal_plat_cpu_count(void)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return si.dwNumberOfProcessors > 0 ? (int)si.dwNumberOfProcessors : 1;
}

long kl_internal_plat_pid(void)
{
    return (long)GetCurrentProcessId();
}

int kl_plat_file_pread(int fd, void *buf, size_t count, long long offset)
{
    if (_lseeki64(fd, offset, SEEK_SET) < 0)
        return -1;
    unsigned n = count > (size_t)INT_MAX ? (unsigned)INT_MAX : (unsigned)count;
    return _read(fd, buf, n);
}

void kl_plat_file_close(int fd)
{
    if (fd >= 0)
        _close(fd);
}

int kl_internal_plat_poll1(KlSocketHandle fd, int events, int timeout_ms)
{
    if (kl_internal_plat_socket_runtime_init() != 0) return -1;   /* PAL invariant: WSAPoll needs ws2_32 up */
    WSAPOLLFD pfd;
    pfd.fd = (SOCKET)fd;
    pfd.events = (SHORT)(((events & KL_POLL_IN) ? POLLRDNORM : 0) |
                         ((events & KL_POLL_OUT) ? POLLWRNORM : 0));
    pfd.revents = 0;
    int r = WSAPoll(&pfd, 1, timeout_ms);
    if (r == SOCKET_ERROR) { kl_internal_wsa_set_errno(); return -1; }   /* errno for the caller */
    return r;
}
