---- MODULE Small ----
EXTENDS Naturals
VARIABLE x
Init == x = 0
Advance == /\ x < 2 /\ x' = x + 1
Spec == Init /\ [][Advance]_x
TypeOK == x \in 0..2
NoAdvance == x = 0
W_Ready == x # 1
====
