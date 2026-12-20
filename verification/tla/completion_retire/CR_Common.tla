------------------------------ MODULE CR_Common ------------------------------
\* What the three backend refinements share: the op layouts, the state every backend has (the
\* user-space record of an op, the KlCompLife tokens, the loop's phase, the HTTP slot, the ghosts
\* the core mapping reads), the helpers that retire ops and release token references, and the
\* actions that are not a backend's (the owner's token release, the HTTP sweep's release, the pool
\* free, the teardown entry points). Each backend module (CR_IoUring, CR_Iocp, CR_Pollcomp) extends
\* this one with its own transitions; their Models: blocks and action maps cite the code.
\*
\* Models:
\*   src/completion_life.c: kl_internal_comp_life_create kl_internal_comp_life_retain kl_internal_comp_life_release kl_internal_comp_life_mark_dead refs on_final
\*   src/completion_core.c: kl_internal_comp_run kl_internal_comp_drain comp_conn_dispatch kl_internal_comp_life_dispatch kl_internal_comp_life_release retain_life KL_COMP_CONNECT keel__event_dispatch_connect
\*   src/event_ctx.c: kl_event_ctx_teardown_begin kl_event_ctx_free kl_event_del kl_event_close dispatch_depth kl_watcher_del connect_posted kl_internal_comp_cancel keel__event_dispatch_connect keel__watcher_connect_posted
\*   src/completion_dispatch.c: kl_internal_comp_post_connect keel__watcher_connect_posted
\*   src/protocols/http/http_server_core.c: kl_event_ctx_teardown_begin kl_http_server_free kl_internal_http_comp_quiesce_accepts kl_event_ctx_free listen_fd kl_internal_http_server_sweep_conn_timeouts comp_ops kl_internal_http_server_conn_release carry_due kl_internal_http_conn_carry_clear
\*   src/protocols/http/completion_http_server.c: kl_internal_http_comp_quiesce_accepts kl_internal_comp_shutdown_accepts KL_COMP_ACCEPT kl_internal_comp_life_release kl_internal_comp_post_recv comp_recv_posted comp_on_read comp_on_write comp_closing kl_internal_http_conn_carry_mark kl_internal_http_conn_resumed_this_iteration
\*   include/keel/http_server.h: kl_http_server_free
\* End of models.
EXTENDS Integers, Sequences, FiniteSets

CONSTANTS
  Layout,   \* names the ops (Kinds below)
  Bug,      \* "none" (the code at 26a31684), or one regression (see the README)
  NAddr     \* record addresses: >= the number of ops = no reuse (each op its own); fewer = reuse

(* An op: its kind, and its generation: the tenant of the HTTP slot (a stream receive or send), or
   the KlCompLife token (a token-pinned receive) it belongs to. Generation 2 exists only after
   generation 1's slot was released (the next tenant) or its token freed and a new one created at the
   same address. Kinds:
     "recv"  a stream receive into the slot's read_buf (caller storage)
     "drecv" a receive into a buffer a KlCompLife token pins (datagram; IOCP pipe read)
     "send"  a send from a backend-owned copy; a partial send re-posts its tail
     "acc"   an accept         "conn"  an outbound connect
     "watch" a readiness watch (io_uring POLL_ADD, IOCP probe) *)
