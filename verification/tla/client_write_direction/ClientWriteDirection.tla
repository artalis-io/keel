------------------------ MODULE ClientWriteDirection ------------------------
\* Models:
\*   src/protocols/http/http_client_async.c: cli_wait_tls_write async_handle_sending async_handle_sending_stream async_on_event kl_http_client_cancel
\*   src/protocols/http/http_client_common.c: observed_tls_begin observed_tls_write kl_internal_tls_observer_want kl_internal_http_client_io_write
\* End of models.
EXTENDS Naturals, Sequences
CONSTANTS Need, Opaque, AllowCancel, AllowDeadline, Bug
VARIABLE s
vars == <<s>>
Active == s.mode="active"
Args == <<s.phase,s.off,2-s.off>>
IDs == [i \in 1..10 |->i]
Select(h) == IF Bug="old_selector" THEN {"W"} ELSE IF h={} THEN {"W"} ELSE h
Current(h) == IF Bug="stale" /\ h={} THEN s.hint ELSE h
Init == s=[mode|->"active",terminal|->"none",phase|->1,off|->0,
 consumed|->0,input|->0,epoch|->0,net|-><<>>,peer|-><<>>,accepted|-><<>>,abandoned|-><<>>,
 hint|->{},mask|->{"W"},wake|->TRUE,pending|->FALSE,args|-><<1,0,2>>,
 lastReadZero|->FALSE,lastEpoch|->0,badRetry|->FALSE,badArgs|->FALSE,
 opaqueUsed|->FALSE,seenRead|->FALSE,lastOpaque|->FALSE,
 reply|->FALSE,callbacks|->0,retired|->FALSE,providerLive|->TRUE,bodyLive|->TRUE]
