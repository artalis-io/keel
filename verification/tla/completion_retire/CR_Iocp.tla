-------------------------------- MODULE CR_Iocp --------------------------------
\* The IOCP backend's retirement, and its refinement of CompletionCore. The OS is a separate actor:
\* an issued overlapped op is the kernel's until its packet is dequeued (Complete puts the packet on
\* the port); a watch probe on a reused handle value may post its packet to another loop's port
\* (Foreign). Every user-space step runs on the loop thread, one at a time.
\*
\* Models:
\*   src/event_iocp.c: kl_event_close_builtin iocp_quiesce_port_for_close iocp_only_probes_left KL_IOCP_QUIESCE_STALL_MS quiescing iocp_shutdown_accepts iocp_comp_drain iocp_comp_cancel send_cancelled iocp_comp_cancel_dgram iocp_op_register iocp_op_owned iocp_op_free iocp_pipe_issue iocp_pipe_complete kl_internal_comp_pipe_cancel pipe_err pipe_cancelled PostQueuedCompletionStatus iocp_connect_untrack iocp_accept_untrack watch_rearm watcher_removed
\*   src/completion_dispatch.c: kl_internal_comp_drain kl_internal_comp_cancel kl_internal_comp_cancel_dgram kl_internal_comp_shutdown_accepts_raw
\* End of models.
\*
\* Action map (src/event_iocp.c at 26a31684, unchanged since 9f64a984; since 28591cc7 only
\* KL_STATIC_ASSERT_ALLOC_ALIGN lines were appended at its end):
\*   Post            iocp_comp_post_recv :814, _send :838 (_sendfile :972), _accept :867,
\*                   _dgram_recv :1065, _connect :1352, a probe's arm; all registered by
\*                   iocp_op_register :760. A pipe op (kl_internal_comp_pipe_post) is issued by
\*                   iocp_pipe_issue :1192, which queues its own packet when the OS fails the issue
\*                   at once (pipe_err; PostQueuedCompletionStatus :1211): SelfQueue
\*   Complete        the OS ends the op and queues its packet on this port (K8)
\*   Foreign         a probe on a reused handle value: its packet goes to another loop's port
\*   ReapRun         iocp_comp_drain :1594 (pipes: iocp_pipe_complete :1217); a partial send re-posts
\*                   unless send_cancelled or quiescing; the quiescing drop set
\*   Cancel          iocp_comp_cancel :1487 (send_cancelled :1497, then CancelIoEx(fd, NULL), whose
\*                   result is not used) / iocp_comp_cancel_dgram / kl_internal_comp_pipe_cancel :1308
\*   WatcherDel      kl_watcher_del (event_ctx.c) on a connect's watcher while the connect is
\*                   posted: Cancel's effects (watcher_removed, CancelIoEx) unless already
\*                   cancelled, then the watcher freed; DelNoCancel: the delete without the cancel
\*   ShutdownAccepts iocp_shutdown_accepts :2008 (quiescing; the listen socket closed first cancels
\*                   the AcceptEx); QuiesceEnd kl_internal_http_comp_quiesce_accepts returning
\*   CloseBegin      kl_event_close_builtin :691 -> iocp_quiesce_port_for_close :1936
\*   Prep            the re-arm-waiting probes freed (:1943-1952), CancelIoEx every registered op (:1953)
\*   CloseReap       a dequeued packet of this loop's op: freed after its dequeue (:1983-1997); any
\*                   dequeue restarts the stall budget (:1981); ForeignReset another loop's packet
\*   Tick            the stall budget KL_IOCP_QUIESCE_STALL_MS :1915 passes without a dequeue
\*   CloseRelease    nothing registered; CloseRetain the budget passed and only probes are left
\*                   (iocp_only_probes_left :1930, :1976): their records retained (leaked)
\*
\* Core mapping: acc = an issued op, a probe whose packet went to another port (that port's drain
\* reads the record), or a packet on this port not yet dequeued; cack = CancelIoEx returned (the code
\* does not consult its answer); ocomp = its own packet dequeued (a self-queued one included).
EXTENDS CR_Common

