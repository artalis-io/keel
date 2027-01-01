#!/bin/sh
# tools/tla_scope.sh - decide whether a change needs the full TLA+ tier (which then runs in place of
# the bounded subset, a subset of its configs) besides the gates that run on every pull request
# (verification/tla/README.md, "Tiers"); and the aggregate verdict of a workflow run.
#
# Usage:
#   tools/tla_scope.sh --base <rev> [--labels <a,b,...>]   the change from <rev> to this working tree
#   tools/tla_scope.sh --inputs <dir> [--labels <a,b,...>] the decision over prepared inputs (below)
#   tools/tla_scope.sh --aggregate <tier> <gates> <subset> <full>
#                                                 the workflow's single required verdict (below)
#   tools/tla_scope.sh --selftest
#
# Prints `full` or `subset` on the first line, then one `reason: ...` line per rule that fired (or
# the one line saying none did). Exit 0 with a decision, 2 on a usage error. When the change cannot
# be worked out (the base does not resolve, the model-sync report fails) the decision is `full`:
# an undecidable scope never narrows what runs.
#
# --base collects the inputs from git and the record of check-tla-sync, then decides. The head is
# the working tree (in CI, the commit under test); the base is the commit the change is measured
# against (a pull request's base, the previous main commit). The inputs, also what --inputs reads
# from <dir>:
#   changed        the changed paths, one per line (git diff --name-only --no-renames <base>; a
#                  rename is its two paths)
#   sync           the report of tools/check_tla_sync.sh --changed-since over the base commit's
#                  model-sync.txt records: a line per model or modeled file the base record no longer
#                  vouches for. Required with --inputs (an empty file is "nothing changed").
#   md-sections    "<path><TAB><heading>": the nearest heading above each line a change to a
#                  verification/**.md file adds or removes, on its side of the diff ("(preamble)"
#                  above the first heading). Optional; a changed verification/**.md with no line here
#                  counts as a change to a modeled contract.
#   makefile-tla   "no" when the Makefile changed but no added or removed line mentions TLA; anything
#                  else, or no file, counts a Makefile change as a change to the TLA+ tooling.
#   contract-docs  further documents that state a modeled contract, one path per line (--base adds
#                  every docs/**.md the models' directories cite).
#
# The rules. A change needs the full tier when any of them fires; each is a reason line.
#   R1 spec        a *.tla under verification/: the model itself.
#   R2 config      a *.cfg under verification/: a config holds the constants (the bounds), the
#                  properties checked, and the specification formula with its fairness.
#   R3 tiers       a tiers.txt, coverage.tsv or coverage-waivers.txt: what each tier runs and the
#                  coverage it claims. A subset run cannot check a change to what the subset is.
#   R4 sync record a model-sync.txt: a modeled file was re-recorded with a correspondence note (or
#                  the record was edited). The note claims the model still holds over the new code;
#                  only the full tier checks the claim over every config.
#   R5 verification  any other file under verification/ that is not *.md: an input to TLC or to the
#                  tooling the rules above do not name. Unknown, so treated as a model change.
#   R6 tooling     tools/check_tla*.sh and *.py, tools/tla_scope.sh, tools/tla_fixtures/**, tools/tla_shard_fixtures/**,
#                  .github/workflows/tla.yml, or a Makefile change touching a TLA line: the runner,
#                  the gates, the tier definitions in code, this decision and the workflow. A change to
#                  how verification runs is qualified by running all of it.
#   R7 modeled     the check-tla-sync report is not empty: the spec or a file a Models: block names
#                  differs from the base commit's record, or a model was added or removed. This is
#                  the authoritative rule for production code: it is the record the drift gate keeps,
#                  not a path list, so a modeled file anywhere in the tree is seen, and a file stops
#                  forcing the full tier only by leaving a Models: block (itself a spec change, R1).
#   R8 contract    a modeled-contract section of a verification/**.md (anything outside the
#                  DOC_ONLY sections below: properties, configs, bounds, fairness, correspondence,
#                  assumptions, tiers), or a document stating a contract the models check
#                  (CONTRACT_DOCS below, and those the model directories cite). Documentation that
#                  restates a modeled contract changes what the models are claimed to establish.
#   R9 label       the pull request carries the `tla-full` label: the reviewer's override for a
#                  production change that materially affects a modeled lifecycle through a file no
#                  Models: block names (a caller, a new path into the state machine). R7 cannot see
#                  those; review can.
# Otherwise the subset suffices: documentation outside the modeled contracts (a DOC_ONLY section, a
# README elsewhere, the CHANGELOG), tests, and code no model names. The subset never substitutes for
# the full tier where these rules require it; nightly, release-branch and manual runs are full
# whatever this prints (the workflow decides those before asking).
#
# --aggregate is the verdict of a whole workflow run, for the one job a branch protection rule marks
# required (tla-verdict). <tier> is the scope decision (empty when the gates did not get that far),
# the others the results of the gates, subset and full jobs (success, failure, cancelled, skipped).
# Exactly one TLC tier is required: the one the scope names. The full tier is a superset of the
# subset's configs, so a full scope skips the subset and loses no coverage. It passes (exit 0) only
# when the gates succeeded, the required tier's job succeeded (its verdict step passes only on
# COMPLETE-PASS), and the other tier's job was skipped. A required job that was cancelled or timed
# out is INCOMPLETE; one that was skipped or failed is a failure; any of them fails the run.
set -eu

