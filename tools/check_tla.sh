#!/bin/sh
# tools/check_tla.sh - run the TLA+ models under verification/tla/ with TLC and check each config
# against the outcome it declares (verification/tla/README.md).
#
# Each model is a directory verification/tla/<model>/ holding its modules (*.tla) and its *.cfg files.
# A model with one module runs every config on it. A model with several (a common module and the
# refinements that instance it, say) names each config's root module in a `\* module: <Name>` line;
# every module of the directory is copied next to each run, and the root's name is part of the
# config's identity (its spec is recorded as <Name>!<SPECIFICATION>, its axes with Module=<Name>).
# Each cfg declares its expected outcome in leading comment lines:
#   \* expect: ok                    - TLC completes with no error (exit 0)
#   \* expect: invariant <Name>      - TLC reports exactly "Invariant <Name> is violated" (exit 12)
#   \* expect: temporal <Name>       - TLC reports a temporal violation (exit 13); the cfg must check
#                                      exactly that one PROPERTY and no invariant
#   \* expect: action <Name>         - TLC reports an action property violated (exit 13): a refinement
#                                      (PROPERTY Abstract!Spec) a step breaks; the cfg must check
#                                      exactly that one PROPERTY and no invariant
#   \* trace: <tok> <tok> ...        - every token (an action name, or (A|B) alternatives) appears as a
#                                      step of the counterexample: a "State N:" step, or the step that
#                                      closes a liveness lasso ("Back to state N:")
#   \* module: <Name>                - the root module (required when the model has more than one)
#   \* timeout: <seconds>            - optional: this config's time allowance, its bound instead of
#                                      TLC_TIMEOUT when larger (for a config measured to need more
#                                      than the default on the CI runner; the bound only, never a
#                                      smaller model)
# Anything else fails: a parse error, a tool failure, a timeout, a violation of another property, a
# missing trace step, a config without an expect line, a config whose run left no verdict.
#
# Tiers. --tier full (the default) is the full qualification: every config of every model, negative
# controls and witnesses included. --tier subset is a bounded subset of the full tier for fast
# feedback, never a substitute for it where the full tier is required. For a model with a tiers.txt
# manifest it runs the configs listed `subset`; a model without a manifest runs every config in both
# tiers. Which tier CI runs when is the policy in verification/tla/README.md ("Tiers"): on a pull
# request the full tier when tools/tla_scope.sh says so (its superset of the subset's configs then
# replaces the subset run), else the subset; the full tier nightly, on release branches and on
# demand. Before TLC runs, every invocation checks
# (validate_manifest, check_coverage):
#   - the manifest: every config in exactly one tier; every claim a config makes is made by a subset
#     config or named `full-only` with a reason; no stale full-only line. A claim is
#       holds <Prop>@<axes>   an ok config checks <Prop> under that assignment of the manifest's
#                             `axes` constants (default Model Tls), e.g. holds TypeOK@Model=C,Tls=TRUE
#       control <Config>      a negative control (MC_Buggy_*, MC_Defect_*, MC_Limit_*), by name; its
#                             expected outcome is pinned by the coverage record below
#       reach <W_Prop>        a reachability witness
#     and, whatever the full-only lines say: every property some config holds is held by a subset
#     config, and every property some control expects violated is expected violated in the subset.
#     A control must be named MC_Buggy_/MC_Defect_/MC_Limit_ and a witness must be named *Witness*;
#   - the coverage record verification/tla/coverage.tsv (every config of every model: tier, expected
#     outcome, specification, axes, checked properties). It must equal the merge of its base with the
#     current configs. The base is the committed record, or $KEEL_TLA_COVERAGE_BASE (CI passes the
#     record of the base commit). The merge keeps tombstones: a config that left the subset
#     (`demoted`), a config that is gone (`dropped`), a property a config no longer checks (`lost`).
#     Each tombstone needs a line `demoted|dropped <model>/<Config> <reason>` or
#     `lost <model>/<Config>:<Prop> <reason>` in verification/tla/coverage-waivers.txt, and each
#     such line needs its tombstone. A config's expected outcome, specification and axes are its
#     identity: changing them fails (add a config under a new name and drop the old one instead);
#   - the coverage matrix block of each tiers.txt matches the configs.
#
# Usage: tools/check_tla.sh [--tier subset|full] [--jobs N] [--model <dir>]... [--list | --record | --check-manifest]
#        tools/check_tla.sh --selftest
#   --jobs N   TLC processes at a time (else $TLC_JOBS, else the default below)
#   --config-list FILE  partial execution, one exact tier config ID per line; its marker
#              is <tier>-partial and cannot qualify the tier with --verdict
#   KEEL_TLA_EVIDENCE  exclusive new directory for per-config verdict TSVs and raw TLC logs
#   --model    restrict to verification/tla/<dir> (repeatable)
#   --list     validate, print the selected configs; no TLC, no JDK needed
#   --check-manifest  validate only, and print the size of each tier (no TLC, no JDK needed)
#   --record   rewrite coverage.tsv and the tiers.txt coverage matrices from the configs (then
#              validate); a tombstone still needs its waiver line
#
# Completion marker. KEEL_TLA_DONE names a file a TLC run writes last, and only when every selected
# config produced a verdict (ok or FAIL): "tier <t>", "configs <n>", "verdicts <n>", "failed <k>",
# "result OK|FAILED". The file is removed first, so a marker left by an earlier run never counts. A run
# that is interrupted (a signal, a step or job timeout, a cancelled job) or whose worker died with a
# config unrun writes none. A config whose run left no verdict fails the run either way.
#        tools/check_tla.sh --verdict <marker> <tier> <outcome>
# turns a marker into the verdict CI reports: COMPLETE-PASS (every config of <tier> has its verdict,
# none failed, and the runner's step <outcome> is success), FAILED (every config has its verdict and
# some failed, or the step failed after a complete run), or INCOMPLETE (no marker, a malformed one,
# one for another tier, or a step that did not end in success or failure: timed out or cancelled).
# It exits 0 for COMPLETE-PASS only: an incomplete run is never a success.
#
# TLC is the pinned tla2tools.jar below, taken from $KEEL_TLA_JAR, or a cache ($KEEL_TLA_CACHE,
# default ~/.cache/keel-tla), downloaded there when missing; its SHA-256 is verified either way.
# Needs a JDK 11+ (`java`, or $JAVA). TLC_TIMEOUT (whole seconds, no unit suffix, default 600) bounds each config through
# timeout(1) or gtimeout, and the run fails if neither exists (TLC_TIMEOUT=0: no bound, explicitly). A
# config's `\* timeout:` allowance replaces TLC_TIMEOUT for that config when it is larger.
# Every TLC run is `-workers 1 -fp 0 -seed 0 -lncheck final`: one checking thread, a fixed fingerprint
# polynomial, a fixed seed, and temporal properties checked once, on the whole state space, so a
# config's outcome, state counts and counterexample do not depend on the job count, the machine or
# its load. (By default TLC also checks temporal properties during the search, on the part of the
# state space found by then, at times its clock sets; a temporal counterexample then depended on how
# fast the run went.)
#
# The configs are independent, so they run concurrently, each in its own working directory with its
# own java.io.tmpdir:
#   TLC_JOBS     TLC processes at a time. Default: one per CPU (each runs `-workers 1`, one checking
#                thread, plus the JVM's GC and JIT threads), at most one per 1280 MB of 3/4 of the
#                RAM, and at most the number of configs.
#   TLC_HEAP_MB  each process's heap (-Xmx). Default: 3/4 of the RAM (on Linux the available RAM) split across the jobs, less
#                256 MB of JVM overhead each, and never above the JVM's own default (1/4 of the RAM),
#                so the jobs together stay inside the machine.
#   KEEL_TLA_LOGS  where a failing config's directory (its full TLC log, and any trace file TLC
#                wrote) is kept. Default: a fresh directory, named when something fails.
# The verdicts print in config order (models, then their configs, sorted bytewise) whatever order the
# runs finish in: each prints once it and every verdict before it are in.
#
# --selftest checks the manifest and coverage validation on generated fixtures (no TLC) and that a
# canary log of a temporal check on a partial state space is caught (no TLC), then runs
# this checker over the fixtures in tools/tla_fixtures/ (not KEEL models), with one job and with four,
# and checks that a trace step seen only in a lasso's "Back to state" line counts, that a trace naming
# a step the counterexample lacks fails and keeps its log, that each run parses TLC's standard modules
# from its private tmpdir, that the four runs overlap, that each config runs exactly once (also with
# a mkdir(1) on PATH that exits 0 for an existing directory), that a fast config finishing before
# a slow one still prints after it (the four-job pass runs once more when the fast one did not end
# first, and must then show it), that a model of two modules runs each config on its named root
# with the other module next to it, and that an action property violation (expect: action) counts,
# but neither a temporal violation nor a cfg that also checks an invariant does. KEEL_TLA_MODELS overrides the directory of models (default
# verification/tla); KEEL_TLA_SCHEDLOG names a file that gets a "start <model>/<config>" and an
# "end <model>/<config>" line per run (for the self-test).
set -eu

TLA_VERSION=1.7.4
TLA_SHA256=936a262061c914694dfd669a543be24573c45d5aa0ff20a8b96b23d01e050e88
TLA_URL="https://github.com/tlaplus/tlaplus/releases/download/v$TLA_VERSION/tla2tools.jar"
JAVA=${JAVA:-java}
TLC_TIMEOUT=${TLC_TIMEOUT:-600}
TLC_JOBS=${TLC_JOBS:-}
TLC_HEAP_MB=${TLC_HEAP_MB:-}
KEEL_TLA_LOGS=${KEEL_TLA_LOGS:-}
KEEL_TLA_SCHEDLOG=${KEEL_TLA_SCHEDLOG:-}
KEEL_TLA_COVERAGE_BASE=${KEEL_TLA_COVERAGE_BASE:-}
KEEL_TLA_DONE=${KEEL_TLA_DONE:-}
KEEL_TLA_EVIDENCE=${KEEL_TLA_EVIDENCE:-}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
MODELS=${KEEL_TLA_MODELS:-$ROOT/verification/tla}
COVERAGE="$MODELS/coverage.tsv"
WAIVERS="$MODELS/coverage-waivers.txt"
MATRIX_BEGIN='# ---- coverage matrix (generated by tools/check_tla.sh --record; checked on every run) ----'
MATRIX_END='# ---- end of coverage matrix ----'

