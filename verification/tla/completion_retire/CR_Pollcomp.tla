------------------------------ MODULE CR_Pollcomp ------------------------------
\* The pollcomp backend's retirement, and its refinement of CompletionCore. pollcomp is a portable
\* completion double over poll(): a posted op is a user-space record; the drain polls its descriptor
\* and does the I/O itself, inside the loop's step (pc_complete), or, for an op marked cancelled,
\* emits an error completion without any I/O (pc_emit_abort). The provider (poll) never holds an op's
\* storage between steps: nothing is ever provider-accessible, and the close frees every op at once.
\*
\* Models:
\*   src/event_pollcomp.c: kl_internal_pollcomp_ev_close pc_comp_cancel pc_comp_cancel_dgram pc_comp_drain pc_emit_abort pc_complete pc_shutdown_accepts pc_op_free aborted
\*   src/completion_dispatch.c: kl_internal_comp_drain kl_internal_comp_cancel kl_internal_comp_cancel_dgram kl_internal_comp_shutdown_accepts_raw
\* End of models.
\*
\* Action map (src/event_pollcomp.c at 26a31684, unchanged since 9f64a984; since 28591cc7 only
\* KL_STATIC_ASSERT_ALLOC_ALIGN lines were appended at its end):
\*   Post        pc_comp_post_recv :260, _send :276 (_sendfile :297), _accept :321, _dgram_recv :338,
\*               _connect :433: an op linked in st->ops (kst "user")
\*   ReapRun     pc_comp_drain :727 -> pc_complete :524 on a ready descriptor (the provider's
\*               progress: poll reports it); a partial send stays pending
\*   AbortEmit   pc_comp_drain's abort pass first (:731-740) -> pc_emit_abort :491
\*   Cancel      pc_comp_cancel :472: a connect is unlinked and freed at once; any other op is marked
\*               aborted
\*   WatcherDel  kl_watcher_del (event_ctx.c) on a connect's watcher while the connect is posted:
\*               Cancel's effects (the connect freed) unless already cancelled, then the watcher
\*               freed; DelNoCancel: the delete without the cancel
\*   ShutdownAccepts pc_shutdown_accepts :870 marks every accept aborted
\*   CloseBegin  kl_internal_pollcomp_ev_close :183: every op (and its token reference) freed in one step
\*
\* Core mapping: acc is FALSE throughout (the I/O runs inside the drain's step); exposed is FALSE;
\* cack = the synchronous cancel returned; ocomp = pc_complete delivered its result. A cancelled op
\* is retired as work the provider never held (RetireOnTermination's second case).
EXTENDS CR_Common

CONSTANTS
  Stall     \* poll never reports a descriptor ready

Init == CommonInit

Post(o) ==
  /\ PostAllowed(o) /\ kst[o] = "none" /\ trk[o] = "no"
  /\ K(o) # "watch"                       \* pollcomp watches are a level-triggered list, not ops
  /\ kst' = [kst EXCEPT ![o] = "user"]
  /\ PostCommon(o)
  /\ UNCHANGED <<neut, inval, abort, kill, csq, ccq>> /\ UNCHANGED <<pv, gv, tv>>
  /\ UNCHANGED <<exposed, ocomp, creqg, selfq>>

(* pc_complete on a ready descriptor: the I/O happens here, in the loop's step. A partial send stays
   pending (the same op, its next part). *)
ReapRun(o) ==
  /\ ~Stall /\ lp = "run" /\ trk[o] = "yes" /\ kst[o] = "user" /\ ~abort[o]
  /\ LET partial == K(o) = "send" /\ parts[o] < MaxParts
         use     == UseMark(o)
     IN \/ /\ partial
           /\ parts' = [parts EXCEPT ![o] = @ + 1]
           /\ oev' = [oev EXCEPT ![o] = @ \cup use]
           /\ UNCHANGED <<kst, trk, rec, nret, how, holds, wdead>> /\ UNCHANGED lv
           /\ UNCHANGED <<ev, ocomp, rocc>>
        \/ /\ kst' = [kst EXCEPT ![o] = "gone"]
           /\ ocomp' = [ocomp EXCEPT ![o] = TRUE]
           /\ LET h == IF squiesce /\ K(o) # "acc" THEN "drop" ELSE "emit" IN
              /\ Retire({o}, h, "done", "freed", TRUE, 1)
              /\ oev' = [oev EXCEPT ![o] = @ \cup use
                                             \cup (IF h = "emit" /\ o \in ConnOps /\ Gen(o) = 1 /\ crel
                                                   THEN {"sdisp"} ELSE {})]
              \* a connect's result delivered to the watcher deleted under it (DelNoCancel only)
              /\ ev' = ev \cup (IF h = "emit" /\ K(o) = "conn" /\ wdead[o] THEN {"dispDeadWatcher"} ELSE {})
           /\ UNCHANGED <<parts, wdead>>
  /\ UNCHANGED <<neut, inval, abort, kill, csq, ccq>> /\ UNCHANGED owner
  /\ UNCHANGED pv /\ UNCHANGED <<child, intf, stale>> /\ UNCHANGED tv
  /\ UNCHANGED <<exposed, creqg, raddr, selfq>>

(* The drain's abort pass: an op marked cancelled is emitted as an error completion (ok = 0) with no
   I/O, and freed; it never reached the provider. *)
AbortEmit(o) ==
  /\ lp = "run" /\ trk[o] = "yes" /\ kst[o] = "user" /\ abort[o]
  /\ kst' = [kst EXCEPT ![o] = "gone"]
  /\ LET h == IF squiesce /\ K(o) # "acc" THEN "drop" ELSE "emit" IN
     \* RetireNoUnlink: the abort pass frees the op without unlinking it from st->ops
     /\ Retire({o}, h, IF Bug = "RetireNoUnlink" THEN "yes" ELSE "done", "freed", TRUE, 1)
     /\ oev' = [oev EXCEPT ![o] = @ \cup (IF h = "emit" /\ o \in ConnOps /\ Gen(o) = 1 /\ crel
                                          THEN {"sdisp"} ELSE {})]
  /\ UNCHANGED <<neut, inval, abort, kill, csq, ccq>> /\ UNCHANGED <<parts, wdead, owner>>
  /\ UNCHANGED pv /\ UNCHANGED <<child, intf, stale, ev>> /\ UNCHANGED tv
  /\ UNCHANGED <<exposed, ocomp, creqg, raddr, selfq>>

