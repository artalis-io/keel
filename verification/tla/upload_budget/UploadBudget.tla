--------------------------- MODULE UploadBudget ---------------------------
\* Models:
\*   src/protocols/http/http_client_async.c: KL_HTTP_CLIENT_UPLOAD_WORK_BUDGET cli_upload_work async_handle_upload async_handle_sending async_handle_sending_stream cli_recv_continue cli_recv_yield cli_cancel_recv_timers async_complete_error async_complete_success async_on_event kl_http_client_cancel kl_http_client_free
\*   src/event_ctx.c: kl_event_ctx_run
\*   src/timer.c: kl_timer_add kl_timer_cancel kl_timer_fire
\* End of models.
\*
\* Scope: one atomic upload invocation and the selected watcher/timer batch;
\* README.md maps each projection and states fairness and terminal abstractions.
EXTENDS Naturals, Sequences, FiniteSets, TLC
CONSTANTS Chunks, Mode, ZeroAt, ErrorAt, OOM, AllowCancel, AllowDeadline, ExpireAt
Q == 16
N == 7 * Chunks + 8
IsProducer(i) == \/ (i > 2 /\ i <= 2 + 7 * Chunks /\ (i - 3) % 7 = 0)
                 \/ i = 3 + 7 * Chunks
IsEOF(i) == i = 3 + 7 * Chunks
RECURSIVE Writes(_)
Writes(i) == IF i = 0 THEN <<>> ELSE
             IF IsProducer(i) THEN Writes(i-1) ELSE Append(Writes(i-1), i)
RECURSIVE Producers(_)
Producers(i) == IF i = 0 THEN 0 ELSE
               Producers(i-1) + IF IsProducer(i) /\ ~IsEOF(i) THEN 1 ELSE 0
Limit == IF Mode = "NoQuantum" THEN N + 1 ELSE Q
RECURSIVE Run(_)
Run(r) ==
 IF r.pc > N THEN [r EXCEPT !.status = "uploaded"]
 ELSE IF r.used = Limit THEN [r EXCEPT !.status = "yield"]
 ELSE LET s == [r EXCEPT !.used = @ + 1,
                         !.expired = @ \/ (ExpireAt > 0 /\ r.pc >= ExpireAt)]
      IN IF r.pc = ErrorAt THEN [s EXCEPT !.status = "error"]
         ELSE IF ~IsProducer(r.pc) /\ r.pc = ZeroAt /\ (~r.zeroSeen \/ ~r.grant)
         THEN [s EXCEPT !.status = "wait", !.zeroSeen = TRUE]
         ELSE Run(TLCEval([s EXCEPT !.pc = @ + 1,
                            !.wire = IF IsProducer(r.pc) THEN @ ELSE Append(@, r.pc),
                            !.produced = @ + IF IsProducer(r.pc) /\ ~IsEOF(r.pc) THEN 1 ELSE 0,
                            !.eof = @ \/ IsEOF(r.pc)]))

\* A constant finite lookup evaluates the pure callback once per input domain.
\* The returned wire/producer fields are deltas, appended to the live ledger.
RunTable == TLCEval([p \in 1..(N+1), z \in BOOLEAN, g \in BOOLEAN, e \in BOOLEAN |->
 Run([pc |-> p, wire |-> <<>>, produced |-> 0, eof |-> FALSE,
      used |-> 0, status |-> "run", zeroSeen |-> z, grant |-> g, expired |-> e])])

VARIABLES pc, wire, produced, eof, zeroSeen, grant, waiting, stage,
          heap, owner, nextID, watermark, origin, otherSeen, oldSeen,
          terminal, retired, lastUsed, needOwner, bypassViolation,
          watermarkViolation, stale, sameTick, deferred, firstTick, expired,
          wasTerminal, workAfterTerminal, zeroScheduled, stepWork, stepCalls
vars == <<pc, wire, produced, eof, zeroSeen, grant, waiting, stage,
          heap, owner, nextID, watermark, origin, otherSeen, oldSeen,
          terminal, retired, lastUsed, needOwner, bypassViolation,
          watermarkViolation, stale, sameTick, deferred, firstTick, expired,
          wasTerminal, workAfterTerminal, zeroScheduled, stepWork, stepCalls>>
