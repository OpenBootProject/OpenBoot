#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# A DBG_GADGET=0 image has no dwc3 debug gadget in it: none of the gadget's entry points is defined in the linked ELF. NO_GADGET_ELF names the file; the Makefile runs this on
# every DBG_GADGET=0 link of the raw ELF and deletes the bootable artifacts when it fails. Without NO_GADGET_ELF there is nothing to look at (`make test` runs every check_*.sh),
# and test_check_no_gadget.sh is what proves this script fails on a gadget symbol.
set -euo pipefail
nm=${LLVM_NM:-llvm-nm}
symbols="dwc3_init dwc3_poll dwc3_reconnect_by dbg_link_init kis_poll dbg_sideload_dispatch dbg_console_tick dbg_usb_prepare dbg_dart_setup"
elf=${NO_GADGET_ELF:-}

if [ -z "$elf" ]; then
    echo "check_no_gadget: SKIP (no NO_GADGET_ELF)"
    exit 0
fi
[ -f "$elf" ] || { echo "check_no_gadget: no image $elf" >&2; exit 1; }
defined=$("$nm" --defined-only --just-symbol-name "$elf") || { echo "check_no_gadget: $nm failed on $elf" >&2; exit 1; }
n=0
bad=0
for s in $symbols; do
    if grep -qx "$s" <<<"$defined"; then
        echo "check_no_gadget: $s is defined in $elf" >&2
        bad=1
    fi
    n=$((n + 1))
done
[ "$bad" = 0 ] || exit 1
echo "check_no_gadget: PASS ($n symbols absent)"
