---------------------------- MODULE H2Linger ----------------------------
(***************************************************************************)
(* The graceful close of one KEEL server connection after it enters the    *)
(* lingering half-close (KL_HTTP_CONN_DRAINING): the TLS close_notify, the  *)
(* half-close, the bounded discard of what the client still sends, the     *)
(* deadline, and the release, on a readiness loop (Model = "R") or a        *)
(* completion loop (Model = "C"). One connection slot and one event-loop    *)
(* thread: every action is one step of that thread or of the environment,   *)
(* and single-threaded loop ownership is what makes each action atomic.     *)
(* See README.md for the abstractions, bounds and fairness.                 *)
(***************************************************************************)

\* Models: (a source file, then the symbols in it this spec abstracts; tools/check_tla_sync.sh fails
\*         when one no longer exists in its file, and when a file changes without this spec or a
\*         recorded "model unchanged" note; see verification/tla/README.md)
\*   src/protocols/http/http_connection.c: conn_graceful_half_close conn_enter_linger kl_internal_http_conn_begin_linger kl_internal_http_conn_begin_drain kl_internal_http_conn_drain_on_writable KL_HTTP_TLS_SHUTDOWN_TRIES kl_internal_http_conn_drain_interest kl_internal_http_conn_drain_step kl_internal_http_conn_drain_restart kl_internal_http_conn_comp_note_progress conn_drain_ingest kl_internal_http_conn_release kl_internal_http_conn_pool_free
\*   src/protocols/http/http_conn_internal.h: drain_deadline_ms drain_window_ms tls_shutdown_sent tls_shutdown_pending tls_shutdown_tries comp_tlsq_then_shutwr comp_tlsq_then_close comp_closing comp_ops comp_progress_seen comp_gen
\*   src/protocols/http/http_server_core.c: kl_internal_http_server_conn_release kl_internal_http_server_sweep_conn_timeouts server_h2_finish kl_http_server_free kl_internal_http_conn_comp_note_progress
\*   src/protocols/http/http_server.c: kl_http_server_run event_gen comp_gen kl_internal_http_conn_drain_on_writable kl_internal_http_conn_drain_step
\*   src/protocols/http/completion_http_server.c: comp_drain_receive kl_internal_http_comp_linger comp_tlsq_settle comp_on_write comp_on_read comp_drain_ingest_closed kl_internal_comp_tls_read_failed kl_internal_comp_close_after_output kl_internal_http_conn_drain_restart kl_internal_http_conn_comp_note_progress
\*   src/protocols/http2/http2_server.c: h2_session_done h2_finish_done kl_internal_http2_server_feed kl_http2_server_on_readable kl_http2_server_on_writable kl_http2_server_done_hook kl_http2_server_finish_hook
\*   src/protocols/http2/completion_http2.c: kl_internal_comp_http2_drive kl_internal_http_comp_linger kl_internal_comp_tls_read_failed
\*   include/keel/stream_detail.h: send_progress
\* End of models.
\*
\* Action map (one line each; the symbols above):
\*   Enter           conn_graceful_half_close via conn_enter_linger / kl_internal_http_conn_begin_linger,
\*                   reached from h2_finish_done (a done session: kl_internal_http2_server_feed,
\*                   kl_http2_server_on_readable / _on_writable, kl_internal_comp_http2_drive; the sweep's
\*                   kl_http2_server_finish_hook via server_h2_finish);
\*                   completion: comp_drain_receive via kl_internal_http_comp_linger (the output queued, the
\*                   half-close left to the queue: comp_tlsq_then_shutwr)
\*   RWritable       kl_internal_http_conn_drain_on_writable, capped by KL_HTTP_TLS_SHUTDOWN_TRIES; a WRITE
\*                   report arrives only while pending (kl_internal_http_conn_drain_interest)
\*   RStep           kl_internal_http_conn_drain_step (deadline first, then one bounded read)
\*   RCapture        kl_http_server_run's event_gen snapshot of a connection's comp_gen
\*   RDispatch       kl_http_server_run's dispatch, its comp_gen guard, then RWritable or RStep
\*   RSweep          kl_internal_http_server_sweep_conn_timeouts, DRAINING branch, readiness
\*   Release         kl_internal_http_conn_release (close_notify only if never sent or still pending), comp_gen++
\*   ReqRel          kl_internal_http_server_conn_release: a comp_closing early return; comp_ops > 0 sets
\*                   comp_closing and cancels; else Release
\*   CloseAfterOutput kl_internal_comp_close_after_output (CLOSED + comp_tlsq_then_close, the idle clock reset)
\*   CSendProgress   a posted send moves part of the queue (send_progress grows; the client reads)
\*   CSendOk         comp_on_write -> comp_tlsq_settle: then_close, or the half-close and
\*                   kl_internal_http_conn_drain_restart
\*   CDoneClosing    comp_on_write / comp_on_read of a comp_closing connection; the last releases
\*   CRecv           comp_on_read (closing, EOF, CLOSED, the DRAINING branches, kl_internal_comp_tls_read_failed,
\*                   conn_drain_ingest's deadline, the linger's cap). Both DRAINING branches (TLS and
\*                   plaintext) first count send progress (kl_internal_http_conn_comp_note_progress); a
\*                   deadline that still passed releases now (comp_drain_ingest_closed), any other end
\*                   closes after output (kl_internal_comp_close_after_output), so one action stands for both
\*   CSweepDeadline  kl_internal_http_server_sweep_conn_timeouts, DRAINING branch, completion: a send that
\*                   moved while comp_tlsq_then_shutwr restarts the deadline
\*                   (kl_internal_http_conn_comp_note_progress -> kl_internal_http_conn_drain_restart), else the deadline
\*                   releases (ReqRel)
\*   CSweepIdle      the same sweep, CLOSED + comp_tlsq_then_close past its idle timeout
\*   Free            kl_http_server_free: the event ctx (no callback after), then kl_internal_http_conn_pool_free
\*   Tick            kl_monotonic_ms passes the deadline (drain_deadline_ms, or the idle timeout)

