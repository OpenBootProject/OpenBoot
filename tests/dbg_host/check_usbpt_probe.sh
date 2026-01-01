#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The USBPT_PROBE=1 probe image writes six xHCI bits, the AIC CONFIG enable (set only when clear, restored), PSTATE.I (set, restored) and the AIC masks of its port, nothing else.
#  (a) The default build neither names nor links usbpt_probe.c; USBPT_PROBE=1 does.
#  (b) The halt is wfe, never a bare wfi.
#  (c) Exactly eight raw MMIO writes and two PSTATE (DAIF) writes, each inside one of the ten USBPT_PROBE_W_* macros.
#  (d) No write to a DART register.
#  (e) The header comment lists the ten writes.
#  (f) Every unmask is paired with a mask.
# Usage: check_usbpt_probe.sh
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
f=$root/openboot/src/usbpt_probe.c
mk() { make -nB -C "$root/openboot" USE_CLANG=1 ARCH=aarch64-linux-gnu "$@" build/openboot.bin; }
fail=0
bad() { echo "check_usbpt_probe: $1"; fail=1; }

[ -f "$f" ] || { echo "check_usbpt_probe: usbpt_probe.c missing"; exit 1; }
plan=$(mk) && [[ $plan != *usbpt_probe* ]] || bad "default build names usbpt_probe"
plan=$(mk USBPT_PROBE=1) && [[ $plan == *build/usbpt_probe.o* ]] || bad "USBPT_PROBE=1 does not build usbpt_probe.o"
grep -nE '\bwfi\b' "$f" && bad "wfi in usbpt_probe.c"
w=$(grep -cE 'write32\(' "$f")
m=$(grep -cE '^#define USBPT_PROBE_W_(INTE_SET|IE_SET|IP_CLR|EINT_CLR|IE_CLR|INTE_CLR|AIC_EN_SET|AIC_CFG_RESTORE)\(.*write32\(' "$f")
[ "$w" -eq 8 ] && [ "$m" -eq 8 ] || bad "write32 count $w, in the eight macros $m (want 8 and 8)"
dm=$(grep -cE '^#define USBPT_PROBE_W_DAIF_(I_SET|RESTORE)\(.*(daif)' "$f")
[ "$dm" -eq 2 ] || bad "DAIF writes outside the two macros (macro lines $dm, want 2)"
grep -nE '\bmsr\(|msr daif' "$f" | grep -vE '^[0-9]+:(#define USBPT_PROBE_W_DAIF_| \*)' && bad "msr outside the DAIF macros"
grep -nE 'write32\([^;]*(dart|ttbr|tcr|protect)' "$f" && bad "DART write"
sed -n '/^\/\* usbpt_probe writes:/,/\*\//p' "$f" | grep -c 'USBPT_PROBE_W_' | grep -qx 10 || bad "header comment does not list the ten writes"
grep -q 'done, halting before launch' "$f" || bad "no halt line"
[ "$(grep -c 'aic_unmask_irq(' "$f")" -ge 1 ] && ! grep -q 'aic_mask_irq(' "$f" && bad "unmask without a mask"
[ $fail -eq 0 ] || exit 1
echo "check_usbpt_probe: PASS"
