#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Source checks of the USBPT glue: one owned list, a pure hole unit, the DART write sites, the hole counter, the build refusals.
set -u
root=$(cd "$(dirname "$0")/../.." && pwd)
src=$root/openboot/src
mk=$root/openboot/Makefile
here=$(cd "$(dirname "$0")" && pwd)
fail=0
ok() { eval "$2" || { echo "check_usbpt_holes: $1"; fail=1; }; }

ok 'el2_clear_of_window does not use el2_owned_ranges' 'awk "/^static int el2_clear_of_window/,/^}/" "$src/uefi_launch.c" | grep -q "el2_owned_ranges"'
ok 'el2_usbpt.c does not use el2_owned_ranges' 'grep -q "el2_owned_ranges" "$src/el2_usbpt.c"'
ok 'the own[] literal is not once' '[ "$(grep -c "} own\[\] = {" "$src/uefi_launch.c")" = 1 ]'
ok 'the own[] literal is outside el2_owned_ranges' 'awk "/^int el2_owned_ranges_named/,/^}/" "$src/uefi_launch.c" | grep -q "} own\[\] = {"'

tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
if clang -c -O2 -ffreestanding -mgeneral-regs-only --target=aarch64-linux-gnu -I"$src" -I"$root/openboot/sysinc" -I"$root/include" -o "$tmp/h.o" "$src/usbpt_holes.c" 2>"$tmp/err"; then
    bad=$(${LLVM_NM:-llvm-nm} -u "$tmp/h.o" | awk '{print $NF}' | grep -Ev '^(memcpy|memset|memcmp|usbpt_dart_mapped_in|usbpt_dart_holes_cover)$')
    ok "usbpt_holes.o references: $bad" '[ -z "$bad" ]'
    bad=$(${LLVM_NM:-llvm-nm} "$tmp/h.o" | awk '$2 ~ /^[dDbB]$/ {print $3}')
    ok "usbpt_holes.o defines data: $bad" '[ -z "$bad" ]'
else
    echo "check_usbpt_holes: usbpt_holes.c does not compile"; fail=1
fi
ok 'usbpt_holes.c reaches hardware or prints' '! grep -nE "\b(mrs|msr|printf|write32|read32)\b" "$src/usbpt_holes.c"'

# the DART write sites of el2_usbpt.c: SID 1 offsets 0x1004 0x1404 0xc00 0x80 only (reg[0] streams 0 and 1 go through usbpt_dart_sid_install, tested pure), never the protect/unprotect/lock registers
ok 'el2_usbpt.c has a DART write that is not SID 1' '[ "$(grep -c "dart_w(" "$src/el2_usbpt.c")" -ge 4 ]'
ok 'el2_usbpt.c writes a DART offset outside the four' '! grep -nE "write32\(" "$src/el2_usbpt.c" | grep -v "dart_w(" | grep -v "write32(base + off" | grep -q .'
ok 'dart_w has an argument that is not one of the four offsets' '! grep -E "dart_w\\(" "$src/el2_usbpt.c" | grep -vE "^(static|#)" | grep -vE "dart_w\\([a-z0-9_]+, (USBPT_DART_OFF_(TTBR|TCR|ENSTREAM|TLB)|off), " | grep -q .'
ok 'the reserve fast path sets g_pass' '! awk "/^int el2_usbpt_reserve/,/^}/" "$src/el2_usbpt.c" | awk "/el2_s2_pool_fits\\(\\(u64\\)\\(uintptr_t\\)g_tbl/,/^    }/" | grep -q "g_pass ="'
ok 'the reserve frees a built table' 'awk "/^int el2_usbpt_reserve/,/^}/" "$src/el2_usbpt.c" | grep -q "if (g_built)"'
ok 'a failed table build leaves its ports in g_xhci_ports' 'awk "/el2_usbpt_build\\(built/,/^    }/" "$src/uefi_launch.c" | grep -q "g_xhci_ports &= ~cand"'
ok 'el2_usbpt.c names a forbidden DART offset' '! grep -nE "0x(200|204|208)\b" "$src/el2_usbpt.c"'
ok 'dart_w is not restricted to the four offsets' 'grep -q "USBPT_DART_OFF_TTBR 0x1404" "$src/el2_usbpt.c" && grep -q "USBPT_DART_OFF_TCR 0x1004" "$src/el2_usbpt.c" && grep -q "USBPT_DART_OFF_ENSTREAM 0xc00" "$src/el2_usbpt.c" && grep -q "USBPT_DART_OFF_TLB 0x80" "$src/el2_usbpt.c"'

ok 's2_hole does not count usbpt_dart_touch' 'awk "/^static bool s2_hole/,/^}/" "$src/el2_guest.c" | grep -q "usbpt_dart_touch"'
ok 's2_hole is not compiled for USBPT' 'grep -B3 "^static bool s2_hole" "$src/el2_guest.c" | grep -q "USBPT"'

ok 'no $(error for USBPT=1 OBMEDIA=1' 'grep -q "USBPT=1 and OBMEDIA=1 exclude each other" "$mk"'
ok 'no $(error for USBPT=1 USBPT_PROBE=1' 'grep -q "USBPT=1 and USBPT_PROBE=1 exclude each other" "$mk"'
ok 'no $(error for USBPT_HID' 'grep -q "USBPT_HID must be PNP0D10 or PNP0D15" "$mk"'
ok 'no $(error for USBPT_CCA' 'grep -q "USBPT_CCA must be 0 or 1" "$mk"'

[ "$fail" -eq 0 ] || exit 1
echo "check_usbpt_holes: PASS"
