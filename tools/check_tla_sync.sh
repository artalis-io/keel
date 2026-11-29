#!/bin/sh
# tools/check_tla_sync.sh - keep the TLA+ models under verification/tla/ in step with the code they
# model (verification/tla/README.md). Dependency-free (POSIX sh, grep, sed, awk, cksum): no TLC, no
# git history, no network.
#
# Each spec carries a Models: block of `\*   <path>: <symbol> ...` lines, ended by `\* End of models.`
# Each model directory carries model-sync.txt, the reviewed base:
#   spec <Spec>.tla <cksum>
#   file <path> <cksum> <note>          note: initial | spec updated: <reason> | model unchanged: <reason>
#
#   S1  every symbol a Models: line cites still occurs (as a whole word) in its file;
#   S2  the spec and every modeled file match their recorded checksum, and model-sync.txt lists
#       exactly the files the Models: block names. A modeled file that changed fails until the base
#       is re-recorded, and recording accepts a changed file only when it is named with its own
#       reason: "spec updated: <reason>" if the spec changed too, else "model unchanged: <reason>".
#       A spec edit alone never vouches for the files that changed with it. The record keeps each
#       reason, so the review is visible in the diff. Whole files are checksummed: any edit to a
#       modeled file asks for a re-record (expected churn; see verification/tla/README.md).
#
# Usage:
#   tools/check_tla_sync.sh                       check (after its selftest)
#   tools/check_tla_sync.sh --selftest            the selftest only
#   tools/check_tla_sync.sh --record <model-dir> ['<path>=<reason>' ...]
#                                                 re-record the base of verification/tla/<model-dir>
# TLA_SYNC_ROOT overrides the repository root (the selftest uses it).
set -eu

SELF="$0"
ROOT=${TLA_SYNC_ROOT:-$(cd "$(dirname "$0")/.." && pwd)}

sum_of() { cksum < "$1" | awk '{print $1 "-" $2}'; }

# The Models: block of a spec, one "<path> <symbol> ..." line per modeled file.
models_of() {
    sed -n '/^\\\* Models:/,/^\\\* End of models\./p' "$1" |
        sed -n 's/^\\\*   \([^ :]*\): \(.*\)$/\1 \2/p'
}