# verdict_of <marker> <tier> <step outcome>: print the run's verdict; status 0 for COMPLETE-PASS only.
verdict_of() {
    vm=$1; vt=$2; vo=$3
    if [ ! -f "$vm" ]; then
        echo "INCOMPLETE (timed out or cancelled): no completion marker; not every $vt-tier config produced a verdict (runner step: ${vo:-unknown})"
        return 1
    fi
    vfield() { awk -v k="$1" '$1 == k { print $2; exit }' "$vm"; }
    mt=$(vfield tier); mc=$(vfield configs); mv=$(vfield verdicts); mf=$(vfield failed); mr=$(vfield result)
    ok=1
    for x in "$mc" "$mv" "$mf"; do case $x in ''|*[!0-9]*) ok=0 ;; esac; done
    case "$mr" in OK|FAILED) ;; *) ok=0 ;; esac
    [ "$ok" -eq 0 ] || { [ "$mc" -gt 0 ] && [ "$mv" -eq "$mc" ] && [ "$mf" -le "$mc" ]; } || ok=0
    if [ "$ok" -eq 0 ]; then
        echo "INCOMPLETE (timed out or cancelled): the completion marker is malformed or not every config has a verdict ($(tr '\n' ' ' < "$vm"))"
        return 1
    fi
    if [ "$mt" != "$vt" ]; then
        echo "INCOMPLETE (timed out or cancelled): the completion marker is for the $mt tier, not $vt"
        return 1
    fi
    case "$vo" in
    success|failure) ;;
    *) echo "INCOMPLETE (timed out or cancelled): the runner step ended '${vo:-unknown}' after writing its marker"; return 1 ;;
    esac
    if [ "$mr" = OK ] && [ "$mf" -eq 0 ] && [ "$vo" = success ]; then
        echo "COMPLETE-PASS: all $mc configs of the $mt tier produced a verdict and got their expected outcome"
        return 0
    fi
    if [ "$mr" = OK ] && [ "$mf" -eq 0 ]; then
        echo "FAILED: all $mc configs of the $mt tier passed, but the runner step failed"
    else
        echo "FAILED: $mf of $mc configs of the $mt tier did not get their expected outcome (every config produced a verdict)"
    fi
    return 1
}
if [ "${1:-}" = --verdict ]; then
    [ $# -eq 4 ] || { echo "usage: check_tla.sh --verdict <marker> <tier> <step outcome>"; exit 2; }
    verdict_of "$2" "$3" "$4"
    exit $?
fi

# partial_temporal_check <log>: true when TLC checked temporal properties on a part of the state space
# (its periodic check during the search). Every run is -lncheck final, so such a log fails its config:
# the verdict and the counterexample would depend on the run's speed.
partial_temporal_check() {
    grep -q 'temporal properties for the current state space' "$1"
}

if [ "${1:-}" = --selftest ]; then
    st=$(mktemp -d "${TMPDIR:-/tmp}/keel-tla-selftest.XXXXXX")
    trap 'rm -rf "$st"' EXIT
    trap 'exit 130' INT TERM
    fail=0

    # ---- the partial temporal check gate (no TLC): a canary log line must be caught ----
    printf '%s\n' 'Checking 2 branches of temporal properties for the current state space with 15582 total distinct states at (2026-12-07 12:43:34)' > "$st/partial.log"
    printf '%s\n' 'Checking 2 branches of temporal properties for the complete state space with 39376 total distinct states at (2026-12-07 12:53:38)' > "$st/final.log"
    partial_temporal_check "$st/partial.log" \
        || { echo "check-tla selftest: FAIL: a temporal check on the current (partial) state space was not caught"; fail=1; }
    ! partial_temporal_check "$st/final.log" \
        || { echo "check-tla selftest: FAIL: the check on the complete state space was taken for a partial one"; fail=1; }

    # ---- manifest and coverage validation (no TLC) ----
    # A tiered model m: two ok configs on two axis assignments, a control, a witness.
    v="$st/v"
    mkcfg() { # <file> <expect> <Model> <Tls> <checks...>
        f=$1; e=$2; mo=$3; tl=$4; shift 4
        { printf '%s\n' "\\* expect: $e"; case $e in ok) ;; *) printf '%s\n' '\* trace: Go' ;; esac
          printf '%s\n' 'SPECIFICATION Spec' 'CONSTANTS' "  Model = \"$mo\"" "  Tls = $tl" '  N = 1' \
              "INVARIANTS $*" 'CHECK_DEADLOCK FALSE'; } > "$f"
    }
    mkfix() {
        rm -rf "$v"; mkdir -p "$v/m"
        : > "$v/m/M.tla"
        mkcfg "$v/m/MC_Safe_A.cfg" ok R TRUE P Q
        mkcfg "$v/m/MC_Safe_B.cfg" ok C FALSE P
        mkcfg "$v/m/MC_Buggy_P.cfg" 'invariant P' R TRUE P
        mkcfg "$v/m/MC_Witness_X.cfg" 'invariant W_X' R TRUE W_X
        { echo 'axes Model Tls'
          echo 'subset MC_Safe_A 1 safety'
          echo 'full MC_Safe_B 1 safety'
          echo 'subset MC_Buggy_P 1 mutation'
          echo 'subset MC_Witness_X 1 witness'
          echo 'full-only holds P@Model=C,Tls=FALSE the C/plain twin, for the self-test'
          echo "$MATRIX_BEGIN"; echo "$MATRIX_END"; } > "$v/m/tiers.txt"
        : > "$v/coverage-waivers.txt"
        KEEL_TLA_MODELS="$v" sh "$0" --record > "$st/rec.out" 2>&1 \
            || { echo "check-tla selftest: FAIL: the fixture did not record"; sed 's/^/    /' "$st/rec.out"; fail=1; }
    }
    # vcase <name> <want: ok|fail> <grep pattern of the output or ''>; runs --list
    vcase() {
        out=$(KEEL_TLA_MODELS="$v" sh "$0" --list 2>&1) && rc=0 || rc=$?
        if [ "$2" = ok ] && [ $rc -ne 0 ]; then
            echo "check-tla selftest: FAIL ($1): the validation failed"; printf '%s\n' "$out" | sed 's/^/    /'; fail=1
        elif [ "$2" = fail ] && [ $rc -eq 0 ]; then
            echo "check-tla selftest: FAIL ($1): the validation passed"; printf '%s\n' "$out" | sed 's/^/    /'; fail=1
        elif [ -n "$3" ] && ! printf '%s\n' "$out" | grep -q -- "$3"; then
            echo "check-tla selftest: FAIL ($1): no '$3' in the output"; printf '%s\n' "$out" | sed 's/^/    /'; fail=1
        fi
    }
    sub_tier() { # <config> <tier>: move a config to a tier in the fixture manifest
        sed "s/^[a-z]* $1 /$2 $1 /" "$v/m/tiers.txt" > "$v/m/tiers.new" && mv "$v/m/tiers.new" "$v/m/tiers.txt"
    }
    mkfix; vcase baseline ok ''
    grep -q '^#   P$' "$v/m/tiers.txt" || { echo "check-tla selftest: FAIL: no coverage matrix recorded"; fail=1; }
    mkfix; sub_tier MC_Buggy_P full
    echo 'full-only control MC_Buggy_P waived, for the self-test' >> "$v/m/tiers.txt"
    vcase 'a control left the subset' fail 'no subset config expects P violated'
    mkfix; sub_tier MC_Witness_X full
    echo 'full-only reach W_X waived, for the self-test' >> "$v/m/tiers.txt"
    vcase 'a demotion, not recorded' fail 'coverage.tsv is not the record'
    KEEL_TLA_MODELS="$v" sh "$0" --record > /dev/null 2>&1 \
        && { echo "check-tla selftest: FAIL: a demotion without a waiver recorded cleanly"; fail=1; }
    vcase 'a demotion without a waiver' fail 'demoted m/MC_Witness_X needs a line'
    echo 'demoted m/MC_Witness_X for the self-test' >> "$v/coverage-waivers.txt"
    vcase 'a demotion with its waiver' ok ''
    cp "$v/coverage.tsv" "$st/base.tsv"
    sed '/^demoted /d' "$v/coverage-waivers.txt" > "$st/w" && cp "$st/w" "$v/coverage-waivers.txt"
    vcase 'a waiver removed after recording' fail 'demoted m/MC_Witness_X needs a line'
    echo 'demoted m/MC_Witness_X for the self-test' >> "$v/coverage-waivers.txt"
    # A hand edit that hides the tombstone (and drops its waiver) passes against the committed
    # record alone, and is caught against the base record (what CI passes).
    sed 's/	demoted	/	full	/' "$v/coverage.tsv" > "$st/c" && cp "$st/c" "$v/coverage.tsv"
    sed '/^demoted /d' "$v/coverage-waivers.txt" > "$st/w" && cp "$st/w" "$v/coverage-waivers.txt"
    vcase 'a hand-edited record, no base' ok ''
    out=$(KEEL_TLA_COVERAGE_BASE="$st/base.tsv" KEEL_TLA_MODELS="$v" sh "$0" --list 2>&1) && rc=0 || rc=$?
    if [ $rc -eq 0 ] || ! printf '%s\n' "$out" | grep -q 'merged onto the base record'; then
        echo "check-tla selftest: FAIL: a hand-edited record was not caught against its base"
        printf '%s\n' "$out" | sed 's/^/    /'; fail=1
    fi
    mkfix; mkcfg "$v/m/MC_Safe_A.cfg" ok R TRUE P
    vcase 'a property dropped from a config, not recorded' fail 'coverage.tsv is not the record'
    KEEL_TLA_MODELS="$v" sh "$0" --record > /dev/null 2>&1 || true
    vcase 'a property dropped without a waiver' fail 'lost m/MC_Safe_A:Q needs a line'
    echo 'lost m/MC_Safe_A:Q for the self-test' >> "$v/coverage-waivers.txt"
    vcase 'a dropped property with its waiver' ok ''
    mkfix; rm "$v/m/MC_Witness_X.cfg"; sed '/MC_Witness_X/d' "$v/m/tiers.txt" > "$v/m/t" && mv "$v/m/t" "$v/m/tiers.txt"
    KEEL_TLA_MODELS="$v" sh "$0" --record > /dev/null 2>&1 || true
    vcase 'a config removed without a waiver' fail 'dropped m/MC_Witness_X needs a line'
    mkfix; sed '/^full-only holds P@Model=C,Tls=FALSE/d' "$v/m/tiers.txt" > "$v/m/t" && mv "$v/m/t" "$v/m/tiers.txt"
    vcase 'a TLS/plain hold kept in the full tier silently' fail "holds P@Model=C,Tls=FALSE' is made by no subset config"
    mkfix; mkcfg "$v/m/MC_Buggy_P.cfg" 'invariant Q' R TRUE Q
    vcase 'a control whose expected outcome changed' fail 'identity'
    mkfix; mkcfg "$v/m/MC_Safe_B.cfg" ok C TRUE P
    vcase 'a config whose axes changed' fail 'identity'
    mkfix; mkcfg "$v/m/MC_Buggy_Q.cfg" ok R TRUE P; echo 'subset MC_Buggy_Q 1 x' >> "$v/m/tiers.txt"
    KEEL_TLA_MODELS="$v" sh "$0" --record > /dev/null 2>&1 || true
    vcase 'a control named config that expects ok' fail 'is named as a negative control'
    mkfix; sed 's/^\\\* trace: Go$/\\* trace: Other/' "$v/m/MC_Buggy_P.cfg" > "$v/m/c" && mv "$v/m/c" "$v/m/MC_Buggy_P.cfg"
    vcase 'a control whose trace steps changed' fail 'identity'
    mkfix; echo 'full-only reach W_X stale, for the self-test' >> "$v/m/tiers.txt"
    vcase 'a stale full-only line' fail 'is stale'
    mkfix; mkcfg "$v/m/MC_Reach_Y.cfg" 'invariant W_Y' R TRUE W_Y; echo 'subset MC_Reach_Y 1 x' >> "$v/m/tiers.txt"
    KEEL_TLA_MODELS="$v" sh "$0" --record > /dev/null 2>&1 || true
    vcase 'a witness not named *Witness*' fail 'not named \*Witness\*'
    # A whole model removed (its directory, or only its spec) is dropped row by row, not skipped.
    mkfix; cp -R "$v/m" "$v/m2"; KEEL_TLA_MODELS="$v" sh "$0" --record > /dev/null 2>&1
    rm -rf "$v/m2"
    vcase 'a model removed' fail 'dropped m2/MC_Safe_A needs a line'
    mkfix; cp -R "$v/m" "$v/m2"; KEEL_TLA_MODELS="$v" sh "$0" --record > /dev/null 2>&1; rm "$v/m2/M.tla"
    vcase 'a model whose spec was removed' fail 'dropped m2/MC_Safe_A needs a line'
    rm -rf "$v/m2"
    mkfix; sub_tier MC_Safe_A full; echo 'full-only holds P@Model=R,Tls=TRUE x' >> "$v/m/tiers.txt"
    echo 'full-only holds Q@Model=R,Tls=TRUE x' >> "$v/m/tiers.txt"
    vcase 'the last subset hold of a property waived' fail 'no subset config holds P'
    # A time allowance: one line, a positive count of seconds.
    # Several modules: each config names its root, an existing module, which is part of its identity.
    mkfix; : > "$v/m/N.tla"
    vcase 'two modules, no root named' fail 'holds more than one module'
    mkfix; printf '%s\n' '\* module: Q' >> "$v/m/MC_Safe_A.cfg"
    vcase 'a root module that does not exist' fail 'its module Q has no Q.tla'
    mkfix; printf '%s\n' '\* module: M' >> "$v/m/MC_Safe_A.cfg"
    vcase 'a root named later changes the identity' fail 'identity'
    mkfix; printf '%s\n' '\* timeout: 900' >> "$v/m/MC_Safe_A.cfg"
    vcase 'a time allowance' ok ''
    mkfix; printf '%s\n' '\* timeout: 15m' >> "$v/m/MC_Safe_A.cfg"
    vcase 'a time allowance that is not a count' fail 'want one .* timeout: <seconds>. line'
    mkfix; printf '%s\n' '\* timeout: 900' '\* timeout: 1200' >> "$v/m/MC_Safe_A.cfg"
    vcase 'two time allowances' fail 'want one .* timeout: <seconds>. line'

    # ---- the TLC runner over tools/tla_fixtures/ ----
    # b_ended_first <schedlog>: order/MC_B_Fast ended before order/MC_A_Slow in that run.
    b_ended_first() {
        a=$(grep -n '^end order/MC_A_Slow$' "$1" | cut -d: -f1)
        b=$(grep -n '^end order/MC_B_Fast$' "$1" | cut -d: -f1)
        [ -n "$a" ] && [ -n "$b" ] && [ "$b" -lt "$a" ]
    }
    # The four-job pass runs once more (4r) only when MC_B_Fast did not end first in it: without that
    # the order check below proves nothing about that pass. One scheduling hiccup (a slow JVM start on
    # a loaded machine) then cannot fail the self-test, while an ordering bug, or a B that never ends
    # first, still does: every assertion runs on both passes, and the final pass must show B first.
    for p in 1 4 4r; do
        j=${p%r}
        if [ "$p" = 4r ]; then
            ! b_ended_first "$st/sched4" || break
            echo "check-tla selftest: note (jobs 4): MC_B_Fast did not finish before MC_A_Slow; running the four-job pass once more"
            for f in logs sched done out order; do mv "$st/${f}4" "$st/${f}4.try1"; done
        fi
        mkdir "$st/logs$j"
        echo 'stale' > "$st/done$j"
        out=$(KEEL_TLA_MODELS="$ROOT/tools/tla_fixtures" TLC_JOBS=$j KEEL_TLA_LOGS="$st/logs$j" \
              KEEL_TLA_SCHEDLOG="$st/sched$j" KEEL_TLA_DONE="$st/done$j" sh "$0" 2>&1) && rc=0 || rc=$?
        printf '%s\n' "$out" > "$st/out$j"
        printf '%s\n' "$out" | grep -q '^check-tla: ok   lasso/MC_Lasso: ' \
            || { echo "check-tla selftest: FAIL (jobs $j): the lasso's cycle-closing step (Back to state) was not accepted"; fail=1; }
        printf '%s\n' "$out" | grep -q '^check-tla: FAIL lasso/MC_Lasso_MissingStep: trace lacks a Nope step' \
            || { echo "check-tla selftest: FAIL (jobs $j): a trace step the counterexample lacks was not rejected"; fail=1; }
        [ "$rc" -ne 0 ] || { echo "check-tla selftest: FAIL (jobs $j): the run with a failing fixture exited 0"; fail=1; }
        # expect: action is not met by a temporal violation, nor by a cfg that also checks an invariant.
        printf '%s\n' "$out" | grep -q '^check-tla: FAIL lasso/MC_Lasso_ActionWrong: no action property violation reported' \
            || { echo "check-tla selftest: FAIL (jobs $j): a temporal violation was taken for an action property one"; fail=1; }
        printf '%s\n' "$out" | grep -q '^check-tla: FAIL order/MC_C_FrozenInv: the cfg must check exactly PROPERTY Frozen and no invariant' \
            || { echo "check-tla selftest: FAIL (jobs $j): an action expectation with an invariant in its cfg was accepted"; fail=1; }
        [ -s "$st/logs$j/lasso-MC_Lasso_MissingStep/tlc.log" ] \
            || { echo "check-tla selftest: FAIL (jobs $j): the failing config's TLC log was not kept"; fail=1; }
        # The race a shared java.io.tmpdir allows is rare, so check its cause, not its symptom: TLC
        # parsed its standard modules from the run's own directory.
        grep -q '^Parsing file .*/run/[0-9]*/attempt\.[^/]*/tmp/Naturals\.tla$' "$st/logs$j/lasso-MC_Lasso_MissingStep/tlc.log" \
            || { echo "check-tla selftest: FAIL (jobs $j): TLC did not read its standard modules from the run's private tmpdir"; fail=1; }
        grep -q '^Running breadth-first search Model-Checking with fp 0 and seed 0 with 1 worker' \
            "$st/logs$j/lasso-MC_Lasso_MissingStep/tlc.log" \
            || { echo "check-tla selftest: FAIL (jobs $j): TLC did not run with -workers 1 -fp 0 -seed 0"; fail=1; }
        [ ! -e "$st/logs$j/lasso-MC_Lasso" ] \
            || { echo "check-tla selftest: FAIL (jobs $j): a passing config's directory was kept"; fail=1; }
        # A complete run with a failing config: the marker says so, and the verdict is FAILED.
        [ "$(tr '\n' ' ' < "$st/done$j" 2>/dev/null | sed 's/ elapsed .*//')" = 'tier full configs 7 verdicts 7 failed 3 result FAILED' ] \
            || { echo "check-tla selftest: FAIL (jobs $j): the completion marker is not 'every config has a verdict, one failed'"; fail=1; }
        v=$(sh "$0" --verdict "$st/done$j" full failure) && vrc=0 || vrc=$?
        case "$vrc $v" in "1 FAILED: 3 of 7 "*) ;; *)
            echo "check-tla selftest: FAIL (jobs $j): a complete run with a failure gave '$v' (status $vrc)"; fail=1 ;; esac
        # The verdicts in the order printed, as "<model>/<config> <verdict>".
        printf '%s\n' "$out" | sed -En 's/^check-tla: (ok|FAIL) +([^:]+):.*/\2 \1/p' > "$st/order$j"
    done
    want='lasso/MC_Lasso ok
