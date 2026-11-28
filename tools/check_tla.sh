#!/bin/sh
# tools/check_tla.sh - run every TLA+ model under verification/tla/ with TLC and check each config
# against the outcome it declares (verification/tla/README.md).
#
# Each model is a directory verification/tla/<model>/ holding one <Spec>.tla and its *.cfg files.
# Each cfg declares its expected outcome in leading comment lines:
#   \* expect: ok                    - TLC completes with no error (exit 0)
#   \* expect: invariant <Name>      - TLC reports exactly "Invariant <Name> is violated" (exit 12)
#   \* expect: temporal <Name>       - TLC reports a temporal violation (exit 13); the cfg must check
#                                      exactly that one PROPERTY and no invariant
#   \* trace: <tok> <tok> ...        - every token (an action name, or (A|B) alternatives) appears as a
#                                      step of the counterexample
# Anything else fails: a parse error, a tool failure, a timeout, a violation of another property, a
# missing trace step, a config without an expect line.
#
# TLC is the pinned tla2tools.jar below, taken from $KEEL_TLA_JAR, or a cache ($KEEL_TLA_CACHE,
# default ~/.cache/keel-tla), downloaded there when missing; its SHA-256 is verified either way.
# Needs a JDK 11+ (`java`, or $JAVA). TLC_TIMEOUT (seconds, default 600) bounds each config through
# timeout(1) or gtimeout, and the run fails if neither exists (TLC_TIMEOUT=0: no bound, explicitly).
set -eu

TLA_VERSION=1.7.4
TLA_SHA256=936a262061c914694dfd669a543be24573c45d5aa0ff20a8b96b23d01e050e88
TLA_URL="https://github.com/tlaplus/tlaplus/releases/download/v$TLA_VERSION/tla2tools.jar"
JAVA=${JAVA:-java}
TLC_TIMEOUT=${TLC_TIMEOUT:-600}
ROOT=$(cd "$(dirname "$0")/.." && pwd)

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
# The per-config bound needs timeout(1) (GNU coreutils; `gtimeout` from Homebrew coreutils on macOS).
# Without one the run fails rather than go unbounded, unless TLC_TIMEOUT=0 asks for no bound.
if [ "$TLC_TIMEOUT" = 0 ]; then TO=""
elif command -v timeout >/dev/null 2>&1; then TO="timeout $TLC_TIMEOUT"
elif command -v gtimeout >/dev/null 2>&1; then TO="gtimeout $TLC_TIMEOUT"
else
    echo "check-tla: FAILED: no timeout(1) or gtimeout to bound each TLC run; install coreutils, or set"
    echo "  TLC_TIMEOUT=0 to run without a bound"
    exit 1
fi

work=$(mktemp -d "${TMPDIR:-/tmp}/keel-tla.XXXXXX")
trap 'rm -rf "$work"' EXIT INT TERM
bad=0
n=0
for dir in "$ROOT"/verification/tla/*/; do
    set -- "$dir"*.tla
    [ -f "$1" ] || continue
    if [ $# -ne 1 ]; then echo "check-tla: FAILED: $dir holds more than one spec"; bad=1; continue; fi
    spec=$(basename "$1" .tla)
    model=$(basename "$dir")
    for cfg in "$dir"*.cfg; do
        [ -f "$cfg" ] || continue
        n=$((n + 1))
        name=$(basename "$cfg" .cfg)
        expect=$(sed -n 's/^\\\* expect: *//p' "$cfg" | head -1)
        trace=$(sed -n 's/^\\\* trace: *//p' "$cfg" | head -1)
        run="$work/$model-$name"
        mkdir -p "$run"
        cp "$1" "$cfg" "$run/"
        log="$run/tlc.log"
        set +e
        (cd "$run" && $TO "$JAVA" -XX:+UseParallelGC -cp "$jar" tlc2.TLC -workers 1 \
            -metadir "$run/states" -config "$name.cfg" "$spec.tla") > "$log" 2>&1
        rc=$?
        set -e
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
        *)
            why="no '\\* expect:' line" ;;
        esac
        if [ -z "$why" ] && [ "$expect" != ok ]; then
            [ -n "$trace" ] || why="no '\\* trace:' line for an expected violation"
            for tok in $trace; do
                alt=$(printf '%s' "$tok" | tr -d '()')
                grep -Eq "^State [0-9]+: <($alt)[ (]" "$log" || { why="trace lacks a $tok step"; break; }
            done
        fi
        if [ -n "$why" ]; then
            echo "check-tla: FAIL $model/$name: $why (expect: $expect); TLC log:"
            sed 's/^/    /' "$log" | tail -40
            bad=1
        else
            echo "check-tla: ok   $model/$name: $expect${states:+, $states distinct states}"
        fi
    done
done
[ $n -gt 0 ] || { echo "check-tla: FAILED: no model configs found"; exit 1; }
if [ $bad -ne 0 ]; then echo "check-tla: FAILED"; exit 1; fi
echo "check-tla: OK ($n configs, tla2tools v$TLA_VERSION sha256 verified)"
