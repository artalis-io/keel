#!/bin/sh
# tools/release_reproduce.sh - verify a published Keel source archive against the signed commit it
# was built from: the signatures, the checksum manifest, and a reproduction of the archive's
# contents from the commit. Reads and verifies only; never signs, tags, fetches or publishes.
#
#   sh tools/release_reproduce.sh [options] <ref> <keel-X.Y.Z.tar.gz> [<keel-X.Y.Z.sha256>]
#   sh tools/release_reproduce.sh --verify-chain [options] <ref>    the signature rule only
#   sh tools/release_reproduce.sh --selftest
#
# <ref> is the release tag (v4.0.0-rc.1, v4.0.0, ...) or, before a tag exists, the candidate commit.
# The manifest defaults to the archive's name with .tar.gz replaced by .sha256.
#
# Independence: artifact identity and signing-key identity are established from the signed commit
# and the pinned fingerprints alone. The expected archive name and VERSION come from the commit,
# the expected bytes from this script's own `git archive` of the commit, and the expected signers
# from the fingerprints pinned below (or given with --key / --webflow-key). Nothing is read from the
# release assets except the artifact under test: the published checksum manifest and the archive's
# own VERSION file are claims this script checks against those independent values, never inputs it
# trusts.
#
# The signature rule (docs/operations/releasing.md, "The signature rule"): the tag and the commit it
# names are signed by the release key; every non-merge commit in <base>..<commit> is signed by the
# release key; a merge commit is accepted only when it carries a valid signature by GitHub's
# web-flow key and each of its parents meets this same rule (it is in the verified range, or is the
# base or one of its ancestors). Any other merge commit, or a merge signed by another key, fails. A
# non-merge commit signed by the web-flow key is accepted only when it is in the closed exception list
# (tools/data/release_signature_exceptions.tsv) and its basis passes locally, without the network: its
# tree equals the listed tree, and for the merge-tree basis its parent is the listed one and its diff
# has the listed patch-id. A web-flow merge must also have exactly the tree of the clean merge of its
# two parents (git merge-tree --write-tree), stricter than the rule requires. The base is --since, or
# v3.6.0 for the 4.x line.
#
# Options:
#   --key <fingerprint>  the release key's full fingerprint (40 hex digits): every signature
#                        checked must report it in GnuPG's VALIDSIG line (as the signing key or its
#                        primary key). Default: the published Keel release key,
#                        3D441DD7D59720F49CEC8E34F0F8DBD206844EC1 (SECURITY.md,
#                        docs/operations/releasing.md). A short key id is refused, and a valid
#                        signature by any other key fails
#   --since <ref>        the base of the signed range <since>..<commit> (default: v3.6.0, the base
#                        of the 4.x rule; for a 3.6.x maintenance release, the previous 3.6.x tag).
#                        It must name a commit and leave a non-empty range
#   --webflow-key <fpr>  GitHub's web-flow signing key, full fingerprint (default: pinned below)
#   --exceptions <file>  an explicit exception list. By default the list is read from the commit
#                        under verification (tools/data/release_signature_exceptions.tsv as committed
#                        there), or, when that commit predates it, as committed at HEAD, never from a
#                        working-tree copy (a modified copy is refused)
#   --recheck-exceptions re-fetch each listed pull request head from origin (network) and re-verify
#                        the recorded evidence, in a private repository
#   --no-signature       skip the signature checks (a candidate before signing; never for a release)
#   --strict-gzip        also require the compressed bytes to match a local `gzip -n -9`; the
#                        published archive is made by GNU gzip on the CI runner, and another gzip
#                        (Apple's, for one) may compress the same tar stream differently
#
# What is checked, in order (any failure exits non-zero):
#   1. <ref> names a commit; a tag is annotated, its message is "Keel <version>", and the commit's
#      VERSION file equals the tag's version;
#   2. the signature rule above over <base>..<commit>: full-fingerprint VALIDSIG, git's success
#      status, and no BADSIG, ERRSIG, EXPSIG, EXPKEYSIG or REVKEYSIG line, for every signature;
#   3. the manifest names exactly this archive and its SHA-256 matches;
#   4. the archive's gzip header carries no file name and no timestamp;
#   5. the decompressed archive is byte-identical to `git archive --format=tar --prefix=keel-<V>/`
#      of the commit (tools/release_build.sh), so every file, mode and mtime is the commit's; this
#      comparison does not depend on the gzip implementation;
#   6. the archive's VERSION file equals the commit's;
#   7. the compressed bytes against a local `gzip -n -9`: reported, and required with --strict-gzip.
set -eu

# The published Keel release key (full fingerprint). See docs/operations/releasing.md, "The release
# signing key", for how a rotation or revocation is announced.
KEEL_RELEASE_KEY=3D441DD7D59720F49CEC8E34F0F8DBD206844EC1
# GitHub's web-flow commit-signing key (full fingerprint), which signs the commits GitHub's web
# interface creates. Source: https://github.com/web-flow.gpg (the current, unexpired key of that
# file), confirmed by verifying a web-flow-signed commit of this repository against it. A verifier
# imports that file and checks this fingerprint before trusting it.
KEEL_WEBFLOW_KEY=968479A1AFF927E37D1A566BB5690EEEBB952194
# The base of the 4.x signature rule.
KEEL_SIGNED_BASE=v3.6.0
# The closed list of web-flow-signed squash commits the rule accepts, with their evidence.
KEEL_SIG_EXCEPTIONS=tools/data/release_signature_exceptions.tsv

