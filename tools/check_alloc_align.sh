#!/bin/sh
# tools/check_alloc_align.sh - the KL_ALLOC_ALIGNMENT configuration contract (include/keel/allocator.h,
# mk/alloc_alignment.mk) holds for C, C++ and, when present, MSVC cl. Run as `make check-alloc-align`,
# which passes the build's value in CAA_VALUE (never computed here; not a KEEL_ALLOC_* name, since the
# make-level probes below run make, which refuses internal KEEL_ALLOC_* names from the environment).
#
# Compile-only probes, each expected to be ACCEPTED or REJECTED:
#   source tree    include/ alone, with or without -D<value> -> rejected (#error: no configured header)
#   invalid value  a configured header carrying 0, 24 or -8 -> rejected
#   types          KL_STATIC_ASSERT_ALLOC_ALIGN accepts char, void *, a struct of the value's
#                  alignment; rejects a type aligned to twice the value
#   installed      a staged copy of keel/alloc_config.h configured as `make install` does: no define ->
#                  accepted with KL_ALLOC_ALIGNMENT == value; the same define -> accepted; a different
#                  define (double, half) -> rejected
#   C++            the same in C++11; C++98 may include the header, but a use of the assert macro there
#                  is rejected
#   generated dir  the build's configured include directory (build/alloc_config/<n>, ahead of
#                  include/): no define -> accepted with the build's value; the same define ->
#                  accepted; a different define -> rejected. The bare source tree with no define
#                  (no build directory) -> rejected.
#   configuration  (make level) on an allocator environment the table documents, a
#                  KEEL_ALLOC_GUARANTEE that contradicts it -> rejected; an environment not in the
#                  table -> rejected without an explicit KEEL_ALLOC_ALIGNMENT and
#                  KEEL_ALLOC_GUARANTEE, accepted with both
#   selector       (GNU preprocessor, -undef) tools/alloc_align/platform.c classifies a Linux libc
#                  that defines both __GLIBC__ and __UCLIBC__ (uClibc-ng) as uClibc, not glibc, on
#                  x86_64, aarch64 and i386, and plain __GLIBC__ as glibc; uClibc then needs
#                  explicit values (make level)
#   internal vars  (make level) KEEL_ALLOC_PLATFORM from the command line or the environment, a table
#                  row, an internal keel_* helper (command line, MAKEFLAGS, environment, --eval
#                  override, or override in an extra makefile read first), or
#                  KEEL_ALLOC_GEN_ROOT from the environment -> refused; KEEL_ALLOC_PLATFORM
#                  with the gate's KEEL_ALLOC_SELFTEST=1 is accepted only for `make alloc-alignment`
#   cleanup root   (make level) KEEL_ALLOC_GEN_ROOT of ".", "", "build", an absolute path or one with
#                  ".." -> refused before any recipe runs; an archive build with a scratch root
#                  removes a stale value directory and leaves a decoy directory, a numeric directory
#                  without keel/alloc_config.h, a plain file, and the current value's directory
#   cl             the source-tree, generated-dir, invalid-value and type probes with /Zs, when cl
#                  is on PATH
# Self-canaried: a TU that must compile and one that must not are checked first, so a missing or
# no-op compiler cannot pass the gate.
set -eu

ROOT=$(cd "$(dirname "$0")/.." && pwd)
V=${CAA_VALUE:?CAA_VALUE unset: run as make check-alloc-align}
GEN=${CAA_INCDIR:?CAA_INCDIR unset: run as make check-alloc-align}
TABLE=${CAA_GUARANTEE_TABLE:-}
MK=${MAKE:-make}
CC=${CC:-cc}
CXX=${CXX:-c++}
# ABI flags of the build (e.g. -m32) apply to every probe, as to the library.
XF=${KEEL_EXTRA_CFLAGS:-}
CL=${CL_EXE:-cl}
# Work from the repository root with RELATIVE paths only: under MSYS2 an absolute POSIX path does not
# reach cl (argument conversion is off, docs/msvc_build.md). Scratch is under the build tree, at a
# fixed path (removed by literal name, before and after).
cd "$ROOT"
W=build/check_alloc_align
rm -rf build/check_alloc_align
mkdir -p build/check_alloc_align
fail=0
n=0