lasso/MC_Lasso_ActionWrong FAIL
lasso/MC_Lasso_MissingStep FAIL
order/MC_A_Slow ok
order/MC_B_Fast ok
order/MC_C_Frozen ok
order/MC_C_FrozenInv FAIL'
    for j in 1 4.try1 4; do
        [ "$j" != 4.try1 ] || [ -f "$st/order$j" ] || continue
        [ "$(cat "$st/order$j")" = "$want" ] \
            || { echo "check-tla selftest: FAIL (jobs $j): the verdicts are not in config order"; fail=1; }
    done
    # With four jobs every fixture starts before any ends, and the fast config ends before the slow
    # one, so the order check above held against the finish order.
    first_end=$(grep -n '^end ' "$st/sched4" | head -1 | cut -d: -f1)
    starts=$(head -n "$((${first_end:-1} - 1))" "$st/sched4" | grep -c '^start ' || true)
    [ "$starts" -eq 4 ] \
        || { echo "check-tla selftest: FAIL (jobs 4): four of the fixtures did not run concurrently"; fail=1; }
    a=$(grep -n '^end order/MC_A_Slow$' "$st/sched4" | cut -d: -f1)
    b=$(grep -n '^end order/MC_B_Fast$' "$st/sched4" | cut -d: -f1)
    [ -n "$a" ] && [ -n "$b" ] && [ "$b" -lt "$a" ] \
        || { echo "check-tla selftest: FAIL (jobs 4): MC_B_Fast did not finish before MC_A_Slow, so the order check proved nothing"; fail=1; }
    # Each config runs exactly once, however the workers race for it. The second pass puts a mkdir
    # first on PATH that exits 0 for a directory that already exists, as Rust coreutils' mkdir does
    # when it loses a creation race: a claim taken with mkdir(1) lets every worker run every config.
    mkdir "$st/shim"
    realmkdir=$(command -v mkdir)
    printf '#!/bin/sh\nexec %s -p "$@"\n' "$realmkdir" > "$st/shim/mkdir"
    chmod +x "$st/shim/mkdir"
    mkdir "$st/logs-shim"
    PATH="$st/shim:$PATH" KEEL_TLA_MODELS="$ROOT/tools/tla_fixtures" TLC_JOBS=4 KEEL_TLA_LOGS="$st/logs-shim" \
        KEEL_TLA_SCHEDLOG="$st/sched-shim" sh "$0" > "$st/out-shim" 2>&1 || true
    # A config's time allowance replaces a smaller TLC_TIMEOUT for that config only. Each TLC run
    # starts 3 s late (a JAVA that sleeps first), so with a 2 s bound every fixture times out but the
    # one allowed 300 s.
    cp -R "$ROOT/tools/tla_fixtures" "$st/fx"
    printf '%s\n' '\* timeout: 300' >> "$st/fx/order/MC_A_Slow.cfg"
    realjava=$(command -v "$JAVA" || echo "$JAVA")
    printf '#!/bin/sh\n[ "$1" = -version ] || sleep 3\nexec "%s" "$@"\n' "$realjava" > "$st/slowjava"
    chmod +x "$st/slowjava"
    out=$(KEEL_TLA_MODELS="$st/fx" JAVA="$st/slowjava" TLC_TIMEOUT=2 TLC_JOBS=4 KEEL_TLA_LOGS="$st/logs-to" \
          sh "$0" 2>&1) || true
    printf '%s\n' "$out" > "$st/out-to"
    printf '%s\n' "$out" | grep -q '^check-tla: ok   order/MC_A_Slow: ' \
        || { echo "check-tla selftest: FAIL: a config's '\\* timeout:' allowance did not replace a smaller TLC_TIMEOUT"; fail=1; }
    printf '%s\n' "$out" | grep -q '^check-tla: FAIL order/MC_B_Fast: .*its 2s bound ran out' \
        || { echo "check-tla selftest: FAIL: TLC_TIMEOUT did not bound a config without an allowance"; fail=1; }
    for j in 1 4 -shim; do
        nst=$(grep -c '^start ' "$st/sched$j" 2>/dev/null || true)
        dup=$(grep '^start ' "$st/sched$j" 2>/dev/null | sort | uniq -d | tr '\n' ' ')
        [ "${nst:-0}" -eq 7 ] && [ -z "$dup" ] \
            || { echo "check-tla selftest: FAIL (jobs $j): $nst starts for 7 configs, not one each (run more than once: ${dup:-none})"; fail=1; }
    done

    # An interrupted run (what a step timeout or a cancelled job does) fails and writes no marker, and
    # a marker left by an earlier run is gone.
    echo 'tier full' > "$st/done-int"
    KEEL_TLA_MODELS="$ROOT/tools/tla_fixtures" TLC_JOBS=1 KEEL_TLA_LOGS="$st/logs-int" \
        KEEL_TLA_SCHEDLOG="$st/sched-int" KEEL_TLA_DONE="$st/done-int" sh "$0" > "$st/out-int" 2>&1 &
    ipid=$!
    k=0
    while [ $k -lt 120 ] && ! grep -q '^start ' "$st/sched-int" 2>/dev/null; do sleep 1; k=$((k + 1)); done
    kill -TERM "$ipid" 2>/dev/null || true
    wait "$ipid" && irc=0 || irc=$?
    [ "$irc" -ne 0 ] || { echo "check-tla selftest: FAIL: an interrupted run exited 0"; fail=1; }
    [ ! -e "$st/done-int" ] || { echo "check-tla selftest: FAIL: an interrupted run left a completion marker"; fail=1; }
    v=$(sh "$0" --verdict "$st/done-int" full cancelled) && vrc=0 || vrc=$?
    case "$vrc $v" in "1 INCOMPLETE (timed out or cancelled): no completion marker"*) ;; *)
        echo "check-tla selftest: FAIL: an interrupted run gave '$v' (status $vrc)"; fail=1 ;; esac
    # The verdict of a marker (no TLC).
    vcheck() { # <description> <marker text or -> <tier> <outcome> <want status> <want verdict prefix>
        if [ "$2" = - ]; then rm -f "$st/m"; else printf '%s\n' "$2" | tr ';' '\n' > "$st/m"; fi
        v=$(sh "$0" --verdict "$st/m" "$3" "$4") && vrc=0 || vrc=$?
        case "$vrc $v" in "$5 $6"*) ;; *)
            echo "check-tla selftest: FAIL (verdict: $1): got '$v' (status $vrc), want status $5 and '$6...'"; fail=1 ;; esac
    }
    okm='tier full;configs 4;verdicts 4;failed 0;result OK'
    vcheck 'complete and passing'    "$okm" full success   0 'COMPLETE-PASS'
    vcheck 'no marker, timed out'    -      full failure   1 'INCOMPLETE (timed out or cancelled): no completion marker'
    vcheck 'no marker, step success' -      full success   1 'INCOMPLETE'
    vcheck 'cancelled after marker'  "$okm" full cancelled 1 'INCOMPLETE'
    vcheck 'another tier'            'tier subset;configs 4;verdicts 4;failed 0;result OK' full success 1 'INCOMPLETE'
    vcheck 'a missing verdict'       'tier full;configs 4;verdicts 3;failed 0;result OK' full success 1 'INCOMPLETE'
    vcheck 'a truncated marker'      'tier full;configs 4' full success 1 'INCOMPLETE'
    vcheck 'complete, step failed'   "$okm" full failure   1 'FAILED'
    vcheck 'complete with failures'  'tier full;configs 4;verdicts 4;failed 2;result FAILED' full failure 1 'FAILED: 2 of 4'
    if [ $fail -ne 0 ]; then
        for j in 1 4.try1 4 -shim -to; do
            [ -f "$st/out$j" ] || continue
            echo "  jobs $j:"
            sed 's/^/    /' "$st/out$j"
            [ ! -f "$st/sched$j" ] || sed 's/^/    sched: /' "$st/sched$j"
        done
        exit 1
    fi
    echo "check-tla selftest: OK (manifest and coverage validation: demotion, dropped config, property and"
    echo "  model, identity and trace change, stale full-only, naming, TLS axis, hand-edited record, property"
    echo "  floor; a partial temporal check caught; lasso step accepted; a missing"
    echo "  step rejected and its log kept; private tmpdirs; four concurrent runs printed in config order;"
    echo "  each config run exactly once, even with a mkdir that does not fail on an existing directory;"
    echo "  a cfg's '\\* timeout:' allowance over a smaller TLC_TIMEOUT, and its validation;"
    echo "  a model of two modules run on its named root; an action property violation classified, a
  temporal one or an extra invariant refused for it;
  a completion marker only after every verdict, none from an interrupted run; COMPLETE-PASS,"
    echo "  FAILED and INCOMPLETE verdicts)"
    exit 0