EXTENDS Naturals

CONSTANTS Model, Tries, InputComplete,
          Q,                         \* pieces of output queued ahead of the half-close (completion)
          BugReleaseRepeatsCN,       \* release ignores tls_shutdown_sent (sends the alert again)
          BugCompleteIgnoresPending, \* drain_step would-block closes despite a pending alert
          BugNoGenGuard,             \* dispatch acts on a batch event of a released slot
          BugDeadlineNoOpCheck,      \* completion deadline returns the slot with ops posted
          BugDeadlineWaitsForAlert,  \* drain_step ignores the deadline while the alert pends
          BugDeadlineIgnoresProgress,\* completion deadline counts from the linger's start only
                                     \* (no restart on progress or once the output is out)
          BugRecvClosesOverTail      \* the plaintext drain receive checks the deadline without
                                     \* counting progress, and closes over the queued output

VARIABLES phase, sent, pending, shutwr, tries, expired, peerEnded, sendPosted, recvPosted,
          closing, thenClose, thenShutwr, gen, ends, cnBad, relWithOps, dropAlert,
          evQueued, evGen, late,
          qleft, progress, cut

core == <<phase, sent, pending, shutwr, tries, expired, peerEnded, sendPosted, recvPosted,
          closing, thenClose, thenShutwr, gen, ends, cnBad, relWithOps, dropAlert>>
aux  == <<evQueued, evGen, late>>
fx   == <<qleft, progress, cut>>
vars == <<core, aux, fx>>

ops == (IF sendPosted THEN 1 ELSE 0) + (IF recvPosted THEN 1 ELSE 0)
Terminated == phase \in {"RELEASED", "FREED"}

Init == /\ phase = "OPEN" /\ sent = FALSE /\ pending = FALSE /\ shutwr = FALSE /\ tries = 0
        /\ expired = FALSE /\ peerEnded = FALSE /\ sendPosted = FALSE /\ recvPosted = FALSE
        /\ closing = FALSE /\ thenClose = FALSE /\ thenShutwr = FALSE /\ gen = 0
        /\ ends = 0 /\ cnBad = FALSE /\ relWithOps = FALSE /\ dropAlert = FALSE
        /\ evQueued = FALSE /\ evGen = 0 /\ late = FALSE
        /\ qleft = 0 /\ progress = FALSE /\ cut = FALSE

(* kl_internal_http_conn_release, given the posted flags AFTER the triggering completion retired (sp, rp).
   close_notify only if never sent or still pending. *)
