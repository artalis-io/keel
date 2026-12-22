------------------------------- MODULE CompConn -------------------------------
(***************************************************************************)
(* The per-connection lifecycle of the completion-axis HTTP server: one    *)
(* pooled KlHttpConn slot from its acquire (comp_setup_accepted) through   *)
(* the posts of its receives and sends, their completions (comp_on_read,   *)
(* comp_on_write), the dispatch carry (carry_due, the resume, the carry    *)
(* pass's deferred drive), suspension and resume, keep-alive reuse, the    *)
(* close / drain / linger paths, the cancels, and the release of the slot  *)
(* back to its pool (kl_internal_http_server_conn_release), for MaxTenants          *)
(* connections in turn.                                                    *)
(*                                                                         *)
(* The completion backend is NOT modelled here: each op is an abstract     *)
(* record that obeys what completion_retire proves of every backend (its   *)
(* guarantees G1 to G6, consumed here as the assumptions A-M1-*; see       *)
(* README.md, "Assume-guarantee"). One event-loop thread drives the slot:  *)
(* each loop action is one step of that thread (the carry pass, one       *)
(* completion's dispatch, one resume, the slot's part of the timeout       *)
(* sweep), atomic because the loop owns the connection. The client, the    *)
(* provider's completions, time and the drain's start are environment      *)
(* steps that may interleave anywhere.                                     *)
(***************************************************************************)

\* Models: (a source file, then the symbols in it this spec abstracts; tools/check_tla_sync.sh fails
\*         when one no longer exists in its file, and when a file changes without this spec or a
\*         recorded "model unchanged" note; see verification/tla/README.md)
\*   src/protocols/http/completion_http_server.c: kl_internal_comp_post_recv kl_internal_comp_post_send kl_internal_comp_post_sendfile comp_post_recv_buf comp_send_response comp_start_body_read comp_drain_receive comp_after_send_complete comp_tlsq_kick comp_tlsq_idle comp_tlsq_settle kl_internal_comp_tls_flush kl_internal_comp_queue_write kl_internal_comp_close kl_internal_comp_close_after_output kl_internal_comp_recv_after_output kl_internal_http_comp_tls_finish kl_internal_http_comp_linger comp_after_state comp_try_reading comp_drive_reading comp_drive_body comp_tls_drive comp_tls_drive_once comp_setup_accepted comp_on_read comp_tls_on_write comp_on_write comp_server_conn_dispatch kl_internal_http_comp_resume kl_internal_http_comp_post_read kl_internal_http_comp_carry_drive kl_internal_http_comp_run
\*   src/protocols/http/http_server_core.c: kl_internal_http_server_carry kl_internal_http_server_carry_due kl_internal_http_conn_carry_mark kl_internal_http_conn_carry_clear kl_internal_http_conn_carry_resumed kl_internal_http_conn_resumed_this_iteration kl_internal_http_conn_carry_drivable kl_internal_http_server_run_completion_loop kl_internal_http_server_conn_release kl_internal_http_server_sweep_conn_timeouts kl_408_response
\*   src/protocols/http/http_connection.c: kl_internal_http_conn_acquire kl_internal_http_conn_release conn_comp_tlsq_reset conn_keepalive_reset conn_send_complete kl_internal_http_conn_begin_drain kl_internal_http_conn_reject_final kl_internal_http_conn_idle kl_internal_http_conn_note_head_bytes
\*   src/protocols/http/http_conn_internal.h: comp_ops comp_closing comp_recv_posted comp_driven carry_due carry_resume_iter served_request comp_tlsq_then_close comp_tlsq_then_recv comp_gen
\*   src/protocols/http/http_server.c: kl_http_server_run completion_loop server_accept_listener_start server_accept_on_accept
\*   src/protocols/http/async.c: kl_async_complete kl_async_suspend kl_internal_async_cancel_detached async_cancel_close async_on_hangup kl_async_cancel
\*   src/completion_core.c: kl_internal_comp_run comp_conn_dispatch
\*   src/completion_dispatch.c: kl_internal_comp_cancel kl_internal_comp_post_recv_raw kl_internal_comp_post_send_raw
\* End of models.
\*
\* Action map (one line each; the symbols above; lines at 1ea68028):
\*   Accept          comp_setup_accepted (completion_http_server.c:1084): kl_internal_http_conn_acquire, the
\*                   carry mark cleared (:1096), comp_driven = 1 (:1097), the first kl_internal_comp_post_recv
\*                   (:1137). The readiness accept (server_accept_on_accept) never runs on a
\*                   completion loop (http_server.c: server_accept_listener_start only when
\*                   !completion_loop)
\*   CarryPass       kl_internal_http_server_carry (http_server_core.c:722): carry_iter++ (a new iteration:
\*                   resumed_this_iteration ends), then kl_internal_http_comp_carry_drive of a marked,
\*                   drivable slot (completion_http_server.c:1747), the mark cleared first
\*   ReapRecv        comp_on_read (:1306) via comp_server_conn_dispatch, inside kl_internal_comp_run's batch;
\*                   on a READING slot the bytes are a whole head (the dispatch) or only part of one
\*                   (its plaintext stays in read_buf, read_len > 0: part, and a receive is posted
\*                   again; with TLS, the plaintext comp_tls_drive decrypts into read_buf)
\*   ReapSend        comp_on_write (:1584), comp_tls_on_write (:1470)
\*   Resume          kl_async_complete (async.c:474): kl_internal_http_conn_carry_resumed (:487), on_resume,
\*                   then kl_internal_http_comp_resume (completion_http_server.c:1636)
\*   EndRun          the end of kl_internal_http_comp_run's batch (the drain returned every completion queued)
\*   SweepSite1      kl_internal_http_server_sweep_conn_timeouts, the WebSocket close timeout of a connection
\*                   the completion driver does not drive: kl_internal_comp_cancel only (http_server_core.c:977)
\*   SweepSite2      the same sweep, the drain's keep-alive close: kl_internal_comp_cancel only (:1041-1045);
\*                   its guard is kl_internal_http_conn_idle, so a slot holding part of its next request
\*                   (part) is not idle and is left to its deadline
\*   IdleClose       in SweepRest: an expired slot that is idle (kl_internal_http_conn_idle: READING, no
\*                   plaintext of a request received, read_len = 0 apart from the one ignored empty
\*                   line, not marked for the carry pass): kl_internal_http_server_conn_release, no 408 (closed quietly). The 408
\*                   (Timeout408) is for a slot holding part of its request (part) or a body
\*   SweepRest       the rest of the sweep for this slot (:910-1151): close-after-output's idle
\*                   timeout (:920), DRAINING's deadline (:943-946), the driven WebSocket's close
\*                   timeout (:970-975), the 408 (:1096-1130), the paused/parked body release
\*                   (:1090-1093), the guarded cancel (:1143-1146)
\*   Hangup          a suspension ended by a cancel (async_on_hangup, the deadline sweep,
\*                   kl_async_cancel): async_cancel_close (async.c:646), on_cancel, CLOSED, then
\*                   kl_internal_http_server_conn_release
\*   AppWrite        a producer that writes to a connection being released: kl_internal_comp_queue_write
\*                   refuses it (comp_closing, :481)
\*   CompleteLive    the provider completes a posted op (completion_retire: its own completion)
\*   CompleteCancelled  the provider completes a cancelled op (completion_retire L2: CancelledRetires)
\*   ClientSend, ClientFin, ClientReset  the client's bytes, its FIN (an orderly end of its input),
\*                   its reset (after a FIN or not)
\*   Tick            kl_monotonic_ms passes the slot's deadline (idle / header / body timeout, the
\*                   drain deadline, the close-after-output timeout, the WebSocket close timeout)
\*   Stop            kl_http_server_stop with a drain: s->draining set
\*
\* Operators (the code they stand for):
\*   KlPostRecv      kl_internal_comp_post_recv: refused when comp_closing; a READING or READING_BODY
\*                   connection resumed in this iteration is marked (kl_internal_http_conn_carry_mark) and
\*                   the call returns 0 BEFORE comp_ops++ (no op, nothing counted, :105-109);
\*                   otherwise comp_ops++ and the raw post (comp_recv_posted = 1)
\*   QueueSend       kl_internal_comp_post_send / kl_internal_comp_post_sendfile / kl_internal_comp_queue_write + comp_tlsq_kick:
\*                   one send in flight per connection (a send, a sendfile or splice, a queued
\*                   TLS record run: one op to this model), refused when comp_closing
\*   Release         kl_internal_http_server_conn_release: the mark cleared (:834); comp_closing returns
\*                   (:838); a suspension cancelled (:844); comp_ops > 0 sets comp_closing and
\*                   cancels (:846-849); else kl_internal_http_conn_release (the slot back to the pool)
\*   CloseAfterOutput kl_internal_comp_close_after_output (:573)
\*   AfterSendComplete kl_internal_http_conn_send_complete + comp_after_send_complete (:225)
\*   Dispatch        kl_internal_http_conn_dispatch_request + comp_after_state (:761)

EXTENDS Naturals, FiniteSets

CONSTANTS
  Tls,          \* c->tls: the engine may hold the client's next request (whole records as ciphertext)
  MaxReq,       \* sends a client makes per connection (a request, a body, a frame)
  MaxTenants,   \* connections the slot serves in turn
  Outcomes,     \* what a dispatched request does: a subset of {"answer","close","suspend","body","ws"}
  ResumeTo,     \* what a resume leads to: a subset of {"answer","reading","body"}
  Bugs          \* mutations (MC_Buggy_*); {} is the code at d15a0b23, with the end-of-input
                \* encoding of the completion.h KL_COMP_READ contract (CompleteLive)

Kinds   == {"recv", "send"}
\* A receive's results: data (one request, or two pipelined), the orderly end of the client's input
\* (its FIN: ok=1, bytes 0), a failure (a reset or another error: ok=0), and the failure a
\* cancelled receive completes with (also ok=0; a separate value only so that FinKeepsOutput can
\* tell it from the client's own end).
Results == {"rdata", "rdata2", "reof", "rfail", "rcanc", "sok", "sfail"}
OpVals  == {"none", "live", "canc"} \cup Results
States  == {"FREE", "READING", "BODY", "SUSP", "SENDING", "DRAINING", "CLOSED", "WS"}
Phases  == {"carry", "run", "sweep"}

BugNames == {"CountDeferred", "DeferNoMark", "Site2FreesSlot", "ReleaseIgnoresOps", "PostIgnoresClosing",
             "NoCarryGuard", "TlsKeepAliveNoMark", "UndrivenAccept", "WsNoThenRecv",
             "ClosingNeverReleases", "IdleSends408", "PartialQuiet", "DrainPartQuiet",
             "EofAsFail", "EofClosesNow"}

ASSUME Tls \in BOOLEAN /\ MaxReq \in Nat /\ MaxTenants \in Nat \ {0}
ASSUME Outcomes \subseteq {"answer", "close", "suspend", "body", "ws"} /\ Outcomes # {}
ASSUME ResumeTo \subseteq {"answer", "reading", "body"}
ASSUME Bugs \subseteq BugNames

VARIABLES
  phase,     \* the server loop's iteration: the carry pass, the batch (kl_internal_http_comp_run), the sweep
  draining,  \* s->draining
  c          \* the slot (fields below)

vars == <<phase, draining, c>>

(* The slot's fields:
     state           c->state ("FREE": on the pool's free list; "BODY" = READING_BODY,
                     "SUSP" = SUSPENDED, "WS" = WEBSOCKET)
     served          c->served_request
     driven          c->comp_driven
     ops             c->comp_ops
     rposted         c->comp_recv_posted
     closing         c->comp_closing
     carry           c->carry_due
     resumed         kl_internal_http_conn_resumed_this_iteration(c)
     held            the TLS engine holds the client's next request (pending() may not report it)
     part            plaintext of the next request has been received and is held (read_len > 0
                     beyond the one ignored empty line): the slot is not idle. Transport bytes (ciphertext of a record
                     not yet complete, a handshake or non-application record) are not modelled as
                     a receive: they neither set part nor reach this model's READING receive
     thenClose       c->comp_tlsq_then_close
     thenRecv        c->comp_tlsq_then_recv
     expired         the slot's current deadline has passed (Tick); progress restarts it
     op              the provider's op of each kind for this slot: "none", "live" (posted),
                     "canc" (cancelled, not complete), or its completion waiting to be reaped
     tenant          connections the slot has served (acquires so far)
     cin, inbox, fin the client: sends left, requests waiting in the socket (2: two pipelined,
                     TLS only), its end (a FIN or a reset)
     rst             the client's end is (or became) a reset: its receive fails, ok=0
     gRel gStale gPost gEmpty gHeld   ghosts of the safety properties
     gIdle408 gPartQuiet gIdleHeld   ghosts of the idle-close properties
     gCut            ghost of FinKeepsOutput
     w1a w2a w2b     ghosts of the F4 witnesses
     wIdle wPart408  ghosts of the idle-close witnesses
     wFin            ghost of the end-of-input witness *)

FreeRec == [state |-> "FREE", served |-> FALSE, driven |-> FALSE, ops |-> 0, rposted |-> FALSE,
            closing |-> FALSE, carry |-> FALSE, resumed |-> FALSE, held |-> FALSE, part |-> FALSE,
            thenClose |-> FALSE, thenRecv |-> FALSE, expired |-> FALSE,
            op |-> [k \in Kinds |-> "none"], tenant |-> 0, cin |-> 0, inbox |-> 0, fin |-> FALSE,
            rst |-> FALSE,
            gRel |-> FALSE, gStale |-> FALSE, gPost |-> FALSE, gEmpty |-> FALSE, gHeld |-> FALSE,
            gIdle408 |-> FALSE, gPartQuiet |-> FALSE, gIdleHeld |-> FALSE, gCut |-> FALSE,
            w1a |-> FALSE, w2a |-> FALSE, w2b |-> FALSE, wIdle |-> FALSE, wPart408 |-> FALSE,
            wFin |-> FALSE]

NoOp(x)  == \A k \in Kinds : x.op[k] = "none"
SendBusy(x) == x.op.send # "none"     \* !comp_tlsq_idle: a send in flight (its completion not yet reaped)

TypeOK ==
  /\ phase \in Phases /\ draining \in BOOLEAN
  /\ c.state \in States /\ c.ops \in 0..3 /\ c.tenant \in 0..MaxTenants
  /\ c.op \in [Kinds -> OpVals] /\ c.cin \in 0..MaxReq /\ c.inbox \in 0..2
  /\ c.served \in BOOLEAN /\ c.driven \in BOOLEAN /\ c.rposted \in BOOLEAN /\ c.closing \in BOOLEAN
  /\ c.carry \in BOOLEAN /\ c.resumed \in BOOLEAN /\ c.held \in BOOLEAN /\ c.expired \in BOOLEAN
  /\ c.part \in BOOLEAN /\ c.fin \in BOOLEAN /\ c.rst \in BOOLEAN /\ (c.rst => c.fin)

-----------------------------------------------------------------------------
(* The code's helpers, each a function of the slot *)

\* kl_internal_http_conn_release: the slot back on the free list (conn_comp_tlsq_reset: comp_ops = comp_closing
\* = 0). The provider's ops are not the slot's to reset: an op still posted is recorded (gRel).
FreeSlot(x) ==
  [x EXCEPT !.state = "FREE", !.ops = 0, !.closing = FALSE, !.carry = FALSE, !.held = FALSE,
            !.part = FALSE, !.thenClose = FALSE, !.thenRecv = FALSE, !.expired = FALSE,
            !.gRel = @ \/ ~NoOp(x)]

\* kl_internal_comp_cancel(fd): every op of the descriptor; a cancel retires nothing (completion_retire G3).
Cancel(x) == [x EXCEPT !.op = [k \in Kinds |-> IF x.op[k] = "live" THEN "canc" ELSE x.op[k]]]

\* kl_internal_http_server_conn_release.
Release(x) ==
  LET y == [x EXCEPT !.carry = FALSE] IN
  IF y.closing THEN y
  ELSE IF y.ops > 0 /\ "ReleaseIgnoresOps" \notin Bugs THEN Cancel([y EXCEPT !.closing = TRUE])
  ELSE FreeSlot(y)

RawRecv(x) == [x EXCEPT !.ops = @ + 1, !.rposted = TRUE, !.op.recv = "live"]
RawSend(x) == [x EXCEPT !.ops = @ + 1, !.op.send = "live"]

DeferStates == {"READING", "BODY"}

\* kl_internal_comp_post_recv. Refused while closing: every caller then closes (kl_internal_comp_close).
KlPostRecv(x) ==
  IF x.closing THEN Release(x)
  ELSE IF x.state \in DeferStates /\ x.resumed THEN
    LET y == IF "CountDeferred" \in Bugs THEN [x EXCEPT !.ops = @ + 1] ELSE x IN
    IF "DeferNoMark" \in Bugs THEN y ELSE [y EXCEPT !.carry = TRUE]
  ELSE RawRecv(x)

\* One send in flight (comp_tlsq_kick posts only when none is; a direct response waits for an idle
\* queue). Refused while closing (kl_internal_comp_post_send, kl_internal_comp_queue_write): nothing is posted.
QueueSend(x) ==
  IF x.closing THEN
    IF "PostIgnoresClosing" \in Bugs /\ ~SendBusy(x) THEN [RawSend(x) EXCEPT !.gPost = TRUE] ELSE x
  ELSE IF SendBusy(x) THEN x
  ELSE RawSend(x)

\* kl_internal_comp_close_after_output.
CloseAfterOutput(x) ==
  IF SendBusy(x) THEN [x EXCEPT !.state = "CLOSED", !.thenClose = TRUE, !.expired = FALSE]
  ELSE Release(x)

Mark(x) == [x EXCEPT !.carry = TRUE]

\* kl_internal_http_conn_dispatch_request + comp_after_state, for a request whose head (or whose body) is in.
Dispatch(x, o) ==
  CASE o = "answer"  -> QueueSend([x EXCEPT !.state = "SENDING"])
    [] o = "close"   -> CloseAfterOutput(QueueSend([x EXCEPT !.state = "CLOSED"]))
    [] o = "suspend" -> [x EXCEPT !.state = "SUSP"]
    [] o = "body"    -> KlPostRecv([x EXCEPT !.state = "BODY"])    \* comp_start_body_read
    [] o = "ws"      -> LET y == QueueSend([x EXCEPT !.state = "WS"]) IN   \* the 101
                        IF "WsNoThenRecv" \in Bugs THEN y
                        ELSE [y EXCEPT !.thenRecv = TRUE]                    \* kl_internal_comp_recv_after_output

\* A body's handler: the head was dispatched already; only these outcomes apply.
BodyOutcomes == Outcomes \cap {"answer", "close", "suspend"}

\* kl_internal_http_conn_send_complete + comp_after_send_complete. k: what send_complete decides when the
\* client allows keep-alive ("keep"), or not ("drain": input may be unread; "close"). A drain forces
\* keep-alive off (conn_send_complete), and then nothing outstanding means CLOSED.
AfterSendComplete(x, k) ==
  IF k = "keep" /\ ~draining THEN
    LET y == [x EXCEPT !.state = "READING", !.served = TRUE, !.expired = FALSE, !.part = FALSE] IN   \* conn_keepalive_reset
    IF Tls /\ "TlsKeepAliveNoMark" \notin Bugs THEN Mark(y)
    ELSE IF y.rposted THEN y ELSE KlPostRecv(y)
  ELSE IF k = "drain" THEN
    LET y == [x EXCEPT !.state = "DRAINING", !.expired = FALSE] IN                   \* comp_drain_receive
    IF y.rposted THEN y ELSE KlPostRecv(y)
  ELSE Release([x EXCEPT !.state = "CLOSED"])                                        \* kl_internal_comp_close

\* comp_on_read / comp_on_write of a closing connection: the last completion releases it.
DoneClosing(y) ==
  IF "ClosingNeverReleases" \in Bugs THEN y
  ELSE IF y.ops = 0 THEN FreeSlot([y EXCEPT !.closing = FALSE])
  ELSE y

\* comp_on_read with result r; o: the dispatch's outcome; d: the drain's receive ended the drain;
\* p: a READING slot's bytes are only part of a head (no dispatch: part, and the receive posted again).
\* An end of input (reof) with output queued closes once the output is out; a failure (rfail,
\* rcanc) closes now. gCut records the queued output cut off by a failed receive the client's
\* orderly end caused (no reset, no cancel): what FinKeepsOutput forbids.
OnRead(x, r, o, d, p) ==
  LET y == [x EXCEPT !.rposted = FALSE, !.ops = @ - 1, !.op.recv = "none"] IN
  IF y.closing THEN DoneClosing(y)
  ELSE IF r \in {"reof", "rfail", "rcanc"} THEN
    LET z == IF y.state = "BODY" THEN [y EXCEPT !.state = "CLOSED"] ELSE y IN   \* kl_internal_http_conn_body_cut
    IF r = "reof" /\ SendBusy(z) /\ "EofClosesNow" \notin Bugs
    THEN CloseAfterOutput([z EXCEPT !.wFin = TRUE])
    ELSE Release([z EXCEPT !.gCut = @ \/ (SendBusy(z) /\ r # "rcanc" /\ ~z.rst)])
  ELSE IF y.state = "CLOSED" THEN (IF y.thenClose THEN y ELSE Release(y))
  ELSE LET a == [y EXCEPT !.expired = FALSE] IN
  CASE a.state = "DRAINING" -> IF d THEN CloseAfterOutput(a) ELSE KlPostRecv(a)
    [] a.state = "READING"  -> IF p /\ r = "rdata" THEN KlPostRecv([a EXCEPT !.part = TRUE])
                               ELSE Dispatch([a EXCEPT !.held = (r = "rdata2"), !.part = FALSE], o)
    [] a.state = "BODY"     -> Dispatch(a, o)
    [] a.state = "WS"       -> KlPostRecv(a)                 \* the WebSocket drive reads on
    [] OTHER                -> a                             \* kl_internal_http_conn_stray_input

\* comp_on_write with result r; k: what send_complete decides.
OnWrite(x, r, k) ==
  LET y == [x EXCEPT !.ops = @ - 1, !.op.send = "none"] IN
  IF y.closing THEN DoneClosing(y)
  ELSE IF r = "sfail" THEN Release(y)
  ELSE LET a == [y EXCEPT !.expired = FALSE] IN
  CASE a.state = "SENDING" -> AfterSendComplete(a, k)
    [] a.state = "CLOSED"  -> IF a.thenClose THEN Release(a) ELSE a          \* comp_tlsq_settle
    [] a.state = "WS"      -> IF ~a.thenRecv THEN a
                              ELSE IF a.rposted THEN [a EXCEPT !.thenRecv = FALSE]
                              ELSE KlPostRecv([a EXCEPT !.thenRecv = FALSE])
    [] OTHER               -> a     \* DRAINING: the 408's half-close (comp_tlsq_then_shutwr)

\* kl_internal_http_comp_carry_drive (after kl_internal_http_server_carry cleared the mark).
CarryDrive(x, o) ==
  IF ~x.driven THEN x
  ELSE CASE x.state = "READING" -> IF Tls /\ x.held THEN Dispatch([x EXCEPT !.held = FALSE], o)
                                   ELSE IF x.rposted THEN x ELSE KlPostRecv(x)
         [] x.state = "BODY"    -> IF x.rposted THEN x ELSE KlPostRecv(x)
         [] OTHER               -> x

\* kl_internal_http_conn_carry_drivable.
Drivable(x) == ~x.closing /\ x.state \in {"READING", "BODY", "WS"}

\* kl_internal_http_comp_resume, after kl_async_complete marked the slot resumed in this iteration.
DoResume(x, r) ==
  CASE r = "answer"  -> QueueSend([x EXCEPT !.state = "SENDING"])
    [] r = "reading" -> LET y == [x EXCEPT !.state = "READING"] IN
                        IF Tls THEN Mark(y) ELSE IF y.rposted THEN y ELSE KlPostRecv(y)
    [] r = "body"    -> LET y == [x EXCEPT !.state = "BODY"] IN
                        IF Tls THEN Mark(y) ELSE IF y.rposted THEN y ELSE KlPostRecv(y)

\* The sweep's two cancel-only sites (F4).
Site1Cond(x) == x.state = "WS" /\ x.expired /\ ~x.driven
Site2Cond(x) == draining /\ x.state = "READING" /\ x.served /\ (~x.part \/ "DrainPartQuiet" \in Bugs) /\
                (~x.carry \/ "NoCarryGuard" \in Bugs)

Site1(x) == Cancel([x EXCEPT !.gEmpty = @ \/ NoOp(x), !.w1a = @ \/ ~NoOp(x)])

Site2(x) ==
  LET y == [x EXCEPT !.gEmpty = @ \/ NoOp(x), !.gHeld = @ \/ (x.held /\ ~NoOp(x)), !.w2a = @ \/ ~NoOp(x),
                     !.gPartQuiet = @ \/ x.part] IN
  IF "Site2FreesSlot" \in Bugs THEN FreeSlot(Cancel(y)) ELSE Cancel(y)

\* The 408 (http_server_core.c:1096-1130): reject_head / reject_final writes it, then the drive.
Timeout408(x) ==
  LET y == QueueSend([x EXCEPT !.carry = FALSE]) IN
  IF x.state = "READING" THEN CloseAfterOutput([y EXCEPT !.state = "CLOSED"])
  ELSE [y EXCEPT !.state = "DRAINING", !.expired = FALSE]    \* kl_internal_http_comp_tls_finish(s, tc, 1)

\* kl_internal_http_conn_idle: READING, no byte of a request received (not part), not marked for the carry
\* pass. A request held whole in the TLS engine (held) is kept from being idle by its carry mark
\* alone, as in the code (pending() may not report it, and read_len is 0 after the keep-alive reset).
Idle(x) == x.state = "READING" /\ ~x.carry /\ (~x.part \/ "PartialQuiet" \in Bugs)

\* The idle close (the sweep's timed_out branch): an expired idle slot owes no response:
\* kl_internal_http_server_conn_release, no 408.
IdleClose(x) ==
  Release([x EXCEPT !.gPartQuiet = @ \/ x.part, !.gIdleHeld = @ \/ x.held, !.wIdle = @ \/ ~NoOp(x)])

\* The rest of the sweep, for this slot.
SweepConn(x) ==
  IF x.state = "CLOSED" /\ x.thenClose /\ ~x.closing /\ x.expired THEN Release(x)
  ELSE IF x.state \in {"FREE", "CLOSED", "SUSP"} THEN x
  ELSE IF x.state = "DRAINING" THEN (IF x.expired THEN Release(x) ELSE x)
  ELSE IF x.state = "WS" THEN (IF x.expired THEN CloseAfterOutput(x) ELSE x)  \* driven: tls_finish(0)
  ELSE IF ~x.expired THEN x
  ELSE IF Idle(x) /\ "IdleSends408" \notin Bugs THEN IdleClose(x)
  ELSE IF x.state = "BODY" /\ ~x.rposted /\ ~x.carry THEN Release(x)
  ELSE IF x.state \in {"READING", "BODY"} /\ x.driven THEN
    Timeout408([x EXCEPT !.gIdle408 = @ \/ (x.state = "READING" /\ ~x.part /\ ~x.carry),
                         !.wPart408 = @ \/ (x.state = "READING" /\ x.part)])
  ELSE IF x.ops > 0 THEN Cancel(x)
  ELSE Release(x)

-----------------------------------------------------------------------------
(* Actions *)

Init ==
  /\ phase = "carry"
  /\ draining = FALSE
  /\ c = FreeRec

Accept ==
  /\ phase = "run" /\ c.state = "FREE" /\ c.tenant < MaxTenants /\ NoOp(c)
  /\ c' = KlPostRecv([c EXCEPT !.state = "READING", !.served = FALSE,
                         !.driven = ("UndrivenAccept" \notin Bugs), !.ops = 0, !.rposted = FALSE,
                         !.closing = FALSE, !.carry = FALSE, !.resumed = FALSE, !.held = FALSE,
                         !.part = FALSE,
                         !.thenClose = FALSE, !.thenRecv = FALSE, !.expired = FALSE,
                         !.tenant = @ + 1, !.cin = MaxReq, !.inbox = 0, !.fin = FALSE,
                         !.rst = FALSE])
  /\ UNCHANGED <<phase, draining>>

CarryPass ==
  /\ phase = "carry"
  /\ phase' = "run"
  /\ LET x == [c EXCEPT !.resumed = FALSE] IN
     IF x.carry /\ Drivable(x)
     THEN \E o \in Outcomes : c' = CarryDrive([x EXCEPT !.carry = FALSE], o)
     ELSE c' = x
  /\ UNCHANGED draining

\* A completion of a slot on the free list belongs to no connection: recorded (gStale), dropped.
ReapRecv ==
  /\ phase = "run" /\ c.op.recv \in Results
  /\ IF c.state = "FREE"
     THEN c' = [c EXCEPT !.gStale = TRUE, !.op.recv = "none"]
     ELSE \E o \in (IF c.state = "BODY" THEN BodyOutcomes ELSE Outcomes), d \in BOOLEAN,
              p \in BOOLEAN :
            c' = OnRead(c, c.op.recv, o, d, p)
  /\ UNCHANGED <<phase, draining>>

ReapSend ==
  /\ phase = "run" /\ c.op.send \in Results
  /\ IF c.state = "FREE"
     THEN c' = [c EXCEPT !.gStale = TRUE, !.op.send = "none"]
     ELSE \E k \in {"keep", "drain", "close"} : c' = OnWrite(c, c.op.send, k)
  /\ UNCHANGED <<phase, draining>>

Resume ==
  /\ phase = "run" /\ c.state = "SUSP" /\ ~c.closing
  /\ \E r \in ResumeTo : c' = DoResume([c EXCEPT !.resumed = TRUE, !.expired = FALSE], r)
  /\ UNCHANGED <<phase, draining>>

EndRun ==
  /\ phase = "run" /\ \A k \in Kinds : c.op[k] \notin Results
  /\ phase' = "sweep"
  /\ UNCHANGED <<draining, c>>

SweepSite1 ==
  /\ phase = "sweep" /\ Site1Cond(c)
  /\ phase' = "carry" /\ c' = Site1(c)
  /\ UNCHANGED draining

SweepSite2 ==
  /\ phase = "sweep" /\ Site2Cond(c)
  /\ phase' = "carry" /\ c' = Site2(c)
  /\ UNCHANGED draining

SweepRest ==
  /\ phase = "sweep" /\ ~Site1Cond(c) /\ ~Site2Cond(c)
  /\ phase' = "carry"
  /\ LET skip == draining /\ c.state = "READING" /\ c.served /\ c.carry /\ NoOp(c) IN
     c' = SweepConn([c EXCEPT !.w2b = @ \/ skip])
  /\ UNCHANGED draining

Sweep == SweepSite1 \/ SweepSite2 \/ SweepRest

\* A suspension ended by a cancel (the hang-up watch, its deadline, kl_async_cancel): async_cancel_close
\* commits the slot CLOSED, then kl_internal_http_server_conn_release.
Hangup ==
  /\ c.state = "SUSP" /\ ~c.closing /\ c.fin
  /\ c' = Release([c EXCEPT !.state = "CLOSED"])
  /\ UNCHANGED <<phase, draining>>

AppWrite ==
  /\ c.closing
  /\ c' = QueueSend(c)
  /\ UNCHANGED <<phase, draining>>

\* The provider: an op's own completion, once (completion_retire G1). A posted receive completes with
\* the client's bytes, or with its end: the completion.h KL_COMP_READ contract, which every backend
\* follows, reports an orderly end (the client's FIN) as reof and a reset as rfail
\* (MC_Buggy_EofAsFail: a backend that reports the FIN as a failure too). A posted send completes
\* once the client takes it, or fails on its end.
EndResult == IF c.rst \/ "EofAsFail" \in Bugs THEN "rfail" ELSE "reof"

CompleteLive(k) ==
  /\ c.op[k] = "live"
  /\ \E r \in (IF k = "recv"
               THEN (IF c.inbox = 1 THEN {"rdata"} ELSE {})
                    \cup (IF c.inbox = 2 THEN {"rdata2"} ELSE {})
                    \cup (IF c.fin /\ c.inbox = 0 THEN {EndResult} ELSE {})
               ELSE {"sok"} \cup (IF c.fin THEN {"sfail"} ELSE {})) :
       c' = [c EXCEPT !.op[k] = r, !.inbox = IF r \in {"rdata", "rdata2"} THEN 0 ELSE @]
  /\ UNCHANGED <<phase, draining>>

\* A cancelled op completes as cancelled, or with what it did before the cancel took (a lost race:
\* -EALREADY, an IOCP success): never retired by the cancel itself (G3). A receive's lost race may
\* be to the client's data or to its end (a FIN reported as reof, a reset as rfail: EndResult).
CompleteCancelled(k) ==
  /\ c.op[k] = "canc"
  /\ \E r \in (IF k = "recv"
               THEN {"rcanc"} \cup (IF c.inbox = 1 THEN {"rdata"} ELSE {})
                    \cup (IF c.inbox = 2 THEN {"rdata2"} ELSE {})
                    \cup (IF c.fin /\ c.inbox = 0 THEN {EndResult} ELSE {})
               ELSE {"sfail", "sok"}) :
       c' = [c EXCEPT !.op[k] = r, !.inbox = IF r \in {"rdata", "rdata2"} THEN 0 ELSE @]
  /\ UNCHANGED <<phase, draining>>

ClientSend ==
  /\ c.state # "FREE" /\ ~c.fin /\ c.inbox = 0 /\ c.cin > 0
  /\ \E n \in {1} \cup (IF Tls /\ c.cin >= 2 THEN {2} ELSE {}) :
       c' = [c EXCEPT !.inbox = n, !.cin = @ - n]
  /\ UNCHANGED <<phase, draining>>

\* The client's FIN: an orderly end of its input (it may still read).
ClientFin ==
  /\ c.state # "FREE" /\ ~c.fin
  /\ c' = [c EXCEPT !.fin = TRUE]
  /\ UNCHANGED <<phase, draining>>

\* The client's reset, with no FIN before it or after one (a client that closes over unread data).
ClientReset ==
  /\ c.state # "FREE" /\ ~c.rst
  /\ c' = [c EXCEPT !.fin = TRUE, !.rst = TRUE]
  /\ UNCHANGED <<phase, draining>>

Tick ==
  /\ c.state # "FREE" /\ ~c.expired
  /\ c' = [c EXCEPT !.expired = TRUE]
  /\ UNCHANGED <<phase, draining>>

Stop ==
  /\ ~draining
  /\ draining' = TRUE
  /\ UNCHANGED <<phase, c>>

Next ==
  \/ Accept \/ CarryPass \/ ReapRecv \/ ReapSend \/ Resume \/ EndRun \/ Sweep
  \/ Hangup \/ AppWrite
  \/ \E k \in Kinds : CompleteLive(k) \/ CompleteCancelled(k)
  \/ ClientSend \/ ClientFin \/ ClientReset \/ Tick \/ Stop

Spec == Init /\ [][Next]_vars

(* Fairness, each assumption on its own (README.md, "Liveness"):
     LoopFair    the server loop runs: the carry pass, the batch's end, the sweep, the dispatch of a
                 completion that arrived (kl_http_server_run keeps ticking)
     CancelFair  a cancelled op completes (completion_retire L2 CancelledRetires, G4: conditional on
                 K3, K11, K17 on io_uring, K8 on IOCP)
     TickFair    time passes the slot's deadline
     ResumeFair  the application ends a suspension it started (kl_async_complete or its deadline);
                 strong fairness: a resume is enabled only during the batch
   None for the client: it may never send, never read, never close. *)
LoopFair   == WF_vars(CarryPass) /\ WF_vars(EndRun) /\ WF_vars(Sweep) /\ WF_vars(ReapRecv) /\ WF_vars(ReapSend)
CancelFair == \A k \in Kinds : WF_vars(CompleteCancelled(k))
TickFair   == WF_vars(Tick)
ResumeFair == SF_vars(Resume)

FairSpec     == Spec /\ LoopFair /\ CancelFair /\ TickFair /\ ResumeFair
\* The drain's keep-alive close, with no deadline ever passing: what ends an idle keep-alive slot
\* in a drain must not be its timeout.
DrainSpec    == Spec /\ LoopFair /\ CancelFair /\ ResumeFair
\* Limits: one assumption dropped each.
NoCancelSpec == Spec /\ LoopFair /\ TickFair /\ ResumeFair
NoTickSpec   == Spec /\ LoopFair /\ CancelFair /\ ResumeFair
NoResumeSpec == Spec /\ LoopFair /\ CancelFair /\ TickFair
NoLoopSpec   == Spec /\ CancelFair /\ TickFair /\ ResumeFair

-----------------------------------------------------------------------------
(* Safety *)

\* A1 for completion_retire: comp_ops counts exactly the ops posted and not yet dispatched, and
\* comp_recv_posted says whether a receive is (so one receive at a time: a second would count two
\* against one record). A deferred receive is no op and is not counted.
OpsAccounted ==
  /\ c.ops = Cardinality({k \in Kinds : c.op[k] # "none"})
  /\ (c.state # "FREE" => (c.rposted <=> c.op.recv # "none"))

\* For slot_pool, and A1's second half: the slot goes back to the pool only once no op of its
\* connection can still complete.
NoReleaseWithOp == ~c.gRel

\* For slot_pool: no completion is dispatched to a slot on the free list.
NoStaleDispatch == ~c.gStale

\* A2 for completion_retire: nothing is posted for a closing (or released) connection.
NoPostWhileClosing == ~c.gPost

\* F4, the deferral is visible: a connection waiting for input (a head, or a body) that is not
\* closing has a receive posted, or the carry mark that makes the carry pass post or read it.
NoOrphanRead ==
  (c.state \in {"READING", "BODY"} /\ ~c.closing /\ c.driven) => (c.rposted \/ c.carry)

\* F4: no cancel-only site (http_server_core.c:977, :1045) runs on a connection with no op outstanding.
CancelOnlyHasOp == ~c.gEmpty

\* The drain's keep-alive close is quiet only over nothing received: its cancel (which ends the
\* connection through the cancelled op's completion) never hits a connection whose TLS engine holds
\* a request.
QuietCloseHoldsNothing == ~c.gHeld

\* The idle close: an expired idle slot (no byte of a request received) is closed with no 408.
IdleNo408 == ~c.gIdle408

\* A request that has started arriving (part of its head held as plaintext) is never released by the
\* idle close nor by the drain's keep-alive close; its timeout takes the 408 path (queued, best
\* effort).
PartialAnswered == ~c.gPartQuiet

\* The idle close never ends a connection whose TLS engine holds a request (its carry mark keeps it
\* from being idle).
IdleCloseHoldsNothing == ~c.gIdleHeld

\* The completion.h KL_COMP_READ contract, end to end: the client's orderly end (a FIN, no reset)
\* never cuts off the output queued for it through the read path; the connection closes once that
\* output is out (kl_internal_comp_close_after_output). Only a reset or a cancel ends it at once.
FinKeepsOutput == ~c.gCut

\* Site 1's reachability: every connection a completion loop holds is driven by it.
DrivenOnCompletion == c.state # "FREE" => c.driven

\* A WebSocket connection that is not closing always has an op posted (no deferral in that state).
WsHasOp == (c.state = "WS" /\ ~c.closing) => ~NoOp(c)

-----------------------------------------------------------------------------
(* Liveness *)

\* Every connection the slot takes is eventually released (FairSpec).
Ends == (c.state # "FREE") ~> (c.state = "FREE")

\* F4: in a drain, an idle kept-alive connection leaves READING (it is released, or its client's
\* next request arrives, whole or in part) without any deadline passing (DrainSpec). A slot holding
\* part of its next request is not idle: the drain leaves it to its deadline.
DrainEndsIdle ==
  (draining /\ c.state = "READING" /\ c.served /\ ~c.part) ~> (c.state # "READING" \/ c.part)

-----------------------------------------------------------------------------
(* Witnesses: each invariant is expected to fail (the situation is reachable) *)

W_Site2Op       == ~c.w2a      \* site 2 cancels a connection with an op outstanding (F4 case a)
W_Site2Deferred == ~c.w2b      \* the sweep finds a deferred receive at site 2 and skips it (case b)
W_Site1Op       == ~c.w1a      \* site 1 cancels with an op outstanding (a hypothetical variant only)
W_ClosingWaits  == ~(c.closing /\ c.ops > 0 /\ c.state # "FREE")   \* a release waits for its op
W_SlotReused    == ~(c.tenant = MaxTenants /\ MaxTenants > 1 /\ c.state = "READING" /\ c.served)
W_HeldCarried   == ~(Tls /\ c.held /\ c.carry /\ c.state = "READING" /\ c.served /\ phase = "carry")
W_IdleQuiet     == ~c.wIdle    \* the idle close ends a connection with its receive posted
W_Part408       == ~c.wPart408 \* a slot holding part of its request is answered 408 at its deadline
W_FinDelivers   == ~c.wFin     \* the client's FIN finds output queued: it closes after the output

=============================================================================