fi

tier=full
models=""
allmodels=1
mode=run
config_list=""
while [ $# -gt 0 ]; do
    case "$1" in
    --tier) tier=${2:-}; shift 2 ;;
    --jobs) TLC_JOBS=${2:-}; shift 2 ;;
    --config-list) config_list=${2:-}; shift 2 ;;
    --model) models="$models ${2:-}"; allmodels=0; shift 2 ;;
    --list) mode=list; shift ;;
    --record) mode=record; shift ;;
    --check-manifest) mode=manifest; shift ;;
    *) echo "check-tla: unknown argument $1 (usage: check_tla.sh [--tier subset|full] [--jobs N] [--model <dir>]... [--list | --record | --check-manifest] | --selftest)"; exit 2 ;;
    esac
done
case "$tier" in subset|full) ;; *) echo "check-tla: --tier must be subset or full"; exit 2 ;; esac
[ -z "$config_list" ] || [ "$mode" = run ] || { echo "check-tla: --config-list is only valid for a run"; exit 2; }
# A marker from an earlier run must not vouch for this one (see "Completion marker" above).
if [ "$mode" = run ] && [ -n "$KEEL_TLA_DONE" ]; then
    rm -f "$KEEL_TLA_DONE" "$KEEL_TLA_DONE.tmp"
    [ ! -e "$KEEL_TLA_DONE" ] || { echo "check-tla: FAILED: cannot remove the old completion marker $KEEL_TLA_DONE"; exit 1; }
fi

work=$(mktemp -d "${TMPDIR:-/tmp}/keel-tla.XXXXXX")
pids=""
madelogs=""
stop() {
    # shellcheck disable=SC2086
    [ -z "$pids" ] || kill $pids 2>/dev/null || true
    wait 2>/dev/null || true
}
# A failure-log directory this run made is removed again when nothing was kept in it.
trap 'stop; rm -rf "$work"; [ -z "$madelogs" ] || rmdir "$madelogs" 2>/dev/null || true' EXIT
trap 'exit 130' INT TERM

saved_lc_all=${LC_ALL-}
LC_ALL=C
export LC_ALL

