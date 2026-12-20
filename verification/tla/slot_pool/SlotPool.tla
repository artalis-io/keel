------------------------------- MODULE SlotPool -------------------------------
(***************************************************************************)
(* The HTTP server's pre-allocated connection slot pool: the free list,    *)
(* the admission credits the accept listener reserves against it, the      *)
(* listener's pause at capacity and its resume when a slot frees, slot     *)
(* identity across reuse (the release generation comp_gen, the server-wide *)
(* suspension generation of KlAsyncToken), and what a holder of a slot     *)
(* reference outside the request's frames (a done_fn, a timer, a watcher)  *)
(* can reach: through a token, through the request pointer's _server_ctx,  *)
(* through the frame authority, or through no check at all.                *)
(*                                                                         *)
(* Several slots and several connections in turn, on the three accept     *)
(* drivers: readiness (Model = "R": KlListener, window 1, the batch's      *)
(* event_gen check), completion with the counted listener (Model = "C":    *)
(* io_uring, IOCP, pollcomp; window 1 or 2), and the autonomous completion *)
(* accept (Model = "A": EFI, lwIP raw: no listener, accept-and-drop).      *)
(*                                                                         *)
(* The per-connection completion lifecycle is NOT modelled again: a slot's *)
(* posted ops are a set of the tenants that posted them, and the slot      *)
(* returns to the pool only once none is outstanding. That, and that every *)
(* taken slot is eventually returned, are comp_conn's guarantees G-SP1 to  *)
(* G-SP5, consumed here as assumptions (README.md, "Assume-guarantee").    *)
(* Everything runs on the server loop's one execution context: each action *)
(* is one atomic loop-thread step. Clients, time, the provider and the     *)
(* holders' work are environment steps that interleave anywhere the code   *)
(* allows.                                                                 *)
(***************************************************************************)

\* Models: (a source file, then the symbols in it this spec abstracts; tools/check_tla_sync.sh fails
\*         when one no longer exists in its file, and when a file changes without this spec or a
\*         recorded "model unchanged" note; see verification/tla/README.md)
\*   src/protocols/http/http_connection.c: kl_internal_http_conn_pool_init kl_internal_http_conn_pool_reserve kl_internal_http_conn_pool_return_credit kl_internal_http_conn_acquire kl_internal_http_conn_release conn_comp_tlsq_reset conn_init_response conn_keepalive_reset _server_ctx comp_gen pool_slot free_list next_free active_count free_credits
\*   src/protocols/http/http_server_core.c: kl_internal_http_server_conn_release kl_internal_http_server_sweep_conn_timeouts request_handling_conn kl_http_request_await_body kl_http_request_send_response kl_http_request_end_keepalive kl_http_request_pause_body kl_http_request_resume_body kl_http_server_stats listen_paused accept_via_listener
\*   src/protocols/http/http_server.c: server_accept_reserve server_accept_release server_accept_arm server_accept_disarm server_accept_on_accept server_accept_listener_start event_gen kl_http_request_peer_cred kl_http_request_peer_label kl_http_request_peer_sockaddr kl_http_request_peer_addr kl_http_request_peer_cert
\*   src/protocols/http/completion_http_server.c: comp_accept_reserve comp_accept_release comp_accept_arm comp_accept_on_accept comp_accept_listener_start comp_setup_accepted comp_on_accept comp_on_read comp_on_write
\*   src/listener.c: kl_slot_lease_release l_reserve l_release_credit l_pump l_on_accepted kl_listener_on_accepted kl_listener_on_accept_failed kl_listener_notify_slot_free
\*   src/protocols/http/async.c: async_lookup async_pending_on kl_async_suspend async_retire kl_async_complete kl_async_cancel kl_async_conn kl_async_suspended async_gen_last
\*   src/protocols/http/http_conn_internal.h: comp_gen async_gen pool_slot slot_lease comp_closing comp_ops kl_http_conn_in_driving_frame
\*   include/keel/async.h: KlAsyncToken kl_async_suspend kl_async_complete kl_async_cancel kl_async_conn
\*   include/keel/http_request.h: _server_ctx kl_http_request_conn kl_http_request_pause_body kl_http_request_resume_body
\*   include/keel/http_connection.h: free_list active_count free_credits kl_http_conn_response
\*   include/keel/listener.h: KlSlotLease kl_slot_lease_release KL_LISTENER_STATE_PAUSED kl_listener_notify_slot_free
\* End of models.
\*
\* Action map (lines at 87b277b8; one line each):
\*   Connect         a client connects: it waits in the kernel backlog (pend)
\*   Poll            R: kl_event_wait returns a batch; event_gen[i] = comp_gen of each connection
\*                   event's slot (http_server.c:771-778); the listen fd's event when armed
\*   DispatchConn    R: one connection event of the batch, skipped when its slot's comp_gen moved
\*                   (http_server.c:891); otherwise the connection's I/O (ConnStep)
\*   DispatchListen  R: the listen fd's event: accept, kl_listener_on_accepted -> l_on_accepted ->
\*                   server_accept_on_accept -> kl_internal_http_conn_acquire, then l_pump (re-arm or PAUSE).
\*                   The code accepts in a loop while the listener stays LISTENING
\*                   (http_server.c:827-878); the model takes one accept per listen event and
\*                   reaches the next through the next Poll (an abstraction: the accepts of one event
\*                   are the same steps with no other event between them)
\*   AcceptC         C: a posted accept completes: comp_on_accept -> kl_listener_on_accepted ->
\*                   comp_accept_on_accept -> comp_setup_accepted -> kl_internal_http_conn_acquire
\*                   (completion_http_server.c:1086), the first receive posted (:1137)
\*   AcceptFailC     C: a posted accept completes failed (comp_on_accept :1220-1232):
\*                   kl_listener_on_accept_failed returns its credit and pumps
\*   AcceptA         A: the autonomous accept (comp_on_accept :1246-1256): a zero lease; a full
\*                   pool drops the connection (comp_setup_accepted :1087-1094)
\*   CompDeliver     C, A: a posted op's completion (comp_on_read :1306 / comp_on_write :1584): a
\*                   closing slot is released by its last completion (:1310-1312); otherwise the
\*                   connection's I/O (ConnStep)
\*   TimeoutRelease  the sweep's release of a slot whose deadline passed
\*                   (kl_internal_http_server_sweep_conn_timeouts, http_server_core.c:894); CLOSED (a free
\*                   slot) and SUSPENDED are skipped (:925-929); R: after the batch
\*   Hangup          a suspension ended by a cancel KEEL makes (the hang-up watch, the deadline
\*                   sweep): async_cancel_close -> kl_internal_http_server_conn_release
\*   SweepNotify     C: the sweep's kl_listener_notify_slot_free on every tick (http_server_core.c:905-909;
\*                   the sweep runs once per kl_internal_http_server_completion_tick, :815)
\*   ArmFailOn/Off   C: a post of an accept fails for a moment (comp_accept_arm returns
\*                   KL_LISTENER_ARM_RETRY: no memory, a full submission queue, the back-off)
\*   HolderTok       a done_fn / timer / on_deadline presents a copied KlAsyncToken:
\*                   kl_async_conn + kl_async_complete or kl_async_cancel (async_lookup, async.c:319)
\*   HolderRaw       the same kind of code, outside every frame, uses a kept KlHttpRequest /
\*                   KlHttpConn pointer: a _server_ctx-guarded call (kl_http_request_pause_body,
\*                   _resume_body, the peer accessors), a frame-guarded writer (request_handling_conn:
\*                   kl_http_request_await_body, _send_response, _end_keepalive), or a call with no
\*                   check (kl_http_conn_response and the kl_http_response_* writers)
\*   FrameUse        the same kept pointer used from inside a frame that drives the slot's CURRENT
\*                   request (a handler, a body reader's on_data, an on_resume reading a global)
\*
\* Operators (the code they stand for):
\*   Acquire         kl_internal_http_conn_acquire (http_connection.c:175-218): pop the free list's head,
\*                   active_count++, async_op = NULL, req memset (_server_ctx NULL)
\*   Release         kl_internal_http_server_conn_release (http_server_core.c:831-867): comp_closing returns
\*                   (:838); a suspension cancelled (:844); comp_ops > 0 defers (:846-850); else
\*                   FreeSlot, then the lease (:851-859)
\*   FreeSlot        kl_internal_http_conn_release (http_connection.c:314-370): comp_gen++ (:347),
\*                   async_op NULL (:361), _server_ctx NULL (:366), pushed on the free list (:367-368)
\*   ReturnCredit    kl_slot_lease_release (listener.c:18) -> server_accept_release /
\*                   comp_accept_release: kl_internal_http_conn_pool_return_credit, kl_listener_notify_slot_free
\*   Pump            l_pump (listener.c:114-179): reserve one credit per accept posted up to the window;
\*                   no credit with nothing posted PAUSEs; ARM_RETRY returns the credit and, with
\*                   nothing posted, PAUSEs
\*   Notify          kl_listener_notify_slot_free (listener.c:292): PAUSED -> LISTENING, then l_pump
\*   ConnStep        the connection's own I/O and its frames: a request head (conn_init_response sets
\*                   _server_ctx, http_connection.c:518), the handler's outcome (answer and keep-alive:
\*                   conn_keepalive_reset clears req, :1668-1681; a pending answer or body; a
\*                   suspension; a close; a write failure that releases another connection), the
\*                   client's FIN
\*   Suspend         kl_async_suspend (async.c:375-430): gen = ++async_gen_last (:405), the token
\*                   names (server, pool_slot, gen)
\*   TokenMatch      async_lookup (async.c:319-326): the slot holds a pending op of that generation

EXTENDS Naturals, Sequences, FiniteSets

CONSTANTS
  Slots,            \* the pool's slots (capacity = Cardinality(Slots))
  Model,            \* "R" readiness, "C" completion with the counted listener, "A" autonomous
  Window,           \* accepts posted at once (1; 2 for IOCP's AcceptEx window)
  MaxClients,       \* clients that connect over the run
  MaxReq,           \* requests per connection
  MaxSusp,          \* suspensions over the run
  NH,               \* holders: work outside the frames that keeps a token or a pointer
  CallerObligation, \* TRUE: a kept pointer is dropped when its request ends (async.h:129-135)
  Track,            \* the reachability facts recorded (witnesses); error facts are always recorded
  Bugs              \* mutations (controls); {} is the code at 74654daf

ASSUME Model \in {"R", "C", "A"} /\ Window \in {1, 2} /\ (Model # "C" => Window = 1)
ASSUME NH \in Nat /\ MaxClients \in Nat /\ MaxReq \in Nat /\ MaxSusp \in Nat

Holders == 1..NH
Cap == Cardinality(Slots)
Listening == Model \in {"R", "C"}
Comp == Model \in {"C", "A"}

Owner == [t : 0..MaxClients, r : 0..MaxReq]
NoOwner == [t |-> 0, r |-> 0]
NoHold == [k |-> "none", s |-> 0, g |-> 0, sid |-> 0, o |-> NoOwner]

\* The facts that are violations of a property; always recorded.
ErrFacts == {"staleEvent", "staleComp", "dropped", "twoTenants", "staleTok", "ctxOnFree",
             "ctxOnIdle", "frameOutside", "crossRaw"}

VARIABLE w   \* the whole server, one record (actions compose by function on it)

vars == <<w>>

W0 ==
     [ st    |-> [s \in Slots |-> "free"],   \* free | idle | busy | susp | closing
        fl    |-> CHOOSE q \in [1..Cap -> Slots] : \A i, j \in 1..Cap : i # j => q[i] # q[j],
        ops   |-> [s \in Slots |-> {}],       \* the tenants whose posted op on s is outstanding
        cgen  |-> [s \in Slots |-> 0],        \* comp_gen
        ctx   |-> [s \in Slots |-> FALSE],    \* req._server_ctx set
        agen  |-> [s \in Slots |-> 0],        \* async_gen of the pending suspension (0 none)
        psid  |-> [s \in Slots |-> 0],        \* ghost: the pending suspension's identity
        gl    |-> 0,                          \* async_gen_last
        ns    |-> 0,                          \* ghost: suspensions started
        own   |-> [s \in Slots |-> NoOwner],  \* ghost: the slot's tenant and its current request
        nt    |-> 0,                          \* tenants so far
        nc    |-> 0,                          \* clients so far
        pend  |-> 0,                          \* clients waiting in the backlog
        lst   |-> IF Listening THEN "LISTENING" ELSE "NONE",
        why   |-> "none",
        inf   |-> 0,                          \* accepts posted, each with its reserved credit
        cr    |-> IF Listening THEN Cap ELSE 0,   \* free_credits
        lease |-> [s \in Slots |-> FALSE],
        af    |-> FALSE,                      \* C: a post of an accept fails now
        ev    |-> {},                         \* R: the batch's connection events
        lev   |-> FALSE,                      \* R: the batch's listen event
        hold  |-> [h \in Holders |-> NoHold],
        seen  |-> {} ]

\* ---------------------------------------------------------------------------------------------
\* The listener (listener.c), on a record x with the fields lst, why, inf, cr, brk.

PumpStep(x) ==
  IF x.brk \/ x.lst # "LISTENING" \/ x.inf >= Window THEN [x EXCEPT !.brk = TRUE]
  ELSE IF x.cr <= 0 /\ "ReserveIgnoresCredit" \notin Bugs
    THEN [x EXCEPT !.brk = TRUE,                             \* backpressure (:126-134)
                   !.lst = IF x.inf = 0 THEN "PAUSED" ELSE x.lst,
                   !.why = IF x.inf = 0 THEN "credit" ELSE x.why]
  ELSE IF Model = "C" /\ x.af
    THEN [x EXCEPT !.brk = TRUE,                             \* a failed post (:150-172; ARM_RETRY :161)
                   !.cr = IF "RetryKeepsCredit" \in Bugs THEN x.cr - 1 ELSE x.cr,
                   !.lst = IF x.inf = 0 THEN "PAUSED" ELSE x.lst,
                   !.why = IF x.inf = 0 THEN "retry" ELSE x.why]
  ELSE [x EXCEPT !.inf = x.inf + 1, !.cr = x.cr - 1]       \* one credit, one accept posted

Pump(v) ==
  IF ~Listening THEN v
  ELSE LET p0 == [lst |-> v.lst, why |-> v.why, inf |-> v.inf, cr |-> v.cr, af |-> v.af,
                  brk |-> FALSE]
           p == PumpStep(PumpStep(p0))                      \* Window <= 2
       IN [v EXCEPT !.lst = p.lst, !.why = p.why, !.inf = p.inf, !.cr = p.cr]

Notify(v) == IF v.lst = "PAUSED" THEN Pump([v EXCEPT !.lst = "LISTENING"]) ELSE Pump(v)

\* kl_slot_lease_release -> the release hook: the credit back, then the listener told.
ReturnCredit(v) ==
  LET v1 == [v EXCEPT !.cr = v.cr + 1]
  IN IF "ReleaseNoNotify" \in Bugs THEN v1 ELSE Notify(v1)

Fact(v, f) == IF f \in ErrFacts \/ f \in Track THEN [v EXCEPT !.seen = v.seen \cup {f}] ELSE v

\* ---------------------------------------------------------------------------------------------
\* The pool.

\* The caller obligation: a pointer kept past its request is dropped when that request ends.
DropRaw(hd, o) ==
  [h \in Holders |-> IF CallerObligation /\ hd[h].k = "raw" /\ hd[h].o = o THEN NoHold ELSE hd[h]]

FreeSlot(v, s) ==
  LET v1 == [v EXCEPT !.st[s] = "free", !.fl = <<s>> \o v.fl, !.cgen[s] = v.cgen[s] + 1,
                      !.ctx[s] = IF "NoCtxClear" \in Bugs THEN v.ctx[s] ELSE FALSE,
                      !.agen[s] = 0, !.psid[s] = 0, !.lease[s] = FALSE,
                      !.hold = DropRaw(v.hold, v.own[s])]
  IN IF Listening /\ v.lease[s] THEN ReturnCredit(v1) ELSE v1

Release(v, s) ==
  IF v.st[s] = "closing" THEN v                                   \* :838
  ELSE LET v1 == [v EXCEPT !.agen[s] = 0, !.psid[s] = 0]          \* :844, on_cancel
       IN IF Comp /\ v.ops[s] # {} /\ "ReleaseIgnoresOps" \notin Bugs
          THEN [v1 EXCEPT !.st[s] = "closing"]                    \* :846-850, cancel posted
          ELSE FreeSlot(v1, s)

Acquire(v, withLease) ==
  LET s == Head(v.fl)
      v1 == [v EXCEPT !.fl = Tail(v.fl), !.st[s] = "idle", !.nt = v.nt + 1,
                      !.own[s] = [t |-> v.nt + 1, r |-> 0], !.ctx[s] = FALSE,
                      !.agen[s] = 0, !.psid[s] = 0,
                      !.ops[s] = IF Comp THEN v.ops[s] \cup {v.nt + 1} ELSE {},
                      !.lease[s] = withLease]
  IN IF v.st[s] # "free" THEN Fact(v1, "twoTenants")
     ELSE IF v.cgen[s] > 0 THEN Fact(v1, "reused") ELSE v1

\* A connection accepted against a reserved credit (R, C).
AcceptCredit(v) ==
  LET v1 == [v EXCEPT !.inf = v.inf - 1, !.pend = v.pend - 1]
  IN IF v.fl # <<>> THEN Pump(Acquire(v1, TRUE))
     ELSE Pump(ReturnCredit(Fact(v1, "dropped")))   \* invariant failure path: fd closed, lease consumed

\* ---------------------------------------------------------------------------------------------
\* A request's frames on slot s (the handler, on_resume): outcomes and what they hand out.

Busy(v, s) == [v EXCEPT !.st[s] = "busy", !.ctx[s] = TRUE]

\* conn_keepalive_reset: the request ends, req cleared (_server_ctx NULL, http_connection.c:1681).
KeepAlive(v, s) ==
  [v EXCEPT !.st[s] = "idle", !.ctx[s] = IF "KeepAliveKeepsCtx" \in Bugs THEN v.ctx[s] ELSE FALSE,
            !.hold = DropRaw(v.hold, v.own[s])]

FreeHolders(v) == {h \in Holders : v.hold[h].k = "none"}

\* The frame may hand a pointer to its request to one free holder (a global, a timer's context).
GiveRaw(v, s, H) ==
  [v EXCEPT !.hold = [h \in Holders |-> IF h \in H
                        THEN [k |-> "raw", s |-> s, g |-> 0, sid |-> 0, o |-> v.own[s]]
                        ELSE v.hold[h]]]

Suspend(v, s, H) ==
  LET gen == IF "TokenCompGen" \in Bugs THEN v.cgen[s] + 1 ELSE v.gl + 1
      sid == v.ns + 1
  IN [v EXCEPT !.st[s] = "susp", !.ctx[s] = TRUE, !.agen[s] = gen, !.psid[s] = sid,
               !.gl = v.gl + 1, !.ns = sid,
               !.hold = [h \in Holders |-> IF h \in H
                           THEN [k |-> "tok", s |-> s, g |-> gen, sid |-> sid, o |-> v.own[s]]
                           ELSE v.hold[h]]]

Repost(v, s) ==
  IF Comp /\ v.st[s] \in {"idle", "busy"} THEN [v EXCEPT !.ops[s] = {v.own[s].t}] ELSE v

\* A frame's outcome for the request on s (already PROCESSING): v has the request in place.
FrameOutcomes(v, s) ==
  { KeepAlive(v, s), Release(v, s) }
  \cup { GiveRaw(Busy(v, s), s, H) : H \in {G \in SUBSET FreeHolders(v) : Cardinality(G) <= 1} }
  \cup (IF v.ns < MaxSusp
        THEN UNION { { GiveRaw(Suspend(v, s, T), s, H) :
                         H \in {G \in SUBSET (FreeHolders(v) \ T) : Cardinality(G) <= 1} } :
                       T \in SUBSET FreeHolders(v) }
        ELSE {})
  \cup { Release(KeepAlive(v, s), b) : b \in {x \in Slots \ {s} : v.st[x] \in {"idle", "busy"}} }

\* The connection's own I/O on s (a readiness event, or a completion): every next state.
ConnStep(v, s) ==
  CASE v.st[s] = "idle" ->
         { v, Release(v, s) }                                           \* nothing; the FIN
         \cup (IF v.own[s].r < MaxReq
               THEN FrameOutcomes([v EXCEPT !.own[s].r = v.own[s].r + 1, !.ctx[s] = TRUE], s)
               ELSE {})
    [] v.st[s] = "busy" ->
         { v, KeepAlive(v, s), Release(v, s) }                          \* answer out; close; FIN
    [] OTHER -> { v }

\* ---------------------------------------------------------------------------------------------
\* Actions.

Connect ==
  /\ w.nc < MaxClients
  /\ w' = [w EXCEPT !.nc = w.nc + 1, !.pend = w.pend + 1]

\* R: a batch: every slot with a connection registered may be reported; the listen fd when armed.
Poll ==
  /\ Model = "R" /\ w.ev = {} /\ ~w.lev
  /\ LET E == {[s |-> s, g |-> w.cgen[s], t |-> w.own[s].t] : s \in {x \in Slots : w.st[x] \in {"idle", "busy"}}}
         L == w.pend > 0 /\ w.inf >= 1 /\ w.lst = "LISTENING"
     IN /\ E # {} \/ L
        /\ w' = [w EXCEPT !.ev = E, !.lev = L]

DispatchConn ==
  /\ Model = "R"
  /\ \E e \in w.ev :
       LET v == [w EXCEPT !.ev = w.ev \ {e}]
           s == e.s
       IN IF w.cgen[s] # e.g /\ "NoEventGen" \notin Bugs
          THEN w' = IF w.st[s] # "free" /\ w.own[s].t # e.t
                    THEN Fact(v, "staleSkipped") ELSE v                 \* http_server.c:891
          ELSE IF w.own[s].t # e.t \/ w.st[s] = "free"
          THEN \E n \in (IF w.st[s] = "free" THEN {Release(v, s)} ELSE ConnStep(v, s)) :
                 w' = Fact(n, "staleEvent")
          ELSE \E n \in ConnStep(v, s) : w' = Repost(n, s)

DispatchListen ==
  /\ Model = "R" /\ w.lev
  /\ LET v == [w EXCEPT !.lev = FALSE]
     IN w' = IF v.inf >= 1 /\ v.pend > 0 THEN AcceptCredit(v) ELSE v

AcceptC ==
  /\ Model = "C" /\ w.inf >= 1 /\ w.pend > 0
  /\ w' = AcceptCredit(w)

AcceptFailC ==
  /\ Model = "C" /\ w.inf >= 1
  /\ w' = Pump(ReturnCredit([w EXCEPT !.inf = w.inf - 1]))

AcceptA ==
  /\ Model = "A" /\ w.pend > 0
  /\ LET v == [w EXCEPT !.pend = w.pend - 1]
     IN w' = IF v.fl # <<>> THEN Acquire(v, FALSE) ELSE Fact(v, "autoDrop")

\* C, A: one posted op of slot s completes, posted by tenant t.
CompDeliverOp(s, t) ==
  /\ Comp /\ t \in w.ops[s]
  /\ LET v == [w EXCEPT !.ops[s] = w.ops[s] \ {t}]
     IN IF w.st[s] = "closing"
        THEN w' = IF v.ops[s] = {} THEN FreeSlot(v, s) ELSE v          \* :1310-1312
        ELSE IF w.st[s] \notin {"idle", "busy"} \/ w.own[s].t # t
        THEN w' = Fact(v, "staleComp")
        ELSE \E n \in ConnStep(v, s) : w' = Repost(n, s)

CompDeliver == \E s \in Slots, t \in 1..MaxClients : CompDeliverOp(s, t)

\* The cancelled op of a closing slot completes (completion_retire L2): the slot's return.
Retire(s) == w.st[s] = "closing" /\ \E t \in w.ops[s] : CompDeliverOp(s, t)

TimeoutRelease(s) ==
  /\ Model # "R" \/ (w.ev = {} /\ ~w.lev)                     \* R: the sweep runs after the batch
  /\ \/ w.st[s] \in {"idle", "busy"}
     \/ ("SweepNoClosedSkip" \in Bugs /\ w.st[s] = "free")
  /\ w' = Release(w, s)

Hangup(s) ==
  /\ w.st[s] = "susp"
  /\ w' = Release(w, s)

EndReq(s) == TimeoutRelease(s) \/ Hangup(s)

SweepNotify ==
  /\ Model = "C"
  /\ Notify(w) # w
  /\ w' = Notify(w)

ArmFailOn == Model = "C" /\ ~w.af /\ w' = [w EXCEPT !.af = TRUE]
ArmFailOff == Model = "C" /\ w.af /\ w' = [w EXCEPT !.af = FALSE]

TokenMatch(v, h) ==
  LET s == v.hold[h].s
  IN /\ v.st[s] = "susp"
     /\ ("TokenNoGen" \in Bugs \/ v.agen[s] = v.hold[h].g)

\* A holder presents its token (kl_async_conn, then kl_async_complete or kl_async_cancel).
HolderTok(h) ==
  /\ w.hold[h].k = "tok"
  /\ LET s == w.hold[h].s
         v == [w EXCEPT !.hold[h] = NoHold]
     IN IF ~TokenMatch(w, h)
        THEN w' = Fact(v, IF w.st[s] = "susp" /\ w.own[s].t # w.hold[h].o.t
                          THEN "tokRefusedReuse" ELSE "tokRefused")
        ELSE LET v1 == IF w.hold[h].sid # w.psid[s] THEN Fact(v, "staleTok") ELSE v
                 v2 == [v1 EXCEPT !.agen[s] = 0, !.psid[s] = 0, !.st[s] = "busy"]   \* PROCESSING
             IN \E n \in {Release(v1, s)} \cup FrameOutcomes(v2, s) : w' = Repost(n, s)

RawFacts(v, h, api, inFrame) ==
  LET s == v.hold[h].s
      o == v.hold[h].o
      acc == CASE api = "ctx"   -> v.ctx[s]
               [] api = "frame" -> v.ctx[s] /\ (inFrame \/ "NoFrameCheck" \in Bugs)
               [] api = "res"   -> TRUE
      \* A later request in progress on the slot (busy, susp): what the use reaches.
      cross == v.st[s] \in {"busy", "susp"} /\ v.own[s] # o
      \* The slot's response freed by the release (kl_http_response_free) and not yet set up again
      \* by a request (conn_init_response): a free slot, or its next tenant before its first request.
      freed == v.st[s] = "free" \/ (v.st[s] = "idle" /\ v.own[s].r = 0)
      \* Between two requests of a connection the response is unbound from the wire on every
      \* model (lines at 309cc233): kl_http_response_reset keeps conn_fd and tls, but
      \* conn_keepalive_reset then sets conn_fd invalid and tls NULL (http_connection.c:1678-1679)
      \* until the next request's conn_init_response binds them again (:526-527). So a kept
      \* pointer's kl_http_response_send is refused on readiness by res_has_wire
      \* (http_response.c:417, read at :670), as a completion-driven slot refuses it by
      \* kl_internal_http_comp_owns_output (:661): nothing reaches the idle connection, the write stays in
      \* the response and the next request's conn_init_response resets it (a lost write).
      between == v.st[s] = "idle" /\ v.own[s].r > 0
      F == IF ~acc THEN (IF api = "ctx" /\ v.st[s] = "idle" THEN {"ctxRefusedIdle"}
                         ELSE IF api = "ctx" THEN {"ctxRefused"}
                         ELSE IF api = "frame" THEN {"frameRefused"} ELSE {})
           ELSE (IF v.st[s] = "free" /\ api = "ctx" THEN {"ctxOnFree"} ELSE {})
                \cup (IF v.st[s] = "idle" /\ api = "ctx" THEN {"ctxOnIdle"} ELSE {})
                \cup (IF api = "res" /\ freed THEN {"resOnFreed"} ELSE {})
                \cup (IF api = "res" /\ between THEN {"resIdleRefused"} ELSE {})
                \cup (IF cross THEN {"crossRaw"} \cup
                         (IF api = "ctx" THEN {"ctxABA"} ELSE IF api = "frame" THEN {"frameABA"} ELSE {"resABA"}) \cup
                         (IF v.own[s].t = o.t THEN {"keepAliveABA"} ELSE {"tenantABA"})
                      ELSE {})
                \cup (IF api = "frame" /\ ~inFrame THEN {"frameOutside"} ELSE {})
  IN { f \in F : f \in ErrFacts \/ f \in Track }

\* A kept pointer used outside every frame (a timer, a watcher, a done_fn).
HolderRaw(h) ==
  /\ w.hold[h].k = "raw"
  /\ \E api \in {"ctx", "frame", "res"} :
       w' = [w EXCEPT !.hold[h] = NoHold, !.seen = w.seen \cup RawFacts(w, h, api, FALSE)]

\* A kept pointer used inside a frame that drives the slot's current request.
FrameUse(h) ==
  /\ w.hold[h].k = "raw"
  /\ w.st[w.hold[h].s] = "busy"
  /\ \E api \in {"ctx", "frame", "res"} :
       w' = [w EXCEPT !.hold[h] = NoHold, !.seen = w.seen \cup RawFacts(w, h, api, TRUE)]

Next ==
  \/ Connect \/ Poll \/ DispatchConn \/ DispatchListen
  \/ AcceptC \/ AcceptFailC \/ AcceptA \/ CompDeliver
  \/ \E s \in Slots : TimeoutRelease(s) \/ Hangup(s)
  \/ SweepNotify \/ ArmFailOn \/ ArmFailOff
  \/ \E h \in Holders : HolderTok(h) \/ HolderRaw(h) \/ FrameUse(h)

\* The started server: kl_listener_start's l_pump has posted up to the window.
Init == w = Pump(W0)

Spec == Init /\ [][Next]_vars

\* ---------------------------------------------------------------------------------------------
\* Fairness (README.md, "Liveness"). Each assumption on its own, so a Limit config can drop one.

\* The loop runs: a batch is taken and dispatched (readiness).
LoopFair == WF_vars(Poll) /\ WF_vars(DispatchConn) /\ WF_vars(DispatchListen)
\* Every slot taken is eventually given back. Two assumptions under one formula, by driver (README,
\* "Liveness"): on completion (C, A) comp_conn's G-SP4; on readiness (R) A-R-END, the readiness
\* sweep's read, header and body deadlines (kl_internal_http_server_sweep_conn_timeouts with
\* completion_loop 0, called every iteration, http_server.c:1023) and a suspension ended by the
\* application, its deadline or the hang-up; comp_conn does not cover readiness. Strong: on readiness
\* the sweep that ends it runs only between batches, so the end is enabled intermittently.
EndFair == \A s \in Slots : SF_vars(EndReq(s))
\* completion_retire L2 through G-SP4: the cancelled op of a closing slot completes.
RetireFair == \A s \in Slots : WF_vars(Retire(s))
\* A transient accept-post failure clears (weak), and the sweep runs at a moment a post succeeds
\* (strong: the failure may come back between sweeps).
RetryFair == WF_vars(ArmFailOff) /\ SF_vars(SweepNotify /\ ~w.af)

FairSpec    == Spec /\ LoopFair /\ EndFair /\ RetireFair /\ RetryFair
NoEndSpec   == Spec /\ LoopFair /\ RetireFair /\ RetryFair
NoLoopSpec  == Spec /\ EndFair /\ RetireFair /\ RetryFair
NoRetireSpec == Spec /\ LoopFair /\ EndFair /\ RetryFair
NoRetrySpec == Spec /\ LoopFair /\ EndFair /\ RetireFair

\* ---------------------------------------------------------------------------------------------
\* Properties.

TypeOK ==
  /\ w.st \in [Slots -> {"free", "idle", "busy", "susp", "closing"}]
  /\ w.fl \in Seq(Slots)
  /\ w.ops \in [Slots -> SUBSET (1..MaxClients)]
  /\ w.ctx \in [Slots -> BOOLEAN]
  /\ w.own \in [Slots -> Owner]
  /\ w.lst \in {"LISTENING", "PAUSED", "NONE"}
  /\ w.inf \in 0..Window
  /\ w.hold \in [Holders -> [k : {"none", "tok", "raw"}, s : Slots \cup {0}, g : Nat, sid : Nat, o : Owner]]

Held == {s \in Slots : w.st[s] # "free"}

\* The free list holds each free slot exactly once and nothing else.
FreeListSound ==
  /\ \A i, j \in 1..Len(w.fl) : i # j => w.fl[i] # w.fl[j]
  /\ {w.fl[i] : i \in 1..Len(w.fl)} = {s \in Slots : w.st[s] = "free"}

\* No acquire hands out a slot a tenant still holds.
NoTwoTenants == "twoTenants" \notin w.seen

\* The cap: every accepted connection holds one of Cap credits (free, reserved by a posted accept,
\* or leased to a slot that is not free).
CreditBalance ==
  Listening =>
    /\ w.cr >= 0
    /\ w.cr + w.inf + Cardinality({s \in Slots : w.lease[s]}) = Cap
    /\ \A s \in Slots : w.lease[s] <=> w.st[s] # "free"

\* A credit-backed accept always finds a free slot (no accept-and-drop on R and C).
AcquireFindsSlot == "dropped" \notin w.seen

\* G-SP3 and the pool's own part: a free slot holds no op, no suspension, no request, no lease.
FreeSlotClean ==
  \A s \in Slots : w.st[s] = "free" =>
    w.ops[s] = {} /\ w.agen[s] = 0 /\ ~w.ctx[s] /\ ~w.lease[s]

\* A token async_lookup would accept names the suspension pending on its slot, never an earlier
\* one of the slot or of its earlier tenants.
StaleTokenNeverResolves ==
  \A h \in Holders : (w.hold[h].k = "tok" /\ TokenMatch(w, h)) => w.hold[h].sid = w.psid[w.hold[h].s]

\* R: no event captured before its slot was released reaches the slot's next tenant.
NoStaleEventDispatch == "staleEvent" \notin w.seen

\* C, A: no completion of an op posted by an earlier tenant reaches the slot (G-SP1, G-SP2 in use).
NoStaleCompletion == "staleComp" \notin w.seen

\* A paused listener has no credit to post with, unless a post failed for the moment.
PauseJustified == w.lst = "PAUSED" => (w.cr <= 0 \/ w.why = "retry")

\* _server_ctx: no guarded call through a kept request pointer acts on a free slot.
CtxRefusesReleased == "ctxOnFree" \notin w.seen

\* _server_ctx: no guarded call through a kept request pointer acts on a connection between two
\* requests (the keep-alive reset's clear).
CtxRefusesIdle == "ctxOnIdle" \notin w.seen

\* The frame authority: no request writer acts through a pointer used outside a driving frame.
OutsideFrameRefused == "frameOutside" \notin w.seen

\* The caller obligation restated, not derived: no use of a kept pointer reaches its slot after its
\* request ended (a later request in progress; between requests the send is refused, resIdleRefused).
\* It holds in the configs that assume the obligation, and fails without it (MC_Limit_RawPointerKept*).
NoCrossTenantRawWrite == "crossRaw" \notin w.seen

\* Liveness.
Armed == w.lst = "LISTENING" /\ w.inf >= 1
ReleasedAcquirable == \A s \in Slots : (w.st[s] = "free") ~> (w.st[s] # "free" \/ Armed)
PausedResumes == (w.lst = "PAUSED") ~> (w.lst = "LISTENING")

\* Witnesses (expected violated: the situation is reachable).
W_SlotReused == "reused" \notin w.seen
W_PausedAtCap == ~(w.lst = "PAUSED" /\ w.why = "credit" /\ Held = Slots)
W_RetryPause == ~(w.lst = "PAUSED" /\ w.why = "retry" /\ w.cr > 0)
W_StaleEventSkipped == "staleSkipped" \notin w.seen
W_TokenRefusedAfterReuse == "tokRefusedReuse" \notin w.seen
W_CtxRefused == "ctxRefused" \notin w.seen
W_CtxRefusedIdle == "ctxRefusedIdle" \notin w.seen
W_ResIdleRefused == "resIdleRefused" \notin w.seen
W_FrameRefused == "frameRefused" \notin w.seen
W_CtxABA == "ctxABA" \notin w.seen
W_FrameABA == "frameABA" \notin w.seen
W_ResABA == "resABA" \notin w.seen
W_KeepAliveABA == "keepAliveABA" \notin w.seen
W_TenantABA == "tenantABA" \notin w.seen
W_ClosingDeferred == ~\E s \in Slots : w.st[s] = "closing"
W_AutoDrop == "autoDrop" \notin w.seen
W_ResOnFreed == "resOnFreed" \notin w.seen

==============================================================================
