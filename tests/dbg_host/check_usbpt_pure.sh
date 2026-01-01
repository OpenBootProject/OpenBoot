#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The USBPT pure units run at EL2 on the guest path: no MMIO, no system registers, no globals, no print.
#  1. Each unit compiles freestanding for aarch64; its undefined symbols are a subset of memcpy|memset|memcmp.
#  2. It defines no data or bss symbol (nm types d D b B).
#  3. Its source has no mrs, msr, printf, write32 or read32.
# Usage: check_usbpt_pure.sh   (LLVM_NM names the tool)
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
src=$here/../../openboot/src
units='usbpt_dart usbpt_irq usbpt_phykick usb_phy2'
nm=${LLVM_NM:-llvm-nm}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
fail=0
for u in $units; do
    if ! clang -c -O2 -ffreestanding -mgeneral-regs-only --target=aarch64-linux-gnu -I"$src" -I"$here/../../openboot/sysinc" -I"$here/../../include" \
        -o "$tmp/$u.o" "$src/$u.c"; then
        echo "check_usbpt_pure: $u does not compile"; fail=1; continue
    fi
    bad=$($nm -u "$tmp/$u.o" | awk '{print $NF}' | grep -Ev '^(memcpy|memset|memcmp)$')
    [ -z "$bad" ] || { echo "check_usbpt_pure: $u references: $bad"; fail=1; }
    bad=$($nm "$tmp/$u.o" | awk '$2 ~ /^[dDbB]$/ {print $3}')
    [ -z "$bad" ] || { echo "check_usbpt_pure: $u defines data: $bad"; fail=1; }
    if grep -nE '\b(mrs|msr|printf|write32|read32)\b' "$src/$u.c"; then
        echo "check_usbpt_pure: $u source reaches hardware or prints"; fail=1
    fi
done
[ $fail -eq 0 ] || exit 1
echo "check_usbpt_pure: pure units clean"
