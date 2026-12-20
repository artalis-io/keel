--------------------------- MODULE ServerTeardown ---------------------------
\* The server's end of life: kl_http_server_stop (plain, or a graceful drain with its deadline), the
\* run loop returning, and kl_http_server_free tearing down what is left: the async cancel, the
\* completion accept quiesce, the session-end pass with its terminal callbacks (WebSocket on_close,
\* each HTTP/2 stream's close notification) while the event context is alive, the stop wakeup, the
\* event context free (which reclaims a completion loop's posted operations) and the pool free.
\* With Commit # "off" it also models each HTTP/2 stream's response commit (kl_http_response_committed)
\* over its response lifetimes: a stream slot's response is initialized when a stream takes the slot
\* and freed when it is destroyed, and the slot may host a later stream.
\* With Alog # "off" it also models the access log of each HTTP/1.1 slot's committed response
\* (KlHttpAccessLogFn): one entry, written when the driver finishes the response, at the release's
\* first call, or in the free's session-end pass while the event context and the slot's buffers
\* are alive.
\*
\* Models:
\*   src/protocols/http/http_server_core.c: kl_http_server_free accept_alive freeing kl_internal_async_cancel_all kl_internal_http_conn_pool_end_sessions stop_wake_rd kl_event_ctx_free kl_internal_http_conn_pool_free kl_internal_http_server_drain_progress kl_internal_http_server_drain_wait server_drain_stop_listening kl_internal_http_server_run_completion_loop kl_internal_http_server_conn_release comp_ops
\*   src/protocols/http/completion_http_server.c: kl_internal_http_comp_quiesce_accepts kl_internal_comp_drain KL_COMP_ACCEPT comp_on_read comp_on_write comp_ops comp_closing kl_internal_http_comp_resume
\*   src/protocols/http/http_server.c: server_run kl_http_server_stop kl_internal_http_server_stop_claim kl_internal_http_server_stop_publish stop_requested KL_HTTP_STOP_NONE KL_HTTP_STOP_CLAIMED KL_HTTP_STOP_ESTABLISHED drain_deadline_ms kl_timer_fire kl_internal_async_sweep_deadlines
\*   src/protocols/http/http_connection.c: kl_internal_http_conn_pool_end_sessions kl_internal_http_conn_pool_free kl_internal_http_conn_release comp_closing kl_internal_http_conn_log_ended conn_log_access conn_send_complete access_logged
\*   src/protocols/http/async.c: kl_async_suspend kl_http_conn_in_driving_frame freeing comp_closing kl_internal_async_cancel_all async_cancel_conn async_cancel_close async_lookup on_cancel kl_async_complete kl_async_cancel
\*   src/protocols/websocket/http_server_ws.c: kl_internal_ws_server_cleanup ws_handle_close close_received close_sent on_close
\*   src/protocols/http2/http2_server.c: kl_http2_server_cleanup h2_streams_release_all h2_stream_closed h2_cb_on_stream_reset h2_sink_write h2_schedule_flush streaming stream_ended h2_stream_create h2_stream_destroy kl_http_response_init kl_http_response_free h2_submit_response head_committed response_submitted h2_sink_begin h2_answer_and_release h2_request_timeout h2_sink_fail h2_sink_abort h2_stream_fail eof_sent
\*   src/protocols/http/http_response.c: kl_internal_http_response_stream_closed stream_close_fn kl_http_response_committed headers_sent head_committed kl_http_response_begin_stream kl_internal_http_response_stream_can_begin kl_http_response_status kl_http_response_header kl_http_response_file kl_http_response_error kl_http_response_stream_fail kl_internal_http_response_stream_error stream_error kl_http_response_init kl_http_response_free
\*   include/keel/http_response.h: kl_http_response_committed head_committed
\*   src/protocols/http/http_conn_internal.h: kl_http_conn_in_driving_frame dispatch_depth
\*   src/event_ctx.c: kl_event_ctx_free dispatch_depth kl_event_close
\* End of models.
\*
\* Action map.
\*   Run: RunStore = server_run's `running = 1` (and `draining = 0`) store; RunRecheck = its re-read
\*   of stop_requested; LoopTop = the `while (running)` test; EndTick = the sweeps at the end of a
\*   tick, last kl_internal_http_server_drain_progress (stops when nothing is active, a slot with ops still
\*   posted counting as active, or the deadline passed); Tick = time passing the drain deadline
\*   (drain_deadline_ms).
\*   Stop: StopCall = kl_http_server_stop's decision; StopStep = its second store
\*   (kl_internal_http_server_stop_publish: deadline, draining, ESTABLISHED; or `running = 0`). The code's
\*   decision is a compare-and-swap (kl_internal_http_server_stop_claim) and, when it fails, a separate load
\*   of stop_requested; StopCall takes both as one step at the load. That is sound because
\*   stop_requested only moves forward (NONE, CLAIMED, ESTABLISHED) and a failed compare-and-swap
\*   writes nothing, so the outcome is a function of the one load (ESTABLISHED: force; CLAIMED: only
\*   wake), and every value that load can return is a value the merged step can read.
\*   Connections during the run: ConnEnd (any end of a connection: kl_internal_http_server_conn_release; on a
\*   completion loop the release is always deferred, comp_closing set, until OpsRetire: the last
\*   completion in comp_on_read / comp_on_write sees comp_ops reach 0), WsCloseFrame
\*   (ws_handle_close), StreamReset (h2_cb_on_stream_reset), Suspend (kl_async_suspend from the
\*   handler), DoneFn (a worker's done_fn calling kl_async_complete: during the run, from
\*   kl_thread_pool_free after the run returned, or late after the free), Flush and ClientFin (the
\*   independent output-queued and input-closed dimensions, on a completion loop's HTTP/1.1 slot),
\*   AcceptRetire (the drain's listener close, its cancelled accepts reaped by the ordinary loop),
\*   ArmTimer (a timer or watcher still armed when the run returns; kl_timer_fire during the run is
\*   not modeled: no property reads it).
\*   Free: FreeBegin (accept_alive = 0); FCancel / FCancelDone (kl_internal_async_cancel_all: one on_cancel per
\*   step, until the list is empty); FQuiesceAccept / FQuiesceReap / FQuiesce
\*   (kl_internal_http_comp_quiesce_accepts, completion only, while accepts are posted: kl_internal_comp_drain reaps
\*   raw completions, KL_COMP_ACCEPT goes to the listener, every other kind is dropped
\*   undispatched); FMark (kl_internal_http_conn_pool_end_sessions marks every slot comp_closing);
\*   SessWs / SessSeal / SessNotify / SessDestroy (per slot: kl_internal_ws_server_cleanup, then
\*   kl_http2_server_cleanup's h2_streams_release_all: seal, notify, destroy); FWake (stop wakeup
\*   closed); FCtx (kl_event_ctx_free: timers and watchers dropped undelivered, a completion loop's
\*   posted operations reclaimed undispatched); FPool (kl_internal_http_conn_pool_free: its own end_sessions
\*   call, then the slots' buffers freed). CbBody = what a terminal callback does in its one step.
\*   Response commit (Commit # "off", HTTP/2 streams): H2Open = h2_stream_create taking a free stream
\*   slot and kl_http_response_init (a fresh response lifetime); H2Begin = kl_http_response_begin_stream
\*   through the stream sink (h2_sink_begin: success sets headers_sent, a commit; a refusal commits
\*   nothing); H2Answer = h2_answer_and_release (h2_submit_response sets head_committed and hands the
\*   head to the session, a 500 in its place included, then h2_stream_destroy); H2Timeout =
\*   h2_request_timeout (the 408 built with kl_http_response_error and submitted, or the stream reset;
\*   the reader's on_error, which may call a setter; h2_stream_destroy); H2Fail = a failure the stream's
\*   transport acts on (kl_http_response_stream_fail / _error, an abort, a refused sink write:
\*   h2_stream_fail, stream_error), the stream open until the session reports its close; AppSet = an
\*   application setter on a live stream's response from any caller. The close of a stream
\*   (StreamReset, CleanupH2, SessNotify, SessDestroy) decides the lifetime's outcome: delivered
\*   (h2_stream_closed's completed: eof_sent and no error) or failed.
\*   Access log (Alog # "off", HTTP/1.1 slots): H1Sent = conn_send_complete's entry (the driver
\*   finished the committed response: COMPLETED); ConnEnd writes the entry of a committed response
\*   not yet logged at the release's first call (kl_internal_http_server_conn_release -> kl_internal_http_conn_log_ended:
\*   FAILED), OpsRetire is the release's last call on a completion loop (finds it written); SessLog =
\*   kl_internal_http_conn_pool_end_sessions' kl_internal_http_conn_log_ended for the slot, before its WebSocket and
\*   HTTP/2 cleanup (FAILED), a terminal callback like the others (CbBody).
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
  BugCancelSinglePass,       \* kl_internal_async_cancel_all walks the list once, as it was at the start
  BugWakeFirst,              \* the stop wakeup is closed before the terminal callbacks run
  BugActiveOpenOnly,         \* the drain counts only open slots, not ones with ops still posted
  BugFreeingAfterCancel,     \* kl_http_server_free sets `freeing` only after its cancel pass
  Alog,          \* the HTTP/1.1 access log: "off" (not modelled: every log field constant, no log step),
                 \* "main" (the shipped code), and one regression per property: "double" (the
                 \* release's last call ignores access_logged and logs again), "skipfree" (the
                 \* session-end pass writes no entry: a response in flight at the free is never
                 \* logged), "late" (the entry is written by kl_internal_http_conn_pool_free's own end_sessions
                 \* call, after kl_event_ctx_free), "afterpool" (written once the pool free has
                 \* released the slots' buffers, which the request points into)
  Commit         \* the HTTP/2 stream response commit: "off" (not modelled: every commit field constant,
                 \* no commit step), "main" (the shipped code), and one regression per property:
                 \* "nogate" (the configuration setters ignore the commit), "release" (a refused file
                 \* setter closes the response's descriptor), "transfer" (a refused file setter takes the
                 \* offered one), "failunmark" (a stream's failure clears the commit), "nomark"
                 \* (h2_submit_response hands the head to the session without head_committed),
                 \* "okafterfail" (the close reports a failed stream completed: the failure test
                 \* dropped, eof_sent && error_code == 0 alone)

ASSUME Commit \in {"off", "main", "nogate", "release", "transfer", "failunmark", "nomark", "okafterfail"}
ASSUME Alog \in {"off", "main", "double", "skipfree", "late", "afterpool"}

(* The kind of each slot, in pool order (the order kl_internal_http_conn_pool_end_sessions walks). *)
Kinds == CASE Layout = "ws_h1_h2" -> <<"ws", "h1", "h2">>
           [] Layout = "h1"       -> <<"h1">>
           [] Layout = "h1_h1"    -> <<"h1", "h1">>
           [] Layout = "h2"       -> <<"h2">>
Slots == 1..Len(Kinds)
WS == {i \in Slots : Kinds[i] = "ws"}
H1 == {i \in Slots : Kinds[i] = "h1"}
H2 == {i \in Slots : Kinds[i] = "h2"}
N  == Len(Kinds)
NoCb == [k |-> "none", c |-> 0, s |-> 0]
Lives == 2      \* response lifetimes per stream slot: the first stream and one that reuses the slot

(* A stream slot's response, per lifetime (all constant when Commit = "off"). lt: the lifetime;
 * com: kl_http_response_committed; wasc: it answered 1 in this lifetime; cv: the configuration
 * (status, headers, body; a bounded version); fo: a file body's descriptor is the response's; rel:
 * descriptors it closed; tk: descriptors it took from the caller; cs, os: cv and <<fo, rel, tk>> when
 * it committed; rf: a setter was refused; pc: the slot's previous lifetime ended committed; sub: the
 * head was handed to the session (response_submitted); str: a stream was begun (its close is owed to
 * its producer); bf: a begin was refused; out: the outcome, "none", "ok" (delivered: the close
 * reported completed) or "fail" (a terminal failure). The first lifetime of each stream is a streamed
 * response already begun, as the teardown configs start (stOpen, stOwed). *)
RInit(str) == [lt |-> 1, com |-> str, wasc |-> str, cv |-> 0, cs |-> 0, fo |-> 0, rel |-> 0, tk |-> 0,
               os |-> <<0, 0, 0>>, rf |-> FALSE, pc |-> FALSE, sub |-> str, str |-> str, bf |-> FALSE,
               out |-> "none"]
Cap(n) == IF n < 2 THEN n + 1 ELSE n
(* The commit: kl_http_response_committed answers 1 from here on; the configuration and its
 * ownership are recorded as they were. *)
Mark(x) == IF x.com THEN x ELSE [x EXCEPT !.com = TRUE, !.wasc = TRUE, !.cs = x.cv, !.os = <<x.fo, x.rel, x.tk>>]
(* A setter on a mutable response: "cfg" (kl_http_response_status, _header, a body setter, _error,
 * enable_drain) changes the configuration; "file" (kl_http_response_file) takes the caller's
 * descriptor and closes the one it replaces. *)
Accept(x, k) == IF k = "cfg" THEN [x EXCEPT !.cv = Cap(@)]
                ELSE [x EXCEPT !.rel = IF x.fo = 1 THEN Cap(@) ELSE @, !.fo = 1, !.tk = Cap(@)]
(* The same setter on a committed response: refused, nothing changes (main). *)
Refuse(x, k) == CASE Commit = "nogate" /\ k = "cfg" -> Accept(x, k)
                  [] Commit = "release" /\ k = "file" /\ x.fo = 1 -> [x EXCEPT !.rel = Cap(@), !.rf = TRUE]
                  [] Commit = "transfer" /\ k = "file" -> [x EXCEPT !.tk = Cap(@), !.rf = TRUE]
                  [] OTHER -> [x EXCEPT !.rf = TRUE]
Set(x, k) == IF k = "none" THEN x ELSE IF x.com THEN Refuse(x, k) ELSE Accept(x, k)
(* The head goes to the session: a sink begin (headers_sent) or h2_submit_response (head_committed,
 * which "nomark" leaves out). *)
Hand(x, site) == [(IF site = "submit" /\ Commit = "nomark" THEN x ELSE Mark(x)) EXCEPT !.sub = TRUE]
HandTag(y) == IF y.sub /\ ~y.com THEN {"handedUncommitted"} ELSE {}
(* A terminal failure. It keeps the commit ("failunmark" clears it). *)
Fail(x) == [x EXCEPT !.out = IF @ = "none" THEN "fail" ELSE @,
                     !.com = @ /\ Commit # "failunmark"]
(* The stream's close: delivered (ok: completed) or failed. h2_cb_on_stream_reset passes completed
 * = eof_sent && error_code == 0 && !res.stream_error && !reset_due to h2_stream_closed. CanOk is
 * that test: x.str /\ x.sub is a begun stream whose head went out; x.out = "none" is
 * !res.stream_error && !reset_due (every failure step, H2Fail, a refused submit in H2Answer or
 * H2Timeout, sets out to "fail" where the code sets reset_due or stream_error); the choice of ok in
 * StreamReset is eof_sent && error_code == 0, which the model leaves free. So a failed stream is
 * never reported completed (FailureFinal), whatever the close's error code. "okafterfail" drops the
 * failure test (eof_sent && error_code == 0 alone). Not modelled: the split between a reset still
 * owed (reset_due) and one submitted (res.stream_error), and eof_sent itself. *)
CanOk(x) == x.str /\ x.sub /\ (x.out = "none" \/ Commit = "okafterfail")
CloseOut(x, ok) == IF ok THEN [x EXCEPT !.out = "ok"] ELSE Fail(x)
OkTag(x, ok) == IF ok /\ x.out = "fail" THEN {"okAfterFail"} ELSE {}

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
  rsp,                                                   \* each stream slot's response (commit)
  hph, opPend, opTerm, work,                             \* HTTP/1.1 and its async op
  hres, alog, aflag,                                     \* HTTP/1.1 response, its access log
  ctxAlive, reclaimed, bufFreed, wakeOpen, timer, acc,   \* loop, pool, posted accepts
  sc, sst, cb, snap,                                     \* session-end cursor, callback, cancel snapshot
  ev                                                     \* ghost: events observed (errors and witnesses)

runV  == <<pc, running, draining, stopReq, past, dlWrites, stp>>
connV == <<ph, outQ, inFin, closing>>
wsV   == <<wsSess, wsRecv, wsClosed>>
h2V   == <<h2Sess, stOpen, stOwed, stSealed, stNote, rsp>>
h1Op  == <<hph, opPend, opTerm, work>>
alV   == <<hres, alog, aflag>>
h1V   == <<hph, opPend, opTerm, work, hres, alog, aflag>>   \* HTTP/1.1, its async op and access log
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
  /\ rsp = [i \in Slots |-> [s \in Streams |-> RInit(i \in H2)]]
  /\ hph = [i \in Slots |-> IF i \in H1 THEN "body" ELSE "none"]
  /\ opPend = [i \in Slots |-> FALSE] /\ opTerm = [i \in Slots |-> 0] /\ work = [i \in Slots |-> FALSE]
  \* hres: an HTTP/1.1 slot's response is "none" (not committed: no entry is owed), "com" (committed,
  \* in flight: its stream begun by the streaming handler reading the body) or "sent" (the driver
  \* finished it). alog: entries written for it; aflag: access_logged.
  /\ hres \in [Slots -> {"none"}] \cup (IF Alog = "off" THEN {}
                                         ELSE {f \in [Slots -> {"none", "com"}] : \A i \in Slots \ H1 : f[i] = "none"})
  /\ alog = [i \in Slots |-> 0] /\ aflag = [i \in Slots |-> FALSE]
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

(* The release cleanup of slot i during the run (kl_internal_http_conn_release's hooks). *)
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
  \* h2_streams_release_all: every live stream is closed with completed 0 and destroyed
  /\ rsp' = IF Commit = "off" THEN rsp
            ELSE [rsp EXCEPT ![i] = [s \in Streams |-> IF h2Sess[i] /\ stOpen[i][s] THEN Fail(@[s]) ELSE @[s]]]

(* conn_log_access for HTTP/1.1 slot i: one entry for a committed response (hres # "none") not yet
 * logged (access_logged); `force` ignores the flag ("double"). Sets alog' and aflag'. *)
Logs(i, force) == Alog # "off" /\ i \in H1 /\ hres[i] # "none" /\ (~aflag[i] \/ force)
LogNow(i, force) ==
  /\ alog' = IF Logs(i, force) THEN [alog EXCEPT ![i] = @ + 1] ELSE alog
  /\ aflag' = IF Logs(i, force) THEN [aflag EXCEPT ![i] = TRUE] ELSE aflag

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

(* Time passes the drain deadline, during the loop's wait (kl_internal_http_server_drain_wait bounds it). *)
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
            /\ UNCHANGED <<wsSess, wsClosed, h2Sess, stOpen, stOwed, stNote, rsp>>
  \* kl_internal_http_server_conn_release's first call: the access log entry of a committed response
  /\ LogNow(i, FALSE) /\ UNCHANGED hres
  /\ UNCHANGED <<runV, outQ, inFin, wsRecv, stSealed, h1Op, loopV, curV, ev>>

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
  \* the release's last call: access_logged is set ("double" ignores it)
  /\ LogNow(i, Alog = "double") /\ UNCHANGED hres
  /\ UNCHANGED <<runV, outQ, inFin, closing, wsRecv, stSealed, h1Op, loopV, curV, ev>>

(* The session reports the stream closed (h2_cb_on_stream_reset): the producer of a streamed response
 * hears it, completed or not, and the stream is destroyed. With the commit modelled, that is the
 * lifetime's outcome: delivered only for a begun stream whose head went out and that did not fail
 * (CanOk), otherwise failed (a stream reset before it was answered is an uncommitted failure). *)
StreamReset(i, s) ==
  /\ pc = "tick" /\ ph[i] = "open" /\ h2Sess[i] /\ stOpen[i][s]
  /\ stNote' = [stNote EXCEPT ![i][s] = IF stOwed[i][s] THEN @ + 1 ELSE @]
  /\ stOwed' = [stOwed EXCEPT ![i][s] = FALSE] /\ stOpen' = [stOpen EXCEPT ![i][s] = FALSE]
  /\ \E ok \in (IF Commit # "off" /\ stOwed[i][s] /\ CanOk(rsp[i][s]) THEN BOOLEAN ELSE {FALSE}) :
       /\ rsp' = IF Commit = "off" THEN rsp ELSE [rsp EXCEPT ![i][s] = CloseOut(@, ok)]
       /\ ev' = ev \cup OkTag(rsp[i][s], ok)
  /\ UNCHANGED <<runV, connV, wsV, h2Sess, stSealed, h1V, loopV, curV>>

Flush(i) ==
  /\ Model = "C" /\ i \in H1 /\ pc = "tick" /\ ph[i] = "open" /\ outQ[i] /\ outQ' = [outQ EXCEPT ![i] = FALSE]
  /\ UNCHANGED <<runV, ph, inFin, closing, wsV, h2V, h1V, loopV, curV, ev>>

ClientFin(i) ==
  /\ Model = "C" /\ i \in H1 /\ pc = "tick" /\ ph[i] = "open" /\ ~inFin[i] /\ inFin' = [inFin EXCEPT ![i] = TRUE]
  /\ UNCHANGED <<runV, ph, outQ, closing, wsV, h2V, h1V, loopV, curV, ev>>

(* conn_send_complete: the driver finished slot i's committed response (its stream ended and out):
 * the entry (COMPLETED); the connection goes on. *)
H1Sent(i) ==
  /\ Alog # "off" /\ i \in H1 /\ pc = "tick" /\ ph[i] = "open" /\ hres[i] = "com" /\ hph[i] # "susp"
  /\ LogNow(i, FALSE) /\ hres' = [hres EXCEPT ![i] = "sent"]
  /\ UNCHANGED <<runV, connV, wsV, h2V, h1Op, loopV, curV, ev>>

Suspend(i) ==
  /\ pc = "tick" /\ ph[i] = "open" /\ hph[i] = "body" /\ ~closing[i] /\ ~opPend[i]
  /\ hph' = [hph EXCEPT ![i] = "susp"] /\ opPend' = [opPend EXCEPT ![i] = TRUE]
  /\ work' = [work EXCEPT ![i] = TRUE]
  /\ UNCHANGED <<runV, connV, wsV, h2V, opTerm, alV, loopV, curV, ev>>

(* A worker's done_fn calls kl_async_complete with its token: accepted for the pending suspension
 * during the run, and after it returned (kl_thread_pool_free runs the done queue before
 * kl_http_server_free, the recommended order); after the free, async_lookup finds no pool. *)
DoneFn(i) ==
  /\ work[i] /\ pc \in {"tick", "returned", "done"} /\ work' = [work EXCEPT ![i] = FALSE]
  /\ IF opPend[i] /\ pc \in {"tick", "returned"}
       THEN /\ opPend' = [opPend EXCEPT ![i] = FALSE] /\ opTerm' = [opTerm EXCEPT ![i] = @ + 1]
            /\ hph' = [hph EXCEPT ![i] = "idle"]
            \* kl_internal_http_comp_resume: a completion loop posts the resumed connection's I/O
            /\ outQ' = IF Model = "C" THEN [outQ EXCEPT ![i] = TRUE] ELSE outQ
            /\ ev' = ev \cup (IF pc = "returned" THEN {"resumeAfterReturn"} ELSE {})
       ELSE /\ ev' = ev \cup (IF pc = "done" THEN {"lateDone"} ELSE {})
            /\ UNCHANGED <<opPend, opTerm, hph, outQ>>
  /\ UNCHANGED <<runV, ph, inFin, closing, wsV, h2V, alV, loopV, curV>>

(* The drain closes the listener; its cancelled accepts are reaped by the ordinary loop. *)
AcceptRetire ==
  /\ pc = "tick" /\ draining /\ acc /\ acc' = FALSE
  /\ UNCHANGED <<runV, connV, wsV, h2V, h1V, ctxAlive, reclaimed, bufFreed, wakeOpen, timer, curV, ev>>

ArmTimer ==
  /\ pc = "tick" /\ ~timer /\ timer' = TRUE
  /\ UNCHANGED <<runV, connV, wsV, h2V, h1V, ctxAlive, reclaimed, bufFreed, wakeOpen, acc, curV, ev>>

------------------------------------------------------------------------------
\* The HTTP/2 stream response commit (Commit # "off"). A stream's events run inside its connection's
\* event during the run; none is fair.

(* The session's events for stream s of connection i, while the connection is open. *)
H2Live(i, s) == Commit # "off" /\ pc = "tick" /\ ph[i] = "open" /\ h2Sess[i]
(* The request in progress: the stream is live, not streaming, and nothing was handed to the session. *)
Handling(i, s) == stOpen[i][s] /\ ~stOwed[i][s] /\ ~rsp[i][s].sub

(* h2_stream_create takes the free slot of a destroyed stream (memset) and kl_http_response_init
 * initializes its response: a fresh lifetime. pc records how the previous one ended. *)
H2Open(i, s) ==
  /\ H2Live(i, s) /\ ~stOpen[i][s] /\ rsp[i][s].lt < Lives
  /\ stOpen' = [stOpen EXCEPT ![i][s] = TRUE] /\ stOwed' = [stOwed EXCEPT ![i][s] = FALSE]
  /\ stSealed' = [stSealed EXCEPT ![i][s] = FALSE] /\ stNote' = [stNote EXCEPT ![i][s] = 0]
  /\ rsp' = [rsp EXCEPT ![i][s] = [RInit(FALSE) EXCEPT !.lt = rsp[i][s].lt + 1, !.pc = rsp[i][s].com]]
  /\ UNCHANGED <<runV, connV, wsV, h2Sess, h1V, loopV, curV, ev>>

(* kl_http_response_begin_stream through the stream sink: the status is set (a configuration change),
 * then h2_sink_begin submits the HEADERS. Success: headers_sent, the commit, and the stream streams
 * (its close is owed). Refused (a failed session, a refused submit): nothing is committed, the
 * response stays mutable (body_mode is STREAM, so a later begin is refused: bf), and the stream is
 * answered later by h2_submit_response: with a 500 in place of the stream, unless a setter set a
 * fallback body after the refusal, which is then the answer. *)
H2Begin(i, s) ==
  /\ H2Live(i, s) /\ Handling(i, s) /\ ~rsp[i][s].bf /\ ~rsp[i][s].com
  /\ LET x == Accept(rsp[i][s], "cfg")  y == [Hand(x, "begin") EXCEPT !.str = TRUE] IN
     \/ /\ rsp' = [rsp EXCEPT ![i][s] = y]
        /\ stOwed' = [stOwed EXCEPT ![i][s] = TRUE]
        /\ ev' = ev \cup HandTag(y)
     \/ /\ rsp' = [rsp EXCEPT ![i][s] = [x EXCEPT !.bf = TRUE]]
        /\ UNCHANGED <<stOwed, ev>>
  /\ UNCHANGED <<runV, connV, wsV, h2Sess, stOpen, stSealed, stNote, h1V, loopV, curV>>

(* h2_answer_and_release on a stream that does not stream: h2_submit_response marks the response
 * committed (head_committed) and hands the head to the session (the response, or a 500 in its place),
 * then h2_stream_destroy frees it. A refused submit fails the stream (and its session). *)
H2Answer(i, s) ==
  /\ H2Live(i, s) /\ Handling(i, s)
  /\ \E ok \in BOOLEAN :
       LET y == Hand(rsp[i][s], "submit") IN
       /\ rsp' = [rsp EXCEPT ![i][s] = IF ok THEN y ELSE Fail(y)]
       /\ ev' = ev \cup HandTag(y)
  /\ stOpen' = [stOpen EXCEPT ![i][s] = FALSE]
  /\ UNCHANGED <<runV, connV, wsV, h2Sess, stOwed, stSealed, stNote, h1V, loopV, curV>>

(* h2_request_timeout, one step (no session event runs inside it): the 408 is built
 * (kl_http_response_error, a configuration change) and submitted (h2_submit_response: committed; a
 * refused submit resets the stream), or it cannot be built and the stream is reset uncommitted; then
 * the reader's on_error may call a setter (k), refused once committed; then h2_stream_destroy. *)
H2Timeout(i, s) ==
  /\ H2Live(i, s) /\ Handling(i, s)
  /\ \E built \in BOOLEAN, ok \in BOOLEAN, k \in {"none", "cfg", "file"} :
       LET x == rsp[i][s]
           y == IF built THEN Hand(Accept(x, "cfg"), "submit") ELSE x
           z == IF built /\ ok THEN y ELSE Fail(y) IN
       /\ rsp' = [rsp EXCEPT ![i][s] = Set(z, k)]
       /\ ev' = ev \cup HandTag(y)
  /\ stOpen' = [stOpen EXCEPT ![i][s] = FALSE]
  /\ UNCHANGED <<runV, connV, wsV, h2Sess, stOwed, stSealed, stNote, h1V, loopV, curV>>

(* A failure the stream's transport acts on (kl_http_response_stream_fail, _error, an abort, a refused
 * sink write: h2_stream_fail, stream_error; a request body refused after the response began:
 * h2_refuse_begun), or one the response layer only records (kl_internal_http_response_stream_error on an
 * ended stream: stream_error, no reset): the stream is reset by the next flush, if a reset is owed,
 * and stays open until the session reports its close (StreamReset). The close reports a failed stream not completed whatever its error code
 * (FailureFinal): h2_cb_on_stream_reset passes eof_sent && error_code == 0 && !res.stream_error &&
 * !reset_due, and every failure leaves reset_due or stream_error set, h2_refuse_begun after a
 * delivered end (eof_sent) included. The response layer's failures also come before eof_sent: the
 * fail and the writes are refused once the stream ended (stream_ended), the abort after eof_sent
 * (h2_sink_abort). *)
H2Fail(i, s) ==
  /\ H2Live(i, s) /\ stOpen[i][s] /\ stOwed[i][s] /\ rsp[i][s].out = "none"
  /\ rsp' = [rsp EXCEPT ![i][s] = Fail(@)]
  /\ UNCHANGED <<runV, connV, wsV, h2Sess, stOpen, stOwed, stSealed, stNote, h1V, loopV, curV, ev>>

(* An application setter on a live stream's response, from wherever a pointer to it is held (the
 * handler, a body reader, a producer, a terminal callback of the free): any time the stream slot holds
 * it, an over-approximation the refusal has to hold against. k: "cfg" or "file". *)
AppSet(i, s, k) ==
  /\ Commit # "off" /\ stOpen[i][s]
  /\ rsp' = [rsp EXCEPT ![i][s] = Set(@, k)]
  /\ UNCHANGED <<runV, connV, wsV, h2Sess, stOpen, stOwed, stSealed, stNote, h1V, loopV, curV, ev>>

------------------------------------------------------------------------------
\* kl_http_server_free. Called once the run returned and every stopper returned.

FreeBegin ==
  /\ pc = "returned" /\ \A k \in Stoppers : stp[k] \in {"idle", "done"}
  /\ pc' = Order[1]
  /\ snap' = IF BugCancelSinglePass THEN {i \in Slots : opPend[i]} ELSE {}
  /\ UNCHANGED <<running, draining, stopReq, past, dlWrites, stp, connV, wsV, h2V, h1V, loopV,
                 sc, sst, cb, ev>>

(* kl_internal_async_cancel_all: while the list is not empty, cancel its head (async_cancel_conn). *)
FCancel(i) ==
  /\ pc = "f_cancel" /\ cb = NoCb /\ opPend[i]
  /\ BugCancelSinglePass => i \in snap
  /\ snap' = snap \ {i}
  /\ opPend' = [opPend EXCEPT ![i] = FALSE] /\ opTerm' = [opTerm EXCEPT ![i] = @ + 1]
  /\ cb' = [k |-> "cancel", c |-> i, s |-> 0] /\ ev' = ev \cup LoopErr
  /\ UNCHANGED <<runV, connV, wsV, h2V, hph, work, alV, loopV, sc, sst>>

FCancelDone ==
  /\ pc = "f_cancel" /\ cb = NoCb
  /\ IF BugCancelSinglePass THEN \A i \in snap : ~opPend[i] ELSE \A i \in Slots : ~opPend[i]
  /\ pc' = NextPc /\ snap' = {}
  /\ UNCHANGED <<running, draining, stopReq, past, dlWrites, stp, connV, wsV, h2V, h1V, loopV,
                 sc, sst, cb, ev>>

(* kl_internal_http_comp_quiesce_accepts, while an accept is still posted: an accept completion goes to the
 * listener (which retires it). *)
FQuiesceAccept ==
  /\ pc = "f_quiesce" /\ cb = NoCb /\ acc /\ acc' = FALSE /\ ev' = ev \cup LoopErr
  /\ UNCHANGED <<runV, connV, wsV, h2V, h1V, ctxAlive, reclaimed, bufFreed, wakeOpen, timer, curV>>

(* ... any other completion kl_internal_comp_drain reaps (a slot's receive or send) is dropped undispatched.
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
  /\ UNCHANGED <<runV, connV, wsV, h2V, alV, loopV, curV>>

(* BugQuiesceLiveTick only: the live tick fires a due timer. *)
FQuiesceTimer ==
  /\ pc = "f_quiesce" /\ cb = NoCb /\ BugQuiesceLiveTick /\ timer
  /\ timer' = FALSE /\ ev' = ev \cup {"delivered"}
  /\ UNCHANGED <<runV, connV, wsV, h2V, h1V, ctxAlive, reclaimed, bufFreed, wakeOpen, acc, curV>>

FQuiesce ==
  /\ pc = "f_quiesce" /\ cb = NoCb /\ ~acc /\ pc' = NextPc
  /\ UNCHANGED <<running, draining, stopReq, past, dlWrites, stp, connV, wsV, h2V, h1V, loopV, curV, ev>>

(* The first stage of each slot in the session-end pass: its access log entry when modelled. *)
SessFirst == IF Alog = "off" THEN "ws" ELSE "log"

FMark ==
  /\ pc = "f_mark" /\ cb = NoCb /\ pc' = NextPc /\ sc' = 1 /\ sst' = SessFirst
  /\ closing' = IF BugNoClosingMarkFirst THEN closing ELSE [i \in Slots |-> TRUE]
  /\ UNCHANGED <<running, draining, stopReq, past, dlWrites, stp, ph, outQ, inFin, wsV, h2V, h1V,
                 loopV, cb, snap, ev>>

Skip(i) == BugSkipClosing /\ ph[i] = "closing"

(* kl_internal_http_conn_pool_end_sessions, per slot before its cleanup hooks: kl_internal_http_conn_log_ended writes
 * the entry of a committed response not yet logged (FAILED), a terminal callback that takes its own
 * step (CbBody). "skipfree" writes none; "late" leaves it to kl_internal_http_conn_pool_free (FPool). *)
SessLog ==
  LET i == sc  fire == Logs(sc, FALSE) /\ Alog \notin {"skipfree", "late", "afterpool"} IN
  /\ pc = "f_sess" /\ cb = NoCb /\ sst = "log" /\ sst' = "ws"
  /\ alog' = IF fire THEN [alog EXCEPT ![i] = @ + 1] ELSE alog
  /\ aflag' = IF fire THEN [aflag EXCEPT ![i] = TRUE] ELSE aflag
  /\ cb' = IF fire THEN [k |-> "log", c |-> i, s |-> 0] ELSE NoCb
  /\ ev' = IF fire THEN ev \cup LoopErr \cup (IF bufFreed THEN {"logAfterBuffers"} ELSE {}) \cup {"logInFree"}
            ELSE ev
  /\ UNCHANGED <<runV, connV, wsV, h2V, h1Op, hres, loopV, sc, snap>>

(* kl_internal_ws_server_cleanup on slot sc: close_sent is set (a frame on_close sends fails), on_close (1006)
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
  /\ UNCHANGED <<runV, connV, wsV, h2Sess, stOpen, stOwed, stNote, rsp, h1V, loopV, sc, cb, snap, ev>>

(* h2_stream_closed: the notification is owed (streaming) and cleared before the producer runs;
 * kl_internal_http_response_stream_closed clears its fn before calling it. *)
SessNotify(s) ==
  LET i == sc IN
  /\ pc = "f_sess" /\ cb = NoCb /\ sst = "notify"
  /\ h2Sess[i] /\ ~Skip(i) /\ stOpen[i][s] /\ stOwed[i][s]
  /\ \A t \in Streams : t < s => ~(stOpen[i][t] /\ stOwed[i][t])     \* in slot order
  /\ stOwed' = [stOwed EXCEPT ![i][s] = FALSE] /\ stNote' = [stNote EXCEPT ![i][s] = @ + 1]
  /\ stSealed' = [stSealed EXCEPT ![i][s] = TRUE]
  /\ rsp' = IF Commit = "off" THEN rsp ELSE [rsp EXCEPT ![i][s] = Fail(@)]    \* completed 0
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
            \* h2_stream_destroy: a live stream never answered ends failed (its response freed)
            /\ rsp' = IF Commit = "off" THEN rsp
                      ELSE [rsp EXCEPT ![i] = [s \in Streams |-> IF stOpen[i][s] THEN Fail(@[s]) ELSE @[s]]]
       ELSE UNCHANGED <<stOpen, h2Sess, rsp>>
  /\ IF sc = N THEN pc' = NextPc /\ sc' = 1 ELSE sc' = sc + 1 /\ UNCHANGED pc
  /\ sst' = SessFirst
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

(* kl_internal_http_conn_pool_free: its own end_sessions call (a no-op once every session was ended and
 * cleared), then the slots' sockets and buffers. *)
FPool ==
  LET again(i) == wsSess[i] /\ ~Skip(i) /\ (~wsRecv[i] \/ BugWsIgnoresCloseReceived)
      againSt(i, s) == h2Sess[i] /\ ~Skip(i) /\ stOpen[i][s] /\ stOwed[i][s] IN
  /\ pc = "f_pool" /\ cb = NoCb /\ pc' = NextPc
  /\ wsClosed' = [i \in Slots |-> IF again(i) THEN wsClosed[i] + 1 ELSE wsClosed[i]]
  /\ stNote' = [i \in Slots |-> [s \in Streams |-> IF againSt(i, s) THEN stNote[i][s] + 1 ELSE stNote[i][s]]]
  /\ ev' = (IF (\E i \in Slots : again(i) \/ \E s \in Streams : againSt(i, s) \/
                (Alog \in {"late", "afterpool"} /\ Logs(i, FALSE)))
             THEN ev \cup LoopErr ELSE ev)
            \cup (IF Alog = "afterpool" /\ \E i \in Slots : Logs(i, FALSE) THEN {"logAfterBuffers"} ELSE {})
  \* "late": its own end_sessions call writes the entries, before it frees the buffers; "afterpool":
  \* after it freed them
  /\ alog' = IF Alog \in {"late", "afterpool"}
              THEN [i \in Slots |-> IF Logs(i, FALSE) THEN alog[i] + 1 ELSE alog[i]] ELSE alog
  /\ aflag' = IF Alog \in {"late", "afterpool"} THEN [i \in Slots |-> aflag[i] \/ Logs(i, FALSE)] ELSE aflag
  /\ bufFreed' = TRUE
  /\ UNCHANGED <<running, draining, stopReq, past, dlWrites, stp, connV, wsSess, wsRecv, h2Sess,
                 stOpen, stOwed, stSealed, rsp, h1Op, hres, ctxAlive, reclaimed, wakeOpen, timer, acc, curV>>

(* What a terminal callback does in its one step. Every callback may: nothing; arm a timer (or a
 * watcher); try kl_async_suspend on an HTTP/1.1 connection still reading a streamed body (admitted
 * while `freeing` is set, see the "susp" arm); write to
 * an HTTP/2 stream (queued); on a completion loop, write to another connection (post a send).
 * on_cancel only: kl_async_complete / kl_async_cancel of another pending suspension.
 * No act begins a stream. A close notification's begin on another stream of its connection is
 * refused: h2_streams_release_all seals every in-use stream, begun or not (stream_ended), before its
 * notification pass, and kl_internal_http_response_stream_can_begin refuses a sealed response (README, "Not
 * modelled"). *)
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
              \* (a write needs a begun stream that has not failed: rsp's str and out, constant TRUE
              \* and "none" when Commit = "off")
              LET j == a[2]  s == a[3]
                  queued == h2Sess[j] /\ stOpen[j][s] /\ ~stSealed[j][s] /\ rsp[j][s].str
                            /\ rsp[j][s].out # "fail" IN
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
                               \* kl_internal_http_comp_resume: a completion loop posts its I/O
                               /\ outQ' = IF Model = "C" THEN [outQ EXCEPT ![j] = TRUE] ELSE outQ
                          ELSE \* async_cancel_close: CLOSED and released (deferred on completion)
                               /\ UNCHANGED <<hph, outQ>>
                               /\ ph' = [ph EXCEPT ![j] = IF Model = "R" THEN "ended" ELSE "closing"]
                               /\ closing' = IF Model = "C" THEN [closing EXCEPT ![j] = TRUE] ELSE closing
                ELSE /\ cb' = NoCb /\ UNCHANGED <<connV, h1V, timer, ev>>   \* refused
  \* Only an accepted "term" leaves a callback to run (j's): that listed suspension is gone, so a
  \* single cancel walk (BugCancelSinglePass) does not visit j again.
  /\ snap' = IF cb' # NoCb THEN snap \ {cb'.c} ELSE snap
  /\ UNCHANGED <<runV, wsV, h2V, alV, ctxAlive, reclaimed, bufFreed, wakeOpen, acc, sc, sst>>

Next ==
  \/ RunStore \/ RunRecheck \/ LoopTop \/ EndTick \/ Tick
  \/ \E k \in Stoppers : StopCall(k) \/ StopStep(k)
  \/ \E i \in Slots : ConnEnd(i) \/ WsCloseFrame(i) \/ OpsRetire(i) \/ Flush(i) \/ ClientFin(i)
                      \/ Suspend(i) \/ DoneFn(i) \/ FCancel(i) \/ FQuiesceReap(i) \/ H1Sent(i)
  \/ \E i \in Slots, s \in Streams : StreamReset(i, s)
  \/ \E i \in H2, s \in Streams : H2Open(i, s) \/ H2Begin(i, s) \/ H2Answer(i, s) \/ H2Timeout(i, s)
                                  \/ H2Fail(i, s) \/ \E k \in {"cfg", "file"} : AppSet(i, s, k)
  \/ AcceptRetire \/ ArmTimer
  \/ FreeBegin \/ FCancelDone \/ FQuiesceAccept \/ FQuiesceTimer \/ FQuiesce \/ FMark
  \/ SessLog \/ SessWs \/ SessSeal \/ (\E s \in Streams : SessNotify(s)) \/ SessDestroy
  \/ FWake \/ FCtx \/ FPool \/ CbBody

Spec == Init /\ [][Next]_vars

(* The run and the stoppers make progress; time passes; clients and the free do not have to.
 * Assumed: every loop wait returns (it is bounded by KL_POLL_TIMEOUT_MS and
 * kl_internal_http_server_drain_wait), so the tick's end (EndTick) is always reached. *)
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
    /\ \A i \in H2, s \in Streams : rsp[i][s].str => stNote[i][s] >= 1
    /\ \A i \in H1 : hph[i] = "susp" => opTerm[i] >= 1
(* Every terminal callback, anything it arms, and the quiesce run while the event context is alive. *)
CallbacksWhileLoopAlive == "loop_after_free" \notin ev
(* Once the free began, nothing is dispatched: no timer, watcher or connection completion. *)
NothingDeliveredInFree == "delivered" \notin ev
(* No suspension is pending after kl_internal_async_cancel_all finished: none would ever get its on_cancel. *)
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

------------------------------------------------------------------------------
\* The HTTP/1.1 access log (Alog # "off"; each holds trivially when it is "off").
(* At most one entry per committed response. *)
AccessLogOnce      == \A i \in Slots : alog[i] <= 1
(* Only a committed response has one (no status is invented for one that was never committed). *)
AccessLogCommitted == \A i \in Slots : alog[i] >= 1 => hres[i] # "none"
(* Once the free is done, every committed response has its entry. *)
AccessLogComplete  == pc = "done" => \A i \in H1 : hres[i] # "none" => alog[i] >= 1
(* An entry written by the free reads the request while the slot's buffers are allocated (it also
 * runs while the event context is alive: CallbacksWhileLoopAlive). *)
AccessLogRequestLive == "logAfterBuffers" \notin ev
W_AccessLogInFree  == "logInFree" \notin ev                 \* the free writes an entry

------------------------------------------------------------------------------
\* The HTTP/2 stream response commit, within one response lifetime (the boundaries: H2Open,
\* kl_http_response_init on a fresh or reused stream slot; the end, h2_stream_destroy's
\* kl_http_response_free). Each holds trivially when Commit = "off".
RS == {<<i, s>> : i \in Slots, s \in Streams}
(* (a) The configuration is immutable once committed. *)
ConfigFrozen     == \A p \in RS : rsp[p[1]][p[2]].com => rsp[p[1]][p[2]].cv = rsp[p[1]][p[2]].cs
(* (b) Commitment is monotonic within a lifetime: a failure, a reset, the release and the free keep it. *)
CommitMonotone   == \A p \in RS : rsp[p[1]][p[2]].wasc => rsp[p[1]][p[2]].com
(* (c) A refused setter transfers and releases no ownership. *)
OwnershipKept    == \A p \in RS : LET x == rsp[p[1]][p[2]] IN x.com => <<x.fo, x.rel, x.tk>> = x.os
(* (d) Commitment, not delivery: whatever is handed to the session is committed when it is handed. *)
HandoffCommitted == "handedUncommitted" \notin ev
(* (e) A terminal failure is final: a failed lifetime is never reported delivered. *)
FailureFinal     == "okAfterFail" \notin ev

(* Reachability witnesses of the commit: each is EXPECTED to be violated. *)
W_CommitRefused    == ~\E p \in RS : rsp[p[1]][p[2]].rf                     \* a setter refused
W_FreshStream      == ~\E p \in RS : LET x == rsp[p[1]][p[2]] IN             \* a reused slot's lifetime
                        stOpen[p[1]][p[2]] /\ x.lt = 2 /\ x.pc /\ ~x.com /\ x.cv > 0   \* takes a setter
W_CommittedFailed  == ~\E p \in RS : LET x == rsp[p[1]][p[2]] IN             \* failed, still committed,
                        stOpen[p[1]][p[2]] /\ x.com /\ x.out = "fail"        \* in its lifetime
W_BeginRefusedThenAnswered == ~\E p \in RS : LET x == rsp[p[1]][p[2]] IN     \* a refused begin commits
                        x.bf /\ x.sub /\ x.com                                \* nothing; the answer does
=============================================================================
