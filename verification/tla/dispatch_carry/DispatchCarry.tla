---------------------------- MODULE DispatchCarry ----------------------------
\* Dispatch scheduling of input a connection already holds: how many HTTP/1 request heads the server
\* loop dispatches per iteration, which connection's input each drive consumes and in what order, and
\* from which frame a drive runs (a head dispatch, or the continuation of a request body).
\* The model of docs/architecture/dispatch_carry.md. With Carry = TRUE it is the carry_due mark and
\* carry pass the code implements; Carry = FALSE selects, for the negative controls, held input driven
\* inside the frame that answered or resumed (up to Cap heads). The Models: block cites the
\* implementation.
\*
\* Models:
\*   src/protocols/http/http_connection.c: KL_TLS_DRAIN_MAX conn_dispatch_request_body conn_body_feed_stop conn_body_complete conn_deliver_owed kl_internal_http_conn_on_readable kl_internal_http_conn_on_writable conn_dispatch_request dispatch_depth kl_internal_http_conn_tls_body_pending kl_internal_http_conn_resume_body body_kept
\*   src/protocols/http/http_server.c: server_conn_transition server_carry_drive kl_internal_http_conn_resumed_this_iteration carry_read kl_internal_http_server_carry kl_internal_http_server_carry_due kl_internal_http_server_settle_h2 kl_internal_async_sync_stream_interest kl_event_wait kl_internal_http_server_sweep_conn_timeouts kl_timer_fire KL_POLL_TIMEOUT_MS
\*   src/protocols/http/http_server_core.c: kl_internal_http_server_run_completion_loop kl_internal_http_server_carry kl_internal_http_server_carry_due kl_internal_http_conn_carry_mark kl_internal_http_conn_carry_clear kl_internal_http_conn_carry_mark_held kl_internal_http_conn_carry_resumed kl_internal_http_conn_resumed_this_iteration kl_internal_http_conn_carry_drivable kl_internal_http_server_conn_release carry_due_count carry_pass_running carry_iter kl_internal_http_server_settle_h2 kl_internal_http_server_settle_h2_due kl_internal_http_server_drain_wait kl_http_request_resume_body
\*   src/protocols/http/completion_http_server.c: comp_after_send_complete comp_tls_drive comp_tls_redrive comp_drive_head comp_tls_send_stream comp_start_body_read comp_tls_drive_once kl_internal_comp_post_recv kl_internal_http_conn_resumed_this_iteration kl_internal_http_comp_resume kl_internal_http_comp_post_read kl_internal_http_comp_carry_drive kl_internal_http_comp_stream_edges comp_edge_fired body_kept
\*   src/protocols/http/async.c: kl_async_complete kl_async_suspend kl_internal_http_conn_carry_resumed kl_internal_http_conn_carry_mark_held dispatch_depth
\*   src/protocols/http/http_conn_internal.h: carry_due carry_fired carry_resume_iter carry_read comp_drive_head body_kept body_complete_owed kl_http_conn_body_read_stopped
\*   src/completion_core.c: kl_internal_comp_run KL_COMP_MAX_EVENTS
\* End of models.
\*
\* One loop iteration (both families; the completion tick kl_internal_http_server_run_completion_loop is also
\* the freestanding EFI loop body):
\*   pass   CarryStep drives each due, drivable connection once (fired); EndPass ends the pass.
\*   cb     the rest of the pre-wait block: the HTTP/2 settle pass and the writable stream edges,
\*          whose producer callbacks may call kl_async_complete or kl_http_request_resume_body
\*          (PreWaitCb, in a callback frame); then DueCheck, the last computation before the wait,
\*          decides whether the wait must not block (zw).
\*   wait   Wait captures the ready events once zw holds or something is ready. With PollWake it
\*          also ends after KL_POLL_TIMEOUT_MS with nothing ready (WaitTimeout).
\*   batch  BatchStep handles one captured event: a readable / READ completion ("r": a head in
\*          READING, body bytes in READING_BODY), a writable / WRITE completion that finishes the
\*          answer ("w"), a watcher event whose done_fn ends a suspension or resumes a paused body
\*          ("d", in a callback frame). A read event of a connection resumed in the same iteration
\*          (ri) becomes a mark instead (the carry drive reads it in the next iteration).
\*          Redrive is the in-frame drive of the negative controls (Carry = FALSE). CbExit closes a
\*          callback frame.
\*   Sweep  the timeout sweep, async deadlines, timers, the drain and the loop's running check.
\*          It starts the next iteration, so turn[] counts the head dispatches of one iteration.
\* Client and application: Arrive / ArriveBody (more requests / the body's last part reach the
\* socket), ClientReads (the client takes an answer), Work (the application has a suspended request's
\* result, or wants a paused body resumed).
\*
\* Marks for a paused body: the drive that stops at the pause marks what it leaves held (on a
\* completion loop over TLS unconditionally, since that drive cannot see whether the engine holds
\* records), and the resume marks again. "pausenomark" drops both (either one alone is enough here).
\*
\* Abstraction. A connection holds requests, not bytes: sock = arrived, not yet read; eng = held by
\* the TLS engine; wire = not yet sent. The current request's body is bd[i], in arrival order:
\*   k  bytes read with the head and kept at read_buf[0] across a suspension (body_kept),
\*   e  a part held by the TLS engine, s  a part arrived at the socket, w  a part not yet sent,
\*   p  the body read is paused (kl_http_request_pause_body).
\* A head dispatch's outcome: "inline" (answered in the same frame), "send" (answered by a later
\* send), "susp" (kl_async_suspend; answers on resume), "pause" (on_data paused the body with a part
\* held in the engine), "await" (the streaming handler suspends before its body: the bytes read with
\* the head are kept; the resume awaits the body, whose last part is still on the wire when BodyWire),
\* "self" (the handler suspends and completes the suspension in its own frame, and the resume awaits
\* the body: the bytes read with the head are kept and the connection marked, as for any resume, so the
\* body is fed in a later iteration; the connection counts as resumed in this iteration).
\* A body drive (BodyFeed) feeds what is held and what is at the socket; when nothing is left it runs
\* post-body middleware and the handler once ("inline" or "send").
\*
\* Frames. `frame` is "cb" while a callback that is not a drive of its own connection runs (a
\* done_fn, a settle or stream-edge producer). Any head dispatch or body feed that runs in it is
\* tagged "nested" (DispatchAuthority). In the code the call graph (only the batch and the carry pass
\* call a drive) and dispatch_depth (no drive inside a frame of the same connection) enforce it; the
\* model checks the call-graph half.
EXTENDS Naturals, FiniteSets

