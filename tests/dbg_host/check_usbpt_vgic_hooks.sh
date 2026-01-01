#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The vGIC hooks of the AIC-to-vGIC forwarder (el2_vgic.c, between "usbpt hooks begin" and "usbpt hooks end") are checked on the source,
# the vGIC layer has no host test group: the EOI is handled after the fold and under the vGIC lock, the line goes low before the unmask,
# the plan comes from usbpt_irq.c, the block is quiet and takes no second lock, the doorbell reaches a running vCPU.
set -u
root=$(cd "$(dirname "$0")/../.." && pwd)
f=$root/openboot/src/el2_vgic.c
fail=0
body() { awk "/^$1/,/^}/" "$f"; }                  # one function body
ln() { body "$1" | grep -n "$2" | head -1 | cut -d: -f1; }
ok() { eval "$2" || { echo "check_usbpt_vgic_hooks: $1"; fail=1; }; }

ok 'el2_vgic_exit does not call usbpt_fold_eoi' '[ -n "$(ln "void el2_vgic_exit" "usbpt_fold_eoi(")" ]'
ok 'the EOI handling is not after vgic_lr_fold' '[ "$(ln "void el2_vgic_exit" "vgic_lr_fold(")" -lt "$(ln "void el2_vgic_exit" "usbpt_fold_eoi(")" ]'
ok 'the EOI handling is not before the vGIC unlock' '[ "$(ln "void el2_vgic_exit" "usbpt_fold_eoi(")" -lt "$(ln "void el2_vgic_exit" "VGIC_UNLOCK()")" ]'
ok 'usbpt_fold_eoi does not lower the line before the unmask' '[ "$(ln "static void usbpt_fold_eoi" "vgic_spi_set_line(")" -lt "$(ln "static void usbpt_fold_eoi" "aic_unmask_irq(")" ]'
ok 'usbpt_fold_eoi is not driven by usbpt_eoi_plan' 'body "static void usbpt_fold_eoi" | grep -q "usbpt_eoi_plan("'
ok 'the hooks block prints, waits or takes another lock' '! sed -n "/usbpt hooks begin/,/usbpt hooks end/p" "$f" | grep -nE "\b(printf|wfi|malloc|spin_lock|vx_lock)\b"'
ok 'el2_vgic_spi_line_now depends on the WFI wait' '! body "void el2_vgic_spi_line_now" | grep -q "EL2_VCPU_WFI"'
ok 'el2_vgic_spi_line_now does not ring the doorbell' 'body "void el2_vgic_spi_line_now" | grep -q "vgic_wake("'
ok 'LR state shift is not pinned' 'grep -q "_Static_assert(USBPT_LR_STATE_SHIFT == ICH_LR_STATE_SHIFT" "$f"'
ok 'LR HW bit is not pinned' 'grep -q "_Static_assert(USBPT_LR_HW == (1ULL << 61)" "$f"'

[ "$fail" -eq 0 ] || exit 1
echo "check_usbpt_vgic_hooks: PASS"
