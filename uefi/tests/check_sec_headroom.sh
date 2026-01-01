#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# SEC .text headroom after an FD build. OpenBootSec.efi sits in SECFV, which is 0x10000 bytes (FD+0x10000..0x20000). Its .text starts at 0x800 and
# .data follows on the next 0x800 step: a .text that ends past 0xc000 puts .data at 0xc800 and the PE image at 0xf800, and GenFv refuses the FV
# ("required fv image size 0x10800 exceeds the set fv image size 0x10000"). So the limit is 0xc000 - 0x800 = 47104 bytes of .text, and the room
# left below it is what the next SEC change can spend. Below SEC_HEADROOM_MIN (256 bytes) this check fails, with the numbers; the fix is to move
# validation SEC does not need into the DXE (HandoffValidate.c, OPENBOOT_HANDOFF_SEC_LITE), not to move FD offsets.
# Usage: check_sec_headroom.sh [<build dir: .../RELEASE_CLANGDWARF>]   (default: Build/OpenBoot-AArch64/RELEASE_CLANGDWARF of this checkout)
# Final line: `check_sec_headroom: PASS text=N limit=47104 headroom=N`, `... FAIL <reason>` (the self-test runs first).
set -u
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
LIMIT=47104
MIN=${SEC_HEADROOM_MIN:-256}
OBJDUMP=${OBJDUMP:-llvm-objdump}

# <text size> -> one verdict line, status 0 = PASS
verdict() {
  local text=$1 room=$((LIMIT - $1))
  if [ "$room" -lt "$MIN" ]; then
    echo "check_sec_headroom: FAIL headroom $room bytes is below $MIN (text=$text limit=$LIMIT)"; return 1
  fi
  echo "check_sec_headroom: PASS text=$text limit=$LIMIT headroom=$room"
}

# <objdump -h text> -> the .text size in bytes, empty when there is no such section
text_size_portable() { # no gawk dependency: hex via printf
  local hex; hex=$(awk '$2 == ".text" { print $3; exit }'); [ -n "$hex" ] && printf '%d\n' "0x$hex"
}

# self-test: the stated limit and threshold are what the verdict enforces
verdict $((LIMIT - MIN)) > /dev/null || { echo "check_sec_headroom: FAIL self-test: exactly the minimum headroom is refused"; exit 1; }
verdict $((LIMIT - MIN + 1)) > /dev/null && { echo "check_sec_headroom: FAIL self-test: one byte under the minimum passes"; exit 1; }
verdict $((LIMIT + 8)) > /dev/null && { echo "check_sec_headroom: FAIL self-test: a .text over the limit passes"; exit 1; }
[ "$(printf '  1 .text         0000b5d8 0000000000000800 TEXT\n' | text_size_portable)" = 46552 ] || { echo "check_sec_headroom: FAIL self-test: .text size parse"; exit 1; }

OUT=${1:-$ROOT/Build/OpenBoot-AArch64/RELEASE_CLANGDWARF}
DLL=$OUT/AARCH64/OpenBootPkg/Sec/OpenBootSec/DEBUG/OpenBootSec.dll
[ -f "$DLL" ] || { echo "check_sec_headroom: FAIL no $DLL (build the FD first: uefi/build.sh)"; exit 1; }
command -v "$OBJDUMP" > /dev/null 2>&1 || { echo "check_sec_headroom: FAIL $OBJDUMP not found"; exit 1; }
text=$("$OBJDUMP" -h "$DLL" | text_size_portable)
[ -n "$text" ] || { echo "check_sec_headroom: FAIL no .text section in $DLL"; exit 1; }
verdict "$text"