CONSTANTS
  Conns,     \* connection slots
  Depth,     \* requests in the first segment each connection sends (all in one segment)
  Wire,      \* requests each connection sends later (one more segment, any size)
  BodyWire,  \* 0 | 1: an awaited body has a last part still on the wire
  Outcomes,  \* subset of {"inline", "send", "susp", "pause", "await"}
  Carry,     \* TRUE: the carry pass; FALSE (negative controls): held input driven in the frame that answered or resumed
  Cap,       \* the controls' in-frame bound (KL_TLS_DRAIN_MAX); unused with Carry
  Spurious,  \* the due predicate may be conservative: due after any answer, input or not
  PollWake,  \* the wait also ends after KL_POLL_TIMEOUT_MS (FALSE: progress must not need it)
  PassResume, \* a handler run by the carry pass may resume another connection (PassCb)
  Closes,    \* a connection may close (peer reset, timeout, drain) and its slot take a new one
  Bug        \* design regressions, see Buggy configs

Bugs == {"none", "skip", "susp", "firednozw", "sticky", "nofired", "norecheck", "bodyinline",
         "keptoverwrite", "feedpaused", "pausenomark", "releasekeepsmark",
         "releasekeepscount", "samepass", "samepassdue", "samebatch", "selffeed", "noselfri",
         "selfdatafeed", "bodyexitnomark"}
ASSUME Bug \in Bugs
ASSUME Outcomes \subseteq {"inline", "send", "susp", "pause", "await", "self", "selfdata"} /\ "inline" \in Outcomes
ASSUME BodyWire \in {0, 1}

VARIABLES st, eng, sock, wire, rd, wr, work, bd, due, fired, listed, served, ans, turn,
          phase, batch, rdv, frame, last, zw, bad, cnt, stale, gen, waited, rp, ri, rt
vars == <<st, eng, sock, wire, rd, wr, work, bd, due, fired, listed, served, ans, turn,
          phase, batch, rdv, frame, last, zw, bad, cnt, stale, gen, waited, rp, ri, rt>>

NoRdv == [c |-> 0, n |-> 0, via |-> "none"]
NoBody == [k |-> FALSE, e |-> FALSE, s |-> FALSE, w |-> 0, p |-> FALSE, r |-> FALSE]
Max == Depth + Wire
Inline == Carry = FALSE \/ Bug = "bodyinline"     \* a resume drives the body in its caller
\* The batch leaves a connection resumed in the same iteration to the next one: its read event becomes
\* a mark ("samebatch" acts on it; "keptoverwrite" needs the event drive, so it acts on it too).
Conv == Carry /\ Bug \notin {"samebatch", "keptoverwrite"}

Init ==
  /\ st = [i \in Conns |-> "READING"]
  /\ eng = [i \in Conns |-> 0]
  /\ sock = [i \in Conns |-> Depth]
  /\ wire = [i \in Conns |-> Wire]
  /\ rd = [i \in Conns |-> Depth > 0]
  /\ wr = [i \in Conns |-> FALSE]
  /\ work = [i \in Conns |-> FALSE]
  /\ bd = [i \in Conns |-> NoBody]
  /\ due = [i \in Conns |-> FALSE]
  /\ fired = [i \in Conns |-> FALSE]
  /\ listed = [i \in Conns |-> FALSE]
  /\ served = [i \in Conns |-> 0]
  /\ ans = [i \in Conns |-> 0]
  /\ turn = [i \in Conns |-> 0]
  /\ phase = "pass"
  /\ batch = {}
  /\ rdv = NoRdv
  /\ frame = "loop"
  /\ last = "none"
  /\ zw = FALSE
  /\ bad = {}
  /\ cnt = 0
  /\ stale = [i \in Conns |-> FALSE]
  /\ gen = [i \in Conns |-> 0]
  /\ waited = [i \in Conns |-> 0]
  /\ rp = [i \in Conns |-> FALSE]
  /\ ri = [i \in Conns |-> FALSE]
  /\ rt = [i \in Conns |-> FALSE]