# expect accept|reject label compiler-command... (the TU is the last argument)
expect() {
    want=$1; label=$2; shift 2
    n=$((n + 1))
    if "$@" >"$W/out.txt" 2>&1; then got=accept; else got=reject; fi
    # A rejection counts only when it is Keel's own diagnostic (not an unrelated compile error),
    # except for the canary, whose error is a plain syntax error.
    if [ "$got" = reject ] && [ "$want" = reject ] && ! grep -q 'KL_ALLOC_ALIGNMENT\|KEEL_ALLOC_\|alloc_alignment.mk\|C++11\|requires_Cxx11' "$W/out.txt" \
       && [ "${label#canary}" = "$label" ]; then
        got="reject (for another reason)"
    fi
    # The specific diagnostic, where the probe targets one check.
    case "$want:$label" in
        reject:*"invalid value"*) need='power of two' ;;
        reject:*mismatched*|reject:*"!= "*) need='differs from the value' ;;
        reject:*"no define"*|reject:*"-D only"*|reject:*"no configured header"*) need='not configured' ;;
        reject:*"aligned to twice"*) need='exceeds KL_ALLOC_ALIGNMENT' ;;
        reject:*"cleanup root"*) need='refused' ;;
        reject:*"KEEL_ALLOC_PLATFORM"*) need='KEEL_ALLOC_PLATFORM cannot be set' ;;
        reject:*"table row"*|reject:*"internal value"*|reject:*helper*) need='is internal to mk/alloc_alignment.mk' ;;
        reject:*"KEEL_ALLOC_GEN_ROOT from"*) need='KEEL_ALLOC_GEN_ROOT is internal' ;;
        *) need='' ;;
    esac
    if [ "$got" = reject ] && [ -n "$need" ] && ! grep -q "$need" "$W/out.txt"; then
        got="reject (not the '$need' diagnostic)"
    fi
    if [ "$got" = "$want" ]; then
        echo "  ok   $want: $label"
    else
        echo "  FAIL expected $want, got $got: $label"; sed 's/^/       /' "$W/out.txt" | head -5; fail=1
    fi
}

cat > "$W/good.c" <<'EOF'
int kl_canary_ok;
EOF
cat > "$W/bad.c" <<'EOF'
int kl_canary_bad = ;
EOF
cat > "$W/hdr.c" <<'EOF'
#include <keel/allocator.h>
int kl_probe_value = KL_ALLOC_ALIGNMENT;
EOF
cat > "$W/types_ok.c" <<EOF
#include <keel/allocator.h>
typedef struct { _Alignas($V) char c; } AtValue;
KL_STATIC_ASSERT_ALLOC_ALIGN(char);
KL_STATIC_ASSERT_ALLOC_ALIGN(void *);
KL_STATIC_ASSERT_ALLOC_ALIGN(AtValue);
EOF
cat > "$W/types_big.c" <<EOF
#include <keel/allocator.h>
typedef struct { _Alignas($((V * 2))) char c; } TooAligned;
KL_STATIC_ASSERT_ALLOC_ALIGN(TooAligned);
EOF
cat > "$W/value_is.c" <<EOF
#include <keel/allocator.h>
_Static_assert(KL_ALLOC_ALIGNMENT == $V, "installed consumer must see the library value");
EOF
cat > "$W/types_ok.cpp" <<EOF
#include <keel/allocator.h>
struct alignas($V) AtValue { char c; };
KL_STATIC_ASSERT_ALLOC_ALIGN(char);
KL_STATIC_ASSERT_ALLOC_ALIGN(void *);
KL_STATIC_ASSERT_ALLOC_ALIGN(AtValue);
static_assert(KL_ALLOC_ALIGNMENT == $V, "value");
EOF
cat > "$W/types_big.cpp" <<EOF
#include <keel/allocator.h>
struct alignas($((V * 2))) TooAligned { char c; };
KL_STATIC_ASSERT_ALLOC_ALIGN(TooAligned);
EOF
cat > "$W/include98.cpp" <<'EOF'
#include <keel/allocator.h>
int kl_probe98 = KL_ALLOC_ALIGNMENT;
EOF
cat > "$W/use98.cpp" <<'EOF'
#include <keel/allocator.h>
KL_STATIC_ASSERT_ALLOC_ALIGN(char);
EOF

