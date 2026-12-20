---------------------------- MODULE KlAsyncOp ----------------------------
\* The KlAsyncOp suspension lifecycle: one caller-owned op struct reused across suspensions of
\* pooled connection slots, its terminals (resume, cancel), the deadline sweep, client hang-up,
\* connection death, server teardown, and the caller freeing the op.
\*
\* Models:
\*   src/protocols/http/async.c: kl_async_suspend async_retire async_pending_on async_lookup kl_async_complete kl_async_cancel async_cancel_conn async_cancel_close kl_internal_async_cancel_detached kl_internal_async_cancel_all kl_internal_async_sweep_deadlines async_on_hangup kl_internal_async_hup_sweep_run kl_internal_async_hup_on_report kl_internal_async_hup_on_probe kl_internal_async_hup_observation
\*   include/keel/async.h: KlAsyncToken KlAsyncOp _gen kl_async_suspend kl_async_complete kl_async_cancel kl_async_conn
\*   src/protocols/http/http_server_core.c: kl_internal_http_server_conn_release kl_http_server_free kl_internal_async_cancel_all request_handling_conn kl_http_request_await_body kl_http_request_send_response kl_http_request_resume_body
\*   src/protocols/http/http_connection.c: kl_internal_http_conn_release comp_gen pool_slot
\*   src/protocols/http/http_conn_internal.h: async_op async_gen pool_slot
\* End of models.
\*
\* Action map: Suspend = kl_async_suspend; DoneFn / ExtraTerminal = a worker's done_fn or another
\* source calling kl_async_complete / kl_async_cancel with the token it captured; Deadline =
\* kl_internal_async_sweep_deadlines firing on_deadline and its post-callback check; HupFire =
\* async_on_hangup / kl_internal_async_hup_sweep_run; ConnDeath = kl_internal_http_server_conn_release of a suspended
\* connection (kl_internal_async_cancel_detached); ServerFree = kl_http_server_free (kl_internal_async_cancel_all, then
\* the pool); FreeOp = the caller releasing the op storage; Accept = kl_internal_http_conn_acquire;
\* ForeignAdvance = kl_http_request_await_body / kl_http_request_send_response on a suspended
\* connection from a frame that is not the op's (a timer, a watcher), past request_handling_conn.
\*
\* Synchronization: everything runs on the single loop thread; each action is one loop-thread
\* callback, so actions are atomic. Worker threads only enqueue a done token; its done_fn is the
\* loop-thread DoneFn. An in-frame complete (dispatch_depth > 0) is part of the same atomic step.
\*
\* Identity (Guard): "token" is the shipped design: a terminal names its suspension (from) and is
\* accepted only if that suspension is the pending one; the check reads KEEL-owned slot state, never
\* the op. "terminal" is the earlier design (a flag in the op, cleared by every suspend: a stale call
\* after reuse is accepted, and the check reads op memory). "none" has no guard at all.
EXTENDS Naturals, FiniteSets

CONSTANTS Slots, MaxSusp, MaxGen, MaxRearm,
          Mode,              \* "CANCEL" | "RESET_ONLY" | "OFF"  (KlHttpServerConfig.suspended_hangup)
          HangupObservable,  \* a KL_EVENT_HANGUP watch, or a peekable socket for the sweep
          \* Caller behaviour. TRUE = the caller restricts itself; FALSE = anything the API allows.
          DoneFnChecksDead,  \* done_fn sees on_cancel's mark and does not call complete
          FreeAfterWork,     \* op storage freed only once every outstanding work item finished
          NoDoubleSuspend,   \* never suspend an op that is still pending
          DeadlineResolves,  \* on_deadline always completes or cancels (never nothing/re-arm/resuspend)
          ReuseOnlyAfterWork,\* reuse the op only once every earlier done_fn ran
          \* Implementation switches. The shipped code: Guard = "token", the rest TRUE.
          Guard,             \* "token" | "terminal" | "none"
          PendingCheck,      \* kl_async_suspend refuses a pending op
          SweepCancels,      \* the sweep cancels a suspension its on_deadline left unresolved
          SweepByIdentity,   \* ... judging "unresolved" by the suspension's generation, not the slot
          ReleaseCancelsOp,  \* conn_release cancels the suspended connection's op
          WritersRefuseSuspended, \* the request API's state writers refuse a suspended connection
          \* Environment.
          WorkMayBeLost,     \* a worker may never post its done (for progress)
          DeadlineAlways     \* every suspension arms a deadline (for progress)

