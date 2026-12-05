#!/bin/sh
# tools/alloc_align/crust_probe.sh - run the CRust probe against a staged install and write the
# evidence record. Run as `make alloc-align-probe`, which stages `make install` under
# build/alloc_align_stage and passes the build's value (never computed here).
#
# Records: the target and compiler configuration, the library's value and where the build took it
# from, the allocator guarantee it was checked against, the probe's check-mode result (the right
# value compiles, a wrong one does not), and the extract-mode datum read back from the object.
set -eu
INC=${1:?staged include dir}
OUT=${2:?evidence file}
: "${CC:=cc}" "${KEEL_ALLOC_VALUE:?}" "${KEEL_ALLOC_INFO:=}" "${KEEL_EXTRA_CFLAGS:=}"
SRC=$(cd "$(dirname "$0")" && pwd)/crust_probe.c
OBJ=build/alloc_align_probe.o
OTHER=build/alloc_align_probe_wrong.o

# shellcheck disable=SC2086
$CC $KEEL_EXTRA_CFLAGS -std=c11 -I"$INC" -DKL_CRUST_EXPECT_ALIGN="$KEEL_ALLOC_VALUE" -c "$SRC" -o "$OBJ" \
    || { echo "alloc-align-probe: check mode FAILED for $KEEL_ALLOC_VALUE"; exit 1; }
other=$((KEEL_ALLOC_VALUE * 2))
# shellcheck disable=SC2086
if $CC $KEEL_EXTRA_CFLAGS -std=c11 -I"$INC" -DKL_CRUST_EXPECT_ALIGN="$other" -c "$SRC" -o "$OTHER" 2>/dev/null; then
    echo "alloc-align-probe: check mode accepted a wrong value ($other)"; exit 1
fi
NM=${NM:-nm}
$NM "$OBJ" | grep -q 'kl_crust_alloc_alignment' || { echo "alloc-align-probe: symbol missing"; exit 1; }
OD=""
for t in llvm-objdump objdump; do
    if command -v "$t" >/dev/null 2>&1; then OD=$t; break; fi
done
datum="(no objdump)"
if [ -n "$OD" ]; then
    datum=$($OD -s "$OBJ" 2>/dev/null | awk '/^Contents of section .*(rodata|const|rdata)/{f=1;next} /^Contents of section/{f=0} f&&NF>1{print $2 $3; exit}')
fi
code="(no objdump)"
if [ -n "$OD" ]; then code=$($OD -d "$OBJ" 2>/dev/null | grep -cE '^[[:space:]]+[0-9a-f]+:' || true); fi
{
  echo "Keel allocation-alignment probe (tools/alloc_align/crust_probe.c)"
  echo "compiler:        $($CC --version 2>/dev/null | head -n 1)"
  echo "compiler cmd:    $CC $KEEL_EXTRA_CFLAGS -std=c11"
  echo "-dumpmachine:    $($CC $KEEL_EXTRA_CFLAGS -dumpmachine 2>/dev/null || echo unknown)"
  echo "build config:    $KEEL_ALLOC_INFO"
  echo "KL_ALLOC_ALIGNMENT (installed header): $KEEL_ALLOC_VALUE"
  echo "check mode:      -DKL_CRUST_EXPECT_ALIGN=$KEEL_ALLOC_VALUE compiles; =$other is rejected"
  echo "extract mode:    symbol kl_crust_alloc_alignment present; read-only bytes: $datum"
  echo "instructions in probe object: $code"
  echo "contract:        successful malloc/realloc of a compliant KlAllocator return storage aligned to"
  echo "                 KL_ALLOC_ALIGNMENT; a failed positive-size realloc leaves the original intact;"
  echo "                 realloc new_size > 0 is a precondition; every Keel-allocated type needs <= the value"
} > "$OUT"
cat "$OUT"
