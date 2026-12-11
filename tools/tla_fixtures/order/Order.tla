---- MODULE Order ----
\* Self-test fixture for tools/check_tla.sh (not a KEEL model). MC_A_Slow sorts first but explores a
\* large grid; MC_B_Fast sorts second and explores a tiny one. Run concurrently, B finishes first, and
\* the checker must still print A's verdict before B's. With four jobs B starts only once a lasso
\* fixture has ended, so A has to outlast two JVM start-ups on a loaded machine: at N = 800 (641,601
\* states, about 1.5 s) it did not always do so on a loaded CI runner; N = 2000 in MC_A_Slow
\* (4,004,001 states) takes about 4 s on a fast machine. Its invariant comes from OrderLib, the model's
\* second module: each config names Order as its root (`\* module: Order`), and OrderLib is copied
\* next to the run with it.
EXTENDS OrderLib
CONSTANT N
VARIABLES x, y
Init == x = 0 /\ y = 0
Next == (x < N /\ x' = x + 1 /\ y' = y) \/ (y < N /\ y' = y + 1 /\ x' = x)
Spec == Init /\ [][Next]_<<x, y>>
Bounded == Within(x, N) /\ Within(y, N)
\* An action property a step breaks (MC_C_Frozen: `expect: action Frozen`).
Frozen == [][x' = x]_<<x, y>>
====
