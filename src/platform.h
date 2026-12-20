#ifndef KEEL_SRC_PLATFORM_H
#define KEEL_SRC_PLATFORM_H

/*
 * platform.h: internal platform-services interface.
 *
 * The narrow, logic-free declarations for the handful of services that are
 * genuinely OS-specific and not socket-shaped: monotonic clock, secure random,
 * thread-pool wakeup. Each is DEFINED per-OS in platform_posix.c / platform_win.c
 * (one selected by the Makefile PLATFORM_SRC branch).
 *
 * THREADS are part of this layer too but live in platform_thread.h, because their types are
 * <pthread.h> and <windows.h> types and this header is included by protocol TUs that must stay free
 * of platform headers.
 *
 * The same one-platform-per-TU pattern as event_epoll.c/event_winselect.c and socket_posix.c/socket_winsock.c.
 * See docs/archive/phases/phase6_winsock_design.md §B.0/§B.3.
 *
 * Deliberately several narrow functions rather than one KlPlatformOps god-object
 * (per docs/archive/designs/pal_transformation_design.md §6).
 *
 * INTERNAL header: not installed.
 */

#include <stdint.h>
#include <stddef.h>

#include "keel/handle.h"

/* Monotonic clock in milliseconds. POSIX: clock_gettime(CLOCK_MONOTONIC).
 * Windows: QueryPerformanceCounter. Also declared in keel/http_connection.h (public,
 * unchanged); the identical redeclaration here lets the per-OS TU avoid dragging
 * in the not-yet-Windows-ready http_connection.h. */
#include <keel/clock.h>   /* kl_monotonic_ms: generic substrate clock */

/* The declaration of kl_plat_random below, and only it (kl_internal_plat_open_read, which follows, is
 * private): Supported porting interface for platform integrations; not part of the public application
 * API. See compatibility.md for stability guarantees.
 */
/* Fill @buf with @len bytes from the OS cryptographic RNG. Returns 0 on success, -1 when no OS
 * entropy could be read; the buffer is then zeroed and must not be used. There is no weak
 * fallback: a caller that cannot get entropy fails its operation instead. POSIX: arc4random_buf
 * (macOS/BSD), else getrandom(2) then /dev/urandom. Windows: BCryptGenRandom. Freestanding: the
 * embedder's hook (UEFI: EFI_RNG, fail-closed). Callers: WS mask keys and handshake key, DNS
 * transaction ids / 0x20 / cookies. */
int kl_plat_random(void *buf, size_t len);

/* Open `path` read-only as a CRT file descriptor that a spawned child does not inherit (POSIX
 * O_CLOEXEC, Windows _O_NOINHERIT). -1 on failure. Pathname opens live in the substrate, not
 * under src/protocols/ (check-no-fsnode-in-protocols); a caller that wants stdio wraps the result
 * with fdopen. */
int kl_internal_plat_open_read(const char *path);

/* The declarations of kl_plat_wakeup_open, kl_plat_wakeup_signal, kl_plat_wakeup_drain and
 * kl_plat_wakeup_close below, and only they:
 * Supported porting interface for platform integrations; not part of the public application API.
 * See compatibility.md for stability guarantees.
 */
/* Cross-thread event-loop wakeup channel (a self-pipe). A worker thread writes a
 * byte to .wr to wake the event loop, which watches .rd. .rd is non-blocking and
 * is the handle to register with the event loop (kl_watcher_add); it coalesces:
 * the byte count carries no meaning, only "something is ready".
 *
 * POSIX: pipe(2). Windows: a connected loopback TCP socket pair, because the Windows readiness backend
 * can only watch sockets, not pipe HANDLEs (see docs/archive/phases/phase6_winsock_design.md
 * §B.3). */
typedef struct {
    KlSocketHandle rd;
    KlSocketHandle wr;
} KlPlatWakeup;

/* Open the wakeup pair, setting .rd non-blocking. On success fills *w and
 * returns 0; on failure sets both ends to KL_INVALID_SOCKET and returns -1. */
int  kl_plat_wakeup_open(KlPlatWakeup *w);

/* Write one wakeup byte to w->wr. Safe from any thread; short/failed writes are
 * ignored (the read end coalesces, so a lost byte only ever costs a wakeup that
 * a concurrent one already delivered). */
void kl_plat_wakeup_signal(const KlPlatWakeup *w);

/* Drain pending wakeup bytes from @rd (the .rd handle). Event-loop thread only. */
void kl_plat_wakeup_drain(KlSocketHandle rd);

/* Close both ends and set them to KL_INVALID_SOCKET. */
void kl_plat_wakeup_close(KlPlatWakeup *w);

/* Number of online logical CPUs (>= 1), for default thread-pool sizing. POSIX:
 * sysconf(_SC_NPROCESSORS_ONLN). Windows: GetSystemInfo. Returns 1 if unknown. */
int kl_internal_plat_cpu_count(void);

/* An identity of the calling thread, equal for two calls on the same thread and different for two
 * live threads (pthread_self / GetCurrentThreadId, as an integer). For the KEEL_DEBUG loop-thread
 * check only; implemented next to the PAL threads (platform_thread_posix.c / _win.c). */
uint64_t kl_internal_plat_thread_tag(void);

/* This process's id, for the systemd socket-activation LISTEN_PID check, which must confirm the
 * inherited fds were meant for THIS process. POSIX: getpid(). Windows: GetCurrentProcessId(), where
 * socket activation never happens, so the check simply never matches. Here rather than branched inside
 * http_server_activation.c, because a protocol TU must not carry a platform branch; it previously got
 * getpid() by accident, through a <unistd.h> that http_internal.h included for ssize_t. */
long kl_internal_plat_pid(void);

/* The declarations of kl_plat_file_pread and kl_plat_file_close below, and only they:
 * Supported porting interface for platform integrations; not part of the public application API.
 * See compatibility.md for stability guarantees.
 */
/* Positioned read from a file descriptor at @offset, up to @count bytes into
 * @buf. Returns bytes read (0 = EOF), or -1 on error. POSIX: pread (offset
 * unchanged). Windows: _lseeki64 + _read (advances the fd offset, fine for the
 * sequential, per-response file sends this serves). @fd is a CRT file
 * descriptor; @count is bounded by the caller's buffer (fits in int). */
int kl_plat_file_pread(int fd, void *buf, size_t count, long long offset);

/* Close a file-body descriptor opened for a KL_HTTP_BODY_FILE response. A platform
 * seam (not a raw close()) so http_response.c stays freestanding: POSIX/Windows close
 * the CRT fd; a freestanding build (no filesystem) supplies its own: typically a
 * no-op. Ignores a negative fd. */
void kl_plat_file_close(int fd);

/* Single-socket readiness wait (the blocking poll(&pfd,1,timeout) idiom used by
 * the sync client). @events is a mask of KL_POLL_IN / KL_POLL_OUT. Returns >0 if
 * ready (requested event or an error/hangup event), 0 on timeout or when a signal
 * interrupted the wait (the caller rechecks its deadline and waits again), -1 on
 * failure. POSIX: poll(2). Windows: WSAPoll. */
#define KL_POLL_IN   0x1
#define KL_POLL_OUT  0x2
int kl_internal_plat_poll1(KlSocketHandle fd, int events, int timeout_ms);

#endif /* KEEL_SRC_PLATFORM_H */