ROOT=$(git rev-parse --show-toplevel 2>/dev/null) || { echo "release_reproduce: run inside a git clone of Keel" >&2; exit 2; }
cd "$ROOT"

sha256_hash() { if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1"; else shasum -a 256 "$1"; fi | cut -d' ' -f1; }

# One scratch directory for the run, removed on exit; mk makes a fresh directory inside it (a
# function called in $(...) runs in a subshell, so it cannot record its directories itself).
TOP=$(mktemp -d)
trap 'rm -rf "$TOP"' EXIT
trap 'rm -rf "$TOP"; exit 130' INT
trap 'rm -rf "$TOP"; exit 143' TERM
mk() { mktemp -d "$TOP/w.XXXXXX"; }

# verify_sig tag|commit <object> : git verify-tag/verify-commit --raw, its output (GnuPG's status
# lines) on stdout and git's exit status as its own. A seam: the self-test replaces it to feed
# status lines no real key can produce.
verify_sig() { git "verify-$1" --raw "$2" 2>&1; }

# sig_ok <git exit status> <raw verify output> [<fingerprint>] : accepted only when git reported
# success, a VALIDSIG line carries the full fingerprint (default $KEY; field 3: the signing key, last
# field: its primary key; both 40-hex fingerprints, never a short key id), and no line reports a
# bad, erroneous, expired or revoked signature or key (BADSIG, ERRSIG, EXPSIG, EXPKEYSIG,
# REVKEYSIG), whatever else is present.
sig_ok() {
    [ "$1" = 0 ] || return 1
    printf '%s\n' "$2" | awk -v key="${3:-$KEY}" '
        $1 == "[GNUPG:]" && ($2 == "BADSIG" || $2 == "ERRSIG" || $2 == "EXPSIG" || $2 == "EXPKEYSIG" || $2 == "REVKEYSIG") { bad = 1 }
        $1 == "[GNUPG:]" && $2 == "VALIDSIG" && length(key) == 40 { if (("" $3) == ("" key) || ("" $NF) == ("" key)) ok = 1 }
        END { exit (ok && !bad) ? 0 : 1 }'
}

# load_exceptions <commit> : the exception list used for the rule, never a working-tree copy: the
# file as committed in <commit> when it has one, else as committed at HEAD, and then only when the
# working tree's copy is unmodified. --exceptions <file> names a file explicitly (the self-test's).
load_exceptions() {
    if [ -n "$EXC" ]; then echo "release_reproduce: exception list from --exceptions $EXC (explicit)"; return 0; fi
    EXC=$(mk)/exceptions.tsv
    if git cat-file -e "$1:$KEEL_SIG_EXCEPTIONS" 2>/dev/null; then
        git show "$1:$KEEL_SIG_EXCEPTIONS" > "$EXC"; echo "release_reproduce: exception list from $1:$KEEL_SIG_EXCEPTIONS"
    elif git cat-file -e "HEAD:$KEEL_SIG_EXCEPTIONS" 2>/dev/null; then
        git diff --quiet HEAD -- "$KEEL_SIG_EXCEPTIONS" 2>/dev/null || { echo "release_reproduce: FAIL - $KEEL_SIG_EXCEPTIONS has local changes; the list is read from commits only" >&2; return 1; }
        git show "HEAD:$KEEL_SIG_EXCEPTIONS" > "$EXC"; echo "release_reproduce: exception list from HEAD:$KEEL_SIG_EXCEPTIONS ($1 predates it)"
    else
        : > "$EXC"; echo "release_reproduce: no exception list in $1 or HEAD"
    fi
}

# exception_ok <commit> <its parent> : the commit is listed in $EXC with a known basis and that basis's
# local check passes; sets XBASIS to signed, merge or attested. Otherwise sets XWHY and returns 1.
exception_ok() {
    XWHY=""; XBASIS=""
    row=$(awk -F'\t' -v s="$1" '!/^#/ && $1 == s' "$EXC" 2>/dev/null)
    [ -n "$row" ] || { XWHY="not listed in $EXC"; return 1; }
    basis=$(printf '%s\n' "$row" | cut -f3); tsha=$(printf '%s\n' "$row" | cut -f6)
    xpar=$(printf '%s\n' "$row" | cut -f8); xpid=$(printf '%s\n' "$row" | cut -f9)
    [ "$(git rev-parse "$1^{tree}")" = "$tsha" ] || { XWHY="listed, but its tree is not the listed $tsha"; return 1; }
    case "$basis" in
        "signed-head, tree-equal") XBASIS=signed ;;
        "unsigned-at-merge, content-checked, maintainer-attested") XBASIS=attested ;;
        merge-tree)
            [ "$2" = "$xpar" ] || { XWHY="listed merge-tree basis, but its parent is not the listed $xpar"; return 1; }
            got=$(git diff "$2" "$1" | git patch-id --stable | cut -d' ' -f1)
            if [ -z "$got" ] || [ "$got" != "$xpid" ]; then XWHY="listed merge-tree basis, but its patch-id ${got:-none} is not the listed $xpid"; return 1; fi
            XBASIS=merge ;;
        *) XWHY="listed with an unknown basis '$basis'"; return 1 ;;
    esac
}

