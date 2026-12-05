#!/usr/bin/env bash
# build_host_map_test.sh: build + run the U-2 host mapping unit test (no QEMU).
#
# Compiles socket_efi_tcp4.c + allocator_uefi.c + host_map_test.c for the HOST and
# links libkeel.a (for kl_sockaddr_*). Only the PURE mapping functions are exercised;
# the EFI ops table is present but never called (no firmware). This proves the
# EFI_STATUS→KlIoStatus/KlError + KlSockAddr⇄EFI_IPv4_ADDRESS mappings WITHOUT QEMU.
#
# Env: CC (default cc), KEEL_ROOT (default ../../../..)
set -euo pipefail
cd "$(dirname "$0")"

: "${CC:=cc}"
: "${KEEL_ROOT:=../../../..}"

# This harness models a UEFI build: it links a libkeel.a configured with the UEFI allocation
# alignment from the freestanding table (mk/alloc_alignment.mk), built in its own directory
# (build/uefi-host/) so the developer's own build is never touched. allocator_uefi.c refuses to
# compile for more than 8.
UEFI_ALIGN=$(make -s --no-print-directory -C "$KEEL_ROOT" alloc-alignment-of FS_TARGET=native)
[ -n "$UEFI_ALIGN" ] || { echo "no KL_ALLOC_ALIGNMENT for the UEFI host harness (mk/alloc_alignment.mk)" >&2; exit 1; }
( cd "$KEEL_ROOT" && make -j4 KEEL_ALLOC_ALIGNMENT="$UEFI_ALIGN" KEEL_LIB=build/uefi-host/libkeel.a \
    KEEL_ALLOC_GEN_ROOT=build/uefi-host/alloc_config \
    OBJDIR=build/uefi-host/obj KEEL_STAMP=build/uefi-host/.archived-uefi-host build/uefi-host/libkeel.a >/dev/null )
LIB="$KEEL_ROOT/build/uefi-host/libkeel.a"
ALLOC_DEF=$(sed -n 's/^KEEL_ALLOC_CFLAG := //p' "$KEEL_ROOT/build/uefi-host/keel_alloc.mk" | sed "s#\$(KEEL_ROOT)#$KEEL_ROOT#g")
case "$ALLOC_DEF" in *"-DKL_ALLOC_ALIGNMENT=$UEFI_ALIGN") ;; *) echo "build/uefi-host/libkeel.a is not configured for UEFI (keel_alloc.mk: $ALLOC_DEF)"; exit 1 ;; esac

CFLAGS=( -std=c11 -Wall -Wextra -Werror $ALLOC_DEF
         -I"$KEEL_ROOT/include" -I"$KEEL_ROOT/src" -I. -I.. )

echo "compiling host map test ..."
"$CC" "${CFLAGS[@]}" -c ../socket_efi_tcp4.c -o /tmp/u2_socket_efi.o
"$CC" "${CFLAGS[@]}" -c ../allocator_uefi.c  -o /tmp/u2_alloc_uefi.o
"$CC" "${CFLAGS[@]}" -c host_map_test.c   -o /tmp/u2_host_map.o

echo "linking ..."
# GNU ld makes a single pass over an archive, so a backward intra-libkeel.a
# reference pulled by socket_efi_tcp4.o (kl_sockaddr_*/kl_malloc) can be left
# unresolved. macOS ld64 rescans and is fine; wrap in a group for GNU ld.
# ld64 accepts --start-group/--end-group as a no-op, so this stays portable.
GROUP=""
case "$(uname -s)" in Linux) GROUP="-Wl,--start-group" ; GROUPEND="-Wl,--end-group" ;; *) GROUP="" ; GROUPEND="" ;; esac
"$CC" -o /tmp/u2_host_map_test \
  /tmp/u2_host_map.o /tmp/u2_socket_efi.o /tmp/u2_alloc_uefi.o $GROUP "$LIB" $GROUPEND

echo "=== running ==="
/tmp/u2_host_map_test