CancelEffects(o) ==
  /\ abort' = [abort EXCEPT ![o] = TRUE]
  /\ creqg' = [creqg EXCEPT ![o] = TRUE]
  /\ cans' = [cans EXCEPT ![o] = "ack"]
  /\ IF K(o) = "conn"
       THEN /\ kst' = [kst EXCEPT ![o] = "gone"]          \* a connect is dropped at once
            /\ Retire({o}, "drop", "done", "freed", TRUE, 1)
            /\ ev' = ev \cup {"pcConnDrop"}
       ELSE /\ UNCHANGED <<kst, trk, rec, nret, how, holds, rocc>>
            /\ UNCHANGED <<lref, finals, cbuf, tgen, otok, ev>>
  /\ UNCHANGED <<neut, inval, kill, csq, ccq>> /\ UNCHANGED <<parts, owner>>
  /\ UNCHANGED pv /\ UNCHANGED <<child, intf, stale, oev>>
  /\ UNCHANGED <<tdown, cqd, freeing, ctd, ccl, crel>>
  /\ UNCHANGED <<exposed, ocomp, raddr, selfq>>

Cancel(o) ==
  /\ lp \in {"run", "prefree"} /\ trk[o] = "yes" /\ ~abort[o]
  /\ CancelEffects(o)
  /\ UNCHANGED wdead