# facts_of <cfg> <axes>: "<expect>\t<spec>\t<axes>\t<checks>\t<trace>" of one config. <axes> is the
# comma-separated assignment of the named constants the config sets ("-" when none), <checks> the
# sorted invariants and properties it checks.
facts_of() {
    awk -v axes="$2" '
        BEGIN { na = split(axes, A, " ") }
        /^\\\*/ {
            if (expect == "" && $0 ~ /^\\\* expect: /) { expect = $0; sub(/^\\\* expect: */, "", expect) }
            if (trace == "" && $0 ~ /^\\\* trace: /) { trace = $0; sub(/^\\\* trace: */, "", trace) }
            if (mod == "" && $0 ~ /^\\\* module: /) { mod = $0; sub(/^\\\* module: */, "", mod); sub(/[ \t]+$/, "", mod) }
            next
        }
        /^SPECIFICATION/ { spec = $2; next }
        /^(INVARIANTS?|PROPERT(Y|IES))([ \t]|$)/ { for (i = 2; i <= NF; i++) chk[$i] = 1; next }
        {
            line = $0; sub(/^CONSTANTS?[ \t]*/, "", line)
            if (line ~ /^[ \t]*[A-Za-z_][A-Za-z0-9_]*[ \t]*=/) {
                k = line; sub(/^[ \t]*/, "", k); sub(/[ \t]*=.*/, "", k)
                val = line; sub(/^[^=]*=[ \t]*/, "", val); gsub(/["\t ]/, "", val); V[k] = val
            }
        }
        END {
            ax = (mod == "" ? "" : "Module=" mod)
            for (i = 1; i <= na; i++) if (A[i] in V) ax = ax (ax == "" ? "" : ",") A[i] "=" V[A[i]]
            if (mod != "" && spec != "") spec = mod "!" spec
            n = 0; for (c in chk) L[++n] = c
            for (i = 2; i <= n; i++) { t = L[i]; for (j = i - 1; j >= 1 && L[j] > t; j--) L[j + 1] = L[j]; L[j + 1] = t }
            cs = ""; for (i = 1; i <= n; i++) cs = cs (i > 1 ? " " : "") L[i]
            printf "%s\t%s\t%s\t%s\t%s\n", (expect == "" ? "-" : expect), (spec == "" ? "-" : spec), \
                (ax == "" ? "-" : ax), (cs == "" ? "-" : cs), (trace == "" ? "-" : trace)
        }' "$1"
}

# Every config of every selected model, in config order, as one line of $work/facts:
#   <model> <config> <tier> <expect> <spec> <axes> <checks> <trace>    (tab-separated)
# and its run task in $work/run/<n>/.task when the selected tier runs it.
bad=0
n=0
: > "$work/facts"
: > "$work/sel"
mkdir "$work/run" "$work/res" "$work/claim" "$work/done"
for dir in "$MODELS"/*/; do
    model=$(basename "$dir")
    if [ -n "$models" ]; then
        case " $models " in *" $model "*) ;; *) continue ;; esac
    fi
    set -- "$dir"*.tla
    [ -f "$1" ] || continue
    nmod=$#
    spec=$1
    echo "$model" >> "$work/sel"
    manifest=""
    axes="Model Tls"
    if [ -f "$dir/tiers.txt" ]; then
        manifest="$dir/tiers.txt"
        a=$(awk '$1 == "axes" { $1 = ""; sub(/^ /, ""); print; exit }' "$manifest")
        [ -z "$a" ] || axes=$a
    fi
    for cfg in "$dir"*.cfg; do
        [ -f "$cfg" ] || continue
        name=$(basename "$cfg" .cfg)
        # Property names are read from the keyword's own line; a list on continuation lines would be
        # recorded as no checks, so a property dropped from it would leave no tombstone.
        if grep -Eq '^(INVARIANTS?|PROPERT(Y|IES))[[:space:]]*$' "$cfg"; then
            echo "check-tla: FAILED: $model/$name.cfg: write its INVARIANT(S)/PROPERT(Y|IES) names on the keyword's line"
            bad=1
        fi
        # A time allowance is a whole number of seconds, stated at most once.
        if grep -q '^\\\* timeout:' "$cfg"; then
            ta=$(grep -c '^\\\* timeout:' "$cfg")
            tv=$(sed -n 's/^\\\* timeout: *//p' "$cfg" | head -1)
            case "$ta $tv" in "1 "*[!0-9]*|"1 "|"1 0"*) ta=bad ;; esac
            [ "$ta" = 1 ] || { echo "check-tla: FAILED: $model/$name.cfg: want one '\\* timeout: <seconds>' line, a positive count"; bad=1; }
        fi
        # The root module: the model's only one, or the one the config names.
        root=$(sed -n 's/^\\\* module: *//p' "$cfg" | head -1 | sed 's/[[:space:]]*$//')
        if [ -n "$root" ]; then
            [ -f "$dir$root.tla" ] || { echo "check-tla: FAILED: $model/$name.cfg: its module $root has no $root.tla in $model"; bad=1; }
        elif [ "$nmod" -ne 1 ]; then
            echo "check-tla: FAILED: $model/$name.cfg: $model holds more than one module; name the root in a '\\* module: <Name>' line"
            bad=1
            root=$(basename "$spec" .tla)
        else
            root=$(basename "$spec" .tla)
        fi
        t=subset
        if [ -n "$manifest" ]; then
            t=$(awk -v c="$name" '($1 == "subset" || $1 == "full") && $2 == c { print $1; exit }' "$manifest")
            [ -n "$t" ] || t=none
        fi
        printf '%s\t%s\t%s\t%s\n' "$model" "$name" "$t" "$(facts_of "$cfg" "$axes")" >> "$work/facts"
        if [ "$tier" = full ] || [ "$t" = subset ]; then
            n=$((n + 1))
            mkdir "$work/run/$n"
            cp "$dir"*.tla "$cfg" "$work/run/$n/"
            printf '%s\n%s\n%s\n' "$model" "$name" "$root" > "$work/run/$n/.task"
        fi
    done
done

# matrix_of <model>: the coverage matrix of a tiered model, as tiers.txt comment lines.
matrix_of() {
    awk -F '\t' -v m="$1" '
        $1 != m { next }
        {
            c = $2; sub(/^MC_/, "", c); sub_ = ($3 == "subset")
            if ($4 == "ok") { split($7, P, " "); for (i in P) { prop[P[i]] = 1; add(P[i], "holds", sub_, c) } }
            else if ($4 !~ / W_/) { split($4, E, " "); prop[E[2]] = 1; add(E[2], "fails", sub_, c) }
        }
        function add(p, k, s, c,   key) {
            key = p SUBSEP k SUBSEP s
            L[key] = (key in L) ? L[key] " " c : c
        }
        function srt(s,   n, X, i, j, t, o) {
            n = split(s, X, " ")
            for (i = 2; i <= n; i++) { t = X[i]; for (j = i - 1; j >= 1 && X[j] > t; j--) X[j + 1] = X[j]; X[j + 1] = t }
            o = ""; for (i = 1; i <= n; i++) o = o (i > 1 ? " " : "") X[i]
            return (o == "" ? "-" : o)
        }
        END {
            n = 0; for (p in prop) Q[++n] = p
            for (i = 2; i <= n; i++) { t = Q[i]; for (j = i - 1; j >= 1 && Q[j] > t; j--) Q[j + 1] = Q[j]; Q[j + 1] = t }
            for (i = 1; i <= n; i++) {
                p = Q[i]
                print "#   " p
                print "#     holds  subset: " srt(L[p, "holds", 1]) " | full tier only: " srt(L[p, "holds", 0])
                print "#     fails  subset: " srt(L[p, "fails", 1]) " | full tier only: " srt(L[p, "fails", 0])
            }
        }' "$work/facts"
}

# validate_manifest <model dir>: see the header.
validate_manifest() {
    d=$1; m="$d/tiers.txt"; model=$(basename "$d")
    awk -F '\t' -v m="$model" '$1 == m' "$work/facts" > "$work/mfacts"
    awk -v model="$model" '
        function err(s) { print "check-tla: FAILED: " model ": " s; bad = 1 }
        FNR == NR {
            if ($0 ~ /^[ \t]*(#|$)/ || $1 == "axes") next
            if ($1 == "subset" || $1 == "full") {
                if (NF < 2) { err("tiers.txt:" FNR ": no config"); next }
                if ($2 in tier) err("tiers.txt lists " $2 " twice")
                tier[$2] = $1; next
            }
            if ($1 == "full-only") {
                if (NF < 4) { err("tiers.txt:" FNR ": full-only needs a claim and a reason"); next }
                c = $2 " " $3
                if (c in waived) err("tiers.txt states full-only " c " twice")
                waived[c] = 1; next
            }
            err("tiers.txt:" FNR ": unknown line kind " $1); next
        }
        {
            # A facts line is tab-separated (a field may hold spaces): split it explicitly.
            split($0, F, "\t"); cfg = F[2]; expect = F[4]; axes = F[6]; checks = F[7]; present[cfg] = 1
            if (!(cfg in tier)) { err(cfg ".cfg is in no tier of tiers.txt"); next }
            s = (tier[cfg] == "subset")
            wit = (expect ~ /^(invariant|temporal) W_/)
            ctl = (expect != "ok" && !wit)
            if (ctl != (cfg ~ /^MC_(Buggy|Defect|Limit)_/))
                err(cfg (ctl ? " expects a violation (" expect ") but is not named as a negative control (MC_Buggy_/MC_Defect_/MC_Limit_)" \
                             : " is named as a negative control but expects " expect))
            if (wit != (cfg ~ /Witness/))
                err(cfg (wit ? " is a witness (" expect ") not named *Witness*" : " is named as a witness but expects " expect))
            if (expect == "ok") {
                n = split(checks, P, " ")
                for (i = 1; i <= n; i++) {
                    c = "holds " P[i] "@" axes; all[c] = 1; if (s) sub_[c] = 1
                    held[P[i]] = 1; if (s) heldsub[P[i]] = 1
                }
            } else if (wit) {
                split(expect, E, " "); c = "reach " E[2]; all[c] = 1; if (s) sub_[c] = 1
            } else {
                c = "control " cfg; all[c] = 1; if (s) sub_[c] = 1
                split(expect, E, " "); viol[E[2]] = 1; if (s) violsub[E[2]] = 1
            }
        }
        END {
            for (c in tier) if (!(c in present)) err("tiers.txt lists " c ", which has no .cfg")
            for (c in all) if (!(c in sub_) && !(c in waived))
                err("the claim '\''" c "'\'' is made by no subset config; add one, or state it in tiers.txt as full-only " c " <reason>")
            for (c in waived) if (!(c in all) || (c in sub_))
                err("tiers.txt: full-only " c " is stale (a subset config makes it, or no config does)")
            for (p in held) if (!(p in heldsub))
                err("no subset config holds " p " (some config does; a full-only line cannot waive the last one)")
            for (p in viol) if (!(p in violsub))
                err("no subset config expects " p " violated (some control does; a full-only line cannot waive the last one)")
            exit bad
        }' "$m" "$work/mfacts" > "$work/merr" && rc=0 || rc=$?
    sort "$work/merr"
    # The coverage matrix block must be the one the configs give.
    matrix_of "$model" > "$work/matrix"
    awk -v b="$MATRIX_BEGIN" -v e="$MATRIX_END" '$0 == e { f = 0 } f { print } $0 == b { f = 1; seen = 1 } END { exit !seen }' \
        "$m" > "$work/matrix.have" || { echo "check-tla: FAILED: $model/tiers.txt has no coverage matrix block"; rc=1; }
    if ! cmp -s "$work/matrix" "$work/matrix.have"; then
        if [ "$mode" != record ]; then
            echo "check-tla: FAILED: $model/tiers.txt: the coverage matrix is not the one the configs give; run tools/check_tla.sh --record"
            diff "$work/matrix.have" "$work/matrix" | sed 's/^/    /' | head -20
            rc=1
        fi
    fi
    return $rc
}

# merge_coverage <base>: the coverage record of the selected models merged onto <base> (see the
# header), on stdout; identity errors in $work/cov.err.
merge_coverage() {
    : > "$work/cov.err"
    awk -F '\t' -v OFS='\t' -v errf="$work/cov.err" -v self="$work/sel" -v base="$1" -v all="$allmodels" '
        BEGIN {
            while ((getline s < self) > 0) sel[s] = 1
            # The base is read here, not as a file operand: an empty first operand would make
            # FNR == NR hold for the second one.
            while ((getline s < base) > 0) {
                nf = split(s, F, "\t")
                if (s ~ /^#/ || s == "" || (F[1] == "model" && F[2] == "config")) continue
                k = F[1] SUBSEP F[2]; B[k] = s; bt[k] = F[3]; be[k] = F[4]; bs[k] = F[5]; ba[k] = F[6]
                bc[k] = F[7]; bl[k] = (nf >= 8 ? F[8] : "-"); btr[k] = (nf >= 9 ? F[9] : "-")
            }
        }
        {
            k = $1 SUBSEP $2; C[k] = 1; t = $3; lost = "-"
            if ((k in B) && bt[k] != "dropped") {
                if (be[k] != $4 || bs[k] != $5 || ba[k] != $6 || btr[k] != $8)
                    print "check-tla: FAILED: " $1 "/" $2 " changed its identity (expect, specification, axes or trace steps): recorded \"" \
                        be[k] " | " bs[k] " | " ba[k] " | " btr[k] "\", now \"" $4 " | " $5 " | " $6 " | " $8 "\". Add a config under a new name and drop this one" > errf
                if (t == "full" && (bt[k] == "subset" || bt[k] == "demoted")) t = "demoted"
                split("", cur); split("", ls)
                n = split($7, X, " "); for (i = 1; i <= n; i++) cur[X[i]] = 1
                n = split(bc[k], X, " "); for (i = 1; i <= n; i++) if (X[i] != "-" && !(X[i] in cur)) ls[X[i]] = 1
                n = split(bl[k], X, " "); for (i = 1; i <= n; i++) if (X[i] != "-" && !(X[i] in cur)) ls[X[i]] = 1
                n = 0; for (p in ls) Y[++n] = p
                for (i = 2; i <= n; i++) { s = Y[i]; for (j = i - 1; j >= 1 && Y[j] > s; j--) Y[j + 1] = Y[j]; Y[j + 1] = s }
                lost = ""; for (i = 1; i <= n; i++) lost = lost (i > 1 ? " " : "") Y[i]
                if (lost == "") lost = "-"
            }
            print $1, $2, t, $4, $5, $6, $7, lost, $8
        }
        END {
            for (k in B) {
                if (k in C) continue
                split(k, kk, SUBSEP)
                if ((!all && !(kk[1] in sel)) || bt[k] == "dropped") { print B[k]; continue }
                print kk[1], kk[2], "dropped", be[k], bs[k], ba[k], bc[k], bl[k], btr[k]
            }
        }' "$work/facts" | sort
}

check_coverage() {
    cbad=0
    if [ -n "$KEEL_TLA_COVERAGE_BASE" ] && [ -s "$KEEL_TLA_COVERAGE_BASE" ]; then base=$KEEL_TLA_COVERAGE_BASE
    elif [ -f "$COVERAGE" ]; then base=$COVERAGE
    else base=/dev/null; fi
    merge_coverage "$base" > "$work/cov.want"
    if [ -s "$work/cov.err" ]; then cat "$work/cov.err"; cbad=1; fi
    if [ "$mode" = record ]; then
        { echo "# ${COVERAGE#"$ROOT"/}: the coverage record of every TLA+ config (tools/check_tla.sh)."
          echo "# Generated by tools/check_tla.sh --record; never edit by hand. Each row: model, config, tier"
          echo "# (subset | full | demoted: full tier only, was in the subset | dropped: no longer exists),"
          echo "# expected outcome, specification, axes, checked properties, lost properties, trace steps. Each demoted,"
          echo "# dropped and lost entry is explained in coverage-waivers.txt."
          printf 'model\tconfig\ttier\texpect\tspec\taxes\tchecks\tlost\ttrace\n'
          cat "$work/cov.want"; } > "$COVERAGE"
        echo "check-tla: recorded ${COVERAGE#"$ROOT"/}"
    fi
    # Compared (and tombstones taken) over the selected models only.
    # A run over every model (no --model) compares every row: a model whose directory is gone is
    # dropped, row by row, not skipped.
    selonly() { awk -F '\t' -v self="$work/sel" -v all="$allmodels" 'BEGIN { while ((getline s < self) > 0) S[s] = 1 } all || ($1 in S)'; }
    selonly < "$work/cov.want" > "$work/cov.want.sel"
    { grep -v '^#' "$COVERAGE" 2>/dev/null || true; } | sed 1d | selonly | sort > "$work/cov.have"
    mv "$work/cov.want.sel" "$work/cov.want"
    if ! cmp -s "$work/cov.want" "$work/cov.have"; then
        if [ "$base" = "$COVERAGE" ] || [ "$base" = /dev/null ]; then
            echo "check-tla: FAILED: coverage.tsv is not the record of the current configs; review the change and run tools/check_tla.sh --record"
        else
            echo "check-tla: FAILED: coverage.tsv is not the record of the current configs merged onto the base record $base"
        fi
        diff "$work/cov.have" "$work/cov.want" | sed 's/^/    /' | head -30
        cbad=1
    fi
    # Every tombstone has its waiver line, every waiver line its tombstone.
    awk -F '\t' '{
            if ($3 == "demoted") print "demoted " $1 "/" $2
            if ($3 == "dropped") print "dropped " $1 "/" $2
            n = split($8, X, " "); for (i = 1; i <= n; i++) if (X[i] != "-") print "lost " $1 "/" $2 ":" X[i]
        }' "$work/cov.want" | sort -u > "$work/tomb"
    if [ -f "$WAIVERS" ]; then
        awk -v sel="$work/sel" -v all="$allmodels" '
            BEGIN { while ((getline s < sel) > 0) S[s] = 1 }
            /^[ \t]*(#|$)/ { next }
            { m = $2; sub(/\/.*/, "", m) }
            !all && !(m in S) { next }
            NF < 3 || ($1 != "demoted" && $1 != "dropped" && $1 != "lost") {
                print "BAD " NR; next }
            { print $1 " " $2 }' "$WAIVERS" | sort > "$work/waived"
    else
        : > "$work/waived"
    fi
    for l in $(sed -n 's/^BAD //p' "$work/waived"); do
        echo "check-tla: FAILED: coverage-waivers.txt:$l: want demoted|dropped <model>/<Config> <reason> or lost <model>/<Config>:<Prop> <reason>"
        cbad=1
    done
    sed '/^BAD /d' "$work/waived" > "$work/waived.ok"
    comm -23 "$work/tomb" "$work/waived.ok" | while read -r k t; do
        echo "check-tla: FAILED: $k $t needs a line in coverage-waivers.txt: $k $t <reason>"
    done | tee "$work/unwaived"
    [ ! -s "$work/unwaived" ] || cbad=1
    comm -13 "$work/tomb" "$work/waived.ok" | while read -r k t; do
        echo "check-tla: FAILED: coverage-waivers.txt: $k $t is stale (the record has no such entry)"
    done | tee "$work/stalew"
    [ ! -s "$work/stalew" ] || cbad=1
    return $cbad
}

if [ "$mode" = record ]; then
    # Rewrite each tiered model's matrix block before validating.
    for model in $(cat "$work/sel"); do
        m="$MODELS/$model/tiers.txt"
        [ -f "$m" ] || continue
        matrix_of "$model" > "$work/matrix"
        awk -v b="$MATRIX_BEGIN" -v e="$MATRIX_END" -v mf="$work/matrix" '
            $0 == b { print; while ((getline l < mf) > 0) print l; skip = 1; next }
            $0 == e { skip = 0 }
            !skip { print }' "$m" > "$work/tiers.new" && cat "$work/tiers.new" > "$m"
    done
fi
for model in $(cat "$work/sel"); do
    [ -f "$MODELS/$model/tiers.txt" ] || continue
    validate_manifest "$MODELS/$model/" || bad=1
done
check_coverage || bad=1
if [ -n "$saved_lc_all" ]; then LC_ALL=$saved_lc_all; else unset LC_ALL; fi
if [ "$tier" = subset ]; then tdesc="subset tier (a bounded subset of the full qualification for fast feedback, not a qualification)"
else tdesc="full qualification tier"; fi
[ "$bad" -eq 0 ] || { echo "check-tla: FAILED (manifest or coverage record)"; exit 1; }
[ "$mode" != record ] || { echo "check-tla: coverage record and matrices consistent"; exit 0; }
if [ "$mode" = manifest ]; then
    echo "check-tla: manifests, coverage record and matrices OK: $(awk -F '\t' '$3 == "subset"' "$work/facts" | wc -l | tr -d ' ') configs in the subset, $(wc -l < "$work/facts" | tr -d ' ') in the full tier"
    exit 0
fi
[ $n -gt 0 ] || { echo "check-tla: FAILED: no model configs found"; exit 1; }
# The full tier is the qualification: it runs every config the coverage record lists as present (any tier
# but dropped), whatever a manifest says.
if [ "$tier" = full ]; then
    nrec=$(awk -F '\t' '$3 != "dropped"' "$work/cov.want" | wc -l | tr -d ' ')
    [ "$n" -eq "$nrec" ] || { echo "check-tla: FAILED: the full tier selected $n configs, the coverage record lists $nrec"; exit 1; }
fi
if [ "$mode" = list ]; then
    i=1
    while [ $i -le $n ]; do
        { read -r model; read -r name; } < "$work/run/$i/.task"
        echo "$model/$name"
        i=$((i + 1))
    done
    echo "check-tla: $n configs in the $tdesc"
    exit 0
fi

# A shard is a partial execution of an already validated tier, never a full-tier
# completion marker. The outer shard aggregate must account for the whole tier.
marker_tier=$tier
if [ -n "$config_list" ]; then
    [ "$mode" = run ] && [ -f "$config_list" ] && [ -s "$config_list" ] || {
        echo "check-tla: FAILED: --config-list needs a nonempty file in run mode"; exit 1;
    }
    awk 'NF != 1 || $0 !~ /^[A-Za-z0-9_-]+\/[A-Za-z0-9_-]+$/ || seen[$0]++ { bad = 1 }
         END { exit bad }' "$config_list" || {
        echo "check-tla: FAILED: malformed or duplicate config-list ID"; exit 1;
    }
    : > "$work/canonical"
    i=1
    while [ "$i" -le "$n" ]; do
        { read -r model; read -r name; } < "$work/run/$i/.task"
        printf '%s\t%s/%s\n' "$i" "$model" "$name" >> "$work/canonical"
        i=$((i + 1))
    done
    mkdir "$work/selected"
    selected=0
    while IFS= read -r id || [ -n "$id" ]; do
        index=$(awk -F '\t' -v id="$id" '$2 == id { print $1 }' "$work/canonical")
        [ -n "$index" ] || { echo "check-tla: FAILED: config-list ID $id is not in the $tier tier"; exit 1; }
        selected=$((selected + 1))
        mv "$work/run/$index" "$work/selected/$selected"
    done < "$config_list"
    rm -rf "$work/run"
    mv "$work/selected" "$work/run"
    n=$selected
    marker_tier="$tier-partial"
    tdesc="partial execution of $tier ($n selected configs; not a tier qualification)"
fi
if [ -n "$KEEL_TLA_EVIDENCE" ]; then
    # Exclusive directory creation prevents a stale verdict from another attempt.
    mkdir "$KEEL_TLA_EVIDENCE" || { echo "check-tla: FAILED: evidence directory already exists or cannot be created"; exit 1; }
    KEEL_TLA_EVIDENCE=$(cd "$KEEL_TLA_EVIDENCE" && pwd)
fi

sha256_of() {
    if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1" | awk '{print $1}'
    else shasum -a 256 "$1" | awk '{print $1}'; fi
}

jar=${KEEL_TLA_JAR:-}
if [ -z "$jar" ]; then
    cache=${KEEL_TLA_CACHE:-$HOME/.cache/keel-tla}
    jar="$cache/tla2tools-$TLA_VERSION.jar"
    if [ ! -f "$jar" ]; then
        mkdir -p "$cache"
        echo "check-tla: fetching tla2tools.jar v$TLA_VERSION into $cache"
        if command -v curl >/dev/null 2>&1; then curl -fsSL -o "$jar.part" "$TLA_URL"
        else wget -q -O "$jar.part" "$TLA_URL"; fi
        got=$(sha256_of "$jar.part")          # verified before it enters the cache
        if [ "$got" != "$TLA_SHA256" ]; then
            rm -f "$jar.part"
            echo "check-tla: FAILED: the download has SHA-256 $got, want $TLA_SHA256 (tla2tools v$TLA_VERSION)"
            exit 1
        fi
        mv "$jar.part" "$jar"
    fi
fi
got=$(sha256_of "$jar")
if [ "$got" != "$TLA_SHA256" ]; then
    echo "check-tla: FAILED: $jar has SHA-256 $got, want $TLA_SHA256 (tla2tools v$TLA_VERSION)"
    exit 1
fi
if ! "$JAVA" -version >/dev/null 2>&1; then
    echo "check-tla: FAILED: no working JDK ($JAVA -version failed); set JAVA"
    exit 1
fi
jver=$("$JAVA" -version 2>&1 | head -1)
# The per-config bound needs timeout(1) (GNU coreutils; `gtimeout` from Homebrew coreutils on macOS).
# Without one the run fails rather than go unbounded, unless TLC_TIMEOUT=0 asks for no bound.
case $TLC_TIMEOUT in ''|*[!0-9]*) echo "check-tla: FAILED: TLC_TIMEOUT=$TLC_TIMEOUT is not a count of seconds"; exit 1 ;; esac
if [ "$TLC_TIMEOUT" = 0 ]; then TO=""
elif command -v timeout >/dev/null 2>&1; then TO=timeout
elif command -v gtimeout >/dev/null 2>&1; then TO=gtimeout
else
    echo "check-tla: FAILED: no timeout(1) or gtimeout to bound each TLC run; install coreutils, or set"
    echo "  TLC_TIMEOUT=0 to run without a bound"
    exit 1
fi

is_count() { case $1 in ''|*[!0-9]*) return 1 ;; *) [ "$1" -gt 0 ] ;; esac; }

