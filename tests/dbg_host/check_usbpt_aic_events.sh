#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The AIC side of the forwarder, checked on the source (MMIO has no host test group): CONFIG.ENABLE is set once by one function that reads before it
# writes and writes only when bit 0 is clear, reached only from el2_vgic_set_hw_table (the USBPT path, before the first vector is unmasked); the
# event hook masks before it raises; exc_irq hands a forwarded vector to the hook and prints only what the hook did not take.
set -u
root=$(cd "$(dirname "$0")/../.." && pwd)
v=$root/openboot/src/el2_vgic.c
x=$root/openboot/src/exception.c
fail=0
body() { awk "/^$2/,/^}/" "$1"; }                  # one function body of file $1
ln() { body "$1" "$2" | grep -n "$3" | head -1 | cut -d: -f1; }
ok() { eval "$2" || { echo "check_usbpt_aic_events: $1"; fail=1; }; }

ok 'usbpt_aic_enable is missing' 'body "$v" "static void usbpt_aic_enable" | grep -q usbpt_aic_enable_word'
ok 'usbpt_aic_enable does not read CONFIG before it writes' '[ "$(ln "$v" "static void usbpt_aic_enable" "read32(")" -lt "$(ln "$v" "static void usbpt_aic_enable" "write32(")" ]'
ok 'usbpt_aic_enable writes more than once' '[ "$(body "$v" "static void usbpt_aic_enable" | grep -c "write32(")" -eq 1 ]'
ok 'usbpt_aic_enable is not once-only' 'body "$v" "static void usbpt_aic_enable" | grep -q "__atomic_exchange_n\|__atomic_compare_exchange"'
ok 'usbpt_aic_enable writes an offset other than CONFIG' 'body "$v" "static void usbpt_aic_enable" | grep "write32(" | grep -q USBPT_AIC_CONFIG_OFF'
# two callers: el2_vgic_set_hw_table and el2_vgic_aic_enable (the same once-only enable for a forwarder that has no table row: the passed Bluetooth function's MSI,
# wlan_boot.c msi_program, before it unmasks its vectors)
ok 'usbpt_aic_enable has exactly three callers (el2_vgic_set_hw_table, el2_vgic_aic_enable, el2_vgic_set_agx_table)' '[ "$(grep -rn "usbpt_aic_enable(" "$root/openboot/src" | grep -v "static void usbpt_aic_enable" | wc -l)" -eq 3 ] && body "$v" "void el2_vgic_set_hw_table" | grep -q "usbpt_aic_enable(" && body "$v" "void el2_vgic_aic_enable" | grep -q "usbpt_aic_enable(" && body "$v" "void el2_vgic_set_agx_table" | grep -q "usbpt_aic_enable("'
# tbsvc_rc_el2.c (TB_SVC_PWR builds only: the dock root's MSI pool, TB_RC op MSI) may enable it too; owner OK 2026-12-06
ok 'el2_vgic_aic_enable is called outside wlan_boot.c and tbsvc_rc_el2.c' '[ -z "$(grep -rl "el2_vgic_aic_enable(" "$root/openboot/src" | grep -v "el2_vgic\.[ch]$" | grep -v "wlan_boot\.c$" | grep -v "tbsvc/tbsvc_rc_el2\.c$")" ]'
ok 'tbsvc_rc_el2 is built only in TB_SVC_PWR images' 'grep -q "^TBSVC_PWR_OBJECTS *:=.*tbsvc/tbsvc_rc_el2\.o" "$root/openboot/Makefile" && [ "$(grep -c "tbsvc_rc_el2\.o" "$root/openboot/Makefile")" -eq 2 ]'
ok 'the MSI forwarder enables the AIC after it unmasks a vector' '[ "$(ln "$root/openboot/src/wlan_boot.c" "static void msi_program" "el2_vgic_aic_enable(")" -lt "$(ln "$root/openboot/src/wlan_boot.c" "static void msi_program" "aic_unmask_irq(")" ]'
ok 'the second caller is the AGX table install, with the same read-before-write once-only helper' 'body "$v" "void el2_vgic_set_agx_table" | grep -q "usbpt_aic_enable("'
ok 'the AGX enable is not before the table is published' '[ "$(ln "$v" "void el2_vgic_set_agx_table" "usbpt_aic_enable(")" -lt "$(ln "$v" "void el2_vgic_set_agx_table" "__atomic_store_n")" ]'
ok 'the enable is not before the table is published' '[ "$(ln "$v" "void el2_vgic_set_hw_table" "usbpt_aic_enable(")" -lt "$(ln "$v" "void el2_vgic_set_hw_table" "__atomic_store_n")" ]'
ok 'el2_vgic_set_hw_table is called outside a USBPT file' '[ -z "$(grep -rl "el2_vgic_set_hw_table(" "$root/openboot/src" | grep -v "el2_vgic\.[ch]$" | xargs -r grep -L USBPT)" ]'
ok 'the event hook is missing or does not use the classify/actions of usbpt_irq.c' 'body "$v" "bool el2_vgic_usbpt_event" | grep -q "usbpt_event_classify(" && body "$v" "bool el2_vgic_usbpt_event" | grep -q "usbpt_take_actions("'
ok 'the event hook does not mask before it raises' '[ "$(ln "$v" "bool el2_vgic_usbpt_event" "aic_mask_irq(")" -lt "$(ln "$v" "bool el2_vgic_usbpt_event" "el2_vgic_spi_line_now(")" ]'
ok 'the event hook is quiet' '! body "$v" "bool el2_vgic_usbpt_event" | grep -nE "\bprintf\b"'
ok 'exc_irq does not call the hook' 'body "$x" "void exc_irq" | grep -q "el2_vgic_usbpt_event("'
ok 'exc_irq prints before the hook decides' '[ "$(ln "$x" "void exc_irq" "el2_vgic_usbpt_event(")" -lt "$(ln "$x" "void exc_irq" "printf(")" ]'
ok 'exc_irq prints a forwarded event' 'body "$x" "void exc_irq" | grep -q "if (!el2_vgic_usbpt_event("'

[ "$fail" -eq 0 ] || exit 1
echo "check_usbpt_aic_events: PASS"
