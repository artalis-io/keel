#!/bin/sh
# tools/check_symbol_namespace.sh: the exported-symbol namespace gate (check-symbol-namespace).
#
# Every exported (defined, global) kl_ symbol of the given archive(s) must be one of:
#   1. public application API: DECLARED (or defined) as a function in the code of a supported public
#      header (include/keel/*.h, and the headers the integrations install: integrations/*/*/keel_*.h,
#      integrations/codec/miniz/*.h): a top-level statement where the name is followed by '(' outside
#      any parenthesis, so a parameter or a struct member name does not count. Comments, string
#      literals, macro bodies and dead blocks do not count. Dead blocks: #if 0, #if (0), and #ifdef X or
#      #if defined(X) where X is never defined (not reserved, and no #define, -D or /D in the tree).
#      Residual (documented, not handled): other always-false conditions (arithmetic, a macro defined
#      to 0, a reserved or compiler-predefined name the build never sets) are treated as live, so a
#      declaration hidden that way still counts as public;
#   2. a supported porting interface: a row of tools/data/porting_interface.tsv;
#   3. private implementation: named kl_internal_*.
# A kl_internal_ identifier in public-header code fails. A porting-interface row fails when:
#   - a field is missing, the role is not define / override / "define, override", or the
#     compatibility field differs from the pinned text below;
#   - an evidence file does not exist, is CHANGELOG.md, is under tools/data/, docs/archive/ or
#     docs/reviews/ (historical records), or is a private src/ header that declares the symbol (a
#     declaration is not documentation);
#   - an evidence file mentions neither the symbol nor a kl_ glob covering it (a glob needs a stem
#     after kl_: kl_* covers nothing), or a path#term whose term
#     contains neither the symbol nor a covering glob, or whose file lacks the term;
#   - no evidence file is under docs/ or an integration README (integrations/**/README*), and the
#     symbol is not in an allowed undefined family of tests/freestanding_symbol_gate.sh;
#   - it is stale: neither the archives nor the CODE of a source under src/ names it, no private header
#     under src/ declares it in code, a public header declares it, or it is named kl_internal_.
# The inventory is the only exception list.
#
# Usage: check_symbol_namespace.sh <archive>...      (run from the repository root)
#        check_symbol_namespace.sh --selftest        negative and positive controls on a scratch tree
# Environment: NM (default nm), CC (selftest only, default cc), SYMNS_ROOT (default: the repository).
set -eu

SELF=$0
ROOT=${SYMNS_ROOT:-$(cd "$(dirname "$0")/.." && pwd)}
NM=${NM:-nm}
COMPAT='stable within 4.x; incompatible changes only in the next major release; additions announced in the CHANGELOG'

