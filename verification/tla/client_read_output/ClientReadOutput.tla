------------------------ MODULE ClientReadOutput ------------------------
\* Bounded composed refinement of one public async receive exchange after upload.
\* Models:
\*   src/protocols/http/http_client_async.c: async_handle_receiving cli_recv_yield cli_recv_continue cli_cancel_recv_timers kl_http_client_cancel kl_http_client_free KL_HTTP_CLIENT_RECV_READ_BUDGET
\*   src/protocols/http/http_client_common.c: observed_tls_begin observed_tls_read kl_internal_tls_observer_output
\*   src/protocols/http/http_client_sync.c: sync_tls_read sync_tls_input_step sync_tls_output_step sync_tls_stage
\*   src/tls_io_observer.h: tls_observe_result tls_observe_send
\* End of models.
EXTENDS Naturals, Sequences
CONSTANTS Capacity, Window, StageCap, Chunk, Flight, Reply, StartFed, AllowCancel, AllowDeadline, AllocFail, Bug
VARIABLE s
vars == <<s>>
Min(a,b) == IF a<b THEN a ELSE b
B(v) == IF v THEN 1 ELSE 0
Take(q,n) == SubSeq(q,1,n)
Drop(q,n) == SubSeq(q,n+1,Len(q))
IDs(n) == [i \in 1..n |->i]
Active == s.mode="active" /\ ~s.freed
\* Terminal abandonment is explicit and conservative: output merely accepted by
\* the local transport is not credited as received by the independent peer.
Stop(t,why,callback) == [t EXCEPT !.mode=why, !.wake=FALSE, !.rd=FALSE, !.wr=FALSE,
 !.timer=IF (why="cancel" /\ Bug="cancel_timer") \/ (why="deadline" /\ Bug="deadline_timer") THEN @ ELSE FALSE,
 !.timerEvidence=IF (why="cancel" /\ Bug="cancel_timer") \/ (why="deadline" /\ Bug="deadline_timer") THEN @ ELSE 0,
 !.abandonedApp=@+t.peerResponse+t.netIn+t.providerApp+t.clientApp,
 !.peerResponse=0, !.netIn=0, !.providerApp=0, !.clientApp=0,
 !.abandoned=@ \o t.netOut \o t.stage \o t.q, !.netOut= <<>>, !.stage= <<>>, !.q= <<>>,
 !.callbacks=@+B(callback), !.terminalMode=why]
Init == s=[mode|->"active",terminalMode|->"none",freed|->FALSE,
 peerResponse|->B(Reply /\ ~StartFed),netIn|->0,providerApp|->B(Reply /\ StartFed),clientApp|->0,delivered|->0,abandonedApp|->0,
 made|->0,q|-><<>>,stage|-><<>>,netOut|-><<>>,peerSeen|-><<>>,abandoned|-><<>>,
 wake|->TRUE,rd|->FALSE,wr|->FALSE,timer|->FALSE,timerEvidence|->0,lastOutput|->0,
 calls|->0,callbacks|->0,staleCallbacks|->0,afterTerminalRead|->FALSE]
\* Peer actions are independent: one response, finite incoming capacity, no
\* additional notification byte after that response. It can slowly drain output.
PeerSend == /\ Active /\ s.peerResponse>0 /\ s.netIn<Capacity
 /\ s'=[s EXCEPT !.peerResponse=@-1, !.netIn=@+1]
PeerDrain == /\ Active /\ Len(s.netOut)>0
 /\ s'=[s EXCEPT !.peerSeen=@ \o <<Head(s.netOut)>>, !.netOut=Tail(@)]
Feed(t) == IF t.netIn>0 THEN [t EXCEPT !.netIn=@-1, !.providerApp=@+1] ELSE t
Generate(t) ==
 LET n == IF t.providerApp>0 THEN Min(Flight-t.made,Window-Len(t.q)) ELSE 0
 IN [t EXCEPT !.q=@ \o [i \in 1..n |->t.made+i], !.made=@+n]
Stage(t) == LET n==Min(Len(t.q),StageCap-Len(t.stage))
            IN [t EXCEPT !.q=Drop(@,n), !.stage=@ \o Take(t.q,n)]
Pump(t) == LET u==Stage(t)
               n==Min(Len(u.stage),Min(Chunk,Capacity-Len(u.netOut)))
           IN [u EXCEPT !.stage=Drop(@,n), !.netOut=@ \o Take(u.stage,n), !.lastOutput=n]