SELF="$0"
ROOT=$(cd "$(dirname "$0")/.." && pwd)

# Documents outside verification/ that state the contracts the models check. async_lifecycle: the
# KlAsyncOp suspension lifecycle (async_op, server_teardown, http1_reuse); early_rejection_drain: the
# lingering half-close after an early final response (h2_linger); streaming: request-body reading and
# keep-alive reuse (http1_reuse); invariants: the watcher lifecycle and its provider assumptions
# (watcher_lifecycle, completion_retire).
CONTRACT_DOCS='docs/contracts/async_lifecycle.md
docs/contracts/early_rejection_drain.md
docs/contracts/streaming.md
docs/architecture/invariants.md'

# Sections of verification/**.md that state no modeled contract, as "<path>|<heading>" (the nearest
# heading above the changed line, exactly). How to run TLC, how the sync gate is used (its rules are
# tools/check_tla_sync.sh, R6), history and future work. Every other section, and the text above a
# file's first heading, counts as contract (R8). A section renamed or added falls under R8 until it is
# listed here.
DOC_ONLY='verification/tla/README.md|Running TLC in parallel
verification/tla/README.md|Keeping a model in sync
verification/tla/http1_reuse/README.md|Why a separate model
verification/tla/http1_reuse/README.md|The defects at 8d5075f3 (history)
verification/tla/server_teardown/README.md|Follow-ups (Lean)'

usage() {
    echo "usage: $SELF --base <rev> [--labels <a,b,...>] | --inputs <dir> [--labels <a,b,...>] | --selftest"
    exit 2
}