Release(sp, rp) ==
    /\ cnBad' = (cnBad \/ ((BugReleaseRepeatsCN \/ ~sent \/ pending) /\ shutwr))
    /\ relWithOps' = (relWithOps \/ sp \/ rp)
    /\ dropAlert' = (dropAlert \/ (pending /\ ~expired /\ ~peerEnded))
    /\ ends' = ends + 1
    /\ gen' = 1 - gen
    /\ phase' = "RELEASED"
    /\ closing' = FALSE /\ pending' = FALSE /\ sent' = FALSE /\ tries' = 0
    /\ thenClose' = FALSE /\ thenShutwr' = FALSE
    /\ sendPosted' = sp /\ recvPosted' = rp     \* a buggy early release leaves them to complete
    /\ UNCHANGED <<shutwr, expired, peerEnded>>

(* kl_internal_http_server_conn_release on a completion loop, posted flags sp, rp. *)
ReqRel(sp, rp) ==
    IF closing
    THEN /\ sendPosted' = sp /\ recvPosted' = rp
         /\ UNCHANGED <<phase, sent, pending, shutwr, tries, expired, peerEnded, closing,
                        thenClose, thenShutwr, gen, ends, cnBad, relWithOps, dropAlert>>
    ELSE IF sp \/ rp
         THEN /\ closing' = TRUE /\ sendPosted' = sp /\ recvPosted' = rp
              /\ UNCHANGED <<phase, sent, pending, shutwr, tries, expired, peerEnded,
                             thenClose, thenShutwr, gen, ends, cnBad, relWithOps, dropAlert>>
         ELSE Release(sp, rp)

(* kl_internal_comp_close_after_output: output queued -> CLOSED + then_close, the idle clock restarted. *)
CloseAfterOutput(sp, rp) ==
    IF sp
    THEN /\ phase' = "CLOSED_TC" /\ thenClose' = TRUE /\ sendPosted' = sp /\ recvPosted' = rp
         /\ expired' = FALSE
         /\ UNCHANGED <<sent, pending, shutwr, tries, peerEnded, closing, thenShutwr,
                        gen, ends, cnBad, relWithOps, dropAlert>>
    ELSE ReqRel(sp, rp)

KeepCore == UNCHANGED core

(* ---------------- entering the linger ---------------- *)
Enter ==
    /\ phase = "OPEN"
    /\ phase' = "LINGER" /\ sent' = TRUE
    /\ \E r \in {"OK", "WANT_WRITE", "ERROR"}, queued \in BOOLEAN:
         IF Model = "R"
         THEN /\ pending' = (r = "WANT_WRITE") /\ shutwr' = (r /= "WANT_WRITE")
              /\ UNCHANGED <<sendPosted, recvPosted, thenShutwr>>
              /\ qleft' = 0
         ELSE /\ pending' = FALSE                  \* the ring; a refusal is only "abandoned"
              /\ sendPosted' = queued /\ thenShutwr' = queued /\ shutwr' = ~queued
              /\ recvPosted' = TRUE
              /\ qleft' = IF queued THEN Q ELSE 0
    /\ UNCHANGED <<tries, expired, peerEnded, closing, thenClose, gen, ends, cnBad, relWithOps,
                   dropAlert>>
    /\ UNCHANGED aux /\ UNCHANGED <<progress, cut>>

(* ---------------- environment ---------------- *)
Tick == /\ ~expired /\ expired' = TRUE
        /\ UNCHANGED <<phase, sent, pending, shutwr, tries, peerEnded, sendPosted, recvPosted,
                       closing, thenClose, thenShutwr, gen, ends, cnBad, relWithOps, dropAlert>>
        /\ UNCHANGED aux /\ UNCHANGED fx
PeerEnd == /\ ~peerEnded /\ peerEnded' = TRUE
           /\ UNCHANGED <<phase, sent, pending, shutwr, tries, expired, sendPosted, recvPosted,
                          closing, thenClose, thenShutwr, gen, ends, cnBad, relWithOps,
                          dropAlert>>
           /\ UNCHANGED aux /\ UNCHANGED fx

(* kl_http_server_free: event-ctx free (posted ops gone, no callback after), then
   kl_internal_http_conn_pool_free: close_notify only if never sent or pending. *)
