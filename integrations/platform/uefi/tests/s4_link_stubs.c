/*
 * s4_link_stubs.c: server-only link residuals for the freestanding EFI_TCP4 HTTP server.
 *
 * u1_link_stubs.c covers the complete socket-seam fallbacks, event/completion
 * builtins, and vendored-llhttp abort/fprintf/__chkstk. The server additionally needs:
 *   - the file-response platform hooks (http_response.c's kl_http_response_send/reset/free). The
 *     EFI server serves only in-memory (borrowed) bodies (no kl_http_response_file) so
 *     these never run; fail-closed.
 *   - _fltused: the PE/COFF floating-point marker the backend emits for http_connection.c's
 *     access-log double. The CRT/EDK2 supplies it on a real target; here a plain int.
 *
 * Later work (file responses / teardown) can promote any of these to real
 * EFI implementations; for the plaintext GET / -> 200 boot they are inert.
 */

#include "../../../../src/socket.h"     /* KlSocketHandle / KlSockAddr / KlIoVec + kl_sockdef_* */
#include "../../../../src/platform.h"   /* kl_plat_file_pread / kl_plat_file_close */

/* All default socket operations are supplied once by u1_link_stubs.c. */

/* ── file-response platform hooks: the EFI server serves in-memory bodies only ── */
int  kl_plat_file_pread(int fd, void *buf, size_t count, long long offset) {
    (void)fd; (void)buf; (void)count; (void)offset; return -1;
}
void kl_plat_file_close(int fd) { (void)fd; }

/* ── stop-wakeup self-pipe hook: never reached on a freestanding EFI server ──
 * kl_http_server_free's self-pipe teardown references kl_plat_wakeup_close, but a freestanding
 * server has no self-pipe (stop_wake_rd stays KL_INVALID_SOCKET: the wakeup init is
 * #ifndef KEEL_FREESTANDING), so the block is skipped and this stub is never called. It
 * only has to resolve the link. */
void kl_plat_wakeup_close(KlPlatWakeup *w) { (void)w; }

/* ── PE/COFF floating-point marker (http_connection.c access-log double) ── */
int _fltused = 0;