# decide <dir> <labels>: print the decision over the inputs in <dir>.
decide() {
    d=$1; labels=$2
    r=$(mktemp "${TMPDIR:-/tmp}/tla_scope_reasons.XXXXXX")
    reason() { printf 'reason: %s\n' "$*" >> "$r"; }
    [ -f "$d/sync" ] || { rm -f "$r"; echo "full"; echo "reason: scope undecidable: no model-sync report ($d/sync)"; return 0; }
    [ -f "$d/changed" ] || { rm -f "$r"; echo "full"; echo "reason: scope undecidable: no changed-file list ($d/changed)"; return 0; }
    mkfile_tla=yes
    [ ! -f "$d/makefile-tla" ] || [ "$(cat "$d/makefile-tla")" != no ] || mkfile_tla=no
    docs=$(printf '%s\n' "$CONTRACT_DOCS"; [ ! -f "$d/contract-docs" ] || cat "$d/contract-docs")
    while IFS= read -r p || [ -n "$p" ]; do
        [ -n "$p" ] || continue
        case "$p" in
        verification/*.tla) reason "R1 spec changed: $p" ;;
        verification/*.cfg) reason "R2 model config (bounds, properties, fairness) changed: $p" ;;
        verification/*/tiers.txt|verification/*/coverage.tsv|verification/*/coverage-waivers.txt|\
        verification/tiers.txt|verification/coverage.tsv|verification/coverage-waivers.txt)
            reason "R3 tier definition or coverage manifest changed: $p" ;;
        verification/*/model-sync.txt) reason "R4 model-sync record (correspondence notes) changed: $p" ;;
        verification/*.md)
            if [ ! -f "$d/md-sections" ] || ! awk -F '\t' -v p="$p" '$1 == p { f = 1 } END { exit !f }' "$d/md-sections"; then
                reason "R8 modeled-contract document changed (sections unknown): $p"
            else
                awk -F '\t' -v p="$p" '$1 == p { print $2 }' "$d/md-sections" | sort -u |
                while IFS= read -r h; do
                    printf '%s\n' "$DOC_ONLY" | grep -qxF "$p|$h" ||
                        printf 'reason: %s\n' "R8 modeled-contract section changed: $p, \"$h\"" >> "$r"
                done
            fi ;;
        verification/*) reason "R5 verification input changed (not documentation): $p" ;;
        tools/check_tla*.sh|tools/check_tla*.py|tools/tla_scope.sh|tools/tla_fixtures/*|tools/tla_shard_fixtures/*|.github/workflows/tla.yml)
            reason "R6 verification tooling or workflow changed: $p" ;;
        Makefile) [ "$mkfile_tla" = no ] || reason "R6 Makefile change touches the TLA+ targets" ;;
        *)
            if printf '%s\n' "$docs" | grep -qxF "$p"; then reason "R8 modeled-contract document changed: $p"; fi ;;
        esac
    done < "$d/changed"
    while IFS= read -r l || [ -n "$l" ]; do
        [ -n "$l" ] || continue
        reason "R7 modeled behaviour changed against the base record (check_tla_sync.sh --changed-since): $l"
    done < "$d/sync"
    case ",$labels," in *,tla-full,*) reason "R9 the pull request carries the tla-full label" ;; esac
    if [ -s "$r" ]; then
        echo full; cat "$r"
    else
        echo subset
        echo "reason: no rule requires the full tier (no spec, config, tier, record, tooling or modeled-contract change; check-tla-sync reports no modeled file changed against the base record; no tla-full label)"
    fi
    rm -f "$r"
}

# headings <file> <linesfile>: the nearest heading above each listed line (fenced code skipped).
headings() {
    awk -v want="$2" '
        BEGIN { while ((getline l < want) > 0) W[l] = 1; h = "(preamble)"; fence = 0 }
        /^(```|~~~)/ { fence = !fence }
        !fence && /^#+ / { h = $0; sub(/^#+ +/, "", h); sub(/[ #]+$/, "", h) }
        (NR in W) { print h }' "$1"
}

# gather <base> <dir>: the inputs of the change from <base> to the working tree. Status 1 when the
# change cannot be worked out.
gather() {
    base=$1; d=$2
    cd "$ROOT"
    b=$(git rev-parse --verify --quiet "$base^{commit}") || { echo "the base $base does not resolve to a commit"; return 1; }
    git diff --name-only --no-renames "$b" > "$d/changed" || { echo "git diff against $b failed"; return 1; }
    # The base commit's model-sync records, against this tree, by the drift gate itself.
    mkdir "$d/base"
    git ls-tree -r --name-only "$b" -- verification/tla | grep '^verification/tla/[^/]*/model-sync\.txt$' |
    while IFS= read -r f; do
        m=${f#verification/tla/}; m=${m%/model-sync.txt}
        mkdir -p "$d/base/$m"
        git show "$b:$f" > "$d/base/$m/model-sync.txt"
    done
    TLA_SYNC_ROOT="$ROOT" sh "$ROOT/tools/check_tla_sync.sh" --changed-since "$d/base" > "$d/sync" 2> "$d/sync.err" ||
        { echo "check_tla_sync.sh --changed-since failed: $(cat "$d/sync.err" "$d/sync")"; return 1; }
    : > "$d/md-sections"
    grep '^verification/.*\.md$' "$d/changed" | while IFS= read -r p; do
        # Each hunk "@@ -<old>[,<count>] +<new>[,<count>] @@": the removed lines on the base side,
        # the added lines on this side.
        git diff -U0 --no-renames "$b" -- "$p" | awk '
            /^@@ / {
                split($2, o, ","); split($3, n, ",")
                os = substr(o[1], 2); oc = (2 in o) ? o[2] : 1
                ns = substr(n[1], 2); nc = (2 in n) ? n[2] : 1
                for (i = 0; i < oc; i++) print "old " os + i
                for (i = 0; i < nc; i++) print "new " ns + i
            }' > "$d/lines"
        sed -n 's/^new //p' "$d/lines" > "$d/new.lines"
        sed -n 's/^old //p' "$d/lines" > "$d/old.lines"
        if [ -s "$d/new.lines" ] && [ -f "$p" ]; then
            headings "$p" "$d/new.lines" | awk -v p="$p" '{ print p "\t" $0 }' >> "$d/md-sections"
        fi
        if [ -s "$d/old.lines" ] && git cat-file -e "$b:$p" 2>/dev/null; then
            git show "$b:$p" > "$d/old.md"
            headings "$d/old.md" "$d/old.lines" | awk -v p="$p" '{ print p "\t" $0 }' >> "$d/md-sections"
        fi
    done
    if grep -qx Makefile "$d/changed"; then
        if git diff -U0 "$b" -- Makefile | grep -E '^[+-]' | grep -vE '^(\+\+\+|---) ' | grep -qi tla
        then echo yes; else echo no; fi > "$d/makefile-tla"
    fi
    grep -rhoE 'docs/[A-Za-z0-9_./-]+\.md' verification/tla 2>/dev/null | sort -u > "$d/contract-docs" || true
    return 0
}