Init == /\ pc = 1 /\ wire = <<>> /\ produced = 0 /\ eof = FALSE
        /\ zeroSeen = FALSE /\ grant = (ZeroAt = 0) /\ waiting = FALSE
        /\ stage = "client" /\ heap = {} /\ owner = 0 /\ nextID = 2
        /\ watermark = 0 /\ origin = "none" /\ otherSeen = FALSE /\ oldSeen = FALSE
        /\ terminal = "active" /\ retired = FALSE /\ lastUsed = 0
        /\ needOwner = FALSE /\ bypassViolation = FALSE
        /\ watermarkViolation = FALSE /\ stale = 0 /\ sameTick = FALSE
        /\ deferred = FALSE /\ firstTick = TRUE /\ expired = FALSE
        /\ wasTerminal = FALSE /\ workAfterTerminal = FALSE /\ zeroScheduled = FALSE
        /\ stepWork = 0 /\ stepCalls = 0

\* Entire engine/producer loop is one non-preemptible callback transition.
Invoke(fromTimer) ==
 LET oldOwner == IF fromTimer THEN 0 ELSE owner
     oldHeap == IF fromTimer THEN heap \ {owner} ELSE heap
     r == RunTable[pc, zeroSeen, grant, expired]
     alloc == r.status = "yield" /\ oldOwner = 0 /\ ~OOM /\ Mode # "NoContinuation"
     fail == r.status = "error" \/ (r.status = "yield" /\ oldOwner = 0 /\ OOM)
     activeHeap == IF alloc THEN oldHeap \cup {nextID} ELSE oldHeap
     activeOwner == IF alloc THEN nextID ELSE oldOwner
 IN /\ pc' = r.pc /\ wire' = wire \o r.wire /\ produced' = produced + r.produced /\ eof' = (eof \/ r.eof)
    /\ zeroSeen' = r.zeroSeen /\ waiting' = (r.status = "wait")
    /\ expired' = r.expired /\ lastUsed' = r.used
    /\ stepWork' = stepWork + r.used /\ stepCalls' = stepCalls + 1
    /\ terminal' = IF fail THEN "error" ELSE IF r.status = "uploaded" THEN "uploaded" ELSE terminal
    /\ heap' = IF fail THEN {} ELSE activeHeap
    /\ owner' = IF fail THEN 0 ELSE activeOwner
    /\ nextID' = IF alloc THEN nextID + 1 ELSE nextID
    /\ origin' = IF alloc THEN IF fromTimer THEN "timer" ELSE "watcher" ELSE origin
    /\ needOwner' = (r.status = "yield" /\ ~fail)
    /\ bypassViolation' = (bypassViolation \/ (~fromTimer /\ owner # 0))
    /\ workAfterTerminal' = (workAfterTerminal \/ terminal # "active")
    /\ zeroScheduled' = (zeroScheduled \/ (r.status = "wait" /\ alloc))
    /\ sameTick' = (sameTick \/ (fromTimer /\ origin = "watcher" /\ firstTick))
    /\ watermarkViolation' = (watermarkViolation \/ (fromTimer /\ owner >= watermark))
    /\ stage' = IF fromTimer THEN "timers" ELSE "other"
    /\ UNCHANGED <<grant, watermark, otherSeen, oldSeen, retired, stale, deferred,
                    firstTick, wasTerminal>>

Client == /\ stage = "client" /\ terminal = "active" /\ ~retired
          /\ (~waiting \/ grant)
          /\ (owner = 0 \/ Mode = "Bypass") /\ Invoke(FALSE)