\* fr: "loop" (a drive of the loop), "same" (a batch drive of a connection resumed in this
\* iteration), anything else a callback frame.
Nest(b, fr) == IF fr = "same" THEN b \cup {"sameiter"} ELSE IF fr # "loop" THEN b \cup {"nested"} ELSE b
\* Body input the socket will not report again: kept bytes, engine-held records.
Held(b) == b.k \/ b.e
BodyHeld(i) == st[i] = "BODY" /\ (Bug = "feedpaused" \/ ~bd[i].p) /\ Held(bd[i])

(* ---- a drive's exit: what is left of the connection's held input ---- *)
\* The exit marks held body input after every drive: readiness, the transition
\* (kl_internal_http_conn_carry_mark_held); completion, the body receive's exit (comp_start_body_read: kept
\* bytes, an owed on_complete) and the TLS body loop's stop (comp_tls_drive_once). "bodyexitnomark"
\* leaves an event drive's held body unmarked.
ExitC(i, ns, ne, nb, via) ==
  /\ \E sp \in (IF Spurious /\ ns = "READING" THEN BOOLEAN ELSE {FALSE}) :
        due' = [due EXCEPT ![i] = (ne > 0) \/ (ns = "BODY" /\ Held(nb) /\ (Bug = "pausenomark" => ~nb.p)
                                             /\ ~(Bug = "bodyexitnomark" /\ via = "event")) \/ sp]
  /\ listed' = [listed EXCEPT ![i] = via \in {"event", "carry"}]
  /\ rdv' = rdv
ExitR(i, ns, ne, via, n) ==
  /\ rdv' = IF ns = "READING" /\ ne > 0 THEN [c |-> i, n |-> n, via |-> via] ELSE NoRdv
  /\ UNCHANGED <<due, listed>>
Exit(i, ns, ne, nb, via, n) == IF Carry THEN ExitC(i, ns, ne, nb, via) ELSE ExitR(i, ns, ne, via, n)

StateOf(o) == CASE o = "inline" -> "READING" [] o = "send" -> "SENDING"
                [] o \in {"susp", "await"} -> "SUSP" [] o \in {"pause", "self"} -> "BODY"
\* "selffeed": the drive that dispatched a "self" head feeds the kept bytes on, in the iteration of
\* the resume (it leaves only the part still on the wire).
BodyOf(o) == CASE o = "pause" -> [NoBody EXCEPT !.e = TRUE, !.p = TRUE]
               [] o = "await" -> [NoBody EXCEPT !.k = TRUE, !.w = BodyWire]
               [] o = "self" /\ Bug = "selffeed" -> [NoBody EXCEPT !.w = BodyWire]
               [] o = "self" -> [NoBody EXCEPT !.k = TRUE, !.w = BodyWire]
               [] OTHER -> NoBody

(* One request head dispatched from `avail` held requests, by a drive of kind `via`, in frame fr. *)
Disp(i, via, avail, n, fr) ==
  \E o \in Outcomes \ {"selfdata"} :   \* "selfdata" is a body feed's outcome
    LET ns == StateOf(o)
        nb == BodyOf(o) IN
       /\ st' = [st EXCEPT ![i] = ns]
       /\ eng' = [eng EXCEPT ![i] = avail - 1]
       /\ served' = [served EXCEPT ![i] = @ + 1]
       /\ ans' = [ans EXCEPT ![i] = IF o = "inline" THEN @ + 1 ELSE @]
       /\ turn' = [turn EXCEPT ![i] = @ + 1]
       /\ work' = [work EXCEPT ![i] = FALSE]
       /\ wr' = [wr EXCEPT ![i] = FALSE]
       /\ bd' = [bd EXCEPT ![i] = IF o = "self" THEN [nb EXCEPT !.r = ~bd[i].r] ELSE nb]
       /\ bad' = Nest(IF st[i] # "READING" THEN bad \cup {"order"} ELSE bad, fr)
                  \cup (IF o = "self" /\ Bug = "selffeed" THEN {"sameiter"} ELSE {})
       /\ last' = IF o = "self" THEN "self" ELSE via
       /\ Exit(i, ns, avail - 1, nb, via, n)

(* A body drive: feed, in arrival order, the kept bytes, the engine's part and the socket's part;
   once nothing is left, post-body middleware and the handler run once. The readiness read lands at
   read_buf[0]: "keptoverwrite" is a socket read that does not feed the kept bytes first. *)
