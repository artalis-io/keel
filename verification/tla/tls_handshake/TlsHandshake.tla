--------------------------- MODULE TlsHandshake ---------------------------
EXTENDS Naturals
\* Models:
\*   src/protocols/http/completion_http_server.c: comp_tls_drive_once comp_tls_on_write comp_tlsq_kick comp_on_read comp_on_write comp_drive_proxy
\*   src/protocols/http/http_server_core.c: kl_internal_http_server_sweep_conn_timeouts kl_internal_http_server_conn_release
\*   src/protocols/http/http_connection.c: kl_internal_http_conn_on_handshake kl_internal_http_conn_release
\* End of models.
\* A prelude to CompConn. One loop dispatch owns one slot, so the final
\* completion of a flight and its one call to handshake are one action.
CONSTANTS MaxSteps, Flight, Cap, Bug
VARIABLE x
Active == {"proxy", "read", "write"}
Packet == {"none", "posted", "success", "failed"}
Count(s) == (IF s.rx = "none" THEN 0 ELSE 1) + (IF s.tx = "none" THEN 0 ELSE 1)
Init ==
    x \in {[phase |-> p, rx |-> "posted", tx |-> "none", ops |-> 1,
           q |-> 0, posted |-> 0, made |-> 0, sent |-> 0, dropped |-> 0, steps |-> 0,
           expired |-> FALSE, atExpiry |-> 0, returns |-> 0, delivered |-> 0,
           retries |-> 0, reap |-> 0] : p \in {"proxy", "read"}}

\* Each successful post has exactly one packet. A cancel can lose to
\* success even if the notification was not visible at the sweep.
NotifyRead ==
    /\ x.phase # "app"
    /\ x.rx = "posted"
    /\ \E result \in {"success","failed"} : x' = [x EXCEPT !.rx = result]
NotifyWrite ==
    /\ x.phase # "app"
    /\ x.tx = "posted"
    /\ \E result \in {"success","failed"} : x' = [x EXCEPT !.tx = result]

Return(s) == [s EXCEPT !.phase = "free", !.returns = @ + 1,
                       !.dropped = @ + s.q, !.q = 0]
Close(s) == IF s.ops = 0 THEN Return(s) ELSE [s EXCEPT !.phase = "closing"]
Expire ==
    /\ x.phase \in Active /\ ~x.expired
    /\ LET e == [x EXCEPT !.expired = TRUE, !.atExpiry = x.steps]
       IN x' = IF Bug = "cancelOnly" \/ (Bug = "proxyGap" /\ x.phase = "proxy")
               THEN e ELSE Close(e)

\* A single bounded post represents min(q,Cap). Unsent tails stay in q.
PostSend(s) ==
    IF s.tx = "none" /\ s.q > 0
    THEN [s EXCEPT !.tx = "posted", !.ops = @ + 1,
                   !.posted = IF s.q < Cap THEN s.q ELSE Cap] ELSE s
PostRead(s) == [s EXCEPT !.rx = "posted", !.ops = @ + 1]
Drive(s) ==
    \E outcome \in {"read","write","ok","error"}, n \in {0, Flight} :
      /\ s.steps < MaxSteps
      /\ s.steps + 1 = MaxSteps => outcome \in {"ok","error"}
      /\ LET d == PostSend([s EXCEPT !.q = @ + n, !.made = @ + n, !.steps = @ + 1])
         IN x' = CASE outcome = "error" -> Close(d)
                   [] outcome = "ok" -> [d EXCEPT !.phase = "app", !.delivered = @ + 1]
                   [] outcome = "read" -> PostRead([d EXCEPT !.phase = "read"])
                   [] OTHER -> IF d.q = 0 THEN Close(d)
                               ELSE LET w == [d EXCEPT !.phase = "write"]
                                    IN IF Bug = "awaitInput" THEN PostRead(w) ELSE w

ReapRead ==
    /\ x.phase # "app"
    /\ x.rx \in {"success","failed"}
    /\ LET r == [x EXCEPT !.rx = "none", !.ops = @ - 1, !.reap = @ + 1]
       IN IF x.phase = "closing" \/ x.rx = "failed" THEN x' = Close(r)
          ELSE Drive(r)
ReapWrite ==
    /\ x.phase # "app"
    /\ x.tx \in {"success","failed"}
    /\ LET w == [x EXCEPT !.tx = "none", !.posted = 0, !.ops = @ - 1, !.reap = @ + 1]
           n == x.posted
           d == PostSend([w EXCEPT !.q = @ - n, !.sent = @ + n])
       IN IF x.phase = "closing" \/ x.tx = "failed" THEN x' = Close(w)
          ELSE IF x.phase = "write" /\ d.q = 0 /\ Bug # "awaitInput"
               THEN Drive([d EXCEPT !.retries = @ + 1])
               ELSE x' = d

\* Once selected by ALPN, the application owns any final outgoing bytes.
\* No further handshake step or pre-handshake cancellation is possible.
Done == x.phase \in {"free", "app"}
IO == NotifyRead \/ NotifyWrite \/ ReapRead \/ ReapWrite
Next == IO \/ Expire
Spec == Init /\ [][Next]_x /\ WF_x(IO)
Ends == <>Done
TypeOK == /\ x.phase \in Active \cup {"closing","free","app"}
          /\ x.rx \in Packet /\ x.tx \in Packet
          /\ x.ops \in 0..2 /\ x.steps \in 0..MaxSteps
Ownership == /\ Count(x) = x.ops
             /\ x.returns = (IF x.phase = "free" THEN 1 ELSE 0)
             /\ x.phase = "free" => x.ops = 0
             /\ x.phase = "closing" => x.ops > 0
Conserved == /\ x.posted \in 0..Cap /\ x.posted <= x.q
             /\ (x.posted > 0) = (x.tx # "none")
             /\ x.made = x.sent + x.q + x.dropped
             /\ x.phase # "free" => x.dropped = 0
             /\ x.phase \in Active => (x.q > 0) = (x.tx # "none")
ProgressSource == /\ x.phase = "write" => x.tx # "none"
                  /\ x.phase \in {"read","proxy"} => x.rx # "none"
NoLateDrive == x.expired => x.steps = x.atExpiry
Terminal == x.expired => x.phase \in {"closing","free"}
SingleDispatch == /\ x.steps <= x.reap
                  /\ x.delivered = (IF x.phase = "app" THEN 1 ELSE 0)
                  /\ x.reap <= MaxSteps * (Flight + 1)
W_Append == ~(x.phase = "read" /\ x.posted = 1 /\ x.q > Cap)
W_Retry == ~(x.phase = "app" /\ x.retries >= 2 /\ x.sent >= 2 * Flight)
W_Cross == ~(x.phase = "closing" /\ x.expired /\ x.rx = "success" /\ x.tx = "success")
=============================================================================