# recheck_exceptions <base> <commit> : with network access, fetch each listed pull request head in
# <base>..<commit> from origin into a private repository (this clone's refs and objects are not
# written) and re-verify its evidence: the head is the listed one; a signed-head or merge-tree head
# has a valid release-key signature; a tree-equal head has the listed tree; a merge-tree head merges
# onto the listed parent to the listed tree.
recheck_exceptions() {
    url=$(git remote get-url origin 2>/dev/null) || { echo "release_reproduce: FAIL - --recheck-exceptions: no origin remote" >&2; return 1; }
    rr=$(mk)/recheck.git
    git init -q --bare "$rr" || return 1
    printf '%s\n' "$(git rev-parse --path-format=absolute --git-common-dir)/objects" > "$rr/objects/info/alternates"
    inrange=$(git rev-list "$1..$2")
    nr=0; nf=0
    tab=$(printf '\t')
    while IFS="$tab" read -r msha pr basis head _signer tsha _teq xpar _xpid _note; do
        case "$msha" in \#*|main_sha|"") continue ;; esac
        printf '%s\n' "$inrange" | grep -qx "$msha" || continue
        nr=$((nr+1)); why=""
        if ! git -C "$rr" fetch -q --no-tags "$url" "refs/pull/$pr/head" 2>/dev/null; then why="cannot fetch refs/pull/$pr/head"
        elif [ "$(git -C "$rr" rev-parse FETCH_HEAD)" != "$head" ]; then why="refs/pull/$pr/head is not the listed head $head"
        else
            case "$basis" in
                "signed-head, tree-equal"|merge-tree)
                    hrc=0; hout=$(git -C "$rr" verify-commit --raw "$head" 2>&1) || hrc=$?
                    sig_ok "$hrc" "$hout" "$KEY" || why="the head $head is not signed by the release key" ;;
            esac
            if [ -z "$why" ]; then
                case "$basis" in
                    merge-tree) mt=$(git -C "$rr" merge-tree --write-tree "$xpar" "$head" 2>/dev/null | head -1)
                                [ "$mt" = "$tsha" ] || why="merge-tree($xpar, $head) is ${mt:-a conflict}, not $tsha" ;;
                    *) [ "$(git -C "$rr" rev-parse "$head^{tree}")" = "$tsha" ] || why="the head's tree is not $tsha" ;;
                esac
            fi
        fi
        if [ -n "$why" ]; then nf=$((nf+1)); echo "release_reproduce: FAIL - recheck #$pr ($msha): $why" >&2; fi
    done < "$EXC"
    echo "release_reproduce: --recheck-exceptions: $nr listed commits in range re-verified from their pull request heads, $nf failures"
    [ "$nf" = 0 ]
}

# verify_chain <base> <commit> : the signature rule over <base>..<commit> in the current repository.
# Prints the counts and every failure; returns 1 on any failure or an empty range.
verify_chain() {
    vb=$1; vc=$2
    git rev-parse --verify -q "$vb^{commit}" >/dev/null || { echo "release_reproduce: FAIL - base $vb names no commit in this clone" >&2; return 1; }
    list=$(git rev-list --reverse --topo-order "$vb..$vc") || { echo "release_reproduce: FAIL - cannot list $vb..$vc" >&2; return 1; }
    [ -n "$list" ] || { echo "release_reproduce: FAIL - $vb..$vc is empty: $vc is $vb or one of its ancestors" >&2; return 1; }
    printf '%s\n' "$list" | grep -qx "$vc" || { echo "release_reproduce: FAIL - $vc is not in $vb..$vc" >&2; return 1; }
    vfile=$(mk)/verified; : > "$vfile"
    n_rel=0; n_wf=0; n_fail=0; n_xs=0; n_xm=0; n_xa=0
    for c in $list; do
        # shellcheck disable=SC2046 # the commit and its parents, split on purpose
        set -- $(git rev-list --parents -n 1 "$c"); shift
        rc=0; out=$(verify_sig commit "$c") || rc=$?
        XWHY=""
        if [ $# -le 1 ]; then
            if sig_ok "$rc" "$out" "$KEY"; then n_rel=$((n_rel+1)); echo "$c" >> "$vfile"
            elif sig_ok "$rc" "$out" "$WFKEY" && exception_ok "$c" "${1:-}"; then
                echo "$c" >> "$vfile"
                case "$XBASIS" in
                    signed) n_xs=$((n_xs+1)) ;; merge) n_xm=$((n_xm+1)) ;; attested) n_xa=$((n_xa+1)) ;;
                esac
            else
                n_fail=$((n_fail+1))
                why="not signed by the release key"
                printf '%s\n' "$out" | grep -q "^\[GNUPG:\] \(VALIDSIG\|GOODSIG\|ERRSIG\) .*${WFKEY#????????????????????????}" && why="a non-merge commit signed by GitHub's web-flow key, not the release key, and not an accepted exception${XWHY:+: $XWHY}"
                printf '%s\n' "$out" | grep -q '^\[GNUPG:\]' || why="unsigned"
                echo "release_reproduce: FAIL - commit $c ($(git log -1 --format=%s "$c" | cut -c1-60)): $why (exit $rc)" >&2
            fi
        else
            ok=1; mwhy=""
            sig_ok "$rc" "$out" "$WFKEY" || { ok=0; mwhy="no valid web-flow signature"; }
            for p in "$@"; do
                grep -qx "$p" "$vfile" && continue
                git merge-base --is-ancestor "$p" "$vb" 2>/dev/null && continue
                ok=0; mwhy="${mwhy:+$mwhy; }parent $p does not meet the rule"
            done
            # Its content must be exactly the clean merge of its two parents (stricter than the rule
            # requires): a conflict, a merge-tree failure, more than two parents or any other tree fail.
            if [ "$ok" = 1 ]; then
                mt=""
                [ $# -eq 2 ] && mt=$(git merge-tree --write-tree "$1" "$2" 2>/dev/null | head -1)
                [ -n "$mt" ] && [ "$mt" = "$(git rev-parse "$c^{tree}")" ] || { ok=0; mwhy="its tree is not the clean merge of its parents (${mt:-conflict, merge-tree failure or not two parents})"; }
            fi
            if [ "$ok" = 1 ]; then n_wf=$((n_wf+1)); echo "$c" >> "$vfile"
            else n_fail=$((n_fail+1)); echo "release_reproduce: FAIL - merge $c: $mwhy (exit $rc)" >&2
            fi
        fi
    done
    echo "release_reproduce: signature rule over $vb..$vc: $n_rel non-merge commits signed by the release key, $n_wf accepted web-flow merges, $((n_xs+n_xm+n_xa)) accepted listed exceptions ($n_xs signed-head tree-equal, $n_xm merge-tree, $n_xa maintainer-attested), $n_fail failures"
    [ "$n_fail" = 0 ]
}

