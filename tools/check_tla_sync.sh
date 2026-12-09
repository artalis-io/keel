#!/bin/sh
# tools/check_tla_sync.sh - keep the TLA+ models under verification/tla/ in step with the code they
# model (verification/tla/README.md). Dependency-free (POSIX sh, grep, sed, awk, cksum): no TLC, no
# git history, no network.
#
# Each spec (each module of a model directory) carries a Models: block of `\*   <path>: <symbol> ...`
# lines, ended by `\* End of models.` A model may hold several modules (a common module and the
# refinements that instance it): the model's modeled files are the union of their blocks.
# Each model directory carries model-sync.txt, the reviewed base:
#   spec <Spec>.tla <cksum>             one line per module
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
#   tools/check_tla_sync.sh --changed-since <dir> report what changed against another commit's
#                                                 records, <dir>/<model-dir>/model-sync.txt (CI passes
#                                                 the base commit's): one line per model or file
#                                                 the base record no longer vouches for:
#                                                   new <model>            no base record
#                                                   removed <model>        a base record, no spec here
#                                                   changed <model> <path> the spec or a modeled file
#                                                                          differs from the base
#                                                                          record, or is modeled on
#                                                                          one side only
#                                                 Exit 0 whatever it reports (it is an input to the
#                                                 TLA+ scope decision, tools/tla_scope.sh), 2 on a
#                                                 usage error.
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

# The Models: blocks of every module of a model directory, and its modeled files (one per line).
models_dir() { for f in "$1"*.tla; do models_of "$f"; done; }
paths_dir() { models_dir "$1" | awk '{print $1}' | sort -u; }
# The spec lines of a model directory's modules, as recorded: "spec <file> <cksum>", in name order.
specs_dir() { for f in "$1"*.tla; do echo "spec $(basename "$f") $(sum_of "$f")"; done; }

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
        nob=0
        for f in "$dir"*.tla; do
            [ -n "$(models_of "$f")" ] || { echo "TLA-SYNC VIOLATION: $f has no Models: block"; nob=1; }
        done
        if [ $nob -eq 1 ]; then bad=1; continue; fi
        mods=$(models_dir "$dir")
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
        for f in "$dir"*.tla; do
            want=$(awk -v n="$(basename "$f")" '$1 == "spec" && $2 == n {print $3}' "$rec")
            if [ "$want" != "$(sum_of "$f")" ]; then
                echo "TLA-SYNC VIOLATION (S2): $(basename "$f") changed since its recorded base; re-record: $SELF --record $(basename "$dir")"
                bad=1
            fi
        done
        for n in $(awk '$1 == "spec" {print $2}' "$rec"); do
            [ -f "$dir$n" ] || { echo "TLA-SYNC VIOLATION (S2): ${rel_dir}model-sync.txt lists the module $n, which does not exist; re-record"; bad=1; }
        done
        for path in $(paths_dir "$dir"); do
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
            paths_dir "$dir" | grep -qxF "$path" ||
                { echo "TLA-SYNC VIOLATION (S2): ${rel_dir}model-sync.txt lists $path, which the Models: block does not"; bad=1; }
        done
    done
    rm -f "$tmp"
    [ $found -eq 1 ] || { echo "TLA-SYNC VIOLATION: no spec under verification/tla/"; bad=1; }
    return $bad
}

