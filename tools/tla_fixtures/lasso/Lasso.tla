---- MODULE Lasso ----
\* Self-test fixture for tools/check_tla.sh (not a KEEL model). Its only liveness counterexample is a
\* lasso whose cycle-closing step is Ret: Init (x = 0), Go (x = 1), Fwd (x = 2), then back to state 2
\* by Ret. Ret appears in no "State N:" line, only in TLC's "Back to state" line, so a trace check
\* that reads only "State N:" lines cannot see it.
EXTENDS Naturals
VARIABLE x
Init == x = 0
Go == x = 0 /\ x' = 1
Fwd == x = 1 /\ x' = 2
Ret == x = 2 /\ x' = 1
Next == Go \/ Fwd \/ Ret
Spec == Init /\ [][Next]_x /\ WF_x(Next)
Settles == <>[](x = 2)
====
