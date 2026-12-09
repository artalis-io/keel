---- MODULE OrderLib ----
\* Self-test fixture for tools/check_tla.sh (not a KEEL model): a second module in the order model,
\* which Order extends. Every module of a model directory is copied next to each run, so the run
\* parses only if this one is there too.
EXTENDS Naturals
Within(v, n) == v <= n
====