reproduce() {
    KEY=$KEEL_RELEASE_KEY; WFKEY=$KEEL_WEBFLOW_KEY; SINCE=""; NOSIG=0; STRICTGZ=0; CHAIN_ONLY=0
    EXC=""; RECHECK=0
    while [ $# -gt 0 ]; do
        case "$1" in
            --key) KEY=$(printf '%s' "${2:?--key needs a fingerprint}" | tr 'a-f' 'A-F'); shift 2 ;;
            --since) SINCE=${2:?--since needs a ref}; shift 2 ;;
            --webflow-key) WFKEY=$(printf '%s' "${2:?--webflow-key needs a fingerprint}" | tr 'a-f' 'A-F'); shift 2 ;;
            --verify-chain) CHAIN_ONLY=1; shift ;;
            --exceptions) EXC=${2:?--exceptions needs a file}; shift 2 ;;
            --recheck-exceptions) RECHECK=1; shift ;;
            --no-signature) NOSIG=1; shift ;;
            --strict-gzip) STRICTGZ=1; shift ;;
            --) shift; break ;;
            -*) echo "release_reproduce: unknown option $1" >&2; return 2 ;;
            *) break ;;
        esac
    done
    case "$KEY" in
        *[!0-9A-F]*) echo "release_reproduce: --key must be a full fingerprint (40 hex digits), not '$KEY'" >&2; return 2 ;;
    esac
    [ "${#KEY}" = 40 ] || { echo "release_reproduce: --key must be a full fingerprint (40 hex digits), not '$KEY'" >&2; return 2; }
    case "$WFKEY" in *[!0-9A-F]*) echo "release_reproduce: --webflow-key must be a full fingerprint" >&2; return 2 ;; esac
    [ "${#WFKEY}" = 40 ] || { echo "release_reproduce: --webflow-key must be a full fingerprint (40 hex digits)" >&2; return 2; }
    if [ "$CHAIN_ONLY" = 1 ]; then
        REF=${1:?usage: release_reproduce.sh --verify-chain [options] <ref>}
        REF=${REF#refs/tags/}
        C=$(git rev-parse --verify -q "$REF^{commit}") || { echo "release_reproduce: FAIL - $REF names no commit in this clone" >&2; return 1; }
        load_exceptions "$C" || return 1
        if git rev-parse --verify -q "refs/tags/$REF" >/dev/null; then
            [ "$(git cat-file -t "refs/tags/$REF")" = tag ] || { echo "release_reproduce: FAIL - tag $REF is not annotated" >&2; return 1; }
            rc=0; out=$(verify_sig tag "refs/tags/$REF") || rc=$?
            sig_ok "$rc" "$out" || { echo "release_reproduce: FAIL - tag $REF: no valid signature by $KEY (git verify-tag exit $rc)" >&2; return 1; }
            echo "release_reproduce: tag $REF signature valid (key $KEY)"
        fi
        verify_chain "${SINCE:-$KEEL_SIGNED_BASE}" "$C" || return 1
        [ "$RECHECK" = 0 ] || recheck_exceptions "${SINCE:-$KEEL_SIGNED_BASE}" "$C"
        return
    fi
    REF=${1:?usage: release_reproduce.sh [options] <ref> <archive.tar.gz> [<manifest.sha256>]}
    REF=${REF#refs/tags/}
    ARCHIVE=${2:?usage: release_reproduce.sh [options] <ref> <archive.tar.gz> [<manifest.sha256>]}
    MANIFEST=${3:-${ARCHIVE%.tar.gz}.sha256}
    fail() { echo "release_reproduce: FAIL - $1" >&2; return 1; }

    # 1. The ref, the tag and the version.
    C=$(git rev-parse --verify -q "$REF^{commit}") || { fail "$REF names no commit in this clone (fetch the tag first)"; return 1; }
    V=$(git show "$C:VERSION" 2>/dev/null) || { fail "$C has no VERSION file"; return 1; }
    NAME="keel-$V"
    ISTAG=0
    if git rev-parse --verify -q "refs/tags/$REF" >/dev/null; then
        ISTAG=1
        [ "$(git cat-file -t "refs/tags/$REF")" = tag ] || { fail "tag $REF is not annotated"; return 1; }
        [ "$REF" = "v$V" ] || { fail "tag $REF does not match the commit's VERSION $V"; return 1; }
        msg=$(git cat-file -p "refs/tags/$REF" | sed -n '/^$/,$p' | sed -n '2p')
        [ "$msg" = "Keel $V" ] || { fail "tag message is '$msg', expected 'Keel $V'"; return 1; }
    fi
    echo "release_reproduce: $REF -> commit $C tree $(git rev-parse "$C^{tree}") VERSION $V"

    # An explicit --since must name a commit and leave a non-empty range, also without signatures.
    if [ -n "$SINCE" ]; then
        git rev-parse --verify -q "$SINCE^{commit}" >/dev/null || { fail "--since $SINCE names no commit in this clone"; return 1; }
        [ -n "$(git rev-list "$SINCE..$C")" ] || { fail "--since $SINCE leaves an empty range: $C is $SINCE or one of its ancestors"; return 1; }
    fi

    # 2. Signatures.
    load_exceptions "$C" || return 1
    if [ "$NOSIG" = 1 ]; then
        echo "release_reproduce: signatures NOT checked (--no-signature)"
    else
        if [ "$ISTAG" = 1 ]; then
            rc=0; out=$(verify_sig tag "refs/tags/$REF") || rc=$?
            sig_ok "$rc" "$out" || { fail "tag $REF: no valid signature by $KEY (git verify-tag exit $rc)"; return 1; }
            echo "release_reproduce: tag $REF signature valid (key $KEY)"
        fi
        rc=0; out=$(verify_sig commit "$C") || rc=$?
        sig_ok "$rc" "$out" || { fail "commit $C: no valid signature by $KEY (git verify-commit exit $rc)"; return 1; }
        verify_chain "${SINCE:-$KEEL_SIGNED_BASE}" "$C" || return 1
        [ "$RECHECK" = 0 ] || recheck_exceptions "${SINCE:-$KEEL_SIGNED_BASE}" "$C" || return 1
    fi

    # 3. Checksum manifest.
    [ -f "$ARCHIVE" ] || { fail "archive $ARCHIVE not found"; return 1; }
    [ -f "$MANIFEST" ] || { fail "manifest $MANIFEST not found"; return 1; }
    [ "$(basename "$ARCHIVE")" = "$NAME.tar.gz" ] || { fail "archive is named $(basename "$ARCHIVE"), expected $NAME.tar.gz"; return 1; }
    [ "$(grep -c . "$MANIFEST")" = 1 ] || { fail "manifest must hold exactly one line"; return 1; }
    want=$(cut -d' ' -f1 < "$MANIFEST")
    grep -q "^[0-9a-f]\{64\}  $NAME.tar.gz\$" "$MANIFEST" || { fail "manifest does not name $NAME.tar.gz in '<sha256>  <file>' form"; return 1; }
    got=$(sha256_hash "$ARCHIVE")
    [ "$got" = "$want" ] || { fail "SHA-256 $got does not match the manifest's $want"; return 1; }
    echo "release_reproduce: SHA-256 $got matches the manifest"

    # 4. gzip header: magic, deflate, no FNAME flag, MTIME 0.
    hdr=$(od -An -tu1 -N8 "$ARCHIVE" | tr -s ' \n' ' ' | sed 's/^ //; s/ $//')
    # shellcheck disable=SC2086 # the eight byte values are split on purpose
    set -- $hdr
    [ "$#" = 8 ] && [ "$1" = 31 ] && [ "$2" = 139 ] && [ "$3" = 8 ] || { fail "not a deflate gzip file"; return 1; }
    [ $(( $4 & 8 )) = 0 ] || { fail "gzip header carries a file name (not built with gzip -n)"; return 1; }
    [ "$5$6$7$8" = 0000 ] || { fail "gzip header carries a timestamp (not built with gzip -n)"; return 1; }
    echo "release_reproduce: gzip header carries no name and no timestamp"

    # 5. Reproduce the tar stream from the commit and compare.
    w=$(mk)
    gzip -dc < "$ARCHIVE" > "$w/published.tar" || { fail "archive does not decompress"; return 1; }
    git archive --format=tar --prefix="$NAME/" "$C" > "$w/reproduced.tar"
    if ! cmp -s "$w/published.tar" "$w/reproduced.tar"; then
        fail "the archive's contents are not git archive of $C (first difference: $(cmp "$w/published.tar" "$w/reproduced.tar" 2>&1 | head -1))"
        return 1
    fi
    echo "release_reproduce: decompressed archive is byte-identical to git archive of $C ($(wc -c < "$w/reproduced.tar" | tr -d ' ') bytes)"

    # 6. The archived VERSION.
    tv=$(tar -xOf "$w/published.tar" "$NAME/VERSION" 2>/dev/null) || { fail "archive has no $NAME/VERSION"; return 1; }
    [ "$tv" = "$V" ] || { fail "archived VERSION is '$tv', expected $V"; return 1; }
    echo "release_reproduce: archived VERSION is $V"

    # 7. Compressed bytes.
    gzip -n -9 < "$w/reproduced.tar" > "$w/reproduced.tar.gz"
    gz=$(gzip --version 2>&1 | head -1)
    if cmp -s "$w/reproduced.tar.gz" "$ARCHIVE"; then
        echo "release_reproduce: compressed archive byte-identical with local gzip -n -9 ($gz)"
    elif [ "$STRICTGZ" = 1 ]; then
        fail "compressed bytes differ from local gzip -n -9 ($gz); the tar stream matched"
        return 1
    else
        echo "release_reproduce: compressed bytes differ from local gzip -n -9 ($gz); the tar stream, which is what the commit determines, matched"
    fi
    echo "release_reproduce: OK - $NAME.tar.gz reproduces from $C"
}

selftest() {
    # Negative canaries against an archive built here from HEAD (no tag, no signature needed): the
    # good archive passes, and each corruption is detected.
    st=$(mk)
    V=$(git show HEAD:VERSION); NAME="keel-$V"
    mkdir -p "$st/good"
    sh tools/release_build.sh "$st/good" HEAD >/dev/null 2>&1 || { echo "release_reproduce selftest: FAIL - release_build.sh"; return 1; }
    [ -f "$st/good/$NAME.tar.gz" ] || { echo "release_reproduce selftest: FAIL - no archive built (VERSION of the working tree differs from HEAD?)"; return 1; }
    expect_ok() { if reproduce "$@" >"$st/log" 2>&1; then :; else echo "release_reproduce selftest: FAIL - good archive rejected:"; cat "$st/log"; return 1; fi; }
    expect_fail() { what=$1; shift; if reproduce "$@" >"$st/log" 2>&1; then echo "release_reproduce selftest: FAIL - $what not detected"; return 1; fi; }
    variant() { mkdir -p "$st/$1"; cp "$st/good/$NAME.tar.gz" "$st/good/$NAME.sha256" "$st/$1/"; }
    remanifest() { ( cd "$st/$1" && h=$(sha256_hash "$NAME.tar.gz") && printf '%s  %s\n' "$h" "$NAME.tar.gz" > "$NAME.sha256" ); }

    expect_ok --no-signature HEAD "$st/good/$NAME.tar.gz" || return 1
    # checksum corruption
    variant badsum; printf '%064d  %s\n' 0 "$NAME.tar.gz" > "$st/badsum/$NAME.sha256"
    expect_fail "checksum mismatch" --no-signature HEAD "$st/badsum/$NAME.tar.gz" || return 1
    # a different tar stream with a matching manifest: one extra file
    variant extra; sw=$(mk); git archive --format=tar --prefix="$NAME/" HEAD > "$sw/a.tar"
    mkdir -p "$sw/x/$NAME" && echo canary > "$sw/x/$NAME/CANARY" && ( cd "$sw/x" && tar -rf "$sw/a.tar" "$NAME/CANARY" 2>/dev/null )
    gzip -n -9 < "$sw/a.tar" > "$st/extra/$NAME.tar.gz"; remanifest extra
    expect_fail "an added file" --no-signature HEAD "$st/extra/$NAME.tar.gz" || return 1
    # one changed byte of file data, recompressed, with a matching manifest
    variant changed; gzip -dc < "$st/good/$NAME.tar.gz" > "$sw/c.tar"
    { head -c 10000 "$sw/c.tar"; printf '\001'; tail -c +10002 "$sw/c.tar"; } > "$sw/c2.tar"
    gzip -n -9 < "$sw/c2.tar" > "$st/changed/$NAME.tar.gz"; remanifest changed
    expect_fail "a changed byte" --no-signature HEAD "$st/changed/$NAME.tar.gz" || return 1
    # a gzip header with a timestamp
    variant stamped; gzip -dc < "$st/good/$NAME.tar.gz" > "$sw/s.tar"; touch "$sw/s.tar"
    gzip -9 -c "$sw/s.tar" > "$st/stamped/$NAME.tar.gz" 2>/dev/null; remanifest stamped
    expect_fail "a gzip timestamp" --no-signature HEAD "$st/stamped/$NAME.tar.gz" || return 1
    # a misnamed archive
    mkdir -p "$st/misnamed"; cp "$st/good/$NAME.tar.gz" "$st/misnamed/keel-0.0.0.tar.gz"
    ( cd "$st/misnamed" && printf '%s  %s\n' "$(sha256_hash keel-0.0.0.tar.gz)" keel-0.0.0.tar.gz > keel-0.0.0.sha256 )
    expect_fail "a misnamed archive" --no-signature HEAD "$st/misnamed/keel-0.0.0.tar.gz" || return 1
    # an unsigned commit when a signature is required (an impossible key, so this holds even when
    # HEAD is signed)
    expect_fail "a missing signature" --key 0000000000000000000000000000000000000000 HEAD "$st/good/$NAME.tar.gz" || return 1
    # a short key id instead of the full fingerprint
    expect_fail "a short key id" --key F0F8DBD206844EC1 HEAD "$st/good/$NAME.tar.gz" || return 1
    # the signed range: an empty range, and a --since that names no commit
    expect_fail "an empty --since range" --no-signature --since HEAD HEAD "$st/good/$NAME.tar.gz" || return 1
    expect_fail "a --since naming no commit" --no-signature --since no-such-ref-canary HEAD "$st/good/$NAME.tar.gz" || return 1
    expect_fail "a ref naming no commit" --no-signature no-such-ref-canary "$st/good/$NAME.tar.gz" || return 1

    # Signatures through the verify_sig seam, which reads canned status lines (no real key could
    # produce a BADSIG beside a VALIDSIG, or sign as another key on demand).
    FAKE=$(mk)
    verify_sig() { f="$FAKE/$(printf '%s' "$2" | tr '/' '_')"; [ -f "$f" ] || return 1; tail -n +2 "$f"; return "$(head -1 "$f")"; }
    fake() { printf '%s\n%s\n' "$2" "$3" > "$FAKE/$(printf '%s' "$1" | tr '/' '_')"; }
    REL="[GNUPG:] VALIDSIG $KEEL_RELEASE_KEY 2026-12-13 0 0 4 0 1 10 00 $KEEL_RELEASE_KEY"
    WF="[GNUPG:] VALIDSIG $KEEL_WEBFLOW_KEY 2026-12-13 0 0 4 0 1 8 00 $KEEL_WEBFLOW_KEY"
    OTHER="[GNUPG:] VALIDSIG AAAA1DD7D59720F49CEC8E34F0F8DBD206844EC1 2026-12-13 0 0 4 0 1 10 00 AAAA1DD7D59720F49CEC8E34F0F8DBD206844EC1"
    KEY=$KEEL_RELEASE_KEY; WFKEY=$KEEL_WEBFLOW_KEY

    # A private repository (nothing is written to this clone): base B, then n1 and n2 on the main
    # line, s1 on a side line, and M merging n2 and s1.
    R=$(mk)
    g() { git -C "$R" -c user.name=canary -c user.email=canary@invalid -c commit.gpgsign=false -c tag.gpgSign=false -c tag.forceSignAnnotated=false -c core.hooksPath=/dev/null "$@"; }
    g init -q && g commit -q --allow-empty -m B && B=$(g rev-parse HEAD)
    g commit -q --allow-empty -m n1 && n1=$(g rev-parse HEAD)
    g commit -q --allow-empty -m n2 && n2=$(g rev-parse HEAD)
    g checkout -q -b side "$B" && g commit -q --allow-empty -m s1 && s1=$(g rev-parse HEAD)
    g checkout -q - && g merge -q --no-ff --no-edit -m M side && M=$(g rev-parse HEAD)
    Mt0=$(g rev-parse "$M^{tree}")
    chain() { ( cd "$R" && verify_chain "$@" ) > "$st/log" 2>&1; }
    good() { fake "$n1" 0 "$REL"; fake "$n2" 0 "$REL"; fake "$s1" 0 "$REL"; fake "$M" 0 "$WF"; }
    expect_chain_ok() { if ! chain "$B" "$M"; then echo "release_reproduce selftest: FAIL - $1 rejected:"; cat "$st/log"; return 1; fi; }
    expect_chain_fail() { if chain "$B" "$M"; then echo "release_reproduce selftest: FAIL - $1 not detected"; return 1; fi; }
    good; expect_chain_ok "a good chain (release-key commits, a web-flow merge)" || return 1
    grep -q "3 non-merge commits signed by the release key, 1 accepted web-flow merges, 0 accepted listed exceptions (0 signed-head tree-equal, 0 merge-tree, 0 maintainer-attested), 0 failures" "$st/log" || { echo "release_reproduce selftest: FAIL - good chain counts:"; cat "$st/log"; return 1; }
    good; fake "$n2" 1 "";               expect_chain_fail "an unsigned non-merge commit" || return 1
    good; fake "$n2" 0 "$OTHER";         expect_chain_fail "a non-merge commit signed by another key" || return 1
    good; fake "$n2" 0 "$WF";            expect_chain_fail "a non-merge commit signed by the web-flow key" || return 1
    # a web-flow merge with an unsigned parent: the parent fails, and the merge is refused too
    good; fake "$s1" 1 "";               expect_chain_fail "a web-flow merge with an unsigned parent" || return 1
    if ! grep -q "merge $M" "$st/log" || ! grep -q ", 2 failures" "$st/log"; then echo "release_reproduce selftest: FAIL - a web-flow merge over an unsigned parent was accepted:"; cat "$st/log"; return 1; fi
    good; fake "$M" 0 "$OTHER";          expect_chain_fail "a merge signed by an unknown key" || return 1
    good; fake "$M" 0 "$REL";            expect_chain_fail "a merge signed by the release key, not web-flow" || return 1
    for bad in "BADSIG F0F8DBD206844EC1 x" "ERRSIG F0F8DBD206844EC1 1 10 00 0 9" "EXPSIG F0F8DBD206844EC1 x" "EXPKEYSIG F0F8DBD206844EC1 x" "REVKEYSIG F0F8DBD206844EC1 x"; do
        good; fake "$n1" 0 "$REL
[GNUPG:] $bad"
        expect_chain_fail "VALIDSIG beside ${bad%% *}" || return 1
    done
    good; fake "$n1" 1 "$REL";           expect_chain_fail "a VALIDSIG with git's failure status" || return 1
    good; fake "$n1" 0 "[GNUPG:] GOODSIG F0F8DBD206844EC1 x"; expect_chain_fail "a GOODSIG without VALIDSIG" || return 1
    good; if chain "$M" "$M"; then echo "release_reproduce selftest: FAIL - an empty range not detected"; return 1; fi
    if chain no-such-ref-canary "$M"; then echo "release_reproduce selftest: FAIL - a base naming no commit not detected"; return 1; fi
    # The exception list: W, a web-flow-signed non-merge commit after M, with a content change.
    printf 'x\n' > "$R/f" && g add f && g commit -q -m W && W=$(g rev-parse HEAD)
    Wt=$(g rev-parse "$W^{tree}"); Wpid=$(g diff "$M" "$W" | git patch-id --stable | cut -d' ' -f1)
    EXC=$(mk)/exceptions.tsv
    exc() { printf '# test list\nmain_sha\tpr\tbasis\tpr_head_sha\thead_signer_fingerprint\ttree_sha\ttree_equal\tsquash_parent\tpatch_id\tnote\n%s\t1\t%s\t-\t-\t%s\t-\t%s\t%s\t-\n' "$W" "$1" "$2" "$3" "$4" > "$EXC"; }
    chainw() { ( cd "$R" && verify_chain "$B" "$W" ) > "$st/log" 2>&1; }
    xok() { if ! chainw; then echo "release_reproduce selftest: FAIL - $1 rejected:"; cat "$st/log"; return 1; fi; }
    xfail() { if chainw; then echo "release_reproduce selftest: FAIL - $1 not detected"; return 1; fi; }
    good; fake "$W" 0 "$WF"
    exc "signed-head, tree-equal" "$Wt" - -;    xok "a listed signed-head exception" || return 1
    grep -q "1 accepted listed exceptions (1 signed-head tree-equal, 0 merge-tree, 0 maintainer-attested), 0 failures" "$st/log" || { echo "release_reproduce selftest: FAIL - exception counts:"; cat "$st/log"; return 1; }
    exc "signed-head, tree-equal" "$Mt0" - -;   xfail "a listed commit whose tree changed" || return 1
    exc "unsigned-at-merge, content-checked, maintainer-attested" "$Wt" - -; xok "a listed attested exception" || return 1
    exc "unsigned-at-merge, content-checked, maintainer-attested" "$Mt0" - -; xfail "an attested exception whose tree changed" || return 1
    exc merge-tree "$Wt" "$M" "$Wpid";          xok "a listed merge-tree exception" || return 1
    exc merge-tree "$Wt" "$M" 0000000000000000000000000000000000000000; xfail "a merge-tree exception whose patch-id differs" || return 1
    exc merge-tree "$Wt" "$n1" "$Wpid";         xfail "a merge-tree exception whose parent differs" || return 1
    exc "no such basis" "$Wt" - -;              xfail "an exception with an unknown basis" || return 1
    : > "$EXC";                                 xfail "an unlisted web-flow-signed non-merge commit" || return 1
    exc "signed-head, tree-equal" "$Wt" - -; fake "$W" 0 "$OTHER"; xfail "a listed commit signed by another key" || return 1
    fake "$W" 1 "";                             xfail "a listed commit that is unsigned" || return 1
    EXC=""

    # An evil web-flow merge: M's parents, plus a file the merge does not produce.
    g checkout -q --detach "$n2" && g merge -q --no-ff --no-commit side && printf 'evil\n' > "$R/evil" && g add evil && g commit -q -m M2 && M2=$(g rev-parse HEAD)
    good; fake "$M2" 0 "$WF"
    if ( cd "$R" && verify_chain "$B" "$M2" ) > "$st/log" 2>&1; then echo "release_reproduce selftest: FAIL - a web-flow merge with an extra file not detected"; return 1; fi
    grep -q "not the clean merge of its parents" "$st/log" || { echo "release_reproduce selftest: FAIL - the evil merge failed for another reason:"; cat "$st/log"; return 1; }

    # Chain mode with a tag: its signature is checked, also when the ref is spelled refs/tags/<tag>.
    g tag --no-sign -a vT -m "Keel T" "$W" && good && fake "$W" 0 "$WF"
    EXCF=$(mk)/x.tsv; EXC=$EXCF; exc "signed-head, tree-equal" "$Wt" - -
    chaintag() { ( cd "$R" && reproduce --verify-chain --exceptions "$EXCF" --since "$B" "$1" ) > "$st/log" 2>&1; }
    fake refs/tags/vT 0 "$REL"
    if ! chaintag vT; then echo "release_reproduce selftest: FAIL - a validly signed tag rejected in chain mode:"; cat "$st/log"; return 1; fi
    fake refs/tags/vT 1 ""
    if chaintag vT; then echo "release_reproduce selftest: FAIL - an unsigned tag not detected in chain mode"; return 1; fi
    if chaintag refs/tags/vT; then echo "release_reproduce selftest: FAIL - an unsigned tag spelled refs/tags/vT not detected"; return 1; fi
    fake refs/tags/vT 0 "$OTHER"
    if chaintag refs/tags/vT; then echo "release_reproduce selftest: FAIL - a tag signed by another key spelled refs/tags/vT not detected"; return 1; fi
    KEY=$KEEL_RELEASE_KEY; WFKEY=$KEEL_WEBFLOW_KEY; EXC=""

    # a merge parent that is the base meets the rule: base n2 leaves s1 and M, M's first parent is n2
    good; if ! chain "$n2" "$M"; then echo "release_reproduce selftest: FAIL - a merge whose parent is below the base rejected:"; cat "$st/log"; return 1; fi
    # sig_ok with a short key id never accepts
    sig_ok 0 "$REL" F0F8DBD206844EC1 && { echo "release_reproduce selftest: FAIL - a short key id accepted"; return 1; }

    # In this clone, a commit ref with --since runs the rule (when HEAD has a parent here)
    sha=$(git rev-parse HEAD)
    if par=$(git rev-parse --verify -q "HEAD^1^{commit}"); then
        fake "$sha" 0 "$REL"
        expect_ok --since "$par" "$sha" "$st/good/$NAME.tar.gz" || return 1
        fake "$sha" 1 ""
        expect_fail "an unsigned commit ref with --since" --since "$par" "$sha" "$st/good/$NAME.tar.gz" || return 1
        rangenote=", commit ref with --since"
    else
        rangenote=" (commit ref canary skipped: shallow clone)"
    fi

    echo "release_reproduce selftest: OK (checksum, added file, changed byte, gzip header, name, signature, short key id, other key, empty range, bad --since, bad ref$rangenote; chain: good chain, unsigned commit, other key, web-flow-signed non-merge, web-flow merge with an unsigned parent, merge by an unknown key, merge by the release key, BADSIG/ERRSIG/EXPSIG/EXPKEYSIG/REVKEYSIG beside VALIDSIG, git failure status, GOODSIG alone, empty range, bad base; exceptions: signed-head pass, attested pass, merge-tree pass, changed tree, attested changed tree, merge-tree patch-id and parent mismatch, unknown basis, unlisted web-flow commit, listed commit by another key or unsigned; a web-flow merge with an extra file; chain-mode tag signature, also as refs/tags/<tag>: all detected)"
}

case "${1:-}" in
    --selftest) selftest ;;
    ''|-h|--help) sed -n '2,37p' "$0" | sed 's/^# \{0,1\}//'; exit 2 ;;
    *) reproduce "$@" ;;
esac