check_root() {
    tmp=$(mktemp "${TMPDIR:-/tmp}/tla_sync.XXXXXX")
    bad=0
    found=0
    for dir in "$ROOT"/verification/tla/*/; do
        set -- "$dir"*.tla
        [ -f "$1" ] || continue
        found=1
        spec=$1
        rel_dir=${dir#"$ROOT"/}
        rec="$dir/model-sync.txt"
        mods=$(models_of "$spec")
        if [ -z "$mods" ]; then
            echo "TLA-SYNC VIOLATION: $spec has no Models: block"; bad=1; continue
        fi
        # S1: the cited symbols.
        echo "$mods" | while read -r path syms; do
            if [ ! -f "$ROOT/$path" ]; then echo "TLA-SYNC VIOLATION (S1): $spec cites $path, which does not exist"; continue; fi
            for sym in $syms; do
                grep -qw -- "$sym" "$ROOT/$path" ||
                    echo "TLA-SYNC VIOLATION (S1): $spec cites $sym in $path, which no longer has it"
            done
        done > "$tmp"
        if [ -s "$tmp" ]; then cat "$tmp"; bad=1; fi
        # S2: the reviewed base.
        if [ ! -f "$rec" ]; then
            echo "TLA-SYNC VIOLATION (S2): ${rel_dir}model-sync.txt is missing; run: $SELF --record $(basename "$dir")"
            bad=1; continue
        fi
        want=$(awk '$1 == "spec" {print $3}' "$rec")
        if [ "$want" != "$(sum_of "$spec")" ]; then
            echo "TLA-SYNC VIOLATION (S2): $(basename "$spec") changed since its recorded base; re-record: $SELF --record $(basename "$dir")"
            bad=1
        fi
        for path in $(echo "$mods" | awk '{print $1}'); do
            line=$(awk -v p="$path" '$1 == "file" && $2 == p' "$rec")
            if [ -z "$line" ]; then
                echo "TLA-SYNC VIOLATION (S2): $path is modeled but not in ${rel_dir}model-sync.txt; re-record"
                bad=1; continue
            fi
            note=$(echo "$line" | cut -d' ' -f4-)
            case "$note" in
            initial|"spec updated: "?*|"model unchanged: "?*) ;;
            *) echo "TLA-SYNC VIOLATION (S2): $path has no valid note in ${rel_dir}model-sync.txt"; bad=1 ;;
            esac
            [ -f "$ROOT/$path" ] || continue
            if [ "$(echo "$line" | awk '{print $3}')" != "$(sum_of "$ROOT/$path")" ]; then
                echo "TLA-SYNC VIOLATION (S2): $path changed since the model was last reviewed against it."
                echo "    Update $(basename "$spec") if the change affects the modeled behaviour, or record why it"
                echo "    does not, then re-record: $SELF --record $(basename "$dir") '$path=<reason>'"
                bad=1
            fi
        done
        for path in $(awk '$1 == "file" {print $2}' "$rec"); do
            echo "$mods" | awk '{print $1}' | grep -qxF "$path" ||
                { echo "TLA-SYNC VIOLATION (S2): ${rel_dir}model-sync.txt lists $path, which the Models: block does not"; bad=1; }
        done
    done
    rm -f "$tmp"
    [ $found -eq 1 ] || { echo "TLA-SYNC VIOLATION: no spec under verification/tla/"; bad=1; }
    return $bad
}

record() {
    dir="$ROOT/verification/tla/$1"; shift
    set -- "$dir"/*.tla "$@"
    spec=$1; shift
    [ -f "$spec" ] || { echo "check-tla-sync: no spec in $dir"; exit 1; }
    rec="$dir/model-sync.txt"
    old_spec=""
    [ -f "$rec" ] && old_spec=$(awk '$1 == "spec" {print $3}' "$rec")
    new_spec=$(sum_of "$spec")
    out="spec $(basename "$spec") $new_spec"
    refuse=""
    for path in $(models_of "$spec" | awk '{print $1}'); do
        [ -f "$ROOT/$path" ] || { echo "check-tla-sync: $path does not exist"; exit 1; }
        sum=$(sum_of "$ROOT/$path")
        old=""
        [ -f "$rec" ] && old=$(awk -v p="$path" '$1 == "file" && $2 == p' "$rec")
        reason=""
        for arg in "$@"; do
            case "$arg" in "$path="?*) reason=${arg#"$path="} ;; esac
        done
        if [ -z "$old" ] && [ -z "$old_spec" ]; then note="initial"
        elif [ -n "$old" ] && [ "$(echo "$old" | awk '{print $3}')" = "$sum" ]; then
            note=$(echo "$old" | cut -d' ' -f4-)       # unchanged: keep its note
        elif [ -z "$reason" ]; then refuse="$refuse $path"; continue
        elif [ "$old_spec" != "$new_spec" ]; then note="spec updated: $reason"
        else note="model unchanged: $reason"
        fi
        out="$out
file $path $sum $note"
    done
    if [ -n "$refuse" ]; then
        echo "check-tla-sync: not recorded: these modeled files changed and were not named with a reason:"
        for p in $refuse; do echo "    $p    (pass '$p=<how the spec covers it, or why the model still holds>')"; done
        exit 1
    fi
    printf '%s\n' "$out" > "$rec"
    echo "check-tla-sync: recorded ${rec#"$ROOT"/}"
}

selftest() {
    t=$(mktemp -d "${TMPDIR:-/tmp}/tla_sync_selftest.XXXXXX")
    fail=0
    expect() { # $1 description, $2 want (0 pass / 1 fail), then the command
        d=$1; w=$2; shift 2
        if "$@" > "$t/out" 2>&1; then g=0; else g=1; fi
        [ "$g" = "$w" ] || { echo "check-tla-sync: SELF-TEST FAILED: $d (got $g, want $w)"; sed 's/^/    /' "$t/out"; fail=1; }
    }
    mkdir -p "$t/src" "$t/verification/tla/m"
    printf 'int kl_foo(void);\nint kl_bar;\n' > "$t/src/a.c"
    printf '%s\n' '---- MODULE M ----' '\* Models:' '\*   src/a.c: kl_foo kl_bar' '\* End of models.' '====' \
        > "$t/verification/tla/m/M.tla"
    run() { TLA_SYNC_ROOT="$t" sh "$SELF" "$@"; }
    expect "no base recorded"                1 run --check-only
    expect "initial record"                  0 run --record m
    expect "clean after recording"           0 run --check-only
    printf 'int kl_foo(void);\nint kl_bar;\nint other;\n' > "$t/src/a.c"
    expect "a modeled file changed"          1 run --check-only
    expect "recording it with no reason"     1 run --record m
    expect "recording it with a reason"      0 run --record m 'src/a.c=a new unrelated declaration'
    expect "clean after the reason"          0 run --check-only
    grep -q 'model unchanged: a new unrelated declaration' "$t/verification/tla/m/model-sync.txt" ||
        { echo "check-tla-sync: SELF-TEST FAILED: the reason was not kept"; fail=1; }
    printf 'int kl_foo(void);\nint other;\n' > "$t/src/a.c"
    expect "a cited symbol removed"          1 run --check-only
    printf '%s\n' '---- MODULE M ----' '\* Models:' '\*   src/a.c: kl_foo' '\* End of models.' '\* edited' '====' \
        > "$t/verification/tla/m/M.tla"
    expect "a changed spec, not recorded"    1 run --check-only
    expect "a spec edit does not vouch for a changed file" 1 run --record m
    expect "recording with the spec changed, named" 0 run --record m 'src/a.c=kl_bar is gone from the model'
    grep -q 'src/a.c .* spec updated: kl_bar is gone from the model' "$t/verification/tla/m/model-sync.txt" ||
        { echo "check-tla-sync: SELF-TEST FAILED: the spec change was not noted"; fail=1; }
    expect "clean after the spec update"     0 run --check-only
    printf 'file src/b.c 1-1 initial\n' >> "$t/verification/tla/m/model-sync.txt"
    expect "a recorded file the spec does not model" 1 run --check-only
    rm -rf "$t"
    [ $fail -eq 0 ] || exit 1
}

case "${1:-}" in
--record) shift; [ $# -ge 1 ] || { echo "usage: $SELF --record <model-dir> ['<path>=<reason>' ...]"; exit 2; }; record "$@"; exit 0 ;;
--check-only) check_root; exit $? ;;
--selftest) selftest; echo "check-tla-sync: selftest OK"; exit 0 ;;
esac
selftest
if check_root; then
    echo "check-tla-sync: OK (every cited symbol exists; every modeled file matches its reviewed base)"
else
    echo "check-tla-sync: FAILED"; exit 1
fi