\* One bounded nonblocking outer read. It can feed an actually received record
\* and retry the engine once, then stage/send once. It returns zero when its
\* finite output window prevented completing K/J; no SSL_write retry is pending.
Read == /\ Active /\ s.wake /\ s.clientApp=0
 /\ LET a==Generate(Feed([s EXCEPT !.wake=FALSE,!.lastOutput=0,!.calls=Min(@+1,Flight+3)]))
        ready==a.providerApp>0 /\ a.made=Flight
        b==Pump(a)
        t==Stage(b)
        u==[t EXCEPT !.rd=TRUE, !.wr=Len(t.stage)>0,
                    !.providerApp=IF ready THEN @-1 ELSE @,
                    !.clientApp=IF ready THEN @+1 ELSE @]
    IN IF ready THEN s'=u
       ELSE IF (t.lastOutput>0 \/ Bug="fake_output") /\ Bug#"lost_timer" /\ ~t.timer
            THEN IF AllocFail THEN s'=Stop(u,"alloc",TRUE)
                 ELSE s'=[u EXCEPT !.timer=TRUE, !.timerEvidence=t.lastOutput]
            ELSE s'=u
\* Parser/application delivery is a separate internal step. Once bytes are
\* handed over, callback completes and every transport/timer owner is cancelled.
Deliver == /\ Active /\ s.clientApp=1
 /\ s'=Stop([s EXCEPT !.clientApp=0,!.delivered=@+1],"done",TRUE)
Signal == /\ Active /\ ~s.wake /\ s.clientApp=0
 /\ ((s.rd /\ s.netIn>0) \/ (s.wr /\ Len(s.stage)>0 /\ Len(s.netOut)<Capacity))
 /\ s'=[s EXCEPT !.wake=TRUE]
TimerFire == /\ s.timer
 /\ IF s.freed THEN s'=[s EXCEPT !.timer=FALSE,!.timerEvidence=0,!.staleCallbacks=@+1]
    ELSE s'=[s EXCEPT !.timer=FALSE,!.timerEvidence=0,!.wake=IF Active THEN TRUE ELSE @]
Cancel == /\ AllowCancel /\ Active /\ s.clientApp=0 /\ s'=Stop(s,"cancel",FALSE)
Deadline == /\ AllowDeadline /\ Active /\ s.clientApp=0 /\ s'=Stop(s,"deadline",TRUE)
Free == /\ s.mode#"active" /\ ~s.freed /\ s'=[s EXCEPT !.freed=TRUE]
Next == PeerSend \/ PeerDrain \/ Read \/ Deliver \/ Signal \/ TimerFire \/ Cancel \/ Deadline \/ Free
Spec == Init /\ [][Next]_vars
\* Fairness is only for the single peer response and actual transport/timer
\* owners. No fresh input is assumed. Progress configs disable cancel/deadline/
\* allocation failure; a timeout or cleanup can never satisfy delivery.
FairSpec == Spec /\ WF_vars(PeerSend) /\ WF_vars(PeerDrain) /\ WF_vars(Read)
 /\ WF_vars(Deliver) /\ WF_vars(Signal) /\ WF_vars(TimerFire) /\ WF_vars(Free)
TypeOK == /\ s.mode \in {"active","done","cancel","deadline","alloc"}
 /\ s.made \in 0..Flight /\ s.callbacks \in 0..1 /\ s.delivered \in 0..1
 /\ s.netIn \in 0..Capacity /\ s.providerApp \in 0..1 /\ s.clientApp \in 0..1
Bounded == Len(s.q)<=Window /\ Len(s.stage)<=StageCap /\ Len(s.netOut)<=Capacity
ControlConserved == s.peerSeen \o s.netOut \o s.stage \o s.q \o s.abandoned=IDs(s.made)
ApplicationConserved == s.peerResponse+s.netIn+s.providerApp+s.clientApp+s.delivered+s.abandonedApp=B(Reply)
ProgressOwner == Active /\ s.providerApp=1 /\ s.made<Flight => s.wake \/ s.timer \/ (s.wr /\ Len(s.stage)>0)
NoFutureInput == StartFed => s.peerResponse=0 /\ s.netIn=0
NoFalseScheduling == s.timer => s.timerEvidence>0
OneOwnedContinuation == s.timer => ~s.freed /\ s.mode="active"
TerminalMonotone == s.mode#"active" => s.mode=s.terminalMode
NoCallbackAfterRetirement == s.staleCallbacks=0
ExactlyOnce == s.delivered<=1 /\ s.callbacks<=1 /\ (s.mode="cancel" => s.callbacks=0)
Delivered == <> (s.delivered=1)
Quiesces == <>[]~s.timer
W_OutputOnlyContinuation == ~(s.timer /\ s.timerEvidence>0 /\ s.netIn=0 /\ s.providerApp=1 /\ ~s.wr)
W_Partial == ~(s.timer /\ s.wr /\ Len(s.netOut)=Capacity)
W_AllocationFailure == s.mode#"alloc"
W_CancelledTimer == ~(s.mode="cancel" /\ ~s.timer /\ s.freed)
=============================================================================