record() {
    dir="$ROOT/verification/tla/$1/"; shift
    any=""
    for f in "$dir"*.tla; do [ -f "$f" ] && any=1; done
    [ -n "$any" ] || { echo "check-tla-sync: no spec in $dir"; exit 1; }
    rec="${dir}model-sync.txt"
    old_spec=""
    [ -f "$rec" ] && old_spec=$(awk '$1 == "spec" {print $2 " " $3}' "$rec")
    new_spec=$(specs_dir "$dir" | awk '{print $2 " " $3}')
    out=$(specs_dir "$dir")
    refuse=""
    for path in $(paths_dir "$dir"); do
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

# The record of the base commit against this tree: the same record and checksums the S2 check uses,
# so the scope decision sees exactly the changes the gate would ask a re-record for.
changed_since() {
    base=$1
    [ -d "$base" ] || { echo "check-tla-sync: --changed-since: $base is not a directory"; exit 2; }
    for dir in "$ROOT"/verification/tla/*/; do
        set -- "$dir"*.tla
        [ -f "$1" ] || continue
        model=$(basename "$dir")
        brec="$base/$model/model-sync.txt"
        if [ ! -f "$brec" ]; then echo "new $model"; continue; fi
        for f in "$dir"*.tla; do
            [ "$(awk -v n="$(basename "$f")" '$1 == "spec" && $2 == n {print $2 " " $3}' "$brec")" = "$(basename "$f") $(sum_of "$f")" ] ||
                echo "changed $model verification/tla/$model/$(basename "$f")"
        done
        for n in $(awk '$1 == "spec" {print $2}' "$brec"); do
            [ -f "$dir$n" ] || echo "changed $model verification/tla/$model/$n"
        done
        { paths_dir "$dir"; awk '$1 == "file" {print $2}' "$brec"; } | sort -u |
        while read -r path; do
            want=$(awk -v p="$path" '$1 == "file" && $2 == p {print $3}' "$brec")
            if [ -f "$ROOT/$path" ]; then got=$(sum_of "$ROOT/$path"); else got=absent; fi
            paths_dir "$dir" | grep -qxF "$path" || got=unmodeled
            [ "$want" = "$got" ] || echo "changed $model $path"
        done
    done
    for brec in "$base"/*/model-sync.txt; do
        [ -f "$brec" ] || continue
        model=$(basename "$(dirname "$brec")")
        set -- "$ROOT/verification/tla/$model/"*.tla
        [ -f "$1" ] || echo "removed $model"
    done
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
    # --changed-since: the records of a base against this tree.
    sed '/src\/b\.c/d' "$t/verification/tla/m/model-sync.txt" > "$t/rec" && mv "$t/rec" "$t/verification/tla/m/model-sync.txt"
    mkdir -p "$t/base/m"; cp "$t/verification/tla/m/model-sync.txt" "$t/base/m/"
    since() { # $1 description, $2 the report wanted (lines joined by ;)
        got=$(run --changed-since "$t/base" | tr '\n' ';')
        [ "$got" = "$2" ] || { echo "check-tla-sync: SELF-TEST FAILED: --changed-since: $1: got '$got', want '$2'"; fail=1; }
    }
    since "nothing changed" ""
    printf 'int kl_foo(void);\nint other2;\n' > "$t/src/a.c"
    since "a modeled file changed" "changed m src/a.c;"
    printf 'int kl_foo(void);\nint other;\n' > "$t/src/a.c"
    printf '\\* edited again\n' >> "$t/verification/tla/m/M.tla"
    since "the spec changed" "changed m verification/tla/m/M.tla;"
    cp "$t/base/m/model-sync.txt" "$t/verification/tla/m/"
    printf '%s\n' '---- MODULE M ----' '\* Models:' '\*   src/a.c: kl_foo' '\*   src/c.c: kl_baz' '\* End of models.' '\* edited' '====' \
        > "$t/verification/tla/m/M.tla"
    printf 'int kl_baz;\n' > "$t/src/c.c"
    since "a file newly modeled" "changed m verification/tla/m/M.tla;changed m src/c.c;"
    mkdir -p "$t/verification/tla/n" "$t/base/gone"; cp "$t/verification/tla/m/M.tla" "$t/verification/tla/n/N.tla"
    : > "$t/base/gone/model-sync.txt"
    since "a new model and a removed one" "changed m verification/tla/m/M.tla;changed m src/c.c;new n;removed gone;"
    # A model with two modules: each needs a Models: block; the record has a spec line for each; a
    # change to either module, or to a file only the second one models, is caught.
    rm -rf "$t/verification/tla/n" "$t/base"
    printf '%s\n' '---- MODULE N ----' '\* no block' '====' > "$t/verification/tla/m/N.tla"
    expect "a second module with no Models: block" 1 run --check-only
    printf '%s\n' '---- MODULE N ----' '\* Models:' '\*   src/d.c: kl_qux' '\* End of models.' '====' \
        > "$t/verification/tla/m/N.tla"
    printf 'int kl_qux;\n' > "$t/src/d.c"
    expect "recording two modules"           0 run --record m 'src/c.c=modeled since' 'src/d.c=modeled by N'
    expect "clean with two modules"          0 run --check-only
    [ "$(grep -c '^spec ' "$t/verification/tla/m/model-sync.txt")" = 2 ] ||
        { echo "check-tla-sync: SELF-TEST FAILED: two modules, not two spec lines"; fail=1; }
    printf '\\* edited\n' >> "$t/verification/tla/m/N.tla"
    expect "the second module changed"       1 run --check-only
    expect "recording it, nothing else changed" 0 run --record m
    printf 'int kl_qux;\nint more;\n' > "$t/src/d.c"
    expect "a file only the second module models changed" 1 run --check-only
    mkdir -p "$t/base/m"; cp "$t/verification/tla/m/model-sync.txt" "$t/base/m/"
    since "a file only the second module models" "changed m src/d.c;"
    rm "$t/verification/tla/m/N.tla"
    expect "a recorded module removed"       1 run --check-only
    rm -rf "$t"
    [ $fail -eq 0 ] || exit 1
}

case "${1:-}" in
--record) shift; [ $# -ge 1 ] || { echo "usage: $SELF --record <model-dir> ['<path>=<reason>' ...]"; exit 2; }; record "$@"; exit 0 ;;
--check-only) check_root; exit $? ;;
--changed-since) [ $# -eq 2 ] || { echo "usage: $SELF --changed-since <dir of base records>"; exit 2; }; changed_since "$2"; exit 0 ;;
--selftest) selftest; echo "check-tla-sync: selftest OK"; exit 0 ;;
esac
selftest
if check_root; then
    echo "check-tla-sync: OK (every cited symbol exists; every modeled file matches its reviewed base)"
else
    echo "check-tla-sync: FAILED"; exit 1
fi