# Staged installed header, configured exactly as the Makefile's install rule does.
mkdir -p "$W/inst/keel"
cp "$ROOT"/include/keel/*.h "$W/inst/keel/"
sed "s|^/\\* @KL_ALLOC_ALIGNMENT_CONFIGURED@ \\*/\$|#define KL_ALLOC_ALIGNMENT_CONFIGURED $V|" \
    "$ROOT/include/keel/alloc_config.h" > "$W/inst/keel/alloc_config.h"
grep -q "^#define KL_ALLOC_ALIGNMENT_CONFIGURED $V\$" "$W/inst/keel/alloc_config.h" \
    || { echo "check-alloc-align: could not stage a configured alloc_config.h"; exit 1; }
for bad in 0 24 -8; do
    mkdir -p "$W/bad_$bad/keel"
    sed "s|^/\\* @KL_ALLOC_ALIGNMENT_CONFIGURED@ \\*/\$|#define KL_ALLOC_ALIGNMENT_CONFIGURED $bad|" \
        include/keel/alloc_config.h > "$W/bad_$bad/keel/alloc_config.h"
done

case "$(basename "$CC")" in cl|cl.exe) GNU=0 ;; *) GNU=1 ;; esac
C="$CC $XF -std=c11 -Wall -Wextra -Wpedantic -Werror -fsyntax-only"
echo "check-alloc-align: KL_ALLOC_ALIGNMENT=$V; C compiler: $CC $XF"
if [ "$GNU" -eq 1 ]; then
expect accept "canary: a valid TU compiles"                  $C "$W/good.c"
expect reject "canary: an invalid TU does not"               $C "$W/bad.c"
expect reject "source tree, no define (#error)"              $C -Iinclude "$W/hdr.c"
expect reject "source tree, -DKL_ALLOC_ALIGNMENT=$V only (no configured header)" $C -Iinclude -DKL_ALLOC_ALIGNMENT="$V" "$W/hdr.c"
for bad in 0 24 -8; do
    expect reject "invalid value $bad"                       $C -I"$W/bad_$bad" -Iinclude "$W/hdr.c"
done
expect accept "types up to the value"                        $C -I"$GEN" -Iinclude "$W/types_ok.c"
expect reject "type aligned to twice the value"              $C -I"$GEN" -Iinclude "$W/types_big.c"
expect accept "installed, no define: library value"          $C -I"$W/inst" "$W/value_is.c"
expect accept "installed, matching define"                   $C -I"$W/inst" -DKL_ALLOC_ALIGNMENT="$V" "$W/value_is.c"
expect reject "installed, define $((V * 2)) != library $V"   $C -I"$W/inst" -DKL_ALLOC_ALIGNMENT=$((V * 2)) "$W/hdr.c"
if [ "$V" -gt 1 ]; then
    expect reject "installed, define $((V / 2)) != library $V" $C -I"$W/inst" -DKL_ALLOC_ALIGNMENT=$((V / 2)) "$W/hdr.c"
fi
expect accept "generated dir, no define: build value"         $C -I"$GEN" -Iinclude "$W/value_is.c"
expect accept "generated dir, matching define"               $C -I"$GEN" -Iinclude -DKL_ALLOC_ALIGNMENT="$V" "$W/value_is.c"
expect reject "generated dir, define $((V * 2)) != build $V"  $C -I"$GEN" -Iinclude -DKL_ALLOC_ALIGNMENT=$((V * 2)) "$W/hdr.c"

fi