SkipClient == /\ stage = "client"
              /\ (terminal # "active" \/ retired \/ (waiting /\ ~grant)
                  \/ (owner # 0 /\ Mode # "Bypass"))
              /\ stage' = "other"
              /\ UNCHANGED <<pc, wire, produced, eof, zeroSeen, grant, waiting, heap,
                  owner, nextID, watermark, origin, otherSeen, oldSeen, terminal,
                  retired, lastUsed, needOwner, bypassViolation, watermarkViolation,
                  stale, sameTick, deferred, firstTick, expired, wasTerminal,
                  workAfterTerminal, zeroScheduled, stepWork, stepCalls>>
Other == /\ stage = "other" /\ otherSeen' = TRUE /\ stage' = "begin"
         /\ UNCHANGED <<pc, wire, produced, eof, zeroSeen, grant, waiting, heap,
                  owner, nextID, watermark, origin, oldSeen, terminal,
                  retired, lastUsed, needOwner, bypassViolation, watermarkViolation,
                  stale, sameTick, deferred, firstTick, expired, wasTerminal,
                  workAfterTerminal, zeroScheduled, stepWork, stepCalls>>
BeginTimer == /\ stage = "begin" /\ watermark' = nextID /\ stage' = "timers"
              /\ UNCHANGED <<pc, wire, produced, eof, zeroSeen, grant, waiting, heap,
                  owner, nextID, origin, otherSeen, oldSeen, terminal,
                  retired, lastUsed, needOwner, bypassViolation, watermarkViolation,
                  stale, sameTick, deferred, firstTick, expired, wasTerminal,
                  workAfterTerminal, zeroScheduled, stepWork, stepCalls>>
OldTimer == /\ stage = "timers" /\ ~oldSeen /\ oldSeen' = TRUE
            /\ UNCHANGED <<pc, wire, produced, eof, zeroSeen, grant, waiting, stage,
                  heap, owner, nextID, watermark, origin, otherSeen, terminal,
                  retired, lastUsed, needOwner, bypassViolation, watermarkViolation,
                  stale, sameTick, deferred, firstTick, expired, wasTerminal,
                  workAfterTerminal, zeroScheduled, stepWork, stepCalls>>
Eligible == owner # 0 /\ owner \in heap /\ (owner < watermark \/ Mode = "NoWatermark")
Fire == /\ stage = "timers" /\ oldSeen /\ Eligible /\ ~retired
        /\ terminal = "active" /\ Invoke(TRUE)
StaleFire == /\ stage = "timers" /\ oldSeen /\ Eligible /\ retired
             /\ stale' = stale + 1 /\ heap' = heap \ {owner} /\ owner' = 0
             /\ UNCHANGED <<pc, wire, produced, eof, zeroSeen, grant, waiting, stage,
                  nextID, watermark, origin, otherSeen, oldSeen, terminal,
                  retired, lastUsed, needOwner, bypassViolation, watermarkViolation,
                  sameTick, deferred, firstTick, expired, wasTerminal,
                  workAfterTerminal, zeroScheduled, stepWork, stepCalls>>
EndTimer == /\ stage = "timers" /\ oldSeen /\ ~Eligible
            /\ stage' = "end" /\ deferred' = (deferred \/ (owner # 0 /\ origin = "timer"))
            /\ UNCHANGED <<pc, wire, produced, eof, zeroSeen, grant, waiting,
                  heap, owner, nextID, watermark, origin, otherSeen, oldSeen, terminal,
                  retired, lastUsed, needOwner, bypassViolation, watermarkViolation,
                  stale, sameTick, firstTick, expired, wasTerminal,
                  workAfterTerminal, zeroScheduled, stepWork, stepCalls>>
Tick == /\ stage = "end" /\ stage' = "client" /\ firstTick' = FALSE /\ stepWork' = 0 /\ stepCalls' = 0
        /\ UNCHANGED <<pc, wire, produced, eof, zeroSeen, grant, waiting,
                  heap, owner, nextID, watermark, origin, otherSeen, oldSeen, terminal,
                  retired, lastUsed, needOwner, bypassViolation, watermarkViolation,
                  stale, sameTick, deferred, expired, wasTerminal,
                  workAfterTerminal, zeroScheduled>>
Grant == /\ zeroSeen /\ ~grant /\ terminal = "active" /\ grant' = TRUE
         /\ UNCHANGED <<pc, wire, produced, eof, zeroSeen, waiting, stage,
                  heap, owner, nextID, watermark, origin, otherSeen, oldSeen, terminal,
                  retired, lastUsed, needOwner, bypassViolation, watermarkViolation,
                  stale, sameTick, deferred, firstTick, expired, wasTerminal,
                  workAfterTerminal, zeroScheduled, stepWork, stepCalls>>
Cancel == /\ AllowCancel /\ terminal = "active" /\ ~retired
          /\ terminal' = "cancel" /\ retired' = TRUE /\ wasTerminal' = TRUE
          /\ heap' = IF Mode = "NoCancel" THEN heap ELSE {}
          /\ owner' = IF Mode = "NoCancel" THEN owner ELSE 0
          /\ needOwner' = FALSE
          /\ UNCHANGED <<pc, wire, produced, eof, zeroSeen, grant, waiting, stage,
                  nextID, watermark, origin, otherSeen, oldSeen, lastUsed,
                  bypassViolation, watermarkViolation, stale, sameTick, deferred,
                  firstTick, expired, workAfterTerminal, zeroScheduled, stepWork, stepCalls>>
Timeout == /\ AllowDeadline /\ expired /\ terminal = "active" /\ ~retired
           /\ terminal' = "timeout" /\ retired' = TRUE /\ wasTerminal' = TRUE
           /\ heap' = {} /\ owner' = 0 /\ needOwner' = FALSE
           /\ UNCHANGED <<pc, wire, produced, eof, zeroSeen, grant, waiting, stage,
                  nextID, watermark, origin, otherSeen, oldSeen, lastUsed,
                  bypassViolation, watermarkViolation, stale, sameTick, deferred,
                  firstTick, expired, workAfterTerminal, zeroScheduled, stepWork, stepCalls>>
Finalize == /\ terminal = "error" /\ ~retired /\ retired' = TRUE /\ wasTerminal' = TRUE
            /\ UNCHANGED <<pc, wire, produced, eof, zeroSeen, grant, waiting, stage,
                  heap, owner, nextID, watermark, origin, otherSeen, oldSeen, terminal,
                  lastUsed, needOwner, bypassViolation, watermarkViolation,
                  stale, sameTick, deferred, firstTick, expired, workAfterTerminal,
                  zeroScheduled, stepWork, stepCalls>>
Next == Client \/ SkipClient \/ Other \/ BeginTimer \/ OldTimer \/ Fire \/ StaleFire
        \/ EndTimer \/ Tick \/ Grant \/ Cancel \/ Timeout \/ Finalize
Spec == Init /\ [][Next]_vars
        /\ WF_vars(Client \/ SkipClient) /\ WF_vars(Other) /\ WF_vars(BeginTimer)
        /\ WF_vars(OldTimer) /\ WF_vars(Fire \/ StaleFire) /\ WF_vars(EndTimer)
        /\ WF_vars(Tick) /\ WF_vars(Grant) /\ WF_vars(Finalize)
DeadlineSpec == Spec /\ WF_vars(Timeout)
TypeOK == /\ pc \in 1..(N+1) /\ wire \in Seq(1..N)
          /\ produced \in 0..Chunks /\ eof \in BOOLEAN
          /\ heap \subseteq 2..(N+3) /\ owner \in 0..(N+3)
          /\ nextID \in 2..(N+3) /\ watermark \in 0..(N+3)
          /\ stage \in {"client","other","begin","timers","end"}
          /\ terminal \in {"active","uploaded","error","cancel","timeout"}
          /\ origin \in {"none","watcher","timer"}
          /\ lastUsed \in 0..(N+1) /\ stale \in 0..1
          /\ stepWork \in 0..(N+Q) /\ stepCalls \in 0..(N+1)
          /\ \A b \in {zeroSeen,grant,waiting,otherSeen,oldSeen,retired,
               needOwner,bypassViolation,watermarkViolation,sameTick,deferred,
               firstTick,expired,wasTerminal,workAfterTerminal,zeroScheduled}: b \in BOOLEAN
Prefix == wire = Writes(pc-1) /\ produced = Producers(pc-1)
          /\ eof = (pc > 3 + 7 * Chunks)
BoundedLogicalWork == lastUsed <= Q
ProfilePhysicalBound == stepWork <= 2 * Q /\ stepCalls <= 2
OneOwner == heap = IF owner = 0 THEN {} ELSE {owner}
BudgetExhaustionOwner == terminal # "active" \/ ~needOwner \/ owner # 0
NoRetiredOwner == ~retired \/ (owner = 0 /\ heap = {})
NoStaleCallback == stale = 0
NoTimerBypass == ~bypassViolation
TimerWatermark == ~watermarkViolation
ZeroNoContinuation == ~zeroScheduled
TerminalMonotonic == ~workAfterTerminal /\ (wasTerminal => retired)
ExternalOpportunity == terminal # "uploaded" \/ (otherSeen /\ oldSeen)
Uploaded == <> (terminal = "uploaded")
TerminalConvergence == <> (retired \/ terminal = "uploaded")
NoSameTick == ~sameTick
NoDeferredReplacement == ~deferred
NoZeroAtBudget == ~(waiting /\ lastUsed = Q /\ owner = 0 /\ heap = {})
NoExpiredActive == ~(expired /\ terminal = "active")
NoTimeoutRetirement == terminal # "timeout"
NoResurrection == [] (terminal # "active" => [] (terminal # "active"))
\* Repository witness aliases preserve the original false-predicate bodies.
W_SameTick == NoSameTick
W_DeferredReplacement == NoDeferredReplacement
W_ZeroAtBudget == NoZeroAtBudget
W_ExpiredActive == NoExpiredActive
W_TimeoutRetired == NoTimeoutRetirement
=============================================================================
