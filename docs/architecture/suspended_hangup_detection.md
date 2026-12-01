# Detecting a client hang-up while a server connection is suspended

Status: **implemented for 3.5.0.** This is the reviewed design (revision 3: review decisions, and
measurements from the real CI runners wherever they exist) plus, in the next section, every point
where the implementation deliberately differs from it.

**After 3.5.0 (unreleased):** the Windows readiness backend is Winsock `select()`, not WSAPoll
([windows_readiness_backend.md](windows_readiness_backend.md)). WSAPoll could not block until a
half-closed socket was writable again; `select()` cannot express a hang-up-only watch, so the Windows
readiness backend no longer advertises `KL_EVENT_CAP_HANGUP` and suspended connections there use the
1 s peek sweep, as on IOCP. The WSAPoll measurements below are kept as the record they are.

## Implementation notes: where the code differs from revision 3

1. **One mechanism on every loop: a `KlWatcher`.** On suspend, the server registers a
   `KL_EVENT_HANGUP` watcher on the connection's fd (readiness and completion loops alike; on io_uring
   and pollcomp the existing watcher relay polls it). The watch is removed on its **first report**,
   whatever the policy, and by `async_retire` on every terminal transition before anything
   re-registers or closes the fd. So no backend needs its own disarm logic: a level-triggered backend
   reports on every wait until the consumer removes the registration, as it does for READ. The
   capability's "no re-report" clause became "the consumer removes or changes the registration once it
   has acted" (`event.h`).
2. **RESET_ONLY watches nothing after a FIN.** Revision 3 kept watching for a later reset on the
   edge-triggered backends and moved the rest to the sweep. The implementation stops watching on the
   FIN everywhere: one rule, and no backend-dependent behavior after a half-close. The cost is small:
   a peek after FIN-then-reset still shows EOF on Linux and Windows (measured), so the sweep could not
   have seen it there anyway. Such a connection ends at its op's deadline, or when the resumed response
   fails to write. Tested: a reset after a kept half-close is not a spurious cancel.
3. **No `peer_fin` field.** After a kept half-close the resumed response is written as usual; the next
   read sees EOF and the connection closes through the existing path.
4. **Telling a hang-up registration apart at wait: by interest, never by udata.** `kl_event_add` is
   public and takes any cookie, so a backend cannot borrow bits of the udata (an earlier draft marked
   bit 1; review reproduced a READ registration with cookie 6 losing its events, and a regression test
   now covers it). epoll: `EPOLLRDHUP` is reported only to a registration that asked for it. kqueue: a
   per-descriptor flag (`kevent` returns the descriptor). poll: the entry's events. WSAPoll: a
   per-entry flag (`events = 0` alone is also a paused READ). io_uring and pollcomp: the watch's mask.
   Hang-up interest counts only alone; combined with READ or WRITE it is ignored, on every backend.
   The server also treats a stray READ report on its hang-up watch (a legacy HUP/ERR mapping, should an
   error ever arrive without shutting the receive side) as a failure, and removes the watch.
5. **A suspended connection's registration is not changed behind the watch.**
   `kl_http_request_pause_body` / `_resume_body` (allowed from a watcher or timer while suspended) and
   the WebSocket write request only update their flag while the connection is suspended; the resume
   applies it. Before this feature their `kl_event_mod` failed harmlessly on the unregistered fd; now
   it would have replaced the hang-up watch.
6. **Cosmopolitan never claims the capability**, on Linux either: its poll constants are resolved per
   host at run time, and the guarantee is per implementation, not per OS. It uses the sweep.
7. **lwIP raw and UEFI do not claim the capability** (not measured). Both providers' `recv_peek`
   always fails today, so the sweep runs but classifies every probe as indeterminate: effectively no
   detection on lwIP raw or UEFI until their providers are measured and extended. A provider without
   `recv_peek` whose handles are not OS descriptors is never peeked at all.
8. **The sweep counts only a provider-classified reset as a failure.** Other errors (on POSIX
    `ETIMEDOUT` after a keepalive failure, `ECONNABORTED`) are indeterminate, because a provider that
    cannot peek also fails with an unclassified error. On Linux the next peek after such an error
    returns 0, so under RESET_ONLY a keepalive timeout is kept like a FIN; under CANCEL it cancels.