# Selector: which allocator environment a C library is classified as (preprocessing only).
sel_check() {   # sel_check <label> <expected name> <macro flags...>
    lbl=$1; want_name=$2; shift 2
    n=$((n + 1))
    got_name=$($CC -E -P -undef -DKEEL_ALLOC_PLATFORM_NO_LIBC_HEADER "$@" tools/alloc_align/platform.c 2>/dev/null \
               | sed -n 's/^[[:space:]]*KEEL_ALLOC_PLATFORM="\([^"]*\)".*/\1/p')
    if [ "$got_name" = "$want_name" ]; then
        echo "  ok   selector: $lbl -> $got_name"
    else
        echo "  FAIL selector: $lbl -> '$got_name', expected '$want_name'"; fail=1
    fi
}
if [ "$GNU" -eq 1 ]; then
    for a in x86_64 aarch64 i386; do
        if [ "$a" = x86_64 ]; then A="-D__x86_64__=1 -D__LP64__=1"; else A="-D__${a}__=1"; fi
        # shellcheck disable=SC2086
        sel_check "uClibc-ng ($a: __GLIBC__ and __UCLIBC__)" linux-uclibc -D__linux__=1 $A -D__GLIBC__=2 -D__UCLIBC__=1
        # shellcheck disable=SC2086
        sel_check "glibc ($a)" "linux-glibc-$a" -D__linux__=1 $A -D__GLIBC__=2
        # shellcheck disable=SC2086
        sel_check "bionic ($a, with __GLIBC__ set too)" android-bionic -D__linux__=1 $A -D__GLIBC__=2 -D__BIONIC__=1
    done
fi
echo "check-alloc-align: configuration (make level)"
if [ -n "$TABLE" ]; then
    expect reject "documented guarantee $TABLE, KEEL_ALLOC_GUARANTEE=$((TABLE * 2))" \
        $MK -s alloc-alignment KEEL_ALLOC_GUARANTEE=$((TABLE * 2))
    expect accept "documented guarantee $TABLE, KEEL_ALLOC_GUARANTEE=$TABLE" \
        $MK -s alloc-alignment KEEL_ALLOC_GUARANTEE="$TABLE"
fi
expect reject "uClibc (not in the table), no explicit values" \
    $MK -s alloc-alignment KEEL_ALLOC_SELFTEST=1 KEEL_ALLOC_PLATFORM=linux-uclibc KEEL_ALLOC_ALIGNMENT= KEEL_ALLOC_GUARANTEE=
expect reject "environment not in the table, no explicit values" \
    $MK -s alloc-alignment KEEL_ALLOC_SELFTEST=1 KEEL_ALLOC_PLATFORM=unknown KEEL_ALLOC_ALIGNMENT= KEEL_ALLOC_GUARANTEE=
expect reject "environment not in the table, guarantee only" \
    $MK -s alloc-alignment KEEL_ALLOC_SELFTEST=1 KEEL_ALLOC_PLATFORM=unknown KEEL_ALLOC_ALIGNMENT= KEEL_ALLOC_GUARANTEE="$V"
expect accept "environment not in the table, both stated" \
    $MK -s alloc-alignment KEEL_ALLOC_SELFTEST=1 KEEL_ALLOC_PLATFORM=unknown KEEL_ALLOC_ALIGNMENT="$V" KEEL_ALLOC_GUARANTEE="$V"

# Internal variables are not knobs (nothing is built: -n, and refusals happen while parsing).
other=linux-glibc-x86_64; [ "$CAA_PLATFORM" = "$other" ] && other=linux-glibc-i386
expect reject "KEEL_ALLOC_PLATFORM on the command line (no selftest)" \
    $MK -n alloc-alignment KEEL_ALLOC_PLATFORM=$other
expect reject "KEEL_ALLOC_PLATFORM with KEEL_ALLOC_SELFTEST=1, for a real build" \
    $MK -n libkeel.a KEEL_ALLOC_SELFTEST=1 KEEL_ALLOC_PLATFORM=$other
expect reject "KEEL_ALLOC_PLATFORM from the environment" \
    env KEEL_ALLOC_PLATFORM=$other $MK -n libkeel.a
expect reject "a table row's guarantee on the command line" \
    $MK -n libkeel.a "KEEL_ALLOC_GUARANTEE_$other=4096"