CONSTANTS
  Stall     \* the OS never ends an op and queues nothing: no packet ever arrives

\* #563 (main): a cancelled IOCP send is never re-posted. Bug = "IocpNoSendCancelled" removes it.
IocpSendMark == Bug # "IocpNoSendCancelled"
\* IOCP retains only a watch probe (iocp_only_probes_left).
MayRetain(o) == K(o) = "watch"

Init == CommonInit

Result(o) == IF kill[o] THEN "ecanceled" ELSE "normal"
Res(o) == IF kst[o] \in {"cqe", "gone", "lost"} THEN Result(o) ELSE "none"

Post(o) ==
  /\ PostAllowed(o) /\ kst[o] = "none"
  /\ \/ trk[o] = "no"
     \/ K(o) = "watch" /\ trk[o] = "yes" /\ parts[o] < MaxParts /\ ~quiescing   \* re-arm
  /\ \E sq \in (IF Pipe /\ trk[o] = "no" THEN BOOLEAN ELSE {FALSE}) :
       \* SelfQueue: the OS failed the pipe issue at once; the post queued the packet itself
       /\ kst' = [kst EXCEPT ![o] = IF sq THEN "cqe" ELSE "run"]
       /\ selfq' = [selfq EXCEPT ![o] = sq]
  /\ exposed' = [exposed EXCEPT ![o] = TRUE]
  /\ PostCommon(o)
  /\ UNCHANGED <<neut, inval, abort, kill, csq, ccq>> /\ UNCHANGED <<pv, gv, tv>>
  /\ UNCHANGED <<ocomp, creqg>>

Complete(o) ==
  /\ ~Stall /\ kst[o] = "run"
  /\ kst' = [kst EXCEPT ![o] = "cqe"]
  /\ oev' = [oev EXCEPT ![o] = @ \cup UseMark(o)]
  /\ UNCHANGED <<neut, inval, abort, kill, csq, ccq>> /\ UNCHANGED <<uv, lv, pv>>
  /\ UNCHANGED <<child, intf, stale, ev>> /\ UNCHANGED tv /\ UNCHANGED xv

Foreign(o) ==   \* a probe on a reused handle value: its packet goes to another port (K8)
  /\ ~Stall /\ K(o) = "watch" /\ kst[o] = "run"
  /\ kst' = [kst EXCEPT ![o] = "lost"]
  /\ UNCHANGED <<neut, inval, abort, kill, csq, ccq>> /\ UNCHANGED <<uv, lv, pv, gv, tv, xv>>