9. **The default providers' `recv_peek` never blocks**, whatever the socket's mode (POSIX
   `MSG_DONTWAIT`; Winsock a zero-timeout `WSAPoll` first), because a completion backend's accepted
   socket (io_uring, IOCP `AcceptEx`) may be blocking. No new provider operation.
10. **The sweep is one server timer** (1 s, fixed), pending only while a swept connection exists. A
   first pass probes without changing the op list; a second cancels the hits, restarting from the
   head after each cancel because `on_cancel` is user code.
11. **A substrate fix this feature needed.** After a watcher callback the loop used to skip the re-arm
    whenever the callback touched ANY watcher. Removing the hang-up watcher from a thread pool's
    `done_fn` then left the pool's own wakeup un-armed on io_uring (one-shot `POLL_ADD`): the second
    suspended request never completed (CI's io_uring async smoke). The re-arm now checks only the
    dispatched registration (`event_ctx.c`), identified by address and a per-context generation so a
    new watcher at a reused address is never mistaken for the old one (and an in-place upsert into a
    detached watcher gets a new generation too), with regression tests in `test_async`. The missed
    re-arm cases discriminate on io_uring, where a missed re-arm is never repaired; the address-reuse
    case also on kqueue and pollcomp; the detached-upsert case, which counts `kl_event_mod` through a
    wrapping provider, on every readiness backend (on a completion backend an in-place upsert leaves
    the existing backend registration live, so it cannot be observed there). Making that
    identity test deterministic exposed a kqueue bug on `main`: `kl_event_del` left the WRITE filter of a
    WRITE-only registration in place, delivering events for a freed udata; fixed with `EV_RECEIPT`.

## Problem

`kl_async_suspend` removes the client's socket from the event loop. If the client goes away while the
handler is parked, Keel does not notice until it next writes. Hull parks handlers on outbound streams
and fetches; an upstream that keeps sending heartbeats keeps the handler parked indefinitely, and each
parked handler holds one of Hull's 64 in-flight request slots. Measured in Hull: 64 clients that gave
up left 64 sockets in CLOSE_WAIT and locked out outbound HTTP for the whole app.

CLOSE_WAIT alone is not a leak: a server may legitimately finish a response after the client's FIN.
The defect is a suspended connection that **cannot observe** abandonment, so it never completes and
never releases its slot. What is missing is transport-liveness observation for a connection whose
application data is deliberately not being consumed.

## Decisions

| Question | Decision |
|---|---|
| Cancel a suspended HTTP/1.1 connection on a peer FIN? | Yes, by default, with a documented half-close exception |
| Enum or boolean for the server option? | Enum, `CANCEL` = 0 = default |
| Public `KL_EVENT_HANGUP`? | Yes, capability-gated, transport-level meaning only |
| `KL_EVENT_ERROR`? | Yes, report-only |
| `KL_EVENT_CAP_HANGUP` | Advertised per backend **implementation**, only where that implementation is tested against the full guarantee, never because the OS has a flag |
| IOCP | No undocumented `AFD_POLL`; a documented mechanism or the sweep fallback |
| WSAPoll | Decide from measurement (done: see the matrix) |
| Sweep fallback | Acceptable with bounded cost and explicit limitations |
| Fallback probe | **Option A** (existing `recv_peek`); Option B (`peer_state`) deferred, no new provider API |
| HTTP/2 | Out of scope (see Scope) |
| Version | 3.5.0, if the default-on behavior ships |

Layering: **HTTP decides what peer abandonment means; the event layer reports transport events; the
socket/provider layer preserves transport semantics.** No backend cancels anything, and no backend
knows about HTTP.

## Scope

In scope: HTTP/1.1 connections suspended with `kl_async_suspend`, on every event backend and the lwIP
and UEFI providers.

Out of scope:

- **HTTP/2.** An HTTP/2 handler cannot suspend: only the HTTP/1.1 connection sets
  `KlHttpRequest._server_ctx`, so `kl_http_request_conn()` returns NULL for an HTTP/2 request and
  `kl_async_suspend` refuses it. There is no suspended HTTP/2 stream to cancel.
- **A paused request body** (`kl_http_request_pause_body`). Not suspended, so not covered here; it
  reuses the capability since: on a readiness loop with `KL_EVENT_CAP_HANGUP` the paused connection's
  own registration is `KL_EVENT_HANGUP` instead of none (`kl_http_conn_body_interest`). A reset ends
  the body with `on_error`; a FIN is noted and the watch dropped (no policy option: a FIN does not end a
  paused body, the resume reads to the EOF). A paused body on a SUSPENDED connection is watched by
  this document's mechanism instead, so its policy applies: the default `CANCEL` ends the request on
  a FIN; `RESET_ONLY` keeps it. Completion loops and the loops without the capability are not
  watched and not swept: a paused body there ends at the resume or its timeout.
- The client side (`KlHttpClient`), which owns its sockets and reads them.

## What a peer looks like on the wire

From the server, a client's `close()` and its `shutdown(SHUT_WR)` are the **same event**: one FIN.
Nothing distinguishes them. The probe confirms a legitimate half-close on every platform: after the
FIN the server's write succeeds and the client receives it. The half-close exception is therefore a
policy choice, not a detection. A reset (RST) always means the peer is gone.

## Capability matrix (measured)

Probes: `tools/hangup_probe/` on the `diag/hangup-probe` branch (diagnostic only; not built, not
shipped). Each row arms the watch on the server's accepted socket **before** the peer acts, never
reads, counts re-reports over 1000 zero-timeout waits, and reads `SO_ERROR` last. Runners (GitHub,
2026-11-23): Ubuntu 26.04.1, kernel 7.0.0-1020-azure, x86_64; macOS 26.7.2 (Darwin 25.6.0), arm64;
Windows 10.0.26100, x86_64. The Linux results also match a local Linux 5.10 run, the macOS ones a
local macOS run.

| Peer action | epoll `EPOLLRDHUP` + `EPOLLET` | Linux poll `POLLRDHUP` | io_uring `POLL_ADD(POLLRDHUP)` | kqueue `EVFILT_READ` + `EV_CLEAR` | WSAPoll, `events = 0` | macOS poll, no interest | IOCP 1-byte `MSG_PEEK` receive |
|---|---|---|---|---|---|---|---|
| FIN (close, or half-close) | RDHUP | RDHUP | RDHUP | `EV_EOF`, `fflags` 0 | HUP | nothing | 0 bytes |
| FIN behind unread request bytes | RDHUP | RDHUP | RDHUP | `EV_EOF`, `fflags` 0, `data` 27 | HUP | nothing | 1 byte: FIN hidden |
| RST | RDHUP HUP ERR | HUP ERR RDHUP | HUP ERR RDHUP | `EV_EOF`, `fflags` 54 (ECONNRESET) | HUP ERR | nothing | error 64 |
| RST behind unread bytes | RDHUP HUP ERR | HUP ERR RDHUP | HUP ERR RDHUP | `EV_EOF`, `fflags` 54 | HUP ERR | nothing | 1 byte: reset hidden |
| Pipelined bytes, no close | nothing | nothing | nothing (stays armed) | one report, `EV_EOF` 0 | nothing | nothing | 1 byte |
| FIN, then later RST | RDHUP, then RDHUP HUP ERR | RDHUP, then HUP ERR RDHUP | RDHUP (one-shot) | `EV_EOF`, then `fflags` 54 | HUP, then HUP (no ERR) | nothing | 0 bytes |
| Re-reports after the first (spin) | 0 | **1000/1000** | re-arming completes at once | 0 | **1000/1000** | n/a | every re-post completes at once once FIN or data is present |

Not in the table:

- epoll in level-triggered mode re-reports 1000/1000; Keel's epoll backend is already edge-triggered
  (`EPOLLET`), and its kqueue backend already uses `EV_CLEAR`.
- macOS poll with `POLLIN` reports `IN HUP` on a FIN but re-reports pipelined data forever.
- IOCP zero-byte receive: completes with 0 bytes for a FIN **and** for data, so it cannot tell them
  apart. Reset: error 64.
- `MSG_PEEK` (all platforms): 0 on a FIN with nothing queued, 1 byte when anything is queued (the FIN
  is hidden), `ECONNRESET`/10054 after a reset.
- `SO_ERROR`: `ECONNRESET` on Linux and macOS only if no one read it first (reading clears it; after
  FIN then RST, Linux reports `EPIPE`). **On Windows it stays 0 after a reset.** It cannot classify a
  hang-up portably.

Conclusions:

1. A clean close never produces HUP or ERR on the POSIX mechanisms. A policy of "cancel on HUP/ERR
   only" misses every client that closed cleanly: the CLOSE_WAIT case Hull measured.
2. Every mechanism that reports a hang-up also reports a reset distinctly: ERR on epoll, poll,
   io_uring and WSAPoll, a non-zero `fflags` on kqueue, an error completion on IOCP. The backend that
   saw the event is the right place to classify it.
3. epoll, Linux poll, io_uring, kqueue and WSAPoll all see a FIN behind unread bytes without consuming
   them, and none reports pipelined bytes as a hang-up.
4. Linux poll and WSAPoll are level-triggered and spin unless the backend disarms after reporting.
   io_uring's poll is one-shot, and re-arming after a FIN completes at once.
5. macOS/BSD poll cannot watch for a hang-up at all.
6. IOCP's documented receives cannot be a persistent watch: once a FIN or any byte is present, every
   re-post completes at once.

**WSAPoll on IOCP-associated sockets** (measured, [run 45238424264](https://github.com/artalis-io/keel/actions/runs/45238424264)): the server socket was accepted the way Keel's IOCP backend
does it (`AcceptEx`, `SO_UPDATE_ACCEPT_CONTEXT`, associated with a completion port, no notification
modes). `WSAPoll(events = 0)` reported exactly as on a plain socket in every state tested: associated
with nothing posted, after a completed and dequeued send, and with a zero-byte receive posted (both
while its completion was queued and after dequeuing it). FIN and FIN behind unread bytes: HUP. Reset
and reset behind unread bytes: HUP ERR. Pipelined bytes: nothing. On Windows a reset discards queued
data, so the peek reports 10054 even for a reset behind unread bytes; a FIN behind unread bytes stays
hidden from the peek.

Still reasoned, not measured: lwIP (raw and sockets), UEFI, and `CancelIoEx` of a pending peek (the
probe never left one pending to cancel; the decided design posts no peek).

## Design

### Event axis: transport observation only

Two report bits and one interest bit in the public `KlEventMask`:

```c
KL_EVENT_HANGUP = 4,  /* interest: report the peer's write-side shutdown or a transport failure,
                         never readable data.
                         report: the peer shut down its sending direction (FIN), or the connection
                         failed. Says nothing about whether the socket can still be written. */
KL_EVENT_ERROR  = 8   /* report only: the transport reported an error (a reset), as classified by
                         the backend from what it observed. */
```

And one capability bit, which is a **verified guarantee**, not merely support for a platform flag:

```c
#define KL_EVENT_CAP_HANGUP (1u << 3)
/* With HANGUP interest and no READ interest, the backend
 *   - reports a FIN, including one behind unread bytes,
 *   - reports a reset with KL_EVENT_ERROR,
 *   - never reports readable data,
 *   - reports each transition once (no re-report until the next kl_event_mod).
 * Each backend that sets it carries tests for all four. */
```

Reading the report:

| Reported | Meaning |
|---|---|
| `HANGUP` | the peer shut down its sending direction (a FIN); the socket may still be writable |
| `HANGUP \| ERROR` | the connection failed (a reset or another transport error) |
| `ERROR` alone | never reported |

Rules that keep the bits from changing existing behavior:

- `KL_EVENT_ERROR` is **report-only**. It cannot be requested; passing it as interest is ignored.
- `HANGUP` and `ERROR` are reported **only to a registration whose interest includes
  `KL_EVENT_HANGUP`**. A registration with READ or WRITE interest is reported exactly as today (a
  backend keeps folding HUP/ERR into READ for it), so every existing callback sees the same masks.
  Every in-tree consumer tests individual READ/WRITE bits; none compares a whole mask.
- The event layer has no error callback of its own, so no second terminal notification is created.
  The one terminal path is the server's `kl_async_cancel`, which is already idempotent
  (exactly one `on_cancel`).
- The event layer never cancels and never interprets a FIN. A runtime-injected `KlEventOps` that
  predates these bits does not advertise the capability, so the server never asks it for HANGUP and
  it keeps working unchanged.

Per-backend mapping (measured unless marked):

As implemented (the consumer removes the watch on its first report; see Implementation notes):

| Backend | HANGUP interest | Reported as HANGUP | Adds ERROR | Re-report | CAP_HANGUP |
|---|---|---|---|---|---|
| epoll | `EPOLLRDHUP \| EPOLLET`, udata marked | RDHUP, HUP or ERR | ERR or HUP | edge-triggered: once | yes |
| kqueue | `EVFILT_READ` + `EV_CLEAR`, udata marked; a report without `EV_EOF` is swallowed (one wake per data arrival, no spin) | `EV_EOF` | `fflags` != 0 | once | yes |
| poll (native Linux) | `POLLRDHUP` | RDHUP, HUP or ERR | ERR or HUP | every wait until removed | yes |
| poll (other hosts, Cosmopolitan) | none | n/a | n/a | n/a | no: sweep |
| WSAPoll | `events = 0`, udata marked | HUP | ERR | every wait until removed | yes |
| io_uring | the watcher relay's one-shot `POLL_ADD(POLLRDHUP)` | the completion | ERR or HUP | one-shot | yes |
| pollcomp | the watcher relay's host poll, `POLLRDHUP` on native Linux | as Linux poll | as Linux poll | every wait until removed | native Linux yes, else no |
| IOCP | none: no posted watch | n/a | n/a | n/a | no: sweep |
| lwIP raw | none (not measured) | n/a | n/a | n/a | no: sweep, whose peek always fails there |
| UEFI | none (not measured) | n/a | n/a | n/a | no: sweep |

### Socket axis: the fallback probe (Option A chosen)

The sweep needs a synchronous point query per socket that never blocks and never consumes data. It
is used **only** for connections whose loop lacks `KL_EVENT_CAP_HANGUP`; a connection is watched by the
event backend or probed by the sweep, never both. So the query does not duplicate the event
backend's responsibility: it covers exactly the backends that cannot carry that responsibility.

Two options.

**Option A: existing `recv_peek` only, no new interface.** The sweep calls `recv_peek(fd, buf, 1)`:

| `recv_peek` result | Meaning to the sweep |
|---|---|
| 0 | FIN observed, nothing queued in front of it |
| error, connection reset class | transport failure |
| 1 byte | **indeterminate**: data is queued, and any FIN behind it is hidden |
| would-block | no terminal condition observed |
| other error | indeterminate |

This expresses FIN, failure and indeterminate correctly. What it cannot express is a FIN or reset
**behind queued bytes**, and on Windows it gives up the measured precision of WSAPoll. Note the
second-to-last row: "no terminal condition observed" from a peek is accurate (nothing is queued and no
FIN has arrived), but it is not a statement that the peer is connected.

**Option B: an optional provider operation with an explicit result.**

```c
typedef enum {
    KL_PEER_UNSUPPORTED   = 0, /* the provider cannot query this socket */
    KL_PEER_INDETERMINATE = 1, /* queried, but the answer is hidden (e.g. bytes queued ahead of a FIN) */
    KL_PEER_NO_TERMINAL   = 2, /* queried; no FIN and no failure observed. NOT a liveness guarantee */
    KL_PEER_WRITE_SHUTDOWN= 3, /* the peer shut down its sending direction (FIN) */
    KL_PEER_FAILED        = 4  /* transport failure (reset) */
} KlPeerState;

/* Optional. Non-blocking; never consumes, never changes socket state. NULL: the sweep uses
 * recv_peek per Option A. */
KlPeerState (*peer_state)(void *ctx, KlSocketHandle fd);
```

Zero is UNSUPPORTED, so a zeroed or partly initialized result never reads as "fine". No value means
"connected": the strongest non-terminal answer is NO_TERMINAL.

| Provider | Implementation | FIN behind unread bytes |
|---|---|---|
| POSIX on Linux | `poll(POLLRDHUP, 0)`: RDHUP = WRITE_SHUTDOWN, HUP/ERR = FAILED, nothing = NO_TERMINAL | **seen** (measured) |
| POSIX elsewhere | NULL (Option A's `recv_peek`) | not seen |
| Winsock | `WSAPoll(events = 0, 0)`: HUP = WRITE_SHUTDOWN, HUP ERR = FAILED, nothing = NO_TERMINAL | **seen** on a plain socket (measured); **unverified** on an IOCP-associated socket |
| lwIP raw (reasoned) | `closed` / `dead` flags | seen |
| UEFI (reasoned) | `EFI_TCP4.GetModeData`: CloseWait or later = WRITE_SHUTDOWN, a reset state = FAILED | seen |

What B buys over A, concretely: on Windows (IOCP and, as a fallback, WSAPoll) and on UEFI, a FIN
behind pipelined bytes becomes observable within one sweep interval instead of only at the op's
deadline. On Linux it matters only where the loop lacks CAP_HANGUP (an injected backend), since every
built-in Linux backend has it. On macOS/BSD poll it buys nothing.

**Decision: Option A.** No new provider API. Option B is deferred: it would be reconsidered only if
measurement shows a compelling correctness or operational reason, and only after its implementation
has been shown to work. Option A's blind spot (a FIN or reset behind queued bytes) is documented, and
its consequence depends on the op's deadline (next section).

### HTTP policy: what abandonment means

New option, appended to `KlHttpServerConfig`, zero meaning the decided default:

```c
typedef enum {
    KL_HTTP_SUSPEND_HANGUP_CANCEL     = 0, /* default: a FIN or a reset cancels the suspended op */
    KL_HTTP_SUSPEND_HANGUP_RESET_ONLY = 1, /* half-close kept: only a reset cancels */
    KL_HTTP_SUSPEND_HANGUP_OFF        = 2  /* today's behavior: nothing is watched */
} KlHttpSuspendHangup;
```

1. **Suspend.** If the policy is not OFF and the loop has `KL_EVENT_CAP_HANGUP`:
   `kl_event_mod(fd, KL_EVENT_HANGUP)` instead of `kl_event_del`. Otherwise remove the fd as today;
   the connection is covered by the sweep (unless OFF).
2. **A HANGUP report on a SUSPENDED connection.**
   - With ERROR, or under CANCEL: `kl_async_cancel` (the existing exactly-one-terminal guard: one
     `on_cancel`, the connection closed, nothing written).
   - FIN under RESET_ONLY: keep the op and record `peer_fin`, so the response, once resumed, is
     written and the connection closed rather than kept alive. A later reset is still observable on
     the edge-triggered backends (measured: epoll and kqueue report it again). On the level-triggered
     and one-shot backends the report has disarmed the watch, so the connection moves to the sweep for
     the reset. Exception, measured: on Windows a reset after a FIN adds no ERR to WSAPoll and the
     peek still shows EOF, so a reset after a half-close is not observable there; the op's deadline
     bounds it.
3. **Sweep fallback.** One timer per server at a fixed interval (default 1 s), scheduled only while at
   least one suspended connection needs it, never per loop iteration. Each tick walks the server's
   list of pending ops (`s->async_ops`, which a retired op has already left), skips connections the
   loop is watching, and calls `recv_peek` (Option A) once per connection. Never blocking, never
   consuming. Nothing is probed after cancel, resume or `kl_http_server_free` (the timer is cancelled
   with the last such connection). An indeterminate answer changes nothing; the connection is probed
   again next tick.
   **Limitation, stated as such:** the one-interval figure is the maximum delay only where the probe
   can see the condition. A FIN or reset behind unread bytes is invisible to the peek, however short
   the interval. See Deadlines for what then bounds the connection.
4. **Resume** (`kl_async_complete`): re-arm from a registered fd (the existing `async_rearm` already
   falls back from add to modify). On io_uring, remove the posted poll before
   `kl_http_comp_resume`, with the existing `comp_ops` / `comp_closing` accounting so the slot is
   released only after its last completion.
5. **Timeouts:** unchanged. A suspended connection stays exempt from the idle sweep; only a hang-up,
   an error or the op's own deadline ends it.
6. **Ordering:** the cancel runs from the loop's I/O processing (or the sweep timer), outside any
   dispatch frame for that connection. The `on_cancel` contract in `async.h` already covers this.

### Deadlines: no eventual-cleanup guarantee on the fallback

Verified in the code: **Keel does not guarantee a finite deadline for a suspended op.**
`KlAsyncOp.deadline_ms` is documented as "0 = no deadline", and both run loops (`http_server.c`,
`http_server_core.c`) skip an op whose deadline is 0. An expired deadline that is neither resolved
nor re-armed cancels its suspension; a suspension with no deadline, or one re-armed indefinitely, is
unbounded by application choice (`docs/contracts/async_lifecycle.md`).

Consequence: where detection is impossible (a FIN or reset behind unread bytes, on a connection
covered only by the sweep, or the Windows reset-after-half-close case above), **the fallback cannot
guarantee eventual cleanup**. An op with no deadline can then stay suspended, and its socket in
CLOSE_WAIT, indefinitely. The connections exposed are those whose loop lacks `KL_EVENT_CAP_HANGUP`
(macOS/BSD poll including Cosmopolitan builds there, IOCP, UEFI, lwIP sockets, injected backends)
**and** that have bytes queued behind the FIN. With the decided capability set, every built-in Linux
backend, kqueue and WSAPoll detect it directly.

What this means for Hull's case: a client that sends one request and then closes leaves nothing
queued, so the peek sees the FIN. The blind spot needs the client to have sent more bytes after the
request the handler suspended on (a pipelined request, or body bytes the handler has not read). Hull's
own cap on a stream's total life (10 min by default) is the deadline that bounds it there. The upgrade
notes will tell embedders that, on fallback backends, a finite `deadline_ms` is the only guarantee of
eventual cleanup.

### TLS

Detection is at the transport. A peer that sends `close_notify` and then FIN is detected by the FIN.
`close_notify` with the TCP connection left open is not detected: it is application data in a TLS
record, and reading it would consume the stream. Such a connection ends at the op's deadline.

### What does not change

- Pipelined requests and body bytes are never read while suspended, and never wake the loop
  repeatedly.
- `kl_http_server_free` with suspended ops: unchanged (it cancels every pending op).
- Source compatibility: appended enum members, an appended config field whose zero value is the
  decided default, and report and capability bits; no new provider operation (Option A). Behavior change: by default a
  suspended op whose client closes is cancelled instead of running to completion. Minor release with
  an upgrade note.

## Tests

Event backends (one set per CAP_HANGUP backend, proving the guarantee rather than the flag):

- FIN, and FIN behind unread bytes: one HANGUP, no ERROR; the bytes are still readable afterwards.
- Reset, and reset behind unread bytes: HANGUP with ERROR.
- Pipelined bytes only: no report; loop wake count stays flat over a wait period.
- No re-report until the next `kl_event_mod`.

Fallback probe (`recv_peek`, Option A): the same scenarios, expecting an indeterminate answer where a FIN is hidden and never a terminal answer for pipelined bytes alone.

Server (mapped to Hull's list):

- Client closes while suspended: `on_cancel` once, socket closed, nothing written; every backend, the
  fallback ones through the sweep.
- Client half-closes while suspended: cancelled under CANCEL; under RESET_ONLY the op survives, the
  response is delivered and the connection then closes.
- Reset while suspended: cancelled under CANCEL and RESET_ONLY; untouched under OFF.
- Pipelined request while suspended: no spin, not consumed, served after resume.
- TLS client closes while suspended (mbedTLS e2e).
- `kl_async_complete` racing a hang-up in the same tick: exactly one terminal.
- `kl_http_server_free` with suspended ops after hang-ups; no probe after free.
- Many suspended connections (for example 1000) on a fallback backend: sweep cost per tick measured
  and reported (time per tick, probes per tick). The test asserts structural bounds that do not depend
  on runner speed (one probe per connection per tick, no probe for a retired op, no tick with no
  fallback connection), not a universal CPU threshold.
- OFF: today's behavior, byte for byte.
- An injected `KlEventOps` without CAP_HANGUP: sweep fallback.

## Open questions

Decided in review: `KL_EVENT_ERROR` (report-only), the fallback probe (Option A) and IOCP (sweep only). Remaining:

1. **IOCP.** Decided: sweep only, no posted watch, Option A's peek. Measured since: WSAPoll works
   unchanged on IOCP-associated sockets, so a future Option B could close IOCP's one blind spot (a FIN
   behind unread bytes). That is recorded as evidence, not as a decision to add B.
2. **lwIP and UEFI** stay reasoned until their integration tests exercise the scenarios.
3. **Sweep interval** fixed at 1 s, or a server option.