expect reject "a table row's pinned value on the command line" \
    $MK -n libkeel.a "KEEL_ALLOC_PIN_linux-glibc-i386=4096"
expect reject "an internal value (KEEL_ALLOC_VALUE) from the environment" \
    env KEEL_ALLOC_VALUE=4096 $MK -n libkeel.a
expect reject "KEEL_ALLOC_GEN_ROOT from the environment" \
    env KEEL_ALLOC_GEN_ROOT=build/check_alloc_align/envroot $MK -n libkeel.a
# Internal make helpers are not knobs either (command line, MAKEFLAGS, environment).
expect reject "helper keel_alloc_check=4096 on the command line" \
    $MK -n libkeel.a keel_alloc_check=4096
expect reject "helper keel_alloc_resolve=$other on the command line" \
    $MK -n libkeel.a keel_alloc_resolve=$other
expect reject "helper keel_alloc_check=4096 through MAKEFLAGS" \
    env MAKEFLAGS=keel_alloc_check=4096 $MK -n libkeel.a
expect reject "helper keel_alloc_resolve=$other through MAKEFLAGS" \
    env MAKEFLAGS=keel_alloc_resolve=$other $MK -n libkeel.a
expect reject "helper keel_fs_alloc_alignment=4096 on the command line" \
    $MK -n freestanding-lib keel_fs_alloc_alignment=4096
expect reject "helper keel_alloc_check from the environment" \
    env keel_alloc_check=4096 $MK -n libkeel.a
# override from outside: an extra makefile read first, and --eval where make has it (not 3.81).
printf 'override keel_alloc_check = 4096\n' > "$W/extra.mk"
expect reject "helper override from an extra makefile (-f extra.mk -f Makefile)" \
    $MK -n -f "$W/extra.mk" -f Makefile libkeel.a
if $MK -s --eval='CAA_EVAL_PROBE := 1' alloc-alignment >/dev/null 2>&1; then
    expect reject "helper override through --eval" \
        $MK -n "--eval=override keel_alloc_check = 4096" libkeel.a
    expect reject "KEEL_ALLOC_PLATFORM override through --eval" \
        $MK -n "--eval=override KEEL_ALLOC_PLATFORM := $other" libkeel.a
    expect reject "KEEL_ALLOC_PLATFORM override through --eval, even with the selftest flag" \
        $MK -n KEEL_ALLOC_SELFTEST=1 "--eval=override KEEL_ALLOC_PLATFORM := $other" alloc-alignment
else
    echo "  skip --eval probes: this make has no --eval"
fi
for root in . "" build /tmp/keel_alloc_root build/../keel_alloc_root; do
    expect reject "cleanup root '$root' refused" $MK -n libkeel.a "KEEL_ALLOC_GEN_ROOT=$root"
done

# The archive rule's cleanup, with a scratch root and a scratch archive (shares the built objects).
G=$W/genroot
mkdir -p "$G/$V/keel" "$G/$((V * 4))/keel" "$G/decoy/keel" "$G/77"
for d in "$G/$V" "$G/$((V * 4))" "$G/decoy"; do : > "$d/keel/alloc_config.h"; done
: > "$G/12"
n=$((n + 1))
if $MK -s KEEL_ALLOC_GEN_ROOT="$G" KEEL_LIB="$W/lib/libkeel.a" KEEL_STAMP="$W/lib/.archived-caa" \
       "$W/lib/libkeel.a" >"$W/out.txt" 2>&1; then
    left=""
    [ -e "$G/$((V * 4))" ] && left="$left stale-$((V * 4))-kept"
    for keep in "$V" decoy 77 12; do [ -e "$G/$keep" ] || left="$left $keep-removed"; done
    if [ -z "$left" ]; then echo "  ok   archive cleanup: stale value removed; decoy, 77/, file 12 and $V/ kept"
    else echo "  FAIL archive cleanup:$left"; fail=1; fi
else
    echo "  FAIL archive cleanup: scratch archive build failed"; sed 's/^/       /' "$W/out.txt" | head -5; fail=1
fi