NONE == 0
SuspIds == 1..MaxSusp

VARIABLES
  slot, sgen, slotOp,        \* per slot: "free"|"active"|"susp"; release generation; conn->async_op set
  opTerm, opConn, listCnt, opMem, cur,   \* the op: not pending; attached slot; list links; memory; bound suspension
  sSlot, sGen,               \* per suspension: its slot and that slot's generation at suspend
  resumed, cancelled, deadlined, sent, swc, rearm,   \* per-suspension effect counters (swc: sweep cancels)
  work, extra,               \* suspensions with a done_fn / an extra terminal source outstanding
  dead, dl, hup, watched, freed, err

vars == <<slot, sgen, slotOp, opTerm, opConn, listCnt, opMem, cur, sSlot, sGen, resumed, cancelled,
          deadlined, sent, swc, rearm, work, extra, dead, dl, hup, watched, freed, err>>

Init ==
  /\ slot = [i \in Slots |-> "free"] /\ sgen = [i \in Slots |-> 0] /\ slotOp = [i \in Slots |-> FALSE]
  /\ opTerm = TRUE /\ opConn = NONE /\ listCnt = 0 /\ opMem = "alive" /\ cur = 0
  /\ sSlot = [k \in SuspIds |-> NONE] /\ sGen = [k \in SuspIds |-> 0]
  /\ resumed = [k \in SuspIds |-> 0] /\ cancelled = [k \in SuspIds |-> 0]
  /\ deadlined = [k \in SuspIds |-> 0] /\ sent = [k \in SuspIds |-> 0]
  /\ swc = [k \in SuspIds |-> 0] /\ rearm = [k \in SuspIds |-> 0]
  /\ work = {} /\ extra = {} /\ dead = [k \in SuspIds |-> FALSE]
  /\ dl = [k \in SuspIds |-> FALSE] /\ hup = [k \in SuspIds |-> "none"]
  /\ watched = [k \in SuspIds |-> FALSE] /\ freed = FALSE /\ err = {}

Pending == ~opTerm
Dec(n) == IF n > 0 THEN n - 1 ELSE 0
Watch == Mode # "OFF" /\ HangupObservable

Accept(i) ==
  /\ ~freed /\ slot[i] = "free" /\ sgen[i] < MaxGen
  /\ slot' = [slot EXCEPT ![i] = "active"]
  /\ UNCHANGED <<sgen, slotOp, opTerm, opConn, listCnt, opMem, cur, sSlot, sGen, resumed, cancelled,
                 deadlined, sent, swc, rearm, work, extra, dead, dl, hup, watched, freed, err>>

Suspend(i) ==
  /\ ~freed /\ slot[i] = "active" /\ cur < MaxSusp /\ opMem = "alive"
  /\ NoDoubleSuspend => opTerm
  /\ PendingCheck => opTerm                  \* refused before any state changes (no step)
  /\ ReuseOnlyAfterWork => (work = {} /\ extra = {})
  /\ LET k == cur + 1 IN
     /\ cur' = k
     /\ slot' = [slot EXCEPT ![i] = "susp"] /\ slotOp' = [slotOp EXCEPT ![i] = TRUE]
     /\ opTerm' = FALSE /\ opConn' = i /\ listCnt' = listCnt + 1
     /\ sSlot' = [sSlot EXCEPT ![k] = i] /\ sGen' = [sGen EXCEPT ![k] = sgen[i]]
     /\ work' = work \cup {k} /\ extra' = extra \cup {k}
     /\ \E d \in (IF DeadlineAlways THEN {TRUE} ELSE BOOLEAN) : dl' = [dl EXCEPT ![k] = d]
     /\ watched' = [watched EXCEPT ![k] = Watch]
  /\ UNCHANGED <<sgen, opMem, resumed, cancelled, deadlined, sent, swc, rearm, dead, hup, freed, err>>

(* Is a terminal on behalf of suspension `from` accepted, and does checking it read op memory? *)
Accepted(from) == CASE Guard = "token"    -> from = cur /\ Pending /\ ~freed
                    [] Guard = "terminal" -> Pending
                    [] OTHER              -> TRUE