check() {
    [ $# -ge 1 ] || { echo "check-symbol-namespace: usage: $SELF <archive>..."; exit 2; }
    for a in "$@"; do [ -f "$a" ] || { echo "check-symbol-namespace: no archive $a"; exit 2; }; done
    t=$(mktemp -d "${TMPDIR:-/tmp}/symns.XXXXXX")
    # Defined globals and referenced (undefined) names; '_' stripped (Mach-O), MinGW .refptr stubs skipped.
    for a in "$@"; do "$NM" "$a" 2>/dev/null; done | awk '
        NF >= 3 && $2 ~ /^[A-TV-Z]$/ { print "D " $3 }
        NF >= 2 && ($1 == "U" || $2 == "U") { print "U " $NF }' |
        sed 's/ _/ /' | grep -E '^[DU] kl_' | LC_ALL=C sort -u > "$t/syms" || true
    [ -n "$(awk '$1 == "D"' "$t/syms")" ] || { echo "check-symbol-namespace: no exported kl_ symbol in $*"; rm -rf "$t"; exit 2; }
    rc=0
    ( cd "$ROOT" && SYMNS_COMPAT="$COMPAT" perl - "$t/syms" ) <<'PERL' || rc=$?
use strict; use warnings;
my $syms = shift;
my $compat = $ENV{SYMNS_COMPAT};
sub slurp { my $f = shift; open my $h, '<', $f or return undef; local $/; my $s = <$h>; close $h; $s }
# C code with comments and string/char literals blanked (newlines kept).
sub code_of {
    my $s = shift;
    $s =~ s{ (/\*.*?\*/) | (//[^\n]*) | ("(?:\\.|[^"\\\n])*") | ('(?:\\.|[^'\\\n])*') | ([^/"']+|.) }
           { defined $5 ? $5 : do { my $m = $+; (my $n = $m) =~ s/[^\n]//g; $n } }gsex;
    $s =~ s/\\\n/ \x01/g;                               # join continuation lines, remember them
    my (@out, @stack); my $live = 1;
    for my $l (split /\n/, $s, -1) {
        if ($l =~ /^\s*#\s*(if|ifdef|ifndef)\b(.*)$/) {
            my ($kw, $cond) = ($1, $2); my $zero = 0;
            if ($kw eq 'if') {
                $zero = 1 if $cond =~ /^\s*\(*\s*0\s*\)*\s*$/;
                $zero = 1 if $cond =~ /^\s*defined\s*\(?\s*([A-Za-z]\w*)\s*\)?\s*$/ && never_defined($1);
            } elsif ($kw eq 'ifdef') {
                $zero = 1 if $cond =~ /^\s*([A-Za-z]\w*)\s*$/ && never_defined($1);
            }
            push @stack, [$live, $zero]; $live = $live && !$zero; push @out, ''; next;
        }
        if ($l =~ /^\s*#\s*(else|elif)\b/ && @stack) {
            my ($outer) = @{$stack[-1]}; $live = $outer; $stack[-1][1] = 0; push @out, ''; next;
        }
        if ($l =~ /^\s*#\s*endif\b/ && @stack) { ($live) = @{pop @stack}; push @out, ''; next }
        push @out, $live ? $l : '';
    }
    return join "\n", @out;
}
# A macro is never defined when its name is not reserved (no leading underscore: compiler and
# platform macros stay possible) and no #define, -D or /D flag anywhere in the tree names it.
my %KNOWN; my $known_done = 0;
sub never_defined {
    my $m = shift;
    return 0 if $m =~ /^_/;
    unless ($known_done) {
        $known_done = 1;
        require File::Find;
        File::Find::find({ no_chdir => 1, wanted => sub {
            if (-d $_) { no warnings "once"; $File::Find::prune = 1 if m{/(?:\.git|build[^/]*|dist|node_modules)$}; return }
            return unless m{(?:\.(?:c|h|mk|sh|yml|yaml|in|pl|py|bat|ps1)|/Makefile[^/]*)$};
            my $t = slurp($_); return unless defined $t;
            $KNOWN{$1} = 1 while $t =~ /^\s*#\s*define\s+([A-Za-z_]\w*)/mg;
            $KNOWN{$1} = 1 while $t =~ /(?:^|[\s"'=(])[-\/]D\s*([A-Za-z_]\w*)/mg;
        } }, '.');
    }
    return !$KNOWN{$m};
}
# The kl_ names DECLARED (or defined) as functions in header code: a top-level statement (not inside
# a struct, union, enum or function body; extern "C" blocks are transparent), not a typedef, in which the name is directly followed by '(' outside any parenthesis
# (so a parameter or a member name never counts) and preceded by a type, attribute or '*' token.
sub decls {
    my $c = shift; my (@top, @stack); my ($depth, $buf) = (0, '');
    while ($c =~ /([{};])|([^{};]+)/g) {
        if (defined $2) { $buf .= $2 if $depth == 0; next }
        my $t = $1;
        if ($t eq '{') {
            if ($depth == 0 && $buf =~ /\bextern\s*$/) { push @stack, 1; $buf = ''; next }
            if ($depth == 0) { push @top, $buf; $buf = '' }
            push @stack, 0; $depth++; next;
        }
        if ($t eq '}') { my $tr = pop(@stack) // 0; $depth-- if !$tr && $depth > 0; $buf = '' if $depth == 0; next }
        if ($depth == 0) { push @top, $buf; $buf = '' }
    }
    my %d;
    for my $st (@top) {
        next if $st =~ /\btypedef\b/;   # a function-pointer declarator (*kl_x)(...) fails the depth test below
        while ($st =~ /\b(kl_[A-Za-z0-9_]+)\s*\(/g) {
            my ($n, $pos) = ($1, $-[0]);
            my $before = substr($st, 0, $pos);
            next if ($before =~ tr/(//) != ($before =~ tr/)//);
            next unless $before =~ /[A-Za-z0-9_*]\s*$/;
            $d{$n} = 1;
        }
    }
    return keys %d;
}
sub no_macros { my $c = shift; $c =~ s/^\s*#\s*define\b[^\n]*//mg; $c }
sub idents { my $c = shift; my %s; $s{$1} = 1 while $c =~ /\b(kl_[A-Za-z0-9_]+)\b/g; \%s }
sub files { my @f; for my $g (@_) { push @f, grep { -f } glob($g) } @f }

my (%def, %ref);
open my $sh, '<', $syms or die; while (<$sh>) { my ($k, $n) = split; $ref{$n} = 1; $def{$n} = 1 if $k eq 'D' } close $sh;

my $bad = 0;
my (%pub, %privdecl, %srccode);
for my $f (files('include/keel/*.h', 'integrations/*/*/keel_*.h', 'integrations/codec/miniz/*.h')) {
    my $c = code_of(slurp($f));
    for my $i (keys %{ idents($c) }) {
        if ($i =~ /^kl_internal_/) { print "check-symbol-namespace: PUBLIC HEADER $f names the private symbol $i in code\n"; $bad = 1 }
    }
    $pub{$_} = 1 for decls(no_macros($c));
}
my %hdr_names;   # private header -> its code identifiers
for my $f (files('src/*.h', 'src/protocols/*/*.h')) { my $i = idents(code_of(slurp($f))); $hdr_names{$f} = $i; $privdecl{$_} = 1 for keys %$i }
for my $f (files('src/*.c', 'src/protocols/*/*.c')) { $srccode{$_} = 1 for keys %{ idents(code_of(slurp($f))) } }

# The allowed undefined families of the freestanding symbol gate (its whitelisted() kl_ case patterns).
my @fam;
if (defined(my $g = slurp('tests/freestanding_symbol_gate.sh'))) {
    while ($g =~ /^\s*(kl_[A-Za-z0-9_*|]+)\)\s*return 0/mg) {
        for my $p (split /\|/, $1) { next if $p !~ /^kl_[A-Za-z0-9]/; (my $r = quotemeta $p) =~ s/\\\*/[A-Za-z0-9_]*/g; push @fam, qr/^$r$/ }
    }
}
sub glob_covers { # does text contain $sym or a kl_ glob covering it?
    my ($text, $sym) = @_;
    return 1 if $text =~ /\b\Q$sym\E\b/;
    while ($text =~ /\b(kl_[A-Za-z0-9][A-Za-z0-9_]*)\*([A-Za-z0-9_]*)/g) {   # a glob needs a stem after kl_
        my ($p, $q) = ($1, $2);
        return 1 if index($sym, $p) == 0 && length($sym) >= length($p) + length($q) && substr($sym, length $p) =~ /\Q$q\E$/;
    }
    return 0;
}

my $inv = 'tools/data/porting_interface.tsv';
my $it = slurp($inv); defined $it or do { print "check-symbol-namespace: missing $inv\n"; exit 2 };
my %port;
for my $line (split /\n/, $it) {
    next if $line =~ /^#/ || $line !~ /\S/;
    my @f = split /\t/, $line, -1;
    my ($sym, $role, $ev, $why, $cmp) = @f;
    my $id = defined $sym && length $sym ? $sym : '?';
    if (@f != 5 || grep { !defined || !length } ($sym, $role, $ev, $why, $cmp)) {
        print "check-symbol-namespace: UNDOCUMENTED porting interface '$id': every row needs symbol, role, evidence, justification, compatibility (5 tab-separated fields)\n";
        $bad = 1; next;
    }
    if ($port{$sym}++) { print "check-symbol-namespace: duplicate porting interface row $sym\n"; $bad = 1 }
    if ($sym !~ /^kl_[A-Za-z0-9_]+$/ || $sym =~ /^kl_internal_/) { print "check-symbol-namespace: porting interface '$sym' must be a kl_ name outside kl_internal_\n"; $bad = 1 }
    if ($role !~ /^(define|override|define, override)$/) { print "check-symbol-namespace: porting interface '$sym': role '$role' is not define, override or \"define, override\"\n"; $bad = 1 }
    if ($cmp ne $compat) { print "check-symbol-namespace: porting interface '$sym': compatibility must read exactly: $compat\n"; $bad = 1 }
    my $documented = (grep { $sym =~ $_ } @fam) ? 1 : 0;
    for my $r (split /;/, $ev) {
        my ($path, $term) = $r =~ /^([^#]*)(?:#(.*))?$/;
        if ($path eq 'CHANGELOG.md' || $path =~ m{^tools/data/} || $path =~ m{^docs/(?:archive|reviews)/} || ($hdr_names{$path} && $hdr_names{$path}{$sym})) {
            print "check-symbol-namespace: UNDOCUMENTED porting interface '$sym': $path is not evidence (the CHANGELOG, the inventories, the historical docs/archive and docs/reviews records and the declaring private header do not document it)\n"; $bad = 1; next;
        }
        my $text = slurp($path);
        unless (defined $text) { print "check-symbol-namespace: UNDOCUMENTED porting interface '$sym': evidence $path does not exist\n"; $bad = 1; next }
        if (defined $term) {
            if (!glob_covers($term, $sym)) { print "check-symbol-namespace: UNDOCUMENTED porting interface '$sym': the term '$term' names neither it nor a glob covering it\n"; $bad = 1; next }
            if (index($text, $term) < 0) { print "check-symbol-namespace: UNDOCUMENTED porting interface '$sym': $path does not contain '$term'\n"; $bad = 1; next }
        } elsif (!glob_covers($text, $sym)) {
            print "check-symbol-namespace: UNDOCUMENTED porting interface '$sym': $path mentions neither it nor a glob covering it\n"; $bad = 1; next;
        }
        $documented = 1 if $path =~ m{^docs/} || $path =~ m{^integrations/(?:.*/)?README[^/]*$};
    }
    if (!$documented) { print "check-symbol-namespace: UNDOCUMENTED porting interface '$sym': no evidence under docs/ or in an integration README, and not an allowed undefined family of tests/freestanding_symbol_gate.sh\n"; $bad = 1 }
    if (!$ref{$sym} && !$srccode{$sym}) { print "check-symbol-namespace: STALE porting interface '$sym': neither the archive nor the code of any source under src/ names it\n"; $bad = 1 }
    if (!$privdecl{$sym}) { print "check-symbol-namespace: STALE porting interface '$sym': no private header under src/ declares it\n"; $bad = 1 }
    if ($pub{$sym}) { print "check-symbol-namespace: STALE porting interface '$sym': a public header declares it (it is public API)\n"; $bad = 1 }
}
my @leak = sort grep { !/^kl_internal_/ && !$pub{$_} && !$port{$_} } keys %def;
for my $s (@leak) { print "check-symbol-namespace: UNDECLARED EXPORT $s: not in public-header code, not kl_internal_, not a porting interface\n" }
if (@leak) { print "  (a private cross-file symbol is named kl_internal_<name>; a file-local one is static)\n"; $bad = 1 }
if ($bad) { print "check-symbol-namespace: FAILED\n"; exit 1 }
my $nint = grep { /^kl_internal_/ } keys %def;
printf "check-symbol-namespace: OK (%d exported kl_ symbols: %d kl_internal_, %d porting interfaces listed, the rest declared in public headers)\n",
    scalar(keys %def), $nint, scalar(keys %port);
PERL
    rm -rf "$t"
    return $rc
}

selftest() {
    s=$(mktemp -d "${TMPDIR:-/tmp}/symns_selftest.XXXXXX")
    CC=${CC:-cc}
    fail=0
    mkdir -p "$s/include/keel" "$s/src" "$s/tools/data" "$s/docs" "$s/tests" "$s/integrations/x/y"
    printf '#ifndef P_H\n#define P_H\n/* kl_leak is mentioned in a comment only, which must not count */\nint kl_pub(void);\n#endif\n' > "$s/include/keel/p.h"
    printf 'int kl_port(void);\nint kl_internal_x(void);\nint kl_gone(void);\nint kl_leak(void);\nint kl_cfgonly(void);\nint kl_fam_a(void);\n' > "$s/src/priv.h"
    printf 'int kl_cfgonly(void) { return 6; }\n' > "$s/src/cfg.c"
    printf '/* kl_gone is only mentioned here */\nint unrelated_src(void) { return 0; }\n' > "$s/src/comment.c"
    printf 'A port must define kl_port.\n' > "$s/docs/port.md"
    printf 'whitelisted() {\n  case "$s" in\n    kl_fam_*|kl_other) return 0 ;;\n  esac\n}\n' > "$s/tests/freestanding_symbol_gate.sh"
    printf 'This integration defines kl_port and kl_cfgonly.\n' > "$s/integrations/x/y/README.md"
    printf 'int kl_pub(void) { return 1; }\nint kl_internal_x(void) { return 2; }\nint kl_port(void) { return 3; }\nint kl_fam_a(void) { return 7; }\nstatic int kl_local(void) { return 4; }\nint use_local(void) { return kl_local(); }\n' > "$s/a.c"
    printf 'int kl_leak(void) { return 5; }\n' > "$s/b.c"
    "$CC" -c -o "$s/a.o" "$s/a.c" && "$CC" -c -o "$s/b.o" "$s/b.c" ||
        { echo "check-symbol-namespace: SELF-TEST could not compile with $CC"; rm -rf "$s"; exit 1; }
    ar rc "$s/good.a" "$s/a.o" && ar rc "$s/leak.a" "$s/a.o" "$s/b.o"
    C=$COMPAT
    row() { printf '%s\t%s\t%s\t%s\t%s\n' "$@"; }
    base() { row kl_port define 'docs/port.md' 'a test port hook' "$C"; row kl_fam_a define 'tests/freestanding_symbol_gate.sh' 'a family hook' "$C"; }
    expect() { # description, want (0 pass / 1 fail), archive
        d=$1; w=$2; a=$3
        if SYMNS_ROOT="$s" sh "$SELF" "$a" > "$s/out" 2>&1; then g=0; else g=1; fi
        if [ "$g" != "$w" ]; then echo "check-symbol-namespace: SELF-TEST FAILED: $d (got $g, want $w)"; sed 's/^/    /' "$s/out"; fail=1; fi
    }
    inv=$s/tools/data/porting_interface.tsv
    base > "$inv"
    expect "clean: public + kl_internal_ + documented porting interfaces (doc, freestanding family)" 0 "$s/good.a"
    expect "an accidentally exported internal function is rejected" 1 "$s/leak.a"
    grep -q 'UNDECLARED EXPORT kl_leak' "$s/out" || { echo "check-symbol-namespace: SELF-TEST FAILED: the leak was not named"; fail=1; }
    { row kl_port define 'docs/port.md' 'a test port hook' 'stable within 4.x'; row kl_fam_a define 'tests/freestanding_symbol_gate.sh' 'f' "$C"; } > "$inv"
    expect "a compatibility field other than the pinned text is rejected" 1 "$s/good.a"
    { row kl_port define 'docs/port.md' 'a test port hook' ''; row kl_fam_a define 'tests/freestanding_symbol_gate.sh' 'f' "$C"; } > "$inv"
    expect "an exception without its compatibility field is rejected" 1 "$s/good.a"
    printf 'A port must define something.\n' > "$s/docs/other.md"
    { row kl_port define 'docs/other.md' 'a test port hook' "$C"; row kl_fam_a define 'tests/freestanding_symbol_gate.sh' 'f' "$C"; } > "$inv"
    expect "an exception whose evidence does not document it is rejected" 1 "$s/good.a"
    { row kl_port define 'docs/missing.md' 'a test port hook' "$C"; row kl_fam_a define 'tests/freestanding_symbol_gate.sh' 'f' "$C"; } > "$inv"
    expect "an exception citing a missing file is rejected" 1 "$s/good.a"
    { row kl_port define 'src/priv.h' 'a test port hook' "$C"; row kl_fam_a define 'tests/freestanding_symbol_gate.sh' 'f' "$C"; } > "$inv"
    expect "evidence = the symbol's own declaring private header is rejected" 1 "$s/good.a"
    printf 'kl_port\n' > "$s/tools/data/notes.txt"
    { row kl_port define 'tools/data/notes.txt;docs/port.md' 'a test port hook' "$C"; row kl_fam_a define 'tests/freestanding_symbol_gate.sh' 'f' "$C"; } > "$inv"
    expect "evidence under tools/data/ is rejected" 1 "$s/good.a"
    printf 'mentions kl_port\n' > "$s/CHANGELOG.md"
    { row kl_port define 'CHANGELOG.md;docs/port.md' 'a test port hook' "$C"; row kl_fam_a define 'tests/freestanding_symbol_gate.sh' 'f' "$C"; } > "$inv"
    expect "evidence = the CHANGELOG is rejected" 1 "$s/good.a"
    { row kl_port define 'docs/other.md#something' 'a test port hook' "$C"; row kl_fam_a define 'tests/freestanding_symbol_gate.sh' 'f' "$C"; } > "$inv"
    expect "a #term unrelated to the symbol is rejected" 1 "$s/good.a"
    printf 'Ports define kl_po* hooks.\n' > "$s/docs/glob.md"
    { row kl_port define 'docs/glob.md;docs/glob.md#kl_po*' 'a test port hook' "$C"; row kl_fam_a define 'tests/freestanding_symbol_gate.sh' 'f' "$C"; } > "$inv"
    expect "a glob and a #term naming a covering glob are accepted" 0 "$s/good.a"
    printf 'An implementation note: kl_port.\n' > "$s/impl.c"
    { row kl_port define 'impl.c' 'a test port hook' "$C"; row kl_fam_a define 'tests/freestanding_symbol_gate.sh' 'f' "$C"; } > "$inv"
    expect "an exception with no doc, integration README or freestanding-family evidence is rejected" 1 "$s/good.a"
    { row kl_port define 'integrations/x/y/README.md' 'a test port hook' "$C"; row kl_fam_a define 'tests/freestanding_symbol_gate.sh' 'f' "$C"; } > "$inv"
    expect "an integration README is accepted as documentation" 0 "$s/good.a"
    { base; row kl_gone define 'docs/port.md#kl_gone' 'gone' "$C"; } > "$inv"; printf 'kl_gone\n' >> "$s/docs/port.md"
    expect "a stale entry (not exported or referenced; only a comment in src/ names it) is rejected" 1 "$s/good.a"
    grep -q "STALE porting interface 'kl_gone'" "$s/out" || { echo "check-symbol-namespace: SELF-TEST FAILED: the stale entry was not named"; fail=1; }
    { base; row kl_cfgonly define 'integrations/x/y/README.md' 'built in another configuration' "$C"; } > "$inv"
    expect "a row this archive lacks but the code of a source under src/ still defines is current" 0 "$s/good.a"
    { base; row kl_pub define 'docs/port.md#kl_pub' 'public' "$C"; } > "$inv"; printf 'kl_pub\n' >> "$s/docs/port.md"
    expect "an entry for a public symbol is rejected" 1 "$s/good.a"
    base > "$inv"
    cp "$s/include/keel/p.h" "$s/p.h.orig"
    printf '#if 0\nint kl_leak(void);\n#endif\n' >> "$s/include/keel/p.h"
    expect "a declaration inside #if 0 in a public header does not make a symbol public" 1 "$s/leak.a"
    cp "$s/p.h.orig" "$s/include/keel/p.h"; printf '#define KL_LEAK() kl_leak()\n' >> "$s/include/keel/p.h"
    expect "a macro body in a public header does not make a symbol public" 1 "$s/leak.a"
    cp "$s/p.h.orig" "$s/include/keel/p.h"; printf '#if 0\n#else\nint kl_leak(void);\n#endif\n' >> "$s/include/keel/p.h"
    expect "the #else branch of #if 0 is code (positive control)" 0 "$s/leak.a"
    cp "$s/p.h.orig" "$s/include/keel/p.h"; printf '#if defined(_WIN32)\nvoid *kl_other(void);\n#else\nint kl_leak(void);\n#endif\n' >> "$s/include/keel/p.h"
    expect "the #else branch of a platform #if is code (positive control)" 0 "$s/leak.a"
    cp "$s/p.h.orig" "$s/include/keel/p.h"; printf 'static inline int kl_pub2(void) { return kl_internal_x(); }\n' >> "$s/include/keel/p.h"
    expect "a kl_internal_ identifier in public-header code is rejected" 1 "$s/good.a"
    cp "$s/p.h.orig" "$s/include/keel/p.h"; printf '/* see kl_internal_x */\n' >> "$s/include/keel/p.h"
    expect "a kl_internal_ name in a public-header comment is not code (positive control)" 0 "$s/good.a"
    cp "$s/p.h.orig" "$s/include/keel/p.h"; printf 'int kl_other_fn(int kl_leak);\n' >> "$s/include/keel/p.h"
    expect "a parameter name in a public header is not a declaration" 1 "$s/leak.a"
    cp "$s/p.h.orig" "$s/include/keel/p.h"; printf 'struct kl_s { int kl_leak; int (*kl_cb)(void); };\n' >> "$s/include/keel/p.h"
    expect "a struct member name in a public header is not a declaration" 1 "$s/leak.a"
    cp "$s/p.h.orig" "$s/include/keel/p.h"; printf '#ifdef KEEL_SELFTEST_NEVER_DEFINED\nint kl_leak(void);\n#endif\n' >> "$s/include/keel/p.h"
    expect "a declaration under #ifdef of a never-defined macro does not make a symbol public" 1 "$s/leak.a"
    cp "$s/p.h.orig" "$s/include/keel/p.h"; printf '#if defined(KEEL_SELFTEST_NEVER_DEFINED)\nint kl_leak(void);\n#endif\n' >> "$s/include/keel/p.h"
    expect "a declaration under #if defined() of a never-defined macro does not make a symbol public" 1 "$s/leak.a"
    cp "$s/p.h.orig" "$s/include/keel/p.h"; printf '#if (0)\nint kl_leak(void);\n#endif\n' >> "$s/include/keel/p.h"
    expect "a declaration under #if (0) does not make a symbol public" 1 "$s/leak.a"
    cp "$s/p.h.orig" "$s/include/keel/p.h"; printf '#ifdef _WIN32\nint kl_leak(void);\n#endif\n' >> "$s/include/keel/p.h"
    expect "a declaration under #ifdef of a reserved platform macro counts (positive control)" 0 "$s/leak.a"
    printf 'CFLAGS += -DKEEL_SELFTEST_SET\n' > "$s/Makefile"
    cp "$s/p.h.orig" "$s/include/keel/p.h"; printf '#ifdef KEEL_SELFTEST_SET\nint kl_leak(void);\n#endif\n' >> "$s/include/keel/p.h"
    expect "a declaration under #ifdef of a macro the build sets (-D) counts (positive control)" 0 "$s/leak.a"
    cp "$s/p.h.orig" "$s/include/keel/p.h"; printf 'extern "C" {\nKL_API int *kl_leak(void);\n}\n' >> "$s/include/keel/p.h"
    expect "a declaration inside extern \"C\" with an attribute and a pointer return counts (positive control)" 0 "$s/leak.a"
    cp "$s/p.h.orig" "$s/include/keel/p.h"; printf 'int kl_leak(int x,\n            int (*emit)(void *ctx, int n),\n            void *ctx);\n' >> "$s/include/keel/p.h"
    expect "a multi-line declaration with a function-pointer parameter counts (positive control)" 0 "$s/leak.a"
    cp "$s/p.h.orig" "$s/include/keel/p.h"
    printf 'Every kl_* name is a test.\n' > "$s/docs/universal.md"
    { row kl_port define 'docs/universal.md' 'a test port hook' "$C"; row kl_fam_a define 'tests/freestanding_symbol_gate.sh' 'f' "$C"; } > "$inv"
    expect "evidence whose only glob is the universal kl_* is rejected" 1 "$s/good.a"
    { row kl_port define 'docs/universal.md#kl_*' 'a test port hook' "$C"; row kl_fam_a define 'tests/freestanding_symbol_gate.sh' 'f' "$C"; } > "$inv"
    expect "a #term that is the universal kl_* glob is rejected" 1 "$s/good.a"
    mkdir -p "$s/docs/archive" "$s/docs/reviews"; printf 'kl_port\n' > "$s/docs/archive/old.md"; printf 'kl_port\n' > "$s/docs/reviews/old.md"
    { row kl_port define 'docs/archive/old.md' 'a test port hook' "$C"; row kl_fam_a define 'tests/freestanding_symbol_gate.sh' 'f' "$C"; } > "$inv"
    expect "evidence under docs/archive/ is rejected" 1 "$s/good.a"
    { row kl_port define 'docs/reviews/old.md' 'a test port hook' "$C"; row kl_fam_a define 'tests/freestanding_symbol_gate.sh' 'f' "$C"; } > "$inv"
    expect "evidence under docs/reviews/ is rejected" 1 "$s/good.a"
    rm -rf "$s"
    [ $fail -eq 0 ] || exit 1
    echo "check-symbol-namespace: selftest OK (rejected: leak, unpinned or missing compatibility, undocumented, missing evidence, own declaring header, tools/data, CHANGELOG, docs/archive, docs/reviews, unrelated #term, universal kl_* glob as evidence or #term, no doc/README/family evidence, stale (comment-only), public entry, #if 0, #if (0), never-defined #ifdef and #if defined(), macro-body, parameter-name and struct-member declarations, kl_internal_ in public-header code; accepted: clean, glob and covering-glob #term, integration README, configuration-dependent row, #else of #if 0 and of a platform #if, reserved-macro and -D-set #ifdef, extern "C" with attribute and pointer return, a function-pointer parameter, kl_internal_ in a comment)"
}

case "${1:-}" in
    --selftest) selftest ;;
    *) check "$@" ;;
esac
