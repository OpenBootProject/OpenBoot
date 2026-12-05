#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The obusbc core runs in a Windows driver and must stay a pure unit: no MMIO of its own, no system registers, no writable data.
#  1. The units compile freestanding for aarch64 and link together; the undefined symbols left are a subset of memcpy|memset|memcmp.
#  2. They define no data or bss symbol (nm types d D b B).
#  3. Their disassembly has no mrs or msr.
# Usage: check_obusbc_pure.sh   (LLVM_NM and LLVM_OBJDUMP name the tools)
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$here/../../win/usb/obusbc/core
nm=${LLVM_NM:-llvm-nm}
objdump=${LLVM_OBJDUMP:-llvm-objdump}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
fail=0
for src in "$core"/*.c; do
    u=$(basename "$src" .c)
    clang -c -O2 -ffreestanding -mgeneral-regs-only --target=aarch64-linux-gnu -I"$core" -o "$tmp/$u.o" "$src" || { echo "check_obusbc_pure: $u does not compile"; fail=1; }
done
[ $fail -eq 0 ] || exit 1
ld.lld -r -o "$tmp/all.o" "$tmp"/obusbc_*.o || { echo "check_obusbc_pure: units do not link"; exit 1; }
bad=$($nm -u "$tmp/all.o" | awk '{print $NF}' | grep -Ev '^(memcpy|memset|memcmp)$')
[ -z "$bad" ] || { echo "check_obusbc_pure: references: $bad"; fail=1; }
bad=$($nm "$tmp/all.o" | awk '$2 ~ /^[dDbB]$/ {print $3}')
[ -z "$bad" ] || { echo "check_obusbc_pure: defines data: $bad"; fail=1; }
if $objdump -d "$tmp/all.o" | grep -wE 'mrs|msr'; then
    echo "check_obusbc_pure: reads or writes a system register"; fail=1
fi
[ $fail -eq 0 ] || exit 1
echo "check_obusbc_pure: pure units clean"
