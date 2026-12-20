---------------------------- MODULE CompletionCore ----------------------------
\* The obligations every completion backend owes the ops posted on it, stated once, without a
\* backend's mechanism. Each backend module (CR_IoUring, CR_Iocp, CR_Pollcomp) has its own
\* transitions and maps its state onto these variables; a backend config checks `CoreRefinement`
\* (this module's Spec under the mapping), and the safety properties below through the same mapping.
\*
\* Models:
\*   src/completion.h: KlCompletionOps KlCompletionEvent kl_internal_comp_drain kl_internal_comp_post_recv kl_internal_comp_cancel_dgram
\*   include/keel/event_ctx.h: kl_event_ctx_free kl_event_ctx_teardown_begin
\* End of models.
\*
\* Per op, five lifecycle facts, kept apart:
\*   creq   cancellation requested: a cancel the backend issued for it (kl_internal_comp_cancel, the accept
\*          shutdown, the close's cancel or neuter pass);
\*   cack   cancellation acknowledged: the provider answered that cancel (an io_uring ASYNC_CANCEL's
\*          CQE, IOCP's CancelIoEx return, pollcomp's synchronous cancel). An answer, never an end;
\*   ocomp  original operation completion: the backend observed the op's own terminal completion (its
\*          CQE or packet reaped as terminal, a watch's arm fired, a completion the backend produced
\*          itself because the work completed synchronously);
\*   nret   logical retirement: how many times the op left the backend's tracked set with a terminal
\*          outcome (an event, a drop, a quiet retire, a free);
\*   recl   physical reclamation: the backend-owned storage (op record, send copy, msghdr, buffer
\*          block, watch record) was freed.
\* and around them:
\*   posted   the op was posted;      exposed  it was ever handed to the provider;
\*   acc      provider-accessible now: the provider may still read or write its storage, or deliver a
\*            completion that names its record;
\*   kept     retained: the backend gave up on establishing its retirement and keeps its storage
\*            forever. Retained is not retired;
\*   cfree    the caller-owned storage it targets (a stream's read_buf, a token-pinned receive
\*            buffer) was released;
\*   href     it holds a KlCompLife reference.
\* Identity, limited to what retirement needs (the slot pool is slot_pool's):
\*   rid      the record address its completion carries (io_uring user_data, IOCP OVERLAPPED) still
\*            names this op: physical addresses are reused, logical ops are not;
\*   tid      the KlCompLife token address it holds a reference through still names the token it
\*            retained (a token freed by on_final and a new token at the same address are two tokens);
\*   uar      a use of its storage after reclamation happened (the provider wrote to it, a reaper read
\*            a completion through its freed record);
\*   sdisp    its completion was dispatched to a released, or reused, target (a connection slot that
\*            went back to the pool, the next tenant's);
\*   renew    a request of it started in the provider after its cancellation was requested.
\* Loop-wide: closing (the loop close began), closed (it returned), dac (an event dispatched after it), sexec (a request
\* queued before its descriptor was closed ran after: QueuedStayInert), intf (a fork()ed child
\* cancelled a parent request or took a parent completion).
EXTENDS Naturals

CONSTANTS
  Ops,         \* logical op identities
  Retainable,  \* the ops whose storage a backend may retain (backend-owned only)
  RefOps       \* the ops that hold a KlCompLife reference while posted

VARIABLES posted, exposed, acc, creq, cack, ocomp, nret, kept, recl, cfree, href,
          rid, tid, uar, sdisp, renew, closing, closed, dac, sexec, intf

opv  == <<posted, exposed, acc, creq, cack, ocomp, nret, kept, recl, cfree, href>>
idv  == <<rid, tid, uar, sdisp, renew>>
lpv  == <<closing, closed, dac, sexec, intf>>
vars == <<opv, idv, lpv>>

Init ==
  /\ posted = [o \in Ops |-> FALSE] /\ exposed = [o \in Ops |-> FALSE] /\ acc = [o \in Ops |-> FALSE]
  /\ creq = [o \in Ops |-> FALSE] /\ cack = [o \in Ops |-> FALSE] /\ ocomp = [o \in Ops |-> FALSE]
  /\ nret = [o \in Ops |-> 0] /\ kept = [o \in Ops |-> FALSE] /\ recl = [o \in Ops |-> FALSE]
  /\ cfree = [o \in Ops |-> FALSE] /\ href = [o \in Ops |-> FALSE]
  /\ rid = [o \in Ops |-> TRUE] /\ tid = [o \in Ops |-> TRUE]
  /\ uar = [o \in Ops |-> FALSE] /\ sdisp = [o \in Ops |-> FALSE] /\ renew = [o \in Ops |-> FALSE]
  /\ closing = FALSE /\ closed = FALSE /\ dac = FALSE /\ sexec = FALSE /\ intf = FALSE

Mono(f, o) == f[o] => f'[o]      \* a fact, once true, stays true
Rises(f, o) == ~f[o] /\ f'[o]

(* One op's allowed change in a step. A backend step may change many ops at once (the close frees
   every tracked op), so the core's step is every op's allowed change together. *)
OpStep(o) ==
  \* posting: only before the close; a post never happens twice to one logical op
  /\ Mono(posted, o) /\ (Rises(posted, o) => ~closing' /\ ~cfree'[o])   \* into live caller storage
  \* the five facts and retention are monotone
  /\ Mono(exposed, o) /\ Mono(creq, o) /\ Mono(cack, o) /\ Mono(ocomp, o) /\ Mono(kept, o)
  /\ Mono(recl, o) /\ Mono(cfree, o)
  /\ (Rises(creq, o) => posted[o])
  \* an acknowledgement answers a request
  /\ (Rises(cack, o) => creq'[o])
  \* provider access starts (a post, a re-post, a re-arm) only on live, unretired, unretained,
  \* uncancelled storage: the provider never gets an op back once its cancellation was requested
  /\ (Rises(acc, o) => posted'[o] /\ nret[o] = 0 /\ ~kept[o] /\ ~recl[o] /\ ~cfree[o] /\ ~creq[o])
  /\ (Rises(exposed, o) => acc'[o])
  \* the original completion is observed only once the provider let go
  /\ (Rises(ocomp, o) => posted[o] /\ ~acc'[o])
  \* retirement: at most once, never of a retained op, and only on confirmed termination of the
  \* provider's access: its own completion observed, or it never reached the provider
  /\ nret'[o] \in {nret[o], nret[o] + 1}
  /\ (nret'[o] # nret[o] => /\ nret[o] = 0 /\ posted[o] /\ ~kept'[o] /\ ~acc'[o]
                            /\ (ocomp'[o] \/ ~exposed'[o]))
  \* retention: only in the close, of an op never retired; a retained op stays exactly as it was
  /\ (Rises(kept, o) => posted[o] /\ nret[o] = 0 /\ closing' /\ o \in Retainable)
  /\ (kept[o] => /\ nret'[o] = nret[o] /\ recl'[o] = recl[o] /\ cfree'[o] = cfree[o]
                 /\ href'[o] = href[o])
  \* reclamation follows retirement and the end of provider access; the caller storage a posted op
  \* targets is released only once the provider cannot reach it and the op is retired (never under
  \* a retained op, nor under one still pending in user space)
  /\ (Rises(recl, o) => nret'[o] >= 1 /\ ~acc'[o])
  /\ (Rises(cfree, o) => ~acc'[o] /\ ~kept'[o] /\ (posted'[o] => nret'[o] >= 1))
  \* a token reference is taken by a live, unretired op and given back with its retirement
  /\ (Rises(href, o) => posted'[o] /\ nret[o] = 0 /\ ~kept[o])
  /\ ((href[o] /\ ~href'[o]) => nret'[o] >= 1)
  \* a token-pinned op holds its reference from its post until its retirement (retention included)
  /\ ((o \in RefOps /\ posted'[o] /\ nret'[o] = 0) => href'[o])
  \* identity: a record address stops naming its op only once the record was reclaimed (and then for
  \* good), and a reference the op still holds always names the token it retained
  /\ ((rid[o] /\ ~rid'[o]) => recl'[o])
  /\ (~rid[o] => ~rid'[o])
  /\ (href'[o] => tid'[o])
  /\ ((posted'[o] /\ nret'[o] = 0) => rid'[o])
  \* the ghosts of things that must not happen never change
  /\ uar'[o] = uar[o] /\ sdisp'[o] = sdisp[o] /\ renew'[o] = renew[o]

(* The close returns only with every posted op retired or retained (kl_event_ctx_free's contract,
   event_ctx.h): never with one it gave up on and freed. *)
Returns ==
  /\ closing' /\ closed'
  /\ \A o \in Ops : posted'[o] => (nret'[o] >= 1 \/ kept'[o])

Next ==
  /\ \A o \in Ops : OpStep(o)
  /\ closing => closing'
  /\ closed => closed'
  /\ (~closed /\ closed') => Returns
  /\ UNCHANGED <<dac, sexec, intf>>

Spec == Init /\ [][Next]_vars

(* Next is a relation, not a program: a backend's step is checked against it (CoreRefinement), but
   TLC cannot enumerate its successors. The core's own configs explore it one fact at a time:
   GenNext flips one fact of one op (or the loop's) and keeps the step only if Next allows it (a
   token-pinned op's post takes its reference in the same flip). A step that changes several facts
   at once is a sequence of single flips here, each allowed on its own. *)
Facts == {"posted", "exposed", "acc", "creq", "cack", "ocomp", "nret", "kept", "recl", "cfree",
          "href", "rid", "tid"}
Flip(f, g, o, x) == IF f = g THEN [x EXCEPT ![o] = ~@] ELSE x
GenNext ==
  /\ \/ \E o \in Ops, f \in Facts :
          /\ posted' = Flip(f, "posted", o, posted) /\ exposed' = Flip(f, "exposed", o, exposed)
          /\ acc' = Flip(f, "acc", o, acc) /\ creq' = Flip(f, "creq", o, creq)
          /\ cack' = Flip(f, "cack", o, cack) /\ ocomp' = Flip(f, "ocomp", o, ocomp)
          /\ nret' = IF f = "nret" THEN [nret EXCEPT ![o] = @ + 1] ELSE nret
          /\ kept' = Flip(f, "kept", o, kept) /\ recl' = Flip(f, "recl", o, recl)
          /\ cfree' = Flip(f, "cfree", o, cfree)
          /\ href' = IF f = "posted" /\ o \in RefOps THEN [href EXCEPT ![o] = TRUE]
                     ELSE Flip(f, "href", o, href)
          /\ rid' = Flip(f, "rid", o, rid) /\ tid' = Flip(f, "tid", o, tid)
          /\ UNCHANGED <<uar, sdisp, renew, closing, closed, dac, sexec, intf>>
     \/ /\ closing' = TRUE /\ UNCHANGED <<opv, idv, closed, dac, sexec, intf>>
     \/ /\ closed' = TRUE /\ UNCHANGED <<opv, idv, closing, dac, sexec, intf>>
  /\ Next
  /\ \A o \in Ops : nret'[o] <= 2

GenSpec == Init /\ [][GenNext]_vars

(* --------------------------------------------------------------- the obligations ------- *)

\* S1. At most one retirement, unconditionally ...
RetireAtMostOnce == \A o \in Ops : nret[o] <= 1
\* ... and only on confirmed termination of the provider's access: the op's own terminal completion
\* (or a legitimate synchronous one) was observed, or the op never reached the provider (a cancel of
\* work never submitted). An op that never became accessible needs no completion.
RetireOnTermination ==
  \A o \in Ops : nret[o] >= 1 => ~acc[o] /\ (ocomp[o] \/ ~exposed[o])

\* S2. No reclamation of anything the provider can still reach: backend storage or caller storage.
NoReclaimWhileAccessible == \A o \in Ops : acc[o] => ~recl[o] /\ ~cfree[o]

\* S3. Acknowledgement without retirement, checked on its own: an acknowledged cancel of an op that
\* reached the provider and whose own completion was not observed neither retires it nor lets its
\* storage go. An acknowledgement alone authorizes nothing.
AckWithoutRetirement ==
  \A o \in Ops : (cack[o] /\ exposed[o] /\ ~ocomp[o]) => nret[o] = 0 /\ ~recl[o] /\ ~cfree[o]

\* S4. No use after reclamation: the provider never touches reclaimed storage and no reaper reads a
\* completion through a freed record; and no completion is dispatched to a released or reused target.
NoUseAfterReclaim == \A o \in Ops : ~uar[o]
NoStaleDispatch   == \A o \in Ops : ~sdisp[o]

\* S5. Retention on provider failure keeps everything and claims nothing: a retained op is not
\* retired, its storage is neither reclaimed nor released, it keeps its token reference, and only a
\* backend-owned op may be retained.
RetentionNotRetirement ==
  \A o \in Ops : kept[o] => /\ nret[o] = 0 /\ ~recl[o] /\ ~cfree[o]
                            /\ o \in Retainable
                            /\ (o \in RefOps => href[o])

\* S6. Identity across address reuse: an op still tracked (or retained) is the one its record
\* address names, and the token an op holds a reference through is the token it retained.
IdentityAcrossReuse ==
  \A o \in Ops : /\ (posted[o] /\ nret[o] = 0) => rid[o]
                 /\ href[o] => tid[o]

\* S7. A cancelled op is never renewed.
CancelNoRenewal == \A o \in Ops : ~renew[o]

\* S8. (Named as in the earlier model.)
NoDispatchAfterClose == ~dac
QueuedStayInert      == ~sexec
ChildNoInterference  == ~intf

\* The close's outcome (the earlier model's ClosedOutcome): a returned close left every posted op
\* retired or retained.
ClosedOutcome == closed => \A o \in Ops : posted[o] => (nret[o] >= 1 \/ kept[o])

\* Reclamation after retirement (a consequence of the transitions, checked on the core itself).
ReclaimAfterRetire == \A o \in Ops : recl[o] => nret[o] >= 1

CoreSafety ==
  /\ RetireAtMostOnce /\ RetireOnTermination /\ NoReclaimWhileAccessible /\ AckWithoutRetirement
  /\ NoUseAfterReclaim /\ NoStaleDispatch /\ RetentionNotRetirement /\ IdentityAcrossReuse
  /\ CancelNoRenewal /\ NoDispatchAfterClose /\ QueuedStayInert /\ ChildNoInterference
  /\ ClosedOutcome /\ ReclaimAfterRetire

TypeOK ==
  /\ nret \in [Ops -> 0..2]
  /\ \A f \in {posted, exposed, acc, creq, cack, ocomp, kept, recl, cfree, href, rid, tid, uar,
               sdisp, renew} : f \in [Ops -> BOOLEAN]
  /\ closing \in BOOLEAN /\ closed \in BOOLEAN /\ dac \in BOOLEAN /\ sexec \in BOOLEAN /\ intf \in BOOLEAN

(* Liveness, stated per backend over its own state (each backend module defines them; their
   provider-progress and fairness assumptions are the backend's):
     L1 CompletedRetires  an op whose own terminal completion the provider delivered is retired (or
                          retained by the close), unless the loop stops draining;
     L2 CancelledRetires  an op whose cancellation was requested is retired by its own completion,
                          unless the loop stops running;
     L3 CloseEnds         a close that began returns (closing ~> closed), retired or retained.
   No liveness obligation is met by reclaiming: no backend frees an op it cannot show retired. *)

(* Witnesses on the core itself (each W_* is violated when reachable): the obligations are
   satisfiable in the interesting ways, so the invariants above are not vacuous on the core. *)
W_CoreAckWhileAccessible  == ~\E o \in Ops : cack[o] /\ acc[o]
W_CoreRetiredUnexposed    == ~\E o \in Ops : nret[o] = 1 /\ ~exposed[o] /\ creq[o]
W_CoreKeptAfterAccess     == ~\E o \in Ops : kept[o] /\ acc[o]
W_CoreReclaimedAfterAck   == ~\E o \in Ops : cack[o] /\ recl[o] /\ ocomp[o]
=============================================================================