LayoutOps ==
  CASE Layout = "recv"        -> <<<<"recv", 1>>>>
    [] Layout = "send"        -> <<<<"send", 1>>>>
    [] Layout = "ssend"       -> <<<<"send", 1>>>>     \* a plain socket send (io_uring: K3)
    [] Layout = "drecv"       -> <<<<"drecv", 1>>>>
    [] Layout = "pipe"        -> <<<<"drecv", 1>>>>    \* an IOCP pipe read (self-queues a failed issue)
    [] Layout = "acc"         -> <<<<"acc", 1>>>>
    [] Layout = "conn"        -> <<<<"conn", 1>>>>
    [] Layout = "recv_send"   -> <<<<"recv", 1>>, <<"send", 1>>>>
    [] Layout = "recv_watch"  -> <<<<"recv", 1>>, <<"watch", 1>>>>
    [] Layout = "send_watch"  -> <<<<"send", 1>>, <<"watch", 1>>>>
    [] Layout = "drecv_send"  -> <<<<"drecv", 1>>, <<"send", 1>>>>
    [] Layout = "drecv_watch" -> <<<<"drecv", 1>>, <<"watch", 1>>>>
    [] Layout = "acc_recv"    -> <<<<"acc", 1>>, <<"recv", 1>>>>
    [] Layout = "acc_drecv"   -> <<<<"acc", 1>>, <<"drecv", 1>>>>
    [] Layout = "acc_send"    -> <<<<"acc", 1>>, <<"send", 1>>>>
    [] Layout = "conn_watch"  -> <<<<"conn", 1>>, <<"watch", 1>>>>
    [] Layout = "recv_drecv_conn" -> <<<<"recv", 1>>, <<"drecv", 1>>, <<"conn", 1>>>>
    \* identity reuse: the slot's next tenant posts a receive into the same read_buf slot
    [] Layout = "recv_recv2"  -> <<<<"recv", 1>>, <<"recv", 2>>>>
    \* identity reuse: a second token at the address of the first, with its own receive
    [] Layout = "drecv_drecv2" -> <<<<"drecv", 1>>, <<"drecv", 2>>>>
Ops == 1..Len(LayoutOps)
K(o)   == LayoutOps[o][1]
Gen(o) == LayoutOps[o][2]
CallerBuf == {o \in Ops : K(o) \in {"recv", "drecv"}}
DRecv     == {o \in Ops : K(o) = "drecv"}
MaxParts  == 1            \* one re-post per op: a partial send's tail, a watch re-arm
SocketSend == Layout = "ssend"
Pipe       == Layout = "pipe"
\* The ops of the HTTP slot: its stream receives and sends, by tenant.
ConnOps  == {o \in Ops : K(o) \in {"recv", "send"}}
HttpConn == \E o \in Ops : K(o) = "recv"
Tenant2  == \E o \in ConnOps : Gen(o) = 2
Token2   == \E o \in DRecv : Gen(o) = 2
Server   == \E o \in Ops : K(o) = "acc"   \* a layout with an accept is a server's loop
Reuse    == NAddr < Len(LayoutOps)

