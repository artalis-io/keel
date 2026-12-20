------------------------------ MODULE CR_IoUring ------------------------------
\* The io_uring backend's retirement, and its refinement of CompletionCore. The kernel is a separate
\* actor: it consumes SQEs at an io_uring_enter (Submit), ends requests (Complete), may drop a
\* terminal CQE after a CQ overflow (Drop, -EBADR), and answers an ASYNC_CANCEL keyed by user_data
\* (KCancel). Every user-space step runs on the loop thread, one at a time.
\*
\* Models:
\*   src/event_iouring.c: kl_event_close_builtin iou_retire_quiet iou_retire_all iou_neuter_unconsumed neutered iou_teardown_begin teardown forked cq_dropped iou_retire_mark_all iou_retire_queue_cancels iou_retire_cancel_flags iou_retire_record iou_retire_reap iou_has_caller_storage_op iou_retained_push iou_release_copies iou_forked_copy owner_pid retire_cancel KL_IOU_RETIRE_BOUND_MS KL_IOU_RETIRE_REPOST_MS IOSQE_CQE_SKIP_SUCCESS io_uring_wait_cqe_timeout ETIME KL_IOU_RETIRE_SLICE_MS iou_comp_cancel iou_comp_cancel_dgram iou_shutdown_accepts iou_comp_drain iou_complete iou_op_free iou_post_unsent_cancels cancel_unsent aborted iou_comp_post_recv iou_comp_post_send iou_prep_send_tail iou_comp_post_dgram_recv iou_comp_post_accept iou_comp_post_connect iou_arm_watch iou_sqe kl_event_add_builtin kl_event_mod_builtin kl_event_del_builtin iou_comp_retire_dgram
\*   src/completion_dispatch.c: kl_internal_comp_teardown_begin_raw kl_internal_comp_drain kl_internal_comp_cancel kl_internal_comp_cancel_dgram kl_internal_comp_retire_dgram kl_internal_comp_shutdown_accepts_raw
\*   src/completion.h: teardown_begin kl_internal_comp_teardown_begin_raw
\*   src/protocols/http/http_client_async.c: kl_watcher_del kl_sock_close client_release_transport client_drop_connect_fd
\* End of models.
\*
\* Action map (src/event_iouring.c at 1ea68028 unless named):
\*   Post            iou_comp_post_recv :959, _send :1048 (_sendfile :1118), _accept :1155,
\*                   _dgram_recv :1173, _connect :1301, iou_arm_watch: an SQE queued (kst "sq")
\*   Submit          the kernel consuming one SQE at an io_uring_enter (the drain's submit, iou_sqe's
\*                   flush :228, the close's io_uring_submit); a neutered SQE runs as a NOP
\*   Complete / Drop the kernel ends a request and posts its CQE / drops it (-EBADR; Drops only)
\*   ReapRun         iou_comp_drain :1593 -> iou_complete; a partial send re-prepares its tail; an
\*                   aborted connect is freed undispatched (:1684-1688)
\*   Cancel          iou_comp_cancel :1336 / iou_comp_cancel_dgram :1260: iou_neuter_unconsumed on
\*                   the op's own unconsumed SQE (:1347, :1270, #565) before the ASYNC_CANCEL is
\*                   queued; KCancel / LoseCancel / ReapCancelCqe: the ASYNC_CANCEL answered (0,
\*                   -EALREADY, -ENOENT), lost, its CQE skipped (:1644)
\*   WatcherDel      kl_watcher_del (event_ctx.c) on a connect's watcher while the connect is
\*                   posted (its connect_posted mark, set by kl_internal_comp_post_connect, cleared by the
\*                   connect's dispatch, keel__event_dispatch_connect): the cancel (Cancel's
\*                   effects, unless already cancelled) before the watcher is unlinked; DelNoCancel:
\*                   the delete without it
\*   FdInvalidate    a descriptor closed with its op's SQE still queued: an owner after the hook,
\*                   or an owner that closes a connect's descriptor with the loop running on after
\*                   deleting the connect's watcher (http_client_async.c:
\*                   client_release_transport and client_drop_connect_fd each call kl_watcher_del
\*                   before kl_sock_close, and the delete has cancelled, and so neutered, the
\*                   connect's queued SQE; CloseUncancelledConnect: the close with no delete)
\*   ShutdownAccepts iou_shutdown_accepts :1726; QuiesceEnd kl_internal_http_comp_quiesce_accepts returning
\*   CloseBegin      kl_event_ctx_free -> kl_event_close_builtin -> iou_retire_quiet / iou_retire_all :789
\*   Prep            the unarmed watches freed + iou_neuter_unconsumed(st, NULL, 0) :790-797
\*   CloseMark       iou_retire_mark_all :732 + iou_retire_queue_cancels :710 (each repost period)
\*   CloseReap       iou_retire_reap / iou_retire_record :739
\*   Tick            KL_IOU_RETIRE_BOUND_MS :591 passes; CloseRelease nothing left (:801);
\*   CloseRetain     the bound passed and no stream receive (iou_has_caller_storage_op :781, :804):
\*                   iou_retained_push :641
\*   ReportDrop      a drain sees -EBADR: st->cq_dropped latches (:1628), later drains fail (:1602)
\*   Fork*/Child*    a fork()ed child tearing down the inherited loop, each step behind
\*                   iou_forked_copy :208
\*   StaleReap       a reaper reading a CQE whose op record was already freed (only reachable under
\*                   a regression: no code path frees a record with its CQE queued)
\*
\* Core mapping (CoreRefinement): acc = a queued SQE of a live ring, a request in the kernel, or a
\* CQE still to be reaped; cack = the kernel answered an ASYNC_CANCEL for it (0, -EALREADY, -ENOENT,
\* the same-batch miss included); ocomp = its own terminal CQE (a NOP's included) was reaped.
EXTENDS CR_Common

CONSTANTS
  Drops,    \* the kernel may drop a terminal CQE (-EBADR)
  Fork,     \* a fork()ed child may tear down the inherited loop
  Env,      \* environment weakenings beyond K16/K17/K3: a subset of {"LaterBatchMiss" (a cancel in a
            \* later batch may miss too), "IgnoreCancel" (a found cancel may be ignored by any op,
            \* a stream receive included)}
  Stall     \* the provider never makes progress: no SQE is consumed, no request ends, no cancel is
            \* answered (safety must hold regardless)

LaterBatchMiss == "LaterBatchMiss" \in Env
IgnoreCancel   == "IgnoreCancel" \in Env

\* io_uring retains everything but a stream receive (iou_has_caller_storage_op).
MayRetain(o) == K(o) # "recv"

Init == CommonInit

EmitMult == IF Bug = "NoLifeNull" THEN 2 ELSE 1

(* An ended request's own result: "nop" (a neutered SQE), "ecanceled" (a cancel it honoured),
   "normal". neut and kill do not change once the request ended. *)
Result(o) == IF neut[o] THEN "nop" ELSE IF kill[o] THEN "ecanceled" ELSE "normal"
Res(o) == IF kst[o] \in {"cqe", "gone", "lost", "stolen", "orphan"} THEN Result(o) ELSE "none"

(* ---------------------------------------------------------------- the loop runs ----- *)

Post(o) ==
  /\ PostAllowed(o) /\ kst[o] = "none"
  /\ \/ trk[o] = "no"
     \/ K(o) = "watch" /\ trk[o] = "yes" /\ parts[o] < MaxParts      \* a watch re-arm
  /\ kst' = [kst EXCEPT ![o] = "sq"]
  /\ exposed' = [exposed EXCEPT ![o] = TRUE]
  /\ PostCommon(o)
  /\ UNCHANGED <<neut, inval, abort, kill, csq, ccq>> /\ UNCHANGED <<pv, gv, tv>>
  /\ UNCHANGED <<ocomp, creqg, selfq>>

Submit(o) ==
  /\ ~Stall /\ kst[o] = "sq"
  /\ lp = "run" \/ (lp = "closing" /\ prep)
  \* NeuterLosesUserData: the NOP's CQE carries user_data 0 and every reaper skips it ("orphan").
  /\ kst' = [kst EXCEPT ![o] = IF neut[o] /\ Bug = "NeuterLosesUserData" THEN "orphan" ELSE "run"]
  /\ kill' = IF neut[o] THEN [kill EXCEPT ![o] = TRUE] ELSE kill   \* a NOP ends at once
  \* An accept's descriptor is the listener's (NoStaleListenAccept); a queued request after its
  \* owner's close with the loop running on (ccl) is NoStaleOwnerClose's (the cancel's neuter, #565,
  \* keeps it inert; NoCancelNeuter); any other is NoStaleExec's.
  /\ stale' = (stale \/ (inval[o] /\ ~neut[o] /\ K(o) # "acc" /\ o \notin ccl))
  /\ ev' = ev \cup (IF inval[o] /\ ~neut[o] /\ K(o) = "acc" THEN {"staleListen"} ELSE {})
              \cup (IF inval[o] /\ ~neut[o] /\ o \in ccl THEN {"staleOwnerClose"} ELSE {})
  \* a live request of an op whose cancellation was requested starts in the kernel (CancelNoRenewal;
  \* with the cancel's neuter, #565, only under a regression: NoCancelNeuter, ShutdownNoNeuter,
  \* RepostAfterAbort; FreeFlush's under NoTeardownFence). A request the kernel runs on reclaimed
  \* storage (NoUseAfterReclaim).
  /\ oev' = [oev EXCEPT ![o] = @ \cup (IF abort[o] /\ ~neut[o] THEN {"renew"} ELSE {})
                                    \cup (IF ~neut[o] THEN UseMark(o) ELSE {})]
  /\ UNCHANGED <<neut, inval, abort, csq, ccq>> /\ UNCHANGED <<uv, lv, pv>>
  /\ UNCHANGED <<child, intf>> /\ UNCHANGED tv /\ UNCHANGED xv

Complete(o) ==
  /\ ~Stall /\ kst[o] = "run"
  /\ kst' = [kst EXCEPT ![o] = "cqe"]
  /\ oev' = [oev EXCEPT ![o] = @ \cup (IF ~neut[o] THEN UseMark(o) ELSE {})]
  /\ UNCHANGED <<neut, inval, abort, kill, csq, ccq>> /\ UNCHANGED <<uv, lv, pv>>
  /\ UNCHANGED <<child, intf, stale, ev>> /\ UNCHANGED tv /\ UNCHANGED xv

Drop(o) ==
  /\ ~Stall /\ Drops /\ kst[o] = "run"
  /\ kst' = [kst EXCEPT ![o] = "lost"]
  /\ UNCHANGED <<neut, inval, abort, kill, csq, ccq>> /\ UNCHANGED <<uv, lv, pv, gv, tv, xv>>

(* kl_internal_comp_run reaping one completion while the loop runs (also the server's accept quiesce, which
   dispatches only accepts and drops the rest, releasing their token references). *)
ReapRun(o) ==
  /\ lp = "run" \/ (Bug = "DrainInClose" /\ lp = "closing")
  /\ ~cqd                                  \* after a reported -EBADR every drain returns -1
  /\ trk[o] = "yes" /\ rec[o] = "live" /\ kst[o] = "cqe"
  \* A partial send re-posts its tail unless aborted (RepostAfterAbort: the re-prep ignores it).
  /\ LET reposts  == ~abort[o] \/ Bug = "RepostAfterAbort"
         partial  == K(o) = "send" /\ reposts /\ parts[o] < MaxParts /\ Res(o) = "normal"
         connDrop == K(o) = "conn" /\ abort[o]
         idle     == K(o) = "watch"
     IN \/ /\ partial                               \* a partial send: the tail goes out, no event
           /\ kst' = [kst EXCEPT ![o] = "sq"]
           /\ parts' = [parts EXCEPT ![o] = @ + 1]
           /\ oev' = [oev EXCEPT ![o] = @ \cup (IF abort[o] THEN {"renew"} ELSE {})]
           /\ UNCHANGED <<trk, rec, nret, how, holds, wdead>> /\ UNCHANGED lv
           /\ UNCHANGED <<ev, ocomp, rocc>>
        \/ /\ idle                                  \* a watch fired: event, IDLE until re-armed
           /\ kst' = [kst EXCEPT ![o] = "none"]
           /\ ocomp' = [ocomp EXCEPT ![o] = TRUE]
           /\ ev' = ev \cup (IF child = "closed" THEN {"emitAfterChild"} ELSE {})
           /\ UNCHANGED uv /\ UNCHANGED lv /\ UNCHANGED <<oev, rocc>>
        \/ /\ ~idle
           /\ kst' = [kst EXCEPT ![o] = "gone"]
           /\ ocomp' = [ocomp EXCEPT ![o] = TRUE]
           /\ LET disp == ~(connDrop /\ Bug # "ConnAbortDispatched")
                  h    == IF disp /\ ~(squiesce /\ K(o) # "acc") THEN "emit" ELSE "drop"
              IN /\ Retire({o}, h, "done", "freed", TRUE, IF h = "emit" THEN EmitMult ELSE 1)
                 /\ ev' = ev \cup (IF h = "emit" /\ K(o) = "conn" /\ wdead[o] THEN {"dispDeadWatcher"} ELSE {})
                             \cup (IF h = "emit" /\ child = "closed" THEN {"emitAfterChild"} ELSE {})
                             \cup (IF h = "emit" /\ lp # "run" THEN {"dispAfterClose"} ELSE {})
                 \* the completion of a released tenant's op is dispatched to the slot's next one
                 /\ oev' = [oev EXCEPT ![o] = @ \cup (IF h = "emit" /\ o \in ConnOps /\ Gen(o) = 1 /\ crel
                                                       THEN {"sdisp"} ELSE {})]
           /\ UNCHANGED <<parts, wdead>>
  /\ UNCHANGED <<neut, inval, abort, kill, csq, ccq>> /\ UNCHANGED <<owner>>
  /\ UNCHANGED <<pv>> /\ UNCHANGED <<child, intf, stale>> /\ UNCHANGED tv
  /\ UNCHANGED <<exposed, creqg, raddr, selfq>>

(* A reaper reading a CQE whose op record is already freed: user_data names freed (or reused)
   memory. No code path reaches it (an op is freed only at its own completion, :1696; the close
   skips unknown user_data, :740); it is here so that the regressions that free a record early show
   the use as well as the early free. *)
StaleReap(o) ==
  /\ kst[o] = "cqe" /\ rec[o] = "freed"
  /\ (lp = "run" /\ ~cqd) \/ (lp = "closing" /\ prep)
  /\ kst' = [kst EXCEPT ![o] = "gone"]
  /\ oev' = [oev EXCEPT ![o] = @ \cup {"uar"}]
  /\ UNCHANGED <<neut, inval, abort, kill, csq, ccq>> /\ UNCHANGED <<uv, lv, pv>>
  /\ UNCHANGED <<child, intf, stale, ev>> /\ UNCHANGED tv /\ UNCHANGED xv

(* kl_internal_comp_cancel's effects on one op (Cancel's, and WatcherDel's when it cancels); the guard is
   the caller's. It no longer frees a connect's watcher: that is WatcherDel's. *)
CancelEffects(o) ==
  /\ abort' = [abort EXCEPT ![o] = TRUE]
  /\ creqg' = [creqg EXCEPT ![o] = TRUE]
  \* iou_neuter_unconsumed(st, o, 0) rewrites the op's own unconsumed SQE as a NOP keeping its
  \* user_data before the ASYNC_CANCEL is queued (#565). NoCancelNeuter, the cancel before #565: a
  \* cancel queued behind the op's own live SQE shares its submission batch ("sqb").
  /\ LET nn == Bug # "NoCancelNeuter" /\ kst[o] = "sq" IN
     \* NeuterAll: the neuter's op filter is lost; every queued SQE becomes a NOP
     /\ neut' = IF Bug = "NeuterAll"
                 THEN [p \in Ops |-> neut[p] \/ kst[p] = "sq"]
               ELSE IF nn THEN [neut EXCEPT ![o] = TRUE] ELSE neut
     /\ csq' = IF csq[o] = "none"
               THEN [csq EXCEPT ![o] = IF kst[o] = "sq" /\ ~neut[o] /\ ~nn THEN "sqb" ELSE "sq"]
               ELSE csq
  /\ UNCHANGED <<kst, inval, kill, ccq>> /\ UNCHANGED <<trk, rec, nret, how, parts, holds>>
  /\ UNCHANGED lv /\ UNCHANGED pv /\ UNCHANGED gv /\ UNCHANGED tv
  /\ UNCHANGED <<exposed, ocomp, raddr, rocc, selfq>>

Cancel(o) ==
  /\ lp \in {"run", "prefree"} /\ trk[o] = "yes" /\ ~abort[o] /\ K(o) # "watch"
  /\ CancelEffects(o)
  /\ UNCHANGED wdead

(* kl_watcher_del on the watcher a connect was posted with, while the connect is posted: tracked and
   not yet reaped, which is when its watcher carries the connect_posted mark (set by a successful
   kl_internal_comp_post_connect, cleared by the connect's dispatch before its callback runs). The delete
   cancels the connect first, unless it was already cancelled (Cancel's effects: on io_uring the
   neuter of its queued SQE and an ASYNC_CANCEL), then frees the watcher (wdead). A delete after
   the dispatch finds no mark and cancels nothing; there is no op left to model then.
   DelNoCancel: the delete without the cancel (the substrate before kl_watcher_del cancelled,
   when the caller had to). *)
WatcherDel(o) ==
  /\ K(o) = "conn" /\ lp \in {"run", "prefree"} /\ trk[o] = "yes" /\ ~wdead[o]
  /\ wdead' = [wdead EXCEPT ![o] = TRUE]
  /\ IF ~abort[o] /\ Bug # "DelNoCancel"
       THEN CancelEffects(o)
       ELSE /\ UNCHANGED kv /\ UNCHANGED <<trk, rec, nret, how, parts, holds>>
            /\ UNCHANGED <<lv, pv, gv, tv, xv>>

(* The kernel consumes a queued ASYNC_CANCEL (after its op's own SQE) and answers it, keyed by the
   op's user_data: 0 (found and cancelled: -ECANCELED follows; the cancel's CQE may be skipped),
   -EALREADY (running; a socket op honours it, a splice may not: K3), -ENOENT (not found). The answer
   is the acknowledgement (cans), never the op's retirement. Same-batch miss (K16): a cancel submitted
   in the same io_uring_enter as its live target ("sqb") may answer -ENOENT while the target runs on;
   since #565 the cancel's neuter leaves no live target in its batch, so only a regression
   (NoCancelNeuter, ShutdownNoNeuter, NoNeuter) queues one. A cancel in a later batch finds a target
   that has not ended (K17), unless LaterBatchMiss. *)
KCancel(o) ==
  /\ ~Stall /\ csq[o] \in {"sq", "sqb"} /\ kst[o] # "sq" /\ ccq[o] = "none"
  /\ lp = "run" \/ (lp = "closing" /\ prep)
  /\ csq' = [csq EXCEPT ![o] = "none"]
  /\ IF kst[o] = "run" /\ ~neut[o]
       THEN \/ \E r \in {"r0", "ealready"}, honoured \in BOOLEAN, posted \in BOOLEAN :
                 /\ kill' = [kill EXCEPT ![o] = IF IgnoreCancel THEN honoured
                                                ELSE (r = "r0" \/ K(o) # "send" \/ honoured \/ SocketSend)]
                 /\ ccq' = [ccq EXCEPT ![o] = IF r = "r0" /\ ~posted THEN "none" ELSE r]
                 /\ cans' = [cans EXCEPT ![o] = "ack"]
            \/ /\ csq[o] = "sqb" \/ LaterBatchMiss    \* the miss: -ENOENT, target untouched
               /\ cans' = [cans EXCEPT ![o] = "miss"]
               /\ UNCHANGED <<kill, ccq>>
       ELSE /\ UNCHANGED <<kill, ccq>>   \* -ENOENT: its CQE is skipped whenever it is reaped
            /\ cans' = [cans EXCEPT ![o] = "ack"]
  \* ReclaimOnEnoent: an -ENOENT answer for an op whose request the kernel ended without a CQE (a
  \* dropped one) is taken as "the op is gone" and its record freed: acknowledged, no longer
  \* accessible, its own completion never observed, never retired. No code path does this: the
  \* cancel CQE is sentinel-tagged and skipped (:1644), and an op is freed only at its own CQE (:1696).
  /\ IF Bug = "ReclaimOnEnoent" /\ kst[o] = "lost"
       THEN /\ rec' = [rec EXCEPT ![o] = "freed"] /\ rocc' = FreeAddrs({o})
       ELSE UNCHANGED <<rec, rocc>>
  /\ UNCHANGED <<kst, neut, inval, abort>> /\ UNCHANGED <<trk, nret, how, parts, holds, wdead>>
  /\ UNCHANGED <<lv, pv, gv>>
  /\ UNCHANGED <<tdown, cqd, freeing, ctd, ccl, crel>> /\ UNCHANGED <<exposed, ocomp, creqg, raddr, selfq>>

LoseCancel(o) ==   \* the close's rounds (a lost cancel at run time is re-posted: iou_post_unsent_cancels)
  /\ lp = "closing" /\ csq[o] \in {"sq", "sqb"}
  /\ csq' = [csq EXCEPT ![o] = "none"]
  /\ UNCHANGED <<kst, neut, inval, abort, kill, ccq>> /\ UNCHANGED <<uv, lv, pv, gv, tv, xv>>

(* The cancel's own CQE (user_data 0): skipped by the drain and by iou_retire_record. *)
ReapCancelCqe(o) ==
  /\ ccq[o] # "none" /\ (lp = "closing" \/ (lp = "run" /\ ~cqd))
  /\ ccq' = [ccq EXCEPT ![o] = "none"]
  /\ LET early == kst[o] = "run" /\ trk[o] = "yes" IN
     ev' = ev \cup (IF early /\ ccq[o] = "r0" THEN {"c0first"} ELSE {})
              \cup (IF early /\ ccq[o] = "ealready" THEN {"ealfirst"} ELSE {})
  /\ IF Bug = "RetireOnCancelCqe" /\ lp = "closing" /\ trk[o] = "yes"
       THEN Retire({o}, "cancelcqe", "done", "freed", TRUE, 1)
       ELSE UNCHANGED <<trk, rec, nret, how, holds, rocc>> /\ UNCHANGED <<lref, finals, cbuf, tgen, otok>>
  /\ UNCHANGED <<kst, neut, inval, abort, kill, csq>> /\ UNCHANGED <<parts, wdead, owner>>
  /\ UNCHANGED pv /\ UNCHANGED <<child, intf, stale, oev>> /\ UNCHANGED tv
  /\ UNCHANGED <<exposed, ocomp, creqg, raddr, selfq>>

(* A descriptor closed while its op's SQE is still queued: an owner tearing objects down after the
   teardown hook (K12, only the free follows), or an owner that closes a connect's descriptor with
   the loop running on, right after deleting the connect's watcher (the second branch:
   http_client_async.c closes a connecting descriptor so). The second branch's guard wdead[o] is
   enforced by the two places that close a connecting descriptor: client_release_transport (the
   request's own connect, on success, error and cancel) and client_drop_connect_fd (a racing
   attempt); each deletes the watcher before it closes the descriptor, and the delete cancels the
   connect (WatcherDel; DelImpliesCancel). Since #565 the cancel has neutered that op's queued SQE
   (NoStaleOwnerClose); NoCancelNeuter shows the step without it, DelNoCancel the delete without the
   cancel. CloseUncancelledConnect drops the guard: a connecting descriptor closed with no delete and
   no cancel, the client's error path before 297b8c1a. *)
FdInvalidate(o) ==
  /\ lp \in {"run", "prefree"} /\ trk[o] = "yes" /\ ~inval[o] /\ kst[o] = "sq"
  /\ inval' = [inval EXCEPT ![o] = TRUE]
  /\ \/ /\ tdown /\ lp' = "prefree" /\ UNCHANGED ccl
     \/ /\ K(o) = "conn" /\ (wdead[o] \/ Bug = "CloseUncancelledConnect")
        /\ ccl' = ccl \cup {o} /\ UNCHANGED lp
  /\ UNCHANGED <<kst, neut, abort, kill, csq, ccq>> /\ UNCHANGED <<uv, lv>>
  /\ UNCHANGED <<prep, past, quiescing, squiesce, pool>> /\ UNCHANGED gv
  /\ UNCHANGED <<tdown, cqd, freeing, ctd, cans, crel>> /\ UNCHANGED xv

(* --------------------------------------------------- the server's accept quiesce ----- *)

ShutdownAccepts ==
  /\ lp = "run" /\ ~squiesce /\ Server
  /\ freeing /\ tdown                      \* inside kl_http_server_free, after its teardown hook
  /\ squiesce' = TRUE
  /\ LET A == {o \in Tracked : K(o) = "acc"} IN
     \* the listen socket is closed first (http_server_core.c), so a queued accept SQE now names it
     /\ inval' = [o \in Ops |-> inval[o] \/ (o \in A /\ kst[o] = "sq")]
     \* iou_shutdown_accepts neuters its queued accepts before it flushes (iou_neuter_unconsumed)
     /\ neut' = IF Bug # "ShutdownNoNeuter"
                THEN [o \in Ops |-> neut[o] \/ (o \in A /\ kst[o] = "sq")] ELSE neut
     /\ abort' = [o \in Ops |-> IF o \in A THEN TRUE ELSE abort[o]]
     /\ creqg' = [o \in Ops |-> IF o \in A THEN TRUE ELSE creqg[o]]
     /\ csq' = [o \in Ops |-> IF o \in A /\ csq[o] = "none"
                              THEN IF kst[o] = "sq" /\ ~neut'[o] THEN "sqb" ELSE "sq"
                              ELSE csq[o]]
  /\ UNCHANGED <<kst, kill, ccq>> /\ UNCHANGED <<uv, lv>>
  /\ UNCHANGED <<lp, prep, past, quiescing, pool>> /\ UNCHANGED gv /\ UNCHANGED tv
  /\ UNCHANGED <<exposed, ocomp, raddr, rocc, selfq>>

QuiesceEnd ==
  /\ lp = "run" /\ squiesce
  /\ (~\E o \in Tracked : K(o) = "acc") \/ cqd   \* or the drain fails: the quiesce returns
  /\ lp' = "prefree"
  /\ UNCHANGED <<kv, uv, lv>> /\ UNCHANGED <<prep, past, quiescing, squiesce, pool>>
  /\ UNCHANGED <<gv, tv, xv>>

(* ---------------------------------------------------------- the loop close ---------- *)

CloseBegin ==
  /\ lp \in {"run", "prefree"} /\ tdown   \* kl_event_ctx_free begins teardown first
  /\ IF Bug = "PreFixClose"
       \* the close before #561: io_uring_queue_exit, then every op and its storage freed
       THEN /\ Retire(Tracked, "free", "done", "freed", TRUE, 1)
            /\ lp' = "closed"
       ELSE /\ lp' = "closing"
            /\ UNCHANGED <<trk, rec, nret, how, holds, rocc>> /\ UNCHANGED <<lref, finals, cbuf, tgen, otok>>
  /\ UNCHANGED kv /\ UNCHANGED <<parts, wdead, owner>>
  /\ UNCHANGED <<prep, past, quiescing, squiesce, pool>> /\ UNCHANGED gv /\ UNCHANGED tv
  /\ UNCHANGED <<exposed, ocomp, creqg, raddr, selfq>>

(* Free the unarmed watches; rewrite every unconsumed SQE (ops and earlier cancels) as a NOP keeping
   its user_data. *)
Prep ==
  /\ lp = "closing" /\ ~prep
  /\ prep' = TRUE
  /\ LET Idle == {o \in Tracked : K(o) = "watch" /\ kst[o] = "none"}
         N    == IF Bug = "NoNeuter" THEN {} ELSE {o \in Ops : kst[o] = "sq"} IN
     /\ Retire(Idle, "free", "done", "freed", FALSE, 1)
     /\ neut' = [o \in Ops |-> neut[o] \/ o \in N]
     /\ creqg' = [o \in Ops |-> creqg[o] \/ o \in N]
  /\ UNCHANGED <<kst, inval, abort, kill, csq, ccq>> /\ UNCHANGED <<parts, wdead, owner>>
  /\ UNCHANGED <<lp, past, quiescing, squiesce, pool>> /\ UNCHANGED gv /\ UNCHANGED tv
  /\ UNCHANGED <<exposed, ocomp, raddr, selfq>>

CloseMark ==
  /\ lp = "closing" /\ prep
  /\ \E o \in Tracked : csq[o] = "none"
  /\ csq' = [o \in Ops |-> IF o \in Tracked /\ csq[o] = "none"
                           THEN IF kst[o] = "sq" /\ ~neut[o] THEN "sqb" ELSE "sq"   \* sqb: NoNeuter only
                           ELSE csq[o]]
  /\ creqg' = [o \in Ops |-> creqg[o] \/ o \in Tracked]
  /\ UNCHANGED <<kst, neut, inval, abort, kill, ccq>> /\ UNCHANGED <<uv, lv, pv, gv, tv>>
  /\ UNCHANGED <<exposed, ocomp, raddr, rocc, selfq>>

CloseReap(o) ==
  /\ lp = "closing" /\ prep /\ trk[o] = "yes" /\ kst[o] = "cqe"
  /\ kst' = [kst EXCEPT ![o] = "gone"]
  /\ ocomp' = [ocomp EXCEPT ![o] = TRUE]
  /\ Retire({o}, "retire", "done", "freed", TRUE, 1)
  \* An accept's result res >= 0 is a descriptor to close; a NOP's res is 0 too, and closing it
  \* closes descriptor 0 (#561: AccNopClosesFd; :748 checks !op->neutered).
  /\ ev' = ev \cup (IF K(o) = "acc" /\ Res(o) = "normal" THEN {"accFdClosed"} ELSE {})
              \cup (IF K(o) = "acc" /\ Res(o) = "nop" /\ Bug = "AccNopClosesFd"
                    THEN {"bogusFdClose"} ELSE {})
              \cup (IF Bug = "RetireDispatches" THEN {"dispAfterClose"} ELSE {})
  /\ UNCHANGED <<neut, inval, abort, kill, csq, ccq>> /\ UNCHANGED <<parts, wdead, owner>>
  /\ UNCHANGED pv /\ UNCHANGED <<child, intf, stale, oev>> /\ UNCHANGED tv
  /\ UNCHANGED <<exposed, creqg, raddr, selfq>>

(* Regression (NoTeardownFence): iou_sqe flushes a full SQ after teardown began, running queued SQEs
   before the close can neuter them. Since #561 st->teardown makes iou_sqe return NULL (:241).
   Any registered watch allows the flush: an over-approximation of "the SQ is full". *)
FreeFlush ==
  /\ lp = "prefree" /\ \E o \in Tracked : K(o) = "watch"
  /\ Bug = "NoTeardownFence"
  /\ \E o \in Ops : kst[o] = "sq"
  /\ kst' = [o \in Ops |-> IF kst[o] = "sq" THEN "run" ELSE kst[o]]
  /\ ev' = ev \cup (IF \E o \in Ops : kst[o] = "sq" /\ inval[o] THEN {"staleFlush"} ELSE {})
  /\ oev' = [o \in Ops |-> oev[o] \cup (IF kst[o] = "sq" /\ abort[o] /\ ~neut[o] THEN {"renew"} ELSE {})]
  /\ UNCHANGED <<neut, inval, abort, kill, csq, ccq>> /\ UNCHANGED <<uv, lv, pv>>
  /\ UNCHANGED <<child, intf, stale>> /\ UNCHANGED tv /\ UNCHANGED xv

(* Regression: the close frees an op whose completion is already queued, without reaping it. *)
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

CanRetainNow == Bug = "RetainLetsCallerFree" \/ ~\E o \in Tracked : K(o) = "recv"

CloseRetain ==
  /\ lp = "closing" /\ prep /\ past /\ Tracked # {} /\ CanRetainNow
  /\ lp' = "closed"
  /\ IF Bug = "FreePastBound"
       THEN Retire(Tracked, "free", "done", "freed", TRUE, 1)
       ELSE Retire(Tracked, "retain", "kept", "kept", Bug = "RetainReleasesLife", 1)
  /\ UNCHANGED kv /\ UNCHANGED <<parts, wdead, owner>>
  /\ UNCHANGED <<prep, past, quiescing, squiesce, pool>> /\ UNCHANGED gv /\ UNCHANGED tv
  /\ UNCHANGED <<exposed, ocomp, creqg, raddr, selfq>>

(* Regression (CloseAbandons): past the bound the close returns with ops still tracked, neither
   retired nor retained (io_uring_queue_exit, the records left as they are). *)
CloseAbandon ==
  /\ Bug = "CloseAbandons" /\ lp = "closing" /\ prep /\ past /\ Tracked # {}
  /\ lp' = "closed"
  /\ UNCHANGED <<kv, uv, lv>> /\ UNCHANGED <<prep, past, quiescing, squiesce, pool>>
  /\ UNCHANGED <<gv, tv, xv>>

(* Regression: the close's wait returns -EBADR and the close takes that as "everything retired". *)
CloseOnEbadr ==
  /\ Bug = "ReleaseOnDrop" /\ lp = "closing" /\ \E o \in Tracked : kst[o] = "lost"
  /\ lp' = "closed"
  /\ Retire(Tracked, "free", "done", "freed", TRUE, 1)
  /\ UNCHANGED kv /\ UNCHANGED <<parts, wdead, owner>>
  /\ UNCHANGED <<prep, past, quiescing, squiesce, pool>> /\ UNCHANGED gv /\ UNCHANGED tv
  /\ UNCHANGED <<exposed, ocomp, creqg, raddr, selfq>>

ReportDrop ==
  /\ lp \in {"run", "prefree"} /\ ~cqd /\ \E o \in Ops : kst[o] = "lost"
  /\ cqd' = TRUE
  /\ UNCHANGED <<kv, uv, lv, pv, gv, tdown, freeing, ctd, ccl, cans, crel, xv>>

(* ------------------------------------------------- a fork()ed child ------------------ *)
\* The ring is shared; the requests and their memory are the parent's. Every child teardown path
\* checks iou_forked_copy. "ChildNoGuard" removes the guard from the accept shutdown, the drain and the
\* cancels; "ChildRetiresAsOwner" makes the child's close run the owner's retirement.

ForkChild ==
  /\ Fork /\ child = "none" /\ lp = "run"
  /\ child' = "live"
  /\ UNCHANGED <<kv, uv, lv, pv>> /\ UNCHANGED <<intf, stale, ev, oev>> /\ UNCHANGED <<tv, xv>>

ChildKills(S) ==
  /\ kill' = [o \in Ops |-> IF o \in S THEN TRUE ELSE kill[o]]
  /\ intf' = (intf \/ S # {})

ChildShutdownAccepts ==   \* guarded: returns -1, the child's server skips its accept reap
  /\ child = "live" /\ Bug = "ChildNoGuard"
  /\ ChildKills({o \in Ops : K(o) = "acc" /\ kst[o] = "run" /\ ~kill[o]})
  /\ UNCHANGED <<kst, neut, inval, abort, csq, ccq>> /\ UNCHANGED <<uv, lv, pv>>
  /\ UNCHANGED <<child, stale, ev, oev>> /\ UNCHANGED <<tv, xv>>

ChildCancel(o) ==         \* guarded: iou_comp_cancel / _cancel_dgram return, watch del drops a copy
  /\ child = "live" /\ Bug = "ChildNoGuard" /\ kst[o] = "run" /\ ~kill[o]
  /\ ChildKills({o})
  /\ UNCHANGED <<kst, neut, inval, abort, csq, ccq>> /\ UNCHANGED <<uv, lv, pv>>
  /\ UNCHANGED <<child, stale, ev, oev>> /\ UNCHANGED <<tv, xv>>

ChildDrain(o) ==          \* guarded: returns -1 without entering the ring
  /\ child = "live" /\ Bug = "ChildNoGuard" /\ kst[o] = "cqe"
  /\ kst' = [kst EXCEPT ![o] = "stolen"] /\ intf' = TRUE
  /\ UNCHANGED <<neut, inval, abort, kill, csq, ccq>> /\ UNCHANGED <<uv, lv, pv>>
  /\ UNCHANGED <<child, stale, ev, oev>> /\ UNCHANGED <<tv, xv>>

ChildClose ==             \* guarded: io_uring_queue_exit of the child's mapping, its own copies freed
  /\ child = "live" /\ child' = "closed"
  /\ IF Bug = "ChildRetiresAsOwner"
       THEN LET S == {o \in Ops : kst[o] = "run" /\ ~kill[o]}
                C == {o \in Ops : kst[o] = "cqe"} IN
            /\ kill' = [o \in Ops |-> IF o \in S THEN TRUE ELSE kill[o]]
            /\ kst' = [o \in Ops |-> IF o \in C THEN "stolen" ELSE kst[o]]
            /\ intf' = (intf \/ S # {} \/ C # {})
       ELSE UNCHANGED <<kill, kst, intf>>
  /\ UNCHANGED <<neut, inval, abort, csq, ccq>> /\ UNCHANGED <<uv, lv, pv>>
  /\ UNCHANGED <<stale, ev, oev>> /\ UNCHANGED <<tv, xv>>

(* The child's free of the server it inherited: its hook latches st->forked (iou_teardown_begin :221),
   then its callbacks run; a post from one reaches iou_sqe, which refuses once st->forked is set
   (:229). ChildPostsShared: iou_sqe has no such check (#561). *)
ChildHook ==
  /\ child = "live" /\ ~ctd
  /\ ctd' = TRUE
  /\ UNCHANGED <<kv, uv, lv, pv, gv, tdown, cqd, freeing, ccl, cans, crel, xv>>

ChildCallbackPost ==
  /\ child = "live" /\ (ctd \/ Bug = "HookAfterCallbacks")
  /\ ev \cap {"childPostRefused"} = {} /\ ~intf
  /\ IF ctd /\ Bug # "ChildPostsShared"
       THEN /\ ev' = ev \cup {"childPostRefused"} /\ UNCHANGED intf
       ELSE /\ intf' = TRUE
            /\ ev' = ev \cup (IF ctd THEN {} ELSE {"cbBeforeHook"})
  /\ UNCHANGED <<kv, uv, lv, pv, child, stale, oev, tv, xv>>

(* ------------------------------------------------------------------------------------ *)

OpStep(o) ==
  \/ Post(o) \/ Submit(o) \/ Complete(o) \/ Drop(o) \/ ReapRun(o) \/ StaleReap(o)
  \/ Cancel(o) \/ WatcherDel(o) \/ KCancel(o) \/ LoseCancel(o) \/ ReapCancelCqe(o) \/ FdInvalidate(o)
  \/ CloseReap(o) \/ ChildCancel(o) \/ ChildDrain(o) \/ CloseFreeQueued(o)

Next ==
  \/ \E o \in Ops : OpStep(o)
  \/ CommonStep
  \/ ShutdownAccepts \/ QuiesceEnd
  \/ CloseBegin \/ Prep \/ CloseMark \/ Tick \/ CloseRelease \/ CloseRetain \/ CloseOnEbadr
  \/ CloseAbandon
  \/ FreeFlush \/ ReportDrop
  \/ ForkChild \/ ChildShutdownAccepts \/ ChildClose \/ ChildHook \/ ChildCallbackPost

Spec == Init /\ [][Next]_vars

(* ------------------------------------------------------------- fairness ------------- *)
\* Each fairness condition is a separate conjunct, so a Limit config can drop exactly one.
\* K11, the ring is enterable: a queued SQE is consumed and a queued cancel answered eventually.
RingFair == \A o \in Ops : WF_vars(Submit(o)) /\ SF_vars(KCancel(o))
\* K3 (with K16/K17): a request the kernel agreed to cancel, or a NOP, ends.
EndFair  == \A o \in Ops : WF_vars(kill[o] /\ Complete(o))
\* The loop's own close steps, and time passing the bound.
CloseFair ==
  /\ \A o \in Ops : WF_vars(CloseReap(o)) /\ WF_vars(ReapCancelCqe(o))
  /\ WF_vars(Prep) /\ WF_vars(CloseMark) /\ WF_vars(Tick)
  /\ WF_vars(CloseRelease) /\ WF_vars(CloseRetain)
\* The run's drain (kl_internal_comp_run is called while the loop runs).
RunFair == \A o \in Ops : WF_vars(ReapRun(o)) /\ WF_vars(ReapCancelCqe(o))

FairSpec       == Spec /\ RingFair /\ EndFair /\ CloseFair            \* L3
FairRunSpec    == Spec /\ RingFair /\ EndFair /\ RunFair              \* L2
FairAllSpec    == Spec /\ RingFair /\ EndFair /\ RunFair /\ CloseFair  \* L1
\* The ring never accepts another submission (K11 fails): every fairness but the ring's.
NoRingSpec     == Spec /\ EndFair /\ RunFair /\ CloseFair
FairRunSpec_NoRing == Spec /\ EndFair /\ RunFair

\* A state constraint for the run-time Limit of L1: the loop keeps running and is never torn down
\* (the situation the Limit is about; it removes the close from that config only).
RunOnly == ~tdown /\ ~freeing /\ ~crel

(* ------------------------------------------------------------- core mapping --------- *)

Acc(o) == kst[o] = "run" \/ (kst[o] \in {"sq", "cqe"} /\ lp # "closed")

Sexec == stale \/ "staleListen" \in ev \/ "staleFlush" \in ev \/ "staleOwnerClose" \in ev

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
  dac <- "dispAfterClose" \in ev, sexec <- Sexec, intf <- intf

\* The refinement: every obligation, the cancel ones included.
CoreRefinement == C!Spec

(* ----------------------------------------------------------------- properties ------- *)

TypeOK ==
  /\ TypeCommon
  /\ kst \in [Ops -> {"none", "sq", "run", "cqe", "lost", "stolen", "gone", "orphan"}]
  /\ csq \in [Ops -> {"none", "sq", "sqb"}] /\ ccq \in [Ops -> {"none", "r0", "ealready"}]

\* The core's obligations, through the full mapping (S1 to S8).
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

\* QueuedStayInert's parts, each with its own regression:
NoStaleExec         == ~stale                         \* the close's neuter (NoNeuter)
NoStaleListenAccept == "staleListen" \notin ev        \* the accept shutdown's neuter (ShutdownNoNeuter)
NoStaleFlush        == "staleFlush" \notin ev         \* st->teardown fences iou_sqe (NoTeardownFence)
NoStaleOwnerClose   == "staleOwnerClose" \notin ev    \* the cancel's neuter, #565 (NoCancelNeuter), and
                                                      \* the owner's cancel (CloseUncancelledConnect)
\* An accept's retirement closes only a descriptor the accept produced.
NoBogusFdClose == "bogusFdClose" \notin ev
\* The cancel's neuter (#565): no cancel is queued behind a live SQE of its own op, and so no
\* cancel meets the same-batch miss (K16). Both fail under NoCancelNeuter.
NoCancelBehindLiveSqe == \A o \in Ops : csq[o] # "sqb"
NoSameBatchMiss       == \A o \in Ops : cans[o] # "miss"
\* The cancel's neuter (#565) touches only the cancelled op's own SQE at run time.
NeutOnlyCancelled == \A o \in Ops : (neut[o] /\ lp \in {"run", "prefree"}) => abort[o]

(* ------------------------------------------------------------------- liveness ------- *)
Requested(o) == abort[o]
Retired(o)   == nret[o] >= 1
Kept(o)      == trk[o] = "kept"

\* L1: a delivered completion is consumed: the op retires (or the close retains it), or the reap
\* hands its next part back to the kernel (a partial send's tail, a watch going idle); unless the
\* loop stopped draining for a close that has not begun (lp = "prefree": no fairness for that).
CompletedRetires ==
  \A o \in Ops : (trk[o] = "yes" /\ kst[o] = "cqe")
                   ~> (Retired(o) \/ Kept(o) \/ kst[o] \in {"sq", "none"} \/ lp = "prefree")

\* L2: a cancelled op is retired by its own completion, unless the loop stops running first.
CancelledRetires == \A o \in Ops : (Requested(o) /\ trk[o] = "yes") ~> (Retired(o) \/ lp # "run")

\* L3: once begun, the close ends (retired or retained, never freed: ClosedOutcome).
CloseEnds == (lp = "closing") ~> (lp = "closed")

(* ------------------------------------------------------------------ witnesses ------- *)
W_AckWhileAccessible == ~\E o \in Ops : cans[o] # "none" /\ Acc(o) /\ kst[o] = "run"
W_CancelRace         == ~\E o \in Ops : abort[o] /\ Res(o) = "normal" /\ how[o] \in {"retire", "emit"}
W_Cancel0First       == "c0first" \notin ev
W_EalreadyFirst      == "ealfirst" \notin ev
W_RetainedPastBound  == ~(lp = "closed" /\ \E o \in Ops : trk[o] = "kept" /\ kst[o] = "run")
W_LifePinned         == ~(lp = "closed" /\ ~owner /\ \E o \in DRecv : trk[o] = "kept" /\ cbuf[o] = "live")
W_WaitAfterDrop      == ~(lp = "closing" /\ past /\ \E o \in Tracked : K(o) = "recv" /\ kst[o] = "lost")
W_ChildFreeParentLive == "emitAfterChild" \notin ev
W_NeuterNop          == ~\E o \in Ops : inval[o] /\ Res(o) = "nop" /\ how[o] = "retire"
W_AcceptFdClosed     == "accFdClosed" \notin ev
W_ChildPostRefused   == "childPostRefused" \notin ev
W_CallbackAfterHook  == "cbAfterHook" \notin ev
W_QueuedAtTeardown   == ~(tdown /\ \E o \in Ops : inval[o] /\ kst[o] = "sq")
W_DropEndsQuiesce    == ~(squiesce /\ cqd /\ lp = "prefree" /\ \E o \in Tracked : K(o) = "acc")
W_AccNop             == ~\E o \in Ops : K(o) = "acc" /\ neut[o] /\ how[o] = "retire"
W_SweepReleaseRetired == ~(crel /\ \E o \in ConnOps : Gen(o) = 1 /\ trk[o] = "done" /\ kst[o] = "gone")
\* A partial send's re-prepared tail and its cancel share a batch: acknowledged -ENOENT, the tail
\* runs on, uncancelled and unretired.
W_SameBatchMiss == ~\E o \in Ops : /\ Requested(o) /\ cans[o] = "miss" /\ ~Retired(o)
                                  /\ kst[o] = "run" /\ ~neut[o] /\ ~kill[o] /\ parts[o] = 1
\* With the provider stalled (no request ever ends), the close retains past the bound.
W_StallRetained == ~(lp = "closed" /\ \E o \in Ops : trk[o] = "kept" /\ kst[o] \in {"sq", "run"})
=============================================================================