BodyFeed(i, via, fr) ==
  LET b == bd[i]
      lost == Bug = "keptoverwrite" /\ via = "event" /\ b.k
      done == b.w = 0
      tags == (IF lost THEN {"overwrite"} ELSE {}) \cup (IF b.p /\ via # "resume" THEN {"pausedfed"} ELSE {})
      \* "selfdata": on_data completes its own suspension and the resume awaits the body: the rest of
      \* what the drive holds (the rest of the read, a chunked feed's later chunks, or the owed
      \* on_complete once the body has ended) is kept and marked; "selfdatafeed" feeds it on. It
      \* applies to a feed of fresh input (an engine-held or socket part), once per such part.
      sd == Bug = "selfdatafeed"
  IN \E o \in (IF done THEN Outcomes \cap {"inline", "send"} ELSE {"wait"})
              \cup (IF b.e \/ b.s THEN Outcomes \cap {"selfdata"} ELSE {}) :   \* on_data of fresh input
       LET ns == IF o \in {"wait", "selfdata"} THEN "BODY" ELSE StateOf(o)
           nb == CASE o = "wait" -> [NoBody EXCEPT !.w = b.w]
                   [] o = "selfdata" /\ sd -> [NoBody EXCEPT !.w = b.w, !.r = ~b.r]
                   [] o = "selfdata" -> [NoBody EXCEPT !.k = TRUE, !.w = b.w, !.r = ~b.r]
                   [] OTHER -> NoBody IN
       /\ st' = [st EXCEPT ![i] = ns]
       /\ bd' = [bd EXCEPT ![i] = nb]
       /\ ans' = [ans EXCEPT ![i] = IF o = "inline" THEN @ + 1 ELSE @]
       /\ work' = [work EXCEPT ![i] = FALSE]
       /\ wr' = [wr EXCEPT ![i] = FALSE]
       /\ bad' = Nest(bad, fr) \cup tags \cup (IF o = "selfdata" /\ sd THEN {"sameiter"} ELSE {})
       /\ last' = IF o = "selfdata" THEN "selfdata" ELSE IF via = "carry" THEN "body_carry" ELSE "body_other"
       /\ Exit(i, ns, eng[i], nb, via, 0)

(* ---------------- the pre-wait carry pass ---------------- *)
\* SENDING, SUSP and a paused body are skipped (and stay due)
Drivable(i) == IF Bug = "susp" THEN TRUE ELSE st[i] = "READING" \/ BodyHeld(i)
Scan(i) == IF Bug = "skip" THEN listed[i] ELSE TRUE
Eligible(i) == Carry /\ due[i] /\ (Bug = "nofired" \/ ~fired[i]) /\ Drivable(i) /\ Scan(i)

CarryStep(i) ==
  /\ phase = "pass" /\ frame = "loop" /\ Eligible(i)
  /\ fired' = [fired EXCEPT ![i] = TRUE]
  /\ IF BodyHeld(i)
       THEN /\ BodyFeed(i, "carry", "loop")
            /\ UNCHANGED <<eng, sock, wire, rd, served, turn, phase, batch, frame, zw>>
     ELSE IF eng[i] > 0
       THEN /\ Disp(i, "carry", eng[i], 0, "loop")
            /\ UNCHANGED <<sock, wire, rd, phase, batch, frame, zw>>
       ELSE \* nothing held (a conservative mark): the drive reads WANT_READ and clears the mark
            /\ due' = [due EXCEPT ![i] = (Bug = "sticky")]
            /\ last' = "empty"
            /\ UNCHANGED <<st, eng, sock, wire, rd, wr, work, bd, listed, served, ans,
                           turn, phase, batch, rdv, frame, zw, bad>>

ZW == \E i \in Conns : due[i] /\ Drivable(i) /\ Scan(i) /\ (Bug = "firednozw" => ~fired[i])

(* ---- the mark's bookkeeping, applied to every step but Close (the helper pair of 4.1) ---- *)
\* cnt is carry_due_count, kept by the mark / clear helpers; stale marks a mark that outlived its
\* connection (only a regression sets it); waited counts sweeps a due, drivable connection has
\* passed without a carry drive (capped at 3).
CU0 ==
  /\ cnt' = cnt + Cardinality({j \in Conns : due'[j] /\ ~due[j]})
              - Cardinality({j \in Conns : due[j] /\ ~due'[j]})
  /\ stale' = [j \in Conns |-> IF due'[j] # due[j] THEN FALSE ELSE stale[j]]
  /\ waited' = IF phase = "batch" /\ phase' = "pass"
                 THEN [j \in Conns |-> IF due[j] /\ Drivable(j)
                                       THEN IF waited[j] >= 3 THEN 3 ELSE waited[j] + 1 ELSE 0]
                 ELSE [j \in Conns |-> IF fired'[j] /\ ~fired[j] THEN 0 ELSE waited[j]]
  /\ UNCHANGED gen
\* rp: resumed during the current pass (by a carried handler); cleared when the next pass starts.
\* ri: resumed in the current iteration (a callback ended its suspension or resumed its paused body:
\* the step that opens a callback frame consumes its work); cleared when the next iteration starts.
\* A suspension completed in a frame of its own connection (the handler: "self"; on_data:
\* "selfdata") resumes that connection in the iteration of the step.
SelfResumed(j) == last' \in {"self", "selfdata"} /\ bd'[j].r # bd[j].r
\* rt: the truth (resumed in this iteration), which SubsequentIteration judges by; ri: what the
\* implementation records (carry_resume_iter), which its rules act on. "noselfri" leaves the
\* own-frame resumes out of the record.
ResumedNext(x, self) ==
  IF phase = "batch" /\ phase' = "pass" THEN [j \in Conns |-> FALSE]
  ELSE IF frame = "loop" /\ frame' = "cb" THEN [j \in Conns |-> x[j] \/ (work[j] /\ ~work'[j])]
  ELSE [j \in Conns |-> x[j] \/ (self /\ SelfResumed(j))]
RiNext == ResumedNext(ri, Bug # "noselfri")
RtNext == ResumedNext(rt, TRUE)
CU ==
  /\ CU0
  /\ rp' = IF phase = "batch" /\ phase' = "pass" THEN [j \in Conns |-> FALSE] ELSE rp
  /\ ri' = RiNext
  /\ rt' = RtNext

EndPass ==
  /\ phase = "pass" /\ frame = "loop" /\ \A i \in Conns : ~Eligible(i)
  /\ phase' = "cb"
  /\ zw' = IF Bug = "norecheck" THEN ZW ELSE zw
  /\ UNCHANGED <<st, eng, sock, wire, rd, wr, work, bd, due, fired, listed, served, ans,
                 turn, batch, rdv, frame, last, bad>>
  /\ CU

(* ---- a done_fn / producer callback (not a frame of connection i) acting on i ---- *)
\* It ends i's suspension: on_resume answers (at once or by a later send), or awaits the body (kept
\* bytes); or it resumes i's paused body. Carry: what is held is marked; Carry = FALSE (negative
\* controls): it is driven here.
CbAct(i) ==
  /\ frame' = "cb"
  /\ work' = [work EXCEPT ![i] = FALSE]
  /\ \/ /\ st[i] = "SUSP" /\ ~bd[i].k
        /\ \E ns \in {"READING"} \cup (IF "send" \in Outcomes THEN {"SENDING"} ELSE {}) :
             /\ st' = [st EXCEPT ![i] = ns]
             /\ ans' = [ans EXCEPT ![i] = IF ns = "READING" THEN @ + 1 ELSE @]
             /\ Exit(i, ns, eng[i], bd[i], "resume", 0)
             /\ UNCHANGED <<bd, wr, last, bad>>
     \/ /\ st[i] = "SUSP" /\ bd[i].k /\ ~Inline        \* resumed into the body phase: mark
        /\ st' = [st EXCEPT ![i] = "BODY"]
        /\ due' = [due EXCEPT ![i] = TRUE]
        /\ listed' = [listed EXCEPT ![i] = FALSE]
        /\ UNCHANGED <<ans, bd, wr, rdv, last, bad>>
     \/ /\ st[i] = "BODY" /\ bd[i].p /\ ~Inline       \* a paused body resumed: mark
        /\ bd' = [bd EXCEPT ![i].p = FALSE]
        /\ due' = IF Bug = "pausenomark" THEN due ELSE [due EXCEPT ![i] = due[i] \/ Held(bd[i])]
        /\ listed' = [listed EXCEPT ![i] = FALSE]
        /\ UNCHANGED <<st, ans, wr, rdv, last, bad>>
     \/ /\ Inline /\ ((st[i] = "SUSP" /\ bd[i].k) \/ (st[i] = "BODY" /\ bd[i].p))
        \* Carry = FALSE (negative controls): the resume feeds the kept bytes or drives the body here
        /\ BodyFeed(i, "resume", "cb")   \* the resume un-pauses, so this feed is its own
        /\ UNCHANGED <<>>