VARIABLES
  \* the provider side and the backend's request marks (per backend; a backend leaves the ones it
  \* does not have unchanged): kst the op's request state, neut (io_uring) its queued SQE is a NOP,
  \* inval its descriptor was closed, abort its user-space cancel mark, kill the provider will end it
  \* with a cancel, csq / ccq (io_uring) its ASYNC_CANCEL queued / its CQE waiting
  kst, neut, inval, abort, kill, csq, ccq,
  \* the user-space record: trk "no" | "yes" (tracked) | "done" (retired) | "kept" (retained);
  \* rec backend storage "none" | "live" | "freed" | "kept"; nret retirements; how the last terminal
  \* outcome; parts re-posts used; holds a KlCompLife reference; wdead (connect) the watcher the
  \* connect was posted with was deleted (kl_watcher_del: WatcherDel, in each backend)
  trk, rec, nret, how, parts, holds, wdead,
  \* KlCompLife: refs of the token now at the address, its owner's reference, on_final runs, the
  \* caller buffers; tgen the logical token at the address (0: freed), otok the token an op retained
  lref, owner, finals, cbuf, tgen, otok,
  \* the loop: lp "run" | "prefree" (no more drains, only the free) | "closing" | "closed"; prep the
  \* close's first pass; past its bound passed; quiescing (IOCP, sticky); squiesce the server's accept
  \* quiesce began; pool the connection pool's read buffers
  lp, prep, past, quiescing, squiesce, pool,
  \* the fork()ed child (io_uring), its interference, a stale request, loop-wide events, per-op events
  child, intf, stale, ev, oev,
  \* teardown begun, the -EBADR latch (io_uring), the server free begun, the child's hook ran, ops
  \* whose owner closed the descriptor while the request was still queued, with the loop running
  \* on (io_uring: the cancel neutered the request first, #565), the cancel's acknowledgement, the HTTP
  \* slot released to its next tenant
  tdown, cqd, freeing, ctd, ccl, cans, crel,
  \* ghosts for the core: exposed (ever handed to the provider), ocomp (own completion observed),
  \* creqg (cancellation requested, by any cancel or neuter); identity: raddr the record address an
  \* op's completion carries, rocc the op each address holds; selfq (IOCP pipe) the post queued
  \* its own completion packet
  exposed, ocomp, creqg, raddr, rocc, selfq

kv == <<kst, neut, inval, abort, kill, csq, ccq>>
uv == <<trk, rec, nret, how, parts, holds, wdead>>
lv == <<lref, owner, finals, cbuf, tgen, otok>>
pv == <<lp, prep, past, quiescing, squiesce, pool>>
gv == <<child, intf, stale, ev, oev>>
tv == <<tdown, cqd, freeing, ctd, ccl, cans, crel>>
xv == <<exposed, ocomp, creqg, raddr, rocc, selfq>>
vars == <<kv, uv, lv, pv, gv, tv, xv>>

Tracked == {o \in Ops : trk[o] = "yes"}

CommonInit ==
  /\ kst = [o \in Ops |-> "none"] /\ neut = [o \in Ops |-> FALSE] /\ inval = [o \in Ops |-> FALSE]
  /\ abort = [o \in Ops |-> FALSE] /\ kill = [o \in Ops |-> FALSE]
  /\ csq = [o \in Ops |-> "none"] /\ ccq = [o \in Ops |-> "none"]
  /\ trk = [o \in Ops |-> "no"] /\ rec = [o \in Ops |-> "none"] /\ nret = [o \in Ops |-> 0]
  /\ how = [o \in Ops |-> "none"] /\ parts = [o \in Ops |-> 0] /\ holds = [o \in Ops |-> FALSE]
  /\ wdead = [o \in Ops |-> FALSE]
  /\ lref = 1 /\ owner = TRUE /\ finals = 0 /\ cbuf = [o \in Ops |-> "live"]
  /\ tgen = 1 /\ otok = [o \in Ops |-> 0]
  /\ lp = "run" /\ prep = FALSE /\ past = FALSE /\ quiescing = FALSE /\ squiesce = FALSE
  /\ pool = "live"
  /\ child = "none" /\ intf = FALSE /\ stale = FALSE /\ ev = {} /\ oev = [o \in Ops |-> {}]
  /\ tdown = FALSE /\ cqd = FALSE /\ freeing = FALSE /\ ctd = FALSE /\ ccl = {} /\ crel = FALSE
  /\ cans = [o \in Ops |-> "none"]
  /\ exposed = [o \in Ops |-> FALSE] /\ ocomp = [o \in Ops |-> FALSE]
  /\ creqg = [o \in Ops |-> FALSE] /\ raddr = [o \in Ops |-> 0]
  /\ rocc = [a \in 1..Len(LayoutOps) |-> 0] /\ selfq = [o \in Ops |-> FALSE]

(* ------------------------------------------------------------- record addresses ------ *)
\* With NAddr >= the number of ops each op has its own address (no reuse); with fewer, a post takes
\* the lowest free one, and a reclaimed op's address may be handed to a later op.
Addrs == 1..(IF Reuse THEN NAddr ELSE Len(LayoutOps))
CanAlloc == \E a \in Addrs : rocc[a] = 0
AllocAddr(o) == IF Reuse THEN CHOOSE a \in Addrs : rocc[a] = 0 /\ \A b \in Addrs : rocc[b] = 0 => a <= b
                ELSE o
\* The record address the op's completion carries still names it.
RID(o) == raddr[o] = 0 \/ rocc[raddr[o]] = o
\* Free the addresses of the ops in S (their records are reclaimed).
FreeAddrs(S) == [a \in DOMAIN rocc |-> IF \E o \in S : raddr[o] = a /\ rocc[a] = o THEN 0 ELSE rocc[a]]

(* ---------------------------------------------------------------- KlCompLife ------- *)
\* The reference an op holds names the token now at the address.
TID(o) == ~holds[o] \/ otok[o] = tgen

(* Release n references through the token address (kl_internal_comp_life_release): whatever token is there
   now. The final one runs on_final, which frees the buffers that token pins and the token itself. *)
LifeRel(n) ==
  /\ lref' = lref - n
  /\ LET fire == n > 0 /\ lref > 0 /\ lref - n <= 0 IN
     /\ finals' = IF fire THEN finals + 1 ELSE finals
     /\ cbuf' = IF fire THEN [o \in Ops |-> IF o \in DRecv /\ Gen(o) = tgen THEN "freed" ELSE cbuf[o]]
                ELSE cbuf
     /\ tgen' = IF fire THEN 0 ELSE tgen

(* A terminal outcome h for every op in S. Every outcome but "retain" is a retirement (nret + 1).
   Its record goes to trkTo / recTo (a freed record frees its address); when rel, the token reference
   it holds is released (mult times: the event-transfer regression releases twice). *)
Retire(S, h, trkTo, recTo, rel, mult) ==
  /\ nret' = [o \in Ops |-> IF o \in S /\ h # "retain" THEN nret[o] + 1 ELSE nret[o]]
  /\ how' = [o \in Ops |-> IF o \in S THEN h ELSE how[o]]
  /\ trk' = [o \in Ops |-> IF o \in S THEN trkTo ELSE trk[o]]
  /\ rec' = [o \in Ops |-> IF o \in S THEN recTo ELSE rec[o]]
  /\ rocc' = IF recTo = "freed" THEN FreeAddrs(S) ELSE rocc
  /\ LET R == IF rel THEN {o \in S : holds[o]} ELSE {} IN
     /\ holds' = [o \in Ops |-> IF o \in R THEN FALSE ELSE holds[o]]
     /\ LifeRel(Cardinality(R) * mult)
  /\ UNCHANGED otok

(* The provider touches op o's storage (a request runs, a completion is written): a use after
   reclamation when its backend storage, or the caller storage it targets, is already gone. *)
UseMark(o) == IF rec[o] = "freed" \/ (o \in CallerBuf /\ cbuf[o] = "freed") THEN {"uar"} ELSE {}

(* The common part of a post: the op becomes tracked with live storage at its record address; a
   token-pinned receive takes a reference on the token of its generation (TokenNoRefAtPost: the
   reference is not taken, the op still carries the pointer and releases one at its end). *)
PostCommon(o) ==
  /\ IF trk[o] = "no"
       THEN /\ CanAlloc
            /\ raddr' = [raddr EXCEPT ![o] = AllocAddr(o)]
            /\ rocc' = [rocc EXCEPT ![AllocAddr(o)] = o]
       ELSE UNCHANGED <<raddr, rocc>>
  /\ trk' = [trk EXCEPT ![o] = "yes"] /\ rec' = [rec EXCEPT ![o] = "live"]
  /\ parts' = IF trk[o] = "yes" THEN [parts EXCEPT ![o] = @ + 1] ELSE parts
  /\ IF K(o) = "drecv"
       THEN /\ holds' = [holds EXCEPT ![o] = TRUE] /\ otok' = [otok EXCEPT ![o] = tgen]
            /\ lref' = IF Bug = "TokenNoRefAtPost" THEN lref ELSE lref + 1
       ELSE UNCHANGED <<holds, lref, otok>>
  /\ UNCHANGED <<nret, how, wdead, owner, finals, cbuf, tgen>>

(* The guards every backend's post shares. *)
PostAllowed(o) ==
  /\ lp = "run" /\ ~squiesce
  /\ K(o) = "drecv" => owner /\ tgen = Gen(o)       \* the token's owner posts while it is alive
  /\ (o \in ConnOps /\ Gen(o) = 1) => ~crel         \* a released tenant posts nothing more
  /\ (o \in ConnOps /\ Gen(o) = 2) => crel          \* the next tenant holds the slot once released

(* ---------------------------------------------------- actions no backend owns ------ *)

OwnerRelease ==
  /\ DRecv # {} /\ owner /\ owner' = FALSE /\ LifeRel(1)
  /\ UNCHANGED <<kv, uv, otok, pv, gv, tv, xv>>

(* A new KlCompLife token at the address of the one on_final freed: the datagram (or pipe) is
   reopened, with a token of the same size from the same allocator. *)
OwnerRecreate ==
  /\ Token2 /\ lp = "run" /\ tgen = 0 /\ ~owner /\ finals = 1
  /\ tgen' = 2 /\ owner' = TRUE /\ lref' = 1
  /\ UNCHANGED <<finals, cbuf, otok>>
  /\ UNCHANGED <<kv, uv, pv, gv, tv, xv>>

PoolFree ==
  /\ lp = "closed" /\ pool = "live"
  /\ pool' = "freed"
  /\ cbuf' = [o \in Ops |-> IF K(o) = "recv" THEN "freed" ELSE cbuf[o]]
  /\ UNCHANGED <<kv, uv, lref, owner, finals, tgen, otok>>
  /\ UNCHANGED <<lp, prep, past, quiescing, squiesce>> /\ UNCHANGED <<gv, tv, xv>>

(* The HTTP sweep's release of a timed-out connection without a cancel
   (kl_internal_http_server_sweep_conn_timeouts, http_server_core.c:1090-1094 at 1ea68028): a body read with
   no receive posted, not marked for the carry pass and not owed a 408, goes to
   kl_internal_http_server_conn_release (:831), which returns the slot to the pool only with comp_ops == 0
   (:846-850; otherwise it cancels and the last completion releases). The slot, and the read_buf its
   stream receive lands in, go to the next tenant. comp_ops counts every op the tenant posted
   (comp_conn's OpsAccounted: an input), so the guard is "no op of the tenant is tracked".
   A receive the carry deferred (kl_internal_comp_post_recv returning 0 without posting,
   completion_http_server.c:102-109) is no op: nothing tracked, nothing to retire.
   SweepReleasePosted: the release ignores the count. *)
SweepRelease ==
  /\ HttpConn /\ lp = "run" /\ ~crel
  /\ Bug = "SweepReleasePosted" \/ \A o \in ConnOps : Gen(o) = 1 => trk[o] # "yes"
  /\ crel' = TRUE
  /\ cbuf' = [o \in Ops |-> IF K(o) = "recv" /\ Gen(o) = 1 THEN "freed" ELSE cbuf[o]]
  /\ UNCHANGED <<kv, uv, lref, owner, finals, tgen, otok, pv, gv, xv>>
  /\ UNCHANGED <<tdown, cqd, freeing, ctd, ccl, cans>>

(* kl_event_ctx_teardown_begin: kl_http_server_free calls it first (http_server_core.c:483 at
   1ea68028), an embedder tearing objects down calls it before the first of them, kl_event_ctx_free
   calls it again. *)
TeardownBegin ==
  /\ lp = "run" /\ ~tdown /\ ~Server
  /\ tdown' = TRUE
  /\ UNCHANGED <<kv, uv, lv, pv, gv, cqd, freeing, ctd, ccl, cans, crel, xv>>

(* kl_http_server_free is entered: its first statement is the teardown hook, so the free and the hook
   are one step; HookAfterCallbacks moves the hook after the callbacks. *)
FreeBegin ==
  /\ lp = "run" /\ ~freeing /\ (Server \/ Bug = "HookAfterCallbacks")
  /\ freeing' = TRUE
  /\ tdown' = IF Bug = "HookAfterCallbacks" THEN tdown ELSE TRUE
  /\ UNCHANGED <<kv, uv, lv, pv, gv, cqd, ctd, ccl, cans, crel, xv>>

(* A teardown callback the free runs (on_cancel from kl_internal_async_cancel_all, a session end): only its
   order against the hook (checked in the one-op layouts). *)
FreeCallback ==
  /\ lp = "run" /\ freeing /\ ~squiesce /\ ev \cap {"cbAfterHook", "cbBeforeHook"} = {}
  /\ Len(LayoutOps) = 1
  /\ tdown \/ Bug = "HookAfterCallbacks"
  /\ ev' = ev \cup (IF tdown THEN {"cbAfterHook"} ELSE {"cbBeforeHook"})
  /\ UNCHANGED <<kv, uv, lv, pv, child, intf, stale, oev, tv, xv>>

CommonStep ==
  \/ OwnerRelease \/ OwnerRecreate \/ PoolFree \/ SweepRelease
  \/ TeardownBegin \/ FreeBegin \/ FreeCallback

(* ----------------------------------------------------- shared property pieces ------- *)

TypeCommon ==
  /\ trk \in [Ops -> {"no", "yes", "done", "kept"}]
  /\ rec \in [Ops -> {"none", "live", "freed", "kept"}]
  /\ cbuf \in [Ops -> {"live", "freed"}]
  /\ nret \in [Ops -> 0..3]
  /\ lref \in -4..8 /\ finals \in 0..3 /\ tgen \in 0..2
  /\ lp \in {"run", "prefree", "closing", "closed"}
  /\ cans \in [Ops -> {"none", "ack", "miss"}]

\* KlCompLife balance: the token at the address has refs = its owner + the ops holding one through
\* it; on_final runs once per token, exactly when its count reaches 0.
LifeBalance ==
  /\ lref >= 0
  /\ tgen # 0 => lref = (IF owner THEN 1 ELSE 0) + Cardinality({o \in DRecv : holds[o] /\ otok[o] = tgen})
  /\ tgen = 0 => ~owner /\ lref = 0
  /\ tgen = 1 => finals = 0
  /\ tgen = 2 => finals = 1
  /\ tgen = 0 => finals >= 1
  /\ \A o \in DRecv : cbuf[o] = "freed" => (Gen(o) # tgen \/ tgen = 0)

\* A connect's completion is never dispatched to the watcher deleted under it (whose node a later
\* watcher may take).
NoDispatchToDetached == "dispDeadWatcher" \notin ev

\* A delete of a connect's watcher, while the connect is posted, cancels it (kl_watcher_del cancels
\* when it finds the watcher's connect_posted mark, which the successful post set and only the
\* connect's dispatch clears; event_ctx.c). Every backend's WatcherDel is checked against it;
\* DelNoCancel is the delete without the cancel.
DelImpliesCancel == \A o \in Ops : K(o) = "conn" /\ wdead[o] => abort[o]

\* Maintainer property: the teardown hook precedes every teardown callback.
OwnershipBeforeCallbacks == "cbBeforeHook" \notin ev

\* The close's give-up is complete: a returned close reclaimed every op (expected NOT to hold where a
\* backend retains: the Limit configs of retention).
ClosedReclaimsAll == lp = "closed" => \A o \in Ops : trk[o] # "kept"

(* Witnesses shared by the backends (each W_* is violated exactly when its situation is reachable). *)
\* A record address handed to a later op once the earlier op was retired and reclaimed.
W_RecordAddressReused == ~(\E o, p \in Ops : o # p /\ raddr[o] = raddr[p] /\ raddr[o] # 0
                                             /\ trk[o] = "done" /\ trk[p] # "no")
\* A second KlCompLife token at the first one's address, after the first token's receive retired.
W_TokenAddressReused == ~(tgen = 2 /\ \E o \in DRecv : Gen(o) = 1 /\ trk[o] = "done" /\ nret[o] = 1)
\* The HTTP slot's next tenant posted on it after the earlier tenant's receive retired.
W_SlotReusedAfterRetire == ~(crel /\ \E o, p \in ConnOps : Gen(o) = 1 /\ Gen(p) = 2 /\ trk[o] = "done"
                                                           /\ trk[p] # "no")
=============================================================================
