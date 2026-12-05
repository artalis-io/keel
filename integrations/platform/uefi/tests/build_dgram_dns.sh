#!/usr/bin/env bash
# build_dgram_dns.sh: build the 6.4c stock-dns_resolver-over-EFI_UDP4 self-test into BOOTX64.EFI.
#
# This links the STOCK src/protocols/dns/dns_resolver.c, the real async Do53 engine, over KlDatagram-over-
# EFI_UDP4. (The retired U-5 build linked a bespoke one-shot dns_uefi.c behind the synchronous
# kl_resolve_sync; both build_u5.sh and dns_uefi.c have since been removed.) The transport is
# the unified EFI socket provider (SOCK_DGRAM → EFI_UDP4, socket_efi_udp4.c) +
# the datagram completion wiring in event_efi.c. The stock resolver + datagram machine come
# from the self-contained freestanding DNS archive; only the EFI-native TUs are compiled here.
#
#   - freestanding archive: libkeel_freestanding_dns_selfcontained[_ARCH].a
#                           (make freestanding-lib-dns-selfcontained): dns_resolver + udp +
#                           datagram_* + completion + event_ctx + kl_cstr_builtin (mem*/strlen)
#   - U-1 shims:        allocator_uefi.c, errno_uefi.c, platform_uefi.c, civil_time.c, wallclock_uefi.c
#   - unified socket:   socket_efi_tcp4.c (builder + provider) + socket_efi_udp4.c (EFI_UDP4 substrate)
#   - completion:       event_efi.c (post_dgram_recv/_send + drain, B.6 stable token)
#   - entry:            dgram_dns_selftest.c
#
# Env:
#   CC                clang (default)
#   ARCH              x86_64 (default) | aarch64
#   KEEL_ROOT         repo root holding the freestanding archive (default: ../../../..)
#   ARCHIVE           override the freestanding DNS archive path
#   CLIENT_ARCHIVE    override the freestanding client archive path
#   KL_U9_HOSTNAME    hostname the resolver looks up (default keel.test)
#   KL_U9_NAMESERVER  DNS server the guest queries (default 10.0.2.2, the SLIRP host)
#   TARGET_PORT       host HTTP responder port compiled into the GET URL (default 18080)
set -euo pipefail
cd "$(dirname "$0")"

: "${CC:=clang}"
: "${ARCH:=x86_64}"
: "${KEEL_ROOT:=../../../..}"
: "${KL_U9_HOSTNAME:=keel.test}"
: "${KL_U9_NAMESERVER:=10.0.2.2}"
SHIM="$KEEL_ROOT/tests/freestanding/shim"

case "$ARCH" in
  x86_64)  TRIPLE=x86_64-unknown-windows;  BOOTNAME=BOOTX64.EFI; RZ=(-mno-red-zone) ;;
  aarch64) TRIPLE=aarch64-unknown-windows; BOOTNAME=BOOTAA64.EFI; RZ=() ;;
  *) echo "ERROR: unknown ARCH=$ARCH (want x86_64|aarch64)" >&2; exit 2 ;;
esac
# The UEFI allocation alignment comes from the freestanding table in mk/alloc_alignment.mk
# (one source of truth); the configured include directory it names precedes include/.
UEFI_ALIGN=$(make -s --no-print-directory -C "$KEEL_ROOT" alloc-alignment-of FS_TARGET="$TRIPLE")
[ -n "$UEFI_ALIGN" ] || { echo "no KL_ALLOC_ALIGNMENT for the UEFI target (mk/alloc_alignment.mk)" >&2; exit 1; }

: "${TARGET_PORT:=18080}"

