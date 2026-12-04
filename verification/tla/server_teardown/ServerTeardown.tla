--------------------------- MODULE ServerTeardown ---------------------------
\* The server's end of life: kl_http_server_stop (plain, or a graceful drain with its deadline), the
\* run loop returning, and kl_http_server_free tearing down what is left: the async cancel, the
\* completion accept quiesce, the session-end pass with its terminal callbacks (WebSocket on_close,
\* each HTTP/2 stream's close notification) while the event context is alive, the stop wakeup, the
\* event context free (which reclaims a completion loop's posted operations) and the pool free.
\*
\* Models:
\*   src/protocols/http/http_server_core.c: kl_http_server_free accept_alive freeing kl_async_cancel_all kl_http_conn_pool_end_sessions stop_wake_rd kl_event_ctx_free kl_http_conn_pool_free kl_http_server_drain_progress kl_http_server_drain_wait server_drain_stop_listening kl_http_server_run_completion_loop kl_http_server_conn_release comp_ops
\*   src/protocols/http/completion_http_server.c: kl_http_comp_quiesce_accepts kl_comp_drain KL_COMP_ACCEPT comp_on_read comp_on_write comp_ops comp_closing kl_http_comp_resume
\*   src/protocols/http/http_server.c: server_run kl_http_server_stop kl_http_server_stop_claim kl_http_server_stop_publish stop_requested KL_HTTP_STOP_NONE KL_HTTP_STOP_CLAIMED KL_HTTP_STOP_ESTABLISHED drain_deadline_ms kl_timer_fire kl_async_sweep_deadlines
\*   src/protocols/http/http_connection.c: kl_http_conn_pool_end_sessions kl_http_conn_pool_free kl_http_conn_release comp_closing
\*   src/protocols/http/async.c: kl_async_suspend kl_http_conn_in_driving_frame freeing comp_closing kl_async_cancel_all async_cancel_conn async_cancel_close async_lookup on_cancel kl_async_complete kl_async_cancel
\*   src/protocols/websocket/http_server_ws.c: kl_ws_server_cleanup ws_handle_close close_received close_sent on_close
\*   src/protocols/http2/http2_server.c: kl_http2_server_cleanup h2_streams_release_all h2_stream_closed h2_cb_on_stream_reset h2_sink_write h2_schedule_flush streaming stream_ended
\*   src/protocols/http/http_response.c: kl_http_response_stream_closed stream_close_fn
\*   src/protocols/http/http_conn_internal.h: kl_http_conn_in_driving_frame dispatch_depth
\*   src/event_ctx.c: kl_event_ctx_free dispatch_depth kl_event_close
\* End of models.
\*
\* Action map.
\*   Run: RunStore = server_run's `running = 1` (and `draining = 0`) store; RunRecheck = its re-read
\*   of stop_requested; LoopTop = the `while (running)` test; EndTick = the sweeps at the end of a
\*   tick, last kl_http_server_drain_progress (stops when nothing is active, a slot with ops still
\*   posted counting as active, or the deadline passed); Tick = time passing the drain deadline
\*   (drain_deadline_ms).
\*   Stop: StopCall = kl_http_server_stop's decision; StopStep = its second store
\*   (kl_http_server_stop_publish: deadline, draining, ESTABLISHED; or `running = 0`). The code's
\*   decision is a compare-and-swap (kl_http_server_stop_claim) and, when it fails, a separate load
\*   of stop_requested; StopCall takes both as one step at the load. That is sound because
\*   stop_requested only moves forward (NONE, CLAIMED, ESTABLISHED) and a failed compare-and-swap
\*   writes nothing, so the outcome is a function of the one load (ESTABLISHED: force; CLAIMED: only
\*   wake), and every value that load can return is a value the merged step can read.
\*   Connections during the run: ConnEnd (any end of a connection: kl_http_server_conn_release; on a
\*   completion loop the release is always deferred, comp_closing set, until OpsRetire: the last
\*   completion in comp_on_read / comp_on_write sees comp_ops reach 0), WsCloseFrame
\*   (ws_handle_close), StreamReset (h2_cb_on_stream_reset), Suspend (kl_async_suspend from the
\*   handler), DoneFn (a worker's done_fn calling kl_async_complete: during the run, from
\*   kl_thread_pool_free after the run returned, or late after the free), Flush and ClientFin (the
\*   independent output-queued and input-closed dimensions, on a completion loop's HTTP/1.1 slot),
\*   AcceptRetire (the drain's listener close, its cancelled accepts reaped by the ordinary loop),
\*   ArmTimer (a timer or watcher still armed when the run returns; kl_timer_fire during the run is
\*   not modeled: no property reads it).
\*   Free: FreeBegin (accept_alive = 0); FCancel / FCancelDone (kl_async_cancel_all: one on_cancel per
\*   step, until the list is empty); FQuiesceAccept / FQuiesceReap / FQuiesce
\*   (kl_http_comp_quiesce_accepts, completion only, while accepts are posted: kl_comp_drain reaps
\*   raw completions, KL_COMP_ACCEPT goes to the listener, every other kind is dropped
\*   undispatched); FMark (kl_http_conn_pool_end_sessions marks every slot comp_closing);
\*   SessWs / SessSeal / SessNotify / SessDestroy (per slot: kl_ws_server_cleanup, then
\*   kl_http2_server_cleanup's h2_streams_release_all: seal, notify, destroy); FWake (stop wakeup
\*   closed); FCtx (kl_event_ctx_free: timers and watchers dropped undelivered, a completion loop's
\*   posted operations reclaimed undispatched); FPool (kl_http_conn_pool_free: its own end_sessions
\*   call, then the slots' buffers freed). CbBody = what a terminal callback does in its one step.
\*
\* Synchronization: the run loop, every callback and kl_http_server_free run on the loop thread, so
\* each action is atomic. Only kl_http_server_stop runs on another thread (or a signal handler); its
\* two stores are separate steps. The caller joins every stopper before kl_http_server_free.
EXTENDS Naturals, FiniteSets, Sequences

CONSTANTS
  Model,          \* "R" readiness | "C" completion
  Layout,         \* the pool's slots: "ws_h1_h2" | "h1" | "h1_h1" (see Kinds)
  Streams,        \* stream ids on each HTTP/2 connection
  Stoppers,       \* threads that may call kl_http_server_stop
  DrainTimeout,   \* drain_timeout_ms > 0
  \* Regressions. The shipped code: all FALSE.
  BugSessionsAfterCtxFree,   \* the session-end pass runs in the pool free, after kl_event_ctx_free
  BugPoolBeforeCtx,          \* the pool (and its buffers) is freed before the event context
  BugQuiesceLiveTick,        \* the accept quiesce dispatches every completion kind, and fires timers
  BugNoClosingMarkFirst,     \* each slot is marked closing only when its own cleanup runs
  BugNoSealFirst,            \* each stream is sealed only when its own notification runs
  BugWsIgnoresCloseReceived, \* the WebSocket cleanup fires on_close even after a close frame
  BugSessionNotCleared,      \* the cleanup hooks leave c->ws / c->h2 set
  BugSkipClosing,            \* the session-end pass skips a slot whose release is in progress
  BugStopNoClaim,            \* a stop publishes unless the drain is established (no claim)
  BugDeadlineIgnored,        \* the drain stops only when nothing is active
  BugNoStartupRecheck,       \* the run does not re-read stop_requested after `running = 1`
  BugCancelSinglePass,       \* kl_async_cancel_all walks the list once, as it was at the start
  BugWakeFirst,              \* the stop wakeup is closed before the terminal callbacks run
  BugActiveOpenOnly,         \* the drain counts only open slots, not ones with ops still posted
  BugFreeingAfterCancel      \* kl_http_server_free sets `freeing` only after its cancel pass

(* The kind of each slot, in pool order (the order kl_http_conn_pool_end_sessions walks). *)
Kinds == CASE Layout = "ws_h1_h2" -> <<"ws", "h1", "h2">>
           [] Layout = "h1"       -> <<"h1">>
           [] Layout = "h1_h1"    -> <<"h1", "h1">>
Slots == 1..Len(Kinds)
WS == {i \in Slots : Kinds[i] = "ws"}
H1 == {i \in Slots : Kinds[i] = "h1"}
H2 == {i \in Slots : Kinds[i] = "h2"}
N  == Len(Kinds)
NoCb == [k |-> "none", c |-> 0, s |-> 0]

RunPcs  == {"pre", "recheck", "top", "tick"}
PreFree == RunPcs \cup {"returned"}
FreePcs == {"f_cancel", "f_quiesce", "f_mark", "f_sess", "f_wake", "f_ctx", "f_pool"}
Order ==
  IF BugSessionsAfterCtxFree
    THEN <<"f_cancel", "f_quiesce", "f_wake", "f_ctx", "f_mark", "f_sess", "f_pool", "done">>
  ELSE IF BugPoolBeforeCtx
    THEN <<"f_cancel", "f_quiesce", "f_mark", "f_sess", "f_wake", "f_pool", "f_ctx", "done">>
  ELSE IF BugWakeFirst
    THEN <<"f_wake", "f_cancel", "f_quiesce", "f_mark", "f_sess", "f_ctx", "f_pool", "done">>
  ELSE <<"f_cancel", "f_quiesce", "f_mark", "f_sess", "f_wake", "f_ctx", "f_pool", "done">>
Idx(p) == CHOOSE n \in 1..Len(Order) : Order[n] = p
AfterCancel(p) == p \in FreePcs \cup {"done"} /\ Idx(p) > Idx("f_cancel")
(* s->freeing: set by kl_http_server_free before its cancel pass (FreeBegin), never cleared. *)
Freeing(p) == IF BugFreeingAfterCancel THEN AfterCancel(p) ELSE p \in FreePcs \cup {"done"}

VARIABLES
  pc, running, draining, stopReq, past, dlWrites, stp,   \* run and stop
  ph, outQ, inFin, closing,                              \* per connection
  wsSess, wsRecv, wsClosed,                              \* WebSocket
  h2Sess, stOpen, stOwed, stSealed, stNote,              \* HTTP/2 and its streams
  hph, opPend, opTerm, work,                             \* HTTP/1.1 and its async op
  ctxAlive, reclaimed, bufFreed, wakeOpen, timer, acc,   \* loop, pool, posted accepts
  sc, sst, cb, snap,                                     \* session-end cursor, callback, cancel snapshot
  ev                                                     \* ghost: events observed (errors and witnesses)

runV  == <<pc, running, draining, stopReq, past, dlWrites, stp>>
connV == <<ph, outQ, inFin, closing>>
wsV   == <<wsSess, wsRecv, wsClosed>>
h2V   == <<h2Sess, stOpen, stOwed, stSealed, stNote>>
h1V   == <<hph, opPend, opTerm, work>>
loopV == <<ctxAlive, reclaimed, bufFreed, wakeOpen, timer, acc>>
curV  == <<sc, sst, cb, snap>>
vars  == <<runV, connV, wsV, h2V, h1V, loopV, curV, ev>>

NextPc == Order[Idx(pc) + 1]

Init ==
  /\ pc = "pre" /\ running = FALSE /\ draining = FALSE /\ stopReq = "NONE" /\ past = FALSE
  /\ dlWrites = 0 /\ stp = [k \in Stoppers |-> "idle"]
  /\ ph = [i \in Slots |-> "open"] /\ outQ = [i \in Slots |-> TRUE] /\ inFin = [i \in Slots |-> FALSE]
  /\ closing = [i \in Slots |-> FALSE]
  /\ wsSess = [i \in Slots |-> i \in WS] /\ wsRecv = [i \in Slots |-> FALSE]
  /\ wsClosed = [i \in Slots |-> 0]
  /\ h2Sess = [i \in Slots |-> i \in H2]
  /\ stOpen = [i \in Slots |-> [s \in Streams |-> i \in H2]]
  /\ stOwed = [i \in Slots |-> [s \in Streams |-> i \in H2]]
  /\ stSealed = [i \in Slots |-> [s \in Streams |-> FALSE]]
  /\ stNote = [i \in Slots |-> [s \in Streams |-> 0]]
  /\ hph = [i \in Slots |-> IF i \in H1 THEN "body" ELSE "none"]
  /\ opPend = [i \in Slots |-> FALSE] /\ opTerm = [i \in Slots |-> 0] /\ work = [i \in Slots |-> FALSE]
  /\ ctxAlive = TRUE /\ reclaimed = FALSE /\ bufFreed = FALSE /\ wakeOpen = TRUE /\ timer = FALSE
  /\ acc = (Model = "C")
  /\ sc = 1 /\ sst = "ws" /\ cb = NoCb /\ snap = {}
  /\ ev = {}

Active == {i \in Slots : ph[i] = "open" \/ (ph[i] = "closing" /\ ~BugActiveOpenOnly)}
(* A completion loop's posted operations on a slot: the deferred release's cancelled ops, or the
 * receive (until the client's FIN) and the send (while output is queued) of an open connection. *)
Posted(i) == Model = "C" /\ ~reclaimed /\
             (ph[i] = "closing" \/ (ph[i] = "open" /\ (outQ[i] \/ ~inFin[i])))
LoopErr == IF ctxAlive THEN {} ELSE {"loop_after_free"}

(* The release cleanup of slot i during the run (kl_http_conn_release's hooks). *)
CleanupWs(i) ==
  /\ wsClosed' = IF wsSess[i] /\ (~wsRecv[i] \/ BugWsIgnoresCloseReceived)
                   THEN [wsClosed EXCEPT ![i] = @ + 1] ELSE wsClosed
  /\ wsSess' = IF BugSessionNotCleared THEN wsSess ELSE [wsSess EXCEPT ![i] = FALSE]
CleanupH2(i) ==
  /\ stNote' = [stNote EXCEPT ![i] = [s \in Streams |->
                  IF h2Sess[i] /\ stOpen[i][s] /\ stOwed[i][s] THEN @[s] + 1 ELSE @[s]]]
  /\ stOwed' = [stOwed EXCEPT ![i] = [s \in Streams |-> FALSE]]
  /\ stOpen' = [stOpen EXCEPT ![i] = [s \in Streams |-> FALSE]]
  /\ h2Sess' = IF BugSessionNotCleared THEN h2Sess ELSE [h2Sess EXCEPT ![i] = FALSE]

------------------------------------------------------------------------------
\* The run.

RunStore ==
  /\ pc = "pre" /\ pc' = "recheck" /\ running' = TRUE /\ draining' = FALSE
  /\ UNCHANGED <<stopReq, past, dlWrites, stp, connV, wsV, h2V, h1V, loopV, curV, ev>>

RunRecheck ==
  /\ pc = "recheck"
  /\ IF stopReq # "NONE" /\ ~BugNoStartupRecheck
       THEN pc' = "returned" /\ running' = FALSE /\ draining' = FALSE
       ELSE pc' = "top" /\ UNCHANGED <<running, draining>>
  /\ UNCHANGED <<stopReq, past, dlWrites, stp, connV, wsV, h2V, h1V, loopV, curV, ev>>

LoopTop ==
  /\ pc = "top" /\ pc' = IF running THEN "tick" ELSE "returned"
  /\ UNCHANGED <<running, draining, stopReq, past, dlWrites, stp, connV, wsV, h2V, h1V, loopV, curV, ev>>

EndTick ==
  /\ pc = "tick" /\ pc' = "top"
  /\ running' = IF draining /\ (Active = {} \/ (past /\ ~BugDeadlineIgnored)) THEN FALSE ELSE running
  /\ UNCHANGED <<draining, stopReq, past, dlWrites, stp, connV, wsV, h2V, h1V, loopV, curV, ev>>

(* Time passes the drain deadline, during the loop's wait (kl_http_server_drain_wait bounds it). *)
Tick ==
  /\ pc = "tick" /\ draining /\ ~past /\ past' = TRUE
  /\ UNCHANGED <<pc, running, draining, stopReq, dlWrites, stp, connV, wsV, h2V, h1V, loopV, curV, ev>>

StopCall(k) ==
  /\ stp[k] = "idle" /\ pc \in PreFree
  /\ IF ~DrainTimeout
       THEN stopReq' = "ESTABLISHED" /\ stp' = [stp EXCEPT ![k] = "force"]
     ELSE IF BugStopNoClaim
       THEN stp' = [stp EXCEPT ![k] = IF stopReq = "ESTABLISHED" THEN "force" ELSE "pub"]
            /\ UNCHANGED stopReq
     ELSE CASE stopReq = "NONE"        -> stopReq' = "CLAIMED" /\ stp' = [stp EXCEPT ![k] = "pub"]
            [] stopReq = "ESTABLISHED" -> stp' = [stp EXCEPT ![k] = "force"] /\ UNCHANGED stopReq
            [] OTHER                   -> stp' = [stp EXCEPT ![k] = "done"] /\ UNCHANGED stopReq
  /\ UNCHANGED <<pc, running, draining, past, dlWrites, connV, wsV, h2V, h1V, loopV, curV, ev>>

StopStep(k) ==
  /\ stp[k] \in {"pub", "force"} /\ stp' = [stp EXCEPT ![k] = "done"]
  /\ IF stp[k] = "pub"
       THEN /\ dlWrites' = dlWrites + 1 /\ draining' = TRUE /\ past' = FALSE
            /\ stopReq' = "ESTABLISHED"
            /\ UNCHANGED <<running, ev>>
       ELSE /\ running' = FALSE
            /\ ev' = ev \cup (IF pc \in RunPcs THEN {"anyForce"} ELSE {})
                        \cup (IF draining /\ ~past /\ pc \in {"top", "tick"} THEN {"forced"} ELSE {})
            /\ UNCHANGED <<dlWrites, draining, past, stopReq>>
  /\ UNCHANGED <<pc, connV, wsV, h2V, h1V, loopV, curV>>

------------------------------------------------------------------------------
\* Connections during the run. None of these is fair: a client may never finish.

(* ConnEnd is not enabled on a suspended connection: its ends (hang-up, deadline, death) are
 * kl_async_* terminals, the async_op model's subject. *)
ConnEnd(i) ==
  /\ pc = "tick" /\ ph[i] = "open" /\ hph[i] # "susp"
  /\ IF Model = "R"
       THEN /\ ph' = [ph EXCEPT ![i] = "ended"] /\ CleanupWs(i) /\ CleanupH2(i)
            /\ UNCHANGED closing
       ELSE /\ ph' = [ph EXCEPT ![i] = "closing"] /\ closing' = [closing EXCEPT ![i] = TRUE]
            /\ UNCHANGED <<wsSess, wsClosed, h2Sess, stOpen, stOwed, stNote>>
  /\ UNCHANGED <<runV, outQ, inFin, wsRecv, stSealed, h1V, loopV, curV, ev>>

WsCloseFrame(i) ==
  /\ pc = "tick" /\ ph[i] = "open" /\ wsSess[i] /\ ~wsRecv[i]
  /\ wsRecv' = [wsRecv EXCEPT ![i] = TRUE]
  /\ IF Model = "R"
       THEN /\ ph' = [ph EXCEPT ![i] = "ended"] /\ UNCHANGED closing
            /\ wsClosed' = [wsClosed EXCEPT ![i] = @ + (IF BugWsIgnoresCloseReceived THEN 2 ELSE 1)]
            /\ wsSess' = IF BugSessionNotCleared THEN wsSess ELSE [wsSess EXCEPT ![i] = FALSE]
       ELSE /\ ph' = [ph EXCEPT ![i] = "closing"] /\ closing' = [closing EXCEPT ![i] = TRUE]
            /\ wsClosed' = [wsClosed EXCEPT ![i] = @ + 1] /\ UNCHANGED wsSess
  /\ UNCHANGED <<runV, outQ, inFin, h2V, h1V, loopV, curV, ev>>

(* Completion: the last posted op of a closing connection completes (comp_ops reaches 0 in
 * comp_on_read / comp_on_write); its release runs now. *)
OpsRetire(i) ==
  /\ pc = "tick" /\ ph[i] = "closing"
  /\ ph' = [ph EXCEPT ![i] = "ended"] /\ CleanupWs(i) /\ CleanupH2(i)
  /\ UNCHANGED <<runV, outQ, inFin, closing, wsRecv, stSealed, h1V, loopV, curV, ev>>

StreamReset(i, s) ==
  /\ pc = "tick" /\ ph[i] = "open" /\ h2Sess[i] /\ stOpen[i][s]
  /\ stNote' = [stNote EXCEPT ![i][s] = IF stOwed[i][s] THEN @ + 1 ELSE @]
  /\ stOwed' = [stOwed EXCEPT ![i][s] = FALSE] /\ stOpen' = [stOpen EXCEPT ![i][s] = FALSE]
  /\ UNCHANGED <<runV, connV, wsV, h2Sess, stSealed, h1V, loopV, curV, ev>>

Flush(i) ==
  /\ Model = "C" /\ i \in H1 /\ pc = "tick" /\ ph[i] = "open" /\ outQ[i] /\ outQ' = [outQ EXCEPT ![i] = FALSE]
  /\ UNCHANGED <<runV, ph, inFin, closing, wsV, h2V, h1V, loopV, curV, ev>>

ClientFin(i) ==
  /\ Model = "C" /\ i \in H1 /\ pc = "tick" /\ ph[i] = "open" /\ ~inFin[i] /\ inFin' = [inFin EXCEPT ![i] = TRUE]
  /\ UNCHANGED <<runV, ph, outQ, closing, wsV, h2V, h1V, loopV, curV, ev>>

Suspend(i) ==
  /\ pc = "tick" /\ ph[i] = "open" /\ hph[i] = "body" /\ ~closing[i] /\ ~opPend[i]
  /\ hph' = [hph EXCEPT ![i] = "susp"] /\ opPend' = [opPend EXCEPT ![i] = TRUE]
  /\ work' = [work EXCEPT ![i] = TRUE]
  /\ UNCHANGED <<runV, connV, wsV, h2V, opTerm, loopV, curV, ev>>

(* A worker's done_fn calls kl_async_complete with its token: accepted for the pending suspension
 * during the run, and after it returned (kl_thread_pool_free runs the done queue before
 * kl_http_server_free, the recommended order); after the free, async_lookup finds no pool. *)
DoneFn(i) ==
  /\ work[i] /\ pc \in {"tick", "returned", "done"} /\ work' = [work EXCEPT ![i] = FALSE]
  /\ IF opPend[i] /\ pc \in {"tick", "returned"}
       THEN /\ opPend' = [opPend EXCEPT ![i] = FALSE] /\ opTerm' = [opTerm EXCEPT ![i] = @ + 1]
            /\ hph' = [hph EXCEPT ![i] = "idle"]
            \* kl_http_comp_resume: a completion loop posts the resumed connection's I/O
            /\ outQ' = IF Model = "C" THEN [outQ EXCEPT ![i] = TRUE] ELSE outQ
            /\ ev' = ev \cup (IF pc = "returned" THEN {"resumeAfterReturn"} ELSE {})
       ELSE /\ ev' = ev \cup (IF pc = "done" THEN {"lateDone"} ELSE {})
            /\ UNCHANGED <<opPend, opTerm, hph, outQ>>
  /\ UNCHANGED <<runV, ph, inFin, closing, wsV, h2V, loopV, curV>>

(* The drain closes the listener; its cancelled accepts are reaped by the ordinary loop. *)
AcceptRetire ==
  /\ pc = "tick" /\ draining /\ acc /\ acc' = FALSE
  /\ UNCHANGED <<runV, connV, wsV, h2V, h1V, ctxAlive, reclaimed, bufFreed, wakeOpen, timer, curV, ev>>

ArmTimer ==
  /\ pc = "tick" /\ ~timer /\ timer' = TRUE
  /\ UNCHANGED <<runV, connV, wsV, h2V, h1V, ctxAlive, reclaimed, bufFreed, wakeOpen, acc, curV, ev>>

------------------------------------------------------------------------------
\* kl_http_server_free. Called once the run returned and every stopper returned.

FreeBegin ==
  /\ pc = "returned" /\ \A k \in Stoppers : stp[k] \in {"idle", "done"}
  /\ pc' = Order[1]
  /\ snap' = IF BugCancelSinglePass THEN {i \in Slots : opPend[i]} ELSE {}
  /\ UNCHANGED <<running, draining, stopReq, past, dlWrites, stp, connV, wsV, h2V, h1V, loopV,
                 sc, sst, cb, ev>>

(* kl_async_cancel_all: while the list is not empty, cancel its head (async_cancel_conn). *)
FCancel(i) ==
  /\ pc = "f_cancel" /\ cb = NoCb /\ opPend[i]
  /\ BugCancelSinglePass => i \in snap
  /\ snap' = snap \ {i}
  /\ opPend' = [opPend EXCEPT ![i] = FALSE] /\ opTerm' = [opTerm EXCEPT ![i] = @ + 1]
  /\ cb' = [k |-> "cancel", c |-> i, s |-> 0] /\ ev' = ev \cup LoopErr
  /\ UNCHANGED <<runV, connV, wsV, h2V, hph, work, loopV, sc, sst>>

FCancelDone ==
  /\ pc = "f_cancel" /\ cb = NoCb
  /\ IF BugCancelSinglePass THEN \A i \in snap : ~opPend[i] ELSE \A i \in Slots : ~opPend[i]
  /\ pc' = NextPc /\ snap' = {}
  /\ UNCHANGED <<running, draining, stopReq, past, dlWrites, stp, connV, wsV, h2V, h1V, loopV,
                 sc, sst, cb, ev>>

(* kl_http_comp_quiesce_accepts, while an accept is still posted: an accept completion goes to the
 * listener (which retires it). *)
FQuiesceAccept ==
  /\ pc = "f_quiesce" /\ cb = NoCb /\ acc /\ acc' = FALSE /\ ev' = ev \cup LoopErr
  /\ UNCHANGED <<runV, connV, wsV, h2V, h1V, ctxAlive, reclaimed, bufFreed, wakeOpen, timer, curV>>

(* ... any other completion kl_comp_drain reaps (a slot's receive or send) is dropped undispatched.
 * BugQuiesceLiveTick dispatches it: the HTTP step runs (an HTTP/1.1 body completion's handler may
 * suspend its connection: no slot is closing yet). *)
FQuiesceReap(i) ==
  /\ pc = "f_quiesce" /\ cb = NoCb /\ acc /\ Posted(i)
  /\ IF BugQuiesceLiveTick
       THEN /\ ev' = ev \cup {"delivered"} \cup LoopErr
            /\ IF i \in H1 /\ ph[i] = "open" /\ hph[i] = "body" /\ ~closing[i] /\ ~opPend[i]
                 THEN \/ /\ hph' = [hph EXCEPT ![i] = "susp"] /\ opPend' = [opPend EXCEPT ![i] = TRUE]
                         /\ work' = [work EXCEPT ![i] = TRUE] /\ UNCHANGED opTerm
                      \/ UNCHANGED h1V
                 ELSE UNCHANGED h1V
       ELSE /\ ev' = ev \cup {"dropped"} \cup LoopErr
            /\ UNCHANGED h1V
  /\ UNCHANGED <<runV, connV, wsV, h2V, loopV, curV>>

(* BugQuiesceLiveTick only: the live tick fires a due timer. *)
FQuiesceTimer ==
  /\ pc = "f_quiesce" /\ cb = NoCb /\ BugQuiesceLiveTick /\ timer
  /\ timer' = FALSE /\ ev' = ev \cup {"delivered"}
  /\ UNCHANGED <<runV, connV, wsV, h2V, h1V, ctxAlive, reclaimed, bufFreed, wakeOpen, acc, curV>>

FQuiesce ==
  /\ pc = "f_quiesce" /\ cb = NoCb /\ ~acc /\ pc' = NextPc
  /\ UNCHANGED <<running, draining, stopReq, past, dlWrites, stp, connV, wsV, h2V, h1V, loopV, curV, ev>>

FMark ==
  /\ pc = "f_mark" /\ cb = NoCb /\ pc' = NextPc /\ sc' = 1 /\ sst' = "ws"
  /\ closing' = IF BugNoClosingMarkFirst THEN closing ELSE [i \in Slots |-> TRUE]
  /\ UNCHANGED <<running, draining, stopReq, past, dlWrites, stp, ph, outQ, inFin, wsV, h2V, h1V,
                 loopV, cb, snap, ev>>

Skip(i) == BugSkipClosing /\ ph[i] = "closing"

(* kl_ws_server_cleanup on slot sc: close_sent is set (a frame on_close sends fails), on_close (1006)
 * unless a close frame was received, and c->ws cleared, all in this step. *)
SessWs ==
  LET i == sc  fire == wsSess[i] /\ ~Skip(i) /\ (~wsRecv[i] \/ BugWsIgnoresCloseReceived) IN
  /\ pc = "f_sess" /\ cb = NoCb /\ sst = "ws" /\ sst' = "seal"
  /\ closing' = IF BugNoClosingMarkFirst THEN [closing EXCEPT ![i] = TRUE] ELSE closing
  /\ wsClosed' = IF fire THEN [wsClosed EXCEPT ![i] = @ + 1] ELSE wsClosed
  /\ cb' = IF fire THEN [k |-> "ws", c |-> i, s |-> 0] ELSE NoCb
  /\ ev' = IF fire THEN ev \cup LoopErr ELSE ev
  /\ wsSess' = IF wsSess[i] /\ ~Skip(i) /\ ~BugSessionNotCleared THEN [wsSess EXCEPT ![i] = FALSE]
               ELSE wsSess
  /\ UNCHANGED <<runV, ph, outQ, inFin, wsRecv, h2V, h1V, loopV, sc, snap>>

(* h2_streams_release_all, first loop: every streamed response is sealed before any producer hears. *)
SessSeal ==
  LET i == sc IN
  /\ pc = "f_sess" /\ cb = NoCb /\ sst = "seal" /\ sst' = "notify"
  /\ stSealed' = IF h2Sess[i] /\ ~Skip(i) /\ ~BugNoSealFirst
                   THEN [stSealed EXCEPT ![i] = [s \in Streams |-> @[s] \/ (stOpen[i][s] /\ stOwed[i][s])]]
                   ELSE stSealed
  /\ UNCHANGED <<runV, connV, wsV, h2Sess, stOpen, stOwed, stNote, h1V, loopV, sc, cb, snap, ev>>

(* h2_stream_closed: the notification is owed (streaming) and cleared before the producer runs;
 * kl_http_response_stream_closed clears its fn before calling it. *)
SessNotify(s) ==
  LET i == sc IN
  /\ pc = "f_sess" /\ cb = NoCb /\ sst = "notify"
  /\ h2Sess[i] /\ ~Skip(i) /\ stOpen[i][s] /\ stOwed[i][s]
  /\ \A t \in Streams : t < s => ~(stOpen[i][t] /\ stOwed[i][t])     \* in slot order
  /\ stOwed' = [stOwed EXCEPT ![i][s] = FALSE] /\ stNote' = [stNote EXCEPT ![i][s] = @ + 1]
  /\ stSealed' = [stSealed EXCEPT ![i][s] = TRUE]
  /\ cb' = [k |-> "st", c |-> i, s |-> s] /\ ev' = ev \cup LoopErr
  /\ UNCHANGED <<runV, connV, wsV, h2Sess, stOpen, h1V, loopV, sc, sst, snap>>

(* h2_stream_destroy of every stream, the session freed and c->h2 cleared; next slot. *)
SessDestroy ==
  LET i == sc IN
  /\ pc = "f_sess" /\ cb = NoCb /\ sst = "notify"
  /\ ~(h2Sess[i] /\ ~Skip(i) /\ \E s \in Streams : stOpen[i][s] /\ stOwed[i][s])
  /\ IF h2Sess[i] /\ ~Skip(i)
       THEN /\ stOpen' = [stOpen EXCEPT ![i] = [s \in Streams |-> FALSE]]
            /\ h2Sess' = IF BugSessionNotCleared THEN h2Sess ELSE [h2Sess EXCEPT ![i] = FALSE]
       ELSE UNCHANGED <<stOpen, h2Sess>>
  /\ IF sc = N THEN pc' = NextPc /\ sc' = 1 ELSE sc' = sc + 1 /\ UNCHANGED pc
  /\ sst' = "ws"
  /\ UNCHANGED <<running, draining, stopReq, past, dlWrites, stp, connV, wsV, stOwed, stSealed,
                 stNote, h1V, loopV, cb, snap, ev>>

FWake ==
  /\ pc = "f_wake" /\ cb = NoCb /\ pc' = NextPc /\ wakeOpen' = FALSE
  /\ UNCHANGED <<running, draining, stopReq, past, dlWrites, stp, connV, wsV, h2V, h1V, ctxAlive,
                 reclaimed, bufFreed, timer, acc, curV, ev>>

FCtx ==
  /\ pc = "f_ctx" /\ cb = NoCb /\ pc' = NextPc
  /\ ctxAlive' = FALSE /\ timer' = FALSE /\ reclaimed' = (Model = "C")
  /\ ev' = ev \cup (IF timer /\ "armedInFree" \in ev THEN {"droppedInFree"} ELSE {})
  /\ UNCHANGED <<running, draining, stopReq, past, dlWrites, stp, connV, wsV, h2V, h1V, bufFreed,
                 wakeOpen, acc, curV>>

(* kl_http_conn_pool_free: its own end_sessions call (a no-op once every session was ended and
 * cleared), then the slots' sockets and buffers. *)
FPool ==
  LET again(i) == wsSess[i] /\ ~Skip(i) /\ (~wsRecv[i] \/ BugWsIgnoresCloseReceived)
      againSt(i, s) == h2Sess[i] /\ ~Skip(i) /\ stOpen[i][s] /\ stOwed[i][s] IN
  /\ pc = "f_pool" /\ cb = NoCb /\ pc' = NextPc
  /\ wsClosed' = [i \in Slots |-> IF again(i) THEN wsClosed[i] + 1 ELSE wsClosed[i]]
  /\ stNote' = [i \in Slots |-> [s \in Streams |-> IF againSt(i, s) THEN stNote[i][s] + 1 ELSE stNote[i][s]]]
  /\ ev' = IF (\E i \in Slots : again(i) \/ \E s \in Streams : againSt(i, s)) THEN ev \cup LoopErr ELSE ev
  /\ bufFreed' = TRUE
  /\ UNCHANGED <<running, draining, stopReq, past, dlWrites, stp, connV, wsSess, wsRecv, h2Sess,
                 stOpen, stOwed, stSealed, h1V, ctxAlive, reclaimed, wakeOpen, timer, acc, curV>>

(* What a terminal callback does in its one step. Every callback may: nothing; arm a timer (or a
 * watcher); try kl_async_suspend on an HTTP/1.1 connection still reading a streamed body (admitted
 * while `freeing` is set, see the "susp" arm); write to
 * an HTTP/2 stream (queued); on a completion loop, write to another connection (post a send).
 * on_cancel only: kl_async_complete / kl_async_cancel of another pending suspension. *)
Acts(c) ==
  {<<"none">>, <<"timer">>} \cup {<<"susp", j>> : j \in H1}
  \cup {<<"write", j, s>> : j \in H2, s \in Streams}
  \cup (IF Model = "C" THEN {<<"post", j>> : j \in Slots \ {c.c}} ELSE {})
  \cup (IF c.k \in {"cancel", "resume"} THEN {<<"term", j, t>> : j \in H1, t \in {"complete", "cancel"}}
       ELSE {})
  \cup (IF c.k = "resume" THEN {<<"resusp">>} ELSE {})

CbBody ==
  /\ cb # NoCb
  /\ \E a \in Acts(cb) :
       CASE a[1] = "none" ->
              /\ cb' = NoCb /\ UNCHANGED <<connV, h1V, timer, ev>>
         [] a[1] = "timer" ->
              /\ cb' = NoCb /\ timer' = TRUE /\ ev' = ev \cup {"armedInFree"} \cup LoopErr
              /\ UNCHANGED <<connV, h1V>>
         [] a[1] = "susp" ->
              \* Suspending ANOTHER connection j. No frame of j is on the stack (j's dispatch_depth is
              \* 0: kl_http_conn_in_driving_frame is false), which kl_async_suspend admits only while
              \* s->freeing is set (Freeing). The state
              \* conditions apply either way: a slot the cancel pass already cancelled stays "susp",
              \* and a slot marked closing is refused. An eligible slot refused only for want of
              \* `freeing` breaks the documented teardown contract (TeardownSuspendAdmitted).
              LET j == a[2]
                  st == ph[j] = "open" /\ hph[j] = "body" /\ ~closing[j] /\ ~opPend[j]
                  ok == st /\ Freeing(pc) IN
              /\ cb' = NoCb /\ UNCHANGED <<connV, timer>>
              /\ IF ok
                   THEN /\ hph' = [hph EXCEPT ![j] = "susp"] /\ opPend' = [opPend EXCEPT ![j] = TRUE]
                        \* a new suspension's terminals count from 0 (j may be a resumed slot whose
                        \* earlier suspension already had its one terminal)
                        /\ work' = [work EXCEPT ![j] = TRUE] /\ opTerm' = [opTerm EXCEPT ![j] = 0]
                        /\ ev' = ev \cup LoopErr \cup (IF cb.k = "cancel" THEN {"cancelSusp"} ELSE {})
                   ELSE /\ UNCHANGED h1V                                       \* refused
                        /\ ev' = ev \cup (IF st THEN {"teardownSuspRefused"} ELSE {})
         [] a[1] = "write" ->   \* queued on an unsealed stream (never flushed: no tick runs), else refused
              LET j == a[2]  s == a[3]
                  queued == h2Sess[j] /\ stOpen[j][s] /\ ~stSealed[j][s] IN
              /\ cb' = NoCb /\ UNCHANGED <<connV, h1V, timer>>
              /\ ev' = ev \cup (IF queued /\ j # cb.c THEN {"lost"} ELSE {})
                          \cup (IF queued /\ j = cb.c THEN {"sibling_queued"} ELSE {})
         [] a[1] = "post" ->    \* a send posted, unless the slot is closing (or not open)
              LET j == a[2]  ok == ph[j] = "open" /\ ~closing[j] IN
              /\ cb' = NoCb /\ UNCHANGED <<ph, inFin, closing, h1V, timer>>
              /\ IF ok
                   THEN /\ outQ' = [outQ EXCEPT ![j] = TRUE]
                        /\ ev' = ev \cup LoopErr \cup (IF cb.k = "cancel" THEN {"postInCancel"} ELSE {})
                   ELSE UNCHANGED <<outQ, ev>>
         [] a[1] = "resusp" ->
              \* The on_resume of a suspension an on_cancel completed suspends its own connection again:
              \* kl_async_complete runs it in that connection's frame (dispatch_depth 1, PROCESSING, not
              \* yet closing), so kl_async_suspend accepts it whether or not `freeing` is set. The
              \* "complete" arm already posted the resumed connection's I/O on a completion loop, which
              \* the code skips when on_resume suspends again: an over-approximation (one more send).
              LET j == cb.c
                  ok == ph[j] = "open" /\ ~closing[j] /\ ~opPend[j] IN
              /\ cb' = NoCb /\ UNCHANGED <<connV, timer>>
              /\ IF ok
                   THEN /\ hph' = [hph EXCEPT ![j] = "susp"] /\ opPend' = [opPend EXCEPT ![j] = TRUE]
                        /\ work' = [work EXCEPT ![j] = TRUE]
                        \* opTerm counts the terminals of the slot's latest suspension: a new one
                        \* starts at 0 (its predecessor's one terminal was checked when it fired)
                        /\ opTerm' = [opTerm EXCEPT ![j] = 0]
                        /\ ev' = ev \cup LoopErr \cup {"resumeSusp"}
                   ELSE UNCHANGED <<h1V, ev>>
         [] OTHER ->            \* "term": complete or cancel another pending suspension
              LET j == a[2]  t == a[3] IN
              IF opPend[j] /\ j # cb.c
                THEN /\ opPend' = [opPend EXCEPT ![j] = FALSE] /\ opTerm' = [opTerm EXCEPT ![j] = @ + 1]
                     \* its on_resume ("resume") or on_cancel ("cancel") runs next
                     /\ cb' = [k |-> IF t = "complete" THEN "resume" ELSE "cancel", c |-> j, s |-> 0]
                     /\ ev' = ev \cup {"termInCancel"} \cup LoopErr
                     /\ UNCHANGED <<work, timer, inFin>>
                     /\ IF t = "complete"
                          \* its on_resume may build the answer ("idle") or, on a streaming route,
                          \* await the body (kl_http_request_await_body: READING_BODY at depth 0,
                          \* "body"), which a later callback of the free may then suspend ("susp")
                          THEN /\ \E h \in {"idle", "body"} : hph' = [hph EXCEPT ![j] = h]
                               /\ UNCHANGED <<ph, closing>>
                               \* kl_http_comp_resume: a completion loop posts its I/O
                               /\ outQ' = IF Model = "C" THEN [outQ EXCEPT ![j] = TRUE] ELSE outQ
                          ELSE \* async_cancel_close: CLOSED and released (deferred on completion)
                               /\ UNCHANGED <<hph, outQ>>
                               /\ ph' = [ph EXCEPT ![j] = IF Model = "R" THEN "ended" ELSE "closing"]
                               /\ closing' = IF Model = "C" THEN [closing EXCEPT ![j] = TRUE] ELSE closing
                ELSE /\ cb' = NoCb /\ UNCHANGED <<connV, h1V, timer, ev>>   \* refused
  \* Only an accepted "term" leaves a callback to run (j's): that listed suspension is gone, so a
  \* single cancel walk (BugCancelSinglePass) does not visit j again.
  /\ snap' = IF cb' # NoCb THEN snap \ {cb'.c} ELSE snap
  /\ UNCHANGED <<runV, wsV, h2V, ctxAlive, reclaimed, bufFreed, wakeOpen, acc, sc, sst>>

Next ==
  \/ RunStore \/ RunRecheck \/ LoopTop \/ EndTick \/ Tick
  \/ \E k \in Stoppers : StopCall(k) \/ StopStep(k)
  \/ \E i \in Slots : ConnEnd(i) \/ WsCloseFrame(i) \/ OpsRetire(i) \/ Flush(i) \/ ClientFin(i)
                      \/ Suspend(i) \/ DoneFn(i) \/ FCancel(i) \/ FQuiesceReap(i)
  \/ \E i \in Slots, s \in Streams : StreamReset(i, s)
  \/ AcceptRetire \/ ArmTimer
  \/ FreeBegin \/ FCancelDone \/ FQuiesceAccept \/ FQuiesceTimer \/ FQuiesce \/ FMark
  \/ SessWs \/ SessSeal \/ (\E s \in Streams : SessNotify(s)) \/ SessDestroy
  \/ FWake \/ FCtx \/ FPool \/ CbBody

Spec == Init /\ [][Next]_vars

(* The run and the stoppers make progress; time passes; clients and the free do not have to.
 * Assumed: every loop wait returns (it is bounded by KL_POLL_TIMEOUT_MS and
 * kl_http_server_drain_wait), so the tick's end (EndTick) is always reached. *)
Fair == /\ WF_vars(RunStore) /\ WF_vars(RunRecheck) /\ WF_vars(LoopTop) /\ WF_vars(EndTick)
        /\ SF_vars(Tick)
        /\ \A k \in Stoppers : WF_vars(StopStep(k))
FairSpec == Spec /\ Fair

------------------------------------------------------------------------------
TypeOK ==
  /\ pc \in PreFree \cup FreePcs \cup {"done"}
  /\ stopReq \in {"NONE", "CLAIMED", "ESTABLISHED"}
  /\ \A i \in Slots : ph[i] \in {"open", "closing", "ended"}

(* Each terminal at most once: async on_cancel / on_resume (per suspension: opTerm counts the slot's
 * latest one, reset when a resumed on_resume suspends again), WebSocket on_close, stream close. *)
TerminalAtMostOnce ==
  \A i \in Slots : wsClosed[i] <= 1 /\ opTerm[i] <= 1 /\ \A s \in Streams : stNote[i][s] <= 1
(* Once the free is done, every terminal fired: each WebSocket's on_close, each streamed response's
 * close notification, each suspension's on_resume or on_cancel. *)
TerminalsComplete ==
  pc = "done" =>
    /\ \A i \in WS : wsClosed[i] >= 1
    /\ \A i \in H2, s \in Streams : stNote[i][s] >= 1
    /\ \A i \in H1 : hph[i] = "susp" => opTerm[i] >= 1
(* Every terminal callback, anything it arms, and the quiesce run while the event context is alive. *)
CallbacksWhileLoopAlive == "loop_after_free" \notin ev
(* Once the free began, nothing is dispatched: no timer, watcher or connection completion. *)
NothingDeliveredInFree == "delivered" \notin ev
(* No suspension is pending after kl_async_cancel_all finished: none would ever get its on_cancel. *)
NoSuspensionOutlivesCancel == AfterCancel(pc) => \A i \in Slots : ~opPend[i]
(* The documented teardown contract: an on_cancel (or a callback it runs) that suspends another
 * connection handling a request is accepted, though no frame of it is on the stack. *)
TeardownSuspendAdmitted == "teardownSuspRefused" \notin ev
(* No slot buffer is freed under an operation a completion loop still has posted. *)
NoBufferUnderPostedOp == bufFreed => \A i \in Slots : ~Posted(i)
(* A producer notified of its stream's close finds every sibling stream already sealed. *)
SiblingWriteRefused == "sibling_queued" \notin ev
(* A terminal callback may call kl_http_server_stop: the stop wakeup is still open. *)
StopWakeupOpenInCallbacks == cb # NoCb => wakeOpen
(* The drain's deadline has one writer. *)
DeadlineOneWriter == dlWrites <= 1
(* The run does not start another tick once the drain deadline passed: it returns. *)
RunStopsAtDeadline == (pc = "top" /\ draining /\ past) => ~running
(* A drain that ends before its deadline, and not by a second stop, ends with no slot that still has
 * operations posted (a release in progress). *)
DrainWaitsForClosing ==
  (pc = "returned" /\ draining /\ ~past /\ "anyForce" \notin ev) => \A i \in Slots : ph[i] # "closing"

RunOver == pc \notin RunPcs
(* A stop ends the run (by the deadline when draining; connections need not have ended). *)
StopEndsRun == (\E k \in Stoppers : stp[k] # "idle") ~> RunOver

(* Reachability witnesses: each is EXPECTED to be violated (the state exists). *)
W_OpenAtReturn       == ~(pc = "returned" /\ draining /\ past /\ \E i \in Slots : ph[i] = "open")
W_TimerDroppedInFree == "droppedInFree" \notin ev
W_LateDoneFn         == "lateDone" \notin ev
W_ResumeAfterReturn  == "resumeAfterReturn" \notin ev
W_SuspendInOnCancel  == "cancelSusp" \notin ev
W_TermInOnCancel     == "termInCancel" \notin ev
W_ResuspendInFree    == "resumeSusp" \notin ev
W_PostInOnCancel     == "postInCancel" \notin ev
W_DroppedInQuiesce   == "dropped" \notin ev
W_H2WriteLostInFree  == "lost" \notin ev
W_ClosingAtFree      == ~(pc = "f_sess" /\ \E i \in WS : ph[i] = "closing" /\ wsSess[i] /\ wsRecv[i])
W_SecondStopForces   == "forced" \notin ev
=============================================================================