# aggregate <tier> <gates> <subset> <full>: print the run's verdict; status 0 only for a pass.
aggregate() {
    at=$1; ag=$2; as=$3; af=$4
    if [ "$ag" != success ]; then
        echo "FAIL: the gates job ended '$ag' (model sync, self-tests, manifests or scope did not all pass)"; return 1
    fi
    case "$at" in
    full) req=full; rr=$af; other=subset; orr=$as ;;
    subset) req=subset; rr=$as; other=full; orr=$af ;;
    *) echo "FAIL: no scope decision ('$at')"; return 1 ;;
    esac
    case "$rr" in
    success) ;;
    cancelled) echo "FAIL: INCOMPLETE (timed out or cancelled): the required $req tier job ended '$rr'"; return 1 ;;
    skipped) echo "FAIL: the required $req tier job did not run"; return 1 ;;
    *) echo "FAIL: the required $req tier job ended '$rr' (FAILED or INCOMPLETE: see its verdict)"; return 1 ;;
    esac
    case "$orr" in
    skipped) ;;
    *) echo "FAIL: the $other tier job, which the $at scope does not require, ended '$orr' (expected skipped)"; return 1 ;;
    esac
    echo "PASS: gates succeeded and the required $req tier ended COMPLETE-PASS ($other tier not required, skipped)"
    return 0
}

