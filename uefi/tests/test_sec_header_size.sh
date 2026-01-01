#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# SEC accepts exactly one handoff HeaderSize, taken from one asm-safe header.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
EDK2="${EDK2:-${EDK2_DIR:-$ROOT/uefi/edk2}}"
OUT="${TMPDIR:-/tmp}/openboot-uefi-host-tests"
mkdir -p "$OUT"
SEC_S="$ROOT/uefi/OpenBootPkg/Sec/AArch64/ModuleEntryPoint.S"
CFLAGS=(-std=c11 -fshort-wchar -DMDEPKG_NDEBUG -Wall -Wextra -Werror -Wno-macro-redefined -Wno-unused-parameter
  -I"$ROOT/uefi/OpenBootPkg/Include"
  -I"$EDK2/MdePkg/Include"
  -I"$EDK2/MdePkg/Include/X64")

grep -q 'OpenBootHandoffSize.h' "$SEC_S" || { echo "FAIL: SEC does not include OpenBootHandoffSize.h"; exit 1; }
if grep -Eq '\b(304|312)\b' "$SEC_S"; then
  echo "FAIL: SEC still carries a legacy header size literal"; exit 1
fi

PRE="$OUT/ModuleEntryPoint.pre.S"
clang -E -x assembler-with-cpp \
  -I"$ROOT/uefi/OpenBootPkg/Include" \
  -I"$EDK2/MdePkg/Include" \
  -I"$EDK2/MdePkg/Include/AArch64" "$SEC_S" -o "$PRE"
# HeaderSize (offset 12) and TotalSize (offset 16) are each compared against 320.
for off in 12 16; do
  grep -A1 "ldr .*w9, \[x0, #$off\]" "$PRE" | grep -Eq 'cmp[[:space:]]+w9, #320$' \
    || { echo "FAIL: no compare against #320 after the load at offset $off"; exit 1; }
done

cat > "$OUT/sec_header_size.c" <<'EOC'
#include <OpenBootHandoff.h>
_Static_assert (OPENBOOT_HANDOFF_HEADER_SIZE == sizeof (OPENBOOT_UEFI_HANDOFF), "");
int main (void) { return 0; }
EOC
clang "${CFLAGS[@]}" "$OUT/sec_header_size.c" -o "$OUT/sec_header_size"

echo "sec header size: PASS"