ReapRun(o) ==
  /\ lp = "run" \/ (Bug = "DrainInClose" /\ lp = "closing")
  /\ trk[o] = "yes" /\ rec[o] = "live" /\ kst[o] = "cqe"
  \* CancelIoEx(fd, NULL) aborts nothing once a part-way packet is queued; since #563 the cancel
  \* marks every registered send on the socket (send_cancelled) and the drain ends a marked,
  \* incomplete send as a failed write instead of re-posting it.
  /\ LET reposts  == ~abort[o] \/ ~IocpSendMark
         partial  == K(o) = "send" /\ reposts /\ parts[o] < MaxParts /\ ~quiescing /\ Res(o) = "normal"
         dropKind == quiescing /\ K(o) \in {"send", "drecv", "watch"}
         connDrop == K(o) = "conn" /\ abort[o]
         idle     == K(o) = "watch" /\ ~dropKind
     IN \/ /\ partial
           /\ kst' = [kst EXCEPT ![o] = "run"]
           /\ parts' = [parts EXCEPT ![o] = @ + 1]
           /\ oev' = [oev EXCEPT ![o] = @ \cup (IF abort[o] THEN {"renew"} ELSE {})]
           /\ UNCHANGED <<trk, rec, nret, how, holds, wdead>> /\ UNCHANGED lv
           /\ UNCHANGED <<ev, ocomp, rocc>>
        \/ /\ idle                                  \* a probe fired: event, waiting for its re-arm
           /\ kst' = [kst EXCEPT ![o] = "none"]
           /\ ocomp' = [ocomp EXCEPT ![o] = TRUE]
           /\ UNCHANGED uv /\ UNCHANGED lv /\ UNCHANGED <<ev, oev, rocc>>
        \/ /\ ~idle
           /\ kst' = [kst EXCEPT ![o] = "gone"]
           /\ ocomp' = [ocomp EXCEPT ![o] = TRUE]
           /\ LET disp == ~dropKind /\ ~(connDrop /\ Bug # "ConnAbortDispatched")
                  h    == IF disp /\ ~(squiesce /\ K(o) # "acc") THEN "emit" ELSE "drop"
              IN /\ Retire({o}, h, "done", "freed", TRUE, 1)
                 /\ ev' = ev \cup (IF h = "emit" /\ K(o) = "conn" /\ wdead[o] THEN {"dispDeadWatcher"} ELSE {})
                             \cup (IF dropKind /\ K(o) # "watch" THEN {"iocpDrop"} ELSE {})
                             \cup (IF h = "emit" /\ lp # "run" THEN {"dispAfterClose"} ELSE {})
                 /\ oev' = [oev EXCEPT ![o] = @ \cup (IF h = "emit" /\ o \in ConnOps /\ Gen(o) = 1 /\ crel
                                                       THEN {"sdisp"} ELSE {})]
           /\ UNCHANGED <<parts, wdead>>
  /\ UNCHANGED <<neut, inval, abort, kill, csq, ccq>> /\ UNCHANGED <<owner>>
  /\ UNCHANGED <<pv>> /\ UNCHANGED <<child, intf, stale>> /\ UNCHANGED tv
  /\ UNCHANGED <<exposed, creqg, raddr, selfq>>

(* A reaper dequeuing a packet whose op record is already freed (only under a regression). *)
StaleReap(o) ==
  /\ kst[o] = "cqe" /\ rec[o] = "freed" /\ lp \in {"run", "closing"}
  /\ kst' = [kst EXCEPT ![o] = "gone"]
  /\ oev' = [oev EXCEPT ![o] = @ \cup {"uar"}]
  /\ UNCHANGED <<neut, inval, abort, kill, csq, ccq>> /\ UNCHANGED <<uv, lv, pv>>
  /\ UNCHANGED <<child, intf, stale, ev>> /\ UNCHANGED tv /\ UNCHANGED xv

(* kl_internal_comp_cancel / _cancel_dgram / kl_internal_comp_pipe_cancel: the mark, then CancelIoEx, which returns at
   once (the acknowledgement). It reaches only an op still in the kernel; a self-queued or already
   completed op's packet is on the port and completes it regardless. ReclaimOnAck: the op record is
   freed as soon as CancelIoEx reports it found the I/O, before its packet is dequeued. *)
CancelEffects(o) ==
  /\ abort' = [abort EXCEPT ![o] = TRUE]
  /\ creqg' = [creqg EXCEPT ![o] = TRUE]
  /\ cans' = [cans EXCEPT ![o] = "ack"]
  /\ kill' = IF kst[o] = "run" THEN [kill EXCEPT ![o] = TRUE] ELSE kill
  /\ IF Bug = "ReclaimOnAck" /\ kst[o] = "run"
       THEN /\ rec' = [rec EXCEPT ![o] = "freed"]
            /\ rocc' = FreeAddrs({o})
       ELSE UNCHANGED <<rec, rocc>>
  /\ UNCHANGED <<kst, neut, inval, csq, ccq>> /\ UNCHANGED <<trk, nret, how, parts, holds>>
  /\ UNCHANGED lv /\ UNCHANGED pv /\ UNCHANGED gv
  /\ UNCHANGED <<tdown, cqd, freeing, ctd, ccl, crel>>
  /\ UNCHANGED <<exposed, ocomp, raddr, selfq>>

Cancel(o) ==
  /\ lp \in {"run", "prefree"} /\ trk[o] = "yes" /\ ~abort[o] /\ K(o) # "watch"
  /\ CancelEffects(o)
  /\ UNCHANGED wdead

(* kl_watcher_del on the watcher a connect was posted with, while the connect is posted (tracked:
   its packet not yet dequeued, its watcher still marked connect_posted). The delete cancels it
   first unless already cancelled (Cancel's effects: watcher_removed and CancelIoEx), then frees the
   watcher. DelNoCancel: the delete without the cancel. *)
WatcherDel(o) ==
  /\ K(o) = "conn" /\ lp \in {"run", "prefree"} /\ trk[o] = "yes" /\ ~wdead[o]
  /\ wdead' = [wdead EXCEPT ![o] = TRUE]
  /\ IF ~abort[o] /\ Bug # "DelNoCancel"
       THEN CancelEffects(o)
       ELSE /\ UNCHANGED kv /\ UNCHANGED <<trk, rec, nret, how, parts, holds>>
            /\ UNCHANGED <<lv, pv, gv, tv, xv>>

ShutdownAccepts ==
  /\ lp = "run" /\ ~squiesce /\ Server
  /\ freeing /\ tdown
  /\ squiesce' = TRUE /\ quiescing' = TRUE
  /\ LET A == {o \in Tracked : K(o) = "acc"} IN
     /\ abort' = [o \in Ops |-> IF o \in A THEN TRUE ELSE abort[o]]
     /\ creqg' = [o \in Ops |-> IF o \in A THEN TRUE ELSE creqg[o]]
     \* the listen socket closed first cancels every pending AcceptEx
     /\ kill' = [o \in Ops |-> IF o \in A /\ kst[o] = "run" THEN TRUE ELSE kill[o]]
  /\ UNCHANGED <<kst, neut, inval, csq, ccq>> /\ UNCHANGED <<uv, lv>>
  /\ UNCHANGED <<lp, prep, past, pool>> /\ UNCHANGED gv /\ UNCHANGED tv
  /\ UNCHANGED <<exposed, ocomp, raddr, rocc, selfq>>

QuiesceEnd ==
  /\ lp = "run" /\ squiesce
  /\ ~\E o \in Tracked : K(o) = "acc"
  /\ lp' = "prefree"
  /\ UNCHANGED <<kv, uv, lv>> /\ UNCHANGED <<prep, past, quiescing, squiesce, pool>>
  /\ UNCHANGED <<gv, tv, xv>>

CloseBegin ==
  /\ lp \in {"run", "prefree"} /\ tdown
  /\ lp' = "closing" /\ quiescing' = TRUE
  /\ UNCHANGED <<kv, uv, lv>> /\ UNCHANGED <<prep, past, squiesce, pool>> /\ UNCHANGED <<gv, tv, xv>>

(* Free the probes waiting for their re-arm (no kernel I/O), CancelIoEx every registered op. *)
Prep ==
  /\ lp = "closing" /\ ~prep
  /\ prep' = TRUE
  /\ LET Idle == {o \in Tracked : K(o) = "watch" /\ kst[o] = "none"} IN
     Retire(Idle, "free", "done", "freed", FALSE, 1)
  /\ kill' = [o \in Ops |-> kill[o] \/ (trk[o] = "yes" /\ kst[o] = "run")]
  /\ creqg' = [o \in Ops |-> creqg[o] \/ trk[o] = "yes"]
  /\ UNCHANGED <<kst, neut, inval, abort, csq, ccq>> /\ UNCHANGED <<parts, wdead, owner>>
  /\ UNCHANGED <<lp, past, quiescing, squiesce, pool>> /\ UNCHANGED gv /\ UNCHANGED tv
  /\ UNCHANGED <<exposed, ocomp, raddr, selfq>>

CloseReap(o) ==
  /\ lp = "closing" /\ prep /\ trk[o] = "yes" /\ kst[o] = "cqe"
  /\ kst' = [kst EXCEPT ![o] = "gone"]
  /\ ocomp' = [ocomp EXCEPT ![o] = TRUE]
  /\ Retire({o}, "retire", "done", "freed", TRUE, 1)
  /\ ev' = ev \cup (IF Bug = "RetireDispatches" THEN {"dispAfterClose"} ELSE {})
  /\ past' = FALSE                              \* a dequeue restarts the stall budget
  /\ UNCHANGED <<neut, inval, abort, kill, csq, ccq>> /\ UNCHANGED <<parts, wdead, owner>>
  /\ UNCHANGED <<lp, prep, quiescing, squiesce, pool>> /\ UNCHANGED <<child, intf, stale, oev>>
  /\ UNCHANGED tv /\ UNCHANGED <<exposed, creqg, raddr, selfq>>

(* The stall budget restarts on any dequeued packet, a foreign one (another loop's op, dropped
   untouched) included. *)
ForeignReset ==
  /\ ~Stall /\ lp = "closing" /\ past
  /\ past' = FALSE
  /\ UNCHANGED <<kv, uv, lv>> /\ UNCHANGED <<lp, prep, quiescing, squiesce, pool>>
  /\ UNCHANGED <<gv, tv, xv>>

(* Regression: the close frees an op whose packet is already queued, without dequeuing it. *)
CloseFreeQueued(o) ==
  /\ Bug = "FreeQueuedCqe" /\ lp = "closing" /\ trk[o] = "yes" /\ kst[o] = "cqe"
  /\ Retire({o}, "free", "done", "freed", TRUE, 1)
  /\ UNCHANGED kv /\ UNCHANGED <<parts, wdead, owner>> /\ UNCHANGED pv /\ UNCHANGED gv
  /\ UNCHANGED tv /\ UNCHANGED <<exposed, ocomp, creqg, raddr, selfq>>

Tick ==
  /\ lp = "closing" /\ ~past
  /\ past' = TRUE
  /\ UNCHANGED <<kv, uv, lv>> /\ UNCHANGED <<lp, prep, quiescing, squiesce, pool>>
  /\ UNCHANGED <<gv, tv, xv>>

CloseRelease ==
  /\ lp = "closing" /\ prep /\ Tracked = {}
  /\ lp' = "closed"
  /\ UNCHANGED <<kv, uv, lv>> /\ UNCHANGED <<prep, past, quiescing, squiesce, pool>>
  /\ UNCHANGED <<gv, tv, xv>>

CanRetainNow == Bug = "IocpGiveUpAny" \/ \A o \in Tracked : K(o) = "watch"

CloseRetain ==
  /\ lp = "closing" /\ prep /\ past /\ Tracked # {} /\ CanRetainNow
  /\ lp' = "closed"
  /\ IF Bug = "FreePastBound"
       THEN Retire(Tracked, "free", "done", "freed", TRUE, 1)
       ELSE Retire(Tracked, "retain", "kept", "kept", Bug = "RetainReleasesLife", 1)
  /\ UNCHANGED kv /\ UNCHANGED <<parts, wdead, owner>>
  /\ UNCHANGED <<prep, past, quiescing, squiesce, pool>> /\ UNCHANGED gv /\ UNCHANGED tv
  /\ UNCHANGED <<exposed, ocomp, creqg, raddr, selfq>>

OpStep(o) ==
  \/ Post(o) \/ Complete(o) \/ Foreign(o) \/ ReapRun(o) \/ StaleReap(o) \/ Cancel(o) \/ WatcherDel(o)
  \/ CloseReap(o) \/ CloseFreeQueued(o)

Next ==
  \/ \E o \in Ops : OpStep(o)
  \/ CommonStep
  \/ ShutdownAccepts \/ QuiesceEnd
  \/ CloseBegin \/ Prep \/ Tick \/ CloseRelease \/ CloseRetain \/ ForeignReset

Spec == Init /\ [][Next]_vars

(* ------------------------------------------------------------- fairness ------------- *)
\* K8: every op this port issued posts exactly one packet to it once the OS ends it; an op the close
\* (or a cancel) aborted ends. Fairness for a packet once the op is aborted (kill): the close's
\* CancelIoEx, or a cancel.
EndFair   == \A o \in Ops : WF_vars(kill[o] /\ Complete(o))
CloseFair ==
  /\ \A o \in Ops : WF_vars(CloseReap(o))
  /\ WF_vars(Prep) /\ WF_vars(Tick) /\ WF_vars(CloseRelease) /\ WF_vars(CloseRetain)
RunFair   == \A o \in Ops : WF_vars(ReapRun(o))

FairSpec     == Spec /\ EndFair /\ CloseFair              \* L3
FairRunSpec  == Spec /\ EndFair /\ RunFair                \* L2
FairAllSpec  == Spec /\ EndFair /\ RunFair /\ CloseFair    \* L1
\* K8 fails for a non-probe op: its packet never arrives.
NoPacketSpec == Spec /\ RunFair /\ CloseFair

(* ------------------------------------------------------------- core mapping --------- *)

Acc(o) == kst[o] \in {"run", "lost"} \/ (kst[o] = "cqe" /\ lp # "closed")

C == INSTANCE CompletionCore WITH
  Ops <- Ops, Retainable <- {o \in Ops : MayRetain(o)}, RefOps <- DRecv,
  posted <- [o \in Ops |-> trk[o] # "no"], exposed <- exposed, acc <- [o \in Ops |-> Acc(o)],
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
  /\ kst \in [Ops -> {"none", "run", "cqe", "lost", "gone"}]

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
Kept(o)      == trk[o] = "kept"

\* L1: a dequeued-ready packet is consumed (the op retires, the close retains it, or a partial send /
\* a probe goes back to the OS), unless the loop stopped draining for a close that has not begun.
CompletedRetires ==
  \A o \in Ops : (trk[o] = "yes" /\ kst[o] = "cqe")
                   ~> (Retired(o) \/ Kept(o) \/ kst[o] \in {"run", "none"} \/ lp = "prefree")
\* L2
CancelledRetires == \A o \in Ops : (Requested(o) /\ trk[o] = "yes") ~> (Retired(o) \/ lp # "run")
\* L3
CloseEnds == (lp = "closing") ~> (lp = "closed")
\* L3 under K14: if foreign packets eventually stop restarting the stall budget (from some point on
\* no ForeignReset step), a close that began returns. K14 as the hypothesis of an implication, so
\* no fairness is assumed for it (MC_Limit_IocpForeignTraffic drops it).
CloseEndsK14 == (<>[][~ForeignReset]_vars) => CloseEnds

(* ------------------------------------------------------------------ witnesses ------- *)
W_AckWhileAccessible == ~\E o \in Ops : cans[o] # "none" /\ kst[o] = "run"
W_IocpQuiesceDrops   == "iocpDrop" \notin ev
W_ProbeLeaked        == ~(lp = "closed" /\ \E o \in Ops : trk[o] = "kept" /\ kst[o] = "lost")
\* A pipe op whose issue the OS failed at once completes through the packet its post queued itself:
\* retired by that (synchronous) completion, never by its cancel.
W_PipeSelfQueuedRetired == ~\E o \in Ops : selfq[o] /\ abort[o] /\ nret[o] = 1 /\ ocomp[o]
\* With the provider stalled, a close with only a probe left retains it past the budget.
W_StallRetained == ~(lp = "closed" /\ \E o \in Ops : trk[o] = "kept" /\ kst[o] = "run")
=============================================================================