(* kl_watcher_del on the watcher a connect was posted with, while the connect is posted (still in
   st->ops, its watcher still marked connect_posted). The delete cancels it first unless already
   cancelled (Cancel's effects: the connect unlinked and freed), then frees the watcher.
   DelNoCancel: the delete without the cancel; the connect then completes on a later drain. *)
WatcherDel(o) ==
  /\ K(o) = "conn" /\ lp \in {"run", "prefree"} /\ trk[o] = "yes" /\ ~wdead[o]
  /\ wdead' = [wdead EXCEPT ![o] = TRUE]
  /\ IF ~abort[o] /\ Bug # "DelNoCancel"
       THEN CancelEffects(o)
       ELSE /\ UNCHANGED kv /\ UNCHANGED <<trk, rec, nret, how, parts, holds>>
            /\ UNCHANGED <<lv, pv, gv, tv, xv>>

(* An owner tearing objects down after the teardown hook closes a descriptor whose op is still
   pending: only the free follows. *)
FdInvalidate(o) ==
  /\ lp \in {"run", "prefree"} /\ trk[o] = "yes" /\ ~inval[o] /\ kst[o] = "user" /\ tdown
  /\ inval' = [inval EXCEPT ![o] = TRUE] /\ lp' = "prefree"
  /\ UNCHANGED <<kst, neut, abort, kill, csq, ccq>> /\ UNCHANGED <<uv, lv>>
  /\ UNCHANGED <<prep, past, quiescing, squiesce, pool>> /\ UNCHANGED <<gv, tv, xv>>

ShutdownAccepts ==
  /\ lp = "run" /\ ~squiesce /\ Server /\ freeing /\ tdown
  /\ squiesce' = TRUE
  /\ LET A == {o \in Tracked : K(o) = "acc"} IN
     /\ abort' = [o \in Ops |-> IF o \in A THEN TRUE ELSE abort[o]]
     /\ creqg' = [o \in Ops |-> IF o \in A THEN TRUE ELSE creqg[o]]
  /\ UNCHANGED <<kst, neut, inval, kill, csq, ccq>> /\ UNCHANGED <<uv, lv>>
  /\ UNCHANGED <<lp, prep, past, quiescing, pool>> /\ UNCHANGED <<gv, tv>>
  /\ UNCHANGED <<exposed, ocomp, raddr, rocc, selfq>>

QuiesceEnd ==
  /\ lp = "run" /\ squiesce
  /\ ~\E o \in Tracked : K(o) = "acc"
  /\ lp' = "prefree"
  /\ UNCHANGED <<kv, uv, lv>> /\ UNCHANGED <<prep, past, quiescing, squiesce, pool>>
  /\ UNCHANGED <<gv, tv, xv>>

(* kl_internal_pollcomp_ev_close frees its user-space ops in one step (no provider holds them). *)
CloseBegin ==
  /\ lp \in {"run", "prefree"} /\ tdown
  /\ Retire(Tracked, "free", "done", "freed", TRUE, 1)
  /\ lp' = "closed"
  /\ UNCHANGED kv /\ UNCHANGED <<parts, wdead, owner>>
  /\ UNCHANGED <<prep, past, quiescing, squiesce, pool>> /\ UNCHANGED <<gv, tv>>
  /\ UNCHANGED <<exposed, ocomp, creqg, raddr, selfq>>

OpStep(o) == Post(o) \/ ReapRun(o) \/ AbortEmit(o) \/ Cancel(o) \/ WatcherDel(o) \/ FdInvalidate(o)

Next ==
  \/ \E o \in Ops : OpStep(o)
  \/ CommonStep
  \/ ShutdownAccepts \/ QuiesceEnd \/ CloseBegin

Spec == Init /\ [][Next]_vars

(* ------------------------------------------------------------- fairness ------------- *)
\* The drain runs and, for an op not cancelled, poll eventually reports its descriptor ready (the
\* provider's progress); the abort pass needs no provider at all.
ReadyFair == \A o \in Ops : WF_vars(ReapRun(o))
AbortFair == \A o \in Ops : WF_vars(AbortEmit(o))
FairSpec    == Spec /\ ReadyFair /\ AbortFair    \* L1, L3
FairRunSpec == Spec /\ AbortFair                 \* L2: no provider progress needed
\* poll never reports a descriptor ready: only the abort pass.
NoReadySpec == Spec /\ AbortFair

(* ------------------------------------------------------------- core mapping --------- *)

C == INSTANCE CompletionCore WITH
  Ops <- Ops, Retainable <- {}, RefOps <- DRecv,
  posted <- [o \in Ops |-> trk[o] # "no"], exposed <- exposed, acc <- [o \in Ops |-> FALSE],
  creq <- creqg, cack <- [o \in Ops |-> cans[o] # "none"], ocomp <- ocomp, nret <- nret,
  kept <- [o \in Ops |-> trk[o] = "kept"], recl <- [o \in Ops |-> rec[o] = "freed"],
  cfree <- [o \in Ops |-> o \in CallerBuf /\ cbuf[o] = "freed"], href <- holds,
  rid <- [o \in Ops |-> RID(o)], tid <- [o \in Ops |-> TID(o)],
  uar <- [o \in Ops |-> "uar" \in oev[o]], sdisp <- [o \in Ops |-> "sdisp" \in oev[o]],
  renew <- [o \in Ops |-> "renew" \in oev[o]],
  closing <- lp \in {"closing", "closed"}, closed <- lp = "closed",
  dac <- "dispAfterClose" \in ev, sexec <- stale, intf <- intf

CoreRefinement == C!Spec

(* ----------------------------------------------------------------- properties ------- *)

TypeOK ==
  /\ TypeCommon
  /\ kst \in [Ops -> {"none", "user", "gone"}]

RetireAtMostOnce         == C!RetireAtMostOnce
RetireOnTermination      == C!RetireOnTermination
NoReclaimWhileAccessible == C!NoReclaimWhileAccessible
AckWithoutRetirement     == C!AckWithoutRetirement
NoUseAfterReclaim        == C!NoUseAfterReclaim
NoStaleDispatch          == C!NoStaleDispatch
RetentionNotRetirement   == C!RetentionNotRetirement
IdentityAcrossReuse      == C!IdentityAcrossReuse
CancelNoRenewal          == C!CancelNoRenewal
NoDispatchAfterClose     == C!NoDispatchAfterClose
QueuedStayInert          == C!QueuedStayInert
ChildNoInterference      == C!ChildNoInterference
ClosedOutcome            == C!ClosedOutcome

Requested(o) == abort[o]
Retired(o)   == nret[o] >= 1

\* L1: a pending op is completed and retired once the provider reports it ready (a partial send's
\* next part included), unless it is cancelled (L2) or the loop stops running.
CompletedRetires ==
  \A o \in Ops : (trk[o] = "yes" /\ ~abort[o]) ~> (Retired(o) \/ abort[o] \/ lp # "run")
\* L2
CancelledRetires == \A o \in Ops : (Requested(o) /\ trk[o] = "yes") ~> (Retired(o) \/ lp # "run")
\* L3 (vacuous here: the close is one step; stated so the three backends say the same thing)
CloseEnds == (lp = "closing") ~> (lp = "closed")

\* pollcomp's close is one step (kl_internal_pollcomp_ev_close frees every op at once): it never waits.
\* This invariant replaces a CloseEnds check, which would hold vacuously here.
PcCloseOneStep == lp # "closing"

(* ------------------------------------------------------------------ witnesses ------- *)
W_PcConnectDropped == "pcConnDrop" \notin ev
\* A cancelled op is retired as work the provider never held: no completion was needed.
W_RetiredUnexposed == ~\E o \in Ops : abort[o] /\ nret[o] = 1 /\ ~ocomp[o] /\ K(o) # "conn"
=============================================================================