Resumable(i) == work[i] /\ (st[i] = "SUSP" \/ (st[i] = "BODY" /\ bd[i].p))

PreWaitCb(i) ==
  /\ phase = "cb" /\ frame = "loop" /\ rdv = NoRdv /\ Resumable(i)
  /\ CbAct(i)
  /\ UNCHANGED <<eng, sock, wire, rd, fired, served, turn, phase, batch, zw>>

\* A handler run by the carry pass (connection k's carry drive) calls kl_async_complete or
\* kl_http_request_resume_body for connection i. The rule: while the pass runs, both entry points
\* set carry_fired on their target unconditionally, whether or not it was already marked and
\* whether or not the resume marks it, so i is ineligible until the next pass.
\* "samepass" omits that; "samepassdue" sets it only when i was not already marked (a paused body already marked by the pausing drive is then carried in the same pass).
PassCb(i) ==
  /\ Carry /\ PassResume /\ phase = "pass" /\ frame = "loop" /\ rdv = NoRdv /\ Resumable(i)
  /\ \E k \in Conns : k # i /\ fired[k]
  /\ CbAct(i)
  /\ fired' = IF Bug = "samepass" \/ (Bug = "samepassdue" /\ due[i]) THEN fired
              ELSE [fired EXCEPT ![i] = TRUE]
  /\ UNCHANGED <<eng, sock, wire, rd, served, turn, phase, batch, zw>>
  /\ CU0
  /\ rp' = [rp EXCEPT ![i] = TRUE]
  /\ ri' = RiNext
  /\ rt' = RtNext

DueCheck ==
  /\ phase = "cb" /\ frame = "loop" /\ rdv = NoRdv
  /\ phase' = "wait"
  /\ zw' = IF Bug = "norecheck" THEN zw ELSE ZW
  /\ UNCHANGED <<st, eng, sock, wire, rd, wr, work, bd, due, fired, listed, served, ans,
                 turn, batch, rdv, frame, last, bad>>
  /\ CU

(* ---------------- the wait and the batch ---------------- *)
\* READ interest: READING, and an unpaused READING_BODY (the readiness transition's rule).
Readable(i) == (st[i] = "READING" /\ rd[i]) \/ (st[i] = "BODY" /\ ~bd[i].p /\ bd[i].s)
Ready == {<<i, "r">> : i \in {j \in Conns : Readable(j)}}
         \cup {<<i, "w">> : i \in {j \in Conns : st[j] = "SENDING" /\ wr[j]}}
         \cup {<<i, "d">> : i \in {j \in Conns : Resumable(j)}}

Wait ==
  /\ phase = "wait" /\ (zw \/ Ready # {})
  /\ phase' = "batch" /\ batch' = Ready
  /\ UNCHANGED <<st, eng, sock, wire, rd, wr, work, bd, due, fired, listed, served, ans,
                 turn, rdv, frame, last, zw, bad>>
  /\ CU

WaitTimeout ==
  /\ PollWake /\ phase = "wait" /\ ~zw /\ Ready = {}
  /\ phase' = "batch" /\ batch' = {}
  /\ UNCHANGED <<st, eng, sock, wire, rd, wr, work, bd, due, fired, listed, served, ans,
                 turn, rdv, frame, last, zw, bad>>
  /\ CU

BatchStep(e) ==
  /\ phase = "batch" /\ frame = "loop" /\ rdv = NoRdv /\ e \in batch
  /\ batch' = batch \ {e}
  /\ LET i == e[1]
         fr == IF rt[i] THEN "same" ELSE "loop" IN
     CASE e[2] = "r" /\ st[i] = "READING" /\ rd[i] /\ Conv /\ ri[i] ->
            \* resumed in this iteration: the event becomes a mark; the carry drive reads it
            /\ rd' = [rd EXCEPT ![i] = FALSE]
            /\ sock' = [sock EXCEPT ![i] = 0]
            /\ eng' = [eng EXCEPT ![i] = @ + sock[i]]
            /\ due' = [due EXCEPT ![i] = TRUE]
            /\ listed' = [listed EXCEPT ![i] = FALSE]
            /\ last' = "converted"
            /\ UNCHANGED <<st, wire, wr, work, bd, fired, served, ans, turn, phase, rdv, frame, zw, bad>>
       [] e[2] = "r" /\ st[i] = "BODY" /\ ~bd[i].p /\ bd[i].s /\ Conv /\ ri[i] ->
            /\ bd' = [bd EXCEPT ![i].s = FALSE, ![i].e = TRUE]
            /\ due' = [due EXCEPT ![i] = TRUE]
            /\ listed' = [listed EXCEPT ![i] = FALSE]
            /\ last' = "converted"
            /\ UNCHANGED <<st, eng, sock, wire, rd, wr, work, fired, served, ans, turn, phase, rdv,
                           frame, zw, bad>>
       [] e[2] = "r" /\ st[i] = "READING" /\ rd[i] ->
            \* the event drive reads what arrived into the engine and dispatches the oldest head
            /\ rd' = [rd EXCEPT ![i] = FALSE]
            /\ sock' = [sock EXCEPT ![i] = 0]
            /\ Disp(i, "event", eng[i] + sock[i], 0, fr)
            /\ UNCHANGED <<wire, fired, phase, frame, zw>>
       [] e[2] = "r" /\ st[i] = "BODY" /\ ~bd[i].p /\ bd[i].s ->
            \* body bytes at the socket: the event drive of READING_BODY
            /\ BodyFeed(i, "event", fr)
            /\ UNCHANGED <<eng, sock, wire, rd, fired, served, turn, phase, frame, zw>>
       [] e[2] = "w" /\ st[i] = "SENDING" /\ wr[i] ->
            /\ st' = [st EXCEPT ![i] = "READING"]
            /\ wr' = [wr EXCEPT ![i] = FALSE]
            /\ ans' = [ans EXCEPT ![i] = @ + 1]
            /\ Exit(i, "READING", eng[i], bd[i], "event", 0)
            /\ UNCHANGED <<eng, sock, wire, rd, work, bd, fired, served, turn, phase,
                           frame, zw, last, bad>>
       [] e[2] = "d" /\ Resumable(i) ->
            /\ CbAct(i)
            /\ UNCHANGED <<eng, sock, wire, rd, fired, served, turn, phase, zw>>
       [] OTHER ->   \* a stale captured event: dropped
            UNCHANGED <<st, eng, sock, wire, rd, wr, work, bd, due, fired, listed, served,
                        ans, turn, phase, rdv, frame, last, zw, bad>>

Redrive ==
  /\ rdv # NoRdv
  /\ LET i == rdv.c IN
     IF st[i] = "READING" /\ eng[i] > 0 /\ rdv.n < Cap
       THEN /\ Disp(i, rdv.via, eng[i], rdv.n + 1, frame)
            /\ UNCHANGED <<sock, wire, rd, fired, phase, batch, frame, zw>>
       ELSE /\ rdv' = NoRdv
            /\ UNCHANGED <<st, eng, sock, wire, rd, wr, work, bd, due, fired, listed,
                           served, ans, turn, phase, batch, frame, last, zw, bad>>
  /\ CU

CbExit ==
  /\ frame = "cb" /\ rdv = NoRdv
  /\ frame' = "loop"
  /\ UNCHANGED <<st, eng, sock, wire, rd, wr, work, bd, due, fired, listed, served, ans,
                 turn, phase, batch, rdv, last, zw, bad>>
  /\ CU

Sweep ==
  /\ phase = "batch" /\ batch = {} /\ rdv = NoRdv /\ frame = "loop"
  /\ phase' = "pass"
  /\ fired' = [i \in Conns |-> FALSE]
  /\ turn' = [i \in Conns |-> 0]
  /\ UNCHANGED <<st, eng, sock, wire, rd, wr, work, bd, due, listed, served, ans, batch,
                 rdv, frame, last, zw, bad>>
  /\ CU

(* ---------------- client and application ---------------- *)
Arrive(i) ==
  /\ wire[i] > 0
  /\ \E k \in 1..wire[i] : /\ sock' = [sock EXCEPT ![i] = @ + k]
                           /\ wire' = [wire EXCEPT ![i] = @ - k]
  /\ rd' = [rd EXCEPT ![i] = TRUE]
  /\ UNCHANGED <<st, eng, wr, work, bd, due, fired, listed, served, ans, turn, phase,
                 batch, rdv, frame, last, zw, bad>>
ArriveBody(i) ==
  /\ bd[i].w > 0
  /\ bd' = [bd EXCEPT ![i].w = 0, ![i].s = TRUE]
  /\ UNCHANGED <<st, eng, sock, wire, rd, wr, work, due, fired, listed, served, ans, turn,
                 phase, batch, rdv, frame, last, zw, bad>>
ClientReads(i) ==
  /\ st[i] = "SENDING" /\ ~wr[i] /\ wr' = [wr EXCEPT ![i] = TRUE]
  /\ UNCHANGED <<st, eng, sock, wire, rd, work, bd, due, fired, listed, served, ans, turn,
                 phase, batch, rdv, frame, last, zw, bad>>
Work(i) ==
  /\ (st[i] = "SUSP" \/ (st[i] = "BODY" /\ bd[i].p)) /\ ~work[i]
  /\ work' = [work EXCEPT ![i] = TRUE]
  /\ UNCHANGED <<st, eng, sock, wire, rd, wr, bd, due, fired, listed, served, ans, turn,
                 phase, batch, rdv, frame, last, zw, bad>>

(* ---- a connection closes: peer reset, idle / body timeout, drain close, stop; the slot is
   released and takes a new connection (one reuse per slot here). The release clears the mark
   (conn_carry_clear); "releasekeepsmark" keeps it, "releasekeepscount" clears it without the count. *)
Close(i) ==
  /\ Closes /\ gen[i] = 0 /\ phase = "batch" /\ frame = "loop" /\ rdv = NoRdv
  /\ st' = [st EXCEPT ![i] = "READING"]
  /\ eng' = [eng EXCEPT ![i] = 0]
  /\ sock' = [sock EXCEPT ![i] = 0]
  /\ wire' = [wire EXCEPT ![i] = 0]
  /\ rd' = [rd EXCEPT ![i] = FALSE]
  /\ wr' = [wr EXCEPT ![i] = FALSE]
  /\ work' = [work EXCEPT ![i] = FALSE]
  /\ bd' = [bd EXCEPT ![i] = NoBody]
  /\ listed' = [listed EXCEPT ![i] = FALSE]
  /\ batch' = {e \in batch : e[1] # i}      \* events captured for the old connection are dropped
  /\ gen' = [gen EXCEPT ![i] = 1]
  /\ due' = IF Bug = "releasekeepsmark" THEN due ELSE [due EXCEPT ![i] = FALSE]
  /\ cnt' = IF Bug \in {"releasekeepsmark", "releasekeepscount"} \/ ~due[i] THEN cnt ELSE cnt - 1
  /\ stale' = [stale EXCEPT ![i] = (Bug = "releasekeepsmark" /\ due[i])]
  /\ waited' = [waited EXCEPT ![i] = 0]
  /\ rp' = [rp EXCEPT ![i] = FALSE]
  /\ ri' = [ri EXCEPT ![i] = FALSE]
  /\ rt' = [rt EXCEPT ![i] = FALSE]
  /\ UNCHANGED <<fired, served, ans, turn, phase, rdv, frame, last, zw, bad>>

CarryPass   == (\E i \in Conns : CarryStep(i)) /\ CU
BatchEvent  == (\E e \in batch : BatchStep(e)) /\ CU
PreWait     == (\E i \in Conns : PreWaitCb(i)) /\ CU
ClientSends == (\E i \in Conns : Arrive(i) \/ ArriveBody(i)) /\ CU
ClientTakes == (\E i \in Conns : ClientReads(i)) /\ CU
WorkDone    == (\E i \in Conns : Work(i)) /\ CU

Next == CarryPass \/ EndPass \/ PreWait \/ DueCheck \/ Wait \/ WaitTimeout \/ BatchEvent
        \/ Redrive \/ CbExit \/ Sweep \/ ClientSends \/ ClientTakes \/ WorkDone
        \/ \E i \in Conns : (Close(i) \/ PassCb(i))

Spec == Init /\ [][Next]_vars

\* The loop runs (weak fairness for each of its steps, the poll timeout's wake included when
\* PollWake); the client eventually takes an answer and sends an awaited body's last part; the
\* application eventually finishes a suspended request and resumes a paused body. No fairness for
\* Arrive (a client may never send another request) or for PreWait. Nothing closes a connection: the
\* idle timeout and the body deadline are not excuses.
Fair == /\ WF_vars(CarryPass) /\ WF_vars(EndPass) /\ WF_vars(DueCheck) /\ WF_vars(Wait)
        /\ WF_vars(WaitTimeout) /\ WF_vars(BatchEvent) /\ WF_vars(Redrive) /\ WF_vars(CbExit)
        /\ WF_vars(Sweep)
        /\ \A i \in Conns : WF_vars(ClientReads(i) /\ CU) /\ WF_vars(Work(i) /\ CU) /\ WF_vars(ArriveBody(i) /\ CU)
FairSpec == Spec /\ Fair

(* ---------------- properties ---------------- *)
TypeOK ==
  /\ st \in [Conns -> {"READING", "SENDING", "SUSP", "BODY"}]
  /\ eng \in [Conns -> 0..Max] /\ sock \in [Conns -> 0..Max] /\ wire \in [Conns -> 0..Wire]
  /\ served \in [Conns -> 0..Max] /\ ans \in [Conns -> 0..Max]
  /\ bd \in [Conns -> [k : BOOLEAN, e : BOOLEAN, s : BOOLEAN, w : 0..1, p : BOOLEAN, r : BOOLEAN]]
  /\ phase \in {"pass", "cb", "wait", "batch"} /\ frame \in {"loop", "cb"}
  /\ last \in {"none", "event", "carry", "resume", "empty", "body_carry", "body_other", "converted", "self", "selfdata"}
  /\ cnt \in Nat /\ stale \in [Conns -> BOOLEAN] /\ gen \in [Conns -> 0..1] /\ waited \in [Conns -> 0..3]
  /\ rp \in [Conns -> BOOLEAN] /\ ri \in [Conns -> BOOLEAN] /\ rt \in [Conns -> BOOLEAN]

\* The bound (HTTP/1 heads only): per iteration at most one head from an event drive and one from
\* the carry pass. Body drives are not heads; they are bounded per drive by the byte caps.
TurnBound == \A i \in Conns : turn[i] <= 2

\* Ordering: a head is dispatched only once the previous request of its connection is answered.
PerConnOrder == "order" \notin bad

\* Body order: the bytes kept at read_buf[0] are fed before anything read after them (no read
\* lands on them first).
BodyInOrder == "overwrite" \notin bad

\* A paused body is never fed (only a resume, from its frame or as a mark, lets it be fed).
PausedNeverFed == "pausedfed" \notin bad

\* Authority: no head dispatch and no body feed runs inside a callback frame.
DispatchAuthority == "nested" \notin bad

\* The design's local invariant behind progress: held input always carries the mark.
DueCoversBuffered == Carry => \A i \in Conns : (eng[i] > 0 \/ BodyHeld(i)) => due[i]

\* Progress: every held request is eventually dispatched, every body eventually finished.
BufferedServed == \A i \in Conns : \A k \in 0..Max : \A g \in 0..1 :
                    (eng[i] > 0 /\ served[i] = k /\ gen[i] = g) ~> (served[i] > k \/ gen[i] # g)
BodyServed == \A i \in Conns : (st[i] = "BODY") ~> (st[i] # "BODY")

\* The count of marks is exact (so it is bounded by the pool, and a pass it gates is never skipped
\* while a mark exists, nor run forever once none does).
CountExact == cnt = Cardinality({i \in Conns : due[i]})

\* A mark that outlived its connection is never driven on the slot's next connection.
NoStaleDrive == \A i \in Conns : ~(phase = "pass" /\ stale[i] /\ Eligible(i))

\* Bounded wait: a due, drivable connection is carried in the first pass after it became so; it
\* never passes two sweeps due and drivable without a carry drive.
BoundedWait == \A i \in Conns : waited[i] <= 1

\* Deferred to the next pass: a connection resumed during a pass is not carried in that pass (so
\* the work kl_async_complete defers runs in a subsequent iteration, as async.h states).
DeferredToNextPass == \A i \in Conns : ~(phase = "pass" /\ rp[i] /\ Eligible(i))

\* The subsequent iteration (async.h): nothing a resume leaves to the loop (the resumed connection's
\* next head, its body input) is driven in the iteration the resume was made in, by the pass or by
\* that iteration's batch. (Callback frames are DispatchAuthority's; the pass is also
\* DeferredToNextPass's.)
SubsequentIteration == "sameiter" \notin bad

\* No spin: the zero wait is forced only finitely often.
Settles == <>[]~zw

(* ---------------- witnesses (each expected to be violated: the state is reachable) ---------------- *)
W_TwoInTurn       == ~(\E i \in Conns : turn[i] = 2)
W_CarryDrove      == last # "carry"
W_SkippedInFlight == ~(phase = "wait" /\ \E i \in Conns : due[i] /\ st[i] \in {"SENDING", "SUSP"})
W_ResumeLeavesDue == ~(\E i \in Conns : due[i] /\ ~listed[i] /\ st[i] = "READING" /\ eng[i] > 0)
W_EmptyCarry      == last # "empty"
W_Depth           == ~(\E i \in Conns : served[i] = Max)
W_PreWaitMark     == ~(phase = "wait" /\ zw /\ \E i \in Conns : due[i] /\ ~listed[i])
W_BodyCarried     == last # "body_carry"
\* kept bytes and later body bytes both pending while the connection is readable and due
W_KeptAndReadable == ~(phase = "batch" /\ \E i \in Conns : bd[i].k /\ bd[i].s /\ <<i, "r">> \in batch)
\* a read event of a connection resumed in this iteration turned into a mark
W_Converted       == last # "converted"
\* a suspension completed in its own handler's frame: the body's kept bytes held and marked
W_SelfKept        == ~(\E i \in Conns : ri[i] /\ st[i] = "BODY" /\ bd[i].k /\ due[i])
\* on_data completed its own suspension: the rest of the body (or its owed on_complete) held and marked
W_SelfDataKept    == ~(last = "selfdata" /\ \E i \in Conns : ri[i] /\ st[i] = "BODY" /\ bd[i].k /\ due[i])
=============================================================================