# The CPUs this process may use: its affinity mask (nproc), else the online count; then a cgroup v2
# quota (a container's --cpus) when that is lower.
cpu_count() {
    c=$(nproc 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null \
        || /usr/sbin/sysctl -n hw.ncpu 2>/dev/null || echo 1)
    is_count "$c" || c=1
    if [ -r /sys/fs/cgroup/cpu.max ]; then
        q=""; p=""
        read -r q p < /sys/fs/cgroup/cpu.max || true
        if is_count "$q" && is_count "$p"; then
            [ $(( (q + p - 1) / p )) -ge "$c" ] || c=$(( (q + p - 1) / p ))
        fi
    fi
    echo "$c"
}

# The memory in MB the runs may use (0 when unknown): on Linux the available memory (MemAvailable,
# else MemTotal), elsewhere the physical memory; then a cgroup v2 limit when that is lower. Sizing from
# the total on a host where other work holds most of the RAM let N heaps outgrow it: the kernel's OOM
# killer ended a TLC run (exit 137).
mem_mb() {
    m=0
    if [ -r /proc/meminfo ]; then
        m=$(awk '/^MemTotal:/ { t = int($2 / 1024) } /^MemAvailable:/ { a = int($2 / 1024) }
                 END { print (a > 0 && a < t) ? a : t }' /proc/meminfo)
    elif b=$(sysctl -n hw.memsize 2>/dev/null || /usr/sbin/sysctl -n hw.memsize 2>/dev/null) \
         && is_count "$b"; then m=$((b / 1048576)); fi
    is_count "$m" || m=0
    if [ -r /sys/fs/cgroup/memory.max ]; then
        l=$(cat /sys/fs/cgroup/memory.max 2>/dev/null || echo max)
        if is_count "$l" && { [ "$m" -eq 0 ] || [ $((l / 1048576)) -lt "$m" ]; }; then m=$((l / 1048576)); fi
    fi
    echo "$m"
}

# Concurrency and heap (see the header).
ncpu=$(cpu_count)
ram=$(mem_mb)
if [ -n "$TLC_JOBS" ]; then
    is_count "$TLC_JOBS" || { echo "check-tla: FAILED: TLC_JOBS (--jobs) $TLC_JOBS is not a positive count"; exit 1; }
    jobs=$TLC_JOBS
else
    jobs=$ncpu
    if [ "$ram" -gt 0 ] && [ "$jobs" -gt $((ram * 3 / 4 / 1280)) ]; then jobs=$((ram * 3 / 4 / 1280)); fi
    [ "$jobs" -ge 1 ] || jobs=1
fi
[ "$jobs" -le "$n" ] || jobs=$n
if [ -n "$TLC_HEAP_MB" ]; then
    is_count "$TLC_HEAP_MB" || { echo "check-tla: FAILED: TLC_HEAP_MB=$TLC_HEAP_MB is not a positive count"; exit 1; }
    heap=$TLC_HEAP_MB
elif [ "$ram" -gt 0 ]; then
    heap=$((ram * 3 / 4 / jobs - 256))
    [ "$heap" -le $((ram / 4)) ] || heap=$((ram / 4))
    [ "$heap" -ge 256 ] || heap=256
else
    heap=""                                   # the RAM is unknown: the JVM's default
fi
if [ -n "$heap" ]; then heapdesc="${heap} MB heap"; else heapdesc="the JVM's default heap"; fi
echo "check-tla: $tdesc: $n configs, $jobs at a time, each TLC -workers 1 -fp 0 -seed 0 -lncheck final with $heapdesc ($ncpu CPUs, $ram MB usable RAM)"
echo "check-tla: tla2tools v$TLA_VERSION (sha256 verified), $jver"

if [ -n "$KEEL_TLA_LOGS" ]; then logs=$KEEL_TLA_LOGS; mkdir -p "$logs"
else logs=$(mktemp -d "${TMPDIR:-/tmp}/keel-tla-failed.XXXXXX"); madelogs=$logs; fi
logs=$(cd "$logs" && pwd)

# Seconds since the epoch, to the centisecond where perl is there (Time::HiRes is core), else whole.
now() { perl -MTime::HiRes=time -e 'printf "%.2f", time' 2>/dev/null || date +%s; }

sched() { [ -z "$KEEL_TLA_SCHEDLOG" ] || printf '%s\n' "$*" >> "$KEEL_TLA_SCHEDLOG"; }

# Run config $1 and leave its verdict in $work/res/$1: a first line "ok" or "FAIL", then the lines to
# print. It is written under a temporary name and renamed, so the printer never reads half of one.
run_one() {
    i=$1
    run="$work/run/$i"
    { read -r model; read -r name; read -r spec; } < "$run/.task"
    cfg="$run/$name.cfg"
    expect=$(sed -n 's/^\\\* expect: *//p' "$cfg" | head -1)
    trace=$(sed -n 's/^\\\* trace: *//p' "$cfg" | head -1)
    # The bound: TLC_TIMEOUT, or the cfg's own allowance when larger (validated with the configs).
    allow=$(sed -n 's/^\\\* timeout: *//p' "$cfg" | head -1)
    bound=$TLC_TIMEOUT
    [ -z "$allow" ] || [ "$allow" -le "$bound" ] || bound=$allow
    # Every attempt runs in a fresh directory of its own (mktemp -d): its copy of the spec and the
    # cfg, its log, its java.io.tmpdir and its TLC metadir. Nothing an attempt writes can meet another
    # attempt's files, whatever runs it, and TLC's time-named states directory is always new.
    att=$(mktemp -d "$run/attempt.XXXXXX") || att=""
    if [ -z "$att" ] || ! cp "$run/"*.tla "$cfg" "$att/" || ! mkdir "$att/tmp"; then
        {
            echo FAIL
            echo "check-tla: FAIL $model/$name: could not prepare a run directory under $run"
        } > "$work/res/$i.tmp"
        mv "$work/res/$i.tmp" "$work/res/$i"
        return
    fi
    log="$att/tlc.log"
    sched "start $model/$name"
    t0=$(now)
    # In the background so that the worker's TERM trap can stop it (a trap waits for a foreground
    # command to end); `exec` makes $tlc the timeout (or java) process itself. The private
    # java.io.tmpdir matters: TLC extracts its standard modules (Naturals.tla, ...) there, and two
    # runs sharing one (the default, /tmp) overwrite each other's copy while the other parses it.
    # shellcheck disable=SC2086
    (cd "$att" && exec $TO ${TO:+$bound} "$JAVA" -XX:+UseParallelGC ${heap:+-Xmx${heap}m} -Djava.io.tmpdir="$att/tmp" \
        -cp "$jar" tlc2.TLC -workers 1 -fp 0 -seed 0 -lncheck final -metadir "$att/states" -config "$name.cfg" "$spec.tla") \
        > "$log" 2>&1 &
    tlc=$!
    wait "$tlc"
    rc=$?
    tlc=""
    secs=$(awk -v a="$t0" -v b="$(now)" 'BEGIN { printf "%.1f", b - a }')
    sched "end $model/$name"
    states=$(grep -Eo '[0-9,]+ distinct states found' "$log" | tail -1 | sed 's/ distinct.*//')
    why=""
    case "$expect" in
    ok)
        [ $rc -eq 0 ] || why="exit $rc, want 0"
        [ -n "$why" ] || grep -q 'Model checking completed. No error has been found.' "$log" \
            || why="no completion line"
        [ -n "$why" ] || ! grep -q '^Error' "$log" || why="an error was reported" ;;
    "invariant "*)
        prop=${expect#invariant }
        [ $rc -eq 12 ] || why="exit $rc, want 12 (a safety violation)"
        [ -n "$why" ] || grep -q "^Error: Invariant $prop is violated" "$log" \
            || why="not a violation of $prop"
        [ -n "$why" ] || [ "$(grep -c '^Error: Invariant .* is violated' "$log")" -eq 1 ] \
            || why="more than one invariant reported" ;;
    "temporal "*)
        prop=${expect#temporal }
        [ $rc -eq 13 ] || why="exit $rc, want 13 (a liveness violation)"
        [ -n "$why" ] || grep -q '^Error: Temporal properties were violated' "$log" \
            || why="no temporal violation reported"
        [ -n "$why" ] || { grep -Eq "^PROPERT(Y|IES) +$prop *$" "$cfg" && \
                           ! grep -Eq '^INVARIANTS?\b' "$cfg"; } \
            || why="the cfg must check exactly PROPERTY $prop and no invariant" ;;
    "action "*)
        prop=${expect#action }
        [ $rc -eq 13 ] || why="exit $rc, want 13 (an action property violated)"
        [ -n "$why" ] || grep -q '^Error: Action property .* is violated' "$log" \
            || why="no action property violation reported"
        [ -n "$why" ] || { grep -Eq "^PROPERT(Y|IES) +$prop *$" "$cfg" && \
                           ! grep -Eq '^INVARIANTS?\b' "$cfg"; } \
            || why="the cfg must check exactly PROPERTY $prop and no invariant" ;;
    *)
        why="no '\\* expect:' line" ;;
    esac
    [ $rc -ne 124 ] || [ -z "$TO" ] || why="$why; its ${bound}s bound ran out (TLC_TIMEOUT, or the cfg's '\\* timeout:')"
    # -lncheck final: a temporal check on a part of the state space would make the verdict and the
    # counterexample depend on the run's speed.
    [ -n "$why" ] || ! partial_temporal_check "$log" \
        || why="TLC checked temporal properties on a partial state space (want -lncheck final)"
    if [ -z "$why" ] && [ "$expect" != ok ]; then
        [ -n "$trace" ] || why="no '\\* trace:' line for an expected violation"
        for tok in $trace; do
            alt=$(printf '%s' "$tok" | tr -d '()')
            grep -Eq "^(State|Back to state) [0-9]+: <($alt)[ (]" "$log" \
                || { why="trace lacks a $tok step"; break; }
        done
    fi
    rm -rf "$att/states" "$att/tmp"              # TLC's scratch, not evidence
    if [ -n "$why" ]; then
        kept="$logs/$model-$name"
        rm -rf "$kept"
        cp -R "$att" "$kept" || kept="(not kept: the copy failed)"
        {
            echo FAIL
            echo "check-tla: FAIL $model/$name: $why (expect: $expect); TLC log (full: $kept/tlc.log):"
            sed 's/^/    /' "$log" | tail -40
        } > "$work/res/$i.tmp"
    else
        {
            echo ok
            echo "check-tla: ok   $model/$name: $expect${states:+, $states distinct states}, ${secs}s"
        } > "$work/res/$i.tmp"
    fi
    mv "$work/res/$i.tmp" "$work/res/$i"
    if [ -n "$KEEL_TLA_EVIDENCE" ]; then
        verdict=ok
        [ -z "$why" ] || verdict=FAIL
        # Each worker owns one numbered record. Publish the log before the record;
        # interruption leaves no complete record, which the aggregate rejects.
        if cp "$log" "$KEEL_TLA_EVIDENCE/$i.log.tmp"; then
            mv "$KEEL_TLA_EVIDENCE/$i.log.tmp" "$KEEL_TLA_EVIDENCE/$i.log"
            printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
                "$model/$name" "$verdict" "$rc" "$secs" "$expect" "$trace" "$states" > "$KEEL_TLA_EVIDENCE/$i.tsv.tmp"
            mv "$KEEL_TLA_EVIDENCE/$i.tsv.tmp" "$KEEL_TLA_EVIDENCE/$i.tsv"
        fi
    fi
}

