--------------------------- MODULE WatcherLifecycle ---------------------------
(***************************************************************************)
(* The KlWatcher lifecycle of one KlEventCtx: watcher nodes in reusable    *)
(* storage slots, the ctx watcher list, the dispatch bracket's depth       *)
(* (nested batches), the quarantine of nodes deleted during a batch        *)
(* (ctx->retired), the event backend's registrations and the reports it    *)
(* holds, and the drained batches whose events carry a node's tag (its     *)
(* address, watcher_tag).                                                  *)
(*                                                                         *)
(* Identity. A watcher LIFETIME (one kl_watcher_add that allocates a node, *)
(* up to its kl_watcher_del) is an abstract ghost identity, numbered here  *)
(* for verification only. A lifetime occupies a SLOT (the node's storage); *)
(* a slot reused by a later Add starts a new lifetime: reuse never implies *)
(* continuity of identity. Production names a watcher by its slot address  *)
(* alone (the tag); the lifetime is not a production field, and this model *)
(* does not propose one: a generation checked at dispatch is not what the  *)
(* code does (README.md, "Identity"). The properties are stated over       *)
(* lifetimes; the mechanisms (quarantine, membership scan) over slots.     *)
(*                                                                         *)
(* The ctx side is modelled from the code. The backend side is NOT: it is  *)
(* an abstraction that meets the provider requirement on kl_event_del by   *)
(* construction, in one of two assumption modes:                           *)
(*   Backend = "Detach": confirmed detachment. Once del returns the        *)
(*     registration is gone, with any report it held, and no later report  *)
(*     can be produced for it (epoll, kqueue, poll, Windows select(),      *)
(*     pollcomp watches, lwIP sockets, lwIP raw, EFI).                     *)
(*   Backend = "Suppress": suppression of late reports. Once del returns   *)
(*     the registration is marked removed; a report may still be produced  *)
(*     or queued for it (a poll that fires, an aborted probe's completion) *)
(*     and the drain drops it unreported and retires the registration      *)
(*     (io_uring: removed, event_iouring.c:1698; IOCP: watcher_removed,    *)
(*     event_iocp.c:1805); with nothing in flight it is retired at once.   *)
(* Both meet the dispatch contract G_del: no wait or drain after del       *)
(* returns hands the dispatcher a report of that lifetime. A config that   *)
(* keeps a mode ASSUMES it: GDel and DetachConfirmed holding there check   *)
(* only that the abstraction encodes it, never that a real backend meets   *)
(* it (README.md, "Assume-guarantee"). The Bugs and the Breach that drop   *)
(* it show what the ctx-level properties need from it.                     *)
(*                                                                         *)
(* Logical removal (the unlink, the quarantine) is the ctx's; physical     *)
(* retirement of a backend registration is the backend's. The model never *)
(* treats the first as the second (README.md, "Composition").              *)
(*                                                                         *)
(* Everything runs on the loop thread; each action is one atomic step. A   *)
(* watcher callback's own calls (kl_watcher_add / _del, a nested tick) are *)
(* the actions enabled at depth > 0: they may happen between any two       *)
(* dispatches of a batch (an over-approximation of a callback's frame).    *)
(***************************************************************************)

\* Models: (a source file, then the symbols in it this spec abstracts; tools/check_tla_sync.sh fails
\*         when one no longer exists in its file, and when a file changes without this spec or a
\*         recorded "model unchanged" note; see verification/tla/README.md)
\*   src/event_ctx.c: kl_watcher_add kl_watcher_del kl_event_ctx_dispatch_begin kl_event_ctx_dispatch_end kl_ctx_reclaim_retired dispatch_watcher keel__event_dispatch_watcher kl_event_ctx_run watcher_tag retired dispatch_depth
\*   include/keel/event_ctx.h: kl_watcher_del kl_watcher_add kl_event_dispatch keel__event_dispatch_watcher kl_event_ctx_dispatch_begin kl_event_ctx_dispatch_end
\*   include/keel/event.h: kl_event_del KlEventOps kl_event_add
\*   src/completion_core.c: kl_internal_comp_run kl_internal_comp_drain KL_COMP_WATCHER kl_event_ctx_dispatch_begin kl_event_ctx_dispatch_end
\*   src/protocols/http/http_server.c: kl_event_ctx_dispatch_begin kl_event_ctx_dispatch_end kl_event_wait kl_event_dispatch
\*   src/event_epoll.c: kl_event_del_builtin EPOLL_CTL_DEL kl_event_add_builtin
\*   src/event_kqueue.c: kl_event_del_builtin EV_DELETE kl_event_add_builtin kq_rollback EV_RECEIPT
\*   src/event_poll.c: kl_event_del_builtin fd_to_idx kl_event_add_builtin
\*   src/event_winselect.c: kl_event_del_builtin find_slot kl_event_add_builtin
\*   src/event_pollcomp.c: kl_internal_pollcomp_ev_del KL_COMP_WATCHER kl_internal_pollcomp_ev_add
\*   src/event_iouring.c: kl_event_del_builtin removed io_uring_prep_poll_remove IOU_WATCH kl_event_add_builtin iou_arm_watch
\*   src/event_iocp.c: kl_event_del_builtin watcher_removed watch_rearm CancelIoEx KL_IOCP_WATCHER kl_event_add_builtin
\*   integrations/platform/lwip/event_lwip.c: lwev_del lwev_add
\*   integrations/platform/lwip/event_lwip_raw.c: lwr_ev_del kl_lwr_client_unwatch kl_lwr_next_client_ready lwr_ev_add
\*   integrations/platform/lwip/lwip_raw_glue.c: kl_lwr_client_unwatch kl_lwr_next_client_ready watcher_mask
\*   integrations/platform/uefi/event_efi.c: el_del in_use KL_COMP_WATCHER el_add
\* End of models.
\*
\* Action map (lines at the failure-atomicity change on 4de163fa; one line each; README.md has the full table):
\*   Add       kl_watcher_add, a new node (event_ctx.c:160-207): kl_malloc, push on ctx->watchers
\*             (:196-198), kl_event_add with watcher_tag (:200)
\*   AddFail   the same, kl_event_add refused: unlinked and freed at once (:200-207), at any depth;
\*             the backend left no registration that reports (A-W7)
\*   Del       kl_watcher_del (event_ctx.c:326-361): unlink (:343), kl_event_del whatever it
\*             returns (:344), quarantine on ctx->retired at depth > 0 (:346-353) else kl_free
\*             (:355); the backend's del per Backend (README.md, per-backend table)
\*   Fire      the backend produces a report (kernel / provider state; not Keel code)
\*   Begin     kl_event_ctx_dispatch_begin (event_ctx.c:378-383), at kl_event_ctx_run :420,
\*             kl_internal_comp_run (completion_core.c:41), the server loop (http_server.c:755); nested:
\*             a callback that runs its own tick
\*   Drain     kl_event_wait (event_ctx.c:426, http_server.c:761) / kl_internal_comp_drain
\*             (completion_core.c:43): a batch of reports carrying watcher_tag
\*   Dispatch  kl_event_dispatch -> keel__event_dispatch_watcher -> dispatch_watcher
\*             (event_ctx.c:453-486): the membership scan by address (:457-461), then on_ready
\*             (:470); from event_ctx.c:429, completion_core.c:96, http_server.c:812
\*   End       kl_event_ctx_dispatch_end (event_ctx.c:385-389): depth - 1, and at 0
\*             kl_ctx_reclaim_retired (:367-373); at event_ctx.c:435, completion_core.c:101,
\*             http_server.c:1016
EXTENDS Naturals, FiniteSets, Sequences

CONSTANTS
  Slots,      \* watcher node storage (allocator blocks); an Add may take any free one
  MaxLife,    \* bound on lifetimes (kl_watcher_add calls that allocate a node)
  MaxDepth,   \* bound on the dispatch bracket's nesting
  Backend,    \* "Detach" | "Suppress": the backend assumption mode (both meet G_del)
  Bugs,       \* regressions: subset of BugNames
  Breach,     \* TRUE: the caller closes the handle before kl_watcher_del (out of contract)
  Track,      \* witnesses whose ghost flag is kept (others stay FALSE; smaller state space)
  AddFails    \* TRUE: a refused kl_watcher_add (AddFail) is a step. FALSE only in the configs whose
              \* recorded trace pins the delete path (an AddFail would otherwise shorten it)

BugNames == {"NoQuarantine", "InnerReclaim", "IgnoreRemoved", "NoMembershipCheck", "AddFailLeak"}
WitNames == {"reuse", "nested", "nested2", "dropped", "late", "legit", "addfail", "addfailsup"}

ASSUME Backend \in {"Detach", "Suppress"}
ASSUME Bugs \subseteq BugNames
ASSUME Breach \in BOOLEAN
ASSUME Track \subseteq WitNames
ASSUME AddFails \in BOOLEAN
ASSUME MaxDepth \in Nat \ {0} /\ MaxLife \in Nat

Lives == 1..MaxLife
\* A drained event: the slot tag it carries, the lifetime whose registration produced it (ghost),
\* and whether the drain handed it over after that lifetime's kl_watcher_del (ghost: G_del broken).
Ev == [tag : Slots, life : Lives, late : BOOLEAN]
Rep == [tag : Slots, life : Lives]
Reg == [tag : Slots, life : Lives, removed : BOOLEAN]
NoDelivery == [on |-> FALSE, slot |-> CHOOSE s \in Slots : TRUE, evLife |-> 0, toLife |-> 0,
               st |-> "free"]

VARIABLES
  alloc,     \* [Slots -> {"free", "live", "quar"}]: the storage block's state
  occupant,  \* [Slots -> 0..MaxLife]: the lifetime whose node the block holds or last held (0: never)
  linked,    \* ctx->watchers: the slots the membership scan finds
  depth,     \* ctx->dispatch_depth
  stack,     \* one batch per open bracket, innermost last: [drained, evs, dels]
  regs,      \* the backend's registrations (tag = the udata add/mod gave it)
  pending,   \* reports the backend holds and no wait or drain has returned yet
  nextLife,  \* lifetimes issued so far (ghost numbering)
  deleted,   \* ghost: the lifetimes kl_watcher_del ended
  qdel,      \* ghost: slots deleted while a bracket was open, since the outermost one opened
  reclaimed, \* ghost ("reuse"): slots freed by the outermost End after a delete inside its batch
  reused,    \* ghost ("legit"): slots whose current lifetime is not their first
  deep,      \* ghost ("nested2"): slots deleted at depth >= 3, since the outermost bracket opened
  last,      \* ghost: what the last Dispatch delivered (NoDelivery after any other step)
  wf         \* ghost: witness flags

vars == <<alloc, occupant, linked, depth, stack, regs, pending, nextLife, deleted, qdel, reclaimed,
          reused, deep, last, wf>>

Top == stack[Len(stack)]
SetTop(b) == [stack EXCEPT ![Len(stack)] = b]
Flag(k, cond) == IF k \in Track /\ cond THEN [wf EXCEPT ![k] = TRUE] ELSE wf
HasPending(l) == \E p \in pending : p.life = l

TypeOK ==
  /\ alloc \in [Slots -> {"free", "live", "quar"}]
  /\ occupant \in [Slots -> 0..MaxLife]
  /\ linked \subseteq Slots
  /\ depth \in 0..MaxDepth
  /\ Len(stack) = depth
  /\ \A i \in 1..Len(stack) : stack[i].drained \in BOOLEAN /\ stack[i].evs \subseteq Ev
                              /\ stack[i].dels \subseteq Slots
  /\ regs \subseteq Reg
  /\ pending \subseteq Rep
  /\ nextLife \in 0..MaxLife
  /\ deleted \subseteq Lives
  /\ qdel \subseteq Slots
  /\ reclaimed \subseteq Slots
  /\ reused \subseteq Slots
  /\ deep \subseteq Slots
  /\ wf \in [WitNames -> BOOLEAN]
  \* structural: the ctx list and the storage agree (a linked slot is a live block holding a
  \* lifetime that was not deleted)
  /\ linked = {s \in Slots : alloc[s] = "live"}
  /\ \A s \in linked : occupant[s] \notin deleted

Init ==
  /\ alloc = [s \in Slots |-> "free"]
  /\ occupant = [s \in Slots |-> 0]
  /\ linked = {}
  /\ depth = 0
  /\ stack = <<>>
  /\ regs = {}
  /\ pending = {}
  /\ nextLife = 0
  /\ deleted = {}
  /\ qdel = {}
  /\ reclaimed = {}
  /\ reused = {}
  /\ deep = {}
  /\ last = NoDelivery
  /\ wf = [k \in WitNames |-> FALSE]

(* kl_watcher_add of a handle not yet watched: a new lifetime in a node from the allocator (any  *)
(* free block: the allocator may return a block just freed), linked at the head of               *)
(* ctx->watchers, and the backend registration made with its tag. A refused kl_event_add is      *)
(* AddFail below.                                                                                *)
Add(s) ==
  /\ nextLife < MaxLife
  /\ alloc[s] = "free"
  /\ LET l == nextLife + 1 IN
       /\ alloc' = [alloc EXCEPT ![s] = "live"]
       /\ occupant' = [occupant EXCEPT ![s] = l]
       /\ linked' = linked \cup {s}
       /\ regs' = regs \cup {[tag |-> s, life |-> l, removed |-> FALSE]}
       /\ nextLife' = l
  /\ wf' = Flag("reuse", s \in reclaimed)
  /\ reclaimed' = reclaimed \ {s}
  /\ reused' = IF "legit" \in Track /\ occupant[s] # 0 THEN reused \cup {s} ELSE reused \ {s}
  /\ last' = NoDelivery
  /\ UNCHANGED <<depth, stack, pending, deleted, qdel, deep>>

(* kl_watcher_add of a handle not yet watched, kl_event_add refused (event_ctx.c:200-207): the  *)
(* node is taken from the allocator, unlinked and freed again in the same call, at any depth (no  *)
(* quarantine), so no batch can hold an event that names it. Its lifetime ends at once. What the  *)
(* backend keeps is A-W7: nothing (every backend; kqueue by its rollback), or, in the Suppress    *)
(* mode, a registration already marked removed (IOCP: the probe posted before the watch record's  *)
(* allocation failed, then cancelled with watcher_removed set), whose report is dropped at the    *)
(* drain. AddFailLeak drops A-W7: the registration survives unremoved (kqueue before its rollback: *)
(* a READ|WRITE add whose write filter was refused kept the read filter).                         *)
AddFail(s) ==
  /\ AddFails
  /\ nextLife < MaxLife
  /\ alloc[s] = "free"
  /\ LET l == nextLife + 1
         leak == [tag |-> s, life |-> l, removed |-> FALSE]
         sup == [tag |-> s, life |-> l, removed |-> TRUE]
     IN /\ nextLife' = l
        /\ occupant' = [occupant EXCEPT ![s] = l]
        /\ deleted' = deleted \cup {l}
        /\ \/ /\ "AddFailLeak" \in Bugs
              /\ regs' = regs \cup {leak}
              /\ UNCHANGED wf
           \/ /\ "AddFailLeak" \notin Bugs
              /\ UNCHANGED regs
              /\ wf' = Flag("addfail", depth > 0)
           \/ /\ "AddFailLeak" \notin Bugs
              /\ Backend = "Suppress"
              /\ regs' = regs \cup {sup}
              /\ wf' = Flag("addfailsup", TRUE)
  /\ reclaimed' = reclaimed \ {s}
  /\ last' = NoDelivery
  /\ UNCHANGED <<alloc, linked, depth, stack, pending, qdel, reused, deep>>

(* The backend's half of kl_watcher_del: kl_event_del on lifetime l's registration.             *)
(* Detach: gone, with any report it held. Suppress: marked removed (a report held or produced     *)
(* later is dropped at the drain, which retires it), or retired at once with nothing in flight.  *)
(* Breach: the descriptor was closed first, and on epoll a registration may survive while the    *)
(* open file lives on (the refused EPOLL_CTL_DEL): it stays, unremoved.                          *)
BackendDel(l) ==
  \/ /\ Backend = "Detach"
     /\ regs' = {r \in regs : r.life # l}
     /\ pending' = {p \in pending : p.life # l}
  \/ /\ Backend = "Suppress"
     /\ regs' = {IF r.life = l THEN [r EXCEPT !.removed = TRUE] ELSE r : r \in regs}
     /\ UNCHANGED pending
  \/ /\ Backend = "Suppress"
     /\ ~HasPending(l)
     /\ regs' = {r \in regs : r.life # l}
     /\ UNCHANGED pending
  \/ /\ Breach
     /\ UNCHANGED <<regs, pending>>

(* kl_watcher_del: unlinked whatever the backend reports; the node quarantined on ctx->retired   *)
(* while a bracket is open, else freed at once. NoQuarantine frees it at once at any depth (M1). *)
Del(s) ==
  /\ s \in linked
  /\ LET l == occupant[s]
         q == depth > 0 /\ "NoQuarantine" \notin Bugs
     IN /\ linked' = linked \ {s}
        /\ alloc' = [alloc EXCEPT ![s] = IF q THEN "quar" ELSE "free"]
        /\ deleted' = deleted \cup {l}
        /\ BackendDel(l)
  /\ qdel' = IF depth > 0 THEN qdel \cup {s} ELSE qdel
  /\ deep' = IF depth >= 3 /\ "nested2" \in Track THEN deep \cup {s} ELSE deep
  /\ stack' = IF depth > 0 /\ "nested" \in Track THEN SetTop([Top EXCEPT !.dels = @ \cup {s}])
              ELSE stack
  /\ last' = NoDelivery
  /\ UNCHANGED <<occupant, depth, nextLife, reclaimed, reused, wf>>

(* The backend produces a report for a registration it still holds (one held report each). A     *)
(* removed one is held only in the Suppress mode: a late report (a poll that fired, an aborted    *)
(* probe's completion).                                                                          *)
FireReg(r) ==
  /\ ~HasPending(r.life)
  /\ pending' = pending \cup {[tag |-> r.tag, life |-> r.life]}
  /\ last' = NoDelivery
  /\ UNCHANGED <<alloc, occupant, linked, depth, stack, regs, nextLife, deleted, qdel, reclaimed,
                 reused, deep, wf>>
Fire == \E r \in regs : FireReg(r)

(* kl_event_ctx_dispatch_begin. At depth > 0 only once the current batch is drained: a callback  *)
(* that runs its own tick (Keel's loops open the bracket right before their wait).               *)
Begin ==
  /\ depth < MaxDepth
  /\ IF depth = 0 THEN TRUE ELSE Top.drained
  /\ depth' = depth + 1
  /\ stack' = Append(stack, [drained |-> FALSE, evs |-> {}, dels |-> {}])
  /\ last' = NoDelivery
  /\ UNCHANGED <<alloc, occupant, linked, regs, pending, nextLife, deleted, qdel, reclaimed,
                 reused, deep, wf>>

(* The wait or drain of the innermost bracket returns any subset S of the held reports (a full   *)
(* batch, a partial one, or none). A report of a registration not removed is returned. A report  *)
(* of a removed one (Suppress) retires it and is dropped unreported; IgnoreRemoved returns it    *)
(* (M2: io_uring w->removed && res <= 0; M3: IOCP without the watcher_removed drop).             *)
DrainSet(S) ==
  /\ LET liveR(p) == \E r \in regs : r.life = p.life /\ ~r.removed
         finals == {p \in S : \E r \in regs : r.life = p.life /\ r.removed}
         out == {p \in S : liveR(p)} \cup (IF "IgnoreRemoved" \in Bugs THEN finals ELSE {})
         batch == {[tag |-> p.tag, life |-> p.life, late |-> p.life \in deleted] : p \in out}
     IN /\ stack' = SetTop([Top EXCEPT !.drained = TRUE, !.evs = batch])
        /\ regs' = {r \in regs : ~\E p \in finals : p.life = r.life}
        /\ pending' = pending \ S
        /\ wf' = Flag("late", \E p \in finals : alloc[p.tag] = "live" /\ occupant[p.tag] # p.life)
  /\ last' = NoDelivery
  /\ UNCHANGED <<alloc, occupant, linked, depth, nextLife, deleted, qdel, reclaimed, reused, deep>>
Drain ==
  /\ depth > 0
  /\ ~Top.drained
  /\ \E S \in SUBSET pending : DrainSet(S)

(* dispatch_watcher on one event of the innermost batch, in any order. The membership scan       *)
(* compares the tag with each linked node's address and dereferences nothing; a tag it does not   *)
(* find is consumed. A tag it finds is delivered to the lifetime now in that slot (on_ready reads *)
(* the node's fd, callback and user_data). NoMembershipCheck delivers without the scan.          *)
Dispatch(e) ==
  /\ depth > 0
  /\ Top.drained
  /\ e \in Top.evs
  /\ stack' = SetTop([Top EXCEPT !.evs = @ \ {e}])
  /\ IF "NoMembershipCheck" \notin Bugs /\ e.tag \notin linked
     THEN /\ last' = NoDelivery
          /\ wf' = Flag("dropped", alloc[e.tag] = "quar" /\ occupant[e.tag] = e.life)
     ELSE /\ last' = [on |-> TRUE, slot |-> e.tag, evLife |-> e.life, toLife |-> occupant[e.tag],
                      st |-> alloc[e.tag]]
          /\ wf' = Flag("legit", e.tag \in reused /\ occupant[e.tag] = e.life
                                 /\ alloc[e.tag] = "live")
  /\ UNCHANGED <<alloc, occupant, linked, depth, regs, pending, nextLife, deleted, qdel, reclaimed,
                 reused, deep>>

(* kl_event_ctx_dispatch_end once the innermost batch is dispatched: the outermost one frees      *)
(* every quarantined node (kl_ctx_reclaim_retired); an inner one frees nothing. InnerReclaim      *)
(* reclaims at every End (the depth test at event_ctx.c:387 dropped).                            *)
End ==
  /\ depth > 0
  /\ Top.drained
  /\ Top.evs = {}
  /\ depth' = depth - 1
  /\ stack' = SubSeq(stack, 1, Len(stack) - 1)
  /\ IF depth = 1 \/ "InnerReclaim" \in Bugs
     THEN /\ alloc' = [s \in Slots |-> IF alloc[s] = "quar" THEN "free" ELSE alloc[s]]
          /\ reclaimed' = IF "reuse" \in Track
                           THEN reclaimed \cup {s \in Slots : alloc[s] = "quar"} ELSE reclaimed
          /\ qdel' = IF depth = 1 THEN {} ELSE qdel
          /\ deep' = IF depth = 1 THEN {} ELSE deep
          /\ UNCHANGED wf
     ELSE /\ UNCHANGED <<alloc, reclaimed, qdel, deep>>
          /\ wf' = [Flag("nested", \E s \in Top.dels : alloc[s] = "quar") EXCEPT
                     !["nested2"] = @ \/ ("nested2" \in Track /\ depth = 2
                                          /\ \E s \in deep : alloc[s] = "quar")]
  /\ last' = NoDelivery
  /\ UNCHANGED <<occupant, linked, regs, pending, nextLife, deleted, reused>>

Next ==
  \/ \E s \in Slots : Add(s)
  \/ \E s \in Slots : AddFail(s)
  \/ \E s \in Slots : Del(s)
  \/ Fire
  \/ Begin
  \/ Drain
  \/ \E e \in Ev : Dispatch(e)
  \/ End

Spec == Init /\ [][Next]_vars

-----------------------------------------------------------------------------
(* Properties *)

\* Stated over lifetimes. A delivered event goes to the lifetime whose registration produced it:
\* no report produced for an ended lifetime reaches a later lifetime in the same slot.
NoStaleWatcherDispatch == last.on => last.evLife = last.toLife

\* An ended lifetime's callback is never invoked again, also for events of the batch being
\* dispatched that were drained before the delete (the contract on kl_watcher_del).
NoDispatchAfterDel == last.on => last.toLife \notin deleted

\* A dispatch never reads a freed block (the scan compares addresses only; a delivery reads the
\* node).
NoUseAfterFree == last.on => last.st # "free"

\* A slot deleted while a bracket is open stays allocated (quarantined) until the OUTERMOST
\* bracket closes (an inner End frees nothing), so no Add in that batch can take it.
QuarantineSound == \A s \in qdel : alloc[s] = "quar"

\* G_del, the backend half of the dispatch contract, as the batches see it: no drained event
\* belongs to a lifetime whose kl_watcher_del returned before the drain. Holds in every config that
\* keeps an assumption mode BECAUSE the backend abstraction is written to meet it; checked so that
\* the controls that drop it (IgnoreRemoved, Breach) are seen to drop it, not to establish it.
GDel == \A i \in 1..Len(stack) : \A e \in stack[i].evs : ~e.late

\* The Detach mode's own claim (checked in Detach configs only): an ended lifetime keeps no
\* registration and no held report. A Suppress backend does not meet it (and need not).
DetachConfirmed ==
  \A l \in deleted : ~(\E r \in regs : r.life = l) /\ ~HasPending(l)

\* Witnesses (expected violated; their flag is kept only when named in Track).
\* A slot deleted inside a batch, held until the outermost End, then taken by a later lifetime.
W_DelInBatchReuse == ~wf["reuse"]
\* A nested batch (depth >= 2) ends with a slot deleted inside it still quarantined: the inner
\* End reclaimed nothing.
W_NestedHeld == ~wf["nested"]
\* Depth 3: a slot deleted in the innermost batch is still quarantined when the second inner End
\* (depth 2 to 1) closes: it was held across two inner Ends.
W_NestedHeld2 == ~wf["nested2"]
\* The membership scan consumes an event of a lifetime deleted earlier in the same batch.
W_StaleDropped == ~wf["dropped"]
\* Suppress: a late report of an ended lifetime is dropped at the drain while its slot already
\* holds a later lifetime (the case M2 / M3 misdeliver).
W_LateSuppressed == ~wf["late"]
\* A legitimate dispatch: an event delivered to its own lifetime in a reused slot.
W_LegitOnReuse == ~wf["legit"]
\* A refused kl_watcher_add inside a bracket: a node allocated and freed again in the same call, at
\* depth > 0 (no quarantine), with no registration left.
W_AddFail == ~wf["addfail"]
\* Suppress: a refused kl_watcher_add that leaves a registration already marked removed (IOCP).
W_AddFailSuppress == ~wf["addfailsup"]
=============================================================================