# Two self-contained archives compose without duplicate mem*/strlen (proven by the
# `make freestanding-dns-link` compose probe): the DNS/datagram stack (dns_resolver + udp +
# datagram_* + completion) and the client stack (kl_client + response parser). The GET rides
# the client over EFI_TCP4; the DNS rides the datagram archive over EFI_UDP4.
: "${ARCHIVE:=$KEEL_ROOT/libkeel_freestanding_dns_selfcontained_$ARCH.a}"
if [ ! -f "$ARCHIVE" ]; then ARCHIVE="$KEEL_ROOT/libkeel_freestanding_dns_selfcontained.a"; fi
: "${CLIENT_ARCHIVE:=$KEEL_ROOT/libkeel_freestanding_selfcontained_$ARCH.a}"
if [ ! -f "$CLIENT_ARCHIVE" ]; then CLIENT_ARCHIVE="$KEEL_ROOT/libkeel_freestanding_selfcontained.a"; fi
if [ ! -f "$ARCHIVE" ]; then
  echo "ERROR: freestanding DNS archive not found. Run 'make freestanding-lib-dns-selfcontained' in $KEEL_ROOT first." >&2
  exit 2
fi
if [ ! -f "$CLIENT_ARCHIVE" ]; then
  echo "ERROR: freestanding client archive not found. Run 'make freestanding-lib-selfcontained' in $KEEL_ROOT first." >&2
  exit 2
fi
echo "arch=$ARCH triple=$TRIPLE"
echo "  dns archive:    $ARCHIVE"
echo "  client archive: $CLIENT_ARCHIVE"
echo "hostname=$KL_U9_HOSTNAME nameserver=$KL_U9_NAMESERVER port=$TARGET_PORT"

CFLAGS=(
  --target="$TRIPLE"
  -ffreestanding -fshort-wchar
  -fno-stack-protector -fno-builtin
  ${RZ[@]+"${RZ[@]}"} -std=c11
  -DKEEL_FREESTANDING
  -I"$KEEL_ROOT/build/alloc_config_fs/$UEFI_ALIGN" -DKL_ALLOC_ALIGNMENT="$UEFI_ALIGN"
  -DKEEL_UEFI_DATAGRAM
  -DKL_U9_NAMESERVER="\"$KL_U9_NAMESERVER\""
  -DKL_U9_HOSTNAME="\"$KL_U9_HOSTNAME\""
  -DTARGET_PORT="$TARGET_PORT"
  -I"$KEEL_ROOT/include" -I"$KEEL_ROOT/vendor/llhttp" -I"$KEEL_ROOT/src"
  -I. -I..
  -isystem "$SHIM"
  -Wall -Wextra
  -c
)

# u1_link_stubs.c supplies the fail-closed DEFAULT provider residuals (kl_sockdef_*,
# kl_event_*_builtin, kl_comp_ops_builtin) the archive references but that the injected
# EFI providers replace at runtime; its unused kl_resolve_sync is dead weight (the async
# KlResolver path never calls it; contrast U-5).
SRCS=( ../allocator_uefi.c ../errno_uefi.c ../platform_uefi.c ../civil_time.c ../wallclock_uefi.c
       ../socket_efi_tcp4.c ../socket_efi_udp4.c ../event_efi.c
       u1_link_stubs.c dgram_link_stubs.c dgram_dns_selftest.c )
OBJS=()
for s in "${SRCS[@]}"; do
  o="$(basename "${s%.c}").obj"
  echo "compiling $s ..."
  "$CC" "${CFLAGS[@]}" -o "$o" "$s"
  OBJS+=( "$o" )
done

echo "linking $BOOTNAME (lld PE, subsystem=efi_application, -nostdlib)..."
"$CC" --target="$TRIPLE" \
  -ffreestanding -fno-stack-protector -fno-builtin \
  -nostdlib -fuse-ld=lld \
  -Wl,-entry:efi_main -Wl,-subsystem:efi_application \
  -o "$BOOTNAME" "${OBJS[@]}" "$ARCHIVE" "$CLIENT_ARCHIVE"

echo "built: $(stat -c%s "$BOOTNAME" 2>/dev/null || stat -f%z "$BOOTNAME") bytes -> $BOOTNAME"
file "$BOOTNAME" || true