# A worker claims the next unclaimed config until none is left. It runs without errexit: a step that
# fails yields a FAIL verdict or no verdict, and no verdict is a failure too.
#
# The claim is the shell's own exclusive create: with noclobber (set -C) a `>` of a file that does not
# exist opens it O_CREAT|O_EXCL, so exactly one worker creates claim/<k> and every other one fails.
# Not mkdir(1): its exit status is no lock everywhere. Rust coreutils' mkdir (uutils 0.10.0, /usr/bin/mkdir
# on Ubuntu 26.04 and so on the hosted runner) checks for the directory first and exits 0 when its
# mkdir(2) then fails with EEXIST, so workers starting together all "claimed" the first config: the
# same config ran up to four times at once in one directory, and TLC refused the second states
# directory of the same second.
worker() {
    set +e
    tlc=""
    trap '[ -z "$tlc" ] || kill "$tlc" 2>/dev/null; exit 1' TERM
    k=1
    while [ $k -le $n ]; do
        if ( set -C; : > "$work/claim/$k" ) 2>/dev/null; then run_one $k; fi
        k=$((k + 1))
    done
}

start=$(now)
w=1
while [ $w -le "$jobs" ]; do
    # The marker in $work/done appears however the worker's loop ends, so the printer below never
    # waits for a verdict a dead worker will not write.
    { worker; : > "$work/done/$w"; } &
    pids="$pids $!"
    w=$((w + 1))