if [ "$GNU" -eq 1 ] && command -v "$CXX" >/dev/null 2>&1; then
    X="$CXX $XF -std=c++11 -Wall -Wextra -pedantic-errors -Werror -fsyntax-only"
    echo "check-alloc-align: C++ compiler: $CXX"
    expect accept "C++ canary"                               $X -x c++ "$W/good.c"
    expect reject "C++ source tree, no define"               $X -Iinclude -x c++ "$W/hdr.c"
    expect accept "C++11 types up to the value"              $X -I"$GEN" -Iinclude "$W/types_ok.cpp"
    expect reject "C++11 type aligned to twice the value"    $X -I"$GEN" -Iinclude "$W/types_big.cpp"
    expect reject "C++ invalid value 24"                     $X -I"$W/bad_24" -Iinclude -x c++ "$W/hdr.c"
    expect accept "C++ installed, no define"                 $X -I"$W/inst" "$W/types_ok.cpp"
    expect reject "C++ installed, mismatched define"         $X -I"$W/inst" -DKL_ALLOC_ALIGNMENT=$((V * 2)) -x c++ "$W/hdr.c"
    if $CXX $XF -std=c++98 -fsyntax-only -x c++ "$W/good.c" >/dev/null 2>&1; then
        expect accept "C++98 may include the header"         $CXX $XF -std=c++98 -fsyntax-only -I"$W/inst" "$W/include98.cpp"
        expect reject "C++98 use of the assert macro"        $CXX $XF -std=c++98 -fsyntax-only -I"$W/inst" "$W/use98.cpp"
    fi
else
    echo "check-alloc-align: C++: SKIP ($CXX not found)"
fi

if command -v "$CL" >/dev/null 2>&1; then
    M="$CL /nologo /std:c11 /Zs /WX"
    echo "check-alloc-align: cl: $CL"
    expect accept "cl canary"                                $M "$W/good.c"
    expect reject "cl source tree, no define"                $M /Iinclude "$W/hdr.c"
    expect reject "cl source tree, -D only"                  $M /Iinclude /DKL_ALLOC_ALIGNMENT="$V" "$W/hdr.c"
    expect reject "cl invalid value 24"                      $M /I"$W/bad_24" /Iinclude "$W/hdr.c"
    expect accept "cl types up to the value"                 $M /I"$GEN" /Iinclude "$W/types_ok.c"
    expect reject "cl type aligned to twice the value"       $M /I"$GEN" /Iinclude "$W/types_big.c"
    expect reject "cl invalid value 0"                       $M /I"$W/bad_0" /Iinclude "$W/hdr.c"
    expect reject "cl invalid value -8"                      $M /I"$W/bad_-8" /Iinclude "$W/hdr.c"
    expect accept "cl installed, no define: library value"   $M /I"$W/inst" "$W/value_is.c"
    expect reject "cl installed, mismatched define"          $M /I"$W/inst" /DKL_ALLOC_ALIGNMENT=$((V * 2)) "$W/hdr.c"
    expect accept "cl generated dir, no define"              $M /I"$GEN" /Iinclude "$W/value_is.c"
    expect reject "cl generated dir, mismatched define"      $M /I"$GEN" /Iinclude /DKL_ALLOC_ALIGNMENT=$((V * 2)) "$W/hdr.c"
    MX="$CL /nologo /std:c++14 /Zs /WX /TP"
    expect accept "cl C++ types up to the value"             $MX /I"$GEN" /Iinclude "$W/types_ok.cpp"
    expect reject "cl C++ type aligned to twice the value"   $MX /I"$GEN" /Iinclude "$W/types_big.cpp"
    expect reject "cl C++ installed, mismatched define"      $MX /I"$W/inst" /DKL_ALLOC_ALIGNMENT=$((V * 2)) "$W/hdr.c"
else
    echo "check-alloc-align: cl: SKIP (not on PATH)"
fi

rm -rf build/check_alloc_align
if [ "$fail" -ne 0 ]; then echo "check-alloc-align: FAILED"; exit 1; fi
echo "check-alloc-align: OK ($n probes)"