ReadsOp(from) == Guard # "token" \/ Accepted(from)

(* The resume effect on the pending suspension (cur), as primed values; isClose: on_resume ends it. *)
ResumeEff(from, isClose) ==
  LET c == opConn  k == cur IN
  /\ opTerm' = TRUE /\ listCnt' = Dec(listCnt)
  /\ resumed' = [resumed EXCEPT ![k] = @ + 1] /\ sent' = [sent EXCEPT ![k] = @ + 1]
  /\ err' = err \cup (IF c = NONE \/ slot[c] # "susp" \/ sgen[c] # sGen[k] THEN {"access_after_release"} ELSE {})
                \cup (IF from # k THEN {"stale_resume"} ELSE {})
                \cup (IF freed THEN {"server_use_after_free"} ELSE {})
  /\ IF c # NONE /\ isClose /\ slot[c] # "free"
       THEN /\ slot' = [slot EXCEPT ![c] = "free"] /\ sgen' = [sgen EXCEPT ![c] = @ + 1]
            /\ slotOp' = [slotOp EXCEPT ![c] = FALSE]
       ELSE /\ slot' = IF c # NONE /\ slot[c] = "susp" THEN [slot EXCEPT ![c] = "active"] ELSE slot
            /\ sgen' = sgen
            /\ slotOp' = IF c # NONE THEN [slotOp EXCEPT ![c] = FALSE] ELSE slotOp

(* The cancel effect on the pending suspension (cur): retire, on_cancel, optionally close. *)
CancelEff(from, closeConn) ==
  LET c == opConn  k == cur IN
  /\ opTerm' = TRUE /\ listCnt' = Dec(listCnt)
  /\ cancelled' = [cancelled EXCEPT ![k] = @ + 1] /\ dead' = [dead EXCEPT ![k] = TRUE]
  /\ err' = err \cup (IF c = NONE \/ sgen[c] # sGen[k] \/ slot[c] = "free" THEN {"access_after_release"} ELSE {})
                \cup (IF from # k THEN {"stale_cancel"} ELSE {})
  /\ IF closeConn /\ c # NONE /\ slot[c] # "free"
       THEN /\ slot' = [slot EXCEPT ![c] = "free"] /\ sgen' = [sgen EXCEPT ![c] = @ + 1]
            /\ slotOp' = [slotOp EXCEPT ![c] = FALSE]
       ELSE /\ slot' = slot /\ sgen' = sgen
            /\ slotOp' = IF c # NONE THEN [slotOp EXCEPT ![c] = FALSE] ELSE slotOp

(* kl_async_complete / kl_async_cancel called on behalf of suspension `from`. *)
Terminal(from, kind) ==
  IF ReadsOp(from) /\ opMem = "freed"
  THEN /\ err' = err \cup {"use_after_free"}
       /\ UNCHANGED <<slot, sgen, slotOp, opTerm, listCnt, resumed, cancelled, sent, dead>>
  ELSE IF ~Accepted(from)
  THEN /\ err' = err \cup {"rejected"}               \* ghost: a rejected (stale/duplicate) call
       /\ UNCHANGED <<slot, sgen, slotOp, opTerm, listCnt, resumed, cancelled, sent, dead>>
  ELSE IF kind = "complete"
  THEN \E isClose \in BOOLEAN : ResumeEff(from, isClose) /\ UNCHANGED <<cancelled, dead>>
  ELSE CancelEff(from, TRUE) /\ UNCHANGED <<resumed, sent>>

DoneFn(k) ==
  /\ k \in work
  /\ work' = work \ {k}
  /\ IF DoneFnChecksDead /\ dead[k]
       THEN UNCHANGED <<slot, sgen, slotOp, opTerm, listCnt, resumed, cancelled, sent, dead, err>>
       ELSE Terminal(k, "complete")
  /\ UNCHANGED <<opConn, opMem, cur, sSlot, sGen, deadlined, swc, rearm, extra, dl, hup, watched, freed>>

LoseWork(k) ==
  /\ WorkMayBeLost /\ k \in work /\ work' = work \ {k}
  /\ UNCHANGED <<slot, sgen, slotOp, opTerm, opConn, listCnt, opMem, cur, sSlot, sGen, resumed,
                 cancelled, deadlined, sent, swc, rearm, extra, dead, dl, hup, watched, freed, err>>

(* A second source for the same suspension (a timer, a wakeup, a duplicate call): complete or cancel. *)
ExtraTerminal(k) ==
  /\ k \in extra
  /\ extra' = extra \ {k}
  /\ \E kind \in {"complete", "cancel"} :
       IF DoneFnChecksDead /\ dead[k]
         THEN UNCHANGED <<slot, sgen, slotOp, opTerm, listCnt, resumed, cancelled, sent, dead, err>>
         ELSE Terminal(k, kind)
  /\ UNCHANGED <<opConn, opMem, cur, sSlot, sGen, deadlined, swc, rearm, work, dl, hup, watched, freed>>

LoseExtra(k) ==
  /\ k \in extra /\ extra' = extra \ {k}
  /\ UNCHANGED <<slot, sgen, slotOp, opTerm, opConn, listCnt, opMem, cur, sSlot, sGen, resumed,
                 cancelled, deadlined, sent, swc, rearm, work, dead, dl, hup, watched, freed, err>>

(* kl_internal_async_sweep_deadlines: on_deadline fires once for the pending suspension k, then the sweep
 * checks k. The callback completes, cancels, does nothing, re-arms, or completes with an on_resume
 * that suspends the same slot again at once (with this op: the handler awaits more work). *)
DlChoices(k) ==
  IF DeadlineResolves THEN {"complete", "cancel"}
  ELSE {"complete", "cancel", "nothing"}
       \cup (IF rearm[k] < MaxRearm THEN {"rearm"} ELSE {})
       \cup (IF cur < MaxSusp THEN {"resuspend"} ELSE {})

Deadline ==
  LET k == cur  c == opConn IN
  /\ k # 0 /\ ~freed /\ dl[k] /\ Pending /\ opMem = "alive"
  /\ deadlined' = [deadlined EXCEPT ![k] = @ + 1]
  /\ \E ch \in DlChoices(k) :
     CASE ch = "complete" ->
            /\ \E isClose \in BOOLEAN : ResumeEff(k, isClose)
            /\ dl' = [dl EXCEPT ![k] = FALSE]
            /\ UNCHANGED <<opConn, cur, sSlot, sGen, cancelled, dead, swc, rearm, work, extra, watched>>
       [] ch = "cancel" ->
            /\ CancelEff(k, TRUE) /\ dl' = [dl EXCEPT ![k] = FALSE]
            /\ UNCHANGED <<opConn, cur, sSlot, sGen, resumed, sent, swc, rearm, work, extra, watched>>
       [] ch = "rearm" ->
            /\ rearm' = [rearm EXCEPT ![k] = @ + 1]
            /\ UNCHANGED <<slot, sgen, slotOp, opTerm, opConn, listCnt, cur, sSlot, sGen, resumed,
                           cancelled, sent, swc, work, extra, dead, dl, watched, err>>
       [] ch = "nothing" ->
            IF SweepCancels
              THEN /\ CancelEff(k, TRUE) /\ swc' = [swc EXCEPT ![k] = @ + 1]
                   /\ dl' = [dl EXCEPT ![k] = FALSE]
                   /\ UNCHANGED <<opConn, cur, sSlot, sGen, resumed, sent, rearm, work, extra, watched>>
              ELSE /\ dl' = [dl EXCEPT ![k] = FALSE]
                   /\ UNCHANGED <<slot, sgen, slotOp, opTerm, opConn, listCnt, cur, sSlot, sGen,
                                  resumed, cancelled, sent, swc, rearm, work, extra, dead, watched, err>>
       [] OTHER ->   \* "resuspend": k resumed, k+1 suspended on the same slot
            LET n == k + 1 IN
            /\ resumed' = [resumed EXCEPT ![k] = @ + 1]
            /\ cur' = n /\ opConn' = c /\ listCnt' = listCnt
            /\ sSlot' = [sSlot EXCEPT ![n] = c] /\ sGen' = [sGen EXCEPT ![n] = sgen[c]]
            /\ work' = work \cup {n} /\ extra' = extra \cup {n}
            /\ watched' = [watched EXCEPT ![k] = FALSE, ![n] = Watch]
            /\ \E d \in (IF DeadlineAlways THEN {TRUE} ELSE BOOLEAN) :
                 dl' = [dl EXCEPT ![k] = FALSE, ![n] = d]
            /\ UNCHANGED <<sent, rearm, err>>
            /\ IF SweepCancels /\ ~SweepByIdentity
                 THEN \* the check sees the slot still suspended and cancels the NEW suspension
                      /\ opTerm' = TRUE
                      /\ cancelled' = [cancelled EXCEPT ![n] = @ + 1] /\ dead' = [dead EXCEPT ![n] = TRUE]
                      /\ swc' = [swc EXCEPT ![n] = @ + 1]
                      /\ slot' = [slot EXCEPT ![c] = "free"] /\ slotOp' = [slotOp EXCEPT ![c] = FALSE]
                      /\ sgen' = [sgen EXCEPT ![c] = @ + 1]
                 ELSE /\ opTerm' = FALSE
                      /\ UNCHANGED <<cancelled, dead, swc, slot, slotOp, sgen>>
  /\ UNCHANGED <<opMem, hup, freed>>

ClientHangup ==
  LET k == cur IN
  /\ k # 0 /\ hup[k] = "none" /\ sSlot[k] # NONE /\ slot[sSlot[k]] = "susp"
  /\ \E h \in {"fin", "rst"} : hup' = [hup EXCEPT ![k] = h]
  /\ UNCHANGED <<slot, sgen, slotOp, opTerm, opConn, listCnt, opMem, cur, sSlot, sGen, resumed,
                 cancelled, deadlined, sent, swc, rearm, work, extra, dead, dl, watched, freed, err>>

HupFire ==
  LET k == cur IN
  /\ k # 0 /\ ~freed /\ watched[k] /\ hup[k] # "none" /\ Pending
  /\ watched' = [watched EXCEPT ![k] = FALSE]
  /\ IF Mode = "RESET_ONLY" /\ hup[k] = "fin"
       THEN UNCHANGED <<slot, sgen, slotOp, opTerm, listCnt, cancelled, dead, err>>
       ELSE CancelEff(k, TRUE)
  /\ UNCHANGED <<opConn, opMem, cur, sSlot, sGen, resumed, deadlined, sent, swc, rearm, work, extra,
                 dl, hup, freed>>

ConnDeath(i) ==
  /\ ~freed /\ slot[i] = "susp"
  /\ IF ReleaseCancelsOp /\ slotOp[i] /\ Pending /\ opConn = i
       THEN CancelEff(cur, TRUE)
       ELSE /\ slot' = [slot EXCEPT ![i] = "free"] /\ sgen' = [sgen EXCEPT ![i] = @ + 1]
            /\ slotOp' = [slotOp EXCEPT ![i] = FALSE]
            /\ UNCHANGED <<opTerm, listCnt, cancelled, dead, err>>
  /\ UNCHANGED <<opConn, opMem, cur, sSlot, sGen, resumed, deadlined, sent, swc, rearm, work, extra,
                 dl, hup, watched, freed>>

(* A request-API state writer (kl_http_request_await_body / kl_http_request_send_response) called on
 * a suspended connection from outside the op's terminal callback. Shipped: request_handling_conn
 * refuses SUSPENDED, so the call changes nothing (no step), and kl_http_request_resume_body acts
 * only in READING_BODY, so it does no I/O there either. Without the refusal the connection leaves
 * SUSPENDED (reading the body, or sending) with its op still pending; "active" abstracts both. A
 * writer called from on_resume runs after kl_async_complete retired the op and set PROCESSING: that
 * is the resume's own effect (ResumeEff), not this action. *)
ForeignAdvance(i) ==
  /\ ~WritersRefuseSuspended
  /\ ~freed /\ slot[i] = "susp"
  /\ slot' = [slot EXCEPT ![i] = "active"]
  /\ UNCHANGED <<sgen, slotOp, opTerm, opConn, listCnt, opMem, cur, sSlot, sGen, resumed, cancelled,
                 deadlined, sent, swc, rearm, work, extra, dead, dl, hup, watched, freed, err>>

ServerFree ==
  /\ ~freed
  /\ freed' = TRUE
  /\ IF listCnt > 0 /\ Pending
       THEN /\ opTerm' = TRUE /\ listCnt' = 0
            /\ cancelled' = [cancelled EXCEPT ![cur] = @ + 1] /\ dead' = [dead EXCEPT ![cur] = TRUE]
       ELSE UNCHANGED <<opTerm, listCnt, cancelled, dead>>
  /\ slot' = [i \in Slots |-> "free"] /\ slotOp' = [i \in Slots |-> FALSE]
  /\ UNCHANGED <<sgen, opConn, opMem, cur, sSlot, sGen, resumed, deadlined, sent, swc, rearm, work,
                 extra, dl, hup, watched, err>>

(* The caller frees the op storage: never while it is pending (the storage contract). *)
FreeOp ==
  /\ opMem = "alive" /\ opTerm /\ cur # 0
  /\ FreeAfterWork => (work = {} /\ extra = {})
  /\ opMem' = "freed"
  /\ UNCHANGED <<slot, sgen, slotOp, opTerm, opConn, listCnt, cur, sSlot, sGen, resumed, cancelled,
                 deadlined, sent, swc, rearm, work, extra, dead, dl, hup, watched, freed, err>>

Next ==
  \/ \E i \in Slots : Accept(i) \/ Suspend(i) \/ ConnDeath(i) \/ ForeignAdvance(i)
  \/ \E k \in SuspIds : DoneFn(k) \/ LoseWork(k) \/ ExtraTerminal(k) \/ LoseExtra(k)
  \/ Deadline \/ ClientHangup \/ HupFire \/ ServerFree \/ FreeOp

Spec == Init /\ [][Next]_vars

Fair == /\ \A k \in SuspIds : WF_vars(DoneFn(k))
        /\ WF_vars(Deadline) /\ WF_vars(HupFire)
FairSpec == Spec /\ Fair

------------------------------------------------------------------------------
TypeOK == listCnt \in 0..MaxSusp /\ opMem \in {"alive", "freed"} /\ cur \in 0..MaxSusp

ExactlyOneTerminalAtMost == \A k \in SuspIds : resumed[k] + cancelled[k] <= 1
SentAtMostOnce           == \A k \in SuspIds : sent[k] <= 1 /\ (cancelled[k] = 1 => sent[k] = 0)
DeadlineBounded          == \A k \in SuspIds : deadlined[k] <= 1 + MaxRearm
NoAccessAfterRelease     == "access_after_release" \notin err
(* No terminal acts on a suspension other than the one it was issued for. *)
NoStaleResume            == "stale_resume" \notin err /\ "stale_cancel" \notin err
NoUseAfterFree           == "use_after_free" \notin err /\ "server_use_after_free" \notin err
ListSound                == listCnt <= 1
NoOrphanSuspended        == \A i \in Slots : slot[i] = "susp" => (slotOp[i] /\ opConn = i /\ Pending)
(* A pending suspension owns its connection's request lifecycle: until its terminal, nothing else
 * moves the slot out of SUSPENDED (the converse of NoOrphanSuspended). *)
PendingOwnsLifecycle     == (Pending /\ opConn # NONE) => slot[opConn] = "susp"
(* The sweep cancels only a suspension whose own deadline fired. *)
SweepCancelsOnlyItsOwn   == \A k \in SuspIds : swc[k] > 0 => deadlined[k] > 0

Progress == \A k \in SuspIds : (cur = k /\ Pending) ~> (resumed[k] + cancelled[k] = 1 \/ freed)

(* Reachability witnesses: each is EXPECTED to be violated (the state exists). *)
W_Rejected      == "rejected" \notin err                                   \* a stale/duplicate call is refused
W_StaleAfterReuse == ~("rejected" \in err /\ cur >= 2 /\ Pending)    \* refused while a later one is pending
W_SweepCancel   == \A k \in SuspIds : swc[k] = 0                            \* an unresolved deadline is cancelled
W_Resuspend     == ~(\E k \in SuspIds : k < cur /\ resumed[k] = 1 /\ deadlined[k] = 1 /\ Pending /\ sSlot[k] = sSlot[cur])
W_FreeEarly     == ~(opMem = "freed" /\ work # {})                          \* op freed while work is outstanding
W_HupCancel     == ~(\E k \in SuspIds : cancelled[k] = 1 /\ hup[k] # "none" /\ ~watched[k] /\ ~freed)
W_FinKept       == ~(\E k \in SuspIds : cur = k /\ hup[k] = "fin" /\ ~watched[k] /\ Pending)
W_SlotReused    == ~(\E i \in Slots : sgen[i] >= 2 /\ slot[i] = "susp")
=============================================================================