selftest() {
    t=$(mktemp -d "${TMPDIR:-/tmp}/tla_scope_selftest.XXXXXX")
    fail=0
    # case <name> <want full|subset> <want reason pattern or ''> <labels>; inputs in $t/in
    check() {
        out=$(sh "$SELF" --inputs "$t/in" --labels "$4") || { echo "tla-scope: SELF-TEST FAILED: $1: exit $?"; fail=1; return; }
        got=$(printf '%s\n' "$out" | head -1)
        if [ "$got" != "$2" ]; then
            echo "tla-scope: SELF-TEST FAILED: $1: got $got, want $2"; printf '%s\n' "$out" | sed 's/^/    /'; fail=1
        elif [ -n "$3" ] && ! printf '%s\n' "$out" | grep -q -- "$3"; then
            echo "tla-scope: SELF-TEST FAILED: $1: no '$3' in"; printf '%s\n' "$out" | sed 's/^/    /'; fail=1
        fi
    }
    inputs() { # <changed paths ;-separated> <sync lines ;-separated>
        rm -rf "$t/in"; mkdir "$t/in"
        printf '%s\n' "$1" | tr ';' '\n' > "$t/in/changed"
        printf '%s\n' "$2" | tr ';' '\n' > "$t/in/sync"
    }
    # ---- the decision over prepared inputs ----
    inputs 'src/foo.c;tests/test_foo.c;CHANGELOG.md' ''
    check 'unmodeled code, tests, changelog'  subset 'no rule requires' ''
    inputs '' ''
    check 'an empty change'                   subset '' ''
    inputs 'verification/tla/m/M.tla' ''
    check 'a spec'                            full 'R1 spec changed' ''
    inputs 'verification/tla/m/MC_Safe.cfg' ''
    check 'a config'                          full 'R2 model config' ''
    inputs 'verification/tla/m/tiers.txt' ''
    check 'a tier manifest'                   full 'R3 tier definition' ''
    inputs 'verification/tla/coverage.tsv' ''
    check 'the coverage record'               full 'R3 tier definition' ''
    inputs 'verification/tla/coverage-waivers.txt' ''
    check 'the coverage waivers'              full 'R3 tier definition' ''
    inputs 'verification/tla/m/model-sync.txt' ''
    check 'a model-sync record'               full 'R4 model-sync record' ''
    inputs 'verification/tla/m/notes.txt' ''
    check 'another verification input'        full 'R5 verification input' ''
    for f in tools/check_tla.sh tools/check_tla_sync.sh tools/check_tla_shards.py tools/check_tla_shards_test.py tools/tla_scope.sh tools/tla_fixtures/order/Order.tla tools/tla_shard_fixtures/small/Small.tla .github/workflows/tla.yml; do
        inputs "$f" ''
        check "tooling: $f"                   full 'R6 verification tooling' ''
    done
    inputs 'Makefile' ''
    check 'a Makefile change, lines unknown'  full 'R6 Makefile' ''
    inputs 'Makefile' ''; echo no > "$t/in/makefile-tla"
    check 'a Makefile change off the TLA lines' subset '' ''
    inputs 'Makefile' ''; echo yes > "$t/in/makefile-tla"
    check 'a Makefile change on a TLA line'   full 'R6 Makefile' ''
    # R7: what the path rules cannot see, the record sees (a modeled file outside any path list).
    inputs 'src/protocols/http/http_connection.c' 'changed http1_reuse src/protocols/http/http_connection.c'
    check 'a modeled file, per the record'    full 'R7 modeled behaviour changed.*http_connection.c' ''
    inputs 'src/elsewhere/new_home.c' 'changed m src/elsewhere/new_home.c'
    check 'a modeled file at an unlisted path' full 'R7' ''
    inputs '' 'new m2'
    check 'a model added'                     full 'R7.*new m2' ''
    inputs '' 'removed m'
    check 'a model removed'                   full 'R7.*removed m' ''
    inputs 'src/protocols/http/http_connection.c' ''
    check 'production code the record does not model' subset '' ''
    check 'the same, labelled tla-full'       full 'R9 .*tla-full label' 'bug,tla-full'
    check 'another label'                     subset '' 'tla-fuller,docs'
    # R8: documentation.
    inputs 'docs/contracts/async_lifecycle.md' ''
    check 'a modeled contract document'       full 'R8 modeled-contract document changed: docs/contracts/async_lifecycle.md' ''
    inputs 'docs/contracts/stream.md;docs/architecture/x.md;README.md' ''
    check 'other documentation'               subset '' ''
    inputs 'docs/contracts/stream.md' ''; echo 'docs/contracts/stream.md' > "$t/in/contract-docs"
    check 'a document the models cite'        full 'R8 modeled-contract document changed: docs/contracts/stream.md' ''
    inputs 'verification/tla/README.md' ''
    check 'a verification document, sections unknown' full 'R8 .*sections unknown' ''
    inputs 'verification/tla/README.md' ''
    printf 'verification/tla/README.md\tRunning TLC in parallel\n' > "$t/in/md-sections"
    check 'a doc-only section'                subset '' ''
    printf 'verification/tla/README.md\tKeeping a model in sync\nverification/tla/README.md\tProperties\n' > "$t/in/md-sections"
    check 'a doc-only and a contract section' full 'R8 modeled-contract section changed: verification/tla/README.md, "Properties"' ''
    inputs 'verification/tla/m/README.md' ''
    printf 'verification/tla/m/README.md\tRunning TLC in parallel\n' > "$t/in/md-sections"
    check 'a doc-only heading in another file' full 'R8' ''
    inputs 'verification/tla/README.md' ''
    printf 'verification/tla/README.md\t(preamble)\n' > "$t/in/md-sections"
    check 'the text above the first heading'  full 'R8' ''
    rm -rf "$t/in"; mkdir "$t/in"; : > "$t/in/changed"
    check 'no sync report'                    full 'undecidable' ''
    # ---- --base over a git repository ----
    if command -v git > /dev/null 2>&1; then
        g="$t/repo"
        mkdir -p "$g/tools" "$g/src" "$g/verification/tla/m" "$g/docs"
        cp "$ROOT/tools/check_tla_sync.sh" "$ROOT/tools/tla_scope.sh" "$g/tools/"
        printf 'int kl_foo;\n' > "$g/src/a.c"
        printf 'int other;\n' > "$g/src/b.c"
        printf '%s\n' '---- MODULE M ----' '\* Models:' '\*   src/a.c: kl_foo' '\* End of models.' '====' > "$g/verification/tla/m/M.tla"
        printf '%s\n' '# M' 'intro' '## Properties' 'P holds.' '## Running TLC in parallel' 'Run it.' \
            '```sh' '# not a heading' 'x' '```' 'tail' > "$g/verification/tla/README.md"
        printf '%s\n' 'all:' '	@true' 'check-tla:' '	@sh tools/check_tla.sh' > "$g/Makefile"
        printf 'doc\n' > "$g/docs/x.md"
        (cd "$g" && git init -q && git config user.email selftest@example.invalid && git config user.name selftest \
            && TLA_SYNC_ROOT="$g" sh tools/check_tla_sync.sh --record m > /dev/null \
            && git add -A && git -c commit.gpgsign=false -c core.hooksPath=/dev/null commit -qm base) || { echo "tla-scope: SELF-TEST FAILED: the git fixture"; fail=1; }
        gcase() { # <name> <want> <reason pattern or ''>: the working tree against HEAD
            out=$(cd "$g" && sh tools/tla_scope.sh --base HEAD) || { echo "tla-scope: SELF-TEST FAILED (git): $1: exit $?"; fail=1; return; }
            got=$(printf '%s\n' "$out" | head -1)
            if [ "$got" != "$2" ] || { [ -n "$3" ] && ! printf '%s\n' "$out" | grep -q -- "$3"; }; then
                echo "tla-scope: SELF-TEST FAILED (git): $1: want $2 ${3:+with '$3'}, got"; printf '%s\n' "$out" | sed 's/^/    /'; fail=1
            fi
            (cd "$g" && git checkout -q -- . && git clean -qfd)
        }
        gcase 'no change' subset ''
        printf 'int kl_foo;\nint more;\n' > "$g/src/a.c"
        gcase 'a modeled file, not re-recorded' full 'R7 .*changed m src/a.c'
        printf 'int other2;\n' > "$g/src/b.c"
        gcase 'an unmodeled file' subset ''
        sed 's/^Run it\.$/Run it twice./' "$g/verification/tla/README.md" > "$g/r" && mv "$g/r" "$g/verification/tla/README.md"
        gcase 'a doc-only section' subset ''
        sed 's/^x$/y/' "$g/verification/tla/README.md" > "$g/r" && mv "$g/r" "$g/verification/tla/README.md"
        gcase 'a line in a code fence of a doc-only section' subset ''
        sed 's/^P holds\.$/P and Q hold./' "$g/verification/tla/README.md" > "$g/r" && mv "$g/r" "$g/verification/tla/README.md"
        gcase 'a contract section' full 'R8 modeled-contract section changed: verification/tla/README.md, "Properties"'
        sed '/^P holds\.$/d' "$g/verification/tla/README.md" > "$g/r" && mv "$g/r" "$g/verification/tla/README.md"
        gcase 'a line deleted from a contract section' full '"Properties"'
        sed 's/^## Running TLC in parallel$/## Running TLC/' "$g/verification/tla/README.md" > "$g/r" && mv "$g/r" "$g/verification/tla/README.md"
        gcase 'a doc-only section renamed' full '"Running TLC"$'
        printf '\\* see docs/x.md\n' >> "$g/verification/tla/m/MC_A.cfg"
        (cd "$g" && git add -A && git -c commit.gpgsign=false -c core.hooksPath=/dev/null commit -qm cite) || fail=1
        printf 'doc2\n' > "$g/docs/x.md"
        gcase 'a document the models cite' full 'R8 modeled-contract document changed: docs/x.md'
        printf '%s\n' 'all:' '	@false' 'check-tla:' '	@sh tools/check_tla.sh' > "$g/Makefile"
        gcase 'a Makefile change off the TLA lines' subset ''
        printf '%s\n' 'all:' '	@true' 'check-tla:' '	@sh tools/check_tla.sh --tier subset' > "$g/Makefile"
        gcase 'a Makefile change on a TLA line' full 'R6 Makefile'
        out=$(cd "$g" && sh tools/tla_scope.sh --base no-such-rev)
        case "$out" in "full
reason: scope undecidable: the base no-such-rev"*) ;; *)
            echo "tla-scope: SELF-TEST FAILED (git): an unresolvable base gave"; printf '%s\n' "$out" | sed 's/^/    /'; fail=1 ;; esac
    else
        echo "tla-scope: selftest: no git; the --base cases were skipped"
    fi
    # ---- --aggregate ----
    agg() { # <tier> <gates> <subset> <full> <want status> <want prefix>
        v=$(sh "$SELF" --aggregate "$1" "$2" "$3" "$4") && rc=0 || rc=$?
        case "$rc $v" in "$5 $6"*) ;; *)
            echo "tla-scope: SELF-TEST FAILED (aggregate $1 $2 $3 $4): got '$v' (status $rc), want $5 '$6...'"; fail=1 ;; esac
    }
    agg subset success success skipped   0 'PASS'
    agg full   success skipped success   0 'PASS'
    agg full   success skipped cancelled 1 'FAIL: INCOMPLETE (timed out or cancelled)'
    agg full   success skipped failure   1 'FAIL: the required full'
    agg full   success skipped skipped   1 'FAIL: the required full tier job did not run'
    agg subset success cancelled skipped 1 'FAIL: INCOMPLETE'
    agg subset success failure skipped   1 'FAIL: the required subset'
    agg subset success skipped skipped   1 'FAIL: the required subset tier job did not run'
    agg full   success failure success   1 'FAIL: the subset tier job'
    agg subset success success failure   1 'FAIL: the full tier job'
    agg full   failure skipped success   1 'FAIL: the gates job'
    agg ''     failure skipped skipped   1 'FAIL: the gates job'
    agg ''     cancelled skipped skipped 1 'FAIL: the gates job'
    agg ''     success skipped skipped   1 'FAIL: no scope decision'
    agg bogus  success success success   1 'FAIL: no scope decision'
    rm -rf "$t"
    [ $fail -eq 0 ] || exit 1
    echo "tla-scope: selftest OK (R1-R9 over prepared inputs; --base over a git fixture: a modeled file"
    echo "  by the record, doc-only and contract sections, a deleted line, a renamed section, a fenced"
    echo "  line, a cited document, Makefile lines, an unresolvable base; --aggregate over 15 job-result"
    echo "  combinations)"
}

mode=""; arg=""; labels=""
while [ $# -gt 0 ]; do
    case "$1" in
    --base|--inputs) [ $# -ge 2 ] || usage; mode=$1; arg=$2; shift 2 ;;
    --labels) [ $# -ge 2 ] || usage; labels=$2; shift 2 ;;
    --aggregate) [ $# -eq 5 ] || usage; aggregate "$2" "$3" "$4" "$5"; exit $? ;;
    --selftest) selftest; exit 0 ;;
    *) usage ;;
    esac
done
case "$mode" in
--inputs) [ -d "$arg" ] || usage; decide "$arg" "$labels" ;;
--base)
    w=$(mktemp -d "${TMPDIR:-/tmp}/tla_scope.XXXXXX")
    trap 'rm -rf "$w"' EXIT
    if why=$(gather "$arg" "$w"); then
        decide "$w" "$labels"
    else
        echo full
        echo "reason: scope undecidable: $why"
    fi ;;
*) usage ;;
esac