Free ==
    /\ phase /= "FREED"
    /\ IF phase \in {"OPEN", "LINGER", "CLOSED_TC"}
       THEN /\ cnBad' = (cnBad \/ ((BugReleaseRepeatsCN \/ ~sent \/ pending) /\ shutwr))
            /\ ends' = ends + 1
       ELSE UNCHANGED <<cnBad, ends>>
    /\ phase' = "FREED" /\ sendPosted' = FALSE /\ recvPosted' = FALSE /\ evQueued' = FALSE
    /\ UNCHANGED <<sent, pending, shutwr, tries, expired, peerEnded, closing, thenClose,
                   thenShutwr, gen, relWithOps, dropAlert, evGen, late>>
    /\ UNCHANGED fx

(* ---------------- readiness ---------------- *)
(* kl_internal_http_conn_drain_step: the deadline first, then one bounded read. *)
RStep ==
    IF expired /\ ~(BugDeadlineWaitsForAlert /\ pending)
    THEN Release(FALSE, FALSE)                                  \* "deadline-step"
    ELSE \E res \in {"data", "eof", "wouldblock", "error"}:
           /\ (res \in {"eof", "error"}) => peerEnded
           /\ IF res \in {"eof", "error"} THEN Release(FALSE, FALSE)
              ELSE IF res = "wouldblock" /\ InputComplete /\ (BugCompleteIgnoresPending \/ ~pending)
                   THEN Release(FALSE, FALSE)                   \* "wouldblock-complete"
                   ELSE KeepCore

(* kl_internal_http_conn_drain_on_writable; a WRITE report arrives only while pending. *)
RWritable ==
    \E r \in {"OK", "WANT_WRITE", "ERROR"}:
      /\ cnBad' = (cnBad \/ shutwr)
      /\ IF r = "WANT_WRITE" /\ tries + 1 < Tries
         THEN /\ tries' = tries + 1 /\ UNCHANGED <<pending, shutwr>>
         ELSE /\ pending' = FALSE /\ shutwr' = TRUE
              /\ tries' = IF r = "WANT_WRITE" THEN tries + 1 ELSE tries
      /\ UNCHANGED <<phase, sent, expired, peerEnded, sendPosted, recvPosted, closing,
                     thenClose, thenShutwr, gen, ends, relWithOps, dropAlert>>

RCapture == /\ Model = "R" /\ phase = "LINGER" /\ ~evQueued
            /\ evQueued' = TRUE /\ evGen' = gen /\ late' = late
            /\ KeepCore /\ UNCHANGED fx

(* The dispatch of a captured event: the comp_gen guard, then the drain. *)
RDispatch ==
    /\ Model = "R" /\ evQueued /\ evQueued' = FALSE /\ evGen' = evGen
    /\ UNCHANGED fx
    /\ IF evGen /= gen /\ ~BugNoGenGuard
       THEN /\ late' = late /\ KeepCore                         \* stale: continue
       ELSE /\ late' = (late \/ Terminated)
            /\ IF Terminated THEN Release(FALSE, FALSE)         \* only with the bug
               ELSE \/ (pending /\ RWritable)
                    \/ RStep