Zero(h,opaque,readzero,epoch,input,consumed) ==
 LET hint==Current(h)
 IN [s EXCEPT !.hint=hint,!.mask=Select(hint),!.wake=FALSE,
 !.pending=TRUE,!.off=IF Bug="retry_args" THEN 1 ELSE @,!.args=IF s.pending THEN s.args ELSE Args,
 !.badArgs=@ \/ (s.pending /\ s.args#Args),
 !.lastOpaque=opaque,!.opaqueUsed=@ \/ opaque,
 !.seenRead=@ \/ readzero,!.lastReadZero=readzero,!.lastEpoch=epoch,
 !.badRetry=@ \/ (s.lastReadZero /\ readzero /\ epoch=s.lastEpoch /\ s.input=0),
 !.epoch=epoch,!.input=input,!.consumed=consumed]
\* Each outer write starts a new observation, including no-SPI zero.
WriteOpaqueZero == /\ Active /\ s.phase<=5 /\ s.wake /\ Opaque
 /\ s.seenRead /\ ~s.opaqueUsed /\ s.input=1
 /\ s'=Zero({},TRUE,FALSE,s.epoch,s.input,s.consumed)
CanNormal == ~Opaque \/ ~s.seenRead \/ s.opaqueUsed \/ s.input=0
WriteNeedRead == /\ Active /\ s.phase<=5 /\ s.wake /\ CanNormal /\ s.consumed<Need
 /\ LET used==IF s.input=1 THEN 1 ELSE 0
        consumed==s.consumed+used
    IN /\ consumed<Need
       /\ s'=Zero({"R"},FALSE,TRUE,s.epoch+used,s.input-used,consumed)
WriteNeedWrite == /\ Active /\ s.phase<=5 /\ s.wake /\ CanNormal
 /\ (s.consumed=Need \/ (s.input=1 /\ s.consumed+1=Need)) /\ Len(s.net)=2
 /\ LET used==IF s.consumed<Need THEN 1 ELSE 0
    IN s'=Zero({"W"},FALSE,FALSE,s.epoch+used,s.input-used,s.consumed+used)
WritePositive == /\ Active /\ s.phase<=5 /\ s.wake /\ CanNormal /\ Len(s.net)<2
 /\ (s.consumed=Need \/ (s.input=1 /\ s.consumed+1=Need))
 /\ LET id==(s.phase-1)*2+s.off+1
        used==IF s.consumed<Need THEN 1 ELSE 0
        nextphase==IF s.off=1 THEN s.phase+1 ELSE s.phase
    IN s'=[s EXCEPT !.accepted=@ \o <<id>>,!.net=@ \o <<id>>,
       !.hint={},!.pending=FALSE,!.badArgs=@ \/ (s.pending /\ s.args#Args),
       !.phase=nextphase,!.off=IF s.off=1 THEN 0 ELSE 1,
       !.input=@-used,!.epoch=@+used+1,!.consumed=IF s.off=1 THEN 0 ELSE @+used,
       !.seenRead=IF s.off=1 THEN FALSE ELSE @,
       !.opaqueUsed=IF s.off=1 THEN FALSE ELSE @,!.lastReadZero=FALSE,!.lastOpaque=FALSE,
       !.wake=nextphase<=5,!.mask=IF nextphase=6 THEN {"R"} ELSE @]
PeerInput == /\ Active /\ s.phase<=5 /\ s.input=0 /\ s.consumed<Need
 /\ s'=[s EXCEPT !.input=1]
PeerDrain == /\ Active /\ Len(s.net)>0
 /\ s'=[s EXCEPT !.peer=@ \o <<Head(s.net)>>,!.net=Tail(@)]
Signal == /\ Active /\ s.phase<=5 /\ ~s.wake
 /\ (("R" \in s.mask /\ s.input=1) \/ ("W" \in s.mask /\ Len(s.net)<2))
 /\ s'=[s EXCEPT !.wake=TRUE]
PeerReply == /\ Active /\ s.phase=6 /\ Len(s.peer)=10 /\ ~s.reply
 /\ s'=[s EXCEPT !.reply=TRUE]
Finish == /\ Active /\ s.phase=6 /\ s.reply
 /\ s'=[s EXCEPT !.mode="done",!.terminal="done",!.callbacks=1,!.mask={},!.wake=FALSE]
Stop(why,cb) == [s EXCEPT !.mode=why,!.terminal=why,!.callbacks=cb,
 !.mask={},!.wake=FALSE,!.abandoned=@ \o s.net,!.net= <<>>]
Cancel == /\ AllowCancel /\ Active /\ s'=Stop("cancel",0)
Deadline == /\ AllowDeadline /\ Active /\ s'=Stop("deadline",1)
DestroyProvider == /\ ~Active /\ s.providerLive
 /\ s'=[s EXCEPT !.providerLive=FALSE]
Retire == /\ ~Active /\ ~s.retired /\ (~s.providerLive \/ Bug="retire_first")
 /\ s'=[s EXCEPT !.retired=TRUE,!.bodyLive=FALSE]
Next == WriteOpaqueZero \/ WriteNeedRead \/ WriteNeedWrite \/ WritePositive \/ PeerInput \/ PeerDrain \/ Signal \/ PeerReply \/ Finish \/ Cancel \/ Deadline \/ DestroyProvider \/ Retire
Spec == Init /\ [][Next]_vars
\* WF only serves actual enabled producer/transport/interests. Writable readiness
\* is genuinely enabled in the old-selector mutant too: fairness does not hide it.
FairSpec == Spec /\ WF_vars(PeerInput) /\ WF_vars(PeerDrain) /\ WF_vars(Signal)
 /\ WF_vars(WriteOpaqueZero \/ WriteNeedRead \/ WriteNeedWrite \/ WritePositive)
 /\ WF_vars(PeerReply) /\ WF_vars(Finish) /\ WF_vars(DestroyProvider) /\ WF_vars(Retire)
TypeOK == /\ s.phase \in 1..6 /\ s.off \in 0..1 /\ s.consumed \in 0..Need
 /\ s.input \in 0..1 /\ s.mode \in {"active","done","cancel","deadline"}
 /\ s.mask \subseteq {"R","W"} /\ s.hint \subseteq {"R","W"}
 /\ s.callbacks \in 0..1 /\ s.epoch \in 0..(10+5*Need)
Conserved == s.peer \o s.net \o s.abandoned=s.accepted /\ s.accepted=SubSeq(IDs,1,Len(s.accepted))
Bounded == Len(s.net)<=2 /\ Len(s.accepted)<=10
ExactRetry == ~s.badArgs /\ (Active /\ s.pending => s.args=Args)
NoSpuriousRetry == ~s.badRetry
FreshOpaque == s.lastOpaque /\ Active => s.hint={} /\ s.mask={"W"}
ReadHasInterest == s.lastReadZero /\ Active => "R" \in s.mask
TerminalMonotone == ~Active => s.mode=s.terminal /\ ~s.wake /\ s.mask={}
NoFalseDelivery == s.mode="done" => s.peer=IDs /\ s.reply
RetiredHasNoOwners == s.retired => ~Active /\ ~s.wake /\ s.mask={}
BorrowLivesThroughDestroy == s.providerLive /\ s.pending => s.bodyLive
CancelHasNoCallback == s.mode="cancel" => s.callbacks=0
TerminalStable == [][~Active => UNCHANGED <<s.accepted,s.peer,s.epoch,s.phase,s.callbacks>>]_vars
Delivered == <> (s.mode="done" /\ s.peer=IDs)
W_Opaque == ~(s.lastOpaque /\ s.hint={} /\ s.mask={"W"})
W_RepeatedRead == ~(s.consumed=1 /\ s.lastReadZero /\ s.pending)
W_CancelPending == ~(s.mode="cancel" /\ s.pending /\ s.retired)
W_WriteFullAfterRead == ~(Active /\ s.pending /\ s.hint={"W"} /\ s.seenRead /\ Len(s.net)=2)
W_PartialWire == ~(s.phase=2 /\ s.off=0 /\ Len(s.peer)=1 /\ Len(s.net)=1)
=============================================================================
