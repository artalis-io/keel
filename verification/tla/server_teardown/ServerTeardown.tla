--------------------------- MODULE ServerTeardown ---------------------------
\* The server's end of life: kl_http_server_stop (plain, or a graceful drain with its deadline), the
\* run loop returning, and kl_http_server_free tearing down what is left: the async cancel, the
\* completion accept quiesce, the session-end pass with its terminal callbacks (WebSocket on_close,
\* each HTTP/2 stream's close notification) while the event context is alive, the stop wakeup, the
\* event context free (which reclaims a completion loop's posted operations) and the pool free.
\*
\* Models:
\*   src/protocols/http/http_server_core.c: kl_http_server_free accept_alive kl_async_cancel_all kl_http_comp_quiesce_accepts kl_http_conn_pool_end_sessions stop_wake_rd kl_event_ctx_free kl_http_conn_pool_free kl_http_server_drain_progress kl_http_server_drain_wait server_drain_stop_listening kl_http_server_run_completion_loop kl_http_server_conn_release
\*   src/protocols/http/http_server.c: server_run kl_http_server_stop kl_http_server_stop_claim kl_http_server_stop_publish stop_requested KL_HTTP_STOP_NONE KL_HTTP_STOP_CLAIMED KL_HTTP_STOP_ESTABLISHED drain_deadline_ms kl_timer_fire kl_async_sweep_deadlines
\*   src/protocols/http/http_connection.c: kl_http_conn_pool_end_sessions kl_http_conn_pool_free kl_http_conn_release comp_closing
\*   src/protocols/http/async.c: kl_async_suspend comp_closing kl_async_cancel_all async_cancel_conn async_lookup on_cancel
\*   src/protocols/websocket/http_server_ws.c: kl_ws_server_cleanup ws_handle_close close_received close_sent on_close
\*   src/protocols/http2/http2_server.c: kl_http2_server_cleanup h2_streams_release_all h2_stream_closed h2_cb_on_stream_reset h2_sink_write h2_schedule_flush streaming stream_ended
\*   src/protocols/http/http_response.c: kl_http_response_stream_closed stream_close_fn
\*   src/event_ctx.c: kl_event_ctx_free dispatch_depth kl_event_close
\* End of models.
\*
\* Action map.
\*   Run: RunStore = server_run's `running = 1` (and `draining = 0`) store; RunRecheck = its re-read
\*   of stop_requested; LoopTop = the `while (running)` test; EndTick = the sweeps at the end of a
\*   tick, last kl_http_server_drain_progress (stops when nothing is active or the deadline passed);
\*   Tick = time passing the drain deadline (drain_deadline_ms).
\*   Stop: StopCall = kl_http_server_stop's decision (the stop_requested compare-and-swap of
\*   kl_http_server_stop_claim, or the plain stop's store); StopStep = its second store
\*   (kl_http_server_stop_publish: deadline, draining, ESTABLISHED; or `running = 0`).
\*   Connections during the run: ConnEnd (any end of a connection: kl_http_server_conn_release; on a
\*   completion loop the release is deferred, comp_closing set, until OpsRetire), WsCloseFrame
\*   (ws_handle_close), StreamReset (h2_cb_on_stream_reset), Suspend (kl_async_suspend from the
\*   handler), DoneFn (a worker's done_fn calling kl_async_complete), Flush and ClientFin (the
\*   independent output-queued and input-closed dimensions, on a completion loop's HTTP/1.1 slot),
\*   ArmTimer (a timer or watcher still armed when the run returns; kl_timer_fire during the run is
\*   not modeled: no property reads it).
\*   Free: FreeBegin (accept_alive = 0); FCancel / FCancelDone (kl_async_cancel_all, one on_cancel per
\*   step); FQuiesce (kl_http_comp_quiesce_accepts: completion only, routes only accepts, drops every
\*   other completion undispatched); FMark (kl_http_conn_pool_end_sessions marks every slot
\*   comp_closing); SessWs / SessSeal / SessNotify / SessDestroy (per slot: kl_ws_server_cleanup, then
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
  BugQuiesceLiveTick,        \* the teardown accept quiesce dispatches completions and timers
  BugNoClosingMarkFirst,     \* each slot is marked closing only when its own cleanup runs
  BugNoSealFirst,            \* each stream is sealed only when its own notification runs
  BugWsIgnoresCloseReceived, \* the WebSocket cleanup fires on_close even after a close frame
  BugSessionNotCleared,      \* the cleanup hooks leave c->ws / c->h2 set
  BugSkipClosing,            \* the session-end pass skips a slot whose release is in progress
  BugStopNoClaim,            \* a stop publishes unless the drain is established (no claim)
  BugDeadlineIgnored,        \* the drain stops only when nothing is active
  BugNoStartupRecheck        \* the run does not re-read stop_requested after `running = 1`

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
  ELSE <<"f_cancel", "f_quiesce", "f_mark", "f_sess", "f_wake", "f_ctx", "f_pool", "done">>
Idx(p) == CHOOSE n \in 1..Len(Order) : Order[n] = p
AfterCancel(p) == p \in (FreePcs \ {"f_cancel"}) \cup {"done"}

VARIABLES
  pc, running, draining, stopReq, past, dlWrites, stp,   \* run and stop
  ph, outQ, inFin, closing,                              \* per connection
  wsSess, wsRecv, wsClosed,                              \* WebSocket
  h2Sess, stOpen, stOwed, stSealed, stNote,              \* HTTP/2 and its streams
  hph, opPend, opTerm, work,                             \* HTTP/1.1 and its async op
  ctxAlive, reclaimed, bufFreed, wakeOpen, timer,        \* loop and pool
  sc, sst, cb,                                           \* session-end cursor, callback in progress
  err, armedInFree, droppedInFree, delivered, lost, lateDone, cancelSusp, forced   \* ghosts

runV   == <<pc, running, draining, stopReq, past, dlWrites, stp>>
connV  == <<ph, outQ, inFin, closing>>
wsV    == <<wsSess, wsRecv, wsClosed>>
h2V    == <<h2Sess, stOpen, stOwed, stSealed, stNote>>
h1V    == <<hph, opPend, opTerm, work>>
loopV  == <<ctxAlive, reclaimed, bufFreed, wakeOpen, timer>>
curV   == <<sc, sst, cb>>
ghostV == <<err, armedInFree, droppedInFree, delivered, lost, lateDone, cancelSusp, forced>>
vars == <<runV, connV, wsV, h2V, h1V, loopV, curV, ghostV>>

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
  /\ sc = 1 /\ sst = "ws" /\ cb = NoCb
  /\ err = {} /\ armedInFree = FALSE /\ droppedInFree = FALSE /\ delivered = FALSE /\ lost = FALSE
  /\ lateDone = FALSE /\ cancelSusp = FALSE /\ forced = FALSE

Active == {i \in Slots : ph[i] \in {"open", "closing"}}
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
  /\ UNCHANGED <<stopReq, past, dlWrites, stp, connV, wsV, h2V, h1V, loopV, curV, ghostV>>

RunRecheck ==
  /\ pc = "recheck"
  /\ IF stopReq # "NONE" /\ ~BugNoStartupRecheck
       THEN pc' = "returned" /\ running' = FALSE /\ draining' = FALSE
       ELSE pc' = "top" /\ UNCHANGED <<running, draining>>
  /\ UNCHANGED <<stopReq, past, dlWrites, stp, connV, wsV, h2V, h1V, loopV, curV, ghostV>>

LoopTop ==
  /\ pc = "top" /\ pc' = IF running THEN "tick" ELSE "returned"
  /\ UNCHANGED <<running, draining, stopReq, past, dlWrites, stp, connV, wsV, h2V, h1V, loopV, curV, ghostV>>

EndTick ==
  /\ pc = "tick" /\ pc' = "top"
  /\ running' = IF draining /\ (Active = {} \/ (past /\ ~BugDeadlineIgnored)) THEN FALSE ELSE running
  /\ UNCHANGED <<draining, stopReq, past, dlWrites, stp, connV, wsV, h2V, h1V, loopV, curV, ghostV>>

(* Time passes the drain deadline, during the loop's wait (kl_http_server_drain_wait bounds it). *)
Tick ==
  /\ pc = "tick" /\ draining /\ ~past /\ past' = TRUE
  /\ UNCHANGED <<pc, running, draining, stopReq, dlWrites, stp, connV, wsV, h2V, h1V, loopV, curV, ghostV>>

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
  /\ UNCHANGED <<pc, running, draining, past, dlWrites, connV, wsV, h2V, h1V, loopV, curV, ghostV>>

StopStep(k) ==
  /\ stp[k] \in {"pub", "force"} /\ stp' = [stp EXCEPT ![k] = "done"]
  /\ IF stp[k] = "pub"
       THEN /\ dlWrites' = dlWrites + 1 /\ draining' = TRUE /\ past' = FALSE
            /\ stopReq' = "ESTABLISHED"
            /\ UNCHANGED <<running, forced>>
       ELSE /\ running' = FALSE
            /\ forced' = (forced \/ (draining /\ ~past /\ pc \in {"top", "tick"}))
            /\ UNCHANGED <<dlWrites, draining, past, stopReq>>
  /\ UNCHANGED <<pc, connV, wsV, h2V, h1V, loopV, curV, err, armedInFree, droppedInFree, delivered,
                 lost, lateDone, cancelSusp>>

------------------------------------------------------------------------------
\* Connections during the run. None of these is fair: a client may never finish.

ConnEnd(i) ==
  /\ pc = "tick" /\ ph[i] = "open" /\ hph[i] # "susp"
  /\ IF Model = "R"
       THEN /\ ph' = [ph EXCEPT ![i] = "ended"] /\ CleanupWs(i) /\ CleanupH2(i)
            /\ UNCHANGED closing
       ELSE /\ ph' = [ph EXCEPT ![i] = "closing"] /\ closing' = [closing EXCEPT ![i] = TRUE]
            /\ UNCHANGED <<wsSess, wsClosed, h2Sess, stOpen, stOwed, stNote>>
  /\ UNCHANGED <<runV, outQ, inFin, wsRecv, stSealed, h1V, loopV, curV, ghostV>>

WsCloseFrame(i) ==
  /\ pc = "tick" /\ ph[i] = "open" /\ wsSess[i] /\ ~wsRecv[i]
  /\ wsRecv' = [wsRecv EXCEPT ![i] = TRUE]
  /\ IF Model = "R"
       THEN /\ ph' = [ph EXCEPT ![i] = "ended"] /\ UNCHANGED closing
            /\ wsClosed' = [wsClosed EXCEPT ![i] = @ + (IF BugWsIgnoresCloseReceived THEN 2 ELSE 1)]
            /\ wsSess' = IF BugSessionNotCleared THEN wsSess ELSE [wsSess EXCEPT ![i] = FALSE]
       ELSE /\ ph' = [ph EXCEPT ![i] = "closing"] /\ closing' = [closing EXCEPT ![i] = TRUE]
            /\ wsClosed' = [wsClosed EXCEPT ![i] = @ + 1] /\ UNCHANGED wsSess
  /\ UNCHANGED <<runV, outQ, inFin, h2V, h1V, loopV, curV, ghostV>>

(* Completion: the last posted op of a closing connection completes; its release runs now. *)
OpsRetire(i) ==
  /\ pc = "tick" /\ ph[i] = "closing"
  /\ ph' = [ph EXCEPT ![i] = "ended"] /\ CleanupWs(i) /\ CleanupH2(i)
  /\ UNCHANGED <<runV, outQ, inFin, closing, wsRecv, stSealed, h1V, loopV, curV, ghostV>>

StreamReset(i, s) ==
  /\ pc = "tick" /\ ph[i] = "open" /\ h2Sess[i] /\ stOpen[i][s]
  /\ stNote' = [stNote EXCEPT ![i][s] = IF stOwed[i][s] THEN @ + 1 ELSE @]
  /\ stOwed' = [stOwed EXCEPT ![i][s] = FALSE] /\ stOpen' = [stOpen EXCEPT ![i][s] = FALSE]
  /\ UNCHANGED <<runV, connV, wsV, h2Sess, stSealed, h1V, loopV, curV, ghostV>>

Flush(i) ==
  /\ Model = "C" /\ i \in H1 /\ pc = "tick" /\ ph[i] = "open" /\ outQ[i] /\ outQ' = [outQ EXCEPT ![i] = FALSE]
  /\ UNCHANGED <<runV, ph, inFin, closing, wsV, h2V, h1V, loopV, curV, ghostV>>

ClientFin(i) ==
  /\ Model = "C" /\ i \in H1 /\ pc = "tick" /\ ph[i] = "open" /\ ~inFin[i] /\ inFin' = [inFin EXCEPT ![i] = TRUE]
  /\ UNCHANGED <<runV, ph, outQ, closing, wsV, h2V, h1V, loopV, curV, ghostV>>

Suspend(i) ==
  /\ pc = "tick" /\ ph[i] = "open" /\ hph[i] = "body" /\ ~closing[i] /\ ~opPend[i]
  /\ hph' = [hph EXCEPT ![i] = "susp"] /\ opPend' = [opPend EXCEPT ![i] = TRUE]
  /\ work' = [work EXCEPT ![i] = TRUE]
  /\ UNCHANGED <<runV, connV, wsV, h2V, opTerm, loopV, curV, ghostV>>

(* A worker's done_fn calls kl_async_complete with its token: accepted only for the pending
 * suspension, during the run; after the server's free async_lookup finds no pool and refuses it. *)
DoneFn(i) ==
  /\ work[i] /\ pc \in {"tick", "done"} /\ work' = [work EXCEPT ![i] = FALSE]
  /\ IF opPend[i] /\ pc = "tick"
       THEN /\ opPend' = [opPend EXCEPT ![i] = FALSE] /\ opTerm' = [opTerm EXCEPT ![i] = @ + 1]
            /\ hph' = [hph EXCEPT ![i] = "idle"] /\ UNCHANGED lateDone
       ELSE /\ lateDone' = (lateDone \/ pc = "done") /\ UNCHANGED <<opPend, opTerm, hph>>
  /\ UNCHANGED <<runV, connV, wsV, h2V, loopV, curV, err, armedInFree, droppedInFree, delivered,
                 lost, cancelSusp, forced>>

ArmTimer ==
  /\ pc = "tick" /\ ~timer /\ timer' = TRUE
  /\ UNCHANGED <<runV, connV, wsV, h2V, h1V, ctxAlive, reclaimed, bufFreed, wakeOpen, curV, ghostV>>

------------------------------------------------------------------------------
\* kl_http_server_free. Called once the run returned and every stopper returned.

FreeBegin ==
  /\ pc = "returned" /\ \A k \in Stoppers : stp[k] \in {"idle", "done"}
  /\ pc' = "f_cancel"
  /\ UNCHANGED <<running, draining, stopReq, past, dlWrites, stp, connV, wsV, h2V, h1V, loopV, curV, ghostV>>

FCancel(i) ==
  /\ pc = "f_cancel" /\ cb = NoCb /\ opPend[i]
  /\ opPend' = [opPend EXCEPT ![i] = FALSE] /\ opTerm' = [opTerm EXCEPT ![i] = @ + 1]
  /\ cb' = [k |-> "cancel", c |-> i, s |-> 0] /\ err' = err \cup LoopErr
  /\ UNCHANGED <<runV, connV, wsV, h2V, hph, work, loopV, sc, sst, armedInFree, droppedInFree,
                 delivered, lost, lateDone, cancelSusp, forced>>

FCancelDone ==
  /\ pc = "f_cancel" /\ cb = NoCb /\ \A i \in Slots : ~opPend[i]
  /\ pc' = NextPc
  /\ UNCHANGED <<running, draining, stopReq, past, dlWrites, stp, connV, wsV, h2V, h1V, loopV, curV, ghostV>>

(* BugQuiesceLiveTick: the quiesce dispatches what it reaps: a due timer, or an HTTP/1.1
 * connection's body completion (whose handler may suspend it: no slot is closing yet). *)
FQuiesceLive ==
  /\ pc = "f_quiesce" /\ Model = "C" /\ BugQuiesceLiveTick /\ ~delivered
  /\ delivered' = TRUE
  /\ \/ /\ timer /\ timer' = FALSE /\ UNCHANGED h1V
     \/ \E j \in H1 :
          /\ ph[j] = "open" /\ hph[j] = "body" /\ ~closing[j] /\ ~opPend[j]
          /\ hph' = [hph EXCEPT ![j] = "susp"] /\ opPend' = [opPend EXCEPT ![j] = TRUE]
          /\ work' = [work EXCEPT ![j] = TRUE] /\ UNCHANGED <<opTerm, timer>>
  /\ UNCHANGED <<runV, connV, wsV, h2V, ctxAlive, reclaimed, bufFreed, wakeOpen, curV, err,
                 armedInFree, droppedInFree, lost, lateDone, cancelSusp, forced>>

FQuiesce ==
  /\ pc = "f_quiesce" /\ pc' = NextPc
  /\ UNCHANGED <<running, draining, stopReq, past, dlWrites, stp, connV, wsV, h2V, h1V, loopV, curV, ghostV>>

FMark ==
  /\ pc = "f_mark" /\ pc' = NextPc /\ sc' = 1 /\ sst' = "ws"
  /\ closing' = IF BugNoClosingMarkFirst THEN closing ELSE [i \in Slots |-> TRUE]
  /\ UNCHANGED <<running, draining, stopReq, past, dlWrites, stp, ph, outQ, inFin, wsV, h2V, h1V,
                 loopV, cb, ghostV>>

Skip(i) == BugSkipClosing /\ ph[i] = "closing"

(* kl_ws_server_cleanup on slot sc: on_close (1006) unless a close frame was received. *)
SessWs ==
  LET i == sc  fire == wsSess[i] /\ ~Skip(i) /\ (~wsRecv[i] \/ BugWsIgnoresCloseReceived) IN
  /\ pc = "f_sess" /\ cb = NoCb /\ sst = "ws" /\ sst' = "seal"
  /\ closing' = IF BugNoClosingMarkFirst THEN [closing EXCEPT ![i] = TRUE] ELSE closing
  /\ wsClosed' = IF fire THEN [wsClosed EXCEPT ![i] = @ + 1] ELSE wsClosed
  /\ cb' = IF fire THEN [k |-> "ws", c |-> i, s |-> 0] ELSE NoCb
  /\ err' = IF fire THEN err \cup LoopErr ELSE err
  /\ wsSess' = IF wsSess[i] /\ ~Skip(i) /\ ~BugSessionNotCleared THEN [wsSess EXCEPT ![i] = FALSE]
               ELSE wsSess
  /\ UNCHANGED <<runV, ph, outQ, inFin, wsRecv, h2V, h1V, loopV, sc, armedInFree, droppedInFree,
                 delivered, lost, lateDone, cancelSusp, forced>>

(* h2_streams_release_all, first loop: every streamed response is sealed before any producer hears. *)
SessSeal ==
  LET i == sc IN
  /\ pc = "f_sess" /\ cb = NoCb /\ sst = "seal" /\ sst' = "notify"
  /\ stSealed' = IF h2Sess[i] /\ ~Skip(i) /\ ~BugNoSealFirst
                   THEN [stSealed EXCEPT ![i] = [s \in Streams |-> @[s] \/ (stOpen[i][s] /\ stOwed[i][s])]]
                   ELSE stSealed
  /\ UNCHANGED <<runV, connV, wsV, h2Sess, stOpen, stOwed, stNote, h1V, loopV, sc, cb, ghostV>>

(* h2_stream_closed: the notification is owed (streaming) and cleared before the producer runs;
 * kl_http_response_stream_closed clears its fn before calling it. *)
SessNotify(s) ==
  LET i == sc IN
  /\ pc = "f_sess" /\ cb = NoCb /\ sst = "notify"
  /\ h2Sess[i] /\ ~Skip(i) /\ stOpen[i][s] /\ stOwed[i][s]
  /\ \A t \in Streams : t < s => ~(stOpen[i][t] /\ stOwed[i][t])     \* in slot order
  /\ stOwed' = [stOwed EXCEPT ![i][s] = FALSE] /\ stNote' = [stNote EXCEPT ![i][s] = @ + 1]
  /\ stSealed' = [stSealed EXCEPT ![i][s] = TRUE]
  /\ cb' = [k |-> "st", c |-> i, s |-> s] /\ err' = err \cup LoopErr
  /\ UNCHANGED <<runV, connV, wsV, h2Sess, stOpen, h1V, loopV, sc, sst, armedInFree, droppedInFree,
                 delivered, lost, lateDone, cancelSusp, forced>>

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
                 stNote, h1V, loopV, cb, ghostV>>

FWake ==
  /\ pc = "f_wake" /\ pc' = NextPc /\ wakeOpen' = FALSE
  /\ UNCHANGED <<running, draining, stopReq, past, dlWrites, stp, connV, wsV, h2V, h1V, ctxAlive,
                 reclaimed, bufFreed, timer, curV, ghostV>>

FCtx ==
  /\ pc = "f_ctx" /\ pc' = NextPc
  /\ ctxAlive' = FALSE /\ timer' = FALSE /\ reclaimed' = (Model = "C")
  /\ droppedInFree' = (droppedInFree \/ (timer /\ armedInFree))
  /\ UNCHANGED <<running, draining, stopReq, past, dlWrites, stp, connV, wsV, h2V, h1V, bufFreed,
                 wakeOpen, curV, err, armedInFree, delivered, lost, lateDone, cancelSusp, forced>>

(* kl_http_conn_pool_free: its own end_sessions call (a no-op once every session was ended and
 * cleared), then the slots' sockets and buffers. *)
FPool ==
  LET again(i) == wsSess[i] /\ ~Skip(i) /\ (~wsRecv[i] \/ BugWsIgnoresCloseReceived)
      againSt(i, s) == h2Sess[i] /\ ~Skip(i) /\ stOpen[i][s] /\ stOwed[i][s] IN
  /\ pc = "f_pool" /\ pc' = NextPc
  /\ wsClosed' = [i \in Slots |-> IF again(i) THEN wsClosed[i] + 1 ELSE wsClosed[i]]
  /\ stNote' = [i \in Slots |-> [s \in Streams |-> IF againSt(i, s) THEN stNote[i][s] + 1 ELSE stNote[i][s]]]
  /\ err' = IF (\E i \in Slots : again(i) \/ \E s \in Streams : againSt(i, s)) THEN err \cup LoopErr ELSE err
  /\ bufFreed' = TRUE
  /\ UNCHANGED <<running, draining, stopReq, past, dlWrites, stp, connV, wsSess, wsRecv, h2Sess,
                 stOpen, stOwed, stSealed, h1V, ctxAlive, reclaimed, wakeOpen, timer, curV,
                 armedInFree, droppedInFree, delivered, lost, lateDone, cancelSusp, forced>>

(* What a terminal callback does in its one step: nothing; arm a timer (or a watcher); try to
 * suspend an HTTP/1.1 connection still reading a streamed body; write to an HTTP/2 stream. *)
Acts(kind) ==
  {<<"none">>, <<"timer">>} \cup {<<"susp", j>> : j \in H1}
  \cup (IF kind = "cancel" THEN {} ELSE {<<"write", j, s>> : j \in H2, s \in Streams})

CbBody ==
  /\ cb # NoCb /\ cb' = NoCb
  /\ \E a \in Acts(cb.k) :
       CASE a[1] = "none" ->
              UNCHANGED <<h1V, timer, err, armedInFree, lost, cancelSusp>>
         [] a[1] = "timer" ->
              /\ timer' = TRUE /\ armedInFree' = TRUE /\ err' = err \cup LoopErr
              /\ UNCHANGED <<h1V, lost, cancelSusp>>
         [] a[1] = "susp" ->
              LET j == a[2]
                  ok == ph[j] = "open" /\ hph[j] = "body" /\ ~closing[j] /\ ~opPend[j] IN
              IF ok
                THEN /\ hph' = [hph EXCEPT ![j] = "susp"] /\ opPend' = [opPend EXCEPT ![j] = TRUE]
                     /\ work' = [work EXCEPT ![j] = TRUE] /\ err' = err \cup LoopErr
                     /\ cancelSusp' = (cancelSusp \/ cb.k = "cancel")
                     /\ UNCHANGED <<opTerm, timer, armedInFree, lost>>
                ELSE UNCHANGED <<h1V, timer, err, armedInFree, lost, cancelSusp>>   \* refused
         [] OTHER ->   \* "write": queued on an unsealed stream (never flushed: no tick runs), else refused
              LET j == a[2]  s == a[3]
                  queued == h2Sess[j] /\ stOpen[j][s] /\ ~stSealed[j][s] IN
              /\ lost' = (lost \/ (queued /\ j # cb.c))
              /\ err' = IF queued /\ j = cb.c THEN err \cup {"sibling_queued"} ELSE err
              /\ UNCHANGED <<h1V, timer, armedInFree, cancelSusp>>
  /\ UNCHANGED <<runV, connV, wsV, h2V, ctxAlive, reclaimed, bufFreed, wakeOpen, sc, sst,
                 droppedInFree, delivered, lateDone, forced>>

Next ==
  \/ RunStore \/ RunRecheck \/ LoopTop \/ EndTick \/ Tick
  \/ \E k \in Stoppers : StopCall(k) \/ StopStep(k)
  \/ \E i \in Slots : ConnEnd(i) \/ WsCloseFrame(i) \/ OpsRetire(i) \/ Flush(i) \/ ClientFin(i)
                      \/ Suspend(i) \/ DoneFn(i) \/ FCancel(i)
  \/ \E i \in Slots, s \in Streams : StreamReset(i, s)
  \/ ArmTimer
  \/ FreeBegin \/ FCancelDone \/ FQuiesceLive \/ FQuiesce \/ FMark
  \/ SessWs \/ SessSeal \/ (\E s \in Streams : SessNotify(s)) \/ SessDestroy
  \/ FWake \/ FCtx \/ FPool \/ CbBody

Spec == Init /\ [][Next]_vars

(* The run and the stoppers make progress; time passes; clients and the free do not have to. *)
Fair == /\ WF_vars(RunStore) /\ WF_vars(RunRecheck) /\ WF_vars(LoopTop) /\ WF_vars(EndTick)
        /\ SF_vars(Tick)
        /\ \A k \in Stoppers : WF_vars(StopStep(k))
FairSpec == Spec /\ Fair

------------------------------------------------------------------------------
TypeOK ==
  /\ pc \in PreFree \cup FreePcs \cup {"done"}
  /\ stopReq \in {"NONE", "CLAIMED", "ESTABLISHED"}
  /\ \A i \in Slots : ph[i] \in {"open", "closing", "ended"}

(* Each terminal at most once: async on_cancel / on_resume, WebSocket on_close, stream close. *)
TerminalAtMostOnce ==
  \A i \in Slots : wsClosed[i] <= 1 /\ opTerm[i] <= 1 /\ \A s \in Streams : stNote[i][s] <= 1
(* Once the free is done, every terminal fired: each WebSocket's on_close, each streamed response's
 * close notification, each suspension's on_resume or on_cancel. *)
TerminalsComplete ==
  pc = "done" =>
    /\ \A i \in WS : wsClosed[i] >= 1
    /\ \A i \in H2, s \in Streams : stNote[i][s] >= 1
    /\ \A i \in H1 : hph[i] = "susp" => opTerm[i] >= 1
(* Every terminal callback, and anything it arms, runs while the event context is alive. *)
CallbacksWhileLoopAlive == "loop_after_free" \notin err
(* Once the free began, nothing is dispatched: no timer, watcher or connection completion. *)
NothingDeliveredInFree == ~delivered
(* No suspension starts after kl_async_cancel_all ran: none would ever get its on_cancel. *)
NoSuspensionOutlivesCancel == AfterCancel(pc) => \A i \in Slots : ~opPend[i]
(* No slot buffer is freed under an operation a completion loop still has posted. *)
NoBufferUnderPostedOp == bufFreed => \A i \in Slots : ~Posted(i)
(* A producer notified of its stream's close finds every sibling stream already sealed. *)
SiblingWriteRefused == "sibling_queued" \notin err
(* The drain's deadline has one writer. *)
DeadlineOneWriter == dlWrites <= 1
(* The run does not start another tick once the drain deadline passed: it returns. *)
RunStopsAtDeadline == (pc = "top" /\ draining /\ past) => ~running

RunOver == pc \notin RunPcs
(* A stop ends the run (by the deadline when draining; connections need not have ended). *)
StopEndsRun == (\E k \in Stoppers : stp[k] # "idle") ~> RunOver

(* Reachability witnesses: each is EXPECTED to be violated (the state exists). *)
W_OpenAtReturn      == ~(pc = "returned" /\ draining /\ past /\ \E i \in Slots : ph[i] = "open")
W_TimerDroppedInFree == ~droppedInFree
W_LateDoneFn        == ~lateDone
W_SuspendInOnCancel == ~cancelSusp
W_H2WriteLostInFree == ~lost
W_ClosingAtFree     == ~(pc = "f_sess" /\ \E i \in WS : ph[i] = "closing" /\ wsSess[i] /\ wsRecv[i])
W_SecondStopForces  == ~forced
=============================================================================