done

# Print each verdict in config order, once it and every verdict before it are in.
nbad=0
nnov=0
i=1
while [ $i -le $n ]; do
    if [ -f "$work/res/$i" ]; then
        [ "$(head -1 "$work/res/$i")" = ok ] || { bad=1; nbad=$((nbad + 1)); }
        sed 1d "$work/res/$i"
        i=$((i + 1))
        continue
    fi
    set -- "$work/done"/*
    if [ -e "$1" ]; then ndone=$#; else ndone=0; fi
    if [ "$ndone" -ge "$jobs" ] && [ ! -f "$work/res/$i" ]; then
        { read -r model; read -r name; } < "$work/run/$i/.task"
        echo "check-tla: FAIL $model/$name: its run left no verdict (the worker running it failed)"
        bad=1; nbad=$((nbad + 1)); nnov=$((nnov + 1))
        i=$((i + 1))
        continue
    fi
    sleep 1
done
wait
pids=""
elapsed=$(awk -v a="$start" -v b="$(now)" 'BEGIN { printf "%.1f", b - a }')
if [ -z "$KEEL_TLA_LOGS" ] && [ $bad -ne 0 ]; then
    echo "check-tla: the failing configs' directories are kept in $logs"
fi
# The completion marker, last, and only when every config produced a verdict: a run with a config
# that left none is incomplete, and fails above whatever the marker would say.
if [ -n "$KEEL_TLA_DONE" ] && [ "$nnov" -eq 0 ]; then
    if [ $bad -ne 0 ]; then result=FAILED; else result=OK; fi
    printf 'tier %s\nconfigs %s\nverdicts %s\nfailed %s\nresult %s\nelapsed %s\n' \
        "$marker_tier" "$n" "$n" "$nbad" "$result" "$elapsed" > "$KEEL_TLA_DONE.tmp"
    mv "$KEEL_TLA_DONE.tmp" "$KEEL_TLA_DONE"
fi
if [ $bad -ne 0 ]; then echo "check-tla: FAILED ($nbad of $n configs in the $tdesc; ${elapsed}s with $jobs jobs)"; exit 1; fi
echo "check-tla: OK ($n configs, $tdesc, ${elapsed}s with $jobs jobs, tla2tools v$TLA_VERSION sha256 verified)"