(* The sweep's DRAINING branch, every loop iteration. *)
RSweep == /\ Model = "R" /\ phase = "LINGER" /\ RStep /\ UNCHANGED aux /\ UNCHANGED fx

(* ---------------- completion ---------------- *)
(* A posted send moves part of the queue because the client read some of it (send_progress). *)
CSendProgress ==
    /\ Model = "C" /\ sendPosted /\ ~closing /\ ~Terminated /\ qleft > 1
    /\ qleft' = qleft - 1 /\ progress' = TRUE /\ cut' = cut
    /\ KeepCore /\ UNCHANGED aux

(* The queue's last send completes because the client read: comp_on_write -> comp_tlsq_settle. *)
CSendOk ==
    /\ Model = "C" /\ sendPosted /\ ~closing /\ phase /= "FREED" /\ qleft <= 1
    /\ late' = (late \/ Terminated) /\ UNCHANGED <<evQueued, evGen>>
    /\ qleft' = 0 /\ cut' = cut
    /\ IF Terminated
       THEN /\ sendPosted' = FALSE /\ progress' = progress
            /\ UNCHANGED <<phase, sent, pending, shutwr, tries, expired, peerEnded, recvPosted,
                           closing, thenClose, thenShutwr, gen, ends, cnBad, relWithOps, dropAlert>>
       ELSE IF thenClose
            THEN /\ progress' = TRUE /\ ReqRel(FALSE, recvPosted)    \* settle: then_close
            ELSE /\ sendPosted' = FALSE /\ progress' = TRUE
                 /\ shutwr' = (shutwr \/ thenShutwr) /\ thenShutwr' = FALSE
                 \* settle: the half-close, then kl_internal_http_conn_drain_restart (the output is out)
                 /\ expired' = IF thenShutwr /\ ~BugDeadlineIgnoresProgress THEN FALSE ELSE expired
                 /\ UNCHANGED <<phase, sent, pending, tries, peerEnded, recvPosted,
                                closing, thenClose, gen, ends, cnBad, relWithOps, dropAlert>>

(* A completion of a closing connection (cancelled, or one that raced the cancel). The last one
   ends the connection. *)
CDoneClosing(isSend) ==
    /\ Model = "C" /\ closing /\ phase /= "FREED"
    /\ IF isSend THEN sendPosted ELSE recvPosted
    /\ UNCHANGED aux /\ UNCHANGED fx
    /\ LET sp == IF isSend THEN FALSE ELSE sendPosted
           rp == IF isSend THEN recvPosted ELSE FALSE
       IN IF ~sp /\ ~rp THEN Release(sp, rp)
          ELSE /\ sendPosted' = sp /\ recvPosted' = rp
               /\ UNCHANGED <<phase, sent, pending, shutwr, tries, expired, peerEnded, closing,
                              thenClose, thenShutwr, gen, ends, cnBad, relWithOps, dropAlert>>

(* A receive completes on its own (comp_on_read, not closing). In a linger it counts the send
   progress first, as the sweep does (kl_internal_http_conn_comp_note_progress): progress while the output is
   queued ahead of the half-close restarts the deadline before conn_drain_ingest checks it. *)
CRecv ==
    /\ Model = "C" /\ recvPosted /\ ~closing /\ phase /= "FREED"
    /\ late' = (late \/ Terminated) /\ UNCHANGED <<evQueued, evGen>>
    /\ qleft' = qleft
    /\ LET restart == progress /\ thenShutwr /\ phase = "LINGER" /\ ~BugRecvClosesOverTail
           exp     == expired /\ ~restart
       IN
       /\ progress' = IF restart THEN FALSE ELSE progress
       /\ \E res \in {"data", "eof", "close_notify", "error"}:
         /\ (res /= "data") => peerEnded
         /\ IF Terminated
            THEN /\ recvPosted' = FALSE /\ cut' = cut
                 /\ UNCHANGED <<phase, sent, pending, shutwr, tries, expired, peerEnded,
                                sendPosted, closing, thenClose, thenShutwr, gen, ends, cnBad,
                                relWithOps, dropAlert>>
            ELSE IF phase = "CLOSED_TC"                        \* CLOSED, then_close: no re-post
            THEN /\ recvPosted' = FALSE /\ cut' = cut
                 /\ UNCHANGED <<phase, sent, pending, shutwr, tries, expired, peerEnded,
                                sendPosted, closing, thenClose, thenShutwr, gen, ends, cnBad,
                                relWithOps, dropAlert>>
            ELSE IF res = "error" THEN cut' = cut /\ ReqRel(sendPosted, FALSE)
            ELSE IF res \in {"eof", "close_notify"}
                 THEN cut' = cut /\ CloseAfterOutput(sendPosted, FALSE)
            ELSE IF exp                        \* deadline-ingest: the output stalled a window
                 THEN /\ cut' = (cut \/ (progress /\ thenShutwr /\ sendPosted))   \* (only with the bug)
                      /\ ReqRel(sendPosted, FALSE)    \* released now (comp_drain_ingest_closed)
            ELSE IF InputComplete               \* complete + short read: close after the output
                 THEN cut' = cut /\ CloseAfterOutput(sendPosted, FALSE)
            ELSE /\ cut' = cut
                 /\ expired' = exp                   \* restarted, or as it was
                 /\ \E stop \in BOOLEAN:            \* past the linger's cap?
                      /\ recvPosted' = ~stop         \* no re-post past it; else re-posted
                      /\ UNCHANGED <<phase, sent, pending, shutwr, tries, peerEnded, sendPosted,
                                     closing, thenClose, thenShutwr, gen, ends, cnBad, relWithOps,
                                     dropAlert>>

(* The sweep, DRAINING, completion. It consumes the send progress first (comp_progress_seen):
   progress while the output is queued ahead of the half-close restarts the deadline; otherwise a
   deadline that passed releases (cancelling what is posted). A repeat while closing is a no-op
   (ReqRel's early return) and is not modelled as a step. cut records a release that cancels queued
   output which moved since the previous sweep. *)
CSweepDeadline ==
    /\ Model = "C" /\ phase = "LINGER" /\ ~closing /\ (expired \/ progress) /\ UNCHANGED aux
    /\ progress' = FALSE /\ qleft' = qleft
    /\ IF progress /\ thenShutwr /\ ~BugDeadlineIgnoresProgress
       THEN /\ expired' = FALSE /\ cut' = cut                   \* kl_internal_http_conn_drain_restart
            /\ UNCHANGED <<phase, sent, pending, shutwr, tries, peerEnded, sendPosted, recvPosted,
                           closing, thenClose, thenShutwr, gen, ends, cnBad, relWithOps, dropAlert>>
       ELSE IF expired
            THEN /\ cut' = (cut \/ (progress /\ thenShutwr /\ sendPosted))
                 /\ IF BugDeadlineNoOpCheck THEN Release(sendPosted, recvPosted)
                    ELSE ReqRel(sendPosted, recvPosted)
            ELSE /\ cut' = cut /\ KeepCore
(* The sweep: CLOSED + then_close past its idle timeout; progress counts as activity first. *)
CSweepIdle ==
    /\ Model = "C" /\ phase = "CLOSED_TC" /\ thenClose /\ ~closing /\ (expired \/ progress)
    /\ UNCHANGED aux /\ progress' = FALSE /\ qleft' = qleft
    /\ IF progress
       THEN /\ expired' = FALSE /\ cut' = cut                   \* last_active_ms = now
            /\ UNCHANGED <<phase, sent, pending, shutwr, tries, peerEnded, sendPosted, recvPosted,
                           closing, thenClose, thenShutwr, gen, ends, cnBad, relWithOps, dropAlert>>
       ELSE /\ cut' = cut /\ ReqRel(sendPosted, recvPosted)

Next ==
    \/ Enter \/ Tick \/ PeerEnd \/ Free
    \/ RCapture \/ RDispatch \/ RSweep
    \/ CSendProgress \/ CSendOk \/ CDoneClosing(TRUE) \/ CDoneClosing(FALSE) \/ CRecv
    \/ CSweepDeadline \/ CSweepIdle

(* Fairness: time passes; the loop iterates (sweep, dispatch of captured events); a cancelled op
   completes (the backend's cancel contract). None for the client: it may never read, never send,
   never close; nor for Free. *)
Fairness ==
    /\ WF_vars(Enter) /\ WF_vars(Tick)
    /\ WF_vars(RSweep) /\ WF_vars(RDispatch)
    /\ WF_vars(CSweepDeadline) /\ WF_vars(CSweepIdle)
    /\ WF_vars(CDoneClosing(TRUE)) /\ WF_vars(CDoneClosing(FALSE))

Spec == Init /\ [][Next]_vars /\ Fairness

(* ---------------- properties ---------------- *)
TypeOK == /\ phase \in {"OPEN", "LINGER", "CLOSED_TC", "RELEASED", "FREED"}
          /\ tries \in 0..Tries /\ ends \in 0..3 /\ qleft \in 0..Q
          /\ progress \in BOOLEAN /\ cut \in BOOLEAN
EndedAtMostOnce == ends <= 1
NoReleaseWithOp == ~relWithOps
NoLateCallback  == ~late
NoCNAfterShut   == ~cnBad
AlertNotDropped == ~dropAlert
PendingReadinessOnly == pending => Model = "R"
TailNotCut      == ~cut                 \* the guard, not a real-time property (see README)
Termination == <>Terminated
\* Reachability witnesses: each is expected to be VIOLATED (the state is reachable).
W_PendingAtDeadline == ~(pending /\ expired /\ phase = "LINGER")
W_ClosingWithSend   == ~(closing /\ sendPosted)
W_TriesCapReached   == ~(tries = Tries)
W_StaleEvent        == ~(evQueued /\ evGen /= gen)
W_ProgressAtDeadline == ~(progress /\ expired /\ thenShutwr /\ sendPosted /\ phase = "LINGER")
=============================================================================
